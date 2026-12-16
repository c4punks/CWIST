# CWIST Zig bindings

Zig API for CWIST (issue #36), next to the Rust bindings in `bindings/rust/`.

* The C API is translated from the installed CWIST headers at build time
  (`b.addTranslateC`, see `src/cwist.h`) and available as `cwist.c`.
  `src/cwist.h` includes every canonical header (all of
  `include/cwist/<area>/`, plus `openapi.h` and `livemsg.h`; not the WASM,
  WASI or bare-metal port headers), so `cwist.c` has 903 of the 913
  functions in `docs/api/v4.0-api-baseline.txt`. `api-unbound.txt` lists the
  other 10 (lwIP port functions) with the reason.
* `src/cwist.zig` adds a Zig layer on top:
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

`zig build test` runs the in-memory tests in `src/cwist.zig` and the
real-socket tests in `src/socket_test.zig` (HTTP routes, error handlers,
static files with 304, WebSocket echo and the Origin policy, HTTPS through
`curl`). The HTTPS test needs `curl`.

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
called by `src/cwist.zig` (as `c.<name>`) or be listed in `api-unwrapped.txt`
(reachable through the raw `c` module only). That list may only shrink too.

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
| `App` | Server lifecycle, routes (`routeWith`, `RouteOptions`), middleware, error handlers, WebSocket routes, static files, HTTPS/HTTP2/HTTP3 setup |
| `WebSocket`, `Message` | Blocking WebSocket connection and received messages |
| `shutdown` | Graceful shutdown from any thread |

## Raw-only (not yet wrapped)

Every other baseline function is reachable through `cwist.c` without a Zig
wrapper: for example SQLite and the ORM (`cwist/core/db/`), sessions, cookies,
CSRF, multipart and SSE (`cwist/net/http/`), gRPC and protobuf
(`cwist/net/grpc/`), Redis and NATS (`cwist/net/redis/`, `cwist/net/nats/`),
the HTTP and test clients, templates, metrics, logging and configuration,
the scheduler, SipHash and the arena. Include paths are those of
`include/cwist/` in the repository; `src/cwist.h` lists them. WebTransport is
declared but has no wrapper and none is planned.

## Raw access

Use `cwist.c` to call any CWIST function directly from Zig:

```zig
const cwist = @import("cwist");

fn handler(ctx: void, req: cwist.Request, res: cwist.Response) void {
    _ = ctx;
    _ = req;

    // Raw C call for a feature without a Zig wrapper.
    const log = cwist.c.cwist_logger_create("myapp");
    cwist.c.cwist_logger_info(log, "request received");
    cwist.c.cwist_logger_destroy(log);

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
* `middleware.jwtAuth(secret)` copies the secret into memory that lives for
  the rest of the process, because CWIST keeps the pointer.
* CWIST runs handlers on several worker threads at once, so a context must
  be safe to use from any thread.
* No Zig error crosses into C, and a panic aborts the process (Zig does not
  unwind).
* `listen` serves in the calling process on the reactor server, with no
  forked workers, and returns after a graceful shutdown (`cwist.shutdown()`,
  SIGTERM or SIGINT) with every handler thread joined.
