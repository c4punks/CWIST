# CWIST for D (experimental)

D bindings for CWIST. The binding ships with CWIST v4.5.1 and is
experimental: its API may still change between releases.

It has two layers:

- `cwist.c`: the complete C API. `source/cwist/c.c` includes every canonical
  CWIST header and the D compiler translates it with ImportC, so declarations,
  struct layouts and constants always come from the installed headers. Nothing
  is hand-written, so nothing can drift.
- `cwist`: an idiomatic layer (`public import`s `cwist.c`): an RAII `App`,
  handlers and middleware as delegates, `Request`/`Response` views built on
  the C accessor functions, WebSocket routes, error handlers, HTTPS, static
  files and the in-memory dispatcher.

## Requirements

- LDC 1.36+ or DMD 2.106+ (ImportC with the automatic C preprocessor). CI uses
  LDC 1.43.0 on Linux x86-64 and macOS arm64.
- CWIST 4.x installed with `make install`, found by `pkg-config` (set
  `PKG_CONFIG_PATH` to `<prefix>/lib/pkgconfig`). The package runs
  `tools/cwist-flags.sh` before building; it writes the preprocessor flags
  and the static link line from `pkg-config --static cwist` into
  `.dub/cwist/`.

```sh
make && make install PREFIX=$HOME/.local
export PKG_CONFIG_PATH=$HOME/.local/lib/pkgconfig
cd example/d-hello && dub run --compiler=ldc2
```

## Example

```d
import cwist;

void main()
{
    auto app = App.create();
    app.use((Request req, Response res, Next next) {
        res.header("X-Powered-By", "CWIST D");
        next();
    });
    app.get("/users/:id", (Request req, Response res) {
        res.send(200, "text/plain", "user " ~ req.pathParam("id"));
    });
    app.ws("/echo", (WebSocket ws) {
        Frame f;
        while (ws.receive(f))
            ws.sendText(f.text);
    });
    app.onError(404, (Request req, Response res, int status) {
        res.send(status, "text/plain", "nothing at " ~ req.path);
    });
    app.listen(8080);
}
```

## What the idiomatic layer covers

| Area | API |
|---|---|
| App and routes | `App.create`, `get`/`post`/`put`/`delete_`/`patch`, `route` (method, endpoint options, route name), `routeRaw` (plain C handlers, `_opt` and `_named` forms), `urlFor`, `dispatch` (raw bytes or request/response objects), `dispatchStream`, `StreamRequest`, `listen` (default, explicit workers/mode), `listenEnv`, `listenMultiport`/`portApp`, `shutdown()`, `shutdownReset`, `drainTimeout`, `applyProfile` |
| Request | `method`, `path`, `query`, `httpVersion`, `body`, `header`, `headers` (foreach), `queryParam`, `pathParam` |
| Response | `status`, `body`, `header`, `send` |
| Middleware | `use` with a delegate and `Next`, or with a C middleware. Factories in `cwist.middleware`: `requestIdMiddleware`, `accessLogMiddleware`, `rateLimitMiddleware`, `metricsMiddleware`, `corsMiddleware`, `jwtAuthMiddleware`, `compressMiddleware`/`useCompression`, `wafMiddleware`, `csrfMiddleware`, `sessionMiddleware`, `otelMiddleware`; `registerCompression`, `wafIsSafe`, `sanitizeHtml`, `csrfToken`, `otelTraceId` |
| Sessions and flash | `useSession`, `sessionName`, `sessionMaxAge`, `req.session` (`get`/`set`/`remove`/`invalidate`/`commit`), `startSession`, `flash`, `flashTake`, `flashPeek`, `flashTakeAllJson` |
| Error handlers | `onError(handler)`, `onError(status, handler)`, `onErrorRaw` |
| WebSocket (`cwist.websocket`) | blocking: `ws`, `wsRaw`, `wsAllowOrigins`, `wsDeflate`, `WebSocket.receive`/`send`/`sendText`/`sendBinary`/`sendFragments`/`sendSequenced`/`receiveSequenced`/`request`/`close`; non-blocking: `wsAsync` with `AsyncWebSocket` (`send`, `close`, `request`); stand-alone: `wsUpgradeResponse`, `OwnedWebSocket.upgrade` |
| Realtime (`cwist.realtime`) | `GraphqlSchema` (`addQuery`, `addMutation`, `execute`, `serve`), `GraphqlWs` (`addSubscription`, `upgradeResponse`, `upgrade`, `attach`), `graphqlPublish`, `parseSubscription`, `LiveMsg` with `LiveConfig`/`LivePeer`/`LiveReply`, `WebRtc` with `RtcConn`/`RtcConnRef`, `Reactor` (`run`, `stop`, `post`) |
| HTTP clients (`cwist.client`) | `HttpClient` (`get`, `post`, `request`, `followRedirects`, `timeout`, `fileRoot`, `caBundle`, `altSvc`, `altSvcDb`), `Http3Client` (`request`, `get`, `insecure`, `caBundle`, `timeout`, `connectTimeout`, `zeroRtt`, `retries`, `datagrams`, `datagramChannel`, `sendDatagram`, `recvDatagram`, `poll`, `datagramStats`) |
| Stand-alone TLS and HTTP/3 (`cwist.tls`) | `HttpsContext` (`create`, `reload`), `HttpsConnection` (`accept`, `receive`, `send`, `sendHead`, `serveHttp2`, `protocol`), `Http3Server` (`serve`, `stop`, `onDatagram`, timeouts, `reload`, `lastCloseError`), `Http3Peer.send`, `pushHttp2`, `pushHttp3`, `tlsStats` |
| gRPC (`cwist.grpc`) | server: `app.grpcUnary`, `grpcStream` with `GrpcStream`, `grpcUnregister`, `grpcHealth`, `grpcHealthStatus`, `grpcReflection`, `grpcMetadata`; clients: `GrpcClient` with `GrpcCall`, `GrpcChannel` with `GrpcChannelCall` (load balancing, retry policy, service config); framing: `grpcEncode`, `grpcDecode`, `GrpcDecoder`; protobuf: `PbWriter`, `PbReader` |
| Reverse proxy (`cwist.proxy`) | `proxyConfigure`, `proxyRoute`, `proxyPortForward`, `proxyTcpForward`, `proxyUdpForward`, `proxyListen`, `proxyReset` |
| Databases (`cwist.db`) | SQLite: `Db` (`open`, `openMemory`, `exec`, `query`, `queryStrict`, `insertHealed`, `serialize`), `DbPool` with `PooledDb` leases, `app.useDb`/`db`/`useDbPool`/`dbPool`/`useNukeDb`, NukeDB (`nukeInit`, `nukeSync`, `nukeSerialize`, `nukeDeserialize`, `nukeClose`), `migrateUp`/`migrateDown`/`migrateVersion`, sealed snapshots (`dbSeal`, `dbOpen`, `dbSyncServe`, `dbSyncPull`); servers: `Postgres`, `MySql`, `rdbmsProbePort`, `app.autoRdbms`; `Orm` (`insert`, `insertReturning`, `update`, `remove`, `select`, `selectOne`, `query`, `queryTyped` with `OrmResult`) |
| Redis (`cwist.redis`) | `Redis` (commands, binary-safe arguments, `reply` trees, `subscribe`), `RedisPool`, `app.useRedis`/`redisPool`, `redisRateLimitMiddleware` |
| NATS (`cwist.nats`) | `Nats` (`connect`, `subscribe`, `publish`, `dispatch`) |
| Jobs (`cwist.jobs`) | `Scheduler` (`submit`, `schedule`, `cancelPending`), `app.useScheduler`/`scheduler`, durable `JobQueue` over Redis or NATS with `Job` (`claim`, `ack`, `nack`, `deadCount`) |
| TLS and protocols | `useHttps`, `reloadTls`, `useHttp2`, `useHttps2`, `useHttp3`, `useHttps3`, `usePqc`, `tlsGroups`, `useEch` |
| Static files and assets | `staticDir` (with optional Cache-Control), `maxMemSpace`, `assetPrefix`, `assetAdd`, `assetAddFile`, `assetUrl` |
| Built-in endpoints | `enableHealthz`, `enableMetrics`, `enableOpenApi`, `openApiAnnotate`, `enableSwagger`, `configureBdr` |
| Testing | `TestClient` (`get`, `post`, `postJson`, `put`, `patch`, `delete_`, `request`, `postMultipart`, cookie jar) |
| Operations (`cwist.ops`) | `Config`, `Logger`, `logAsyncStart`/`Flush`/`Stop`, `registerHealthProbe`/`runHealthProbes`/`serveHealthz`, `Metrics`, `Bdr` |
| Router (`cwist.mux`) | `Router`, `MuxGroup`, `MuxRoute` (plain C handlers only) |
| HTTP messages (`cwist.http`) | `Request`: `queryParams`, `pathParams`, `cookies`/`cookie`, `multipart`, `clientIp`, `wantsFragment`, `fragmentTarget`, `defer`, `sseOpen`. `Response`: `removeHeader`, `setCookie`/`deleteCookie`, `sendFile`, `bodyPinned`/`bodyBorrowed`, `streamBegin`/`streamWrite`/`streamEnd`, `sseInit`/`sseEvent`/`sseComment`, `setHtml`/`setView`/`addOob`/`htmlRedirect`, `addSecurityHeaders`, `addHsts`, `altSvc`, `serialize`, `stringify`. `OwnedRequest.parse`, `OwnedResponse`, `QueryMap`, `Multipart`, `parseCookies`, `encodeCookie`/`decodeCookie`, `statusReason`, `methodName`, `parseMethod`, `formatHttpDate`/`parseHttpDate` |
| Deferred responses | `Request.defer` returns an `Async`: `respond`, `respondWith`, `abort`, `timeout`, `waitDispatched`, `forget` |
| Server-Sent Events | response mode on `Response`; stream mode with `SseStream` (`send`, `comment`, `close`) |
| JSON (`cwist.json`) | `JsonBuilder` |
| Memory and strings (`cwist.base`) | `Arena`, `SString`, `cwistAlloc`/`cwistDup`/`cwistFree`, `cz` (NUL-checked C strings) |

Areas without an idiomatic wrapper yet are listed, function by function, in
`api-unwrapped.txt`; they stay callable through the raw `cwist.c`
declarations. Each wrapper type exposes `ptr()` for calling the raw API.

## Ownership and threads

- `App` owns the C app and is not copyable. Each handler delegate is kept in a
  GC-rooted box passed to CWIST as the route's context; CWIST releases the
  root when the route is replaced or the app is destroyed, so captured state
  lives exactly as long as the route.
- `Request`, `Response` and `WebSocket` are borrowed views, valid during the
  call only. Slices they return point into C memory; `.idup` what must outlive
  the call.
- CWIST calls handlers on its own threads. Each trampoline registers the
  thread with the D runtime for the call (`thread_attachThis`) and removes it
  afterwards, so handlers may allocate from the GC.
- A `Throwable` escaping a handler or middleware is caught and answered with
  500; it never unwinds into C. An exception thrown inside a `foreach` over
  request headers or a `QueryMap` is held until the C walk has returned.
- Strings passed to C are checked: a `const(char)[]` with an interior NUL
  byte throws `CwistException` instead of being cut short.
- An `Async` holds its own reference to the C handle. The first of
  `respond`/`respondWith`/`abort` wins; later calls return false and do not
  touch C. An `SseStream` owns its socket until `close()`; later sends throw.
- `listen` runs one worker on the C1M reactor and returns after `shutdown()`
  (or SIGTERM/SIGINT). CWIST keeps server state per process: run one server
  at a time.

## Tests and API coverage

- `dub test`: unit tests through the in-memory dispatcher.
- `cd tests && dub run`: real-socket tests (HTTP/1.1 routes, middleware,
  error handlers, static files with ETag/304, WebSocket, HTTPS through curl).
  Building it also runs a compile-time check that every function in
  `docs/api/v4.0-api-baseline.txt` is declared in `cwist.c`, except those in
  `api-unbound.txt` (bare-metal port functions). The list may only shrink.
- `scripts/ci/check_binding_coverage.py d` runs the same check without a D
  compiler on every PR. It also checks the idiomatic layer: every declared
  function must be called by `source/cwist/*.d` or be listed in
  `api-unwrapped.txt` (reachable through `cwist.c` only). That list may only
  shrink too.
