/**
 * @file backend_mbedtls.c
 * @brief mbedTLS implementation of the CWIST TLS backend seam.
 *
 * Implements every cwist_mtls_* function declared by the shim headers in
 * src/security/tls/shim/openssl/ on top of mbedTLS (mbedtls_ssl_* and
 * friends).  Call sites keep their OpenSSL-shaped code; the shim macros map
 * it here, so a CWIST_TLS=mbedtls build contains no BoringSSL objects or
 * symbols.
 *
 * Scope and honest limitations (all relative to the BoringSSL backend):
 *  - TLS 1.2 + 1.3, server and client, ALPN, session cache and pre-fork
 *    shared session tickets are fully supported.
 *  - Session-ticket keys are armed deterministically from the CWIST shared
 *    ticket key (carried in SSL_CTX ex_data by https.c), so tickets resume
 *    across forked workers and certificate hot reloads, as with BoringSSL.
 *    TLS 1.3 NewSessionTicket issuance is suppressed, though: mbedTLS writes
 *    it after the handshake wrap-up, which races clients that close right
 *    after their Finished (ECONNRESET on the trailing write fails the whole
 *    handshake).  TLS 1.2 session-ID/ticket resumption via the server cache
 *    keeps working.
 *  - SSL_session_reused() always reports 0: mbedTLS exposes no public
 *    per-connection resumption flag, so the
 *    cwist_https_tls_handshakes_resumed_total() counter stays 0.
 *  - AIA chain autoload (tls_chain.c), ECH and the hybrid PQC group list are
 *    BoringSSL-only; see tls_chain.c / ech.c / pqc_layer.c.
 */
#if !defined(_POSIX_C_SOURCE) && !defined(_GNU_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>

#include <cwist/core/mem/alloc.h>

#include <mbedtls/ssl.h>
#include <mbedtls/ssl_cache.h>
#include <mbedtls/ssl_ticket.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/error.h>
#include <mbedtls/md.h>
#include <mbedtls/cipher.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/pk.h>
#include <mbedtls/platform.h>
#include <mbedtls/ssl_ciphersuites.h>

#include <limits.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>

#ifndef OPENSSL_NPN_NO_OVERLAP
#define OPENSSL_NPN_NO_OVERLAP 2
#endif

#ifndef SSL_VERIFY_FAIL_IF_NO_PEER_CERT
#define SSL_VERIFY_FAIL_IF_NO_PEER_CERT 0x02
#endif

/* --- Error "queue" -------------------------------------------------------- */

static _Thread_local unsigned long cwist_mtls_last_err;

/* Record an mbedTLS error code (negative) for ERR_get_error(). */
static void cwist_mtls_set_err(int ret) {
    cwist_mtls_last_err = (unsigned long)(unsigned int)(-ret);
}

unsigned long cwist_mtls_ERR_get_error(void) {
    unsigned long e = cwist_mtls_last_err;
    cwist_mtls_last_err = 0;
    return e;
}

void cwist_mtls_ERR_error_string_n(unsigned long e, char *buf, size_t len) {
    if (!buf || len == 0) return;
    if (e == 0) {
        snprintf(buf, len, "no error");
        return;
    }
    mbedtls_strerror(-(int)e, buf, len);
}

void cwist_mtls_ERR_clear_error(void) {
    cwist_mtls_last_err = 0;
}

/* --- RNG (fork-aware CTR-DRBG) --------------------------------------------- */

static mbedtls_entropy_context cwist_mtls_entropy;
static mbedtls_ctr_drbg_context cwist_mtls_drbg;
static pthread_mutex_t cwist_mtls_rng_lock = PTHREAD_MUTEX_INITIALIZER;
static pid_t cwist_mtls_rng_pid;
static int cwist_mtls_rng_ready;

/* Seed (or, after fork, re-seed) the global DRBG. Caller holds the lock. */
static int cwist_mtls_rng_init_locked(void) {
    pid_t pid = getpid();
    if (cwist_mtls_rng_ready && cwist_mtls_rng_pid == pid) return 0;

    if (cwist_mtls_rng_ready) {
        /* Forked worker: the inherited DRBG state would produce streams
         * identical to the parent's, so reseed before generating anything. */
        int ret = mbedtls_ctr_drbg_reseed(&cwist_mtls_drbg, NULL, 0);
        if (ret != 0) {
            cwist_mtls_set_err(ret);
            return -1;
        }
        cwist_mtls_rng_pid = pid;
        return 0;
    }

    mbedtls_entropy_init(&cwist_mtls_entropy);
    mbedtls_ctr_drbg_init(&cwist_mtls_drbg);
    int ret =
        mbedtls_ctr_drbg_seed(&cwist_mtls_drbg, mbedtls_entropy_func, &cwist_mtls_entropy, NULL, 0);
    if (ret != 0) {
        cwist_mtls_set_err(ret);
        mbedtls_ctr_drbg_free(&cwist_mtls_drbg);
        mbedtls_entropy_free(&cwist_mtls_entropy);
        return -1;
    }
    cwist_mtls_rng_ready = 1;
    cwist_mtls_rng_pid = pid;
    return 0;
}

int cwist_mtls_RAND_bytes(unsigned char *buf, int num) {
    if (!buf || num < 0) return 0;
    pthread_mutex_lock(&cwist_mtls_rng_lock);
    int ok = cwist_mtls_rng_init_locked() == 0 &&
             mbedtls_ctr_drbg_random(&cwist_mtls_drbg, buf, (size_t)num) == 0;
    pthread_mutex_unlock(&cwist_mtls_rng_lock);
    return ok ? 1 : 0;
}

/* f_rng callback for mbedtls_ssl_conf_rng / ticket setup. */
static int cwist_mtls_rng_cb(void *p_rng, unsigned char *buf, size_t len) {
    (void)p_rng;
    if (len > (size_t)INT32_MAX) return -1;
    return cwist_mtls_RAND_bytes(buf, (int)len) == 1 ? 0 : -1;
}

/* --- Secure memory helpers -------------------------------------------------- */

void cwist_mtls_OPENSSL_cleanse(void *ptr, size_t len) {
    mbedtls_platform_zeroize(ptr, len);
}

int cwist_mtls_CRYPTO_memcmp(const void *a, const void *b, size_t len) {
    const volatile unsigned char *pa = (const volatile unsigned char *)a;
    const volatile unsigned char *pb = (const volatile unsigned char *)b;
    unsigned char diff = 0;
    for (size_t i = 0; i < len; i++) diff |= pa[i] ^ pb[i];
    return diff;
}

/* --- Digests / HMAC ---------------------------------------------------------- */

struct cwist_mtls_evp_md {
    mbedtls_md_type_t type;
};

static const struct cwist_mtls_evp_md cwist_mtls_md_sha256 = {MBEDTLS_MD_SHA256};

const EVP_MD *cwist_mtls_EVP_sha256(void) {
    return &cwist_mtls_md_sha256;
}

unsigned char *cwist_mtls_HMAC(const EVP_MD *md, const void *key, int key_len,
                               const unsigned char *msg, size_t msg_len, unsigned char *out,
                               unsigned int *out_len) {
    if (!md || !out || key_len < 0 || (!key && key_len > 0) || (!msg && msg_len > 0)) return NULL;
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(md->type);
    if (!info) return NULL;
    const unsigned char *k = (key_len > 0) ? (const unsigned char *)key : (const unsigned char *)"";
    const unsigned char *m = (msg_len > 0) ? msg : (const unsigned char *)"";
    int ret = mbedtls_md_hmac(info, k, (size_t)key_len, m, msg_len, out);
    if (ret != 0) {
        cwist_mtls_set_err(ret);
        return NULL;
    }
    if (out_len) *out_len = mbedtls_md_get_size(info);
    return out;
}

struct cwist_mtls_hmac_ctx {
    mbedtls_md_context_t md;
    int started;
};

HMAC_CTX *cwist_mtls_HMAC_CTX_new(void) {
    HMAC_CTX *ctx = (HMAC_CTX *)cwist_malloc(sizeof(*ctx));
    if (ctx) memset(ctx, 0, sizeof(*ctx));
    if (ctx) mbedtls_md_init(&ctx->md);
    return ctx;
}

void cwist_mtls_HMAC_CTX_free(HMAC_CTX *ctx) {
    if (!ctx) return;
    mbedtls_md_free(&ctx->md);
    cwist_free(ctx);
}

int cwist_mtls_HMAC_Init_ex(HMAC_CTX *ctx, const void *key, int key_len, const EVP_MD *md,
                            void *engine) {
    (void)engine;
    if (!ctx || !md || key_len < 0 || (!key && key_len > 0)) return 0;
    mbedtls_md_free(&ctx->md);
    mbedtls_md_init(&ctx->md);
    ctx->started = 0;
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(md->type);
    if (!info) return 0;
    if (mbedtls_md_setup(&ctx->md, info, 1) != 0) return 0;
    const unsigned char *k = (key_len > 0) ? (const unsigned char *)key : (const unsigned char *)"";
    if (mbedtls_md_hmac_starts(&ctx->md, k, (size_t)key_len) != 0) {
        return 0;
    }
    ctx->started = 1;
    return 1;
}

int cwist_mtls_HMAC_Update(HMAC_CTX *ctx, const unsigned char *data, size_t len) {
    if (!ctx || !ctx->started || (!data && len > 0)) return 0;
    if (len == 0) return 1;
    return mbedtls_md_hmac_update(&ctx->md, data, len) == 0 ? 1 : 0;
}

int cwist_mtls_HMAC_Final(HMAC_CTX *ctx, unsigned char *out, unsigned int *out_len) {
    if (!ctx || !ctx->started || !out) return 0;
    if (mbedtls_md_hmac_finish(&ctx->md, out) != 0) return 0;
    if (out_len) *out_len = mbedtls_md_get_size(mbedtls_md_info_from_ctx(&ctx->md));
    ctx->started = 0;
    return 1;
}

/* --- AES-256-CBC (EVP subset) ------------------------------------------------ */

struct cwist_mtls_cipher {
    mbedtls_cipher_type_t type;
};

static const struct cwist_mtls_cipher cwist_mtls_cipher_aes_256_cbc = {MBEDTLS_CIPHER_AES_256_CBC};

const EVP_CIPHER *cwist_mtls_EVP_aes_256_cbc(void) {
    return &cwist_mtls_cipher_aes_256_cbc;
}

struct cwist_mtls_cipher_ctx {
    mbedtls_cipher_context_t cipher;
};

EVP_CIPHER_CTX *cwist_mtls_EVP_CIPHER_CTX_new(void) {
    EVP_CIPHER_CTX *ctx = (EVP_CIPHER_CTX *)cwist_malloc(sizeof(*ctx));
    if (ctx) memset(ctx, 0, sizeof(*ctx));
    if (ctx) mbedtls_cipher_init(&ctx->cipher);
    return ctx;
}

void cwist_mtls_EVP_CIPHER_CTX_free(EVP_CIPHER_CTX *ctx) {
    if (!ctx) return;
    mbedtls_cipher_free(&ctx->cipher);
    cwist_free(ctx);
}

static int cwist_mtls_cipher_init(EVP_CIPHER_CTX *ctx, const EVP_CIPHER *type,
                                  const unsigned char *key, const unsigned char *iv,
                                  mbedtls_operation_t op) {
    if (!ctx || !type || !key || !iv) return 0;
    mbedtls_cipher_free(&ctx->cipher);
    mbedtls_cipher_init(&ctx->cipher);
    const mbedtls_cipher_info_t *info = mbedtls_cipher_info_from_type(type->type);
    if (!info) return 0;
    /* PKCS#7 padding, matching the EVP default. */
    if (mbedtls_cipher_setup(&ctx->cipher, info) != 0 ||
        mbedtls_cipher_setkey(&ctx->cipher, key, 256, op) != 0 ||
        mbedtls_cipher_set_padding_mode(&ctx->cipher, MBEDTLS_PADDING_PKCS7) != 0 ||
        mbedtls_cipher_set_iv(&ctx->cipher, iv, 16) != 0 ||
        mbedtls_cipher_reset(&ctx->cipher) != 0) {
        return 0;
    }
    return 1;
}

int cwist_mtls_EVP_EncryptInit_ex(EVP_CIPHER_CTX *ctx, const EVP_CIPHER *type, void *engine,
                                  const unsigned char *key, const unsigned char *iv) {
    (void)engine;
    return cwist_mtls_cipher_init(ctx, type, key, iv, MBEDTLS_ENCRYPT);
}

int cwist_mtls_EVP_DecryptInit_ex(EVP_CIPHER_CTX *ctx, const EVP_CIPHER *type, void *engine,
                                  const unsigned char *key, const unsigned char *iv) {
    (void)engine;
    return cwist_mtls_cipher_init(ctx, type, key, iv, MBEDTLS_DECRYPT);
}

int cwist_mtls_EVP_EncryptUpdate(EVP_CIPHER_CTX *ctx, unsigned char *out, int *outl,
                                 const unsigned char *in, int inl) {
    size_t olen = 0;
    if (!ctx || !out || !outl || inl < 0 || (!in && inl > 0)) return 0;
    const unsigned char *src = (inl > 0) ? in : (const unsigned char *)"";
    if (mbedtls_cipher_update(&ctx->cipher, src, (size_t)inl, out, &olen) != 0) return 0;
    if (olen > (size_t)INT_MAX) return 0;
    *outl = (int)olen;
    return 1;
}

int cwist_mtls_EVP_EncryptFinal_ex(EVP_CIPHER_CTX *ctx, unsigned char *out, int *outl) {
    size_t olen = 0;
    if (!ctx || !out || !outl) return 0;
    if (mbedtls_cipher_finish(&ctx->cipher, out, &olen) != 0) return 0;
    if (olen > (size_t)INT_MAX) return 0;
    *outl = (int)olen;
    return 1;
}

int cwist_mtls_EVP_DecryptUpdate(EVP_CIPHER_CTX *ctx, unsigned char *out, int *outl,
                                 const unsigned char *in, int inl) {
    return cwist_mtls_EVP_EncryptUpdate(ctx, out, outl, in, inl);
}

int cwist_mtls_EVP_DecryptFinal_ex(EVP_CIPHER_CTX *ctx, unsigned char *out, int *outl) {
    return cwist_mtls_EVP_EncryptFinal_ex(ctx, out, outl);
}

/* --- ALPN ------------------------------------------------------------------- */

int cwist_mtls_SSL_select_next_proto(unsigned char **out, unsigned char *outlen,
                                     const unsigned char *server, unsigned int server_len,
                                     const unsigned char *client, unsigned int client_len) {
    if (!out || !outlen || (!server && server_len > 0) || (!client && client_len > 0)) {
        return OPENSSL_NPN_NO_OVERLAP;
    }
    /* Server-preference scan, same contract as OpenSSL. */
    for (unsigned int i = 0; i < server_len;) {
        unsigned int slen = server[i++];
        if (slen == 0 || slen > server_len - i) break;
        for (unsigned int j = 0; j < client_len;) {
            unsigned int clen = client[j++];
            if (clen == 0 || clen > client_len - j) return OPENSSL_NPN_NO_OVERLAP;
            if (clen == slen && memcmp(server + i, client + j, slen) == 0) {
                *out = (unsigned char *)(server + i);
                *outlen = (unsigned char)slen;
                return OPENSSL_NPN_NEGOTIATED;
            }
            j += clen;
        }
        i += slen;
    }
    if (client_len > 0 && client[0] > 0 && client[0] <= client_len - 1U) {
        *out = (unsigned char *)(client + 1);
        *outlen = client[0];
    }
    return OPENSSL_NPN_NO_OVERLAP;
}

/* --- SSL_CTX ----------------------------------------------------------------- */

struct cwist_mtls_method {
    int is_server;
};

static const struct cwist_mtls_method cwist_mtls_server_method = {1};
static const struct cwist_mtls_method cwist_mtls_client_method = {0};

const SSL_METHOD *cwist_mtls_TLS_server_method(void) {
    return &cwist_mtls_server_method;
}

const SSL_METHOD *cwist_mtls_TLS_client_method(void) {
    return &cwist_mtls_client_method;
}

#define CWIST_MTLS_EX_DATA_MAX 8
#define CWIST_MTLS_STEK_RING_SIZE 3

/* Mirrors cwist_tls_ticket_key and cwist_tls_ticket_ring in
 * src/net/http/https.c (keep layout in sync). */
struct cwist_mtls_ticket_key {
    unsigned char name[16];
    unsigned char aes_key[32];
    unsigned char hmac_key[32];
};

struct cwist_mtls_ticket_ring {
    struct cwist_mtls_ticket_key keys[CWIST_MTLS_STEK_RING_SIZE];
    size_t count;
    uint64_t rotation_interval_sec;
    uint64_t last_rotated_ms;
    uint64_t generation;
    pthread_rwlock_t lock;
};

struct cwist_mtls_ticket {
    mbedtls_ssl_ticket_context ctx;
    pthread_mutex_t lock;
    struct cwist_mtls_ticket_ring *ring; /* borrowed; owned by cwist_https_context */
    uint64_t generation;
    unsigned char shared_name[MBEDTLS_SSL_TICKET_KEY_NAME_BYTES];
    unsigned char shared_aes_key[32];
    uint32_t lifetime;
    _Atomic int refs;
};

static uint64_t cwist_mtls_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void cwist_mtls_ticket_release(struct cwist_mtls_ticket *t) {
    if (!t) return;
    if (atomic_fetch_sub_explicit(&t->refs, 1, memory_order_acq_rel) == 1) {
        mbedtls_ssl_ticket_free(&t->ctx);
        mbedtls_platform_zeroize(t->shared_name, sizeof(t->shared_name));
        mbedtls_platform_zeroize(t->shared_aes_key, sizeof(t->shared_aes_key));
        pthread_mutex_destroy(&t->lock);
        cwist_free(t);
    }
}

/* Rotate the shared STEK ring when due (if allow_rotate) and pull any newer
 * ring generation into t without regressing across concurrent rotations. */
static void cwist_mtls_ticket_sync_from_ring(struct cwist_mtls_ticket *t, int allow_rotate) {
    struct cwist_mtls_ticket_ring *ring = t->ring;
    if (!ring) return;

    unsigned char active_name[16];
    unsigned char active_aes[32];
    uint64_t active_gen = 0;
    int have_key = 0;

    pthread_rwlock_rdlock(&ring->lock);
    uint64_t interval_sec = ring->rotation_interval_sec;
    uint64_t last_ms = ring->last_rotated_ms;
    int need_rotate = 0;
    if (allow_rotate && interval_sec > 0 && interval_sec <= UINT64_MAX / 1000ULL) {
        uint64_t now_ms = cwist_mtls_now_ms();
        if (now_ms >= last_ms && (now_ms - last_ms) >= interval_sec * 1000ULL) {
            need_rotate = 1;
        }
    }
    if (need_rotate) {
        pthread_rwlock_unlock(&ring->lock);
        pthread_rwlock_wrlock(&ring->lock);
        uint64_t iv_sec = ring->rotation_interval_sec;
        if (iv_sec > 0 && iv_sec <= UINT64_MAX / 1000ULL) {
            uint64_t now_ms = cwist_mtls_now_ms();
            if (now_ms >= ring->last_rotated_ms &&
                (now_ms - ring->last_rotated_ms) >= iv_sec * 1000ULL) {
                struct cwist_mtls_ticket_key fresh;
                if (cwist_mtls_RAND_bytes((unsigned char *)&fresh, (int)sizeof(fresh)) == 1) {
                    if (ring->count >= CWIST_MTLS_STEK_RING_SIZE) {
                        mbedtls_platform_zeroize(&ring->keys[CWIST_MTLS_STEK_RING_SIZE - 1],
                                                 sizeof(struct cwist_mtls_ticket_key));
                    }
                    size_t keep = ring->count < CWIST_MTLS_STEK_RING_SIZE
                                      ? ring->count
                                      : CWIST_MTLS_STEK_RING_SIZE - 1;
                    if (keep > 0) {
                        memmove(&ring->keys[1], &ring->keys[0],
                                keep * sizeof(struct cwist_mtls_ticket_key));
                    }
                    ring->keys[0] = fresh;
                    if (ring->count < CWIST_MTLS_STEK_RING_SIZE) ring->count++;
                    ring->last_rotated_ms = now_ms;
                    ring->generation++;
                }
                mbedtls_platform_zeroize(&fresh, sizeof(fresh));
            }
        }
    }
    if (ring->count > 0) {
        memcpy(active_name, ring->keys[0].name, sizeof(active_name));
        memcpy(active_aes, ring->keys[0].aes_key, sizeof(active_aes));
        active_gen = ring->generation;
        have_key = 1;
    }
    pthread_rwlock_unlock(&ring->lock);

    if (!have_key) return;
    pthread_mutex_lock(&t->lock);
    if (active_gen > t->generation) {
        memcpy(t->shared_name, active_name, MBEDTLS_SSL_TICKET_KEY_NAME_BYTES);
        memcpy(t->shared_aes_key, active_aes, sizeof(t->shared_aes_key));
        t->generation = active_gen;
    }
    pthread_mutex_unlock(&t->lock);
    mbedtls_platform_zeroize(active_name, sizeof(active_name));
    mbedtls_platform_zeroize(active_aes, sizeof(active_aes));
}

static int cwist_mtls_ticket_sync_locked(struct cwist_mtls_ticket *t) {
    unsigned char active = t->ctx.MBEDTLS_PRIVATE(active) & 1U;
#if defined(MBEDTLS_HAVE_TIME)
    /* Keep only the active slot's generation_time anchored to now so
     * mbedTLS's internal ssl_ticket_update_keys() never replaces the shared
     * STEK with a worker-local random key, while letting the retired slot
     * expire once its ticket lifetime elapses. */
    t->ctx.MBEDTLS_PRIVATE(keys)[active].MBEDTLS_PRIVATE(generation_time) = mbedtls_time(NULL);
#endif
    if (memcmp(t->ctx.MBEDTLS_PRIVATE(keys)[active].MBEDTLS_PRIVATE(name), t->shared_name,
               MBEDTLS_SSL_TICKET_KEY_NAME_BYTES) != 0) {
        return mbedtls_ssl_ticket_rotate(&t->ctx, t->shared_name, MBEDTLS_SSL_TICKET_KEY_NAME_BYTES,
                                         t->shared_aes_key, sizeof(t->shared_aes_key), t->lifetime);
    }
    return 0;
}

static int cwist_mtls_ticket_write(void *p_ticket, const mbedtls_ssl_session *session,
                                   unsigned char *start, const unsigned char *end, size_t *tlen,
                                   uint32_t *ticket_lifetime) {
    struct cwist_mtls_ticket *t = (struct cwist_mtls_ticket *)p_ticket;
    if (!t) return MBEDTLS_ERR_SSL_BAD_INPUT_DATA;
    cwist_mtls_ticket_sync_from_ring(t, 1);
    pthread_mutex_lock(&t->lock);
    int ret = cwist_mtls_ticket_sync_locked(t);
    if (ret == 0) {
        ret = mbedtls_ssl_ticket_write(&t->ctx, session, start, end, tlen, ticket_lifetime);
    }
    pthread_mutex_unlock(&t->lock);
    return ret;
}

static int cwist_mtls_ticket_parse(void *p_ticket, mbedtls_ssl_session *session, unsigned char *buf,
                                   size_t len) {
    struct cwist_mtls_ticket *t = (struct cwist_mtls_ticket *)p_ticket;
    if (!t) return MBEDTLS_ERR_SSL_BAD_INPUT_DATA;
    cwist_mtls_ticket_sync_from_ring(t, 0);
    pthread_mutex_lock(&t->lock);
    int ret = cwist_mtls_ticket_sync_locked(t);
    if (ret == 0) {
        ret = mbedtls_ssl_ticket_parse(&t->ctx, session, buf, len);
    }
    pthread_mutex_unlock(&t->lock);
    return ret;
}

/* Replace conf->key_cert with a single (cert, pk) entry without appending to
 * any previously installed own-cert list.  On allocation failure the existing
 * entry is left intact. */
static int cwist_mtls_conf_replace_own_cert(mbedtls_ssl_config *conf, mbedtls_x509_crt *cert,
                                            mbedtls_pk_context *pk) {
    mbedtls_ssl_key_cert *old_kc = conf->MBEDTLS_PRIVATE(key_cert);
    conf->MBEDTLS_PRIVATE(key_cert) = NULL;
    int ret = mbedtls_ssl_conf_own_cert(conf, cert, pk);
    if (ret != 0) {
        conf->MBEDTLS_PRIVATE(key_cert) = old_kc;
        return ret;
    }
    if (old_kc) {
        mbedtls_ssl_config tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.MBEDTLS_PRIVATE(key_cert) = old_kc;
        (void)mbedtls_ssl_conf_own_cert(&tmp, NULL, NULL);
    }
    return 0;
}

struct cwist_mtls_cert {
    mbedtls_x509_crt crt;
    struct cwist_mtls_cert *next;
};

struct cwist_mtls_pkey {
    mbedtls_pk_context pk;
    struct cwist_mtls_pkey *next;
};

struct cwist_mtls_ctx {
    pthread_mutex_t lock;
    mbedtls_ssl_config conf;
    struct cwist_mtls_cert *cert;          /* active certificate chain (server) */
    struct cwist_mtls_cert *retired_certs; /* kept alive until ctx destroy */
    struct cwist_mtls_pkey *pkey;          /* active private key (server) */
    struct cwist_mtls_pkey *retired_pkeys; /* kept alive until ctx destroy */
    mbedtls_x509_crt ca_chain; /* trust store (default verify paths) */
    struct cwist_mtls_cert *ca_cert;          /* active CA chain (load_verify_locations) */
    struct cwist_mtls_cert *retired_ca_certs; /* kept alive until ctx destroy */
    mbedtls_ssl_cache_context cache;
    struct cwist_mtls_ticket *ticket; /* refcounted; armed on SSL_CTX_set_tlsext_ticket_key_cb */
    int is_server;
    int cert_loaded;
    int key_loaded;
    unsigned long options;
    int min_version;              /* MBEDTLS_SSL_VERSION_* or 0 */
    long sess_cache_max;          /* 0 = leave the mbedTLS default */
    long timeout_sec;             /* session/ticket lifetime, 0 = default */
    /* ALPN: static list installed on the conf. Storage lives here because
     * mbedtls_ssl_conf_alpn_protocols() does not copy the list. */
    const char *alpn_list[3];
    char alpn_names[2][16]; /* name storage for the client-side list */
    int alpn_count;
    /* Ciphersuites: OpenSSL-style names split by TLS version, merged on
     * apply (mbedtls_ssl_conf_ciphersuites takes one unified list). */
    int cs12[16];
    size_t cs12_count;
    int cs13[8];
    size_t cs13_count;
    int cs_applied[32];
    int (*verify_cb)(int, void *);
    int (*sni_cb)(SSL *, int *, void *);
    void *sni_arg;
    _Atomic(void *) ex_data[CWIST_MTLS_EX_DATA_MAX];
    _Atomic int refs;
};

/* ex_data indexes, allocated lazily exactly like SSL_CTX_get_ex_new_index. */
static _Atomic int cwist_mtls_ex_data_next;
/* Explicit ex_data slot registered by https.c for cwist_tls_ticket_key. */
static _Atomic int cwist_mtls_ticket_key_ex_idx = -1;

void cwist_mtls_set_ticket_key_ex_index(int idx) {
    if (idx < 0 || idx >= CWIST_MTLS_EX_DATA_MAX) return;
    atomic_store_explicit(&cwist_mtls_ticket_key_ex_idx, idx, memory_order_release);
}

SSL_CTX *cwist_mtls_SSL_CTX_new(const SSL_METHOD *method) {
    if (!method) return NULL;
    SSL_CTX *ctx = (SSL_CTX *)cwist_malloc(sizeof(*ctx));
    if (ctx) memset(ctx, 0, sizeof(*ctx));
    if (!ctx) return NULL;

    pthread_mutex_init(&ctx->lock, NULL);
    ctx->is_server = method->is_server;
    mbedtls_ssl_config_init(&ctx->conf);
    mbedtls_x509_crt_init(&ctx->ca_chain);
    mbedtls_ssl_cache_init(&ctx->cache);

    if (mbedtls_ssl_config_defaults(
            &ctx->conf, ctx->is_server ? MBEDTLS_SSL_IS_SERVER : MBEDTLS_SSL_IS_CLIENT,
            MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        mbedtls_ssl_cache_free(&ctx->cache);
        mbedtls_x509_crt_free(&ctx->ca_chain);
        mbedtls_ssl_config_free(&ctx->conf);
        pthread_mutex_destroy(&ctx->lock);
        cwist_free(ctx);
        return NULL;
    }

    mbedtls_ssl_conf_rng(&ctx->conf, cwist_mtls_rng_cb, NULL);
    /* CWIST does not do client-certificate authentication. */
    mbedtls_ssl_conf_authmode(&ctx->conf, MBEDTLS_SSL_VERIFY_NONE);
    if (ctx->is_server) {
        mbedtls_ssl_conf_session_cache(&ctx->conf, &ctx->cache, mbedtls_ssl_cache_get,
                                       mbedtls_ssl_cache_set);
#if defined(MBEDTLS_SSL_PROTO_TLS1_3)
        /* mbedTLS writes the TLS 1.3 NewSessionTicket after handshake
         * wrap-up (a trailing write BoringSSL folds into its second flight).
         * A client that closes right after its Finished - routine for the
         * short-lived probes in the CWIST test suite - resets the socket and
         * that trailing write then fails the whole handshake with
         * ECONNRESET.  Suppress server-side NST: TLS 1.3 ticket resumption
         * is off, TLS 1.2 session-ID resumption via the server cache above
         * keeps working. */
        mbedtls_ssl_conf_new_session_tickets(&ctx->conf, 0);
#endif
    }
    atomic_init(&ctx->refs, 1);
    return ctx;
}

/* Drop the last reference: free the mbedTLS contexts the conf points at. */
static void cwist_mtls_ctx_destroy(SSL_CTX *ctx) {
    mbedtls_ssl_config_free(&ctx->conf);
    if (ctx->cert) {
        mbedtls_x509_crt_free(&ctx->cert->crt);
        cwist_free(ctx->cert);
    }
    for (struct cwist_mtls_cert *c = ctx->retired_certs; c;) {
        struct cwist_mtls_cert *next = c->next;
        mbedtls_x509_crt_free(&c->crt);
        cwist_free(c);
        c = next;
    }
    if (ctx->pkey) {
        mbedtls_pk_free(&ctx->pkey->pk);
        cwist_free(ctx->pkey);
    }
    for (struct cwist_mtls_pkey *k = ctx->retired_pkeys; k;) {
        struct cwist_mtls_pkey *next = k->next;
        mbedtls_pk_free(&k->pk);
        cwist_free(k);
        k = next;
    }
    mbedtls_x509_crt_free(&ctx->ca_chain);
    if (ctx->ca_cert) {
        mbedtls_x509_crt_free(&ctx->ca_cert->crt);
        cwist_free(ctx->ca_cert);
    }
    for (struct cwist_mtls_cert *c = ctx->retired_ca_certs; c;) {
        struct cwist_mtls_cert *next = c->next;
        mbedtls_x509_crt_free(&c->crt);
        cwist_free(c);
        c = next;
    }
    mbedtls_ssl_cache_free(&ctx->cache);
    cwist_mtls_ticket_release(ctx->ticket);
    ctx->ticket = NULL;
    pthread_mutex_destroy(&ctx->lock);
    cwist_free(ctx);
}

void cwist_mtls_SSL_CTX_free(SSL_CTX *ctx) {
    if (!ctx) return;
    if (atomic_fetch_sub_explicit(&ctx->refs, 1, memory_order_acq_rel) == 1) {
        cwist_mtls_ctx_destroy(ctx);
    }
}

int cwist_mtls_SSL_CTX_set_min_proto_version(SSL_CTX *ctx, uint16_t version) {
    if (!ctx) return 0;
    int next_version = 0;
    if (version == TLS1_2_VERSION) {
        next_version = MBEDTLS_SSL_VERSION_TLS1_2;
    } else if (version == TLS1_3_VERSION) {
        next_version = MBEDTLS_SSL_VERSION_TLS1_3;
    } else {
        return 0;
    }
    pthread_mutex_lock(&ctx->lock);
    /* Respect SSL_OP_NO_TLSv1_2: never lower the floor back to TLS 1.2. */
    if ((ctx->options & SSL_OP_NO_TLSv1_2) && next_version < MBEDTLS_SSL_VERSION_TLS1_3) {
        next_version = MBEDTLS_SSL_VERSION_TLS1_3;
    }
    ctx->min_version = next_version;
    mbedtls_ssl_conf_min_tls_version(&ctx->conf, (mbedtls_ssl_protocol_version)ctx->min_version);
    pthread_mutex_unlock(&ctx->lock);
    return 1;
}

long cwist_mtls_SSL_CTX_set_options(SSL_CTX *ctx, unsigned long options) {
    if (!ctx) return 0;
    pthread_mutex_lock(&ctx->lock);
    ctx->options |= options;
    if (options & SSL_OP_NO_TICKET) {
        mbedtls_ssl_conf_session_tickets(&ctx->conf, MBEDTLS_SSL_SESSION_TICKETS_DISABLED);
    }
    if ((options & SSL_OP_NO_TLSv1_2) && ctx->min_version < MBEDTLS_SSL_VERSION_TLS1_3) {
        ctx->min_version = MBEDTLS_SSL_VERSION_TLS1_3;
        mbedtls_ssl_conf_min_tls_version(&ctx->conf, MBEDTLS_SSL_VERSION_TLS1_3);
    }
    long out = (long)ctx->options;
    pthread_mutex_unlock(&ctx->lock);
    /* NO_COMPRESSION / NO_RENEGOTIATION / CIPHER_SERVER_PREFERENCE match the
     * mbedTLS defaults (no compression support, renegotiation disabled,
     * server-order ciphersuite pick), so they need no action. */
    return out;
}

long cwist_mtls_SSL_CTX_set_mode(SSL_CTX *ctx, long mode) {
    (void)mode; /* AUTO_RETRY is the only mode mbedTLS has. */
    (void)ctx;
    return SSL_MODE_AUTO_RETRY;
}

/* OpenSSL cipher name -> mbedTLS ciphersuite IANA id, for the fixed profile
 * https.c applies. Unknown names are skipped by the caller. */
static int cwist_mtls_cipher_id(const char *name, size_t len, int *is_tls13) {
    struct entry {
        const char *name;
        int id;
        int tls13;
    };
    static const struct entry table[] = {
        {"ECDHE-ECDSA-AES128-GCM-SHA256", MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, 0},
        {"ECDHE-RSA-AES128-GCM-SHA256", MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256, 0},
        {"ECDHE-ECDSA-AES256-GCM-SHA384", MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384, 0},
        {"ECDHE-RSA-AES256-GCM-SHA384", MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384, 0},
        {"ECDHE-ECDSA-CHACHA20-POLY1305", MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256, 0},
        {"ECDHE-RSA-CHACHA20-POLY1305", MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256, 0},
        {"TLS_AES_128_GCM_SHA256", MBEDTLS_TLS1_3_AES_128_GCM_SHA256, 1},
        {"TLS_AES_256_GCM_SHA384", MBEDTLS_TLS1_3_AES_256_GCM_SHA384, 1},
        {"TLS_CHACHA20_POLY1305_SHA256", MBEDTLS_TLS1_3_CHACHA20_POLY1305_SHA256, 1},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (strlen(table[i].name) == len && memcmp(table[i].name, name, len) == 0) {
            *is_tls13 = table[i].tls13;
            return table[i].id;
        }
    }
    return -1;
}

/* Rebuild and install the unified ciphersuite list (TLS 1.3 first, then the
 * TLS 1.2 picks, matching the server-preference order https.c requests).
 * When only one version's list has been configured, retain the default
 * suites for the other version so neither call wipes it. */
static int cwist_mtls_apply_ciphersuites(SSL_CTX *ctx) {
    static const int default_cs13[] = {
        MBEDTLS_TLS1_3_AES_128_GCM_SHA256,
        MBEDTLS_TLS1_3_AES_256_GCM_SHA384,
        MBEDTLS_TLS1_3_CHACHA20_POLY1305_SHA256,
    };
    static const int default_cs12[] = {
        MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
        MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
        MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
        MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
        MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
        MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
    };
    const int *cs13 = ctx->cs13_count > 0 ? ctx->cs13 : default_cs13;
    size_t cs13_n = ctx->cs13_count > 0 ? ctx->cs13_count
                                        : sizeof(default_cs13) / sizeof(default_cs13[0]);
    const int *cs12 = ctx->cs12_count > 0 ? ctx->cs12 : default_cs12;
    size_t cs12_n = ctx->cs12_count > 0 ? ctx->cs12_count
                                        : sizeof(default_cs12) / sizeof(default_cs12[0]);
    size_t n = 0;
    for (size_t i = 0; i < cs13_n && n < 30; i++) ctx->cs_applied[n++] = cs13[i];
    for (size_t i = 0; i < cs12_n && n < 30; i++) ctx->cs_applied[n++] = cs12[i];
    if (n == 0) return 0;
    ctx->cs_applied[n] = 0;
    mbedtls_ssl_conf_ciphersuites(&ctx->conf, ctx->cs_applied);
    return 1;
}

static int cwist_mtls_set_cipher_list(SSL_CTX *ctx, const char *list, int want_tls13) {
    if (!ctx || !list) return 0;
    int tmp12[16];
    size_t tmp12_count = 0;
    int tmp13[8];
    size_t tmp13_count = 0;
    size_t recognized = 0;
    const char *p = list;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t len = colon ? (size_t)(colon - p) : strlen(p);
        int is_tls13 = 0;
        int id = cwist_mtls_cipher_id(p, len, &is_tls13);
        if (id >= 0) {
            if (want_tls13 && is_tls13 && tmp13_count < 8) {
                tmp13[tmp13_count++] = id;
                recognized++;
            } else if (!want_tls13 && !is_tls13 && tmp12_count < 16) {
                tmp12[tmp12_count++] = id;
                recognized++;
            }
        }
        /* Unmapped names are ignored: OpenSSL would accept any name it
         * knows, we only carry the ones CWIST's profiles use. */
        if (!colon) break;
        p = colon + 1;
    }
    if (recognized == 0) return 0; /* mirror OpenSSL's all-unknown failure */
    pthread_mutex_lock(&ctx->lock);
    if (want_tls13) {
        memcpy(ctx->cs13, tmp13, tmp13_count * sizeof(tmp13[0]));
        ctx->cs13_count = tmp13_count;
    } else {
        memcpy(ctx->cs12, tmp12, tmp12_count * sizeof(tmp12[0]));
        ctx->cs12_count = tmp12_count;
    }
    int ok = cwist_mtls_apply_ciphersuites(ctx);
    pthread_mutex_unlock(&ctx->lock);
    return ok;
}

int cwist_mtls_SSL_CTX_set_cipher_list(SSL_CTX *ctx, const char *list) {
    return cwist_mtls_set_cipher_list(ctx, list, 0);
}

int cwist_mtls_SSL_CTX_set_ciphersuites(SSL_CTX *ctx, const char *list) {
    return cwist_mtls_set_cipher_list(ctx, list, 1);
}

int cwist_mtls_SSL_CTX_use_certificate_chain_file(SSL_CTX *ctx, const char *path) {
    if (!ctx || !path) return 0;
    struct cwist_mtls_cert *next = (struct cwist_mtls_cert *)cwist_malloc(sizeof(*next));
    if (!next) return 0;
    mbedtls_x509_crt_init(&next->crt);
    next->next = NULL;
    int ret = mbedtls_x509_crt_parse_file(&next->crt, path);
    if (ret != 0) {
        mbedtls_x509_crt_free(&next->crt);
        cwist_free(next);
        cwist_mtls_set_err(ret);
        return 0;
    }
    pthread_mutex_lock(&ctx->lock);
    if (ctx->pkey) {
        int conf_ret = cwist_mtls_conf_replace_own_cert(&ctx->conf, &next->crt, &ctx->pkey->pk);
        if (conf_ret != 0) {
            pthread_mutex_unlock(&ctx->lock);
            mbedtls_x509_crt_free(&next->crt);
            cwist_free(next);
            cwist_mtls_set_err(conf_ret);
            return 0;
        }
    }
    if (ctx->cert) {
        ctx->cert->next = ctx->retired_certs;
        ctx->retired_certs = ctx->cert;
    }
    ctx->cert = next;
    ctx->cert_loaded = 1;
    pthread_mutex_unlock(&ctx->lock);
    return 1;
}

int cwist_mtls_SSL_CTX_use_PrivateKey_file(SSL_CTX *ctx, const char *path, int type) {
    if (!ctx || !path || type != SSL_FILETYPE_PEM) return 0;
    struct cwist_mtls_pkey *next = (struct cwist_mtls_pkey *)cwist_malloc(sizeof(*next));
    if (!next) return 0;
    mbedtls_pk_init(&next->pk);
    next->next = NULL;
    int ret = mbedtls_pk_parse_keyfile(&next->pk, path, NULL, cwist_mtls_rng_cb, NULL);
    if (ret != 0) {
        mbedtls_pk_free(&next->pk);
        cwist_free(next);
        cwist_mtls_set_err(ret);
        return 0;
    }
    pthread_mutex_lock(&ctx->lock);
    if (ctx->cert) {
        int conf_ret = cwist_mtls_conf_replace_own_cert(&ctx->conf, &ctx->cert->crt, &next->pk);
        if (conf_ret != 0) {
            pthread_mutex_unlock(&ctx->lock);
            mbedtls_pk_free(&next->pk);
            cwist_free(next);
            cwist_mtls_set_err(conf_ret);
            return 0;
        }
    }
    if (ctx->pkey) {
        ctx->pkey->next = ctx->retired_pkeys;
        ctx->retired_pkeys = ctx->pkey;
    }
    ctx->pkey = next;
    ctx->key_loaded = 1;
    pthread_mutex_unlock(&ctx->lock);
    return 1;
}

int cwist_mtls_SSL_CTX_use_certificate_file(SSL_CTX *ctx, const char *path, int type) {
    (void)type; /* PEM only, same restriction as use_PrivateKey_file */
    return cwist_mtls_SSL_CTX_use_certificate_chain_file(ctx, path);
}

int cwist_mtls_SSL_CTX_get_min_proto_version(const SSL_CTX *ctx) {
    if (!ctx || ctx->min_version == 0) return 0;
    return ctx->min_version == MBEDTLS_SSL_VERSION_TLS1_3 ? TLS1_3_VERSION : TLS1_2_VERSION;
}

int cwist_mtls_SSL_CTX_check_private_key(const SSL_CTX *ctx) {
    if (!ctx) return 0;
    SSL_CTX *mctx = (SSL_CTX *)ctx;
    pthread_mutex_lock(&mctx->lock);
    int ok = 0;
    if (mctx->cert_loaded && mctx->key_loaded && mctx->cert && mctx->pkey) {
        ok = mbedtls_pk_check_pair(&mctx->cert->crt.pk, &mctx->pkey->pk, cwist_mtls_rng_cb, NULL) ==
                     0
                 ? 1
                 : 0;
    }
    pthread_mutex_unlock(&mctx->lock);
    return ok;
}

long cwist_mtls_SSL_CTX_set_session_cache_mode(SSL_CTX *ctx, long mode) {
    (void)ctx;
    (void)mode; /* the server cache is always configured (see SSL_CTX_new) */
    return SSL_SESS_CACHE_SERVER;
}

long cwist_mtls_SSL_CTX_sess_set_cache_size(SSL_CTX *ctx, unsigned long size) {
    if (!ctx) return 0;
    if (size > (unsigned long)INT_MAX) size = (unsigned long)INT_MAX;
    pthread_mutex_lock(&ctx->lock);
    long prev = ctx->sess_cache_max;
    ctx->sess_cache_max = (long)size;
    if (size > 0) mbedtls_ssl_cache_set_max_entries(&ctx->cache, (int)size);
    pthread_mutex_unlock(&ctx->lock);
    return prev;
}

int cwist_mtls_SSL_CTX_set_session_id_context(SSL_CTX *ctx, const unsigned char *sid_ctx,
                                              unsigned int sid_ctx_len) {
    /* mbedTLS needs no session-id context to resume from its server cache. */
    (void)ctx;
    (void)sid_ctx;
    (void)sid_ctx_len;
    return 1;
}

long cwist_mtls_SSL_CTX_set_timeout(SSL_CTX *ctx, long seconds) {
    if (!ctx) return 0;
    if (seconds < 0) seconds = 0;
    if (seconds > (long)INT_MAX) seconds = (long)INT_MAX;
    pthread_mutex_lock(&ctx->lock);
    long prev = ctx->timeout_sec;
    ctx->timeout_sec = seconds;
    mbedtls_ssl_cache_set_timeout(&ctx->cache, (int)seconds);
    pthread_mutex_unlock(&ctx->lock);
    return prev;
}

void cwist_mtls_SSL_CTX_set_alpn_select_cb(SSL_CTX *ctx,
                                           int (*cb)(SSL *ssl, const unsigned char **out,
                                                     unsigned char *outlen, const unsigned char *in,
                                                     unsigned int inlen, void *arg),
                                           void *arg) {
    if (!ctx || !cb) return;

    /* mbedTLS has no server ALPN callback; it picks the first conf-list
     * protocol the client offered.  CWIST's callback (https.c) is a pure
     * function of the context's HTTP/2 flag, which is final by the time the
     * callback is installed (init options / reload), so evaluate it once
     * here against a synthetic offer of every TCP-TLS protocol CWIST
     * supports and install the implied server-preference list statically.
     * ssl is NULL: CWIST's callback never dereferences it. */
    static const unsigned char offer[] = "\x02h2\x08http/1.1";
    static char proto_h2[] = "h2";
    static char proto_http11[] = "http/1.1";
    const unsigned char *sel = NULL;
    unsigned char sel_len = 0;
    if (cb(NULL, &sel, &sel_len, offer, (unsigned int)sizeof(offer) - 1, arg) !=
            SSL_TLSEXT_ERR_OK ||
        !sel || sel_len == 0) {
        return; /* NOACK: no ALPN configured, exactly the OpenSSL outcome */
    }

    pthread_mutex_lock(&ctx->lock);
    int n = 0;
    if (sel_len == 2 && memcmp(sel, "h2", 2) == 0) {
        ctx->alpn_list[n++] = proto_h2;
        ctx->alpn_list[n++] = proto_http11;
    } else if (sel_len == 8 && memcmp(sel, "http/1.1", 8) == 0) {
        ctx->alpn_list[n++] = proto_http11;
    } else {
        pthread_mutex_unlock(&ctx->lock);
        return; /* unknown protocol: leave ALPN off rather than guess */
    }
    ctx->alpn_list[n] = NULL;
    ctx->alpn_count = n;
    mbedtls_ssl_conf_alpn_protocols(&ctx->conf, ctx->alpn_list);
    pthread_mutex_unlock(&ctx->lock);
}

int cwist_mtls_SSL_CTX_set_alpn_protos(SSL_CTX *ctx, const unsigned char *protos,
                                       unsigned int protos_len) {
    /* Client side: parse the wire-format list into a NUL-terminated string
     * array stored on the ctx (mbedTLS does not copy the list). */
    if (!ctx || (!protos && protos_len > 0)) return -1;
    if (protos_len == 0) {
        pthread_mutex_lock(&ctx->lock);
        ctx->alpn_count = 0;
        ctx->alpn_list[0] = NULL;
        ctx->conf.MBEDTLS_PRIVATE(alpn_list) = NULL;
        pthread_mutex_unlock(&ctx->lock);
        return 0;
    }

    char tmp_names[2][16];
    unsigned int i = 0;
    int n = 0;
    while (i < protos_len) {
        unsigned int len = protos[i++];
        if (len > protos_len - i || len == 0 || len >= sizeof(tmp_names[0]) || n >= 2) {
            return -1;
        }
        if (memchr(protos + i, '\0', len) != NULL) {
            return -1;
        }
        memcpy(tmp_names[n], protos + i, len);
        tmp_names[n][len] = '\0';
        n++;
        i += len;
    }

    pthread_mutex_lock(&ctx->lock);
    char prev_names[2][16];
    const char *prev_list[3];
    int prev_count = ctx->alpn_count;
    memcpy(prev_names, ctx->alpn_names, sizeof(prev_names));
    for (int k = 0; k < 3; k++) prev_list[k] = ctx->alpn_list[k];

    memcpy(ctx->alpn_names, tmp_names, sizeof(tmp_names));
    for (int k = 0; k < n; k++) ctx->alpn_list[k] = ctx->alpn_names[k];
    ctx->alpn_list[n] = NULL;
    ctx->alpn_count = n;
    if (mbedtls_ssl_conf_alpn_protocols(&ctx->conf, ctx->alpn_list) != 0) {
        memcpy(ctx->alpn_names, prev_names, sizeof(prev_names));
        for (int k = 0; k < 3; k++) ctx->alpn_list[k] = prev_list[k];
        ctx->alpn_count = prev_count;
        pthread_mutex_unlock(&ctx->lock);
        return -1;
    }
    pthread_mutex_unlock(&ctx->lock);
    return 0;
}

void cwist_mtls_SSL_CTX_set_tlsext_ticket_key_cb(SSL_CTX *ctx,
                                                 int (*cb)(SSL *ssl, unsigned char *key_name,
                                                           unsigned char *iv, EVP_CIPHER_CTX *ectx,
                                                           HMAC_CTX *hctx, int enc)) {
    (void)cb; /* the mbedTLS ticket module replaces the callback mechanism */
    if (!ctx || !ctx->is_server) return;
    pthread_mutex_lock(&ctx->lock);
    unsigned long opts = ctx->options;
    long timeout_sec = ctx->timeout_sec;
    if (opts & SSL_OP_NO_TICKET) {
        mbedtls_ssl_conf_session_tickets(&ctx->conf, MBEDTLS_SSL_SESSION_TICKETS_DISABLED);
        pthread_mutex_unlock(&ctx->lock);
        return;
    }
    pthread_mutex_unlock(&ctx->lock);

    /* Read only the explicitly registered ticket-key ex_data slot (never scan
     * arbitrary slots, which would confuse unrelated ex_data pointers).
     * Callers in https.c either hold ring->lock for reading or have not yet
     * published the ring, so do not re-lock ring->lock here. */
    int tk_idx = atomic_load_explicit(&cwist_mtls_ticket_key_ex_idx, memory_order_acquire);
    struct cwist_mtls_ticket_ring *ring = NULL;
    if (tk_idx >= 0 && tk_idx < CWIST_MTLS_EX_DATA_MAX) {
        ring = (struct cwist_mtls_ticket_ring *)atomic_load_explicit(&ctx->ex_data[tk_idx],
                                                                     memory_order_acquire);
    }
    if (!ring || ring->count == 0) return; /* no shared key: leave tickets unconfigured */

    size_t ring_count = ring->count;
    if (ring_count > CWIST_MTLS_STEK_RING_SIZE) ring_count = CWIST_MTLS_STEK_RING_SIZE;
    const struct cwist_mtls_ticket_key *curr_key = &ring->keys[0];
    const struct cwist_mtls_ticket_key *prev_key =
        (ring_count >= 2) ? &ring->keys[1] : &ring->keys[0];

    struct cwist_mtls_ticket *t = (struct cwist_mtls_ticket *)cwist_malloc(sizeof(*t));
    if (t) memset(t, 0, sizeof(*t));
    if (!t) return;
    mbedtls_ssl_ticket_init(&t->ctx);
    pthread_mutex_init(&t->lock, NULL);
    atomic_init(&t->refs, 1);
    uint32_t lifetime = 300;
    if (timeout_sec > 0) {
        lifetime = (timeout_sec > (long)UINT32_MAX) ? UINT32_MAX : (uint32_t)timeout_sec;
    }
    int ret = mbedtls_ssl_ticket_setup(&t->ctx, cwist_mtls_rng_cb, NULL, MBEDTLS_CIPHER_AES_256_GCM,
                                       lifetime);
    if (ret != 0) {
        cwist_mtls_set_err(ret);
        cwist_mtls_ticket_release(t);
        return;
    }

    /* Seed the previous key (when present) first and the active key second so
     * both slots hold shared keys with zero leftover random material, while
     * preserving tickets encrypted under the previous key across reloads. */
    ret = mbedtls_ssl_ticket_rotate(&t->ctx, prev_key->name, MBEDTLS_SSL_TICKET_KEY_NAME_BYTES,
                                    prev_key->aes_key, sizeof(prev_key->aes_key), lifetime);
    if (ret == 0) {
        ret = mbedtls_ssl_ticket_rotate(&t->ctx, curr_key->name, MBEDTLS_SSL_TICKET_KEY_NAME_BYTES,
                                        curr_key->aes_key, sizeof(curr_key->aes_key), lifetime);
    }
    if (ret != 0) {
        cwist_mtls_set_err(ret);
        cwist_mtls_ticket_release(t);
        return;
    }
    t->ring = ring;
    t->generation = ring->generation;
    memcpy(t->shared_name, curr_key->name, MBEDTLS_SSL_TICKET_KEY_NAME_BYTES);
    memcpy(t->shared_aes_key, curr_key->aes_key, sizeof(t->shared_aes_key));
    t->lifetime = lifetime;

    pthread_mutex_lock(&ctx->lock);
    if (ctx->options & SSL_OP_NO_TICKET) {
        mbedtls_ssl_conf_session_tickets(&ctx->conf, MBEDTLS_SSL_SESSION_TICKETS_DISABLED);
        pthread_mutex_unlock(&ctx->lock);
        cwist_mtls_ticket_release(t);
        return;
    }
    mbedtls_ssl_conf_session_tickets_cb(&ctx->conf, cwist_mtls_ticket_write,
                                        cwist_mtls_ticket_parse, t);
    struct cwist_mtls_ticket *old_ticket = ctx->ticket;
    ctx->ticket = t;
    pthread_mutex_unlock(&ctx->lock);
    cwist_mtls_ticket_release(old_ticket);
}

void cwist_mtls_ticket_rotate_key(SSL_CTX *ctx, const unsigned char name[16],
                                  const unsigned char aes_key[32], uint64_t generation) {
    if (!ctx || !name || !aes_key) return;
    pthread_mutex_lock(&ctx->lock);
    struct cwist_mtls_ticket *t = ctx->ticket;
    if (t) atomic_fetch_add_explicit(&t->refs, 1, memory_order_relaxed);
    pthread_mutex_unlock(&ctx->lock);
    if (!t) return;
    pthread_mutex_lock(&t->lock);
    if (generation > t->generation) {
        memcpy(t->shared_name, name, MBEDTLS_SSL_TICKET_KEY_NAME_BYTES);
        memcpy(t->shared_aes_key, aes_key, sizeof(t->shared_aes_key));
        t->generation = generation;
        (void)mbedtls_ssl_ticket_rotate(&t->ctx, t->shared_name, MBEDTLS_SSL_TICKET_KEY_NAME_BYTES,
                                        t->shared_aes_key, sizeof(t->shared_aes_key), t->lifetime);
    } else if (generation == t->generation) {
        (void)cwist_mtls_ticket_sync_locked(t);
    }
    pthread_mutex_unlock(&t->lock);
    cwist_mtls_ticket_release(t);
}

int cwist_mtls_SSL_CTX_get_ex_new_index(long argl, void *argp, void *new_func, void *dup_func,
                                        void *free_func) {
    (void)argl;
    (void)argp;
    (void)new_func;
    (void)dup_func;
    (void)free_func;
    int idx = atomic_fetch_add_explicit(&cwist_mtls_ex_data_next, 1, memory_order_relaxed);
    return idx < CWIST_MTLS_EX_DATA_MAX ? idx : -1;
}

int cwist_mtls_SSL_CTX_set_ex_data(SSL_CTX *ctx, int idx, void *data) {
    if (!ctx || idx < 0 || idx >= CWIST_MTLS_EX_DATA_MAX) return 0;
    atomic_store_explicit(&ctx->ex_data[idx], data, memory_order_release);
    return 1;
}

void *cwist_mtls_SSL_CTX_get_ex_data(const SSL_CTX *ctx, int idx) {
    if (!ctx || idx < 0 || idx >= CWIST_MTLS_EX_DATA_MAX) return NULL;
    return atomic_load_explicit(&ctx->ex_data[idx], memory_order_acquire);
}

void cwist_mtls_SSL_CTX_set_verify(SSL_CTX *ctx, int mode, void *callback) {
    if (!ctx) return;
    union {
        void *p;
        int (*fn)(int, void *);
    } cb = {.p = callback};
    int authmode = MBEDTLS_SSL_VERIFY_NONE;
    if (mode & SSL_VERIFY_PEER) {
        if (ctx->is_server) {
            authmode = (mode & SSL_VERIFY_FAIL_IF_NO_PEER_CERT) ? MBEDTLS_SSL_VERIFY_REQUIRED
                                                                : MBEDTLS_SSL_VERIFY_OPTIONAL;
        } else {
            authmode = MBEDTLS_SSL_VERIFY_REQUIRED;
        }
    }
    pthread_mutex_lock(&ctx->lock);
    ctx->verify_cb = cb.fn;
    mbedtls_ssl_conf_authmode(&ctx->conf, authmode);
    pthread_mutex_unlock(&ctx->lock);
}

int cwist_mtls_SSL_CTX_set_default_verify_paths(SSL_CTX *ctx) {
    if (!ctx) return 0;
    const char *file = getenv("SSL_CERT_FILE");
    if (!file || !*file) file = "/etc/ssl/certs/ca-certificates.crt";
    const char *dir = getenv("SSL_CERT_DIR");
    if (!dir || !*dir) dir = "/etc/ssl/certs";
    pthread_mutex_lock(&ctx->lock);
    int rc_file = mbedtls_x509_crt_parse_file(&ctx->ca_chain, file);
    int rc_dir = mbedtls_x509_crt_parse_path(&ctx->ca_chain, dir);
    int loaded = (ctx->ca_chain.raw.len > 0) ? 1 : 0;
    if (loaded) {
        mbedtls_ssl_conf_ca_chain(&ctx->conf, &ctx->ca_chain, NULL);
    } else if (rc_file < 0) {
        cwist_mtls_set_err(rc_file);
    } else if (rc_dir < 0) {
        cwist_mtls_set_err(rc_dir);
    }
    pthread_mutex_unlock(&ctx->lock);
    return loaded;
}

int cwist_mtls_SSL_CTX_load_verify_locations(SSL_CTX *ctx, const char *ca_file,
                                             const char *ca_path) {
    if (!ctx || (!ca_file && !ca_path)) return 0;
    struct cwist_mtls_cert *next = (struct cwist_mtls_cert *)cwist_malloc(sizeof(*next));
    if (!next) return 0;
    mbedtls_x509_crt_init(&next->crt);
    next->next = NULL;

    int ret = 0;
    if (ca_file) {
        ret = mbedtls_x509_crt_parse_file(&next->crt, ca_file);
        if (ret != 0) {
            mbedtls_x509_crt_free(&next->crt);
            cwist_free(next);
            cwist_mtls_set_err(ret < 0 ? ret : MBEDTLS_ERR_X509_CERT_VERIFY_FAILED);
            return 0;
        }
    }
    if (ca_path) {
        ret = mbedtls_x509_crt_parse_path(&next->crt, ca_path);
        if (ret < 0) {
            mbedtls_x509_crt_free(&next->crt);
            cwist_free(next);
            cwist_mtls_set_err(ret);
            return 0;
        }
    }
    if (next->crt.raw.len == 0) {
        mbedtls_x509_crt_free(&next->crt);
        cwist_free(next);
        return 0;
    }

    pthread_mutex_lock(&ctx->lock);
    if (ctx->ca_cert) {
        ctx->ca_cert->next = ctx->retired_ca_certs;
        ctx->retired_ca_certs = ctx->ca_cert;
    }
    ctx->ca_cert = next;
    mbedtls_ssl_conf_ca_chain(&ctx->conf, &next->crt, NULL);
    pthread_mutex_unlock(&ctx->lock);
    return 1;
}

int cwist_mtls_SSL_CTX_set_tlsext_servername_callback(SSL_CTX *ctx,
                                                      int (*cb)(SSL *ssl, int *out_alert,
                                                                void *arg)) {
    if (!ctx) return 0;
    pthread_mutex_lock(&ctx->lock);
    ctx->sni_cb = cb;
    pthread_mutex_unlock(&ctx->lock);
    return 1;
}

int cwist_mtls_SSL_CTX_set_tlsext_servername_arg(SSL_CTX *ctx, void *arg) {
    if (!ctx) return 0;
    pthread_mutex_lock(&ctx->lock);
    ctx->sni_arg = arg;
    pthread_mutex_unlock(&ctx->lock);
    return 1;
}

int cwist_mtls_SSL_CTX_set1_groups_list(SSL_CTX *ctx, const char *groups) {
    /* Named-group configuration is not surfaced: mbedTLS 3.6 negotiates its
     * compiled-in curves (x25519, secp256r1, ...), which covers everything
     * CWIST's default list asks for except the BoringSSL-only hybrid PQC
     * groups (handled in pqc_layer.c). */
    (void)ctx;
    (void)groups;
    return 1;
}

/* --- SSL (per-connection) ---------------------------------------------------- */

struct cwist_mtls_ssl {
    mbedtls_ssl_context ssl;
    /* Shallow copy of the ctx's config, taken at SSL_new: lets per-connection
     * tweaks (client-side SSL_set_alpn_protos) work and insulates the
     * connection from later conf mutations.  All pointers in it refer to
     * ctx-owned objects kept alive by the references below. */
    mbedtls_ssl_config conf;
    const char *alpn_list[3];
    char alpn_names[2][16];
    int cs_applied[32];
    mbedtls_net_context net;
    SSL_CTX *ctx; /* reference held for the connection's lifetime */
    SSL_CTX *sni_ctx; /* optional SNI-selected context reference */
    struct cwist_mtls_ticket *ticket; /* ticket reference held for conf->p_ticket lifetime */
    int (*verify_cb)(int, void *);
    int (*sni_cb)(SSL *, int *, void *);
    void *sni_arg;
    char sni_name[256];
    int last_err; /* SSL_ERROR_* from the last failing operation */
    int fd;
    /* In-progress SSL_write under OpenSSL's all-or-error contract: mbedTLS
     * sends at most one record per call, so the shim loops, and a WANT_* in
     * the middle must resume on the retry with identical arguments without
     * resending the records that already went out. */
    const unsigned char *wr_buf;
    int wr_total;
    int wr_off;
    int wr_pending;
    uint64_t wr_hash;
};

static uint64_t cwist_mtls_wr_hash(const unsigned char *buf, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)buf[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void cwist_mtls_wr_reset(SSL *ssl) {
    ssl->wr_buf = NULL;
    ssl->wr_total = 0;
    ssl->wr_off = 0;
    ssl->wr_pending = 0;
    ssl->wr_hash = 0;
}

static int cwist_mtls_verify_cb(void *p_vrfy, mbedtls_x509_crt *crt, int depth, uint32_t *flags) {
    (void)crt;
    (void)depth;
    SSL *ssl = (SSL *)p_vrfy;
    if (!ssl || !ssl->verify_cb || !flags) return 0;
    int preverify_ok = (*flags == 0) ? 1 : 0;
    int ok = ssl->verify_cb(preverify_ok, NULL);
    if (ok) {
        *flags = 0;
        return 0;
    }
    if (*flags == 0) *flags = MBEDTLS_X509_BADCERT_OTHER;
    return MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
}

static int cwist_mtls_sni_trampoline(void *p_info, mbedtls_ssl_context *mssl,
                                     const unsigned char *name, size_t name_len) {
    (void)mssl;
    SSL *s = (SSL *)p_info;
    if (!s || !s->sni_cb) return 0;
    size_t copy_len = name_len < sizeof(s->sni_name) - 1 ? name_len : sizeof(s->sni_name) - 1;
    if (name && copy_len > 0) {
        memcpy(s->sni_name, name, copy_len);
    }
    s->sni_name[copy_len] = '\0';
    int ad = 0;
    int rc = s->sni_cb(s, &ad, s->sni_arg);
    if (rc == SSL_TLSEXT_ERR_ALERT_FATAL) return -1;
    return 0;
}

SSL *cwist_mtls_SSL_new(SSL_CTX *ctx) {
    if (!ctx) return NULL;
    SSL *s = (SSL *)cwist_malloc(sizeof(*s));
    if (s) memset(s, 0, sizeof(*s));
    if (!s) return NULL;
    mbedtls_ssl_init(&s->ssl);
    mbedtls_net_init(&s->net);
    pthread_mutex_lock(&ctx->lock);
    s->conf = ctx->conf;
    /* Give each connection its own key_cert node so later cert/key replacement
     * on ctx cannot invalidate s->conf.key_cert. */
    s->conf.MBEDTLS_PRIVATE(key_cert) = NULL;
    if (ctx->cert && ctx->pkey) {
        if (mbedtls_ssl_conf_own_cert(&s->conf, &ctx->cert->crt, &ctx->pkey->pk) != 0) {
            pthread_mutex_unlock(&ctx->lock);
            mbedtls_net_free(&s->net);
            mbedtls_ssl_free(&s->ssl);
            cwist_free(s);
            return NULL;
        }
    }
    s->verify_cb = ctx->verify_cb;
    if (s->verify_cb) {
        mbedtls_ssl_conf_verify(&s->conf, cwist_mtls_verify_cb, s);
    } else {
        mbedtls_ssl_conf_verify(&s->conf, NULL, NULL);
    }
    s->sni_cb = ctx->sni_cb;
    s->sni_arg = ctx->sni_arg;
    if (s->sni_cb) {
        mbedtls_ssl_conf_sni(&s->conf, cwist_mtls_sni_trampoline, s);
    } else {
        mbedtls_ssl_conf_sni(&s->conf, NULL, NULL);
    }
    if (ctx->alpn_count > 0) {
        int n = ctx->alpn_count;
        if (n > 2) n = 2;
        memcpy(s->alpn_names, ctx->alpn_names, sizeof(s->alpn_names));
        for (int k = 0; k < n; k++) {
            if (ctx->alpn_list[k] == ctx->alpn_names[k]) {
                s->alpn_list[k] = s->alpn_names[k];
            } else {
                s->alpn_list[k] = ctx->alpn_list[k];
            }
        }
        s->alpn_list[n] = NULL;
        if (mbedtls_ssl_conf_alpn_protocols(&s->conf, s->alpn_list) != 0) {
            pthread_mutex_unlock(&ctx->lock);
            (void)mbedtls_ssl_conf_own_cert(&s->conf, NULL, NULL);
            mbedtls_net_free(&s->net);
            mbedtls_ssl_free(&s->ssl);
            cwist_free(s);
            return NULL;
        }
    } else {
        s->alpn_list[0] = NULL;
        s->conf.MBEDTLS_PRIVATE(alpn_list) = NULL;
    }
    /* Copy the configured ciphersuite list so concurrent SSL_CTX updates
     * cannot race with mbedtls_ssl_handshake() reads (#1996). */
    if (ctx->cs_applied[0] != 0) {
        memcpy(s->cs_applied, ctx->cs_applied, sizeof(s->cs_applied));
        mbedtls_ssl_conf_ciphersuites(&s->conf, s->cs_applied);
    }
    if (mbedtls_ssl_setup(&s->ssl, &s->conf) != 0) {
        pthread_mutex_unlock(&ctx->lock);
        (void)mbedtls_ssl_conf_own_cert(&s->conf, NULL, NULL);
        mbedtls_net_free(&s->net);
        mbedtls_ssl_free(&s->ssl);
        cwist_free(s);
        return NULL;
    }
    if (ctx->ticket) {
        atomic_fetch_add_explicit(&ctx->ticket->refs, 1, memory_order_relaxed);
        s->ticket = ctx->ticket;
    }
    pthread_mutex_unlock(&ctx->lock);
    atomic_fetch_add_explicit(&ctx->refs, 1, memory_order_relaxed);
    s->ctx = ctx;
    s->last_err = SSL_ERROR_NONE;
    s->fd = -1;
    return s;
}

void cwist_mtls_SSL_free(SSL *ssl) {
    if (!ssl) return;
    SSL_CTX *ctx = ssl->ctx;
    SSL_CTX *sni_ctx = ssl->sni_ctx;
    struct cwist_mtls_ticket *ticket = ssl->ticket;
    mbedtls_ssl_free(&ssl->ssl);
    (void)mbedtls_ssl_conf_own_cert(&ssl->conf, NULL, NULL);
    cwist_mtls_ticket_release(ticket);
    /* SSL_set_fd borrows the caller-owned fd (matching OpenSSL BIO_NOCLOSE);
     * do not call mbedtls_net_free(), which would close(fd) before the caller. */
    ssl->net.fd = -1;
    cwist_free(ssl);
    if (sni_ctx) cwist_mtls_SSL_CTX_free(sni_ctx);
    if (ctx) cwist_mtls_SSL_CTX_free(ctx);
}

int cwist_mtls_SSL_set_fd(SSL *ssl, int fd) {
    if (!ssl) return 0;
    ssl->fd = fd;
    ssl->net.fd = fd;
    /* Non-blocking sockets surface as WANT_READ/WANT_WRITE through
     * net_sockets' EAGAIN mapping, matching BoringSSL semantics. */
    mbedtls_ssl_set_bio(&ssl->ssl, &ssl->net, mbedtls_net_send, mbedtls_net_recv, NULL);
    return 1;
}

/* Map one mbedtls_ssl_* return code to the OpenSSL (ret, SSL_get_error)
 * convention: 1 on success, 0 on clean close, -1 otherwise. */
static int cwist_mtls_map_result(SSL *ssl, int ret, int ok_value) {
    if (ret == ok_value) {
        ssl->last_err = SSL_ERROR_NONE;
        return 1;
    }
    switch (ret) {
        case MBEDTLS_ERR_SSL_WANT_READ: ssl->last_err = SSL_ERROR_WANT_READ; return -1;
        case MBEDTLS_ERR_SSL_WANT_WRITE: ssl->last_err = SSL_ERROR_WANT_WRITE; return -1;
        case MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY: ssl->last_err = SSL_ERROR_ZERO_RETURN; return 0;
        default:
            cwist_mtls_set_err(ret);
            ssl->last_err = SSL_ERROR_SSL;
            return -1;
    }
}

static int cwist_mtls_handshake(SSL *ssl) {
    return cwist_mtls_map_result(ssl, mbedtls_ssl_handshake(&ssl->ssl), 0);
}

int cwist_mtls_SSL_accept(SSL *ssl) {
    if (!ssl) return -1;
    return cwist_mtls_handshake(ssl);
}

int cwist_mtls_SSL_connect(SSL *ssl) {
    if (!ssl) return -1;
    return cwist_mtls_handshake(ssl);
}

int cwist_mtls_SSL_read(SSL *ssl, void *buf, int num) {
    if (!ssl) return -1;
    if (!buf || num <= 0) {
        ssl->last_err = SSL_ERROR_SSL;
        return -1;
    }
    int ret;
    do {
        ret = mbedtls_ssl_read(&ssl->ssl, (unsigned char *)buf, (size_t)num);
        /* TLS 1.3 post-handshake NewSessionTicket: consumed internally,
         * retry the read instead of surfacing it (OpenSSL does the same). */
    } while (ret == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET);
    if (ret > 0) {
        ssl->last_err = SSL_ERROR_NONE;
        return ret;
    }
    if (ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || ret == 0) {
        ssl->last_err = SSL_ERROR_ZERO_RETURN;
        return 0;
    }
    if (ret == MBEDTLS_ERR_SSL_WANT_READ) {
        ssl->last_err = SSL_ERROR_WANT_READ;
        return -1;
    }
    if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
        ssl->last_err = SSL_ERROR_WANT_WRITE;
        return -1;
    }
    cwist_mtls_set_err(ret);
    ssl->last_err = SSL_ERROR_SSL;
    return -1;
}

int cwist_mtls_SSL_write(SSL *ssl, const void *buf, int num) {
    if (!ssl) return -1;
    if (!buf || num < 0) {
        ssl->last_err = SSL_ERROR_SSL;
        cwist_mtls_wr_reset(ssl);
        return -1;
    }
    if (num == 0) {
        cwist_mtls_wr_reset(ssl);
        ssl->last_err = SSL_ERROR_NONE;
        return 0;
    }
    const unsigned char *p = (const unsigned char *)buf;
    int left = num;
    if (ssl->wr_pending && ssl->wr_total == num && ssl->wr_off > 0 && ssl->wr_off < num) {
        bool hash_match = cwist_mtls_wr_hash(p, (size_t)ssl->wr_off) == ssl->wr_hash;
        if (hash_match) {
            /* Retry of the same request after WANT_* (including moved buffers
             * under SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER): skip what already
             * went out; mbedTLS resumes its own partially flushed record. */
            ssl->wr_buf = p;
            p = p + ssl->wr_off;
            left = ssl->wr_total - ssl->wr_off;
        } else if (ssl->wr_buf == p) {
            /* Refuse to silently skip wr_off bytes if the caller reused the
             * same buffer with modified contents after abandoning a write. */
            cwist_mtls_wr_reset(ssl);
            ssl->last_err = SSL_ERROR_SSL;
            return -1;
        } else {
            cwist_mtls_wr_reset(ssl);
            ssl->wr_buf = p;
            ssl->wr_total = num;
        }
    } else {
        cwist_mtls_wr_reset(ssl);
        ssl->wr_buf = p;
        ssl->wr_total = num;
    }
    while (left > 0) {
        /* mbedtls_ssl_write sends at most one record (<= max fragment) per
         * call and returns the count; OpenSSL's SSL_write sends all num
         * bytes or fails, so keep going until the buffer is drained. */
        int ret = mbedtls_ssl_write(&ssl->ssl, p, (size_t)left);
        if (ret > 0) {
            ssl->wr_off += ret;
            p += ret;
            left -= ret;
            continue;
        }
        if (ret == MBEDTLS_ERR_SSL_WANT_READ) {
            ssl->last_err = SSL_ERROR_WANT_READ;
            ssl->wr_pending = 1;
            ssl->wr_hash =
                (ssl->wr_off > 0) ? cwist_mtls_wr_hash(ssl->wr_buf, (size_t)ssl->wr_off) : 0;
            return -1;
        }
        if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
            ssl->last_err = SSL_ERROR_WANT_WRITE;
            ssl->wr_pending = 1;
            ssl->wr_hash =
                (ssl->wr_off > 0) ? cwist_mtls_wr_hash(ssl->wr_buf, (size_t)ssl->wr_off) : 0;
            return -1;
        }
        if (ret != 0) cwist_mtls_set_err(ret);
        ssl->last_err = SSL_ERROR_SSL;
        cwist_mtls_wr_reset(ssl);
        return -1;
    }
    ssl->last_err = SSL_ERROR_NONE;
    cwist_mtls_wr_reset(ssl);
    return num;
}

int cwist_mtls_SSL_pending(const SSL *ssl) {
    if (!ssl) return 0;
    return (int)mbedtls_ssl_get_bytes_avail(&ssl->ssl);
}

int cwist_mtls_SSL_shutdown(SSL *ssl) {
    if (!ssl) return 0;
    cwist_mtls_wr_reset(ssl);
    int ret = mbedtls_ssl_close_notify(&ssl->ssl);
    if (ret == 0) {
        ssl->last_err = SSL_ERROR_NONE;
        return 1;
    }
    if (ret == MBEDTLS_ERR_SSL_WANT_READ) {
        ssl->last_err = SSL_ERROR_WANT_READ;
        return -1;
    }
    if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
        ssl->last_err = SSL_ERROR_WANT_WRITE;
        return -1;
    }
    cwist_mtls_set_err(ret);
    ssl->last_err = SSL_ERROR_SSL;
    return -1;
}

int cwist_mtls_SSL_get_error(const SSL *ssl, int ret) {
    (void)ret;
    if (!ssl) return SSL_ERROR_SSL;
    return ssl->last_err;
}

SSL_CTX *cwist_mtls_SSL_get_SSL_CTX(const SSL *ssl) {
    if (!ssl) return NULL;
    return ssl->sni_ctx ? ssl->sni_ctx : ssl->ctx;
}

SSL_CTX *cwist_mtls_SSL_set_SSL_CTX(SSL *ssl, SSL_CTX *ctx) {
    if (!ssl || !ctx) return NULL;
    pthread_mutex_lock(&ctx->lock);
    if (!ctx->cert || !ctx->pkey) {
        pthread_mutex_unlock(&ctx->lock);
        return NULL;
    }
    int ret = mbedtls_ssl_set_hs_own_cert(&ssl->ssl, &ctx->cert->crt, &ctx->pkey->pk);
    if (ret != 0) {
        pthread_mutex_unlock(&ctx->lock);
        cwist_mtls_set_err(ret);
        return NULL;
    }
    atomic_fetch_add_explicit(&ctx->refs, 1, memory_order_relaxed);
    pthread_mutex_unlock(&ctx->lock);
    if (ssl->sni_ctx) cwist_mtls_SSL_CTX_free(ssl->sni_ctx);
    ssl->sni_ctx = ctx;
    return ctx;
}

const char *cwist_mtls_SSL_get_servername(const SSL *ssl, int type) {
    if (!ssl || type != TLSEXT_NAMETYPE_host_name) return NULL;
    return ssl->sni_name[0] ? ssl->sni_name : NULL;
}

int cwist_mtls_SSL_session_reused(const SSL *ssl) {
    /* mbedTLS exposes no public per-connection resumption flag; the
     * resumed-handshake counter stays 0 on this backend. */
    (void)ssl;
    return 0;
}

int cwist_mtls_SSL_version(const SSL *ssl) {
    if (!ssl) return 0;
    const char *v = mbedtls_ssl_get_version(&ssl->ssl);
    if (v && strcmp(v, "TLSv1.3") == 0) return TLS1_3_VERSION;
    if (v && strcmp(v, "TLSv1.2") == 0) return TLS1_2_VERSION;
    return 0;
}

const char *cwist_mtls_SSL_get_cipher_name(const SSL *ssl) {
    if (!ssl) return NULL;
    int id = mbedtls_ssl_get_ciphersuite_id_from_ssl(&ssl->ssl);
    /* Report OpenSSL-style names so the observability buckets in https.c
     * classify the same way as on the BoringSSL backend. */
    switch (id) {
        case MBEDTLS_TLS1_3_AES_128_GCM_SHA256: return "TLS_AES_128_GCM_SHA256";
        case MBEDTLS_TLS1_3_AES_256_GCM_SHA384: return "TLS_AES_256_GCM_SHA384";
        case MBEDTLS_TLS1_3_CHACHA20_POLY1305_SHA256: return "TLS_CHACHA20_POLY1305_SHA256";
        case MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256:
            return "ECDHE-ECDSA-AES128-GCM-SHA256";
        case MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256: return "ECDHE-RSA-AES128-GCM-SHA256";
        case MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384:
            return "ECDHE-ECDSA-AES256-GCM-SHA384";
        case MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384: return "ECDHE-RSA-AES256-GCM-SHA384";
        case MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256:
            return "ECDHE-ECDSA-CHACHA20-POLY1305";
        case MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256:
            return "ECDHE-RSA-CHACHA20-POLY1305";
        default: return mbedtls_ssl_get_ciphersuite(&ssl->ssl);
    }
}

void cwist_mtls_SSL_get0_alpn_selected(const SSL *ssl, const unsigned char **data,
                                       unsigned int *len) {
    const char *p = ssl ? mbedtls_ssl_get_alpn_protocol(&ssl->ssl) : NULL;
    *data = (const unsigned char *)p;
    *len = p ? (unsigned int)strlen(p) : 0;
}

int cwist_mtls_SSL_set_tlsext_host_name(SSL *ssl, const char *name) {
    if (!ssl || !name) return 0;
    return mbedtls_ssl_set_hostname(&ssl->ssl, name) == 0 ? 1 : 0;
}

int cwist_mtls_SSL_set_alpn_protos(SSL *ssl, const unsigned char *protos, unsigned int protos_len) {
    /* Client-side per-connection ALPN (OpenSSL returns 0 on success). */
    if (!ssl || (!protos && protos_len > 0)) return -1;
    if (protos_len == 0) {
        ssl->alpn_list[0] = NULL;
        ssl->conf.MBEDTLS_PRIVATE(alpn_list) = NULL;
        return 0;
    }
    char tmp_names[2][16];
    unsigned int i = 0;
    int n = 0;
    while (i < protos_len) {
        unsigned int len = protos[i++];
        if (len > protos_len - i || len == 0 || len >= sizeof(tmp_names[0]) || n >= 2) {
            return -1;
        }
        if (memchr(protos + i, '\0', len) != NULL) {
            return -1;
        }
        memcpy(tmp_names[n], protos + i, len);
        tmp_names[n][len] = '\0';
        n++;
        i += len;
    }
    char prev_names[2][16];
    const char *prev_list[3];
    memcpy(prev_names, ssl->alpn_names, sizeof(prev_names));
    for (int k = 0; k < 3; k++) prev_list[k] = ssl->alpn_list[k];

    memcpy(ssl->alpn_names, tmp_names, sizeof(tmp_names));
    for (int k = 0; k < n; k++) ssl->alpn_list[k] = ssl->alpn_names[k];
    ssl->alpn_list[n] = NULL;
    if (mbedtls_ssl_conf_alpn_protocols(&ssl->conf, ssl->alpn_list) != 0) {
        memcpy(ssl->alpn_names, prev_names, sizeof(prev_names));
        for (int k = 0; k < 3; k++) ssl->alpn_list[k] = prev_list[k];
        return -1;
    }
    return 0;
}
