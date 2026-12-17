/**
 * @file http3.h
 * @brief HTTP/3 (QUIC-based) Protocol Definitions for CWIST.
 */

#ifndef __CWIST_HTTP3_H__
#define __CWIST_HTTP3_H__

#include <cwist/net/http/http.h>
#include <cwist/sys/err/cwist_err.h>
#include <openssl/ssl.h>
#include <stdbool.h>
#include <stdint.h>
#include <pthread.h>

/** --- Forward Declarations --- */

typedef struct cwist_http3_context cwist_http3_context;

/**
 * @brief Callback function type for handling WebTransport sessions over HTTP/3.
 *
 * @param req Parsed HTTP request object (CONNECT with :protocol=webtransport).
 * @param res HTTP response object to be populated (e.g., 200 OK to accept).
 * @param stream Opaque CWIST WebTransport session handle.
 */
typedef void (*cwist_webtransport_handler_func)(cwist_http_request *req, cwist_http_response *res,
                                                void *stream);

/** --- HTTP/3 Structures --- */

/**
 * @brief HTTP/3 server context encapsulating lsquic/BoringSSL settings.
 */
struct cwist_http3_context {
    SSL_CTX *ssl_ctx; /**< BoringSSL server context */
    int udp_fd;       /**< Underlying UDP socket descriptor */
    void *engine;     /**< Opaque lsquic_engine_t pointer */
    void (*handler)(void *user_ctx, cwist_http_request *req, cwist_http_response *res);
    void *user_ctx;
    volatile int running; /**< Set to 0 to gracefully stop server_loop; from another thread use
                               __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE). */
    int push_enabled;     /**< HTTP/3 server push enabled */
    int early_data_enabled; /**< 0-RTT early data enabled */
    int early_data_guard;   /**< Restrict 0-RTT requests to idempotent methods */
    int allow_migration;  /**< QUIC connection migration enabled (default 1; set 0 before
                               cwist_http3_server_loop() to turn it off) */
    int datagram_enabled; /**< QUIC datagram extension enabled */
    void (*datagram_cb)(const void *data, size_t len, void *user_ctx);
    void *datagram_user_ctx;
    cwist_webtransport_handler_func wt_handler; /**< WebTransport session handler */
    void (*wt_new_stream_handler)(void *stream,
                                  void *user_ctx); /**< Callback for new WT data streams */
    void *wt_new_stream_ctx; /**< User context for wt_new_stream_handler */
    int idle_timeout_ms;       /**< 0 = use lsquic default (30s); rounded up to seconds,
                                    capped at 600 s */
    int handshake_timeout_ms;  /**< 0 = use lsquic default (10s) */
    int ping_period_ms;        /**< 0 = use lsquic default (server: none) */
    int noprogress_timeout_ms; /**< 0 = use lsquic default (60s server) */
    void *hsets; /**< Head of tracked cwist_h3_hset list (internal; swept on engine destroy) */
    /* Hot reload (cwist_http3_reload_context): ssl_ctx is swapped under
     * ssl_ctx_lock. ssl_ctx_handout pins the SSL_CTX most recently handed to
     * lsquic's per-connection ea_get_ssl_ctx callback until the next handout
     * or destroy, bridging the window between the callback returning a
     * pointer and lsquic's SSL_new() taking the connection's own reference.
     * ticket_key owns the shared session-ticket key material installed on
     * every SSL_CTX this context has used, so QUIC session resumption (and
     * 0-RTT) survives a reload. */
    pthread_rwlock_t ssl_ctx_lock;
    SSL_CTX *ssl_ctx_handout;
    void *ticket_key;
    /* Last CONNECTION_CLOSE frame received from a peer by any connection of
     * this context. Written on the engine thread from lsquic's close-frame
     * callback; read via cwist_http3_last_close_error() for post-serve
     * diagnostics (call after the serve loop has stopped). */
    volatile int last_close_received; /**< Non-zero once a close frame was recorded */
    int last_close_app_error;         /**< 0 transport, 1 application, -1 unknown */
    uint64_t last_close_code;         /**< QUIC transport or H3 application error code */
    char last_close_reason[256];      /**< Peer reason phrase, NUL-terminated */
    /* Appended in 4.x; internal, not part of the API surface. */
    void *async_queue; /**< Deferred-response queue of the running server loop (internal) */
    char *tls_groups;  /**< Key-exchange groups re-applied on reload, e.g. PQC (internal) */
    /* Appended in 4.x: see cwist_http3_set_datagram_conn_callback(). */
    void (*datagram_conn_cb)(void *conn, const void *data, size_t len, void *user_ctx);
    void *datagram_conn_user_ctx;
};

/**
 * @brief Callback function type for handling HTTP/3 requests.
 *
 * @param user_ctx Opaque pointer for user context.
 * @param req Parsed HTTP request object.
 * @param res HTTP response object to be populated by the handler.
 */
typedef void (*cwist_http3_request_handler_func)(void *user_ctx, cwist_http_request *req,
                                                 cwist_http_response *res);

/**
 * @brief Callback function type for handling WebTransport sessions over HTTP/3.
 *
 * @param req Parsed HTTP request object (CONNECT with :protocol=webtransport).
 * @param res HTTP response object to be populated (e.g., 200 OK to accept).
 * @param stream Opaque CWIST WebTransport session handle.
 */
/** --- API Functions --- */

/**
 * @brief Initialize an HTTP/3 context with a certificate.
 */
cwist_error_t cwist_http3_init_context(cwist_http3_context **ctx, const char *cert_path,
                                       const char *key_path);

/**
 * @brief Initialize an HTTP/3 context with an ephemeral self-signed certificate.
 */
cwist_error_t cwist_http3_init_context_ephemeral(cwist_http3_context **ctx);

/**
 * @brief Destroy an HTTP/3 context.
 */
void cwist_http3_destroy_context(cwist_http3_context *ctx);

/**
 * @brief Hot-reload the certificate chain and key of a live HTTP/3 context.
 *
 * Builds and fully validates a new SSL_CTX, then swaps it into @p ctx under
 * its lock: lsquic's per-connection SSL_CTX lookup picks up the new
 * certificate for new handshakes, while established QUIC connections keep
 * their own SSL reference and finish on the old one. The shared
 * session-ticket key is carried over, so QUIC session resumption (and 0-RTT,
 * when enabled) survives the reload.
 *
 * Safe to call from any thread while cwist_http3_server_loop() is running on
 * @p ctx.
 *
 * @param ctx HTTP/3 context created by cwist_http3_init_context().
 * @param cert_path Path to the new PEM certificate chain.
 * @param key_path Path to the new PEM private key.
 * @return err.error.err_i16 == 0 on success; on failure the old certificate
 *         keeps serving.
 */
cwist_error_t cwist_http3_reload_context(cwist_http3_context *ctx, const char *cert_path,
                                         const char *key_path);

/**
 * @brief Run the HTTP/3 server event loop.
 */
cwist_error_t cwist_http3_server_loop(int udp_fd, cwist_http3_context *ctx,
                                      cwist_http3_request_handler_func handler, void *user_ctx);

/** --- Advanced Features --- */

/**
 * @brief Enable or disable server-side 0-RTT early data on the given context.
 *
 * Early data is disabled by default because 0-RTT payloads are replayable:
 * BoringSSL does not provide replay suppression for QUIC early data, so an
 * attacker can re-send captured 0-RTT packets.  Only opt in when the
 * application can tolerate replays (or relies on the built-in replay
 * guard, see cwist_http3_set_early_data_guard()).
 *
 * The flag is applied immediately to the context's SSL_CTX and stored so the
 * server loop can enforce the replay guard.  Works for both
 * cwist_http3_init_context() and cwist_http3_init_context_ephemeral().
 *
 * Note: enabling early data also requires session resumption; the H3 SSL_CTX
 * is configured with a server session cache and a shared ticket key at
 * context creation so tickets (and thus 0-RTT) work across prefork workers.
 *
 * @param ctx     HTTP/3 context.
 * @param enabled true to accept 0-RTT early data, false to reject it.
 */
void cwist_http3_set_early_data(cwist_http3_context *ctx, bool enabled);

/**
 * @brief Enable or disable the 0-RTT replay guard (default ON when early
 *        data is enabled).
 *
 * When the guard is active, a request that arrived as early data (before
 * the TLS handshake completed) is only passed to the application handler if
 * it is a GET, HEAD or OPTIONS without a body, and only for the first four
 * such requests on a connection (RFC 8470 section 4: clients send no unsafe
 * methods in early data; RFC 9110 section 9.2.1). Everything else is
 * answered with 425 Too Early so the client retries after the handshake
 * completes.
 *
 * @param ctx     HTTP/3 context.
 * @param enabled Non-zero to keep the guard, 0 to disable it (replay risk).
 */
void cwist_http3_set_early_data_guard(cwist_http3_context *ctx, int enabled);

/**
 * @brief Enable or disable HTTP/3 server push on the given context.
 *
 * Push is disabled by default.  When enabled, the handler can push
 * resources by calling cwist_http3_push_resource().
 */
void cwist_http3_set_push_enabled(cwist_http3_context *ctx, int enabled);

/**
 * @brief Push a resource to the client.
 *
 * Call it from inside the request handler, on the thread that runs it,
 * with the request that handler received. The push is associated with that
 * request's stream. Any other request is refused: one that did not arrive
 * over HTTP/3 (an app route is also served over HTTP/1.1 and HTTP/2), and
 * an HTTP/3 request outside its handler, for example in the completion of
 * a deferred response.
 *
 * @param req           The request being handled.
 * @param path          Resource path to push (e.g. "/style.css").
 * @param content_type  Optional Content-Type header value (may be NULL).
 * @return 0 on success, -1 on failure: a NULL argument, a request that is
 *         not the HTTP/3 request being handled on this thread, or push not
 *         enabled or refused on the connection.
 */
int cwist_http3_push_resource(cwist_http_request *req, const char *path, const char *content_type);

/**
 * @brief Set stream priority for the current response.
 *
 * @deprecated Do NOT call this on a request stream. lsquic implements it by
 * emitting a PRIORITY_UPDATE frame on the control stream, which violates
 * RFC 9218 (PRIORITY_UPDATE is only valid for streams the client opened).
 * Strict HTTP/3 stacks (Firefox/neqo) abort the whole connection with
 * H3_FRAME_UNEXPECTED (0x105), surfacing in the browser as a network
 * protocol error. Express response priority with the `Priority` response
 * header (RFC 9218) instead.
 *
 * This function is kept for ABI compatibility but currently always refuses:
 * it logs a warning and returns -1 without touching the stream.
 *
 * Valid priority values are 1 through 256, inclusive.
 * Lower value means higher priority.
 */
int cwist_http3_set_stream_priority(cwist_http_request *req, unsigned priority);

/** --- Datagram API --- */

/**
 * @brief Enable or disable QUIC datagram extension on the given context.
 *
 * Datagram is disabled by default.  When enabled, the application can
 * send and receive unreliable datagrams over QUIC.
 */
void cwist_http3_set_datagram_enabled(cwist_http3_context *ctx, int enabled);

/**
 * @brief Register a callback for incoming QUIC datagrams.
 *
 * @param ctx       HTTP/3 context.
 * @param cb        Callback invoked for each received datagram.
 * @param user_ctx  Opaque pointer forwarded to @p cb.
 */
void cwist_http3_set_datagram_callback(cwist_http3_context *ctx,
                                       void (*cb)(const void *data, size_t len, void *user_ctx),
                                       void *user_ctx);

/**
 * @brief Register a callback for raw datagrams that names their connection.
 *
 * Receives the payloads of raw RFC 9221 DATAGRAM frames and of a client's
 * datagram channel (CWIST_HTTP3_DATAGRAM_PROTOCOL), together with the QUIC
 * connection they arrived on, so the application can answer with
 * cwist_http3_send_datagram(conn, ...). WebTransport session datagrams are
 * not passed here; they keep going to the callback set with
 * cwist_http3_set_datagram_callback(). While this callback is set, raw and
 * channel payloads go only here.
 *
 * @param ctx       HTTP/3 context.
 * @param cb        Callback, or NULL to remove it.
 * @param user_ctx  Opaque pointer forwarded to @p cb.
 */
void cwist_http3_set_datagram_conn_callback(cwist_http3_context *ctx,
                                            void (*cb)(void *conn, const void *data, size_t len,
                                                       void *user_ctx),
                                            void *user_ctx);

/**
 * @brief Extended CONNECT :protocol token of a CWIST datagram channel.
 *
 * When both endpoints enable HTTP Datagrams (RFC 9297), every QUIC DATAGRAM
 * frame on the connection starts with a quarter stream ID, so raw RFC 9221
 * payloads cannot share it with WebTransport. A client that wants both
 * (cwist_http3_client_enable_datagram_channel()) opens one extended CONNECT
 * stream with this :protocol; from then on the application's raw datagrams
 * travel in both directions as HTTP Datagrams bound to that stream. The
 * token is CWIST-specific: peers that do not know it reject the CONNECT.
 */
#define CWIST_HTTP3_DATAGRAM_PROTOCOL "cwist-datagram"

/**
 * @brief Send an unreliable datagram over the given QUIC connection.
 *
 * This is non-blocking; the datagram is queued and flushed by the engine.
 * When the peer has opened a datagram channel
 * (CWIST_HTTP3_DATAGRAM_PROTOCOL), the payload is sent as an HTTP Datagram
 * on that channel instead of a raw DATAGRAM frame.
 *
 * Thread-safe. Called on the server loop's thread (for example from a
 * handler or datagram callback), a payload above the peer's advertised
 * datagram limit is rejected before queueing. Called from any other
 * thread, the payload is queued and the loop thread is woken to send it;
 * one above the peer's limit is then dropped there. A connection that has
 * already closed is refused. Each connection queues at most 1024 datagrams
 * or 1 MiB; a send beyond that fails.
 *
 * @param conn  Target QUIC connection.
 * @param data  Datagram payload.
 * @param len   Payload length in bytes.
 * @return 0 on success, -1 on failure.
 */
int cwist_http3_send_datagram(void *conn, const void *data, size_t len);

/**
 * @brief The QUIC connection of the HTTP/3 request being handled.
 *
 * Returns the connection handle that cwist_http3_send_datagram() takes, so
 * a request handler can send a datagram to the client that made the
 * request. Nothing else in a cwist_http_request leads to it: the handle is
 * the lsquic connection of the request's stream, which the HTTP/3 layer
 * knows only while it is calling the handler.
 *
 * Call it from inside the request handler, on the thread that runs it, with
 * the request that handler received (a cwist_app route handler or the
 * handler given to cwist_http3_server_loop()).
 *
 * Lifetime: the handle is borrowed and identifies the connection, not the
 * request. It may be kept after the handler returns and used from any
 * thread, but only with cwist_http3_send_datagram(), which refuses a
 * connection that has closed. Do not dereference or free it.
 *
 * The datagram is sent on the connection as cwist_http3_send_datagram()
 * describes (a raw DATAGRAM frame, or the peer's datagram channel). It is
 * not an HTTP Datagram bound to the request's own stream.
 *
 * @param req The request being handled.
 * @return The connection handle, or NULL when @p req is NULL, did not
 *         arrive over HTTP/3, or is not the request whose handler is
 *         running on the calling thread (for example in the completion of
 *         a deferred response).
 */
void *cwist_http3_request_conn(const cwist_http_request *req);

/**
 * @brief Register a WebTransport session handler on the given HTTP/3 context.
 *
 * When an HTTP/3 CONNECT request with `:protocol=webtransport` is received,
 * the regular request handler is bypassed and @p handler is invoked instead.
 *
 * @param ctx       HTTP/3 context.
 * @param handler   WebTransport session handler.
 */
void cwist_http3_set_webtransport_handler(cwist_http3_context *ctx,
                                          cwist_webtransport_handler_func handler);

/** @name WebTransport I/O */
/** @{ */

/**
 * @brief Read data from a WebTransport stream.
 *
 * Non-blocking.  Returns number of bytes read, 0 if no data is
 * currently available, or -1 on error.
 *
 * @param stream  Opaque CWIST WebTransport stream handle.
 * @param buf     Destination buffer.
 * @param len     Buffer capacity in bytes.
 * @return Number of bytes read, 0 if none available, or -1 on error.
 */
ssize_t cwist_webtransport_read(void *stream, void *buf, size_t len);

/**
 * @brief Write data to a WebTransport stream.
 *
 * Returns number of bytes accepted into the send buffer, or -1 on error.
 *
 * @param stream  Opaque CWIST WebTransport stream handle.
 * @param data    Payload to write.
 * @param len     Payload length in bytes.
 * @return Number of bytes buffered, or -1 on error.
 */
ssize_t cwist_webtransport_write(void *stream, const void *data, size_t len);

/**
 * @brief Flush any buffered data on a WebTransport stream.
 *
 * @param stream  Opaque CWIST WebTransport stream handle.
 * @return 0 on success, -1 on error.
 */
int cwist_webtransport_flush(void *stream);

/**
 * @brief Close a WebTransport stream.
 *
 * @param stream  Opaque CWIST WebTransport stream handle.
 * @return 0 on success, -1 on error.
 */
int cwist_webtransport_close_stream(void *stream);

/**
 * @brief Register a callback for newly created WebTransport data streams.
 *
 * Invoked for both server-initiated and client-initiated streams.
 *
 * @param ctx       HTTP/3 context.
 * @param handler   Callback invoked for each new data stream.
 * @param user_ctx  Opaque pointer forwarded to @p handler.
 */
void cwist_webtransport_set_new_stream_handler(cwist_http3_context *ctx,
                                               void (*handler)(void *stream, void *user_ctx),
                                               void *user_ctx);

/**
 * @brief Request a new server-initiated bidirectional WebTransport stream.
 *
 * The actual stream is delivered asynchronously via the new-stream handler.
 *
 * @param session  Opaque CWIST WebTransport session handle.
 * @return 0 on success, -1 on failure.
 */
int cwist_webtransport_open_bidi_stream(void *session);

/**
 * @brief Request a new server-initiated unidirectional WebTransport stream.
 *
 * The actual stream is delivered asynchronously via the new-stream handler.
 *
 * @param session  Opaque CWIST WebTransport session handle.
 * @return 0 on success, -1 on failure.
 */
int cwist_webtransport_open_uni_stream(void *session);

/**
 * @brief Send an unreliable WebTransport datagram in session context.
 *
 * @param session Opaque CWIST WebTransport session handle.
 * @param data    Datagram payload.
 * @param len     Payload length in bytes.
 * @return Number of bytes queued, or -1 on error.
 */
ssize_t cwist_webtransport_send_datagram(void *session, const void *data, size_t len);

/**
 * @brief Return the current maximum WebTransport datagram payload size.
 */
size_t cwist_webtransport_max_datagram_size(void *session);

/**
 * @brief Close a WebTransport session with an application error code.
 */
int cwist_webtransport_close_session(void *session, uint64_t code, const char *reason);

/** @} */

/** --- Diagnostics --- */

/**
 * @brief Return the last CONNECTION_CLOSE frame received by any connection
 *        of this context.
 *
 * When the peer (or an intermediary-facing client) closes a QUIC connection,
 * lsquic reports the frame's error class, code, and reason phrase here.  This
 * is the programmatic counterpart to the CWIST_H3_DEBUG=1 journal hook and is
 * meant for post-serve diagnostics: the callback runs on the engine thread,
 * so call this after cwist_http3_server_loop() has returned (or the context
 * was otherwise quiesced) — the same lifecycle guarantee as the rest of the
 * context's teardown-time state.
 *
 * @param ctx          HTTP/3 context.
 * @param app_error_out Optional; receives true for an application-level
 *                     close (H3 CONNECTION_CLOSE, 0x1D), false for a
 *                     transport-level close (0x1C).  An "unknown" class
 *                     (lsquic reports -1) also yields false.
 * @param code_out     Optional; receives the QUIC transport error code or
 *                     the H3 application error code.
 * @param reason_buf   Optional; receives the peer's reason phrase,
 *                     NUL-terminated, truncated to @p buf_len - 1 bytes.
 * @param buf_len      Capacity of @p reason_buf.
 * @return 0 if a CONNECTION_CLOSE frame has been received, -1 otherwise
 *         (nothing recorded yet, or @p ctx is NULL).
 */
int cwist_http3_last_close_error(const cwist_http3_context *ctx, bool *app_error_out,
                                 uint64_t *code_out, char *reason_buf, size_t buf_len);

/** --- Unstable-network resilience knobs --- */

/**
 * @brief Set the idle timeout for QUIC connections.
 *
 * If the connection is idle for longer than this, it is closed.
 * Default is 0 (lsquic default, typically 30s). lsquic works in whole
 * seconds: a value is rounded up (500 ms becomes 1 s, never "no timeout")
 * and capped at 600 s. There is no way to disable the idle timeout.
 *
 * @param ctx HTTP/3 context.
 * @param ms  Timeout in milliseconds, or <= 0 for the default.
 */
void cwist_http3_set_idle_timeout(cwist_http3_context *ctx, int ms);

/**
 * @brief Set the handshake timeout.
 *
 * Connections that do not complete the handshake within this time are
 * dropped.  Increase this on high-latency mobile networks.
 *
 * @param ctx HTTP/3 context.
 * @param ms  Timeout in milliseconds, or 0 for default.
 */
void cwist_http3_set_handshake_timeout(cwist_http3_context *ctx, int ms);

/**
 * @brief Set the keep-alive PING period.
 *
 * When non-zero, the server sends PING frames at this interval to keep
 * NAT bindings alive and detect dead peers early.  Recommended 10000-15000
 * ms for mobile clients behind aggressive NATs.
 *
 * @param ctx HTTP/3 context.
 * @param ms  Interval in milliseconds (rounded up to whole seconds), or 0
 *            for lsquic's default (no keep-alive PING on a server).
 */
void cwist_http3_set_ping_period(cwist_http3_context *ctx, int ms);

/**
 * @brief Set the no-progress timeout.
 *
 * Connections that make no forward progress (no acks, no data) for this
 * long are terminated.  Default is 0 (lsquic default, typically 60s on
 * server).
 *
 * @param ctx HTTP/3 context.
 * @param ms  Timeout in milliseconds, or 0 for default.
 */
void cwist_http3_set_noprogress_timeout(cwist_http3_context *ctx, int ms);

#endif
