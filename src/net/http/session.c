/**
 * @file session.c
 * @brief Signed client-side session cookie implementation.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/net/http/session.h>
#include <cwist/net/http/async.h>
#include "../../core/utils/number_internal.h"
#include <cwist/net/http/cookie.h>
#include <cwist/core/mem/alloc.h>
#include "async_gc.h"
#include "async_internal.h"
#include "session_internal.h"
#include <cjson/cJSON.h>
#include <strings.h>
#include <cwist/sys/platform.h>
#ifdef CWIST_BAREMETAL
#include <cwist/sys/port.h>
#endif
#if !defined(CWIST_PLATFORM_HOSTED)
/* WASM links no OpenSSL: verify cookie signatures with the bundled
 * header-only SHA-256/HMAC instead. */
#include <cwist/core/crypto/sha256.h>
#else
#include <openssl/hmac.h>
#include <openssl/evp.h>
#include <openssl/crypto.h>
#endif
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

/* Largest name=value a browser keeps (RFC 6265 section 6.1 minimum, and the
 * limit Chrome and Firefox enforce). */
#define CWIST_SESSION_MAX_COOKIE_BYTES 4096
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#define CWIST_SESSION_DEFAULT_NAME "cwist_session"
#define CWIST_SESSION_DEFAULT_MAX_AGE 86400

#ifdef __EMSCRIPTEN__
/* Browser/WASM hosts have no /dev/urandom: draw the session secret from
 * the host CSPRNG instead (called by generate_secret as a fallback).
 * Production WASM apps should still pin a secret with
 * cwist_app_use_session(app, secret) stored in host-side persistence - a
 * fresh random secret per instance invalidates every existing session
 * whenever the host drops the WASM instance. */
EM_JS(int, cwist_session_entropy_js, (char *hex_out, int nbytes), {
    // clang-format off - JS body, not C: keep make format away from it
    try {
        var bytes = new Uint8Array(nbytes);
        globalThis.crypto.getRandomValues(bytes);
        var hex = "0123456789abcdef";
        for (var i = 0; i < nbytes; i++) {
            HEAPU8[hex_out + 2 * i] = hex.charCodeAt(bytes[i] >> 4);
            HEAPU8[hex_out + 2 * i + 1] = hex.charCodeAt(bytes[i] & 15);
        }
        HEAPU8[hex_out + 2 * nbytes] = 0;
        return 1;
    } catch (e) {
        return 0;
    }
    // clang-format on
});
#endif

typedef struct session_revocation {
    cwist_app *app;
    char *signature;
    char *session_id;
    time_t expires_at;
    /* Hash-chain links while the entry sits in the revocation set: one chain
     * keyed by session id, one keyed by signature. */
    struct session_revocation *next_id;
    struct session_revocation *next_sig;
    size_t heap_index;
} session_revocation;

/*
 * Revoked sessions live in a process-wide set until their cookie would have
 * expired anyway (#1555). Lookups hash the session id and the signature
 * into two bucket arrays, so a request costs O(1) no matter how many
 * sessions were invalidated. A binary min-heap on expires_at drives expiry:
 * expired entries are pruned from the heap top on every access, and when
 * the set reaches its cap the entry that expires soonest is evicted.
 *
 * Limitation: g_revocations is process-local. In pre-fork multi-worker
 * deployments, revoking a session in one worker process does not revoke it
 * in sibling worker processes; cross-worker logout requires a shared
 * external store or session-secret rotation.
 */
#ifndef CWIST_SESSION_REVOCATION_MAX
#define CWIST_SESSION_REVOCATION_MAX ((size_t)1 << 17)
#endif

typedef struct {
    session_revocation **by_id;
    session_revocation **by_sig;
    size_t nbuckets; /* power of two, 0 until the first insert */
    session_revocation **heap;
    size_t count;
    size_t heap_cap;
    size_t max_entries;
    uint64_t seed;
    bool warned_evict;
} session_revocation_set;

static session_revocation_set g_revocations = {.max_entries = CWIST_SESSION_REVOCATION_MAX};
static pthread_mutex_t g_session_revocations_lock = PTHREAD_MUTEX_INITIALIZER;

struct cwist_session {
    cwist_app *app;
    cwist_http_request *req;
    cwist_query_map *data;
    session_revocation *revocation;
    char *session_id;
    bool modified;
    bool invalidated;
    bool loaded;
    bool loaded_from_fallback;
};

/* --- Base64 helpers (RFC 4648) ------------------------------------------ */

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/**
 * @brief Encode bytes as RFC 4648 base64 with padding.
 * @param data Input bytes (may be NULL when len is 0).
 * @param len Number of input bytes.
 * @return Newly allocated NUL-terminated string, or NULL on allocation
 * failure. Caller owns the returned buffer.
 */
static char *session_base64_encode(const uint8_t *data, size_t len) {
    size_t out_len = 4 * ((len + 2) / 3);
    char *out = cwist_alloc(out_len + 1);
    if (!out) return NULL;
    for (size_t i = 0, j = 0; i < len; i += 3, j += 4) {
        uint32_t v = ((uint32_t)data[i]) << 16;
        if (i + 1 < len) v |= ((uint32_t)data[i + 1]) << 8;
        if (i + 2 < len) v |= ((uint32_t)data[i + 2]);
        out[j] = b64[(v >> 18) & 0x3F];
        out[j + 1] = b64[(v >> 12) & 0x3F];
        out[j + 2] = (i + 1 < len) ? b64[(v >> 6) & 0x3F] : '=';
        out[j + 3] = (i + 2 < len) ? b64[v & 0x3F] : '=';
    }
    out[out_len] = '\0';
    return out;
}

/**
 * @brief Decode an RFC 4648 base64 string into raw bytes.
 * @param in NUL-terminated base64 input.
 * @param out Output buffer of at least out_len bytes.
 * @param out_len Capacity of out.
 * @return Number of bytes written on success.
 * @retval -1 if the input length is not a multiple of 4, contains invalid
 * characters, or the decoded length exceeds out_len.
 */
static int base64_decode(const char *in, uint8_t *out, size_t out_len) {
    size_t in_len = strlen(in);
    if (in_len % 4 != 0) return -1;
    size_t pad = 0;
    if (in_len > 0 && in[in_len - 1] == '=') pad++;
    if (in_len > 1 && in[in_len - 2] == '=') pad++;
    size_t len = (in_len / 4) * 3 - pad;
    if (len > out_len) return -1;

    int decode[256];
    for (int i = 0; i < 256; i++) decode[i] = -1;
    for (int i = 0; i < 64; i++) decode[(unsigned char)b64[i]] = i;

    size_t j = 0;
    for (size_t i = 0; i < in_len; i += 4) {
        bool final = i + 4 == in_len;
        int a = decode[(unsigned char)in[i]];
        int b = decode[(unsigned char)in[i + 1]];
        int c = decode[(unsigned char)in[i + 2]];
        int d = decode[(unsigned char)in[i + 3]];
        if (a < 0 || b < 0 || (!final && (c < 0 || d < 0))) return -1;
        if (c < 0 && (in[i + 2] != '=' || in[i + 3] != '=' || (b & 0x0F) != 0)) return -1;
        if (c >= 0 && d < 0 && (in[i + 3] != '=' || (c & 0x03) != 0)) return -1;

        uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12);
        if (c >= 0) v |= ((uint32_t)c << 6);
        if (d >= 0) v |= (uint32_t)d;
        out[j++] = (v >> 16) & 0xFF;
        if (c >= 0) out[j++] = (v >> 8) & 0xFF;
        if (d >= 0) out[j++] = v & 0xFF;
    }
    return j == len ? (int)j : -1;
}

/* --- HMAC-SHA256 -------------------------------------------------------- */

/**
 * @brief Compute HMAC-SHA256 of a message.
 * @param key HMAC key bytes.
 * @param key_len Key length in bytes.
 * @param msg Message bytes.
 * @param msg_len Message length in bytes.
 * @param out Output buffer of exactly 32 bytes.
 * @return true on success, false if the MAC could not be computed.
 */
static bool session_hmac_sha256(const char *key, size_t key_len, const char *msg, size_t msg_len,
                                uint8_t out[32]) {
#if !defined(CWIST_PLATFORM_HOSTED)
    return cwist_hmac_sha256((const uint8_t *)key, key_len, (const uint8_t *)msg, msg_len, out);
#else
    unsigned int len = 32;
    unsigned char *r =
        HMAC(EVP_sha256(), key, (int)key_len, (const unsigned char *)msg, msg_len, out, &len);
    return r != NULL && len == 32;
#endif
}

/* --- Secret management -------------------------------------------------- */

/**
 * @brief Generate a random hex-encoded secret of len random bytes.
 * Draws entropy from /dev/urandom, falling back to getentropy() on WASI or
 * the host CSPRNG on Emscripten.
 * @param len Number of random bytes to generate.
 * @return Newly allocated NUL-terminated hex string of 2*len characters,
 * or NULL if entropy could not be gathered. Caller owns the returned
 * buffer.
 */
static char *generate_secret(size_t len) {
    char *secret = cwist_alloc(len * 2 + 1);
    if (!secret) return NULL;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        unsigned char *buf CWIST_DEFER_FREE = cwist_alloc(len);
        if (!buf) {
            close(fd);
            cwist_free(secret);
            return NULL;
        }
        size_t got = 0;
        while (got < len) {
            ssize_t n = read(fd, buf + got, len - got);
            if (n > 0) {
                got += (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        close(fd);
        if (got == len) {
            static const char hex[] = "0123456789abcdef";
            for (size_t i = 0; i < len; i++) {
                secret[i * 2] = hex[buf[i] >> 4];
                secret[i * 2 + 1] = hex[buf[i] & 0x0F];
            }
            secret[len * 2] = '\0';
            return secret;
        }
    }
#ifdef __wasi__
    /* WASI preview1 has no /dev/urandom preopened by default, but
     * wasi-libc maps getentropy() onto __wasi_random_get. */
    unsigned char *wbuf CWIST_DEFER_FREE = cwist_alloc(len);
    if (wbuf && getentropy(wbuf, len) == 0) {
        static const char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < len; i++) {
            secret[i * 2] = hex[wbuf[i] >> 4];
            secret[i * 2 + 1] = hex[wbuf[i] & 0x0F];
        }
        secret[len * 2] = '\0';
        return secret;
    }
#endif
#ifdef CWIST_BAREMETAL
    unsigned char *pbuf CWIST_DEFER_FREE = cwist_alloc(len);
    if (pbuf && cwist_port_entropy(pbuf, len) == 0) {
        static const char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < len; i++) {
            secret[i * 2] = hex[pbuf[i] >> 4];
            secret[i * 2 + 1] = hex[pbuf[i] & 0x0F];
        }
        secret[len * 2] = '\0';
        return secret;
    }
#endif
#ifdef __EMSCRIPTEN__
    if (fd < 0 && cwist_session_entropy_js(secret, (int)len) == 1) return secret;
#endif
    cwist_free(secret);
    return NULL;
}

/**
 * @brief Enable signed session cookies for an app.
 * Installs or replaces the app's session secret. If secret is NULL or
 * empty, a random secret is generated. Also applies the default cookie
 * name and max age when they have not been set.
 * @param app Application to configure; must not be NULL.
 * @param secret HMAC secret, or NULL/empty to generate one.
 * @return 0 on success.
 * @retval -1 if app is NULL or the secret could not be set.
 */
static pthread_mutex_t g_session_config_lock = PTHREAD_MUTEX_INITIALIZER;

static int app_use_session_locked(cwist_app *app, const char *secret) {
    /* Handle self-aliasing: if secret points to app->session_secret, it is already active */
    if (secret && app->session_secret && secret == app->session_secret) {
        if (!app->session_name) {
            char *def_name = cwist_strdup(CWIST_SESSION_DEFAULT_NAME);
            if (!def_name) return -1;
            cwist_gc_scope_disown(def_name);
            app->session_name = def_name;
        }
        if (app->session_max_age <= 0) app->session_max_age = CWIST_SESSION_DEFAULT_MAX_AGE;
        return 0;
    }

    char *new_secret = NULL;
    if (secret && *secret) {
        new_secret = cwist_strdup(secret);
    } else {
        new_secret = generate_secret(32);
    }
    if (!new_secret) return -1;

    char *new_name = NULL;
    if (!app->session_name) {
        new_name = cwist_strdup(CWIST_SESSION_DEFAULT_NAME);
        if (!new_name) {
            cwist_free(new_secret);
            return -1;
        }
    }

    cwist_gc_scope_disown(new_secret);
    if (new_name) cwist_gc_scope_disown(new_name);
    if (app->session_secret) cwist_free(app->session_secret);
    app->session_secret = new_secret;
    if (new_name) {
        app->session_name = new_name;
    }
    if (app->session_max_age <= 0) app->session_max_age = CWIST_SESSION_DEFAULT_MAX_AGE;
    return 0;
}

int cwist_app_use_session(cwist_app *app, const char *secret) {
    if (!app) return -1;
    pthread_mutex_lock(&g_session_config_lock);
    int rc = app_use_session_locked(app, secret);
    pthread_mutex_unlock(&g_session_config_lock);
    return rc;
}

/**
 * @brief Set the session cookie name for an app.
 * Replaces any previously set name. No-op if app or name is NULL.
 * @param app Application to configure.
 * @param name Cookie name; copied internally.
 */
void cwist_app_set_session_name(cwist_app *app, const char *name) {
    if (!app || !name) return;
    pthread_mutex_lock(&g_session_config_lock);
    /* Keep the current name if the copy fails rather than leave it NULL. */
    char *copy = cwist_strdup(name);
    if (!copy) {
        pthread_mutex_unlock(&g_session_config_lock);
        return;
    }
    cwist_gc_scope_disown(copy);
    if (app->session_name) cwist_free(app->session_name);
    app->session_name = copy;
    pthread_mutex_unlock(&g_session_config_lock);
}

/**
 * @brief Set the session cookie lifetime in seconds.
 * No-op if app is NULL or seconds is not positive.
 * @param app Application to configure.
 * @param seconds Cookie max age in seconds; must be > 0.
 */
void cwist_app_set_session_max_age(cwist_app *app, int seconds) {
    if (!app || seconds <= 0) return;
    pthread_mutex_lock(&g_session_config_lock);
    app->session_max_age = seconds;
    pthread_mutex_unlock(&g_session_config_lock);
}

/* --- JSON serialization helpers ----------------------------------------- */

typedef struct {
    cJSON *json;
    bool ok;
} json_ctx_t;

/**
 * @brief query_map_foreach callback that adds one string key/value pair to
 * the cJSON object held in a json_ctx_t. NULL values are stored as "".
 * @param key Map key.
 * @param value Map value, or NULL.
 * @param ctx Pointer to a json_ctx_t.
 */
static void add_to_json(const char *key, const char *value, void *ctx) {
    json_ctx_t *jctx = ctx;
    if (!cJSON_AddStringToObject(jctx->json, key, value ? value : "")) jctx->ok = false;
}

/* --- Session load/save -------------------------------------------------- */

/**
 * @brief Verify the HMAC-SHA256 signature of a base64-encoded cookie
 * payload against the app secret.
 * @param app App whose session_secret is the HMAC key.
 * @param payload_b64 Base64-encoded payload to authenticate.
 * @param sig_b64 Base64-encoded 32-byte HMAC signature.
 * @return true if the signature matches (compared in constant time),
 * false otherwise.
 */
static bool verify_signature(cwist_app *app, const char *payload_b64, const char *sig_b64) {
    uint8_t sig[32];
    if (base64_decode(sig_b64, sig, sizeof(sig)) != 32) return false;
    uint8_t expected[32];
    pthread_mutex_lock(&g_session_config_lock);
    bool hmac_ok =
        app->session_secret && session_hmac_sha256(app->session_secret, strlen(app->session_secret),
                                                   payload_b64, strlen(payload_b64), expected);
    pthread_mutex_unlock(&g_session_config_lock);
    if (!hmac_ok) {
        return false;
    }
#if !defined(CWIST_PLATFORM_HOSTED)
    /* No OpenSSL on WASM: use a portable constant-time loop. */
    unsigned int diff = 0;
    for (size_t i = 0; i < 32; i++) diff |= sig[i] ^ expected[i];
    return diff == 0;
#else
    return CRYPTO_memcmp(sig, expected, 32) == 0;
#endif
}

/**
 * @brief Parse a base64-encoded session cookie payload into a query map.
 * Payloads larger than 8192 bytes (base64) are rejected.
 * @param payload_b64 Base64-encoded JSON object of string key/value pairs.
 * @return New query map on success (possibly empty), NULL if decoding,
 * JSON parsing, or allocation fails. Caller owns the returned map.
 */
static cwist_query_map *parse_payload(const char *payload_b64, time_t *expires_at,
                                      char **session_id) {
    *session_id = NULL;
    uint8_t payload[8192];
    int len = base64_decode(payload_b64, payload, sizeof(payload) - 1);
    if (len < 0) return NULL;
    payload[len] = '\0';
    cJSON *json = cJSON_ParseWithOpts((const char *)payload, NULL, true);
    if (!json || !cJSON_IsObject(json)) {
        cJSON_Delete(json);
        return NULL;
    }
    cJSON *exp = cJSON_GetObjectItemCaseSensitive(json, "__cwist_exp");
    if (!cJSON_IsNumber(exp) || !cwist_number_double_is_finite(exp->valuedouble) ||
        exp->valuedouble < 1 || exp->valuedouble > 9007199254740991.0) {
        cJSON_Delete(json);
        return NULL;
    }
    time_t expires = (time_t)exp->valuedouble;
    if ((double)expires != exp->valuedouble || expires <= time(NULL)) {
        cJSON_Delete(json);
        return NULL;
    }
    cJSON *jti = cJSON_GetObjectItemCaseSensitive(json, "__cwist_jti");
    if (jti && (!cJSON_IsString(jti) || !jti->valuestring || !*jti->valuestring)) {
        cJSON_Delete(json);
        return NULL;
    }
    cwist_query_map *map = cwist_query_map_create();
    if (!map) {
        cJSON_Delete(json);
        return NULL;
    }
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, json) {
        if (cJSON_IsString(item) && item->string && item->valuestring &&
            strcmp(item->string, "__cwist_exp") != 0 && strcmp(item->string, "__cwist_jti") != 0) {
            cwist_query_map_set(map, item->string, item->valuestring);
        }
    }
    if (jti) {
        *session_id = cwist_strdup(jti->valuestring);
        if (!*session_id) {
            cwist_query_map_destroy(map);
            cJSON_Delete(json);
            return NULL;
        }
    }
    cJSON_Delete(json);
    *expires_at = expires;
    return map;
}

static void revocation_free(session_revocation *entry) {
    if (!entry) return;
    cwist_free(entry->signature);
    cwist_free(entry->session_id);
    cwist_free(entry);
}

static size_t revocation_bucket(const cwist_app *app, const char *key) {
    /* FNV-1a over the key, seeded per process and mixed with the app so two
     * apps sharing a key land apart. Keys are HMAC outputs or random ids
     * the server issued, so an attacker cannot aim them at one bucket. */
    uint64_t h = 1469598103934665603ULL ^ g_revocations.seed;
    uintptr_t a = (uintptr_t)app;
    for (size_t i = 0; i < sizeof(a); i++) {
        h ^= (uint8_t)(a >> (8 * i));
        h *= 1099511628211ULL;
    }
    for (const unsigned char *p = (const unsigned char *)key; *p; p++) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    h ^= h >> 29;
    return (size_t)h & (g_revocations.nbuckets - 1);
}

static void revocation_chain_unlink(session_revocation *entry) {
    if (entry->session_id) {
        session_revocation **link =
            &g_revocations.by_id[revocation_bucket(entry->app, entry->session_id)];
        while (*link && *link != entry) link = &(*link)->next_id;
        if (*link) *link = entry->next_id;
    }
    if (entry->signature) {
        session_revocation **link =
            &g_revocations.by_sig[revocation_bucket(entry->app, entry->signature)];
        while (*link && *link != entry) link = &(*link)->next_sig;
        if (*link) *link = entry->next_sig;
    }
    entry->next_id = NULL;
    entry->next_sig = NULL;
}

static void revocation_chain_link(session_revocation *entry) {
    entry->next_id = NULL;
    entry->next_sig = NULL;
    if (entry->session_id) {
        size_t b = revocation_bucket(entry->app, entry->session_id);
        entry->next_id = g_revocations.by_id[b];
        g_revocations.by_id[b] = entry;
    }
    if (entry->signature) {
        size_t b = revocation_bucket(entry->app, entry->signature);
        entry->next_sig = g_revocations.by_sig[b];
        g_revocations.by_sig[b] = entry;
    }
}

static void revocation_heap_swap(size_t i, size_t j) {
    session_revocation *tmp = g_revocations.heap[i];
    g_revocations.heap[i] = g_revocations.heap[j];
    g_revocations.heap[j] = tmp;
    g_revocations.heap[i]->heap_index = i;
    g_revocations.heap[j]->heap_index = j;
}

static void revocation_heap_up(size_t i) {
    while (i > 0) {
        size_t parent = (i - 1) / 2;
        if (g_revocations.heap[parent]->expires_at <= g_revocations.heap[i]->expires_at) break;
        revocation_heap_swap(i, parent);
        i = parent;
    }
}

static void revocation_heap_down(size_t i) {
    for (;;) {
        size_t smallest = i;
        size_t l = 2 * i + 1;
        size_t r = l + 1;
        if (l < g_revocations.count &&
            g_revocations.heap[l]->expires_at < g_revocations.heap[smallest]->expires_at)
            smallest = l;
        if (r < g_revocations.count &&
            g_revocations.heap[r]->expires_at < g_revocations.heap[smallest]->expires_at)
            smallest = r;
        if (smallest == i) return;
        revocation_heap_swap(i, smallest);
        i = smallest;
    }
}

/* Take @p entry out of the heap and both chains and free it. */
static void revocation_remove(session_revocation *entry) {
    size_t i = entry->heap_index;
    revocation_chain_unlink(entry);
    g_revocations.count--;
    if (i != g_revocations.count) {
        g_revocations.heap[i] = g_revocations.heap[g_revocations.count];
        g_revocations.heap[i]->heap_index = i;
        revocation_heap_down(i);
        revocation_heap_up(i);
    }
    g_revocations.heap[g_revocations.count] = NULL;
    revocation_free(entry);
}

static void revocation_prune_expired(time_t now) {
    while (g_revocations.count > 0 && g_revocations.heap[0]->expires_at <= now)
        revocation_remove(g_revocations.heap[0]);
}

/* Resize both bucket arrays to @p nbuckets (a power of two) and rehash. */
static bool revocation_rehash(size_t nbuckets) {
    session_revocation **by_id = cwist_alloc_array(nbuckets, sizeof(*by_id));
    session_revocation **by_sig = cwist_alloc_array(nbuckets, sizeof(*by_sig));
    if (!by_id || !by_sig) {
        cwist_free(by_id);
        cwist_free(by_sig);
        return false;
    }
    cwist_gc_scope_disown(by_id);
    cwist_gc_scope_disown(by_sig);
    memset(by_id, 0, nbuckets * sizeof(*by_id));
    memset(by_sig, 0, nbuckets * sizeof(*by_sig));
    cwist_free(g_revocations.by_id);
    cwist_free(g_revocations.by_sig);
    g_revocations.by_id = by_id;
    g_revocations.by_sig = by_sig;
    g_revocations.nbuckets = nbuckets;
    for (size_t i = 0; i < g_revocations.count; i++) revocation_chain_link(g_revocations.heap[i]);
    return true;
}

static void revocation_reset_storage_if_empty(void) {
    if (g_revocations.count != 0) return;
    cwist_free(g_revocations.by_id);
    cwist_free(g_revocations.by_sig);
    cwist_free(g_revocations.heap);
    g_revocations.by_id = NULL;
    g_revocations.by_sig = NULL;
    g_revocations.heap = NULL;
    g_revocations.nbuckets = 0;
    g_revocations.heap_cap = 0;
}

/* Insert @p entry, taking ownership. Called with the lock held. On
 * allocation failure the entry is freed and the revocation is lost: the
 * cookie is still cleared, only replay of a copied cookie is not blocked. */
static void revocation_insert(session_revocation *entry, time_t now) {
    revocation_prune_expired(now);
    if (entry->expires_at <= now) {
        revocation_free(entry);
        return;
    }
    if (g_revocations.seed == 0) {
        /* Keys are not attacker-chosen (see revocation_bucket), so the seed
         * only needs to differ between processes, not be unpredictable. */
        struct timespec ts = {0};
        (void)clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t seed = (uint64_t)now ^ ((uint64_t)(uintptr_t)&g_revocations << 16) ^
                        ((uint64_t)(uintptr_t)entry << 32) ^
                        ((uint64_t)ts.tv_sec ^ (uint64_t)ts.tv_nsec);
        g_revocations.seed = seed | 1;
    }
    while (g_revocations.max_entries > 0 && g_revocations.count >= g_revocations.max_entries) {
        /* Cap reached: drop the revocation that expires soonest. That one
         * protects the shortest remaining window, so evicting it trades the
         * least replay protection for bounded memory. */
        if (!g_revocations.warned_evict) {
            g_revocations.warned_evict = true;
            fprintf(stderr,
                    "[CWIST] session revocation set full (%zu entries); evicting the "
                    "soonest-expiring revocations\n",
                    g_revocations.max_entries);
        }
        revocation_remove(g_revocations.heap[0]);
    }
    if (g_revocations.count == g_revocations.heap_cap) {
        size_t cap = g_revocations.heap_cap ? g_revocations.heap_cap * 2 : 64;
        session_revocation **heap = cwist_realloc(g_revocations.heap, cap * sizeof(*heap));
        if (!heap) {
            revocation_free(entry);
            return;
        }
        cwist_gc_scope_disown(heap);
        g_revocations.heap = heap;
        g_revocations.heap_cap = cap;
    }
    if (g_revocations.nbuckets == 0 || g_revocations.count >= g_revocations.nbuckets) {
        size_t want = g_revocations.nbuckets ? g_revocations.nbuckets * 2 : 64;
        if (!revocation_rehash(want) && g_revocations.nbuckets == 0) {
            revocation_free(entry);
            return;
        }
    }
    entry->heap_index = g_revocations.count;
    g_revocations.heap[g_revocations.count++] = entry;
    revocation_heap_up(entry->heap_index);
    revocation_chain_link(entry);
}

static bool session_is_revoked(cwist_app *app, const char *signature, const char *session_id) {
    time_t now = time(NULL);
    bool revoked = false;
    pthread_mutex_lock(&g_session_revocations_lock);
    revocation_prune_expired(now);
    if (g_revocations.count > 0) {
        if (session_id) {
            for (session_revocation *e = g_revocations.by_id[revocation_bucket(app, session_id)];
                 e && !revoked; e = e->next_id) {
                revoked = e->app == app && strcmp(e->session_id, session_id) == 0;
            }
        }
        if (signature && !revoked) {
            for (session_revocation *e = g_revocations.by_sig[revocation_bucket(app, signature)];
                 e && !revoked; e = e->next_sig) {
                revoked = e->app == app && strcmp(e->signature, signature) == 0;
            }
        }
    }
    revocation_reset_storage_if_empty();
    pthread_mutex_unlock(&g_session_revocations_lock);
    return revoked;
}

void cwist_session_app_destroy(cwist_app *app) {
    pthread_mutex_lock(&g_session_revocations_lock);
    /* Compact the heap array, then rebuild the heap order and the chains:
     * O(n) for an app teardown instead of one removal per entry. */
    size_t kept = 0;
    for (size_t i = 0; i < g_revocations.count; i++) {
        session_revocation *entry = g_revocations.heap[i];
        if (entry->app == app) {
            revocation_free(entry);
            continue;
        }
        entry->heap_index = kept;
        g_revocations.heap[kept++] = entry;
    }
    if (kept != g_revocations.count) {
        for (size_t i = kept; i < g_revocations.count; i++) g_revocations.heap[i] = NULL;
        g_revocations.count = kept;
        for (size_t i = kept / 2; i-- > 0;) revocation_heap_down(i);
        if (g_revocations.nbuckets) {
            memset(g_revocations.by_id, 0, g_revocations.nbuckets * sizeof(*g_revocations.by_id));
            memset(g_revocations.by_sig, 0, g_revocations.nbuckets * sizeof(*g_revocations.by_sig));
            for (size_t i = 0; i < kept; i++) revocation_chain_link(g_revocations.heap[i]);
        }
    }
    revocation_reset_storage_if_empty();
    pthread_mutex_unlock(&g_session_revocations_lock);
}

size_t cwist_session_revocation_count(void) {
    pthread_mutex_lock(&g_session_revocations_lock);
    size_t n = g_revocations.count;
    pthread_mutex_unlock(&g_session_revocations_lock);
    return n;
}

size_t cwist_session_revocation_set_max(size_t max_entries) {
    pthread_mutex_lock(&g_session_revocations_lock);
    size_t old = g_revocations.max_entries;
    g_revocations.max_entries = max_entries ? max_entries : CWIST_SESSION_REVOCATION_MAX;
    pthread_mutex_unlock(&g_session_revocations_lock);
    return old;
}

/* Return the effective cookie name used consistently across start, commit, and
 * delete. On HTTPS (use_ssl), names without an explicit __Host- or __Secure-
 * prefix are issued and deleted as __Host-<name>. Caller holds g_session_config_lock. */
static char *session_effective_cookie_name_locked(const cwist_app *app) {
    if (!app || !app->session_name || !app->session_name[0]) return NULL;
    const char *base = app->session_name;
    if (app->use_ssl && strncasecmp(base, "__Host-", 7) != 0 &&
        strncasecmp(base, "__Secure-", 9) != 0) {
        size_t base_len = strlen(base);
        char *host_name = cwist_alloc(7 + base_len + 1);
        if (!host_name) return NULL;
        memcpy(host_name, "__Host-", 7);
        memcpy(host_name + 7, base, base_len + 1);
        return host_name;
    }
    return cwist_strdup(base);
}

/**
 * @brief Create a session for a request, loading data from the signed
 * session cookie if present and valid. If the app has no secret yet, one
 * is generated. The session is stored in req->session.
 * @param app Application holding session configuration.
 * @param req Request to attach the session to.
 * @param res Response used for cookie parsing context.
 * @return New empty or loaded session on success, NULL on invalid
 * arguments or allocation failure. Caller must free with
 * cwist_session_destroy().
 */
cwist_session_t *cwist_session_start(cwist_app *app, cwist_http_request *req,
                                     cwist_http_response *res) {
    if (!app || !req || !res) return NULL;
    pthread_mutex_lock(&g_session_config_lock);
    if (!app->session_secret && app_use_session_locked(app, NULL) != 0) {
        pthread_mutex_unlock(&g_session_config_lock);
        return NULL;
    }
    char *cookie_name = session_effective_cookie_name_locked(app);
    char *fallback_name = NULL;
    if (cookie_name && app->session_name && strcmp(cookie_name, app->session_name) != 0) {
        fallback_name = cwist_strdup(app->session_name);
    }
    pthread_mutex_unlock(&g_session_config_lock);
    if (!cookie_name) {
        cwist_free(fallback_name);
        return NULL;
    }

    cwist_session_t *session = cwist_alloc(sizeof(*session));
    if (!session) {
        cwist_free(cookie_name);
        cwist_free(fallback_name);
        return NULL;
    }
    session->app = app;
    session->req = req;
    session->data = cwist_query_map_create();
    if (!session->data) {
        cwist_free(cookie_name);
        cwist_free(fallback_name);
        cwist_free(session);
        return NULL;
    }
    session->revocation = NULL;
    session->session_id = NULL;
    session->modified = false;
    session->invalidated = false;
    session->loaded = false;
    session->loaded_from_fallback = false;

    cwist_query_map *cookies = cwist_query_map_create();
    if (cookies) {
        for (const cwist_http_header_node *node = req->headers; node; node = node->next) {
            if (node->key && node->key->data && node->value && node->value->data &&
                strcasecmp(node->key->data, "Cookie") == 0) {
                cwist_cookie_parse(cookies, node->value->data);
            }
        }
        bool from_fallback = false;
        const char *raw = cwist_cookie_get(cookies, cookie_name);
        if (!raw && fallback_name) {
            raw = cwist_cookie_get(cookies, fallback_name);
            if (raw) from_fallback = true;
        }
        if (raw) {
            /* On OOM the cookie is treated as absent: a fresh session. */
            char *copy = cwist_strdup(raw);
            char *dot = copy ? strchr(copy, '.') : NULL;
            if (dot) {
                *dot = '\0';
                const char *signature = dot + 1;
                if (verify_signature(app, copy, signature)) {
                    time_t expires_at;
                    char *session_id = NULL;
                    cwist_query_map *loaded = parse_payload(copy, &expires_at, &session_id);
                    if (loaded && !session_is_revoked(app, signature, session_id)) {
                        session_revocation *revocation = cwist_alloc(sizeof(*revocation));
                        char *signature_copy = cwist_strdup(signature);
                        char *id_copy = session_id ? cwist_strdup(session_id) : NULL;
                        if (revocation && signature_copy && (!session_id || id_copy)) {
                            cwist_gc_scope_disown(revocation);
                            cwist_gc_scope_disown(signature_copy);
                            if (id_copy) cwist_gc_scope_disown(id_copy);
                            revocation->app = app;
                            revocation->signature = signature_copy;
                            revocation->session_id = id_copy;
                            revocation->expires_at = expires_at;
                            revocation->next_id = NULL;
                            revocation->next_sig = NULL;
                            session->revocation = revocation;
                            session->session_id = session_id;
                            session_id = NULL;
                            cwist_query_map_destroy(session->data);
                            session->data = loaded;
                            session->loaded = true;
                            session->loaded_from_fallback = from_fallback;
                        } else {
                            cwist_free(revocation);
                            cwist_free(signature_copy);
                            cwist_free(id_copy);
                        }
                    }
                    if (!session->loaded) {
                        cwist_query_map_destroy(loaded);
                    }
                    cwist_free(session_id);
                }
            }
            cwist_free(copy);
        }
        cwist_query_map_destroy(cookies);
    }

    cwist_free(cookie_name);
    cwist_free(fallback_name);
    req->session = session;
    return session;
}

/**
 * @brief Get a session value by key.
 * @param session Session returned by cwist_session_start().
 * @param key Key to look up.
 * @return Value string, or NULL if session/key is NULL or the key is not
 * set. The returned pointer is owned by the session.
 */
const char *cwist_session_get(cwist_session_t *session, const char *key) {
    if (!session || !session->data || !key) return NULL;
    return cwist_query_map_get(session->data, key);
}

/**
 * @brief Set a session value; NULL value stores an empty string. Marks the
 * session as modified so it is written back on commit.
 * @param session Session to update.
 * @param key Key to set; must not be NULL.
 * @param value Value string, or NULL to store "".
 * @return 0 on success.
 * @retval -1 if session, its data, or key is NULL.
 */
int cwist_session_set(cwist_session_t *session, const char *key, const char *value) {
    if (!session || !key || strcmp(key, "__cwist_exp") == 0 || strcmp(key, "__cwist_jti") == 0)
        return -1;
    if (!session->data) return -1;
    const char *expected = value ? value : "";
    cwist_query_map_set(session->data, key, expected);
    const char *stored = cwist_query_map_get(session->data, key);
    if (!stored || strcmp(stored, expected) != 0) return -1;
    if (session->invalidated) {
        /* Allow invalidate-then-relogin in the same request by issuing a fresh
         * session ID on commit instead of deleting the cookie. */
        session->invalidated = false;
        cwist_free(session->session_id);
        session->session_id = NULL;
    }
    session->modified = true;
    return 0;
}

/**
 * @brief Delete a key from the session. Marks the session as modified so
 * the change is written back on commit. No-op if session, its data, or key
 * is NULL.
 * @param session Session to update.
 * @param key Key to remove.
 */
void cwist_session_delete(cwist_session_t *session, const char *key) {
    if (!session || !session->data || !key) return;
    cwist_query_map_delete(session->data, key);
    session->modified = true;
}

/**
 * @brief Invalidate the session: the session cookie is expired on the next
 * commit. Marks the session as modified.
 * @param session Session to invalidate.
 */
void cwist_session_invalidate(cwist_session_t *session) {
    if (!session) return;
    if (session->revocation) {
        pthread_mutex_lock(&g_session_revocations_lock);
        revocation_insert(session->revocation, time(NULL));
        session->revocation = NULL;
        pthread_mutex_unlock(&g_session_revocations_lock);
    }
    if (session->data) {
        cwist_query_map_clear(session->data);
    }
    cwist_free(session->session_id);
    session->session_id = NULL;
    session->loaded = false;
    session->invalidated = true;
    session->modified = true;
}

/**
 * @brief Free a session and its data. Safe to call with NULL.
 * @param session Session to destroy; not usable afterwards.
 */
void cwist_session_destroy(cwist_session_t *session) {
    if (!session) return;
    revocation_free(session->revocation);
    cwist_query_map_destroy(session->data);
    cwist_free(session->session_id);
    cwist_free(session);
}

void cwist_http_async_disown_session(cwist_session_t *session) {
    if (!session || !cwist_full_gc_enabled()) return;
    cwist_http_async_disown_map(session->data);
    cwist_gc_scope_disown(session);
    /* app and req are backreferences, not session-owned allocations. */
}

cwist_session_t *cwist_session_detach(cwist_http_request *req) {
    if (!req || !req->session) return NULL;
    cwist_session_t *session = req->session;
    req->session = NULL;
    session->req = NULL;
    /* The session now outlives the unit of work that allocated it: take its
     * blocks off this thread's full-GC sweep list, as a deferred exchange
     * does for a request it keeps. */
    if (cwist_full_gc_enabled()) {
        cwist_http_async_disown_session(session);
        cwist_gc_scope_disown(session->session_id);
    }
    return session;
}

int cwist_session_commit(cwist_session_t *session, cwist_http_response *res) {
    if (!session || !res) return -1;
    /* A session that was never set, deleted from or invalidated writes no
     * cookie, so untouched responses stay cacheable and anonymous clients
     * are not handed a session (#958). */
    if (!session->modified) return 0;

    if (session->invalidated) {
        /* Delete with the attributes the cookie was set with. A __Host- or
         * __Secure- name needs Secure, and some browsers keep a cookie whose
         * deletion does not match its Path/Secure attributes (#957). */
        pthread_mutex_lock(&g_session_config_lock);
        char *del_name = session_effective_cookie_name_locked(session->app);
        char *fallback_name = NULL;
        if (session->loaded_from_fallback && del_name && session->app->session_name &&
            strcmp(del_name, session->app->session_name) != 0) {
            fallback_name = cwist_strdup(session->app->session_name);
        }
        pthread_mutex_unlock(&g_session_config_lock);
        if (!del_name) {
            cwist_free(fallback_name);
            return -1;
        }
        cwist_cookie_options del = {0};
        del.path = "/";
        del.http_only = true;
        del.secure = session->app->use_ssl;
        del.same_site = "Lax";
        int rc = cwist_cookie_delete_ex(res, del_name, &del);
        if (rc == 0 && fallback_name) {
            rc = cwist_cookie_delete_ex(res, fallback_name, &del);
        }
        cwist_free(del_name);
        cwist_free(fallback_name);
        if (rc == 0) {
            session->modified = false;
            session->loaded = false;
            session->loaded_from_fallback = false;
        }
        return rc;
    }

    if (!session->session_id) session->session_id = generate_secret(16);
    if (!session->session_id) return -1;

    pthread_mutex_lock(&g_session_config_lock);
    char *commit_name = session_effective_cookie_name_locked(session->app);
    int commit_max_age = session->app->session_max_age;
    pthread_mutex_unlock(&g_session_config_lock);
    if (!commit_name) return -1;

    json_ctx_t ctx = {.ok = true};
    ctx.json = cJSON_CreateObject();
    if (!ctx.json) {
        cwist_free(commit_name);
        return -1;
    }
    time_t expires_at = time(NULL) + commit_max_age;
    if (!cJSON_AddNumberToObject(ctx.json, "__cwist_exp", (double)expires_at) ||
        !cJSON_AddStringToObject(ctx.json, "__cwist_jti", session->session_id)) {
        cJSON_Delete(ctx.json);
        cwist_free(commit_name);
        return -1;
    }
    cwist_query_map_foreach(session->data, add_to_json, &ctx);
    if (!ctx.ok) {
        cJSON_Delete(ctx.json);
        cwist_free(commit_name);
        return -1;
    }
    char *raw = cJSON_PrintUnformatted(ctx.json);
    cJSON_Delete(ctx.json);
    if (!raw) {
        cwist_free(commit_name);
        return -1;
    }

    char *payload_b64 = session_base64_encode((const uint8_t *)raw, strlen(raw));
    cJSON_free(raw);
    if (!payload_b64) {
        cwist_free(commit_name);
        return -1;
    }
    if (strlen(payload_b64) > 8192) {
        cwist_free(payload_b64);
        cwist_free(commit_name);
        return -1;
    }

    uint8_t sig[32];
    pthread_mutex_lock(&g_session_config_lock);
    bool hmac_ok =
        session->app->session_secret &&
        session_hmac_sha256(session->app->session_secret, strlen(session->app->session_secret),
                            payload_b64, strlen(payload_b64), sig);
    pthread_mutex_unlock(&g_session_config_lock);
    if (!hmac_ok) {
        cwist_free(payload_b64);
        cwist_free(commit_name);
        return -1;
    }
    char *sig_b64 = session_base64_encode(sig, sizeof(sig));
    if (!sig_b64) {
        cwist_free(payload_b64);
        cwist_free(commit_name);
        return -1;
    }

    size_t cookie_len = strlen(payload_b64) + strlen(sig_b64) + 1;
    char *cookie_value = cwist_alloc(cookie_len + 1);
    if (cookie_value) snprintf(cookie_value, cookie_len + 1, "%s.%s", payload_b64, sig_b64);
    cwist_free(payload_b64);
    cwist_free(sig_b64);
    if (!cookie_value) {
        cwist_free(commit_name);
        return -1;
    }
    /* Browsers silently drop a cookie whose name and encoded value exceed 4096
     * bytes, so the session would be lost on the next request (#998). */
    size_t encoded_len = 0;
    for (const unsigned char *p = (const unsigned char *)cookie_value; *p; p++) {
        unsigned char c = *p;
        bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '-' || c == '_' || c == '.' || c == '~';
        encoded_len += safe ? 1 : 3;
    }
    size_t name_len = strlen(commit_name);
    if (name_len > CWIST_SESSION_MAX_COOKIE_BYTES - 1 ||
        encoded_len > CWIST_SESSION_MAX_COOKIE_BYTES - 1 - name_len) {
        fprintf(stderr, "[CWIST] session cookie too large (%zu encoded bytes); not sent\n",
                encoded_len);
        cwist_free(cookie_value);
        cwist_free(commit_name);
        return -1;
    }

    /* When a loaded legacy cookie lacked __cwist_jti, committing mints a new
     * session_id and replaces the cookie. Keep the original revocation entry
     * (signature + original expiry) so we can revoke it on commit rather than
     * overwriting its signature and letting the old cookie survive logout. */
    session_revocation *old_legacy =
        (session->revocation && !session->revocation->session_id) ? session->revocation : NULL;
    session_revocation *revocation = old_legacy ? NULL : session->revocation;
    bool fresh = revocation == NULL;
    if (fresh) revocation = cwist_alloc(sizeof(*revocation));
    char *signature_copy = revocation ? cwist_strdup(strstr(cookie_value, ".") + 1) : NULL;
    char *id_copy =
        revocation && !revocation->session_id ? cwist_strdup(session->session_id) : NULL;
    if (!revocation || !signature_copy || (!revocation->session_id && !id_copy)) {
        if (fresh) cwist_free(revocation);
        cwist_free(signature_copy);
        cwist_free(id_copy);
        cwist_free(cookie_value);
        cwist_free(commit_name);
        return -1;
    }
    if (fresh) {
        revocation->app = session->app;
        revocation->next_id = NULL;
        revocation->next_sig = NULL;
    }

    cwist_cookie_options opts = {0};
    opts.path = "/";
    opts.max_age_seconds = commit_max_age;
    opts.http_only = true;
    opts.secure = session->app->use_ssl;
    opts.same_site = "Lax";

    int rc = cwist_cookie_set(res, commit_name, cookie_value, &opts);
    cwist_free(cookie_value);
    cwist_free(commit_name);
    if (rc != 0) {
        if (fresh) cwist_free(revocation);
        cwist_free(signature_copy);
        cwist_free(id_copy);
        return rc;
    }

    if (old_legacy) {
        pthread_mutex_lock(&g_session_revocations_lock);
        revocation_insert(old_legacy, time(NULL));
        pthread_mutex_unlock(&g_session_revocations_lock);
    }

    if (fresh) {
        session->revocation = revocation;
        cwist_gc_scope_disown(revocation);
    } else {
        cwist_free(revocation->signature);
    }
    revocation->signature = signature_copy;
    cwist_gc_scope_disown(signature_copy);
    if (id_copy) {
        revocation->session_id = id_copy;
        cwist_gc_scope_disown(id_copy);
    }
    revocation->expires_at = expires_at;
    session->modified = false;
    session->loaded = true;
    session->loaded_from_fallback = false;
    return 0;
}

/* Middleware ------------------------------------------------------------- */

static void cwist_session_complete(cwist_async *a, void *ctx) {
    (void)ctx;
    cwist_http_request *req = cwist_async_request(a);
    if (req && req->session) {
        cwist_session_commit(req->session, cwist_async_final_response(a));
    }
}

/**
 * @brief Middleware handler: start a session for the request, run the next
 * handler, then commit the session back to the response. Skips session
 * handling when the request has no app.
 * @param req Request being served.
 * @param res Response being built.
 * @param next Next handler in the chain; always invoked.
 */
static void cwist_mw_session_handler(cwist_http_request *req, cwist_http_response *res,
                                     cwist_handler_func next) {
    cwist_app *app = req->app;
    if (!app) {
        next(req, res);
        return;
    }
    cwist_session_start(app, req, res);
    next(req, res);
    if (cwist_async_res_deferred(res)) {
        cwist_async_add_completion_hook(res->async, cwist_session_complete, NULL);
        return;
    }
    if (req->session) {
        cwist_session_commit(req->session, res);
    }
}

/**
 * @brief Create the session middleware for an app.
 * Ensures the app has a session secret, generating a random one if needed,
 * so the middleware works without a prior cwist_app_use_session() call.
 * @param app Application the middleware serves.
 * @return Middleware function that starts and commits sessions per request.
 */
cwist_middleware_func cwist_mw_session(cwist_app *app) {
    if (app) {
        pthread_mutex_lock(&g_session_config_lock);
        if (!app->session_secret) {
            app_use_session_locked(app, NULL);
        }
        pthread_mutex_unlock(&g_session_config_lock);
    }
    CWIST_UNUSED(app);
    return cwist_mw_session_handler;
}

const char *cwist_session_internal_id(const cwist_session_t *session) {
    if (!session || session->invalidated || !session->loaded || !session->session_id ||
        !session->session_id[0]) {
        return NULL;
    }
    return session->session_id;
}

int cwist_session_internal_csrf_binding(cwist_session_t *session, const char **out_binding,
                                        bool *out_authoritative) {
    if (out_binding) *out_binding = NULL;
    if (out_authoritative) *out_authoritative = false;
    if (!session) return 0;
    if (session->invalidated) {
        if (out_authoritative) *out_authoritative = true;
        return 0;
    }
    if (session->loaded || session->modified) {
        if (!session->session_id) {
            session->session_id = generate_secret(16);
            if (!session->session_id) return -1;
        }
        if (out_binding) *out_binding = session->session_id;
        if (out_authoritative) *out_authoritative = true;
    }
    return 0;
}

char *cwist_session_internal_dup_secret(const cwist_app *app) {
    if (!app) return NULL;
    pthread_mutex_lock(&g_session_config_lock);
    char *copy =
        (app->session_secret && app->session_secret[0]) ? cwist_strdup(app->session_secret) : NULL;
    pthread_mutex_unlock(&g_session_config_lock);
    return copy;
}

char *cwist_session_internal_dup_name(const cwist_app *app) {
    if (!app) return NULL;
    pthread_mutex_lock(&g_session_config_lock);
    char *copy =
        (app->session_name && app->session_name[0]) ? cwist_strdup(app->session_name) : NULL;
    pthread_mutex_unlock(&g_session_config_lock);
    return copy;
}
