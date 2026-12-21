# CWIST Zig bindings

Zig API for CWIST (issue #36), next to the Rust bindings in `bindings/rust/`.

* The C API is translated from the installed CWIST headers at build time
  (`b.addTranslateC`, see `src/cwist.h`) and available as `cwist.c`.
  `src/cwist.h` includes every canonical header (all of
  `include/cwist/<area>/`, plus `openapi.h` and `livemsg.h`; not the WASM,
  WASI or bare-metal port headers), so `cwist.c` has 974 of the 984
  functions in `docs/api/v4.0-api-baseline.txt`. `api-unbound.txt` lists the
  other 10 (8 lwIP bare-metal port functions and 2 `cwist_port_*` bare-metal
  hooks) with the reason.
* `src/cwist.zig` (the package root) and the files it re-exports
  (`src/http.zig`, `src/html.zig`, `src/web.zig`, `src/json.zig`,
  `src/realtime.zig`, `src/client.zig`, `src/grpc.zig`, `src/data.zig`,
  `src/css.zig`, `src/validation.zig`, `src/security.zig`, `src/sys.zig`) add a Zig layer on top:
  * `App` with `get`/`post`/`put`/`delete`/`patch` routes, and `routeWith`
    (any method, endpoint options, route name, owned context)
  * Error handlers (`onError`, `onStatus`)
  * WebSocket routes (`websocket`, `WebSocket.recv`/`sendText`/`sendBinary`/`request`,
    `wsAllowOrigins`, `wsDeflate`)
  * Static files (`staticDir`) and listener setup (`useHttps`, `useHttps2`,
    `useHttps3`, `useHttp2`, `useHttp3`)
  * Custom middleware (`useMiddleware`) and built-in middleware (`useBuiltinMiddleware`)
  * `Request`, `Response`, and `OwnedResponse`
  * Deferred async responses (`AsyncResponse.defer`, `respond`, `respondWith`, `abort`, `setTimeout`)
  * In-memory `dispatch`, `listen` and `shutdown`

## Status

The Zig binding is a supported CWIST binding and ships with CWIST v4.5.1.
It is versioned separately from CWIST, in `build.zig.zon` (currently
0.3.0). While the version is 0.x, a breaking change to the public Zig API
bumps the minor number and is noted in this file.

## Zig version

Pinned to **Zig 0.17.0** (`minimum_zig_version` in `build.zig.zon`, and the
exact release in CI). Zig is pre-1.0 and changes its build and language APIs
between releases, so the pin moves only in a dedicated PR.

## Build

CWIST must be built and installed first; libcwist is found through
`pkg-config --static cwist`:

```bash
make && make install PREFIX=$HOME/.local
export PKG_CONFIG_PATH=$HOME/.local/lib/pkgconfig
cd bindings/zig && zig build test
```

`zig build test` runs the in-memory tests (`src/cwist.zig` and the
`src/*_test.zig` files it imports) and the real-socket tests
(`src/socket_test.zig` and the `*_socket_test.zig` files it imports: HTTP
routes, error handlers, static files with 304, live SSE, chunked bodies,
deferred responses, WebSocket echo and the Origin policy, HTTPS through
`curl`). The HTTPS test needs `curl`. Test files are written under
`.zig-cache/tmp/`.

The tests that need an external server run only when their environment
variable is set, and are skipped otherwise: `CWIST_REDIS_HOST` or
`CWIST_REDIS_PORT` (Redis or Valkey), `CWIST_NATS_URL` (NATS; JetStream for
the job queue), `CWIST_PG_CONNINFO` and `CWIST_MYSQL_CONNINFO` (connection
strings; CWIST must be built with PostgreSQL or MySQL support).

## API coverage gate

`zig build api-coverage` compiles `src/coverage.zig` against the translated
module: every baseline function must be a function in `cwist.c`, or be listed
in `api-unbound.txt`; a listed function that is translated fails too, so the
list only shrinks. Functions that `bindings/platform-only.txt` (shared with
the D and Rust gates) marks as declared on one OS only must be translated on
that OS and absent elsewhere. `scripts/ci/check_binding_coverage.py zig` checks the same
thing from the header list without a compiler. Both run in `zig.yml`. The step
reads `docs/api/` and works only inside the CWIST repository.

The script also checks the idiomatic layer: every translated function must be
called by a wrapper source under `src/` (as `c.<name>`; test files do not
count) or be listed in `api-unwrapped.txt` with the reason it is raw only.
That list may only shrink too.

`build.zig` links libcwist and its bundled dependencies statically from the
`cwist.pc` link directories; `-lstdc++` maps to Zig's own libc++. On macOS,
add Homebrew's curl to `PKG_CONFIG_PATH`
(`/opt/homebrew/opt/curl/lib/pkgconfig`), as for the Rust bindings.

## Use from another package

```zig
// build.zig.zon
.dependencies = .{ .cwist = .{ .path = "path/to/CWIST/bindings/zig" } },

// build.zig
const cwist = b.dependency("cwist", .{ .target = target, .optimize = optimize });
exe.root_module.addImport("cwist", cwist.module("cwist"));
```

See `example/zig-hello/` for a complete server.

## Safe-wrapper surface

The `src/cwist.zig` safe layer covers the following types and functions.
Everything else is accessible through the raw C translation at `cwist.c`
(see "Raw access" below).

| Symbol | Description |
|---|---|
| `Error` | Error set of the wrapper (route, middleware, header, body, dispatch, listen, deferred, config failures) |
| `Method` | HTTP method enum |
| `LogFormat` | Access-log format enum |
| `middleware.requestId` | Request-ID header injection |
| `middleware.accessLog` | Structured access logging |
| `middleware.rateLimitIp` | Per-IP request rate limiting |
| `middleware.metrics` | Prometheus metrics endpoint |
| `middleware.cors` | Same-origin only: emits no CORS headers |
| `middleware.corsAllowOrigin` | CORS headers and 204 preflights for one exact origin (or `*`) |
| `middleware.jwtAuth` | HMAC-SHA256 JWT bearer authentication |
| `middleware.compress` | Response compression |
| `Request` | Borrowed view of one HTTP request |
| `Response` | Borrowed view of one HTTP response |
| `OwnedResponse` | Heap-allocated response for out-of-handler use |
| `AsyncResponse` | Deferred response across threads |
| `Request` (more) | `queryParams`, `pathParams`, `cookies`, `multipart`, `clientIp`, `wantsFragment`, `fragmentTarget` |
| `Response` (more) | `body`, `header`, `removeHeader`, security headers, `setBodyStatic`, `setBodyManaged`, `sendFile`, chunked producer (`streamBegin`/`streamWrite`/`streamEnd`), buffered SSE (`sseInit`/`sseEvent`/`sseData`/`sseComment`), cookies, HTML answers (`setHtml`, `setView`, `addOob`, `htmlRedirect`), `serialize`, `serializeHead`, `stringify` |
| `OwnedRequest` | A request parsed from bytes, for tools and tests |
| `SString`, `CwistString` | CWIST strings and owned C strings (`deinit` frees with `cwist_free`) |
| `Arena` | Request-scoped bump allocator; `QueryMap.initInArena`, `OwnedResponse.initInArena` |
| `QueryMap`, `Cookies`, `CookieOptions` | String maps, cookie parsing, `http.cookieEncode`/`cookieDecode` |
| `Multipart` | `multipart/form-data` parser |
| `JsonBuilder` | JSON text builder |
| `HeaderList` | Standalone header list |
| `SseStream`, `SseEvent` | Live Server-Sent Events stream that outlives the handler |
| `Element`, `Component(Props)` | HTML element builder and components |
| `http.statusReason`, `formatDate`, `parseDate`, `methodName`, `parseMethod`, `serverStats` | Small helpers |
| `App` | Server lifecycle, routes (`routeWith`, `RouteOptions`), middleware, error handlers, WebSocket routes, static files, HTTPS/HTTP2/HTTP3 setup |
| `App` (more) | Context-free forms (`routeSimple`, `useSimple`, `useOrPoison`, `onErrorSimple`, `onStatusSimple`, `websocketSimple`), `websocketWith`, `urlFor`, assets (`assetPrefix`, `assetAdd`, `assetAddFile`, `assetUrl`), `enableMetrics`, `enableHealthz`, `enableOpenApi`, `openApiAnnotate`, `enableSwagger`, sessions (`useSession`, `setSessionName`, `setSessionMaxAge`), `useDb`, `useNukeDb`, `useDbPool`, `useRedis`, `useScheduler`, `autoRdbms`, `mountRdbms`, TLS (`reloadTls`, `usePqcLayer`, `setTlsGroups`), `configureBdr`, `setMaxMemspace`, `listenWith`, `listenFromEnv`, `multiport`, `multiportApp`, `dispatchRequest`, `dispatchStream` |
| `middleware` (more) | `compressWith`, `resetCompressionBackends`, `csrf`, `wafLite`, `session`, `otelTrace`, `rateLimitReset` |
| `Request` (app) | `session`, `csrfToken`, `otelTraceId`, `endpointOptions`, flash messages (`flashSet`, `flashGet`, `flashPeek`, `flashPopAllJson`) |
| `App.websocketAsync`, `AsyncWebSocket` | WebSocket route on the callback-shaped (reactor) path |
| `WebSocket` (more) | `sendFragments`, `sendSequenced`, `recvSequenced`, `close` |
| `OwnedWebSocket`, `realtime.upgradeResponse` | Standalone upgrade on a socket the caller owns, and the 101 answer without sending |
| `Json`, `JsonValue` | Owned JSON trees and borrowed read-only nodes (cJSON) |
| `graphql.Schema` | Query and mutation resolvers, `execute`, `serve` |
| `graphql.Subscriptions`, `graphql.EventSource`, `graphql.publish` | graphql-ws endpoint, subscription resolvers and the in-process broker |
| `Reactor` | A reactor the application runs, for graphql-ws and `webrtc.Context.initOn` |
| `livemsg` | Message runtime over WebSocket or WebRTC (`Runtime`, `Peer`, `Reply`, `serve`, `serveArgs`) |
| `webrtc.Context`, `webrtc.Conn` | DataChannel server: SDP answers, message, channel and close callbacks |
| `HttpClient` | HTTP/1.1 and HTTP/2 client (libcurl): redirects, timeout, CA bundle, Alt-Svc, `file://` root |
| `Http3Client` | HTTP/3 client over QUIC: server, trust, timeouts, retries, 0-RTT, datagrams |
| `grpc` | Server methods (`unary`, `stream`, `unaryWith`, `streamWith`, `unregister`, `health`, `reflection`), `Stream`, `Client` and `Call`, `Channel` and `ChannelCall` (load balancing, retries, service config), framing (`encodeMessage`, `decodeMessage`, `Decoder`), metadata |
| `grpc.pb` | Protobuf wire format `Writer` and `Reader` |
| `proxy` | Reverse proxy rules (`route`, `portForward`, `tcpForward`, `udpForward`), `configure`, `listen`, `reset` |
| `tls.stats`, `App.useEch`, `Request.pushResource` | TLS listener counters, ECH (the call fails unless the TLS library has ECH), HTTP/2 server push |
| `Db`, `DbPool`, `data.nuke`, `data.migrate` | SQLite connection, connection pool, NukeDB and schema migrations |
| `Orm` | ORM over a SQL socket: JSON and typed results, insert/update/delete/select helpers |
| `Pg`, `MySql` | PostgreSQL and MySQL connections (need a CWIST built with them) |
| `Redis`, `RedisPool`, `RedisReply` | Redis client, pool and reply trees; `middleware.rateLimitIpRedis` |
| `Nats` | NATS publish and subscribe |
| `JobQueue` | Durable at-least-once job queue on Redis streams or NATS JetStream |
| `Scheduler` | In-process background and delayed jobs |
| `data.crypt`, `data.sync` | Sealed SQLite images and the one-shot database transfer |
| `App.db`, `App.dbPool`, `App.redisPool`, `App.scheduler` | The handles an app owns after `useDb`, `useDbPool`, `useRedis`, `useScheduler` |
| `css` | Colors (`Rgb`, `Hsl`), generated design system (`Config`), `minify`, `bundle`, component-scoped classes (`Scope`) |
| `template` | Template engine: strings and files, diagnostics, include root |
| `validation.schema`, `validation.zod`, `validation.heal` | JSON schemas, strict validation, JSON repair |
| `validation.Bind` | Binds JSON, form and query data into an `extern struct` with rules; 400 answers |
| `jwt`, `Request.jwtClaims` | HS256, ES256 and EdDSA tokens, chunked tokens, the claims of the JWT middleware |
| `seq`, `seq_auth` | Sequenced fragments and their authenticated envelope |
| `siphash` | SipHash-2-4 |
| `sys.log`, `sys.availableRam`, `sys.isRamCritical`, `sys.IoQueue` | Internal log level, memory headroom, platform job queue |
| `CwistBytes` | Binary data owned by the caller (`deinit` frees with `cwist_free`) |
| `web.Mux` | Standalone router with groups and per-route middleware; `handleWith` for handlers with a context the router can own |
| `web.Session`, `web.OwnedSession` | Signed cookie session of a request; `Session.detach` takes it out of the request |
| `web.Config` | Configuration from the environment and `.env` files |
| `web.Logger`, `web.log_async` | Leveled logging and the background log writer |
| `web.health`, `web.metrics` | Readiness probes (`registerWith` for an owned context) and the Prometheus registry |
| `web.TestClient` | In-process HTTP client with a cookie jar |
| `web.Bdr` | Response cache (Big Dumb Reply) |
| `web.StreamRequest` | Request fed in pieces, dispatched with a streaming response |
| `App.http3`, `Http3Context`, `Http3Conn` | HTTP/3 settings of an app (early data, push, timeouts, datagram callbacks, last close error) and datagrams on the connection of a request (`Request.http3Conn`) |
| `Request.pushResourceHttp3`, `Request.app`, `Request.db` | HTTP/3 server push for the request being handled; the app and the database that serve a request |
| `App.websocketAsyncWith` | Async WebSocket route with open and close hooks and an owned context |
| `graphql.Subscriptions.route` | graphql-ws on a route of the app |
| `Reactor.ignoreGlobalShutdown` | A reactor that keeps running through `shutdown()` |
| `jwt.Claims.json` | The whole claims payload as JSON (numbers, arrays, objects) |
| `web.wafIsSafe`, `web.sanitizeHtml`, `web.RdbmsProvider`, `web.applyProfile`, `web.installSignalHandlers` | Helpers |
| `WebSocket`, `Message` | Blocking WebSocket connection and received messages |
| `shutdown` | Graceful shutdown from any thread |

## Raw-only functions

788 of the 974 bound functions are used by the Zig layer. `api-unwrapped.txt`
lists the other 186 with the reason; they stay reachable through `cwist.c`.
Of those 186 entries, 136 are raw only by design and 50 are new v4.7
additive C APIs with idiomatic wrappers pending; no entry waits for a C API
change:

* Allocator, garbage collector and malloc interception internals, reactor
  fd/timer and io_uring primitives, HTTP/2 flow control and stream takeover
  hooks, the fast-path writer, server accept loops behind `App.listen`, and
  WebTransport session/stream APIs (declared, not wrapped, and no wrapper is
  planned; `Http3Client.poll` wraps `cwist_webtransport_client_poll` because
  it drives raw QUIC datagrams).
* `cwist_metric_set` and `cwist_metric_observe` take a C `long double`,
  which has no portable ABI: `web.metrics.set` and `web.metrics.observe`
  call the `f64` variants (`cwist_metric_set_f64`,
  `cwist_metric_observe_f64`).

Include paths are those of `include/cwist/` in the repository; `src/cwist.h`
lists them.

## Raw access

Use `cwist.c` to call any CWIST function directly from Zig:

```zig
const cwist = @import("cwist");

fn handler(ctx: void, req: cwist.Request, res: cwist.Response) void {
    _ = ctx;
    _ = req;

    // Raw C call for a function without a Zig wrapper.
    const pending = cwist.c.cwist_gc_scope_pending_count();
    _ = pending;

    res.setStatus(200);
    res.setBody("ok") catch {};
}
```

All pointers from the raw C API follow CWIST's ownership rules as documented
in the C headers; Zig does not manage their lifetimes automatically.

## Handlers, lifetimes and threads

* A handler is `fn (Context, cwist.Request, cwist.Response) void` or `!void`;
  an error answers 500. `Context` is a pointer, or `void` with `{}` at
  registration; CWIST hands it back on every request. It is borrowed and must
  outlive the app, except with the registrations that take a `deinit_fn`
  (`routeWith`, `onError`, `onStatus`, `websocket`): pass a function and the
  app owns the context and calls it exactly once (app destroyed, registration
  replaced, or registration failed); pass `null` to borrow.
* `Request` and `Response` are views of CWIST's objects for one handler call.
  Slices from `Request` point into CWIST's memory and must not be kept after
  the handler returns.
* Custom middleware signature is `fn (Context, cwist.Request, cwist.Response, *cwist.Next) void`.
  Calling `next.call()` advances the chain to the next middleware or final handler.
* `AsyncResponse.defer(req, res)` returns a heap handle, `*AsyncResponse`,
  that can be completed across threads with `respond`, `respondWith`, or
  `abort`. Copies of the pointer share one state: the first completion wins
  and later ones return false. Call `deinit` exactly once; it answers 500 if
  the exchange is still pending. (0.2.0 changed this from a copyable value,
  where completing two copies released the C handle twice.)
* `middleware.jwtAuth(secret)` passes the secret to CWIST, which copies it
  (since CWIST 4.5.1; the binding no longer keeps its own copy).
* The `...With` forms that take a `deinit` function (`Mux.handleWith`,
  `health.registerWith`, `App.websocketAsyncWith`, `grpc.unaryWith`,
  `grpc.streamWith`) hand the context to CWIST: `deinit` runs exactly once,
  when the registration ends or when the registration call fails. Pass
  `null` to keep ownership.
* CWIST runs handlers on several worker threads at once, so a context must
  be safe to use from any thread.
* No Zig error crosses into C, and a panic aborts the process (Zig does not
  unwind).
* Strings passed to C are `[:0]const u8`. A string with a NUL byte before
  its end is refused with `error.InteriorNul` (lookups return null), because
  C would read a shorter string. Bodies and other binary data are slices and
  use the length-carrying C functions.
* Memory CWIST allocates is returned as an owning type (`SString`,
  `CwistString`, `Multipart`, ...) whose `deinit` frees it with CWIST's
  allocator. Strings returned by accessors are borrowed and NUL terminated
  (`[:0]const u8`), so they can be passed back to the API.
* A registration that takes no context (`routeSimple`, `useSimple`,
  `web.Mux.handle`, ...) uses the C form without a context pointer: the
  handler is a comptime function, so each registration gets its own C entry
  point and no state is kept in globals or tables. Those C forms return
  nothing, so a failed registration is not reported.
* Realtime callbacks (`websocketAsync`, `websocketAsyncWith`, GraphQL
  subscription resolvers, `livemsg` handlers, WebRTC callbacks) run on a
  CWIST reactor thread, not on the thread that registered them. Use
  `App.websocketAsyncWith` when you need open/close hooks or an owned
  context.
* graphql-ws connections can be mounted directly on an app route via
  `graphql.Subscriptions.route`, or driven manually on a `Reactor` from an
  upgraded socket via `graphql.Subscriptions.upgrade` and `attach`.
* A GraphQL resolver that returns an error resolves its field to `null`;
  CWIST's resolver interface cannot add an entry to `errors`.
* A gRPC handler that returns a Zig error answers with status INTERNAL and
  the error name as the message.
* `proxy` rules and settings are process-wide, as in C. `proxy.listen`
  serves like `cwist_app_listen` and forks workers when `CWIST_WORKERS` is
  above 1.
* HTTP/3 server settings on an app's QUIC context (datagram callbacks,
  timeouts, 0-RTT early data, server push) are configured via `App.http3()`
  returning an `Http3Context`; standalone QUIC contexts can also be created
  directly with `Http3Context.init` / `Http3Context.initEphemeral`.
* `listen` serves in the calling process on the reactor server, with no
  forked workers, and returns after a graceful shutdown (`cwist.shutdown()`,
  SIGTERM or SIGINT) with every handler thread joined.
