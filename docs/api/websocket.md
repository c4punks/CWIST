# WebSocket API

The WebSocket module allows upgrading standard HTTP connections to persistent WebSocket connections.

## Functions

### `cwist_websocket_upgrade`
Upgrades an incoming HTTP request to a WebSocket connection.
```c
cwist_websocket *cwist_websocket_upgrade(cwist_http_request *req, int client_fd);
```
- Returns a `cwist_websocket` context on success, or `NULL` on failure.
- Automatically handles the handshake and sends the `101 Switching Protocols` response.
- Applies the default Origin policy (below) and sends 403 to a refused request.
- **Ownership:** The returned pointer is owned by the caller and must be destroyed with `cwist_websocket_destroy`.

### `cwist_websocket_upgrade_ex`
```c
cwist_websocket *cwist_websocket_upgrade_ex(cwist_http_request *req, int client_fd,
                                            const char *const *allowed_origins,
                                            size_t origin_count);
```
Applies an Origin allow-list during the upgrade. Entries are exact origins,
`"same-origin"` or `"*"` (any origin, and a request without one). With a list,
a mismatched Origin is rejected with 403, and so is a missing one unless the
list has `"*"`. Pass `NULL` for `allowed_origins` to get the default policy
below. Every upgrade rejects an unsupported WebSocket version with
426 and `Sec-WebSocket-Version: 13`. `Upgrade` and `Connection` accept
comma-separated, case-insensitive token lists.

`cwist_websocket_upgrade_response_ex()` provides the same validation when the
caller constructs the response directly.

### Origin policy

A browser sends the page's origin in the `Origin` header of every WebSocket
handshake (RFC 6455 section 4.1) and attaches the site's cookies, so without
a check a page on another site can open a WebSocket with the user's session
(cross-site WebSocket hijacking, RFC 6455 section 10.2). Every upgrade without
a list of its own (`cwist_websocket_upgrade()`, `cwist_websocket_upgrade_response()`,
`_ex()` with `NULL`, graphql-ws, app routes without
`cwist_app_ws_allow_origins()`) is checked as follows:

1. `CWIST_WS_ALLOWED_ORIGINS` set: that list applies, with the same entries
   (comma-separated). `*` accepts any origin.
2. Otherwise a handshake with `Origin` must be same-origin (RFC 6454
   section 5). The Origin's scheme must be the request's own: `https` when
   the connection is TLS, `http` otherwise. Its host and port must equal the
   request's `Host`, where an omitted port on either side is the scheme's
   default (80 for `http`, 443 for `https`). Other origins, and
   `Origin: null`, get 403.
3. A handshake without `Origin` is accepted.

Why requests without `Origin` are accepted: `Origin` is a browser control.
Browsers always send it on a WebSocket handshake, and a page cannot remove
it, so the attack above always carries a foreign `Origin` and is refused.
Clients that send no `Origin` are not browsers (CLI tools, server-to-server
clients); they attach no cookies on a page's behalf, and refusing them would
break them without stopping any browser attack. Authenticate those clients
with middleware (`cwist_app_use()`), which runs on the upgrade request.

Behind a TLS-terminating proxy the server sees a plain request, while the
browser's origin is `https://`, so the default refuses those pages. CWIST has
no trusted-proxy setting and never takes the scheme from `X-Forwarded-Proto`
or `Forwarded`: any client can send those headers. Such a deployment must
list its origin, with `cwist_app_ws_allow_origins()` or
`CWIST_WS_ALLOWED_ORIGINS` (for example `https://app.example.com`).

The `"same-origin"` list entry is checked the same way, scheme included.

To accept any origin as before, set `CWIST_WS_ALLOWED_ORIGINS="*"` or give the
route the list `{"*"}`.

### `cwist_websocket_request`
```c
const cwist_http_request *cwist_websocket_request(const cwist_websocket *ws);
```
Returns the upgrade request the connection was created from, so a handler
can read its path, query and headers (for example a token or cookie). It is a
copy made at the upgrade, valid until the connection is destroyed (for a
`cwist_app_ws` handler: until the handler returns). It has no body and no
socket (`client_fd` is -1). Do not modify or free it.

```c
void chat_handler(cwist_websocket *ws) {
    const cwist_http_request *req = cwist_websocket_request(ws);
    const char *token = cwist_http_header_get(req->headers, "Authorization");
    /* ... */
}
```

`cwist_websocket_async_request(ws)` is the same for an async connection; it
is valid from `on_open` until `on_close` returns, on the reactor thread.

### `cwist_websocket_receive`
Receives a single WebSocket frame.
```c
cwist_ws_frame *cwist_websocket_receive(cwist_websocket *ws);
```
- Blocks until a frame is available.
- Returns `NULL` if the connection is closed or an error occurs.
- **Ownership:** The returned frame must be freed with `cwist_websocket_frame_destroy`.

### `cwist_websocket_send`
Sends data as a WebSocket frame.
```c
int cwist_websocket_send(cwist_websocket *ws, cwist_ws_opcode_t opcode, const uint8_t *data, size_t len);
```

## Opcode Types
- `CWIST_WS_FRAME_TEXT`: Text data (UTF-8)
- `CWIST_WS_FRAME_BINARY`: Binary data
- `CWIST_WS_FRAME_CLOSE`: Connection close
- `CWIST_WS_FRAME_PING` / `CWIST_WS_FRAME_PONG`: Heartbeat

## Integration with `cwist_app`
Use `cwist_app_ws` to register a WebSocket route.

```c
void my_ws_handler(cwist_websocket *ws) {
    // Handling logic
}

cwist_app_ws(app, "/chat", my_ws_handler);
```

The framework performs the upgrade, calls the handler once per connection,
and closes and frees `ws` when the handler returns. Do not call
`cwist_websocket_close()` or `cwist_websocket_destroy()` on it in the
handler: the framework would free it a second time.

The handler runs on its own thread in both server modes, so it may block in
`cwist_websocket_receive()`. Use a connection from one thread at a time.

On an app that serves HTTPS (`cwist_app_use_https()`), WebSocket routes are
served over TLS (`wss://`) through the same API, for both `cwist_app_ws` and
`cwist_app_ws_async`.

## Async (C1M) WebSocket API

*Header:* `<cwist/net/websocket/websocket_async.h>`

In C1M mode (`CWIST_C1M_MODE=1`) the reactor watches sockets and delivers
each complete message through a callback instead of blocking in
`cwist_websocket_receive`. Use `cwist_app_ws_async` to register a route on
this path.

### `cwist_app_ws_async`
```c
void cwist_app_ws_async(cwist_app *app, const char *path,
                        cwist_ws_on_message_t on_message, void *user_data);
```
Registers a reactor-driven WebSocket route. For each complete message the
reactor invokes `on_message(ws, frame, user_data)` on the reactor thread.
`user_data` is an opaque pointer passed through unchanged; use it for
per-handler state (broadcast list, room context, etc.).

### `cwist_app_ws_async_ex`
```c
typedef void (*cwist_ws_on_open_t)(cwist_websocket_async *ws, void *user_data);
typedef void (*cwist_ws_on_close_t)(cwist_websocket_async *ws, void *user_data);

cwist_error_t cwist_app_ws_async_ex(cwist_app *app, const char *path,
                                    cwist_ws_on_open_t on_open,
                                    cwist_ws_on_message_t on_message,
                                    cwist_ws_on_close_t on_close, void *user_data,
                                    cwist_handler_ctx_destroy_func destroy);
```
`cwist_app_ws_async()` with open and close notification and an owned context.
`on_open` and `on_close` may be NULL. For each connection the callbacks run
on the reactor thread that owns it: `on_open` once, `on_message` per complete
message, `on_close` once. `on_open` may already send on the connection and
read `cwist_websocket_async_request()`.

- `on_close` runs exactly once for every connection for which `on_open` ran,
  or would have run when `on_open` is NULL: after a close handshake, a
  protocol error, a dropped peer or an idle timeout. It is the last callback
  of the connection, and `ws` is invalid once it returns.
- A refused upgrade (403, 426, a middleware answer) is not a connection, so
  neither hook runs for it.
- A connection that is still open when the server stops is not torn down, and
  its `on_close` does not run. Close the connections first when that matters.
- `destroy`, when not NULL, is called as `destroy(user_data)` exactly once:
  when the app is destroyed, when the same path is registered again as a GET
  or WebSocket route (unless the new registration passes the same non-NULL
  pointer), or before the call returns when it fails. Multiport sub-apps
  share the context without owning it.
- Open connections do not keep `user_data` alive. Replace the route or
  destroy the app only after its connections have closed and the server has
  stopped.
- Connections live on different reactor threads, so `user_data` is used from
  several threads at once.

It returns INT16 `0`, or INT16 `-1` (after releasing the context) when `app`,
`path` or `on_message` is NULL, the route cannot be allocated, or WebSocket
support is compiled out (`CWIST_WS=0`).


### `cwist_ws_on_message_t`
```c
typedef void (*cwist_ws_on_message_t)(cwist_websocket_async *ws,
                                      cwist_ws_frame *frame,
                                      void *user_data);
```
Callback invoked once per complete message. The callback **must** release
`frame` with `cwist_websocket_frame_destroy()`. It is safe to call
`cwist_websocket_async_send()` and `cwist_websocket_async_close()` from
inside this callback.

### `cwist_websocket_async_send`
```c
int cwist_websocket_async_send(cwist_websocket_async *ws,
                               cwist_ws_opcode_t opcode,
                               const uint8_t *data, size_t len);
```
Sends one FIN-terminated frame without blocking. On `EAGAIN` or a short
write the remainder is parked on a one-shot reactor write slot and drained
when the socket becomes writable. Returns `0` on success, `-1` on failure.

### `cwist_websocket_async_close`
```c
void cwist_websocket_async_close(cwist_websocket_async *ws);
```
Initiates the close handshake without blocking. Queues a CLOSE frame and
schedules connection cleanup. Safe to call from inside the `on_message`
callback; `NULL` is ignored. Called on the reactor thread outside a callback
(a reactor timer, a posted task), the connection ends as soon as the CLOSE
frame is written, whether or not the idle sweep runs
(`CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC=0`).

An async connection that received nothing for `CWIST_WS_PING_INTERVAL_SEC`
(default 60) gets a keepalive Ping. The peer's Pong counts as activity for
`CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC` and is not passed to `on_message`.

## GraphQL subscriptions (graphql-ws)

> Supported since v3.8. The feature is opt-in only and changes no existing
> behavior when unused.

`cwist/graphql_ws.h` implements the `graphql-transport-ws` subprotocol on top
of the non-blocking WebSocket transport. Use `cwist_graphql_ws_upgrade()` (or
`cwist_graphql_ws_upgrade_response()`) to require and select that subprotocol
during the HTTP upgrade. They apply the default Origin policy above;
`cwist_graphql_ws_upgrade_ex()` and `cwist_graphql_ws_upgrade_response_ex()`
take the endpoint's own allow-list, with the same entries as
`cwist_app_ws_allow_origins()`. Once attached, the server closes connections that do
not send `connection_init` within 5 seconds with code 4408;
`cwist_graphql_ws_attach_ex()` accepts a custom timeout in milliseconds, or 0
to disable it.

- `connection_init` -> `connection_ack`; `subscribe` before init closes the
  socket with code `4429`.
- `subscribe {id, payload:{query,variables,operationName}}` -> one
  `next {id, payload:{data:{...}}}` per published event, `error {id, payload:[...]}`
  when the operation fails to start, `complete {id}` when it ends.
- `ping`/`pong` JSON keepalive after init. Malformed traffic closes with
  `4400`/`4401`; duplicate operation ids close with `4409`.
- One connection may keep at most 100 subscriptions open
  (`CWIST_GRAPHQL_WS_DEFAULT_MAX_OPERATIONS`); a `subscribe` beyond that gets an
  `error` and the connection stays open. Change the limit per endpoint with
  `cwist_graphql_ws_set_max_operations(gws, n)`, where 0 removes it.

Subscription fields are registered on an endpoint with
`cwist_graphql_ws_add_subscription()`; the resolver returns an event source
(`cwist_graphql_event_source_create()` + `cwist_graphql_event_source_add_topic()`).
Application code fans events out through the in-process, thread-safe topic
broker `cwist_graphql_publish(topic, payload)` - delivery to the wire happens
on the owning reactor thread, so publish may be called from any thread.

```c
cwist_graphql_ws_t *gws = cwist_graphql_ws_create(schema);
cwist_graphql_ws_add_subscription(gws, "counter", counter_subscribe, NULL);
cwist_graphql_ws_attach(gws, upgraded_fd, reactor, NULL, 0);
/* elsewhere, any thread: */
cwist_graphql_publish("counter", payload); /* -> next {data:{counter: payload}} */
```

Client `complete {id}` and socket close both tear the subscription down
without leaking. See `tests/test_graphql_subscriptions.c` for an end-to-end
example over a socketpair-driven reactor.

### `cwist_app_graphql_ws`
```c
cwist_error_t cwist_app_graphql_ws(cwist_app *app, const char *path, cwist_graphql_ws_t *gws);
```
Serves an endpoint on an app route, so the application neither upgrades the socket nor finds a reactor. The app does what `cwist_graphql_ws_upgrade()` and `cwist_graphql_ws_attach()` do by hand.

- An upgrade request that does not offer the `graphql-transport-ws` subprotocol gets `400`. An accepted one gets the subprotocol in its `101`. An incomplete `connection_init` handshake closes with `4408` after 5 seconds.
- It is an ordinary route: middleware runs for the upgrade request, `cwist_app_ws_allow_origins()` and `cwist_app_ws_set_deflate()` apply to `path`, and registering `path` again replaces it.
- The route needs the C1M (reactor) mode, like `cwist_app_ws_async()`. In classic mode an upgrade gets `501`.
- The route takes its own reference on `gws`, and so does every connection. The caller still calls `cwist_graphql_ws_destroy()` for the reference from `cwist_graphql_ws_create()`, at any time after registering. The endpoint is freed when the last reference goes. The schema is not owned and must outlive the endpoint.
- `cwist_graphql_publish()` reaches the connections of the calling process only. `cwist_app_listen()` forks its workers, so publish from the worker that should deliver (a request handler, or a thread started in that worker), or run a single worker.
- It returns an int16 error: `0` on success, `-1` when an argument is NULL or the route cannot be registered.

```c
cwist_graphql_ws_t *gws = cwist_graphql_ws_create(schema);
cwist_graphql_ws_add_subscription(gws, "counter", counter_subscribe, NULL);
cwist_app_graphql_ws(app, "/graphql", gws);
cwist_graphql_ws_destroy(gws); /* the route keeps the endpoint */
cwist_app_listen(app, 8080);
```


## Running your own reactor

`cwist_graphql_ws_attach()` takes a reactor that the caller created with `cwist_reactor_create()` and runs with `cwist_reactor_run()` (`cwist/sys/io/reactor.h`). Two rules apply to such a reactor.

### `cwist_reactor_ignore_global_shutdown`
```c
void cwist_reactor_ignore_global_shutdown(cwist_reactor_t *reactor);
```
By default `cwist_reactor_run()` returns when `cwist_reactor_stop()` is called or when the process-wide running flag clears (SIGTERM, SIGINT or `cwist_shutdown_request()`). In the second case the loop returns with connections still attached, and their close callbacks never run. After this call the reactor ignores the global flag and stops only on `cwist_reactor_stop()`. Call it before `cwist_reactor_run()`, from the thread that sets the reactor up. It cannot be undone, and `NULL` is ignored.

### Teardown order
A reactor only maps descriptors to one-shot callbacks. It does not know which connections are attached to it, so there is no call that closes them all, and `cwist_reactor_destroy()` neither closes descriptors nor runs a close callback. The code that attaches connections tears them down in this order:

1. Stop attaching new connections.
2. End every attached connection while the reactor is still running, so that its close callback runs on the run thread and releases its state. Close it from the run thread, or let the peer close it.
3. Once the last close callback has returned, call `cwist_reactor_stop()`. It may be called from any thread, and the run loop notices within 100 ms.
4. Join the thread that called `cwist_reactor_run()`.
5. Call `cwist_reactor_destroy()`, then release what the connections referred to, such as the endpoint with `cwist_graphql_ws_destroy()`.

Destroying a reactor that still has connections attached leaks their state and descriptors. For async WebSocket connections it is also a use after free: unless both `CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC` and `CWIST_WS_PING_INTERVAL_SEC` are `0`, a watchdog thread keeps posting the idle sweep to the reactor for as long as one of its connections exists.

```c
cwist_reactor_t *reactor = cwist_reactor_create();
cwist_reactor_ignore_global_shutdown(reactor);
pthread_create(&thread, NULL, run_reactor, reactor); /* cwist_reactor_run() */
/* ... attach connections, serve ... */
/* every connection has closed: */
cwist_reactor_stop(reactor);
pthread_join(thread, NULL);
cwist_reactor_destroy(reactor);
cwist_graphql_ws_destroy(gws);
```
