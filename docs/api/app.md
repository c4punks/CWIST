# Framework & App API

*Header:* `<cwist/sys/app/app.h>` (Proposed)

High-level abstractions for building web applications quickly.

### `cwist_app_create`
```c
cwist_app *cwist_app_create(void);
```
Initializes a new web application instance with default security settings.

### `cwist_app_use_https`
```c
cwist_error_t cwist_app_use_https(cwist_app *app, const char *cert_path, const char *key_path);
```
Enables HTTPS for the application.

### `cwist_app_use_https2` / `cwist_use_https2`
```c
cwist_error_t cwist_app_use_https2(cwist_app *app, bool enabled);

// Convenience macro when your app variable is named `app`
cwist_use_https2(true);
```
Keeps the default HTTPS request path in legacy `HTTP/1.1` mode unless explicitly enabled.
When enabled, CWIST rebuilds the TLS context with an HTTP/2-compatible TLS profile, negotiates `h2` through ALPN, and swaps in the HTTPS/2 request-handler slot for the app.
The HTTP/2 handler feeds decoded requests into the existing routing/middleware stack, so handler code does not need to change.
The current implementation is intentionally narrow: one request stream is handled at a time per TLS connection, with support for the standard client preface, `SETTINGS`, `HEADERS`, `CONTINUATION`, `DATA`, `PING`, and `GOAWAY`.

### `cwist_app_use_pqc_layer`
```c
void cwist_app_use_pqc_layer(cwist_app *app, bool enabled);
```
Enables the post-quantum cryptography (PQC) hybrid TLS layer.
When `enabled` is `true`, CWIST forces `X25519MLKEM768:X25519:P-256` as the key-exchange group list, sets TLS 1.3 as the minimum version, and disables all legacy TLSv1.0–1.2 cipher suites.
This provides **transport-layer quantum resistance** via the NIST-standard ML-KEM-768 (Kyber) hybridized with classical X25519 ECDH, without requiring any OpenSSL knowledge from the application.
Application code never touches BoringSSL directly.

### `cwist_app_use_db`
```c
cwist_error_t cwist_app_use_db(cwist_app *app, const char *db_path);
cwist_db *cwist_app_get_db(cwist_app *app);
```
Opens (or reopens) a SQLite database and keeps the handle on the `cwist_app`. Each incoming request automatically receives the pointer via `req->db`, so handlers can run queries without wiring globals:
```c
void profile_handler(cwist_http_request *req, cwist_http_response *res) {
    cJSON *rows = NULL;
    if (cwist_db_query(req->db, "SELECT name FROM profiles LIMIT 1", &rows).error.err_i16 == 0) {
        char *json = cJSON_PrintUnformatted(rows);
        cwist_sstring_assign(res->body, json);
        free(json);
        cJSON_Delete(rows);
    }
}
```

## Routing

### `cwist_app_get` / `cwist_app_post`
Registers standard HTTP handlers. Supports path parameters using `:name` syntax.

```c
void user_handler(cwist_http_request *req, cwist_http_response *res) {
    char *user_id = cwist_query_map_get(req->path_params, "id");
    // ...
}

cwist_app_get(app, "/users/:id", user_handler);
```

Matching order: exact paths first, then `:param` routes in registration order,
then wildcard routes ending in `*`, longest prefix first (`/static/*` is tried
before `/*` whatever order they were registered in). Every kind of route
ignores one trailing slash, so `/users` also matches `/users/`.

### `cwist_app_get_ex` / `_post_ex` / `_put_ex` / `_delete_ex` / `_patch_ex`
Register a route whose handler also receives a context pointer, so state can
be bound to a route without globals (for example a closure from a language
binding). Matching, `:param` paths, middleware and every transport behave
exactly as for `cwist_app_get()`.

```c
typedef void (*cwist_handler_ex_func)(void *user_ctx, cwist_http_request *req,
                                      cwist_http_response *res);
typedef void (*cwist_handler_ctx_destroy_func)(void *user_ctx);

cwist_error_t cwist_app_get_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                               void *user_ctx, cwist_handler_ctx_destroy_func destroy);
```

Ownership of `user_ctx` passes to the app on every call. If `destroy` is not
NULL it runs exactly once with `user_ctx`:

- when the app is destroyed;
- when the same method and path (one without `:param` segments) is
  registered again, by any routing function, unless the new registration
  passes the same non-NULL `user_ctx`;
- immediately, when the registration fails. The function then returns INT16
  `-1`; success is INT16 `0`.

Multiport sub-apps share the context without owning it. Pass `destroy = NULL`
to keep ownership with the caller. The handler can run on several worker
threads at once, so a shared context needs its own synchronization.

```c
typedef struct { const char *greeting; } greeter;

static void greet(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    const greeter *g = user_ctx;
    (void)req;
    cwist_sstring_assign(res->body, g->greeting);
}

greeter *g = cwist_alloc(sizeof(*g));
g->greeting = "hello";
cwist_app_get_ex(app, "/greet", greet, g, cwist_free);
```

### `cwist_app_route_ex`
The general form of route registration. It takes a context like the `_ex`
functions, endpoint flags like the `_opt` functions and a name for
`cwist_url_for()` like the `_named` functions, so all three can be combined
in one call.

```c
cwist_error_t cwist_app_route_ex(cwist_app *app, cwist_http_method_t method, const char *path,
                                 const char *name, cwist_endpoint_opt_t opts,
                                 cwist_handler_ex_func handler, void *user_ctx,
                                 cwist_handler_ctx_destroy_func destroy);
```

`name` may be NULL and is copied. `opts` 0 means `CWIST_ENDPOINT_DEFAULT`.
`method` must be a real method; `CWIST_HTTP_UNKNOWN` and out-of-range values
fail. Ownership of `user_ctx` follows the rules of `cwist_app_get_ex()`
above, including the release on failure.

```c
cwist_app_route_ex(app, CWIST_HTTP_GET, "/users/:id", "user", CWIST_ENDPOINT_DEFAULT,
                   show_user, db, NULL);
```

### `cwist_app_dispatch_memory`
Runs the full router/middleware/handler pipeline on a raw HTTP/1.x request held
in a memory buffer - no socket, thread, or event loop involved. The response is
serialized (status line + headers + body) into a freshly allocated buffer the
caller frees with `cwist_free()`. One-shot `Connection: close` semantics; this
is the in-memory entry point for embedded transports such as WASM hosts.

```c
char *res_buf;
size_t res_len;
const char *req = "GET /users/7 HTTP/1.1\r\nHost: x\r\n\r\n";
if (cwist_app_dispatch_memory(app, req, strlen(req), &res_buf, &res_len) == 0) {
    fwrite(res_buf, 1, res_len, stdout);
    cwist_free(res_buf);
}
```


### `cwist_app_ws`
Registers a WebSocket handler.
```c
void cwist_app_ws(cwist_app *app, const char *path, cwist_ws_handler_func handler);
```

Routes without parameters are stored in a hash table for O(1) lookups while parameterized patterns fall back to sequential matching.

Middleware registered with `cwist_app_use()` runs on the upgrade request of a WebSocket route (`cwist_app_ws`, `cwist_app_ws_opt`, `cwist_app_ws_async`) before the upgrade, so an auth or rate-limit middleware that answers without calling `next` stops the upgrade with its own response.

### `cwist_app_ws_ex` / `cwist_app_ws_opt_ex`
Register a WebSocket route whose handler also receives a context pointer.
They behave like `cwist_app_ws()` and `cwist_app_ws_opt()`; the handler is
called as `handler(user_ctx, ws)`.

```c
typedef void (*cwist_ws_handler_ex_func)(void *user_ctx, cwist_websocket *ws);

cwist_error_t cwist_app_ws_ex(cwist_app *app, const char *path, cwist_ws_handler_ex_func handler,
                              void *user_ctx, cwist_handler_ctx_destroy_func destroy);
cwist_error_t cwist_app_ws_opt_ex(cwist_app *app, const char *path,
                                  cwist_ws_handler_ex_func handler, cwist_endpoint_opt_t opts,
                                  void *user_ctx, cwist_handler_ctx_destroy_func destroy);
```

Ownership of `user_ctx` follows the rules of `cwist_app_get_ex()`. Both
return INT16 `-1` (after releasing the context) when an argument is NULL,
the route cannot be allocated, or WebSocket support is compiled out
(`CWIST_WS=0`). `cwist_app_ws_allow_origins()` and
`cwist_app_ws_set_deflate()` work on these routes too. In C1M mode the
handler runs on its own thread and can outlive `cwist_app_destroy()`, as a
`cwist_app_ws()` handler can, so stop the server and let the WebSocket
handlers return before destroying the app.

### `cwist_app_ws_allow_origins`
Restricts the `Origin` header values a WebSocket route accepts.
```c
bool cwist_app_ws_allow_origins(cwist_app *app, const char *path, const char *const *origins,
                                size_t count);
```

A browser sends the page's origin with every WebSocket handshake and attaches the site's cookies, so a route that trusts cookies should accept only its own pages (RFC 6455 section 10.2). Entries are exact origins (`"https://app.example.com"`), `"same-origin"`, which accepts an `Origin` with the request's scheme (`https` on TLS, `http` otherwise) whose host and port equal the request's `Host`, or `"*"`, which accepts any origin and a handshake without one. With a list set, a handshake with another origin gets 403, and so does one without `Origin` unless the list has `"*"`. Routes without a list use `CWIST_WS_ALLOWED_ORIGINS` (same entries, comma-separated) when it is set. When neither is set, the default applies: a handshake with an `Origin` must be same-origin, and one without `Origin` is accepted (see "Origin policy" in [websocket.md](websocket.md)). Call it after registering the route; `NULL, 0` drops the list.

The handler reads the upgrade request (path, query, headers) with `cwist_websocket_request(ws)`, or `cwist_websocket_async_request(ws)` on an async route.

```c
static const char *const origins[] = {"https://app.example.com", "same-origin"};
cwist_app_ws(app, "/chat", chat_handler);
cwist_app_ws_allow_origins(app, "/chat", origins, 2);
```

### `cwist_app_ws_set_deflate`
Turns RFC 7692 permessage-deflate on or off for one WebSocket route (default on, unless `CWIST_WS_DEFLATE` turns it off everywhere).
```c
bool cwist_app_ws_set_deflate(cwist_app *app, const char *path, bool enabled);
```

A route that sends secrets next to attacker-chosen text can turn compression off to avoid length side channels. Messages shorter than `CWIST_WS_DEFLATE_MIN_BYTES` (128), and messages DEFLATE does not shrink, are always sent uncompressed. The zlib streams come from a shared pool for the length of one message, so an idle connection holds no compressor memory.

### `cwist_endpoint_opt_t`
Each route can be annotated with a bitmask of behavioral flags:

| Flag | Description |
| ---- | ----------- |
| `CWIST_DYNAMIC` | Default dynamic handler behavior. |
| `CWIST_ENDPOINT_FIXED` | Hint that the route's response is request-invariant. **Does not activate caching in the current revision** - every request is dispatched normally. See `docs/fixed-cache-status.md`. |
| `CWIST_ENDPOINT_FILE` | Hint that the endpoint streams files, enabling Linux/BSD `sendfile` fast paths. |

Use the `_opt` helpers to set these flags:

```c
cwist_app_get_opt(app, "/feed", feed_handler, CWIST_ENDPOINT_FIXED);
cwist_app_get_opt(app,
                  "/download/:id",
                  download_handler,
                  CWIST_DYNAMIC | CWIST_ENDPOINT_FILE);
```

Flags may be OR-ed together to combine behaviors (e.g., `fixed + file`).

## Static Assets

### `cwist_app_static`
```c
cwist_error_t cwist_app_static(cwist_app *app, const char *url_prefix, const char *dir);
```
Mounts a directory (path normalization + traversal guards) at a URL prefix. Static responses still pass through the middleware chain and carry `Content-Length`, `ETag`, `Last-Modified` and `Accept-Ranges`; HEAD gets the headers without the body.

Files are served from an in-memory cache when it holds them and streamed from disk otherwise. At startup the cache is filled with files up to `CWIST_STATIC_CACHE_MAX_FILE` bytes (8 MiB by default) while its budget lasts: `cwist_app_set_max_memspace()`, or twice the size of the static trees capped at 256 MiB. A file requested later that is not cached is read into the cache (outside the cache lock) when it is within that size limit, evicting the least recently used files until it fits the budget. A file larger than the limit or than the whole budget is streamed from disk on each request. When a cached file changes on disk, the hot reload replaces it; if the new version no longer fits, the cached copy is dropped and the file is streamed from disk. The startup scan does not follow symbolic links to directories; files under such a link inside the root are still served on request.

## Error Handling

### `cwist_app_set_error_handler`
Registers a global error handler for status codes >= 400 (e.g., 404 Not Found).
```c
void cwist_app_set_error_handler(cwist_app *app, cwist_error_handler_func handler);
```

### `cwist_app_set_error_handler_ex` / `cwist_app_register_error_handler_ex`
Install the global error handler, or the handler for one status code, with a
context pointer.

```c
typedef void (*cwist_error_handler_ex_func)(void *user_ctx, cwist_http_request *req,
                                            cwist_http_response *res,
                                            cwist_http_status_t status);

cwist_error_t cwist_app_set_error_handler_ex(cwist_app *app, cwist_error_handler_ex_func handler,
                                             void *user_ctx,
                                             cwist_handler_ctx_destroy_func destroy);
cwist_error_t cwist_app_register_error_handler_ex(cwist_app *app, cwist_http_status_t status,
                                                  cwist_error_handler_ex_func handler,
                                                  void *user_ctx,
                                                  cwist_handler_ctx_destroy_func destroy);
```

The framework calls the error handler for the errors it generates itself:
400 for an unusable request target, 404 and 405. A handler for the status
code wins over the global handler. Each call replaces the handler installed
before in the same slot, by the plain or the `_ex` function, and releases a
replaced context with its destructor (unless the same non-NULL context is
installed again). `cwist_app_set_error_handler_ex(app, NULL, NULL, NULL)`
removes the context-carrying global handler.

Ownership of `user_ctx` follows the rules of `cwist_app_get_ex()`: the
destructor runs once, when the app is destroyed, when the handler is
replaced, or right away when the call fails (INT16 `-1`). Multiport sub-apps
share the context without owning it.

### Unused Variables
Use the `CWIST_UNUSED()` macro to suppress compiler warnings for unused handler parameters.
```c
void my_handler(cwist_http_request *req, cwist_http_response *res) {
    CWIST_UNUSED(req);
    cwist_sstring_assign(res->body, "Hello");
}
```

## Health Probes

### `cwist_healthz_register_ex`
Registers a health probe (`cwist/sys/health/healthz.h`) whose name is copied
and whose context has a release hook. `cwist_healthz_register()` keeps the
caller's `name` pointer and never releases `ctx`.

```c
bool cwist_healthz_register_ex(const char *name, cwist_health_probe_fn fn, void *ctx,
                               void (*destroy)(void *ctx));
```

`destroy`, when not NULL, is called as `destroy(ctx)` exactly once:

- when `cwist_healthz_unregister()` removes the probe,
- when a later registration replaces the probe of the same name, by either
  register function and also when it passes the same `ctx` again, or
- before the call returns when it fails (`false`): `name` or `fn` is NULL, 16
  probes are already registered, or memory runs out.

The registry is process-wide and is never torn down, so a probe that is still
registered at exit is not released.

The hook does not run while an evaluation (`cwist_healthz_run()` or
`cwist_app_healthz()`) that started before the removal is still calling
probes. It then runs on the evaluating thread, which can be after
`cwist_healthz_unregister()` has returned.

The `name` and `message` strings of the `cwist_health_probe_t` a probe
returns are not copied. They are read after the probe returned and after its
context may have been released, so return string literals or storage that
stays valid until the same thread evaluates the probe again, such as a
thread-local buffer. Do not return pointers into storage that `destroy`
frees.

A probe that returns a NULL `name` is shown in the JSON with the name it was
registered with.

The probe can run on several threads at once and `destroy` can run on any of
them.

### `cwist_healthz_add_probe_ex` / `cwist_healthz_check_kind`
Register probes tagged with liveness or readiness flags and evaluate only a
selected subset (`cwist/sys/health/healthz.h`).

```c
#define CWIST_HEALTHZ_LIVENESS  1
#define CWIST_HEALTHZ_READINESS 2
#define CWIST_HEALTHZ_ALL       3

typedef struct cwist_healthz cwist_healthz_t;
typedef cwist_health_probe_fn cwist_healthz_probe_fn;

cwist_error_t cwist_healthz_add_probe_ex(cwist_healthz_t *hz, const char *name,
                                         cwist_healthz_probe_fn fn, void *user_data, int flags);
bool cwist_healthz_check_kind(cwist_healthz_t *hz, int kind, char *out_json, size_t out_cap);
```

Pass `NULL` for `hz` to target the default process-wide registry. `flags` and
`kind` must be a non-zero bitmask of `CWIST_HEALTHZ_LIVENESS`,
`CWIST_HEALTHZ_READINESS`, or `CWIST_HEALTHZ_ALL`.

- `cwist_healthz_add_probe_ex()` copies `name` internally (unregister later
  with `cwist_healthz_unregister()`) and returns `CWIST_SUCCESS` on success,
  or an error on invalid input, out of memory, or a full probe table.
- `cwist_healthz_check_kind()` runs only active probes whose flags intersect
  `kind`. When `out_json` is non-`NULL` and `out_cap > 0`, it writes the JSON
  summary (`{"status":...,"probes":[...]}`) into `out_json`. Returns `true`
  when the overall status is `CWIST_HEALTH_OK` (and JSON serialization
  succeeded if requested), `false` otherwise.


## gRPC Methods

### `cwist_app_grpc_unary_ex` / `cwist_app_grpc_stream_ex`
`cwist_app_grpc_unary()` and `cwist_app_grpc_stream()`
(`cwist/net/grpc/grpc.h`) with a release hook for the method's `user_ctx`.

```c
typedef void (*cwist_grpc_release_func)(void *user_ctx);

int cwist_app_grpc_unary_ex(struct cwist_app *app, const char *service, const char *method,
                            cwist_grpc_unary_handler_func handler, void *user_ctx,
                            cwist_grpc_release_func release);
int cwist_app_grpc_stream_ex(struct cwist_app *app, const char *service, const char *method,
                             cwist_grpc_stream_handler_func handler, void *user_ctx,
                             cwist_grpc_release_func release);
```

`release`, when not NULL, is called exactly once with `user_ctx`:

- when `cwist_app_grpc_unregister()` removes the method. If that call passes
  its own non-NULL `release`, that one runs instead.
- when the same service and method is registered again with a different
  `user_ctx`, by any of the four registration functions. Registering the same
  non-NULL pointer again keeps it and adopts the new call's hook.
- when the app is destroyed.
- before the call returns when it fails (`-1`), unless the method is already
  registered with this same pointer and a hook, which keeps owning it.

Calls that are running when the registration ends keep the handler and
`user_ctx` they started with, and `release` waits for them: it runs at once
when none is running, otherwise on the thread that finishes the last call.

Both return `0`, or `-1` for NULL or empty arguments, an allocation failure,
or a name that belongs to a built-in service. Handlers run on several server
threads at once and `release` can run on any of them. Multiport sub-apps
share the context without owning it.


## Concurrency & Thread-Safety

- **Multithreading**: `cwist_app_listen` starts a multithreaded server (one thread per request). Handlers and middleware MUST be thread-safe.
- **Global State**: Avoid using global variables in your handlers. If you need shared state, ensure it is protected by appropriate synchronization primitives (e.g., `pthread_mutex_t`).
- **Context Passing**: Each handler receives `req->app`/`req->db` for shared infrastructure, while `req->private_data` remains available for middleware-to-middleware communication.

## Memory Ownership Rules

- **Framework-Owned**: `cwist_http_request` and `cwist_http_response` objects passed to handlers are owned by the framework. Do NOT destroy them inside the handler.
- **Borrowed Strings**: Strings returned by `cwist_http_header_get` or `cwist_json_get_raw` are borrowed. If you need to keep them after the builder or request is destroyed, you must copy them.
- **Explicit Destruction**: Objects created with `_create` (e.g., `cwist_json_builder_create`, `cwist_websocket_upgrade`) MUST be destroyed by the caller using the corresponding `_destroy` function.

### `cwist_app_listen`
```c
int cwist_app_listen(cwist_app *app, int port);
```
Starts the server loop on the specified port.

## In-Memory Test Client

*Header:* `<cwist/sys/app/test_client.h>`

`cwist_test_client` dispatches synthetic HTTP requests directly through the
app's router and middleware without opening a socket, so integration tests
run in-process with no ports and no teardown race.

### `cwist_test_client_create` / `cwist_test_client_destroy`
```c
cwist_test_client *cwist_test_client_create(cwist_app *app);
void               cwist_test_client_destroy(cwist_test_client *client);
```
Creates and destroys a test client bound to `app`. The client keeps a
per-instance cookie jar that is carried automatically on subsequent requests.

### Request helpers
```c
cwist_http_response *cwist_test_client_get(cwist_test_client *client, const char *path);
cwist_http_response *cwist_test_client_post(cwist_test_client *client, const char *path,
                                            const char *body, const char *content_type);
cwist_http_response *cwist_test_client_post_json(cwist_test_client *client, const char *path,
                                                 const char *json_body);
cwist_http_response *cwist_test_client_put(cwist_test_client *client, const char *path,
                                           const char *body, const char *content_type);
cwist_http_response *cwist_test_client_delete(cwist_test_client *client, const char *path);
cwist_http_response *cwist_test_client_patch(cwist_test_client *client, const char *path,
                                             const char *body, const char *content_type);
```
Each returns a `cwist_http_response *` owned by the caller; free with
`cwist_http_response_destroy()`.

For full control over headers, cookies, and query string use:
```c
cwist_http_response *cwist_test_client_request_ex(cwist_test_client *client,
                                                  cwist_http_method_t method, const char *path,
                                                  const cwist_test_client_request_options *opts);
```

### Cookie jar
```c
void        cwist_test_client_set_cookie(cwist_test_client *client,
                                         const char *name, const char *value, const char *path);
const char *cwist_test_client_get_cookie(cwist_test_client *client, const char *name);
void        cwist_test_client_clear_cookies(cwist_test_client *client);
```

### Test assertion macros
```c
CWIST_ASSERT_STATUS(res, expected_status)
CWIST_ASSERT_HEADER(res, header_name, expected_value)
CWIST_ASSERT_BODY_CONTAINS(res, snippet)
```
Each macro prints a `[ASSERT FAIL]` message with file and line number and
calls `exit(1)` on failure, matching the style of the framework's own test
suite.
