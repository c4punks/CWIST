# HTTP Core API

*Header:* `<cwist/net/http/http.h>`

Low-level HTTP structures, framing limits, and parsing logic.

## Constants

Defined in `<cwist/net/http/http.h>` to guard every connection against resource exhaustion.

- `CWIST_HTTP_MAX_HEADER_SIZE` – cap on accumulated header bytes (default 8KiB).
- `CWIST_HTTP_MAX_BODY_SIZE` – cap on POST body bytes kept in memory (default 10MiB).
- `CWIST_HTTP_READ_BUFFER_SIZE` – scratch buffer per connection for pipelined/keep‑alive traffic.
- `CWIST_HTTP_TIMEOUT_MS` – poll timeout used while waiting for header/body as well as while sending responses.

### `cwist_http_request_create`
```c
cwist_http_request *cwist_http_request_create(void);
```
Allocates a new HTTP request structure.
`cwist_app_listen` wires each inbound request with framework context:

- `req->app` – back-reference to the running `cwist_app` (useful for pulling global config).
- `req->db` – shared `cwist_db` handle configured via `cwist_app_use_db`.

### `cwist_http_parse_request`
```c
cwist_http_request *cwist_http_parse_request(const char *raw_request);
```
Parses a raw HTTP string into a `cwist_http_request` object.

### `cwist_http_receive_request`
```c
cwist_http_request *cwist_http_receive_request(
    int client_fd,
    char *read_buf,
    size_t buf_size,
    size_t *buf_len
);
```
Blocking, framed read helper for keep-alive sockets.
- Reads until `\r\n\r\n`, enforcing `CWIST_HTTP_MAX_HEADER_SIZE`.
- Parses headers plus `Content-Length` and continues polling/`recv`ing until the full body is buffered.
- Leaves any bytes for the *next* request in `read_buf`; caller passes the same buffer back in the next iteration.
- Returns `NULL` on timeout, malformed framing, or when limits are exceeded.

### `cwist_http_response_create`
```c
cwist_http_response *cwist_http_response_create(void);
```
Allocates a new HTTP response structure. Default status is 200 OK.

### `cwist_http_response_send_file`
```c
cwist_error_t cwist_http_response_send_file(
    cwist_http_response *res,
    const char *file_path,
    const char *content_type_hint,
    size_t *out_size
);
```
Reads a static file from disk, copies it into the response body, and sets a sensible `Content-Type`. Files larger than `CWIST_HTTP_MAX_BODY_SIZE` are rejected with `-EFBIG` unless the route is tagged with `CWIST_ENDPOINT_FILE`, which switches Linux/macOS/FreeBSD to `sendfile(2)` so the kernel streams the payload directly. Returns `0` on success and propagates `-errno` on failures (`-ENOENT`, `-EISDIR`, etc.). `out_size` is optional; when provided it receives the file length so handlers can emit HEAD responses without buffering the payload. The built-in table includes modern web extensions such as `.wasm` and `.mjs`.

### `cwist_http_header_add`
```c
cwist_error_t cwist_http_header_add(cwist_http_header_node **head, const char *key, const char *value);
```
Adds a header to the linked list using heap-owned storage.

### `cwist_http_response_header_add`
```c
cwist_error_t cwist_http_response_header_add(cwist_http_response *res, const char *key, const char *value);
```
Adds a header using the response arena for its node and key/value storage.
This is the preferred form in allocation-sensitive and bare-metal handlers.
Both APIs copy the key and value, reject CR/LF, and fall back to the heap when
arena storage is exhausted.

### `cwist_http_header_get`
```c
char *cwist_http_header_get(cwist_http_header_node *head, const char *key);
```
Retrieves the value of a header by key. Returns `NULL` if not found.
Header lookup is case-insensitive (`Host` and `host` are equivalent).

### Request and response field accessors
Functions for the commonly used request and response fields. Code outside C,
language bindings in particular, can use them to treat `cwist_http_request`
and `cwist_http_response` as opaque, so it does not depend on their layout.

```c
cwist_http_method_t cwist_http_request_method(const cwist_http_request *req);
const char *cwist_http_request_path(const cwist_http_request *req, size_t *out_len);
const char *cwist_http_request_query(const cwist_http_request *req, size_t *out_len);
const char *cwist_http_request_version(const cwist_http_request *req, size_t *out_len);
const char *cwist_http_request_body(const cwist_http_request *req, size_t *out_len);
const char *cwist_http_request_header(const cwist_http_request *req, const char *name);
size_t cwist_http_request_foreach_header(const cwist_http_request *req,
                                         cwist_http_header_visit_fn fn, void *ctx);
const char *cwist_http_request_query_param(const cwist_http_request *req, const char *name);
const char *cwist_http_request_path_param(const cwist_http_request *req, const char *name);
struct cwist_app *cwist_http_request_app(const cwist_http_request *req);
cwist_db *cwist_http_request_db(const cwist_http_request *req);

cwist_http_status_t cwist_http_response_status(const cwist_http_response *res);
void cwist_http_response_set_status(cwist_http_response *res, cwist_http_status_t status);
int cwist_http_response_set_body(cwist_http_response *res, const void *data, size_t len);
const void *cwist_http_response_body(const cwist_http_response *res, size_t *out_len);
const char *cwist_http_response_header(const cwist_http_response *res, const char *name);

typedef int (*cwist_http_header_visit_fn)(void *ctx, const char *name, size_t name_len,
                                          const char *value, size_t value_len);
```

- Returned pointers are borrowed. They stay valid until the field changes or
  the request or response is destroyed.
- `out_len` may be NULL. Strings are NUL terminated, and the length also
  covers a body that contains NUL bytes. A missing field returns NULL with
  length 0; `cwist_http_request_query()` also returns NULL for an empty query,
  while `cwist_http_request_body()` returns `""` for an empty body.
- Header lookups are case-insensitive and return the first match.
  `cwist_http_request_foreach_header()` visits the headers in list order,
  stops when the callback returns nonzero, and returns how many it visited.
- `cwist_http_request_path_param()` only finds values while a `:param` route
  handles the request.
- `cwist_http_request_app()` returns the app that is serving the request, and
  `cwist_http_request_db()` that app's shared database handle (the one
  `cwist_app_get_db()` returns). Both are borrowed and owned by the app, so the
  caller must not destroy or close them. Both are NULL for a request no app
  dispatched, and `cwist_http_request_db()` is NULL when the app has no
  database. The handle is shared by every request of the process. A connection
  pool attached with `cwist_app_use_db_pool()` is not reachable from the
  request directly; use `cwist_app_get_db_pool(cwist_http_request_app(req))`.
- `cwist_http_response_set_body()` copies the bytes. It replaces a zero-copy
  body (running its cleanup hook) and a pending `cwist_http_response_send_file()`
  stream, and may copy from the body it replaces. It returns `0`, or `-1` when
  `res` is NULL, `data` is NULL with a nonzero `len`, or memory runs out (the
  body is then unchanged).
- `cwist_http_response_body()` returns the zero-copy body when one is set and
  the buffered body otherwise. A file stream or producer stream is not part of
  it.

```c
static void echo(void *ctx, cwist_http_request *req, cwist_http_response *res) {
    size_t len;
    const char *body = cwist_http_request_body(req, &len);
    (void)ctx;
    cwist_http_response_set_status(res, CWIST_HTTP_OK);
    cwist_http_response_set_body(res, body, len);
}
```

### `cwist_mux_handle_ex` / `cwist_mux_group_handle_ex`
Register a route on a `cwist_mux_router` (`cwist/net/http/mux.h`) whose
handler also receives a context pointer. They behave like
`cwist_mux_handle()` and `cwist_mux_group_handle()`; the handler is called as
`handler(user_ctx, req, res)`.

```c
bool cwist_mux_handle_ex(cwist_mux_router *router, cwist_http_method_t method, const char *path,
                         cwist_handler_ex_func handler, void *user_ctx,
                         cwist_handler_ctx_destroy_func destroy);
bool cwist_mux_group_handle_ex(cwist_mux_group *group, cwist_http_method_t method,
                               const char *path, cwist_handler_ex_func handler, void *user_ctx,
                               cwist_handler_ctx_destroy_func destroy);
```

- When `destroy` is not NULL the router owns `user_ctx` and calls
  `destroy(user_ctx)` exactly once: from `cwist_mux_router_destroy()`, or
  before the call returns when the registration fails (`false`). A router has
  no call that removes or replaces one route, so there is no earlier release.
  Registering the same method and path again adds a second route, and both
  contexts live until the router is destroyed.
- With `destroy` NULL the caller keeps ownership and `user_ctx` must outlive
  the router.
- The router owns the context of a group route too.
  `cwist_mux_group_destroy()` does not release it.
- The `handler` field of the `cwist_mux_route` these functions create is
  NULL. Dispatch through `cwist_mux_serve()`; do not call `route->handler` on
  a route returned by `cwist_mux_find_route()`.
- Registration is not synchronized. Register before any thread serves
  requests through the router. The handler runs on the thread that calls
  `cwist_mux_serve()`, so a shared context needs its own synchronization.


## Sessions

### `cwist_session_detach`
```c
cwist_session_t *cwist_session_detach(cwist_http_request *req);
```
Takes the session of a request away from the request and returns it. `cwist_session_start()` stores the session in the request, and `cwist_http_request_destroy()` destroys it with the request. After the detach the caller owns the session and releases it with `cwist_session_destroy()`, exactly once. Use it when the session must live longer than the request, for example a language binding whose session object the handler may keep. Returns NULL when `req` is NULL or has no session.

- The request has no session afterwards. The session middleware commits only the session the request still holds, so it writes no cookie for a detached one. Call `cwist_session_commit()` with the response yourself, before the response is sent, if the changes must reach the client.
- The flash helpers work through the request's session and do nothing for the rest of the request.
- The session keeps a pointer to the app that started it. Destroy it before `cwist_app_destroy()`.
- Call it on the thread that is handling the request. A session is not synchronized. After the detach it may be used from another thread, by one thread at a time.

```c
static void handler(cwist_http_request *req, cwist_http_response *res) {
    cwist_session_t *session = cwist_session_detach(req);
    if (!session) return;
    cwist_session_set(session, "user", "alice");
    cwist_session_commit(session, res);
    keep_for_later(session); /* cwist_session_destroy() when done */
}
```


## Server Core

### Keep-alive handling

`static_http_handler` in `src/framework/app.c` now loops on `cwist_http_receive_request` until either side requests `Connection: close`. Each response generated via `cwist_http_send_response()` contains an explicit `Content-Length`, and the send path uses `poll()`+`send(MSG_NOSIGNAL)` to avoid blocking indefinitely or tripping SIGPIPE while ApacheBench is bursting 64 concurrent keep-alive posts.

### Regression testing

`tests/stress_test.c` spins up a minimal `/api` endpoint and shells out to:

```
ab -k -n 20000 -c 64 -p payload.json -T application/json http://127.0.0.1:31744/api
```

The test succeeds only when the server drains each request body, recycles the leftover bytes for the next request on the same socket, and finalizes every response without triggering `apr_pollset_poll timeout` or `connection reset`.

### `cwist_http_server_loop`
```c
cwist_error_t cwist_http_server_loop(int server_fd, cwist_server_config *config, void (*handler)(int, void *), void *ctx);
```
Starts the main server loop. 
- Supports iterative, forking, and multithreaded models via `config`.
- `ctx` is passed to the handler for thread-safe state management.

### `cwist_accept_socket`
```c
cwist_error_t cwist_accept_socket(int server_fd, struct sockaddr *sockv4, void (*handler_func)(int, void *), void *ctx);
```
Low-level accept loop wrapper.

### `cwist_http_continuation_shed_count`
```c
long cwist_http_continuation_shed_count(void);
```
Monotonic counter of pipelined HTTP/1.1 continuations dropped (and whose connections were closed) because the reactor post queue was full. Also exposed via Prometheus `/metrics` as `cwist_http_continuation_shed_total`. Useful for backpressure and shed-rate alerting.

## Security Headers

### `cwist_http_response_add_security_headers`
```c
void cwist_http_response_add_security_headers(cwist_http_response *res);
```
Injects a default set of hardening headers into the response if each is not already present (first-one-wins, so a handler can pre-set a header to override the default). Safe to call on both HTTP and HTTPS responses. Does **not** set `Strict-Transport-Security`; use `cwist_http_response_add_hsts()` for that.

Headers set by this function:

| Header | Default value |
|---|---|
| `X-Frame-Options` | `DENY` |
| `X-Content-Type-Options` | `nosniff` |
| `Referrer-Policy` | `strict-origin-when-cross-origin` |
| `Content-Security-Policy` | restricted default-src/script-src/style-src/font-src/img-src policy |
| `Cross-Origin-Resource-Policy` | `same-origin` |
| `Permissions-Policy` | camera/microphone/geolocation/payment/usb/interest-cohort all denied |
| `Cross-Origin-Opener-Policy` | `same-origin` |

### `cwist_http_response_add_hsts`
```c
void cwist_http_response_add_hsts(cwist_http_response *res);
```
Adds `Strict-Transport-Security: max-age=31536000; includeSubDomains` to a TLS response. No-op when the header is already present. Per RFC 6797 section 7.2, call this only from an HTTPS handler; never call it on a plain-HTTP response.
