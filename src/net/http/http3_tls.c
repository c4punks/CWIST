/**
 * @file http3_tls.c
 * @brief HTTP/3 TLS SSL_CTX lifecycle, session tickets, ALPN, early data, and context setters.
 */

#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#elif !defined(__FreeBSD__) && !defined(__NetBSD__) && !defined(__OpenBSD__) && \
    !defined(__DragonFly__)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif
#include "http3_internal.h"

/* ------------------------------------------------------------------ */
/* SSL context callback                                               */
/* ------------------------------------------------------------------ */

/**
 * @brief ea_get_ssl_ctx callback: pick the server SSL_CTX for a connection.
 * @param peer_ctx The cwist_http3_context registered as stream_if ctx.
 * @return Its current SSL_CTX, or NULL if @p peer_ctx is NULL.
 *
 * lsquic calls SSL_new() on the returned pointer right after this returns,
 * still on the engine thread, and the connection owns that reference from
 * then on. To bridge the window between this return and SSL_new() against a
 * concurrent cwist_http3_reload_context() swap-and-free, the callback takes
 * an extra reference and stores it in ssl_ctx_handout; the next handout (or
 * context destroy) drops the previous one, so at most one extra reference is
 * ever pinned.
 */
SSL_CTX *cwist_h3_priv_get_ssl_ctx(void *peer_ctx, const struct sockaddr *local) {
    (void)local;
    cwist_http3_context *h3_ctx = (cwist_http3_context *)peer_ctx;
    if (!h3_ctx) return NULL;
    pthread_rwlock_wrlock(&h3_ctx->ssl_ctx_lock);
    SSL_CTX *ssl_ctx = h3_ctx->ssl_ctx;
    if (ssl_ctx) SSL_CTX_up_ref(ssl_ctx);
    SSL_CTX *prev = h3_ctx->ssl_ctx_handout;
    h3_ctx->ssl_ctx_handout = ssl_ctx;
    pthread_rwlock_unlock(&h3_ctx->ssl_ctx_lock);
    if (prev) SSL_CTX_free(prev);
    return ssl_ctx;
}


/* ------------------------------------------------------------------ */
/* ALPN selection callback (BoringSSL)                                */
/* ------------------------------------------------------------------ */

/**
 * @brief ALPN selection callback (BoringSSL): pick "h3" or "h3-29".
 * @param out/onout Receives a pointer into the client's protocol list.
 * @retval SSL_TLSEXT_ERR_OK A supported protocol was selected.
 * @retval SSL_TLSEXT_ERR_ALERT_FATAL No supported protocol offered; abort
 *         the handshake with no_application_protocol (RFC 9001 section 8.1).
 */
int cwist_h3_priv_alpn_select_cb(SSL *ssl, const uint8_t **out, uint8_t *outlen,
                                   const uint8_t *in, unsigned inlen, void *arg) {
    (void)ssl;
    (void)arg;
    static const char *const protos[] = {"h3", "h3-29"};
    for (size_t p = 0; p < sizeof(protos) / sizeof(protos[0]); ++p) {
        const char *proto = protos[p];
        size_t plen = strlen(proto);
        const uint8_t *ptr = in;
        const uint8_t *end = in + inlen;
        while (ptr < end) {
            uint8_t len = *ptr++;
            if (ptr + len > end) break;
            if (len == plen && memcmp(ptr, proto, plen) == 0) {
                *out = ptr;
                *outlen = (uint8_t)plen;
                return SSL_TLSEXT_ERR_OK;
            }
            ptr += len;
        }
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}


/* ------------------------------------------------------------------ */
/* Context management                                                 */
/* ------------------------------------------------------------------ */

/* --- Shared session ticket key -------------------------------------------
 * Session resumption (and therefore 0-RTT early data) requires the server to
 * issue resumable tickets.  Mirrors the prefork-safe pattern used by the
 * HTTPS stack (src/net/http/https.c): one random key generated at context
 * creation and installed via an explicit ticket-key callback, so tickets
 * issued by one worker resume on any other (SO_REUSEPORT scatters
 * connections across workers).  The key lives for the process lifetime.
 * ------------------------------------------------------------------------- */
typedef struct cwist_h3_ticket_key {
    unsigned char name[16]; /* key_name sent in the ticket */
    unsigned char aes_key[32]; /* AES-256-CBC encryption key  */
    unsigned char hmac_key[32]; /* HMAC-SHA-256 MAC key        */
} cwist_h3_ticket_key;

static int g_h3_ticket_key_ex_data_idx = -1;
static pthread_once_t g_h3_ticket_key_ex_data_once = PTHREAD_ONCE_INIT;

/**
 * @brief pthread_once body: reserve the SSL_CTX ex-data slot that carries
 *        the per-context ticket key.
 */
static void cwist_h3_ticket_key_ex_data_init(void) {
    g_h3_ticket_key_ex_data_idx = SSL_CTX_get_ex_new_index(0, NULL, NULL, NULL, NULL);
}

/**
 * @brief BoringSSL session-ticket key callback (shared ticket-key scheme).
 * @param encrypt Non-zero when producing a new ticket, zero when resuming.
 * @retval 1 Key applied; proceed with the ticket.
 * @retval 0 Decline the ticket (unknown key name, missing key, or crypto
 *         setup failure); a full handshake results.
 *
 * One random key is generated per cwist_http3_context and installed here, so
 * tickets issued by one SO_REUSEPORT worker resume on any other.
 */
static int cwist_h3_ticket_key_cb(SSL *ssl, uint8_t *key_name, uint8_t *iv, EVP_CIPHER_CTX *ectx,
                                  HMAC_CTX *hctx, int encrypt) {
    SSL_CTX *ssl_ctx = ssl ? SSL_get_SSL_CTX(ssl) : NULL;
    const cwist_h3_ticket_key *key = NULL;
    if (ssl_ctx && g_h3_ticket_key_ex_data_idx >= 0) {
        key =
            (const cwist_h3_ticket_key *)SSL_CTX_get_ex_data(ssl_ctx, g_h3_ticket_key_ex_data_idx);
    }
    if (!key) return 0;

    if (encrypt) {
        memcpy(key_name, key->name, sizeof(key->name));
        if (RAND_bytes(iv, 16) != 1) return 0;
        if (EVP_EncryptInit_ex(ectx, EVP_aes_256_cbc(), NULL, key->aes_key, iv) != 1) return 0;
        if (HMAC_Init_ex(hctx, key->hmac_key, sizeof(key->hmac_key), EVP_sha256(), NULL) != 1)
            return 0;
        return 1;
    }

    if (memcmp(key_name, key->name, sizeof(key->name)) != 0) {
        return 0; /* Unknown key: decline the ticket, do a full handshake. */
    }
    if (EVP_DecryptInit_ex(ectx, EVP_aes_256_cbc(), NULL, key->aes_key, iv) != 1) return 0;
    if (HMAC_Init_ex(hctx, key->hmac_key, sizeof(key->hmac_key), EVP_sha256(), NULL) != 1) return 0;
    return 1;
}

/**
 * @brief Arm the server session cache and the shared ticket key so the
 *        context issues resumable tickets (prerequisite for 0-RTT).
 * @param ssl_ctx Context being configured.
 * @param key_io Ticket-key slot owned by the cwist_http3_context wrapper:
 *        when *key_io is NULL a fresh key is generated into it, otherwise the
 *        existing key is installed (a reloaded SSL_CTX keeps issuing and
 *        resuming tickets under the same key). The wrapper frees it.
 */
static void cwist_h3_setup_session_tickets(SSL_CTX *ssl_ctx, cwist_h3_ticket_key **key_io) {
    SSL_CTX_set_session_cache_mode(ssl_ctx, SSL_SESS_CACHE_SERVER);
    SSL_CTX_sess_set_cache_size(ssl_ctx, cwist_tls_sess_cache_size());

    pthread_once(&g_h3_ticket_key_ex_data_once, cwist_h3_ticket_key_ex_data_init);
    if (g_h3_ticket_key_ex_data_idx < 0) return;

    if (!*key_io) {
        cwist_h3_ticket_key *key = (cwist_h3_ticket_key *)cwist_alloc(sizeof(*key));
        if (!key) return;
        if (RAND_bytes((uint8_t *)key, sizeof(*key)) != 1) {
            cwist_free(key);
            return; /* Fall back to the library-internal (per-worker) keys. */
        }
        cwist_gc_scope_disown(key);
        *key_io = key;
    }
    SSL_CTX_set_ex_data(ssl_ctx, g_h3_ticket_key_ex_data_idx, *key_io);
    SSL_CTX_set_tlsext_ticket_key_cb(ssl_ctx, cwist_h3_ticket_key_cb);
}

/**
 * @brief Apply the common server-side SSL_CTX configuration.
 * @param early_data Non-zero to enable TLS 1.3 early data (0-RTT).
 * @param key_io Shared session-ticket key slot (see
 *        cwist_h3_setup_session_tickets()).
 * @return Always 0.  QUIC transport parameters are supplied by lsquic, not
 *         here.
 *
 * Pins TLS 1.3, installs default verify paths, the ALPN selection callback,
 * and the shared session-ticket key machinery.
 */
/* Record the negotiated key-exchange group on the connection's context once
 * the handshake completes (lsquic exposes no SSL accessor for its conns). */
/* Also tracks early data for the 0-RTT replay guard (see cwist_h3_priv_early_note()):
 * a connection is early from the moment its SSL accepts early data until
 * SSL_CB_HANDSHAKE_DONE, which BoringSSL raises once the client Finished has
 * been processed. */
static void cwist_h3_tls_info_cb(const SSL *ssl, int where, int ret) {
    (void)ret;
    lsquic_conn_t *conn = lsquic_ssl_to_conn(ssl);
    if (!conn) return;
    if (where & SSL_CB_HANDSHAKE_DONE) {
        h3_conn_ctx_t *cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(conn);
        if (cc) {
            cwist_h3_priv_early_forget((SSL *)ssl, false);
            cc->tls_group = SSL_get_group_id(ssl);
            cc->tls_early = 0;
            cc->tls_done = 1;
        } else {
            /* Keep any already-parked early-data entry until
             * cwist_h3_priv_early_claim() transfers it to the new conn ctx; record that
             * the handshake finished so post-handshake streams do not stay
             * stuck in early state. Only mark H3_EARLY_DONE when no entry is
             * parked and SSL_in_early_data() is still set. */
            pthread_once(&cwist_h3_priv_early_once, cwist_h3_priv_early_ex_init);
            if (cwist_h3_priv_early_ex_idx >= 0) {
                void *v = SSL_get_ex_data(ssl, cwist_h3_priv_early_ex_idx);
                if (v && v != H3_EARLY_DONE) {
                    h3_early_ssl_t *e = (h3_early_ssl_t *)v;
                    int group = SSL_get_group_id(ssl);
                    pthread_mutex_lock(&cwist_h3_priv_early_lock);
                    e->done = 1;
                    e->tls_group = group;
                    pthread_mutex_unlock(&cwist_h3_priv_early_lock);
                } else if (!v && SSL_in_early_data(ssl)) {
                    if (SSL_set_ex_data((SSL *)ssl, cwist_h3_priv_early_ex_idx, H3_EARLY_DONE) != 1) {
                        cwist_h3_priv_early_note_fail(conn);
                    }
                }
            }
        }
        return;
    }
    if (SSL_in_early_data(ssl)) cwist_h3_priv_early_note((SSL *)ssl, conn);
}

static int cwist_h3_ssl_ctx_init(SSL_CTX *ssl_ctx, int early_data, cwist_h3_ticket_key **key_io) {
    SSL_CTX_set_info_callback(ssl_ctx, cwist_h3_tls_info_cb);
    SSL_CTX_set_min_proto_version(ssl_ctx, TLS1_3_VERSION);
    SSL_CTX_set_max_proto_version(ssl_ctx, TLS1_3_VERSION);
    SSL_CTX_set_default_verify_paths(ssl_ctx);
    SSL_CTX_set_alpn_select_cb(ssl_ctx, cwist_h3_priv_alpn_select_cb, NULL);
    cwist_h3_setup_session_tickets(ssl_ctx, key_io);

    if (early_data) {
        SSL_CTX_set_early_data_enabled(ssl_ctx, 1);
    }

    /* Server-side QUIC transport parameters will be supplied by lsquic */
    return 0;
}

/**
 * @brief Scrub and free a session-ticket key allocated by
 *        cwist_h3_setup_session_tickets().
 */
static void cwist_h3_free_ticket_key(cwist_h3_ticket_key *key) {
    if (key) {
        OPENSSL_cleanse(key, sizeof(*key));
        cwist_free(key);
    }
}

/**
 * @brief Build a fully configured HTTP/3 server SSL_CTX from PEM files.
 * @param out Receives the new SSL_CTX (caller owns the reference).
 * @param cert_path PEM file with the certificate chain.
 * @param key_path PEM file with the private key.
 * @param early_data Non-zero to enable TLS 1.3 early data.
 * @param key_io Shared session-ticket key slot (generated when NULL).
 * @return err.error.err_i16 == 0 on success.
 *
 * Shared by cwist_http3_init_context() and cwist_http3_reload_context().
 */
static cwist_error_t cwist_h3_build_ssl_ctx(SSL_CTX **out, const char *cert_path,
                                            const char *key_path, int early_data,
                                            cwist_h3_ticket_key **key_io) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);

    const SSL_METHOD *method = TLS_method();
    SSL_CTX *ssl_ctx = SSL_CTX_new(method);
    if (!ssl_ctx) {
        err.error.err_i16 = -1;
        return err;
    }

    cwist_h3_ssl_ctx_init(ssl_ctx, early_data, key_io);

    if (SSL_CTX_use_certificate_chain_file(ssl_ctx, cert_path) <= 0 ||
        SSL_CTX_use_PrivateKey_file(ssl_ctx, key_path, SSL_FILETYPE_PEM) <= 0) {
        SSL_CTX_free(ssl_ctx);
        err.error.err_i16 = -1;
        return err;
    }

    if (cwist_tls_autoload_intermediates(ssl_ctx) < 0) {
        SSL_CTX_free(ssl_ctx);
        err.error.err_i16 = -1;
        return err;
    }

    if (SSL_CTX_check_private_key(ssl_ctx) != 1) {
        SSL_CTX_free(ssl_ctx);
        err.error.err_i16 = -1;
        return err;
    }

    *out = ssl_ctx;
    err.error.err_i16 = 0;
    return err;
}

/**
 * @brief Create an HTTP/3 server context from a certificate/key pair.
 * @param ctx Receives the new context.
 * @param cert_path PEM file with the certificate chain.
 * @param key_path PEM file with the private key.
 * @return err.error.err_i16 == 0 on success; -1 on bad arguments, TLS setup
 *         failure, or OOM.  On failure all partial state is unwound and
 *         *ctx is untouched.
 *
 * Takes a process-wide lsquic reference (released by
 * cwist_http3_destroy_context()).
 */
cwist_error_t cwist_http3_init_context(cwist_http3_context **ctx, const char *cert_path,
                                       const char *key_path) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!ctx || !cert_path || !key_path) {
        err.error.err_i16 = -1;
        return err;
    }

    cwist_h3_global_acquire();

    cwist_h3_ticket_key *tkey = NULL;
    SSL_CTX *ssl_ctx = NULL;
    err = cwist_h3_build_ssl_ctx(&ssl_ctx, cert_path, key_path, 0, &tkey);
    if (!cwist_error_is_ok(&err)) {
        cwist_h3_free_ticket_key(tkey);
        cwist_h3_global_release();
        return err;
    }

    *ctx = (cwist_http3_context *)cwist_alloc(sizeof(cwist_http3_context));
    if (!*ctx) {
        SSL_CTX_free(ssl_ctx);
        cwist_h3_free_ticket_key(tkey);
        cwist_h3_global_release();
        err.error.err_i16 = -1;
        return err;
    }

    cwist_gc_scope_disown(*ctx);
    memset(*ctx, 0, sizeof(cwist_http3_context));
    (*ctx)->ssl_ctx = ssl_ctx;
    (*ctx)->udp_fd = -1;
    (*ctx)->allow_migration = 1; /* on unless the application turns it off */
    (*ctx)->ticket_key = tkey;
    pthread_rwlock_init(&(*ctx)->ssl_ctx_lock, NULL);
    err.error.err_i16 = 0;
    return err;
}

/**
 * @brief Create an HTTP/3 server context with an ephemeral self-signed
 *        certificate ("localhost", RSA-2048, 1-year validity).
 * @param ctx Receives the new context.
 * @return err.error.err_i16 == 0 on success; -1 on TLS setup failure or OOM.
 *         On failure all partial state is unwound.
 *
 * Intended for tests and local deployments where provisioning a real
 * certificate is impractical.  Takes a process-wide lsquic reference
 * (released by cwist_http3_destroy_context()).
 */
cwist_error_t cwist_http3_init_context_ephemeral(cwist_http3_context **ctx) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!ctx) {
        err.error.err_i16 = -1;
        return err;
    }

    cwist_h3_global_acquire();

    cwist_h3_ticket_key *tkey = NULL;
    const SSL_METHOD *method = TLS_method();
    SSL_CTX *ssl_ctx = SSL_CTX_new(method);
    if (!ssl_ctx) {
        cwist_h3_global_release();
        err.error.err_i16 = -1;
        return err;
    }

    cwist_h3_ssl_ctx_init(ssl_ctx, 0, &tkey);

    EVP_PKEY_CTX *pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
    if (!pctx) {
        cwist_h3_free_ticket_key(tkey);
        SSL_CTX_free(ssl_ctx);
        cwist_h3_global_release();
        err.error.err_i16 = -1;
        return err;
    }
    if (EVP_PKEY_keygen_init(pctx) <= 0 || EVP_PKEY_CTX_set_rsa_keygen_bits(pctx, 2048) <= 0) {
        EVP_PKEY_CTX_free(pctx);
        cwist_h3_free_ticket_key(tkey);
        SSL_CTX_free(ssl_ctx);
        cwist_h3_global_release();
        err.error.err_i16 = -1;
        return err;
    }
    EVP_PKEY *pkey = NULL;
    if (EVP_PKEY_keygen(pctx, &pkey) <= 0 || !pkey) {
        EVP_PKEY_CTX_free(pctx);
        cwist_h3_free_ticket_key(tkey);
        SSL_CTX_free(ssl_ctx);
        cwist_h3_global_release();
        err.error.err_i16 = -1;
        return err;
    }
    EVP_PKEY_CTX_free(pctx);

    X509 *x509 = X509_new();
    if (!x509) {
        EVP_PKEY_free(pkey);
        cwist_h3_free_ticket_key(tkey);
        SSL_CTX_free(ssl_ctx);
        cwist_h3_global_release();
        err.error.err_i16 = -1;
        return err;
    }
    ASN1_INTEGER_set(X509_get_serialNumber(x509), 1);
    X509_gmtime_adj(X509_get_notBefore(x509), 0);
    X509_gmtime_adj(X509_get_notAfter(x509), 31536000L);
    X509_set_pubkey(x509, pkey);

    /* Self-signed subject */
    X509_NAME *subj = X509_get_subject_name(x509);
    X509_NAME_add_entry_by_txt(subj, "CN", MBSTRING_ASC, (const unsigned char *)"localhost", -1, -1,
                               0);
    X509_set_issuer_name(x509, subj);
    X509_sign(x509, pkey, EVP_sha256());

    if (SSL_CTX_use_certificate(ssl_ctx, x509) != 1 || SSL_CTX_use_PrivateKey(ssl_ctx, pkey) != 1) {
        X509_free(x509);
        EVP_PKEY_free(pkey);
        cwist_h3_free_ticket_key(tkey);
        SSL_CTX_free(ssl_ctx);
        cwist_h3_global_release();
        err.error.err_i16 = -1;
        return err;
    }

    X509_free(x509);
    EVP_PKEY_free(pkey);

    *ctx = (cwist_http3_context *)cwist_alloc(sizeof(cwist_http3_context));
    if (!*ctx) {
        cwist_h3_free_ticket_key(tkey);
        SSL_CTX_free(ssl_ctx);
        cwist_h3_global_release();
        err.error.err_i16 = -1;
        return err;
    }

    cwist_gc_scope_disown(*ctx);
    memset(*ctx, 0, sizeof(cwist_http3_context));
    (*ctx)->ssl_ctx = ssl_ctx;
    (*ctx)->udp_fd = -1;
    (*ctx)->allow_migration = 1; /* on unless the application turns it off */
    (*ctx)->ticket_key = tkey;
    pthread_rwlock_init(&(*ctx)->ssl_ctx_lock, NULL);
    err.error.err_i16 = 0;
    return err;
}

/**
 * @brief Graceful shutdown: send GOAWAY on every live connection (and stop
 *        accepting new ones), then give the engine one chance to flush the
 *        queued packets before teardown.
 *
 * lsquic_engine_cooldown() marks full connections going away (GOAWAY per
 * RFC 9114 Section 5.2); the ensuing lsquic_engine_destroy() closes them with
 * CONNECTION_CLOSE/H3_NO_ERROR instead of leaving clients hanging on
 * silence.  No-op when the engine was never created.
 */
void cwist_h3_priv_engine_graceful_stop(cwist_http3_context *ctx) {
    lsquic_engine_t *engine = (lsquic_engine_t *)ctx->engine;
    if (!engine) return;
    lsquic_engine_cooldown(engine);
    lsquic_engine_process_conns(engine);
    if (ctx->udp_fd >= 0 && lsquic_engine_has_unsent_packets(engine)) {
        lsquic_engine_send_unsent_packets(engine);
    }
}

/**
 * @brief Destroy a context: graceful engine stop, engine destroy, hset
 *        sweep, SSL_CTX and ticket-key teardown, context free.
 * @param ctx Context from cwist_http3_init_context*(); may be NULL (no-op).
 *
 * Releases the process-wide lsquic reference taken at init.  Must not be
 * called concurrently with cwist_http3_server_loop() on the same context.
 */
void cwist_http3_destroy_context(cwist_http3_context *ctx) {
    if (ctx) {
        if (ctx->engine) {
            cwist_h3_priv_engine_graceful_stop(ctx);
            lsquic_engine_destroy((lsquic_engine_t *)ctx->engine);
            ctx->engine = NULL;
        }
        cwist_h3_priv_hset_sweep(ctx);
        if (ctx->ssl_ctx) {
            SSL_CTX_free(ctx->ssl_ctx);
            ctx->ssl_ctx = NULL;
        }
        if (ctx->ssl_ctx_handout) {
            SSL_CTX_free(ctx->ssl_ctx_handout);
            ctx->ssl_ctx_handout = NULL;
        }
        pthread_rwlock_destroy(&ctx->ssl_ctx_lock);
        /* The shared ticket key outlives every SSL_CTX it was installed on:
         * retired reload predecessors die with their last connection, all
         * closed by the engine destroy above. */
        cwist_h3_free_ticket_key((cwist_h3_ticket_key *)ctx->ticket_key);
        ctx->ticket_key = NULL;
        cwist_free(ctx->tls_groups);
        cwist_free(ctx);
        cwist_h3_global_release();
    }
}

int cwist_http3_internal_set_tls_groups(cwist_http3_context *ctx, const char *groups) {
    if (!ctx || !groups) return -1;
    char *copy = cwist_strdup(groups);
    if (!copy) return -1;
    pthread_rwlock_wrlock(&ctx->ssl_ctx_lock);
    int ok = ctx->ssl_ctx && SSL_CTX_set1_groups_list(ctx->ssl_ctx, groups) == 1;
    if (ok) {
        cwist_free(ctx->tls_groups);
        ctx->tls_groups = copy;
    }
    pthread_rwlock_unlock(&ctx->ssl_ctx_lock);
    if (!ok) cwist_free(copy);
    return ok ? 0 : -1;
}

/**
 * @brief Swap in a new certificate chain and key without dropping QUIC
 *        connections. See the public contract in http3.h.
 */
cwist_error_t cwist_http3_reload_context(cwist_http3_context *ctx, const char *cert_path,
                                         const char *key_path) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!ctx || !cert_path || !key_path) {
        err.error.err_i16 = -1;
        return err;
    }

    int early_data = 0;
    char *tls_groups = NULL;
    cwist_h3_ticket_key *existing_tkey = NULL;
    pthread_rwlock_rdlock(&ctx->ssl_ctx_lock);
    early_data = __atomic_load_n(&ctx->early_data_enabled, __ATOMIC_ACQUIRE);
    existing_tkey = (cwist_h3_ticket_key *)ctx->ticket_key;
    if (ctx->tls_groups) {
        tls_groups = cwist_strdup(ctx->tls_groups);
        if (!tls_groups) {
            pthread_rwlock_unlock(&ctx->ssl_ctx_lock);
            err.error.err_i16 = -1;
            return err;
        }
    }
    pthread_rwlock_unlock(&ctx->ssl_ctx_lock);

    /* The wrapper owns the shared ticket key; the new SSL_CTX reuses it, so
     * tickets issued before the reload still resume afterwards. */
    SSL_CTX *new_ctx = NULL;
    cwist_h3_ticket_key *tkey = existing_tkey;
    err = cwist_h3_build_ssl_ctx(&new_ctx, cert_path, key_path, early_data, &tkey);
    if (!cwist_error_is_ok(&err)) {
        if (tkey != existing_tkey) cwist_h3_free_ticket_key(tkey);
        cwist_free(tls_groups);
        return err;
    }
    /* Key-exchange policy (PQC layer) survives the certificate swap. */
    if (tls_groups && SSL_CTX_set1_groups_list(new_ctx, tls_groups) != 1) {
        SSL_CTX_free(new_ctx);
        if (tkey != existing_tkey) cwist_h3_free_ticket_key(tkey);
        cwist_free(tls_groups);
        err.error.err_i16 = -1;
        return err;
    }

    pthread_rwlock_wrlock(&ctx->ssl_ctx_lock);
    if (tkey != existing_tkey) {
        if (!ctx->ticket_key) {
            ctx->ticket_key = tkey;
        } else {
            /* Another concurrent reload initialized ctx->ticket_key first. */
            if (g_h3_ticket_key_ex_data_idx >= 0) {
                SSL_CTX_set_ex_data(new_ctx, g_h3_ticket_key_ex_data_idx, ctx->ticket_key);
            }
            cwist_h3_free_ticket_key(tkey);
        }
    }
    int cur_early_data = __atomic_load_n(&ctx->early_data_enabled, __ATOMIC_ACQUIRE);
    if (cur_early_data != early_data) {
        SSL_CTX_set_early_data_enabled(new_ctx, cur_early_data ? 1 : 0);
    }
    if (ctx->tls_groups && (!tls_groups || strcmp(ctx->tls_groups, tls_groups) != 0)) {
        if (SSL_CTX_set1_groups_list(new_ctx, ctx->tls_groups) != 1) {
            pthread_rwlock_unlock(&ctx->ssl_ctx_lock);
            SSL_CTX_free(new_ctx);
            cwist_free(tls_groups);
            err.error.err_i16 = -1;
            return err;
        }
    }
    SSL_CTX *old_ctx = ctx->ssl_ctx;
    ctx->ssl_ctx = new_ctx;
    pthread_rwlock_unlock(&ctx->ssl_ctx_lock);

    cwist_free(tls_groups);

    /* Drops only the listener's reference; the handout pin and live
     * connections hold their own. */
    if (old_ctx) SSL_CTX_free(old_ctx);

    err.error.err_i16 = 0;
    return err;
}

/**
 * @brief Return the last CONNECTION_CLOSE received from a peer.
 * @param app_error_out Receives whether the close carried an application
 *                      error (may be NULL).
 * @param code_out Receives the error code (may be NULL).
 * @param reason_buf Receives the NUL-terminated reason text, truncated to
 *                   fit (may be NULL).
 * @param buf_len Capacity of @p reason_buf.
 * @retval 0 A close frame has been recorded and the outputs were filled.
 * @retval -1 No CONNECTION_CLOSE has been received (or @p ctx is NULL).
 *
 * The engine thread publishes the fields with a release store of
 * last_close_received, which this reads with acquire. A later close frame
 * rewrites them, so read them once the serve loop has stopped.
 */
int cwist_http3_last_close_error(const cwist_http3_context *ctx, bool *app_error_out,
                                 uint64_t *code_out, char *reason_buf, size_t buf_len) {
    if (!ctx || !__atomic_load_n(&ctx->last_close_received, __ATOMIC_ACQUIRE)) return -1;
    if (app_error_out) *app_error_out = ctx->last_close_app_error == 1;
    if (code_out) *code_out = ctx->last_close_code;
    if (reason_buf && buf_len > 0) {
        size_t n = strlen(ctx->last_close_reason);
        if (n >= buf_len) n = buf_len - 1;
        memcpy(reason_buf, ctx->last_close_reason, n);
        reason_buf[n] = '\0';
    }
    return 0;
}


/**
 * @brief Whether a method is idempotent (RFC 9110 section 9.2.2); backs the
 *        public cwist_http3_method_is_idempotent().
 */
static bool h3_method_is_idempotent(cwist_http_method_t method) {
    switch (method) {
        case CWIST_HTTP_GET:
        case CWIST_HTTP_HEAD:
        case CWIST_HTTP_PUT:
        case CWIST_HTTP_DELETE:
        case CWIST_HTTP_OPTIONS: return true;
        default: return false;
    }
}


/* ------------------------------------------------------------------ */
/* Push, Priority, and 0-RTT APIs                                     */
/* ------------------------------------------------------------------ */

/**
 * @brief Enable or disable HTTP/3 server push for this context.
 * Takes effect at cwist_http3_server_loop() time (lsquic engine setting).
 */
void cwist_http3_set_push_enabled(cwist_http3_context *ctx, int enabled) {
    if (ctx) ctx->push_enabled = enabled;
}

/**
 * @brief Enable or disable TLS 1.3 early data (0-RTT) on the context.
 *
 * Enabling also arms the replay guard (only bodiless GET, HEAD and OPTIONS
 * are served from early data) unless the application overrides it with
 * cwist_http3_set_early_data_guard().
 */
void cwist_http3_set_early_data(cwist_http3_context *ctx, bool enabled) {
    if (!ctx) return;
    pthread_rwlock_wrlock(&ctx->ssl_ctx_lock);
    if (ctx->ssl_ctx) {
        SSL_CTX_set_early_data_enabled(ctx->ssl_ctx, enabled ? 1 : 0);
        if (enabled) {
            /* Replay protection is opt-out: restrict 0-RTT requests to safe
             * methods unless the application overrides the guard. */
            __atomic_store_n(&ctx->early_data_guard, 1, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&ctx->early_data_enabled, enabled ? 1 : 0, __ATOMIC_RELEASE);
    }
    pthread_rwlock_unlock(&ctx->ssl_ctx_lock);
}

/**
 * @brief Enable or disable the 0-RTT replay guard.
 *
 * While armed, requests received before the TLS handshake completes are
 * refused with 425 (RFC 8470 section 5.2) unless they are GET, HEAD or
 * OPTIONS without a body, and at most H3_EARLY_MAX_REQUESTS per connection.
 */
void cwist_http3_set_early_data_guard(cwist_http3_context *ctx, int enabled) {
    if (ctx) __atomic_store_n(&ctx->early_data_guard, enabled ? 1 : 0, __ATOMIC_RELEASE);
}

/**
 * @brief String-based idempotency check (RFC 9110), used by tests and
 *        external checks.
 * @retval 1 The method is idempotent (GET/HEAD/PUT/DELETE/OPTIONS/TRACE).
 * @retval 0 NULL input or a non-idempotent/unknown method.
 */
int cwist_http3_method_is_idempotent(const char *method_str) {
    if (!method_str) return 0;
    /* TRACE is absent from cwist_http_method_t; match it by name. */
    if (strcasecmp(method_str, "TRACE") == 0) return 1;
    return h3_method_is_idempotent(cwist_http_string_to_method(method_str)) ? 1 : 0;
}


/* ------------------------------------------------------------------ */
/* Resilience knobs                                                   */
/* ------------------------------------------------------------------ */

/**
 * @brief Set the connection idle timeout (milliseconds; <= 0 keeps lsquic's
 * default of 30 s). lsquic counts whole seconds: values round up, and
 * anything above 600 s is capped at 600 s. Takes effect at
 * cwist_http3_server_loop() time.
 */
void cwist_http3_set_idle_timeout(cwist_http3_context *ctx, int ms) {
    if (ctx) ctx->idle_timeout_ms = ms > 0 ? ms : 0;
}

/**
 * @brief Set the handshake timeout (milliseconds, <= 0 keeps lsquic's
 * default).
 * Takes effect at cwist_http3_server_loop() time.
 */
void cwist_http3_set_handshake_timeout(cwist_http3_context *ctx, int ms) {
    if (ctx) ctx->handshake_timeout_ms = ms > 0 ? ms : 0;
}

/**
 * @brief Set the keep-alive ping period (milliseconds, <= 0 keeps lsquic's
 * default). Rounded up to whole seconds. Takes effect at
 * cwist_http3_server_loop() time.
 */
void cwist_http3_set_ping_period(cwist_http3_context *ctx, int ms) {
    if (ctx) ctx->ping_period_ms = ms > 0 ? ms : 0;
}

/**
 * @brief Set the no-progress timeout (milliseconds, <= 0 keeps lsquic's
 * default). Rounded up to whole seconds. Takes effect at
 * cwist_http3_server_loop() time.
 */
void cwist_http3_set_noprogress_timeout(cwist_http3_context *ctx, int ms) {
    if (ctx) ctx->noprogress_timeout_ms = ms > 0 ? ms : 0;
}

/* ------------------------------------------------------------------ */
/* Datagram API                                                       */
/* ------------------------------------------------------------------ */

/**
 * @brief Enable or disable H3 datagrams for this context.
 *
 * Note: enabling WebTransport forces the datagram engine settings on
 * regardless of this knob.
 */
void cwist_http3_set_datagram_enabled(cwist_http3_context *ctx, int enabled) {
    if (ctx) ctx->datagram_enabled = enabled;
}

/**
 * @brief Register the callback for incoming H3/WebTransport datagrams.
 * @param user_ctx Passed through as the last argument of @p cb.
 */
void cwist_http3_set_datagram_callback(cwist_http3_context *ctx,
                                       void (*cb)(const void *data, size_t len, void *user_ctx),
                                       void *user_ctx) {
    if (ctx) {
        ctx->datagram_cb = cb;
        ctx->datagram_user_ctx = user_ctx;
    }
}

void cwist_http3_set_datagram_conn_callback(cwist_http3_context *ctx,
                                            void (*cb)(void *conn, const void *data, size_t len,
                                                       void *user_ctx),
                                            void *user_ctx) {
    if (ctx) {
        ctx->datagram_conn_cb = cb;
        ctx->datagram_conn_user_ctx = user_ctx;
    }
}

