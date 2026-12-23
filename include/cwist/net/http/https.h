/**
 * @file https.h
 * @brief HTTPS/TLS wrapper interface.
 */

#ifndef __CWIST_HTTPS_H__
#define __CWIST_HTTPS_H__

#include <cwist/net/http/http.h>
#include <cwist/sys/err/cwist_err.h>
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <pthread.h>

#define HTTPS_THREAD_POOL_SIZE HTTP_THREAD_POOL_SIZE

/** --- SSL Structures --- */

typedef enum cwist_https_protocol {
    CWIST_HTTPS_PROTOCOL_NONE = 0,
    CWIST_HTTPS_PROTOCOL_HTTP11,
    CWIST_HTTPS_PROTOCOL_HTTP2,
    CWIST_HTTPS_PROTOCOL_HTTP3
} cwist_https_protocol;

typedef struct cwist_https_context {
    SSL_CTX *ctx;
    bool http2_enabled;
    bool http3_enabled;
    void *ticket_key; ///< Shared session-ticket key material (forked workers inherit it)
    /** Guards @p ctx against a concurrent cwist_https_reload_context() swap.
     * Readers hold it only across the pointer load and SSL_new() (which
     * takes the connection's own SSL_CTX reference); the reloader takes the
     * write side to publish the new context. */
    pthread_rwlock_t ctx_lock;
} cwist_https_context;

typedef struct cwist_https_connection {
    int fd;
    SSL *ssl;
    char *read_buf;
    size_t buf_len;
    bool negotiated_http2;
    cwist_https_protocol negotiated_protocol;
    bool http3_enabled;
    bool http2_sequenced_data; /*< Enable CWIST-specific sequenced DATA frames. */
    bool deferred;             /*< True when response processing has been deferred. */
    /* Idle parking (cwist_https_park). Internal to the HTTPS pool. */
    bool park_expired;         /*< Resumed because the parked idle deadline passed. */
    void *proto_state;         /*< Protocol session kept while parked (HTTP/2). */
    void (*proto_state_free)(void *state);
    struct cwist_https_context *pool_ctx; /*< Pool task that serves this connection. */
    void (*pool_handler)(struct cwist_https_connection *, void *);
    void *pool_user_ctx;
} cwist_https_connection;

/** Idle class of a parked connection; each class has its own expiry order. */
typedef enum cwist_https_park_class {
    CWIST_HTTPS_PARK_HTTP1 = 0, /*< Expiry closes the connection. */
    CWIST_HTTPS_PARK_HTTP2 = 1  /*< Expiry resubmits it with park_expired set (GOAWAY). */
} cwist_https_park_class;

typedef struct cwist_app cwist_app;

typedef struct cwist_https_options {
    bool enable_http2;
    bool enable_http3;
} cwist_https_options;

/** --- API Functions --- */

/**
 * @brief Hand an idle connection back to the HTTPS pool's park set.
 *
 * A pool thread that has nothing to read on @p conn calls this instead of
 * blocking in poll(): the connection is watched by one epoll thread and
 * resubmitted to the pool when bytes arrive, so an idle keep-alive
 * connection costs memory but no thread. Returns true when the connection
 * was parked; the caller must then return without touching @p conn again
 * (another pool thread may already be serving it). Returns false when
 * parking is unavailable (full GC, CWIST_HTTPS_PARK=0, shutdown); the
 * caller keeps serving the connection the blocking way.
 * @param idle_ms Idle budget before the class-specific expiry action.
 */
bool cwist_https_park(cwist_https_connection *conn, uint64_t idle_ms, cwist_https_park_class cls);

/** @brief True when @p conn has no buffered TLS bytes and nothing readable. */
bool cwist_https_conn_idle(cwist_https_connection *conn);

/**
 * @brief Idle keep-alive budget for parked HTTP/1.1 TLS connections, in ms.
 * CWIST_HTTPS_IDLE_TIMEOUT_MS overrides the default (CWIST_HTTP_TIMEOUT_MS,
 * the same 30 s the blocking header read waited).
 */
uint64_t cwist_https_idle_timeout_ms(void);

/**
 * Initialize the OpenSSL library and create an SSL context.
 * Loads certificate and private key.
 */
cwist_error_t cwist_https_init_context(cwist_https_context **ctx, const char *cert_path,
                                       const char *key_path);

/**
 * Initialize an HTTPS context with explicit transport options.
 * The HTTP/2 option only applies the standard TLS/ALPN profile today.
 * Application request handling remains HTTP/1.1 unless a frame engine is added.
 */
cwist_error_t cwist_https_init_context_with_options(cwist_https_context **ctx,
                                                    const char *cert_path, const char *key_path,
                                                    const cwist_https_options *options,
                                                    cwist_app *app);

/**
 * Destroy the HTTPS context and cleanup OpenSSL.
 */
void cwist_https_destroy_context(cwist_https_context *ctx);

/**
 * @brief Hot-reload the certificate chain and key of a live HTTPS context.
 *
 * Builds and fully validates a new SSL_CTX, then atomically swaps it into
 * @p ctx: established connections and in-progress handshakes keep running on
 * the old SSL_CTX (held alive by BoringSSL reference counting), while new
 * handshakes present the new certificate. The shared session-ticket key is
 * carried over, so session resumption survives the reload.
 *
 * Safe to call from any thread while listeners are serving.
 *
 * @param ctx HTTPS context created by cwist_https_init_context*().
 * @param cert_path Path to the new PEM certificate chain.
 * @param key_path Path to the new PEM private key.
 * @param app Application context for the PQC layer (may be NULL).
 * @return err.error.err_i16 == 0 on success; on failure the old certificate
 *         keeps serving.
 */
cwist_error_t cwist_https_reload_context(cwist_https_context *ctx, const char *cert_path,
                                         const char *key_path, cwist_app *app);

/**
 * @brief Register a hostname-specific certificate chain and private key for
 *        TLS SNI (Server Name Indication).
 *
 * Supports case-insensitive exact hostnames (e.g. "api.example.com") and
 * single-label wildcards (e.g. "*.example.com"). Exact matches take precedence
 * over wildcards. Re-registering an existing hostname atomically replaces its
 * certificate and key. Safe to call from any thread.
 *
 * @param ctx HTTPS context created by cwist_https_init_context*().
 * @param hostname Hostname pattern to match against the client's SNI extension.
 * @param cert_path Path to the PEM certificate chain.
 * @param key_path Path to the PEM private key.
 * @return cwist_error_t with err_i16 == 0 on success.
 */
cwist_error_t cwist_https_add_sni_cert(cwist_https_context *ctx, const char *hostname,
                                       const char *cert_path, const char *key_path);

/**
 * @brief Configure server-side mutual TLS (mTLS) client certificate verification.
 *
 * Loads trusted client CA certificates from @p ca_file and enables peer
 * verification on @p ctx (and any registered SNI contexts). Preserved across
 * cwist_https_reload_context().
 *
 * @param ctx HTTPS context created by cwist_https_init_context*().
 * @param ca_file Path to a PEM file containing trusted client CA certificates.
 * @param require_client_cert When true, reject clients that omit a certificate
 *        (SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT); when false,
 *        request and verify if presented (SSL_VERIFY_PEER).
 * @return cwist_error_t with err_i16 == 0 on success.
 */
cwist_error_t cwist_https_set_client_ca(cwist_https_context *ctx, const char *ca_file,
                                        bool require_client_cert);

/**
 * @brief Configure a DER-encoded OCSP response for TLS OCSP stapling.
 *
 * Installs a copy of @p der on @p ctx via SSL_CTX_set_ocsp_response() on
 * BoringSSL and preserves it across cwist_https_reload_context(). Pass
 * @p der == NULL and @p len == 0 to clear any stapled response.
 * On the mbedTLS backend (CWIST_TLS_MBEDTLS), OCSP stapling is unsupported
 * and this function fails closed with CWIST_FAILURE.
 *
 * @param ctx HTTPS context created by cwist_https_init_context*().
 * @param der DER-encoded OCSPResponse bytes, or NULL with len == 0 to clear.
 * @param len Length of @p der in bytes.
 * @return cwist_error_t with err_i16 == 0 on success.
 */
cwist_error_t cwist_https_set_ocsp_response(cwist_https_context *ctx, const uint8_t *der,
                                            size_t len);

/**
 * @brief Configure the automatic STEK (Session Ticket Encryption Key) rotation
 *        interval in seconds.
 *
 * CWIST keeps a multi-key ring (current + previous keys) so newly issued
 * session tickets use the newest key while tickets encrypted with previous
 * keys continue to decrypt seamlessly across rotation boundaries.
 *
 * @param ctx HTTPS context created by cwist_https_init_context*().
 * @param interval_sec Rotation interval in seconds (0 disables automatic
 *        time-based rotation; manual rotation via cwist_https_rotate_ticket_key()
 *        still works).
 * @return cwist_error_t with err_i16 == 0 on success.
 */
cwist_error_t cwist_https_set_ticket_rotation_sec(cwist_https_context *ctx, uint64_t interval_sec);

/**
 * @brief Immediately rotate the Session Ticket Encryption Key (STEK) ring.
 *
 * Mints a fresh random active key while keeping previous keys in the ring for
 * decrypting in-flight tickets. Safe to call from any thread.
 *
 * @param ctx HTTPS context created by cwist_https_init_context*().
 * @return cwist_error_t with err_i16 == 0 on success.
 */
cwist_error_t cwist_https_rotate_ticket_key(cwist_https_context *ctx);

/**
 * Perform SSL handshake on an accepted socket.
 * Returns a new cwist_https_connection wrapper.
 */
cwist_error_t cwist_https_accept(cwist_https_context *ctx, int client_fd,
                                 cwist_https_connection **conn);

/**
 * Returns true when ALPN negotiated h2 on this TLS connection.
 */
bool cwist_https_connection_uses_http2(const cwist_https_connection *conn);

/**
 * Returns the protocol selected by ALPN, or HTTP/1.1 when no higher protocol matched.
 */
cwist_https_protocol cwist_https_connection_protocol(const cwist_https_connection *conn);

/**
 * Close and free the HTTPS connection.
 */
void cwist_https_close_connection(cwist_https_connection *conn);

/**
 * Read data from the SSL connection and parse it as an HTTP request.
 * Uses cwist_http_parse_request internally.
 */
cwist_http_request *cwist_https_receive_request(cwist_https_connection *conn);

/**
 * Serialize an HTTP response and send it over the SSL connection.
 * Streams the header block and body separately (zero-copy; no intermediate
 * serialization blob) and supports pointer bodies and file streams.
 * CWIST_HTTPS_WRITE_TIMEOUT_MS bounds the complete response write (default:
 * 300000). A write also stops after 30 seconds without progress or promptly
 * after application/pool shutdown.
 */
cwist_error_t cwist_https_send_response(cwist_https_connection *conn, cwist_http_response *res);
cwist_error_t cwist_https_send_response_head(cwist_https_connection *conn,
                                             cwist_http_response *res);

/**
 * Helper to start a simple HTTPS server loop.
 * Note: The handler receives a cwist_https_connection pointer, not an int fd.
 */
cwist_error_t cwist_https_server_loop(int server_fd, cwist_https_context *ctx,
                                      void (*handler)(cwist_https_connection *conn, void *),
                                      void *user_ctx);

/**
 * Thread pool helpers for hybrid async-accept + threaded-process mode.
 */
int https_pool_init(void);
void https_pool_submit(int client_fd, cwist_https_context *ctx,
                       void (*handler)(cwist_https_connection *, void *), void *user_ctx);
void https_pool_submit_conn(cwist_https_connection *conn, cwist_https_context *ctx,
                            void (*handler)(cwist_https_connection *, void *), void *user_ctx);
void https_pool_destroy(void);

/**
 * @brief Accept a TLS connection without parking a worker on the handshake.
 * Completes the handshake inline when the ClientHello is already pending,
 * otherwise parks the connection with the handshake shepherd thread and
 * returns immediately.  Established sessions are submitted to the HTTPS
 * worker pool.  Safe to call from reactor callbacks.
 */
void cwist_https_dispatch(int client_fd, cwist_https_context *ctx,
                          void (*handler)(cwist_https_connection *, void *), void *user_ctx);

/** @brief Number of TLS handshakes currently parked in the shepherd. */
long cwist_https_pending_handshakes(void);

/* --- TLS observability counters (mirrored into the Prometheus /metrics
 * exposition by the metrics registry; see src/sys/metrics/metrics.c) --- */

/** @brief Total TLS handshakes that completed (full + resumed). */
long cwist_https_tls_handshakes_total(void);
/** @brief TLS handshakes completed via session resumption/ticket. */
long cwist_https_tls_handshakes_resumed_total(void);
/** @brief Handshakes that negotiated TLS 1.2. */
long cwist_https_tls_handshakes_tls12_total(void);
/** @brief Handshakes that negotiated TLS 1.3. */
long cwist_https_tls_handshakes_tls13_total(void);
/** @brief Handshakes negotiated with TLS_AES_128_GCM_SHA256. */
long cwist_https_tls_ciphers_aes128_gcm_total(void);
/** @brief Handshakes negotiated with TLS_AES_256_GCM_SHA384. */
long cwist_https_tls_ciphers_aes256_gcm_total(void);
/** @brief Handshakes negotiated with TLS_CHACHA20_POLY1305_SHA256. */
long cwist_https_tls_ciphers_chacha20_total(void);
/** @brief Handshakes negotiated with any other cipher. */
long cwist_https_tls_ciphers_other_total(void);
/** @brief Currently established TLS connections (wrap minus teardown). */
long cwist_https_tls_connections_active(void);

/** --- Error Codes --- */
/**
 * @brief Defined as errno-like constants used with `cwist_error_t` fields.
 * Values are declared elsewhere alongside their implementations.
 */

#endif
