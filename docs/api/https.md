# HTTPS API

*Header:* `<cwist/net/http/https.h>`

Secure transport layer utilizing BoringSSL with optional post-quantum cryptography (PQC).

### `cwist_https_init_context`
```c
cwist_error_t cwist_https_init_context(cwist_https_context **ctx, const char *cert_path, const char *key_path);
```
Initializes the TLS context and loads certificates.
The context enforces TLS 1.3+ and disables TLS-level compression.
When the PQC layer is enabled via `cwist_app_use_pqc_layer()`, the context additionally restricts key exchange to the hybrid group `X25519MLKEM768:X25519:P-256`, combining the NIST-standard ML-KEM-768 (Kyber) with classical X25519 ECDH for quantum-resistant transport.

### `cwist_https_init_context_with_options`
```c
cwist_error_t cwist_https_init_context_with_options(cwist_https_context **ctx,
                                                    const char *cert_path,
                                                    const char *key_path,
                                                    const cwist_https_options *options);
```
Builds the TLS context with explicit transport options.
If `options->enable_http2` is true, CWIST merges HTTP/2-oriented TLS defaults such as ALPN negotiation and stricter cipher preferences into the legacy HTTPS setup.

### `cwist_https_accept`
```c
cwist_error_t cwist_https_accept(cwist_https_context *ctx, int client_fd, cwist_https_connection **conn);
```
Performs the SSL handshake on an accepted TCP socket.

### `cwist_https_send_response`
```c
cwist_error_t cwist_https_send_response(cwist_https_connection *conn, cwist_http_response *res);
```
Serializes and encrypts the response, sending it to the client.

### `cwist_https_connection_uses_http2`
```c
bool cwist_https_connection_uses_http2(const cwist_https_connection *conn);
```
Returns whether ALPN negotiated `h2` on the TLS connection.

### `cwist_http2_serve_connection`
```c
cwist_error_t cwist_http2_serve_connection(cwist_https_connection *conn,
                                           void *user_ctx,
                                           cwist_http2_request_handler_func handler);
```
Consumes the HTTP/2 client preface and frame stream, decodes request headers/body, invokes the app handler, and emits the response as HTTP/2 `HEADERS`/`DATA` frames.

The handler is called on a thread of the HTTP/2 handler pool, not on the thread that calls this function, so a slow handler does not hold back the other streams, PING or WINDOW_UPDATE of the connection. Only the calling thread writes frames: the handler's response, and a server push the handler asks for with `cwist_http2_push_resource()`, are handed back to it. `cwist_http2_push_resource()` therefore works only from the handler of the request it is given; it waits until the `PUSH_PROMISE` is sent and returns its result. Several handlers of one connection may run at once (`CWIST_HTTP2_CONN_HANDLERS`, see [runtime configuration](../runtime-config.md)). The connection is not torn down while one of its handlers still runs.

## HTTP/3 from an application

### `cwist_app_http3_context`
```c
struct cwist_http3_context *cwist_app_http3_context(cwist_app *app);
```
Returns the HTTP/3 server context of an app, for the `cwist/net/http/http3.h` settings the app has no wrapper for (datagrams, server push, 0-RTT). It is NULL when HTTP/3 is not enabled on the app, its context could not be created, or HTTP/3 is compiled out (`CWIST_HTTP3=0`).

- The context is borrowed. It exists from the call that enabled HTTP/3 (`cwist_app_use_http3()` or `cwist_app_use_https3()`), and `cwist_app_destroy()` destroys it. A later `cwist_app_use_http3()`, `cwist_app_use_https3()` or `cwist_app_use_https()` call replaces it, so fetch the pointer after the last of those calls. Never pass it to `cwist_http3_destroy_context()` or `cwist_http3_server_loop()`.
- Call the setters (`cwist_http3_set_early_data()`, `cwist_http3_set_early_data_guard()`, `cwist_http3_set_push_enabled()`, `cwist_http3_set_datagram_enabled()`, `cwist_http3_set_datagram_callback()`, `cwist_http3_set_datagram_conn_callback()`, `cwist_webtransport_set_new_stream_handler()`) before `cwist_app_listen()`, on the thread that configures the app. The server loop reads those fields without synchronization.
- While the app is listening, `cwist_http3_reload_context()` may be called from any thread. After `cwist_app_listen()` returned, `cwist_http3_last_close_error()` may be read.
- `cwist_app_listen()` forks worker processes and each serves its own copy of the context. A multiport listener serves a separate context that copies these settings when it starts.

```c
cwist_app_use_http3(app, true);
cwist_http3_set_datagram_enabled(cwist_app_http3_context(app), 1);
```

### `cwist_http3_request_conn`
```c
void *cwist_http3_request_conn(const cwist_http_request *req);
```
Returns the QUIC connection of the HTTP/3 request being handled, as the handle `cwist_http3_send_datagram()` takes. A route handler uses it to send a datagram to the client that made the request. Nothing else in a `cwist_http_request` leads to the connection.

Call it inside the request handler, on the thread that runs it, with the request the handler received. It returns NULL for a request that did not arrive over HTTP/3 and for a request outside its handler, such as in the completion of a deferred response. The handle identifies the connection and may be kept and used from any thread, but only with `cwist_http3_send_datagram()`, which refuses a connection that has closed. The datagram is sent on the connection, as a raw DATAGRAM frame or on the peer's datagram channel. It is not an HTTP Datagram bound to the request's own stream.

```c
static void notify(cwist_http_request *req, cwist_http_response *res) {
    void *conn = cwist_http3_request_conn(req);
    if (conn) cwist_http3_send_datagram(conn, "pong", 4);
    cwist_sstring_assign(res->body, "ok");
}
```
