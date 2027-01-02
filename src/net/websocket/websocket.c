#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cwist/net/websocket/websocket.h>
#include <cwist/net/http/http.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/seq/seq.h>
#include "../http/async_gc.h"
#include "ws_utils.h"
#include "ws_frame_validation.h"
#include "ws_tls.h"
#include "ws_deflate.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <time.h>

/**
 * @file websocket.c
 * @brief WebSocket handshake and frame transport helpers for CWIST handlers.
 */

#define WS_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

/* Per-frame payload size cap (16 MiB).  RFC 6455 allows up to 2^63 bytes per
 * frame, but allocating that blindly gives any connected client a trivial OOM
 * DoS vector.  Applications that need larger transfers should use WebSocket
 * message fragmentation (RFC 6455 section 5.4) with frames within this cap,
 * bounded in total by CWIST_WS_MAX_MESSAGE_BYTES below. */
#define CWIST_WS_MAX_PAYLOAD_BYTES ((uint64_t)(16u * 1024u * 1024u))

/* Reassembled-message size cap (64 MiB).  Each individual fragment is bounded
 * by CWIST_WS_MAX_PAYLOAD_BYTES, but a client can send many frames to grow the
 * reassembly buffer without limit.  64 MiB is a generous ceiling that stops
 * multi-fragment OOM attacks while accommodating large real-world messages. */
#define CWIST_WS_MAX_MESSAGE_BYTES ((size_t)(64u * 1024u * 1024u))

static bool ws_header_has_token(const char *value, const char *wanted) {
    size_t wanted_len = strlen(wanted);
    const char *p = value;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        if ((size_t)(end - start) == wanted_len && strncasecmp(start, wanted, wanted_len) == 0)
            return true;
        if (*p) p++;
    }
    return false;
}

static bool ws_header_list_has_token(const cwist_http_header_node *head, const char *key,
                                     const char *wanted) {
    for (const cwist_http_header_node *curr = head; curr; curr = curr->next) {
        if (curr->key && curr->key->data && strcasecmp(curr->key->data, key) == 0 &&
            curr->value && curr->value->data && ws_header_has_token(curr->value->data, wanted)) {
            return true;
        }
    }
    return false;
}

/* Number of fields named @p key (case-insensitive) in the request. */
static size_t ws_header_count(const cwist_http_header_node *head, const char *key) {
    size_t n = 0;
    for (const cwist_http_header_node *curr = head; curr; curr = curr->next)
        if (curr->key && curr->key->data && strcasecmp(curr->key->data, key) == 0) n++;
    return n;
}

static int ws_b64_value(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static bool ws_valid_handshake_key(const char *key) {
    if (strlen(key) != 24 || key[22] != '=' || key[23] != '=') return false;
    uint8_t decoded[16];
    size_t used = 0;
    for (size_t i = 0; i < 24; i += 4) {
        int a = ws_b64_value((unsigned char)key[i]);
        int b = ws_b64_value((unsigned char)key[i + 1]);
        int c = key[i + 2] == '=' ? 0 : ws_b64_value((unsigned char)key[i + 2]);
        int d = key[i + 3] == '=' ? 0 : ws_b64_value((unsigned char)key[i + 3]);
        if (a < 0 || b < 0 || c < 0 || d < 0) return false;
        if (i + 2 < 22 && (key[i + 2] == '=' || key[i + 3] == '=')) return false;
        uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) | ((uint32_t)c << 6) | (uint32_t)d;
        if (used >= sizeof(decoded)) return false;
        decoded[used++] = (uint8_t)(v >> 16);
        if (key[i + 2] != '=') {
            if (used >= sizeof(decoded)) return false;
            decoded[used++] = (uint8_t)(v >> 8);
        }
        if (key[i + 3] != '=') {
            if (used >= sizeof(decoded)) return false;
            decoded[used++] = (uint8_t)v;
        }
    }
    return used == sizeof(decoded) && (ws_b64_value((unsigned char)key[21]) & 0x0f) == 0;
}

static bool ws_reject(cwist_http_response *res, int status, const char *body) {
    res->status_code = status;
    cwist_sstring_assign(res->status_text, (char *)cwist_http_status_reason(status));
    cwist_sstring_assign(res->body, body);
    return false;
}

static bool ws_output_ok(cwist_error_t err) {
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    return ok;
}

/* Length of @p authority without a port that is the default for the
 * scheme (":80" for http, ":443" for https). */
static size_t ws_authority_len(const char *authority, size_t len, bool https) {
    const char *dflt = https ? ":443" : ":80";
    size_t dlen = strlen(dflt);
    if (len > dlen && memcmp(authority + len - dlen, dflt, dlen) == 0) return len - dlen;
    return len;
}

/* Same-origin check (RFC 6454 section 5): the Origin's scheme is the
 * request's own (https on a TLS connection, http otherwise), and its host
 * and port equal the request's Host, with the scheme's default port
 * (80, 443) omitted on either side. */
bool cwist_ws_internal_origin_matches_host(const char *origin, const char *host, bool tls) {
    if (!origin || !host) return false;
    bool https;
    const char *auth;
    if (strncasecmp(origin, "http://", 7) == 0) {
        https = false;
        auth = origin + 7;
    } else if (strncasecmp(origin, "https://", 8) == 0) {
        https = true;
        auth = origin + 8;
    } else {
        return false; /* "null" and non-HTTP origins never match */
    }
    if (https != tls) return false;
    size_t alen = strlen(auth);
    if (alen == 0 || memchr(auth, '/', alen) || memchr(auth, '@', alen)) return false;
    size_t hlen = strlen(host);
    while (hlen > 0 && (host[hlen - 1] == ' ' || host[hlen - 1] == '\t')) hlen--;
    while (hlen > 0 && (*host == ' ' || *host == '\t')) {
        host++;
        hlen--;
    }
    if (hlen == 0) return false;
    alen = ws_authority_len(auth, alen, https);
    hlen = ws_authority_len(host, hlen, https);
    return alen == hlen && strncasecmp(auth, host, alen) == 0;
}

/* CWIST_WS_ALLOWED_ORIGINS: the process-wide allow-list for upgrades that
 * carry no list of their own (app routes without cwist_app_ws_allow_origins(),
 * graphql-ws, direct cwist_websocket_upgrade() calls). Read once. */
static char **g_ws_env_origins;
static size_t g_ws_env_origin_count;
static bool g_ws_env_origins_set;
static pthread_once_t g_ws_env_origins_once = PTHREAD_ONCE_INIT;

static void ws_env_origins_load(void) {
    const char *env = getenv("CWIST_WS_ALLOWED_ORIGINS");
    if (!env || !*env) return;
    size_t cap = 1;
    for (const char *c = env; *c; c++)
        if (*c == ',') cap++;
    char **list = (char **)cwist_alloc_array(cap, sizeof(char *));
    /* Out of memory: an empty list, which accepts no Origin, rather than
     * falling back to a looser default. */
    g_ws_env_origins_set = true;
    if (!list) return;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(list);
    size_t n = 0;
    const char *p = env;
    while (*p) {
        const char *comma = strchr(p, ',');
        const char *e = comma ? comma : p + strlen(p);
        const char *b = p;
        while (b < e && (*b == ' ' || *b == '\t')) b++;
        const char *t = e;
        while (t > b && (t[-1] == ' ' || t[-1] == '\t')) t--;
        if (t > b) {
            char *item = (char *)cwist_alloc((size_t)(t - b) + 1);
            if (item) {
                memcpy(item, b, (size_t)(t - b));
                item[t - b] = '\0';
                if (cwist_full_gc_enabled()) cwist_gc_scope_disown(item);
                list[n++] = item;
            }
        }
        p = comma ? comma + 1 : e;
    }
    g_ws_env_origins = list;
    g_ws_env_origin_count = n;
}

/* Origin check of one upgrade (RFC 6455 section 10.2).
 *
 * With a list (the caller's, else CWIST_WS_ALLOWED_ORIGINS): "*" accepts
 * anything, otherwise the Origin must be present and match an entry.
 *
 * Without any list (the default): a request with an Origin must be
 * same-origin, and a request without one is accepted. Browsers send Origin
 * on every WebSocket handshake (RFC 6455 section 4.1, item 8), and a browser
 * is how a foreign page reaches the server with the user's cookies, so the
 * check stops cross-site WebSocket hijacking. Clients that send no Origin
 * (CLI tools, server-to-server) are not browsers and attach no ambient
 * credentials on a page's behalf; refusing them would break them without
 * stopping any browser attack. */
static bool ws_origin_allowed(const cwist_http_request *req, const char *const *allowed_origins,
                              size_t origin_count, bool tls) {
    const char *origin = cwist_http_header_get(req->headers, "Origin");
    if (!allowed_origins) {
        pthread_once(&g_ws_env_origins_once, ws_env_origins_load);
        if (!g_ws_env_origins_set) {
            if (!origin) return true;
            return cwist_ws_internal_origin_matches_host(
                origin, cwist_http_header_get(req->headers, "Host"), tls);
        }
        allowed_origins = (const char *const *)g_ws_env_origins;
        origin_count = allowed_origins ? g_ws_env_origin_count : 0;
    }
    for (size_t i = 0; i < origin_count; i++)
        if (allowed_origins[i] && strcmp(allowed_origins[i], CWIST_WS_ORIGIN_ANY) == 0)
            return true;
    if (!origin) return false;
    for (size_t i = 0; i < origin_count; i++) {
        if (!allowed_origins[i]) continue;
        if (strcmp(allowed_origins[i], CWIST_WS_ORIGIN_SAME) == 0) {
            if (cwist_ws_internal_origin_matches_host(
                    origin, cwist_http_header_get(req->headers, "Host"), tls))
                return true;
        } else if (strcmp(origin, allowed_origins[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* Shared body of the upgrade-response builders. With @p carry the deflate
 * decision is returned to the caller, which builds the connection itself;
 * without it the decision goes to the fd-keyed pending table for the
 * reactor/graphql attach paths (#1507). */
static bool ws_upgrade_response_common(cwist_http_request *req, cwist_http_response *res,
                                       const cwist_ws_upgrade_policy *policy,
                                       ws_deflate_negotiation *carry) {
    const char *const *allowed_origins = policy ? policy->allowed_origins : NULL;
    size_t origin_count = policy ? policy->origin_count : 0;
    if (carry) memset(carry, 0, sizeof(*carry));
    if (!req || !res || req->method != CWIST_HTTP_GET || !req->version || !req->version->data ||
        strncmp(req->version->data, "HTTP/", 5) != 0)
        return false;
    unsigned int major = 0, minor = 0;
    char trailing = 0;
    if (sscanf(req->version->data + 5, "%u.%u%c", &major, &minor, &trailing) != 2 || major < 1 ||
        (major == 1 && minor < 1))
        return false;

    /* RFC 6455 sections 11.3.1 and 11.3.5: Sec-WebSocket-Key and
     * Sec-WebSocket-Version MUST NOT appear more than once in a request, and
     * section 4.2.1 has the server answer such a handshake with an error
     * instead of picking one of the copies. */
    if (ws_header_count(req->headers, "Sec-WebSocket-Key") > 1 ||
        ws_header_count(req->headers, "Sec-WebSocket-Version") > 1)
        return false;
    if (ws_header_count(req->headers, "Origin") > 1 ||
        ws_header_count(req->headers, "Host") > 1)
        return ws_reject(res, CWIST_HTTP_BAD_REQUEST, "Duplicate Origin or Host Header");
    char *key = cwist_http_header_get(req->headers, "Sec-WebSocket-Key");

    if (!key) return false;
    if (!ws_header_list_has_token(req->headers, "Connection", "Upgrade")) return false;
    if (!ws_header_list_has_token(req->headers, "Upgrade", "websocket")) return false;
    if (!ws_valid_handshake_key(key)) return false;

    char *ws_version = cwist_http_header_get(req->headers, "Sec-WebSocket-Version");
    if (!ws_version || strcmp(ws_version, "13") != 0) {
        /* RFC 6455 section 4.2.2 names the supported version; RFC 9110
         * section 15.5.22 requires Upgrade in a 426, and section 7.8 the
         * matching "upgrade" connection option. */
        cwist_http_header_add(&res->headers, "Sec-WebSocket-Version", "13");
        cwist_http_header_add(&res->headers, "Upgrade", "websocket");
        cwist_http_header_add(&res->headers, "Connection", "Upgrade");
        return ws_reject(res, CWIST_HTTP_UPGRADE_REQUIRED, "WebSocket Upgrade Required");
    }
    /* The request's scheme: https on a TLS connection. A TLS-terminating
     * proxy in front makes the request plain; CWIST has no trusted-proxy
     * setting, so X-Forwarded-Proto and Forwarded are never consulted. */
    bool tls = req->https_conn != NULL || (policy && policy->tls);
    if (!ws_origin_allowed(req, allowed_origins, origin_count, tls))
        return ws_reject(res, CWIST_HTTP_FORBIDDEN, "WebSocket Origin Forbidden");

    char combined_key[512];
    snprintf(combined_key, sizeof(combined_key), "%s%s", key, WS_GUID);

    uint8_t hash[20];
    sha1((uint8_t *)combined_key, strlen(combined_key), hash);

    size_t accept_len;
    char *accept_key = base64_encode(hash, 20, &accept_len);
    if (!accept_key) return false;

    res->status_code = 101;
    bool ok = ws_output_ok(cwist_sstring_assign(res->status_text, "Switching Protocols")) &&
              ws_output_ok(cwist_http_header_add(&res->headers, "Upgrade", "websocket")) &&
              ws_output_ok(cwist_http_header_add(&res->headers, "Connection", "Upgrade")) &&
              ws_output_ok(cwist_http_header_add(&res->headers, "Sec-WebSocket-Accept", accept_key));

    cwist_free(accept_key);

    /* RFC 7692: negotiate permessage-deflate from the client's offer and echo
     * the outcome in the handshake response. The extension is advertised only
     * once the decision is safely handed to the connection-creation path:
     * a 101 that offers deflate to a connection without a codec makes the
     * client's first compressed frame fail with 1002 (#1507). */
    ws_deflate_negotiation neg;
    ws_deflate_negotiate_request(req, &neg);
    if (policy && policy->no_deflate) neg.enabled = false; /* route opted out (#1587) */
    if (ok && neg.enabled && !carry && !ws_deflate_pending_set(req->client_fd, &neg))
        neg.enabled = false;
    if (ok && neg.enabled &&
        !ws_output_ok(cwist_http_header_add(&res->headers, "Sec-WebSocket-Extensions", neg.response)))
        ok = false;

    if (!ok) {
        if (!carry) ws_deflate_pending_clear(req->client_fd);
        return ws_reject(res, CWIST_HTTP_INTERNAL_ERROR, "WebSocket Upgrade Failed");
    }

    if (carry) {
        *carry = neg;
    } else if (!neg.enabled) {
        /* Record "not negotiated" too, so a reused fd never inherits a
         * stale offer from an earlier handshake. If this store fails the fd
         * has no entry at all, which reads the same. */
        ws_deflate_pending_set(req->client_fd, &neg);
    }
    return true;
}

bool cwist_websocket_upgrade_response_ex(cwist_http_request *req, cwist_http_response *res,
                                         const char *const *allowed_origins, size_t origin_count) {
    const cwist_ws_upgrade_policy policy = {.allowed_origins = allowed_origins,
                                            .origin_count = origin_count};
    return ws_upgrade_response_common(req, res, &policy, NULL);
}

bool cwist_ws_internal_upgrade_response_parked(cwist_http_request *req, cwist_http_response *res,
                                               const cwist_ws_upgrade_policy *policy) {
    return ws_upgrade_response_common(req, res, policy, NULL);
}

bool cwist_ws_internal_upgrade_response(cwist_http_request *req, cwist_http_response *res,
                                        const cwist_ws_upgrade_policy *policy,
                                        ws_deflate_negotiation *neg) {
    if (!neg) return false;
    if (req) {
        /* An earlier validation-only call (the app checks the request before
         * upgrading) may have parked a decision for this fd. */
        ws_deflate_pending_clear(req->client_fd);
    }
    return ws_upgrade_response_common(req, res, policy, neg);
}

void cwist_ws_internal_forget_upgrade(int fd) {
    ws_deflate_pending_clear(fd);
}

bool cwist_websocket_upgrade_response(cwist_http_request *req, cwist_http_response *res) {
    return cwist_websocket_upgrade_response_ex(req, res, NULL, 0);
}

/* --- TLS bindings (wss) ---------------------------------------------------
 * cwist_websocket's layout is part of the frozen v4 API, so a connection on a
 * TLS transport is mapped to its transport here instead of in the struct.
 * Plain connections never touch the table: g_ws_tls_count is 0 until the
 * first TLS upgrade. */
typedef struct ws_tls_binding {
    const cwist_websocket *ws;
    void *tls;
    const cwist_ws_tls_ops *ops;
    struct ws_tls_binding *next;
} ws_tls_binding;

#define WS_TLS_BUCKETS 256u
static ws_tls_binding *g_ws_tls[WS_TLS_BUCKETS];
static pthread_mutex_t g_ws_tls_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint g_ws_tls_count;

static unsigned ws_tls_bucket(const cwist_websocket *ws) {
    uintptr_t p = (uintptr_t)ws;
    return (unsigned)((p >> 4) ^ (p >> 12)) % WS_TLS_BUCKETS;
}

bool cwist_ws_internal_bind_tls(const cwist_websocket *ws, void *tls,
                                const cwist_ws_tls_ops *ops) {
    ws_tls_binding *b = (ws_tls_binding *)cwist_alloc(sizeof(*b));
    if (!b) return false;
    b->ws = ws;
    b->tls = tls;
    b->ops = ops;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(b);
    unsigned i = ws_tls_bucket(ws);
    pthread_mutex_lock(&g_ws_tls_lock);
    b->next = g_ws_tls[i];
    g_ws_tls[i] = b;
    atomic_fetch_add(&g_ws_tls_count, 1);
    pthread_mutex_unlock(&g_ws_tls_lock);
    return true;
}

static void ws_tls_unbind(const cwist_websocket *ws) {
    if (atomic_load(&g_ws_tls_count) == 0) return;
    unsigned i = ws_tls_bucket(ws);
    ws_tls_binding *found = NULL;
    pthread_mutex_lock(&g_ws_tls_lock);
    for (ws_tls_binding **pp = &g_ws_tls[i]; *pp; pp = &(*pp)->next) {
        if ((*pp)->ws == ws) {
            found = *pp;
            *pp = found->next;
            atomic_fetch_sub(&g_ws_tls_count, 1);
            break;
        }
    }
    pthread_mutex_unlock(&g_ws_tls_lock);
    cwist_free(found);
}

/* The transport of @p ws, or NULL for a plain socket. */
static const cwist_ws_tls_ops *ws_tls_of(const cwist_websocket *ws, void **tls) {
    if (atomic_load(&g_ws_tls_count) == 0) return NULL;
    unsigned i = ws_tls_bucket(ws);
    const cwist_ws_tls_ops *ops = NULL;
    pthread_mutex_lock(&g_ws_tls_lock);
    for (ws_tls_binding *b = g_ws_tls[i]; b; b = b->next) {
        if (b->ws == ws) {
            *tls = b->tls;
            ops = b->ops;
            break;
        }
    }
    pthread_mutex_unlock(&g_ws_tls_lock);
    return ops;
}

/* --- Upgrade request of a blocking connection ------------------------------
 * cwist_websocket's layout is frozen, so the copy of the upgrade request a
 * handler reads through cwist_websocket_request() is kept in a table keyed
 * by the connection, like the TLS bindings above. */
typedef struct ws_req_binding {
    const cwist_websocket *ws;
    cwist_http_request *req;
    struct ws_req_binding *next;
} ws_req_binding;

static ws_req_binding *g_ws_req[WS_TLS_BUCKETS];
static pthread_mutex_t g_ws_req_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint g_ws_req_count;

bool cwist_ws_internal_bind_request(const cwist_websocket *ws, cwist_http_request *req) {
    ws_req_binding *b = ws && req ? (ws_req_binding *)cwist_alloc(sizeof(*b)) : NULL;
    if (!b) {
        cwist_http_request_destroy(req);
        return false;
    }
    b->ws = ws;
    b->req = req;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(b);
    unsigned i = ws_tls_bucket(ws);
    pthread_mutex_lock(&g_ws_req_lock);
    b->next = g_ws_req[i];
    g_ws_req[i] = b;
    atomic_fetch_add(&g_ws_req_count, 1);
    pthread_mutex_unlock(&g_ws_req_lock);
    return true;
}

static void ws_request_unbind(const cwist_websocket *ws) {
    if (atomic_load(&g_ws_req_count) == 0) return;
    unsigned i = ws_tls_bucket(ws);
    ws_req_binding *found = NULL;
    pthread_mutex_lock(&g_ws_req_lock);
    for (ws_req_binding **pp = &g_ws_req[i]; *pp; pp = &(*pp)->next) {
        if ((*pp)->ws == ws) {
            found = *pp;
            *pp = found->next;
            atomic_fetch_sub(&g_ws_req_count, 1);
            break;
        }
    }
    pthread_mutex_unlock(&g_ws_req_lock);
    if (found) {
        cwist_http_request_destroy(found->req);
        cwist_free(found);
    }
}

const cwist_http_request *cwist_websocket_request(const cwist_websocket *ws) {
    if (!ws || atomic_load(&g_ws_req_count) == 0) return NULL;
    unsigned i = ws_tls_bucket(ws);
    const cwist_http_request *req = NULL;
    pthread_mutex_lock(&g_ws_req_lock);
    for (ws_req_binding *b = g_ws_req[i]; b; b = b->next) {
        if (b->ws == ws) {
            req = b->req;
            break;
        }
    }
    pthread_mutex_unlock(&g_ws_req_lock);
    return req;
}

static bool ws_copy_sstring(cwist_sstring **dst, const cwist_sstring *src) {
    *dst = cwist_sstring_create();
    if (!*dst) return false;
    if (!src || !src->data || src->size == 0) return true;
    return ws_output_ok(cwist_sstring_assign_len(*dst, src->data, src->size));
}

static void ws_copy_param(const char *key, const char *value, void *ctx) {
    cwist_query_map_set((cwist_query_map *)ctx, key, value);
}

static bool ws_copy_params(cwist_query_map **dst, cwist_query_map *src) {
    if (!src) return true;
    *dst = cwist_query_map_create();
    if (!*dst) return false;
    cwist_query_map_foreach(src, ws_copy_param, *dst);
    return true;
}

cwist_http_request *cwist_ws_internal_request_copy(const cwist_http_request *req) {
    if (!req) return NULL;
    /* Heap only, no arena: the copy lives as long as the connection and may
     * be released on another thread than the one that made it. */
    cwist_http_request *c = (cwist_http_request *)cwist_alloc(sizeof(*c));
    if (!c) return NULL;
    memset(c, 0, sizeof(*c));
    c->method = req->method;
    c->client_fd = -1;
    c->app = req->app;
    c->db = req->db;
    c->upgraded = true;
    c->stream_id = req->stream_id;
    c->endpoint_opts = req->endpoint_opts;
    bool ok = ws_copy_sstring(&c->path, req->path) && ws_copy_sstring(&c->query, req->query) &&
              ws_copy_sstring(&c->version, req->version) && ws_copy_sstring(&c->body, NULL) &&
              ws_copy_params(&c->query_params, req->query_params) &&
              ws_copy_params(&c->path_params, req->path_params);
    for (const cwist_http_header_node *h = req->headers; ok && h; h = h->next) {
        if (!h->key || !h->key->data || !h->value) continue;
        ok = ws_output_ok(cwist_http_header_add(&c->headers, h->key->data,
                                                h->value->data ? h->value->data : ""));
    }
    if (!ok) {
        cwist_http_request_destroy(c);
        return NULL;
    }
    if (cwist_full_gc_enabled()) {
        cwist_http_async_disown_string(c->path);
        cwist_http_async_disown_string(c->query);
        cwist_http_async_disown_string(c->version);
        cwist_http_async_disown_string(c->body);
        cwist_http_async_disown_map(c->query_params);
        cwist_http_async_disown_map(c->path_params);
        cwist_http_async_disown_headers(c->headers);
        cwist_gc_scope_disown(c);
    }
    return c;
}

/* --- Blocking timeouts and keepalive (#1577) ------------------------------
 * A blocking connection used to wait in recv()/send() for ever, so a silent
 * or vanished peer held its handler thread for good. Reads now give up after
 * CWIST_WS_IDLE_TIMEOUT_SEC without a byte from the peer, a send gives up
 * after CWIST_WS_SEND_TIMEOUT_SEC without progress, and while a read waits a
 * Ping goes out every CWIST_WS_PING_INTERVAL_SEC so a live peer (whose Pong
 * counts as traffic) is never idle. */

#define WS_KEEPALIVE_PAYLOAD CWIST_WS_KEEPALIVE_PAYLOAD
#define WS_KEEPALIVE_PAYLOAD_LEN CWIST_WS_KEEPALIVE_PAYLOAD_LEN

static int ws_env_seconds(const char *env, int dflt) {
    if (!env || !*env) return dflt;
    char *end = NULL;
    long v = strtol(env, &end, 10);
    if (end == env || *end != '\0' || v < 0 || v > 86400 * 30) return dflt;
    return (int)v;
}

/* Cached milliseconds for one knob; 0 means "no limit". */
#define WS_TIMEOUT_KNOB(fn, env, dflt)                                          \
    static int64_t fn(void) {                                                \
        static _Atomic int cached = -1;                                      \
        int v = atomic_load_explicit(&cached, memory_order_relaxed);         \
        if (v < 0) {                                                         \
            v = ws_env_seconds(env, dflt);                                   \
            atomic_store_explicit(&cached, v, memory_order_relaxed);         \
        }                                                                    \
        return (int64_t)v * 1000;                                            \
    }

WS_TIMEOUT_KNOB(ws_idle_timeout_ms, getenv("CWIST_WS_IDLE_TIMEOUT_SEC"), 300)
WS_TIMEOUT_KNOB(ws_ping_interval_ms, getenv("CWIST_WS_PING_INTERVAL_SEC"), 60)
WS_TIMEOUT_KNOB(ws_send_timeout_ms, getenv("CWIST_WS_SEND_TIMEOUT_SEC"), 30)

uint32_t cwist_ws_internal_ping_interval_sec(void) {
    return (uint32_t)(ws_ping_interval_ms() / 1000);
}

static int64_t ws_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int ws_clamp_wait(int64_t ms) {
    if (ms < 0) return 0;
    return ms > INT_MAX ? INT_MAX : (int)ms;
}

/* One plain-socket read that waits at most @p wait_ms (-1: no limit):
 * >0 bytes, 0 at end of stream, -1 on error, WS_RECV_TIMEOUT when nothing
 * arrived in time. */
static ssize_t ws_plain_recv(int fd, void *buf, size_t len, int wait_ms) {
    for (;;) {
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int rc = poll(&p, 1, wait_ms);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (rc == 0) return WS_RECV_TIMEOUT;
        ssize_t n = recv(fd, buf, len, MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return WS_RECV_TIMEOUT;
        return n;
    }
}

/* recv() on the connection's transport: >0 bytes, 0 at end of stream, -1 on
 * error or idle timeout (EINTR already retried). While it waits it sends the
 * keepalive Ping; when the idle timeout passes it sends Close 1001 and marks
 * the connection closed. */
static int64_t ws_frame_deadline(void) {
    int64_t idle_ms = ws_idle_timeout_ms();
    return idle_ms > 0 ? ws_now_ms() + idle_ms : 0;
}

static ssize_t ws_io_recv_until(cwist_websocket *ws, void *buf, size_t len, int64_t deadline) {
    void *tls = NULL;
    const cwist_ws_tls_ops *ops = ws_tls_of(ws, &tls);
    int64_t idle_ms = ws_idle_timeout_ms();
    int64_t ping_ms = ws_ping_interval_ms();
    int64_t now = ws_now_ms();
    int64_t effective_deadline = idle_ms > 0 ? (deadline > 0 ? deadline : now + idle_ms) : 0;
    int64_t next_ping = ping_ms > 0 ? now + ping_ms : 0;
    for (;;) {
        now = ws_now_ms();
        if (effective_deadline > 0 && now >= effective_deadline) {
            /* RFC 6455 section 7.4.1: 1001, the endpoint is going away. */
            static const uint8_t going_away[2] = {0x03, 0xE9};
            cwist_websocket_send(ws, CWIST_WS_FRAME_CLOSE, going_away, sizeof(going_away));
            ws->is_closed = true;
            return -1;
        }
        int wait = -1;
        if (effective_deadline > 0) wait = ws_clamp_wait(effective_deadline - now);
        if (ping_ms > 0) {
            int pw = ws_clamp_wait(next_ping - now);
            if (wait < 0 || pw < wait) wait = pw;
        }
        ssize_t n = ops ? ops->recv(tls, buf, len, wait) : ws_plain_recv(ws->fd, buf, len, wait);
        if (n != WS_RECV_TIMEOUT) return n;
        now = ws_now_ms();
        if (effective_deadline > 0 && now >= effective_deadline) {
            /* RFC 6455 section 7.4.1: 1001, the endpoint is going away. */
            static const uint8_t going_away[2] = {0x03, 0xE9};
            cwist_websocket_send(ws, CWIST_WS_FRAME_CLOSE, going_away, sizeof(going_away));
            ws->is_closed = true;
            return -1;
        }
        if (ping_ms > 0 && now >= next_ping) {
            if (cwist_websocket_send(ws, CWIST_WS_FRAME_PING,
                                     (const uint8_t *)WS_KEEPALIVE_PAYLOAD,
                                     WS_KEEPALIVE_PAYLOAD_LEN) != 0)
                return -1;
            next_ping = now + ping_ms;
        }
    }
}

void cwist_ws_internal_finish_fd(int fd) {
    if (fd < 0) return;
    shutdown(fd, SHUT_WR);
    char drain[2048];
    for (int guard = 16; guard > 0; guard--) {
        ssize_t n = recv(fd, drain, sizeof(drain), MSG_DONTWAIT);
        if (n <= 0) break;
    }
}

void cwist_ws_internal_close_fd(int fd) {
    if (fd < 0) return;
    cwist_ws_internal_finish_fd(fd);
    close(fd);
}

cwist_websocket *cwist_ws_internal_new(int fd, const ws_deflate_negotiation *neg) {
    cwist_websocket *ws = (cwist_websocket *)cwist_alloc(sizeof(cwist_websocket));
    if (!ws) return NULL;
    ws->fd = fd;
    ws->is_closed = false;
    ws->frag_buf = NULL;
    ws->frag_len = 0;
    ws->frag_cap = 0;
    ws->frag_opcode = CWIST_WS_FRAME_CONTINUATION;

    if (neg && neg->enabled) {
        ws_deflate *d = ws_deflate_create(neg);
        if (!d || !ws_deflate_bind(ws, d)) {
            if (d) ws_deflate_destroy(d);
            cwist_free(ws);
            return NULL;
        }
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(ws);
    return ws;
}

cwist_websocket *cwist_websocket_upgrade_ex(cwist_http_request *req, int client_fd,
                                            const char *const *allowed_origins,
                                            size_t origin_count) {
    const cwist_ws_upgrade_policy policy = {.allowed_origins = allowed_origins,
                                            .origin_count = origin_count};
    return cwist_ws_internal_upgrade(req, client_fd, &policy);
}

cwist_websocket *cwist_ws_internal_upgrade(cwist_http_request *req, int client_fd,
                                           const cwist_ws_upgrade_policy *policy) {
    if (!req || client_fd < 0) return NULL;

    cwist_http_response *res = cwist_http_response_create();
    if (!res) return NULL;

    /* The deflate decision travels with this call, not through the fd
     * table, so no send failure can leave an entry behind (#1507). */
    ws_deflate_negotiation neg;
    ws_deflate_pending_clear(client_fd);
    if (!cwist_ws_internal_upgrade_response(req, res, policy, &neg)) {
        if (res->status_code == CWIST_HTTP_UPGRADE_REQUIRED ||
            res->status_code == CWIST_HTTP_FORBIDDEN)
            cwist_http_send_response(client_fd, res);
        cwist_http_response_destroy(res);
        return NULL;
    }

    cwist_error_t err = cwist_http_send_response(client_fd, res);

    cwist_http_response_destroy(res);

    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    if (!ok) return NULL;

    req->upgraded = true;
    cwist_websocket *ws = cwist_ws_internal_new(client_fd, &neg);
    if (ws && !cwist_ws_internal_bind_request(ws, cwist_ws_internal_request_copy(req))) {
        cwist_websocket_destroy(ws);
        return NULL;
    }
    return ws;
}

cwist_websocket *cwist_websocket_upgrade(cwist_http_request *req, int client_fd) {
    return cwist_websocket_upgrade_ex(req, client_fd, NULL, 0);
}

/**
 * @brief Read exactly @p len bytes from the connection unless the peer closes
 * first.
 * @param ws Connection to read from (plain socket or TLS transport).
 * @param buf Destination buffer.
 * @param len Number of bytes required to complete the operation.
 * @param deadline Monotonic deadline in ms (0 for no explicit frame deadline).
 * @return Number of bytes read, or -1 when the stream cannot satisfy the request.
 */
static ssize_t read_exact(cwist_websocket *ws, void *buf, size_t len, int64_t deadline) {
    size_t total = 0;
    while (total < len) {
        ssize_t n = ws_io_recv_until(ws, (uint8_t *)buf + total, len - total, deadline);
        if (n <= 0) return -1;
        total += (size_t)n;
    }
    return (ssize_t)total;
}

/**
 * @brief Append @p len bytes of @p src to the connection's fragmented-message
 * reassembly buffer, growing it as needed.
 *
 * Doubles the buffer capacity on growth and enforces the
 * CWIST_WS_MAX_MESSAGE_BYTES total-message cap even when each individual
 * frame passed the per-frame CWIST_WS_MAX_PAYLOAD_BYTES check.  A zero-length
 * append is a no-op and always succeeds.
 *
 * @param ws WebSocket connection owning the reassembly buffer.
 * @param src Source bytes to copy (may be NULL when @p len is zero).
 * @param len Number of bytes to append.
 * @return true on success, false on allocation failure or when the message
 *         would exceed CWIST_WS_MAX_MESSAGE_BYTES.
 */
static bool ws_frag_append(cwist_websocket *ws, const uint8_t *src, size_t len) {
    if (len == 0) return true;
    /* Reject a reassembled message that exceeds the total-message cap, even
     * though each individual frame already passed the per-frame check. */
    if (ws->frag_len + len > CWIST_WS_MAX_MESSAGE_BYTES) return false;
    size_t need = ws->frag_len + len + 1; /* +1 for null terminator */
    if (need > ws->frag_cap) {
        size_t new_cap = ws->frag_cap ? ws->frag_cap * 2 : 4096;
        if (new_cap < need) new_cap = need;
        uint8_t *nb = (uint8_t *)cwist_alloc(new_cap);
        if (!nb) return false;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
        if (ws->frag_len) memcpy(nb, ws->frag_buf, ws->frag_len);
        cwist_free(ws->frag_buf);
        ws->frag_buf = nb;
        ws->frag_cap = new_cap;
    }
    memcpy(ws->frag_buf + ws->frag_len, src, len);
    ws->frag_len += len;
    return true;
}

/**
 * @brief Receive the next complete WebSocket message from a connected client.
 *
 * Transparently reassembles fragmented messages (RFC 6455 section 5.4): frames with
 * FIN=0 are buffered internally and the function blocks until the final
 * FIN=1 frame arrives, at which point the fully-assembled payload is returned
 * as a single frame.  Control frames (CLOSE, PING, PONG) are always FIN=1 and
 * are delivered immediately even when a fragmented data message is in progress.
 *
 * Client frames are required to be masked by RFC 6455, so unmasked payloads
 * are rejected.  The returned payload is null-terminated for convenience.
 *
 * @param ws WebSocket connection wrapper returned by cwist_websocket_upgrade().
 * @return Newly allocated frame, or NULL when the connection is closed or invalid.
 */
/* Fail the connection (RFC 6455 section 7.1.7): send a Close with @p code,
 * mark the connection closed so later send/receive calls refuse it, and
 * drop any half-reassembled message. Every protocol-error path ends here so
 * none of them leaves the stream mid-frame with is_closed still false
 * (#1510). */
static cwist_ws_frame *ws_fail_code(cwist_websocket *ws, uint16_t code) {
    if (!ws->is_closed) {
        uint8_t body[2] = {(uint8_t)(code >> 8), (uint8_t)(code & 0xFF)};
        cwist_websocket_send(ws, CWIST_WS_FRAME_CLOSE, body, sizeof(body));
    }
    ws->is_closed = true;
    cwist_free(ws->frag_buf);
    ws->frag_buf = NULL;
    ws->frag_len = ws->frag_cap = 0;
    ws->frag_opcode = CWIST_WS_FRAME_CONTINUATION;
    ws_deflate_set_frag_compressed(ws_deflate_get(ws), false);
    return NULL;
}

/* 1002 protocol error. */
static cwist_ws_frame *ws_fail_protocol(cwist_websocket *ws) {
    return ws_fail_code(ws, 1002);
}

cwist_ws_frame *cwist_websocket_receive(cwist_websocket *ws) {
    if (!ws || ws->is_closed) return NULL;

    while (1) {
        int64_t frame_deadline = ws_frame_deadline();
        uint8_t head[2];
        if (read_exact(ws, head, 2, frame_deadline) < 0) return NULL;

        bool fin = (head[0] & 0x80) != 0;
        cwist_ws_opcode_t opcode = head[0] & 0x0F;
        if (opcode != CWIST_WS_FRAME_CONTINUATION && opcode != CWIST_WS_FRAME_TEXT &&
            opcode != CWIST_WS_FRAME_BINARY && opcode != CWIST_WS_FRAME_CLOSE &&
            opcode != CWIST_WS_FRAME_PING && opcode != CWIST_WS_FRAME_PONG)
            return ws_fail_protocol(ws);
        bool masked = (head[1] & 0x80) != 0;
        uint64_t payload_len = head[1] & 0x7F;

        /* RFC 6455 section 5.2: RSV1..RSV3 MUST be 0 unless an extension
         * defines their meaning.  permessage-deflate (RFC 7692) reuses RSV1 on
         * the first frame of a compressed data message; RSV2/RSV3 stay
         * reserved. */
        ws_deflate *wsd = ws_deflate_get(ws);
        bool rsv1 = (head[0] & 0x40) != 0;
        if (head[0] & 0x30) return ws_fail_protocol(ws);
        if (rsv1 && (!wsd || (opcode != CWIST_WS_FRAME_TEXT && opcode != CWIST_WS_FRAME_BINARY)))
            return ws_fail_protocol(ws);
        bool final_compressed = rsv1;

        /* Client-to-server frames must be masked per RFC 6455 section 5.3. */
        if (!masked) return ws_fail_protocol(ws);

        if (payload_len == 126) {
            uint16_t len16;
            if (read_exact(ws, &len16, 2, frame_deadline) < 0) return NULL;
            payload_len = ntohs(len16);
            if (payload_len < 126) return ws_fail_protocol(ws);
        } else if (payload_len == 127) {
            uint64_t len64;
            if (read_exact(ws, &len64, 8, frame_deadline) < 0) return NULL;
            uint8_t *p = (uint8_t *)&len64;
            payload_len = ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) | ((uint64_t)p[2] << 40) |
                          ((uint64_t)p[3] << 32) | ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
                          ((uint64_t)p[6] << 8) | ((uint64_t)p[7]);
            /* RFC 6455 section 5.2: the most significant bit of a 64-bit
             * length MUST be 0; that is a protocol error (1002), checked
             * before the size limit would answer 1009. */
            if (payload_len < 65536 || (payload_len >> 63)) return ws_fail_protocol(ws);
        }

        /* Reject frames that would force a huge allocation before any payload
         * is read.  A single malicious frame with length=4 GiB costs only
         * ~14 bytes on the wire but would OOM-kill the server otherwise. */
        if (payload_len > CWIST_WS_MAX_PAYLOAD_BYTES) return ws_fail_code(ws, 1009);

        /* RFC 6455 section 5.5: control frames MUST NOT carry more than 125 bytes. */
        bool is_control_early = (opcode >= 0x8);
        if (is_control_early && payload_len > 125) return ws_fail_protocol(ws);

        uint8_t masking_key[4];
        if (read_exact(ws, masking_key, 4, frame_deadline) < 0) return NULL;

        uint8_t *payload = NULL;
        bool utf8_checked = false;
        if (payload_len > 0) {
            payload = (uint8_t *)cwist_alloc(payload_len + 1);
            if (!payload) return ws_fail_code(ws, 1011);
            /* Text payload is checked as it arrives, so invalid UTF-8 fails
             * the connection without waiting for the rest of the frame
             * (RFC 6455 section 8.1). A continuation of a text message
             * resumes from the reassembled fragments' trailing sequence. */
            bool text_stream =
                !rsv1 && !ws_deflate_frag_compressed(wsd) &&
                (opcode == CWIST_WS_FRAME_TEXT ||
                 (opcode == CWIST_WS_FRAME_CONTINUATION &&
                  ws->frag_opcode == CWIST_WS_FRAME_TEXT));
            cwist_ws_utf8_stream utf8 = {.pend_len = 0};
            if (text_stream && opcode == CWIST_WS_FRAME_CONTINUATION)
                cwist_ws_internal_utf8_stream_seed(&utf8, ws->frag_buf, ws->frag_len);
            uint64_t got = 0;
            while (got < payload_len) {
                ssize_t n = ws_io_recv_until(ws, payload + got, (size_t)(payload_len - got),
                                             frame_deadline);
                if (n <= 0) {
                    cwist_free(payload);
                    return NULL;
                }
                cwist_ws_unmask_copy(payload + got, payload + got, (size_t)n, masking_key,
                                     (size_t)got);
                if (text_stream &&
                    !cwist_ws_internal_utf8_stream_feed(&utf8, payload + got, (size_t)n)) {
                    cwist_free(payload);
                    return ws_fail_code(ws, 1007);
                }
                got += (uint64_t)n;
            }
            payload[payload_len] = '\0';
            if (text_stream && utf8.pend_len == 0) utf8_checked = true;
        }

        /* --- Fragmented-message reassembly (RFC 6455 section 5.4) -------------- */

        bool is_control = (opcode >= 0x8);
        if (is_control && !fin) {
            cwist_free(payload);
            return ws_fail_protocol(ws);
        }

        if (!is_control && !fin) {
            if (opcode == CWIST_WS_FRAME_CONTINUATION) {
                if (ws->frag_opcode == CWIST_WS_FRAME_CONTINUATION) {
                    cwist_free(payload);
                    return ws_fail_protocol(ws);
                }
            } else {
                if (ws->frag_opcode != CWIST_WS_FRAME_CONTINUATION) {
                    cwist_free(payload);
                    return ws_fail_protocol(ws);
                }
                ws->frag_opcode = opcode;
                ws_deflate_set_frag_compressed(wsd, rsv1);
            }
            size_t old_len = ws->frag_len;
            if (!ws_frag_append(ws, payload, (size_t)payload_len)) {
                cwist_free(payload);
                return ws_fail_code(ws, 1009);
            }
            cwist_free(payload);
            /* Fail fast on invalid UTF-8 in a text message instead of
             * waiting for the final fragment (RFC 6455 section 8.1). */
            if (ws->frag_opcode == CWIST_WS_FRAME_TEXT &&
                !ws_deflate_frag_compressed(wsd) &&
                !cwist_ws_internal_utf8_append_valid(ws->frag_buf, old_len, ws->frag_len))
                return ws_fail_code(ws, 1007);
            continue;
        }

        if (!is_control && opcode == CWIST_WS_FRAME_CONTINUATION &&
            ws->frag_opcode == CWIST_WS_FRAME_CONTINUATION) {
            cwist_free(payload);
            return ws_fail_protocol(ws);
        }

        if (!is_control && ws->frag_opcode != CWIST_WS_FRAME_CONTINUATION) {
            if (opcode != CWIST_WS_FRAME_CONTINUATION) {
                cwist_free(payload);
                return ws_fail_protocol(ws);
            }
            if (!ws_frag_append(ws, payload, (size_t)payload_len)) {
                cwist_free(payload);
                return ws_fail_code(ws, 1009);
            }
            cwist_free(payload);

            payload = ws->frag_buf;
            payload_len = ws->frag_len;
            opcode = ws->frag_opcode;
            final_compressed = ws_deflate_frag_compressed(wsd);
            ws_deflate_set_frag_compressed(wsd, false);
            if (!payload) {
                payload = cwist_alloc(1);
                if (!payload) return ws_fail_code(ws, 1011);
            }
            payload[payload_len] = '\0';

            ws->frag_buf = NULL;
            ws->frag_len = ws->frag_cap = 0;
            ws->frag_opcode = CWIST_WS_FRAME_CONTINUATION;
        }

        /* --- Deliver the complete frame ---------------------------------- */

        if (final_compressed) {
            size_t decompressed_len = 0;
            bool too_big = false;
            /* Inflated output is bounded by CWIST_WS_MAX_INFLATED_BYTES
             * (default 4 MiB), well below the 64 MiB wire cap (#1506). */
            uint8_t *decompressed =
                ws_deflate_decompress(wsd, payload, (size_t)payload_len,
                                      CWIST_WS_MAX_MESSAGE_BYTES, &decompressed_len, &too_big);
            if (!decompressed) {
                cwist_free(payload);
                return too_big ? ws_fail_code(ws, 1009) : ws_fail_protocol(ws);
            }
            cwist_free(payload);
            payload = decompressed;
            payload_len = decompressed_len;
            utf8_checked = false;
        }

        if (opcode == CWIST_WS_FRAME_TEXT && !utf8_checked &&
            !cwist_ws_internal_utf8_valid(payload, (size_t)payload_len)) {
            cwist_free(payload);
            return ws_fail_code(ws, 1007);
        }
        if (opcode == CWIST_WS_FRAME_CLOSE) {
            int close_error = cwist_ws_internal_close_error(payload, (size_t)payload_len);
            if (close_error) {
                uint8_t body[2] = {(uint8_t)(close_error >> 8), (uint8_t)close_error};
                cwist_websocket_send(ws, CWIST_WS_FRAME_CLOSE, body, sizeof(body));
                ws->is_closed = true;
                cwist_free(payload);
                return NULL;
            }
            /* Echo the status code (first 2 bytes) back before closing. */
            cwist_websocket_send(ws, CWIST_WS_FRAME_CLOSE, payload, (payload_len >= 2) ? 2 : 0);
            ws->is_closed = true;
        } else if (opcode == CWIST_WS_FRAME_PING) {
            /* RFC 6455 section 5.5.3: respond to every PING with a PONG carrying
             * the same payload (up to 125 bytes per section 5.5). */
            cwist_websocket_send(ws, CWIST_WS_FRAME_PONG, payload, payload_len);
        } else if (opcode == CWIST_WS_FRAME_PONG && payload_len == WS_KEEPALIVE_PAYLOAD_LEN &&
                   memcmp(payload, WS_KEEPALIVE_PAYLOAD, WS_KEEPALIVE_PAYLOAD_LEN) == 0) {
            /* The answer to our own keepalive Ping: handlers written before
             * the keepalive existed never see it. */
            cwist_free(payload);
            continue;
        }

        cwist_ws_frame *frame = (cwist_ws_frame *)cwist_alloc(sizeof(cwist_ws_frame));
        if (!frame) {
            cwist_free(payload);
            return NULL;
        }
        frame->fin = fin;
        frame->opcode = opcode;
        frame->payload = payload;
        frame->payload_len = (size_t)payload_len;
        return frame;
    }
}

/**
 * @brief Write the full buffer to the socket, looping over short writes.
 * @return 0 when every byte was accepted by the kernel, -1 on error.
 *
 * Blocking-model note (issue #181): this loops on partial writes so a frame
 * is never silently truncated, but it still blocks the calling thread while
 * the socket buffer is full. The reactor-driven rewrite will replace this
 * with the parked-write mechanism; until then this is strictly better than
 * the previous single-send() version, which could report success after a
 * short write.
 */
static int ws_send_iov(int fd, const uint8_t *head, size_t head_len, const uint8_t *data,
                       size_t len) {
    struct iovec iov[2];
    int iov_cnt = 0;
    if (head_len > 0) {
        iov[iov_cnt].iov_base = (void *)head;
        iov[iov_cnt].iov_len = head_len;
        iov_cnt++;
    }
    if (len > 0) {
        iov[iov_cnt].iov_base = (void *)data;
        iov[iov_cnt].iov_len = len;
        iov_cnt++;
    }
    int iov_idx = 0;
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL | MSG_DONTWAIT;
#else
    const int flags = MSG_DONTWAIT;
#endif
    /* A slow-draining or stalled peer must not hold this thread indefinitely:
     * bound the entire send call with a monotonic deadline (#1577, #2176). */
    int64_t limit_ms = ws_send_timeout_ms();
    int64_t deadline_ms = limit_ms > 0 ? ws_now_ms() + limit_ms : 0;
    while (iov_idx < iov_cnt) {
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov[iov_idx];
        msg.msg_iovlen = (size_t)(iov_cnt - iov_idx);
        ssize_t n = sendmsg(fd, &msg, flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
            int wait = -1;
            if (deadline_ms > 0) {
                int64_t left = deadline_ms - ws_now_ms();
                if (left <= 0) return -1;
                wait = ws_clamp_wait(left);
            }
            struct pollfd p = {.fd = fd, .events = POLLOUT};
            int pr = poll(&p, 1, wait);
            if (pr < 0 && errno != EINTR) return -1;
            if (pr == 0) return -1;
            continue;
        }
        if (n == 0) return -1;
        size_t sent = (size_t)n;
        while (iov_idx < iov_cnt && sent >= iov[iov_idx].iov_len) {
            sent -= iov[iov_idx].iov_len;
            iov_idx++;
        }
        if (iov_idx < iov_cnt && sent > 0) {
            iov[iov_idx].iov_base = (uint8_t *)iov[iov_idx].iov_base + sent;
            iov[iov_idx].iov_len -= sent;
        }
    }
    return 0;
}

/** @brief Write one unmasked frame whose first header byte is @p head0. */
static int ws_send_frame(cwist_websocket *ws, uint8_t head0, const uint8_t *data, size_t len) {
    uint8_t head[10]; // Max header size (2 + 8)
    size_t head_len = 2;

    head[0] = head0;

    if (len < 126) {
        head[1] = (uint8_t)len;
    } else if (len < 65536) {
        head[1] = 126;
        head[2] = (uint8_t)((len >> 8) & 0xFF);
        head[3] = (uint8_t)(len & 0xFF);
        head_len += 2;
    } else {
        uint64_t len64 = (uint64_t)len;
        head[1] = 127;
        head[2] = (uint8_t)(len64 >> 56);
        head[3] = (uint8_t)(len64 >> 48);
        head[4] = (uint8_t)(len64 >> 40);
        head[5] = (uint8_t)(len64 >> 32);
        head[6] = (uint8_t)(len64 >> 24);
        head[7] = (uint8_t)(len64 >> 16);
        head[8] = (uint8_t)(len64 >> 8);
        head[9] = (uint8_t)len64;
        head_len += 8;
    }

    // Server does not mask frames

    /* A failed or timed-out write may have left part of a frame on the
     * wire: nothing else can be sent on this stream (#1577). */
    void *tls = NULL;
    const cwist_ws_tls_ops *ops = ws_tls_of(ws, &tls);
    if (ops) {
        if (ops->send_all(tls, head, head_len) != 0 ||
            (len > 0 && ops->send_all(tls, data, len) != 0)) {
            ws->is_closed = true;
            return -1;
        }
        return 0;
    }
    if (ws_send_iov(ws->fd, head, head_len, data, len) != 0) {
        ws->is_closed = true;
        return -1;
    }

    return 0;
}

/**
 * @brief Send a single FIN-terminated WebSocket frame to the peer.
 * @param ws Active WebSocket connection wrapper.
 * @param opcode WebSocket opcode describing the payload semantics.
 * @param data Optional payload buffer. May be NULL when @p len is zero.
 * @param len Number of payload bytes to transmit.
 * @return 0 on success, or -1 when the socket write fails.
 */
int cwist_websocket_send(cwist_websocket *ws, cwist_ws_opcode_t opcode, const uint8_t *data,
                         size_t len) {
    if (!ws || ws->is_closed || (!data && len > 0) ||
        !cwist_ws_internal_send_args_valid(opcode, len))
        return -1;

    ws_deflate *d = (opcode == CWIST_WS_FRAME_TEXT || opcode == CWIST_WS_FRAME_BINARY)
                        ? ws_deflate_get(ws)
                        : NULL;
    if (d) {
        size_t compressed_len = 0;
        uint8_t *compressed = NULL;
        int c = ws_deflate_compress_message(d, data, len, &compressed, &compressed_len);
        if (c < 0) return -1;
        if (c > 0) {
            int rc = ws_send_frame(ws, (uint8_t)(0x80 | 0x40 | (opcode & 0x0F)), compressed,
                                   compressed_len);
            cwist_free(compressed);
            return rc;
        }
        /* Short or incompressible: sent as is, RSV1 clear (#1587). */
    }

    return ws_send_frame(ws, (uint8_t)(0x80 | (opcode & 0x0F)), data, len); // FIN=1
}

/**
 * @brief Send one message as RFC 6455 fragments chosen by the application.
 */
int cwist_websocket_send_fragments(cwist_websocket *ws, cwist_ws_opcode_t opcode,
                                   const cwist_ws_fragment *fragments, size_t count) {
    if (!ws || ws->is_closed ||
        (opcode != CWIST_WS_FRAME_TEXT && opcode != CWIST_WS_FRAME_BINARY) ||
        (!fragments && count > 0))
        return -1;
    for (size_t i = 0; i < count; i++) {
        if (!fragments[i].data && fragments[i].len > 0) return -1;
    }

    /* When deflate is negotiated the whole message is compressed as one RFC
     * 7692 stream; RSV1 rides on the first frame and the compressed bytes are
     * spread over the caller's chosen frame count. */
    ws_deflate *d = ws_deflate_get(ws);
    uint8_t *compressed = NULL;
    size_t compressed_len = 0;
    if (d) {
        size_t total = 0;
        for (size_t i = 0; i < count; i++) {
            if (fragments[i].len > SIZE_MAX - total) return -1;
            total += fragments[i].len;
        }
        /* Deflate takes uInt lengths; send uncompressed without copying above UINT_MAX. */
        if (total <= (size_t)UINT_MAX) {
            uint8_t *joined = (uint8_t *)cwist_alloc(total ? total : 1);
            if (!joined) return -1;
            size_t off = 0;
            for (size_t i = 0; i < count; i++) {
                if (fragments[i].len) {
                    memcpy(joined + off, fragments[i].data, fragments[i].len);
                    off += fragments[i].len;
                }
            }
            int c = ws_deflate_compress_message(d, joined, total, &compressed, &compressed_len);
            cwist_free(joined);
            if (c < 0) return -1;
            /* c == 0: short or incompressible, so the caller's fragments go out
             * uncompressed below (#1587). */
        }
    }
    if (compressed) {
        size_t frames = count ? count : 1;
        size_t pos = 0;
        int rc = 0;
        for (size_t i = 0; i < frames; i++) {
            size_t left = frames - i;
            size_t part = (compressed_len - pos) / left;
            uint8_t head0 = (i == 0) ? (uint8_t)(0x40 | (opcode & 0x0F))
                                     : (uint8_t)CWIST_WS_FRAME_CONTINUATION;
            if (i + 1 == frames) head0 |= 0x80; // FIN on the last fragment only
            if (ws_send_frame(ws, head0, compressed + pos, part) != 0) {
                rc = -1;
                break;
            }
            pos += part;
        }
        cwist_free(compressed);
        return rc;
    }

    if (count == 0) return ws_send_frame(ws, (uint8_t)(0x80 | opcode), NULL, 0);

    for (size_t i = 0; i < count; i++) {
        uint8_t head0 = i == 0 ? (uint8_t)opcode : (uint8_t)CWIST_WS_FRAME_CONTINUATION;
        if (i + 1 == count) head0 |= 0x80; // FIN on the last fragment only
        if (ws_send_frame(ws, head0, fragments[i].data, fragments[i].len) != 0) return -1;
    }
    return 0;
}

/**
 * @brief Release a frame and its owned payload buffer.
 * @param frame Frame object to destroy. NULL is ignored.
 */
void cwist_websocket_frame_destroy(cwist_ws_frame *frame) {
    if (frame) {
        if (frame->payload) cwist_free(frame->payload);
        cwist_free(frame);
    }
}

/**
 * @brief Send a large payload as sequenced binary frames.
 */
int cwist_websocket_send_sequenced(cwist_websocket *ws, const uint8_t *data, size_t len,
                                   uint16_t chunk_payload_size) {
    if (!ws || ws->is_closed || !data || len == 0 || chunk_payload_size == 0) return -1;

    cwist_seq_message_t msg;
    if (!cwist_seq_split(data, len, chunk_payload_size, &msg)) return -1;

    int rc = 0;
    for (size_t i = 0; i < msg.count && rc == 0; i++) {
        if (cwist_websocket_send(ws, CWIST_WS_FRAME_BINARY, msg.chunks[i], msg.chunk_lens[i]) !=
            0) {
            rc = -1;
        }
    }

    cwist_seq_message_free(&msg);
    return rc;
}

/**
 * @brief Receive and reassemble a sequenced binary message.
 */
uint8_t *cwist_websocket_receive_sequenced(cwist_websocket *ws, size_t *out_len) {
    if (!out_len) return NULL;
    *out_len = 0;
    if (!ws || ws->is_closed) return NULL;

    cwist_seq_assembler_t *a = cwist_seq_assembler_create();
    if (!a) return NULL;

    uint8_t *result = NULL;
    size_t max_frames = (size_t)CWIST_SEQ_MAX_CHUNKS * 2u;
    size_t frames = 0;
    int64_t idle_ms = ws_idle_timeout_ms();
    int64_t deadline = idle_ms > 0 ? ws_now_ms() + idle_ms : 0;
    while (!cwist_seq_assembler_is_complete(a)) {
        if (frames >= max_frames || (deadline > 0 && ws_now_ms() >= deadline)) break;
        cwist_ws_frame *frame = cwist_websocket_receive(ws);
        if (!frame) break;
        frames++;

        if (frame->opcode == CWIST_WS_FRAME_BINARY && frame->payload && frame->payload_len > 0) {
            cwist_seq_chunk_t chunk;
            if (cwist_seq_chunk_parse(frame->payload, frame->payload_len, &chunk)) {
                if (!cwist_seq_assembler_feed(a, &chunk)) {
                    cwist_websocket_frame_destroy(frame);
                    cwist_seq_assembler_reset(a);
                    (void)ws_fail_code(ws, 1002);
                    break;
                }
            }
        }

        bool is_close = (frame->opcode == CWIST_WS_FRAME_CLOSE);
        cwist_websocket_frame_destroy(frame);
        if (is_close) break;
    }

    const uint8_t *assembled = NULL;
    size_t assembled_len = 0;
    if (cwist_seq_assembler_get_data(a, &assembled, &assembled_len) && assembled_len > 0) {
        result = (uint8_t *)cwist_alloc(assembled_len + 1);
        if (result) {
            memcpy(result, assembled, assembled_len);
            result[assembled_len] = '\0';
            *out_len = assembled_len;
        }
    }

    cwist_seq_assembler_destroy(a);
    return result;
}

/**
 * @brief Initiate a close handshake for the WebSocket wrapper.
 * @param ws Connection to close. NULL is ignored.
 */
void cwist_websocket_close(cwist_websocket *ws) {
    if (ws && !ws->is_closed) {
        cwist_websocket_send(ws, CWIST_WS_FRAME_CLOSE, NULL, 0);
        ws->is_closed = true;
    }
}

/**
 * @brief Destroy the WebSocket wrapper without closing the underlying socket.
 * @param ws Wrapper to release. NULL is ignored.
 */
void cwist_websocket_destroy(cwist_websocket *ws) {
    if (ws) {
        ws_deflate_unbind(ws);
        ws_tls_unbind(ws);
        ws_request_unbind(ws);
        cwist_free(ws->frag_buf);
        cwist_free(ws);
    }
}
