# HTTP/3 Server, HTTP/3 Client, and HTTP Client API

*Headers:* `<cwist/net/http/http3_client.h>`, `<cwist/net/http/http3.h>`, `<cwist/net/http/http_client.h>`

HTTP/3 server and client built on `lsquic`/BoringSSL (including 0-RTT early data, QUIC datagrams, and WebTransport), plus the `libcurl`-backed synchronous HTTP/1.1 and HTTP/2 client.

## HTTP/3 Client

*Header:* `<cwist/net/http/http3_client.h>`

### Types
```c
typedef struct cwist_http3_client cwist_http3_client;
typedef struct cwist_webtransport_client_session cwist_webtransport_client_session;

typedef struct cwist_http3_datagram_stats {
    uint64_t enqueued;
    uint64_t dequeued;
    uint64_t dropped_full;
    uint64_t dropped_alloc;
    size_t queue_depth;
} cwist_http3_datagram_stats;
```

### Lifecycle and Configuration
```c
cwist_http3_client *cwist_http3_client_create(void);
void cwist_http3_client_destroy(cwist_http3_client *client);
int cwist_http3_client_set_server(cwist_http3_client *client, const char *host, uint16_t port);
int cwist_http3_client_set_ca_bundle(cwist_http3_client *client, const char *ca_path);
void cwist_http3_client_set_insecure(cwist_http3_client *client, int enabled);
void cwist_http3_client_set_timeout_ms(cwist_http3_client *client, int timeout_ms);
void cwist_http3_client_enable_0rtt(cwist_http3_client *client, int enabled);
void cwist_http3_client_enable_datagrams(cwist_http3_client *client, int enabled);
cwist_error_t cwist_http3_client_enable_datagrams_checked(cwist_http3_client *client, int enabled);
int cwist_http3_client_enable_datagram_channel(cwist_http3_client *client, int enabled);
cwist_error_t cwist_http3_client_enable_datagram_channel_checked(cwist_http3_client *client, int enabled);
void cwist_http3_client_set_max_retries(cwist_http3_client *client, int max_retries);
void cwist_http3_client_set_retry_delay_ms(cwist_http3_client *client, int delay_ms);
void cwist_http3_client_set_conn_timeout_ms(cwist_http3_client *client, int timeout_ms);
```
TLS certificate verification is enabled by default; `cwist_http3_client_set_ca_bundle(client, NULL)` reloads the system trust store, and `cwist_http3_client_set_insecure(client, 1)` disables verification for self-signed development environments. `cwist_http3_client_set_timeout_ms()` defaults to `30000` ms, `cwist_http3_client_set_conn_timeout_ms()` defaults to `5000` ms, `cwist_http3_client_set_max_retries()` defaults to `0`, and `cwist_http3_client_set_retry_delay_ms()` defaults to `1000` ms (doubled on each retry).

Configure datagram options before the first connection. `cwist_http3_client_enable_datagrams()` enables raw RFC 9221 datagrams and turns WebTransport off. `cwist_http3_client_enable_datagram_channel()` allows raw datagrams and WebTransport to coexist on one connection by opening an extended CONNECT stream with `:protocol` set to `CWIST_HTTP3_DATAGRAM_PROTOCOL` when the peer enables HTTP Datagrams (RFC 9297). The `_checked` variants return `cwist_error_t` (`EINVAL`, `EBUSY`, `ENOMEM`, or `ENOSYS`).

### Request Execution and Datagrams
```c
cwist_error_t cwist_http3_client_request(cwist_http3_client *client, const char *path,
                                         cwist_http_method_t method,
                                         cwist_http_header_node *headers, const char *body,
                                         size_t body_len, cwist_http_response **out_response);
int cwist_http3_client_send_datagram(cwist_http3_client *client, const void *data, size_t len);
ssize_t cwist_http3_client_recv_datagram(cwist_http3_client *client, void *buf, size_t len);
void cwist_http3_client_get_datagram_stats(cwist_http3_client *client, cwist_http3_datagram_stats *stats);
```
`cwist_http3_client_request()` opens a QUIC connection if needed and blocks until the response completes or times out (`err_i16 == 0` on success). `cwist_http3_client_send_datagram()` queues one datagram on an already established connection (fails if exceeding peer datagram limits or while a previous datagram is still queued). `cwist_http3_client_recv_datagram()` is non-blocking (`-1` with `errno == EAGAIN` when empty, `EMSGSIZE` when `buf` is smaller than the next datagram without dropping it). Because the client has no background thread, call `cwist_webtransport_client_poll()` between requests to drive QUIC I/O for datagrams.

### WebTransport Client
```c
cwist_error_t
cwist_http3_client_webtransport_connect(cwist_http3_client *client, const char *path,
                                        const char *origin,
                                        cwist_webtransport_client_session **out_session);
int cwist_webtransport_client_poll(cwist_http3_client *client, int timeout_ms);
int cwist_webtransport_client_is_open(const cwist_webtransport_client_session *session);
void *cwist_webtransport_client_open_bidi(cwist_webtransport_client_session *session);
void *cwist_webtransport_client_open_uni(cwist_webtransport_client_session *session);
ssize_t cwist_webtransport_client_stream_read(void *stream, void *buf, size_t len);
ssize_t cwist_webtransport_client_stream_write(void *stream, const void *buf, size_t len);
int cwist_webtransport_client_stream_flush(void *stream);
int cwist_webtransport_client_stream_close(void *stream);
ssize_t cwist_webtransport_client_send_datagram(cwist_webtransport_client_session *session,
                                                const void *data, size_t len);
int cwist_webtransport_client_close(cwist_webtransport_client_session *session, uint64_t code,
                                    const char *reason);
```
`cwist_http3_client_webtransport_connect()` establishes an HTTP/3 Extended CONNECT WebTransport session owned by `client`. `cwist_webtransport_client_poll()` progresses the client UDP/QUIC state machine for up to `timeout_ms` (minimum `1` ms) and returns `0` after one pass or `-1` if `client` has no active connection.

## HTTP/3 Server

*Header:* `<cwist/net/http/http3.h>`

### Constants, Callbacks, and Context
```c
#define CWIST_HTTP3_DATAGRAM_PROTOCOL "cwist-datagram"

typedef struct cwist_http3_context cwist_http3_context;

typedef void (*cwist_http3_request_handler_func)(void *user_ctx, cwist_http_request *req,
                                                 cwist_http_response *res);
typedef void (*cwist_webtransport_handler_func)(cwist_http_request *req, cwist_http_response *res,
                                                void *stream);
```
`struct cwist_http3_context` holds the BoringSSL `SSL_CTX`, UDP descriptor, `lsquic` engine handle, request/datagram/WebTransport callbacks, timeout knobs, `running` stop flag (from another thread, stop with `__atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE)`), and last received `CONNECTION_CLOSE` diagnostics.

### Lifecycle, Reload, and Event Loop
```c
cwist_error_t cwist_http3_init_context(cwist_http3_context **ctx, const char *cert_path,
                                       const char *key_path);
cwist_error_t cwist_http3_init_context_ephemeral(cwist_http3_context **ctx);
void cwist_http3_destroy_context(cwist_http3_context *ctx);
cwist_error_t cwist_http3_reload_context(cwist_http3_context *ctx, const char *cert_path,
                                         const char *key_path);
cwist_error_t cwist_http3_server_loop(int udp_fd, cwist_http3_context *ctx,
                                      cwist_http3_request_handler_func handler, void *user_ctx);
```
`cwist_http3_init_context()` loads a PEM certificate chain and key; `cwist_http3_init_context_ephemeral()` generates an ephemeral self-signed certificate. `cwist_http3_reload_context()` validates and hot-swaps a new `SSL_CTX` thread-safely while preserving shared session-ticket keys so QUIC resumption and 0-RTT survive reloads (on error, the previous certificate stays active).

### 0-RTT, Push, and Stream Priority
```c
void cwist_http3_set_early_data(cwist_http3_context *ctx, bool enabled);
void cwist_http3_set_early_data_guard(cwist_http3_context *ctx, int enabled);
void cwist_http3_set_push_enabled(cwist_http3_context *ctx, int enabled);
int cwist_http3_push_resource(cwist_http_request *req, const char *path, const char *content_type);
int cwist_http3_set_stream_priority(cwist_http_request *req, unsigned priority);
```
0-RTT early data is disabled by default due to replayability; when enabled, `cwist_http3_set_early_data_guard()` defaults ON and restricts early data to the first four bodyless `GET`/`HEAD`/`OPTIONS` requests per connection, answering others with `425 Too Early`. `cwist_http3_push_resource()` must be called from the request handler thread on the active HTTP/3 request. `cwist_http3_set_stream_priority()` is deprecated and always returns `-1` to avoid RFC 9218 `PRIORITY_UPDATE` violations; set the `Priority` HTTP response header instead.

### Server Datagrams
```c
void cwist_http3_set_datagram_enabled(cwist_http3_context *ctx, int enabled);
void cwist_http3_set_datagram_callback(cwist_http3_context *ctx,
                                       void (*cb)(const void *data, size_t len, void *user_ctx),
                                       void *user_ctx);
void cwist_http3_set_datagram_conn_callback(cwist_http3_context *ctx,
                                            void (*cb)(void *conn, const void *data, size_t len,
                                                       void *user_ctx),
                                            void *user_ctx);
int cwist_http3_send_datagram(void *conn, const void *data, size_t len);
void *cwist_http3_request_conn(const cwist_http_request *req);
```
`cwist_http3_set_datagram_conn_callback()` delivers raw RFC 9221 and `CWIST_HTTP3_DATAGRAM_PROTOCOL` channel datagrams together with their QUIC `conn` handle. `cwist_http3_request_conn()` returns the borrowed QUIC connection handle for the HTTP/3 request currently running on the calling thread (`NULL` outside the handler or on non-HTTP/3 requests). `cwist_http3_send_datagram()` is thread-safe, caps each connection queue at 1024 datagrams or 1 MiB, and refuses closed connections.

### Server WebTransport
```c
void cwist_http3_set_webtransport_handler(cwist_http3_context *ctx,
                                          cwist_webtransport_handler_func handler);
ssize_t cwist_webtransport_read(void *stream, void *buf, size_t len);
ssize_t cwist_webtransport_write(void *stream, const void *data, size_t len);
int cwist_webtransport_flush(void *stream);
int cwist_webtransport_close_stream(void *stream);
void cwist_webtransport_set_new_stream_handler(cwist_http3_context *ctx,
                                               void (*handler)(void *stream, void *user_ctx),
                                               void *user_ctx);
int cwist_webtransport_open_bidi_stream(void *session);
int cwist_webtransport_open_uni_stream(void *session);
ssize_t cwist_webtransport_send_datagram(void *session, const void *data, size_t len);
size_t cwist_webtransport_max_datagram_size(void *session);
int cwist_webtransport_close_session(void *session, uint64_t code, const char *reason);
```
Handles HTTP/3 Extended CONNECT `:protocol=webtransport` sessions, non-blocking bidirectional/unidirectional streams, and session-scoped HTTP Datagrams.

### Diagnostics and Resilience Timeouts
```c
int cwist_http3_last_close_error(const cwist_http3_context *ctx, bool *app_error_out,
                                 uint64_t *code_out, char *reason_buf, size_t buf_len);
void cwist_http3_set_idle_timeout(cwist_http3_context *ctx, int ms);
void cwist_http3_set_handshake_timeout(cwist_http3_context *ctx, int ms);
void cwist_http3_set_ping_period(cwist_http3_context *ctx, int ms);
void cwist_http3_set_noprogress_timeout(cwist_http3_context *ctx, int ms);
```
`cwist_http3_last_close_error()` reads the last recorded peer `CONNECTION_CLOSE` frame after `cwist_http3_server_loop()` stops (`0` if present, `-1` otherwise). Timeout values of `0` keep `lsquic` defaults (30 s idle, 10 s handshake, no server ping, 60 s no-progress); idle timeout is rounded up to whole seconds and capped at 600 s.

## Unified HTTP/1.1 and HTTP/2 Client

*Header:* `<cwist/net/http/http_client.h>`

`libcurl`-backed synchronous client with connection and TLS session reuse, HTTP/2 multiplexing, optional Alt-Svc upgrade to HTTP/3, and no persistent cookie jar. Requests on a single handle are serialized; create one client per thread for concurrent transfers.

### Functions
```c
typedef struct cwist_http_client cwist_http_client;

cwist_http_client *cwist_http_client_create(void);
void cwist_http_client_destroy(cwist_http_client *client);
void cwist_http_client_set_follow_redirects(cwist_http_client *client, int follow);
void cwist_http_client_set_timeout_ms(cwist_http_client *client, int timeout_ms);
void cwist_http_client_set_connect_timeout_ms(cwist_http_client *client, long timeout_ms);
cwist_error_t cwist_http_client_set_proxy(cwist_http_client *client, const char *proxy_url);
cwist_error_t cwist_http_client_set_client_cert(cwist_http_client *client, const char *cert_path,
                                                const char *key_path);
int cwist_http_client_set_file_root(cwist_http_client *client, const char *root_dir);
void cwist_http_client_set_ca_bundle(cwist_http_client *client, const char *path);
void cwist_http_client_enable_altsvc(cwist_http_client *client, int enabled);
void cwist_http_client_set_altsvc_db(cwist_http_client *client, const char *path);
cwist_error_t cwist_http_client_request(cwist_http_client *client, const char *url,
                                        cwist_http_method_t method, cwist_http_header_node *headers,
                                        const char *body, size_t body_len,
                                        cwist_http_response **out_response);
```
Redirects are followed by default (`1`), except for requests carrying custom headers (to avoid leaking credentials across origins). `cwist_http_client_set_connect_timeout_ms()` sets the TCP/TLS connection timeout in milliseconds (`0` uses the `libcurl` default; negative values are ignored). `cwist_http_client_set_proxy()` configures an HTTP/HTTPS/SOCKS outbound proxy URL (pass `NULL` to clear; rejects empty URLs or control characters, returning `err_i16 == 0` on success and `-1` on failure). `cwist_http_client_set_client_cert()` configures a client PEM certificate and optional private key for mTLS (pass both as `NULL` to clear; `cert_path` alone is accepted when the PEM contains both certificate and key, while `key_path` without `cert_path` is rejected; returns `err_i16 == 0` on success and `-1` on failure). `file://` URLs are rejected unless `cwist_http_client_set_file_root()` restricts them under a canonicalized root directory. The caller destroys `*out_response` with `cwist_http_response_destroy()`.

## Example

```c
#include <cwist/net/http/http3_client.h>
#include <stdio.h>

int main(void) {
    cwist_http3_client *client = cwist_http3_client_create();
    if (!client) return 1;

    cwist_http3_client_set_server(client, "127.0.0.1", 8443);
    cwist_http3_client_set_insecure(client, 1);
    cwist_http3_client_set_timeout_ms(client, 5000);

    cwist_http_response *res = NULL;
    cwist_error_t err = cwist_http3_client_request(
        client, "/health", CWIST_HTTP_GET, NULL, NULL, 0, &res);
    if (err.error.err_i16 == 0 && res) {
        printf("HTTP/3 status: %d\n", (int)res->status_code);
        cwist_http_response_destroy(res);
    }

    cwist_http3_client_destroy(client);
    return 0;
}
```
