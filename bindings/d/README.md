# CWIST for D

D bindings for CWIST. The binding ships with CWIST and is supported alongside
the Rust and Zig bindings (809/974 reachable baseline C functions wrapped in
the idiomatic layer; 165 raw-only internals/twins documented in
`api-unwrapped.txt`; 10 bare-metal lwIP symbols in `api-unbound.txt`).

It has two layers:

- `cwist.c`: the complete C API. `source/cwist/c.c` includes every canonical
  CWIST header and the D compiler translates it with ImportC, so declarations,
  struct layouts and constants always come from the installed headers. Nothing
  is hand-written, so nothing can drift.
- `cwist`: an idiomatic layer (`public import`s `cwist.c`) over the parts of
  the C API an application calls: an RAII `App`, handlers and middleware as
  delegates, `Request`/`Response` views built on the C accessor functions,
  WebSocket, GraphQL, LiveMsg, gRPC, HTTP clients, TLS and HTTP/3, the
  reverse proxy, databases and the ORM, Redis, NATS, jobs, HTML and
  templates, validation, JWT and the sequenced-payload helpers. `import
  cwist;` brings in all of it; each area is also its own module
  (`cwist.app`, `cwist.http`, `cwist.db`, ...).

## Requirements

- LDC 1.36+ or DMD 2.106+ (ImportC with the automatic C preprocessor). CI uses
  LDC 1.43.0 on Linux x86-64 and macOS arm64.
- CWIST 4.7.0 or newer installed with `make install`, found by `pkg-config`
  (set `PKG_CONFIG_PATH` to `<prefix>/lib/pkgconfig`). The package runs
  `tools/cwist-flags.sh` before building; it writes the preprocessor flags
  and the static link line from `pkg-config --static cwist` into
  `.dub/cwist/`, and stops with a message when the installed headers are
  older than 4.7.0.

```sh
make && make install PREFIX=$HOME/.local
export PKG_CONFIG_PATH=$HOME/.local/lib/pkgconfig
cd example/d-hello && dub run --compiler=ldc2
```

### Installing via DUB (`code.dlang.org`)

Once CWIST is installed (`make install` or Homebrew/package manager) and
discoverable by `pkg-config`, add the `cwist` package to any DUB project:

```sh
dub add cwist
```

Or declare it in `dub.json`:

```json
{
  "dependencies": {
    "cwist": "~>4.8.0"
  }
}
```

Or in `dub.sdl`:

```sdl
dependency "cwist" version="~>4.8.0"
```

Then build with LDC (or DMD 2.106+):

```sh
dub build --compiler=ldc2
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
| App and routes | `App.create`, `get`/`post`/`put`/`delete_`/`patch`, `route` (method, endpoint options, route name), `routeRaw` (plain C handlers, `_opt` and `_named` forms), `urlFor`, `dispatch` (raw bytes or request/response objects), `dispatchStream`, `StreamRequest`, `listen` (default, explicit workers/mode), `listenEnv`, `listenMultiport`/`portApp`, `shutdown()`, `shutdownReset`, `drainTimeout`, `applyProfile`; `requestApp(req)`, `StreamRequest.close` |
| Request | `method`, `path`, `query`, `httpVersion`, `body`, `header`, `headers` (foreach), `queryParam`, `queryParamAll`, `pathParam` |
| Response | `status`, `body`, `header`, `send`, `setCookie`, `setCookieEx`, `deleteCookie` |
| Middleware | `use` with a delegate and `Next`, or with a C middleware. Factories in `cwist.middleware`: `requestIdMiddleware`, `accessLogMiddleware`, `rateLimitMiddleware`, `metricsMiddleware`, `corsMiddleware` (including `CorsConfig`), `jwtAuthMiddleware`, `compressMiddleware`/`useCompression`, `wafMiddleware`, `csrfMiddleware`, `sessionMiddleware`, `otelMiddleware`; `registerCompression`, `wafIsSafe`, `wafAddRule`, `wafSetAuditMode`, `sanitizeHtml`, `csrfToken`, `csrfRotateToken`, `otelTraceId`, `otelSetHeader` |
| Sessions and flash | `useSession`, `sessionName`, `sessionMaxAge`, `req.session` (`get`/`set`/`remove`/`invalidate`/`commit`), `startSession`, `flash`, `flashTake`, `flashPeek`, `flashTakeAllJson`, `detachSession` with `OwnedSession` |
| Error handlers | `onError(handler)`, `onError(status, handler)`, `onErrorRaw` |
| WebSocket (`cwist.websocket`) | blocking: `ws`, `wsRaw`, `wsAllowOrigins`, `wsDeflate`, `WebSocket.receive`/`send`/`sendText`/`sendBinary`/`sendFragments`/`sendSequenced`/`receiveSequenced`/`request`/`close`; non-blocking: `wsAsync` with `AsyncWebSocket` (`send`, `close`, `request`); stand-alone: `wsUpgradeResponse`, `OwnedWebSocket.upgrade` |
| Realtime (`cwist.realtime`) | `GraphqlSchema` (`addQuery`, `addMutation`, `execute`, `serve`), `GraphqlWs` (`addSubscription`, `onAuth`, `upgradeResponse`, `upgrade`, `attach`), `graphqlPublish`, `parseSubscription`, `LiveMsg` with `LiveConfig`/`LivePeer`/`LiveReply`, `WebRtc` with `RtcConn`/`RtcConnRef`, `Reactor` (`run`, `stop`, `post`); `app.graphqlWs` (graphql-ws as an app route), `Reactor.ignoreGlobalShutdown` |
| HTTP clients (`cwist.client`) | `HttpClient` (`get`, `post`, `request`, `followRedirects`, `timeout`, `connectTimeout`, `proxy`, `clientCert`, `fileRoot`, `caBundle`, `altSvc`, `altSvcDb`), `Http3Client` (`request`, `get`, `insecure`, `caBundle`, `timeout`, `connectTimeout`, `zeroRtt`, `retries`, `datagrams`, `datagramChannel`, `sendDatagram`, `recvDatagram`, `poll`, `datagramStats`) |
| Stand-alone TLS and HTTP/3 (`cwist.tls`) | `HttpsContext` (`create`, `reload`), `HttpsConnection` (`accept`, `receive`, `send`, `sendHead`, `serveHttp2`, `protocol`), `Http3Server` (`serve`, `stop`, `onDatagram`, timeouts, `reload`, `lastCloseError`), `Http3Peer.send`, `pushHttp2`, `pushHttp3`, `tlsStats`; on an `App`: `http3Datagrams`, `http3OnDatagram`, `http3Push`, `http3EarlyData`, `http3EarlyDataGuard`, the `http3...Timeout` setters, `http3LastCloseError`; in a handler: `http3Peer(req)`, `pushHttp3` |
| gRPC (`cwist.grpc`) | server: `app.grpcUnary`, `grpcStream` with `GrpcStream`, `grpcUnregister`, `grpcHealth`, `grpcHealthStatus`, `grpcReflection`, `grpcMetadata`; clients: `GrpcClient` with `GrpcCall`, `GrpcChannel` with `GrpcChannelCall` (load balancing, retry policy, service config); framing: `grpcEncode`, `grpcDecode`, `GrpcDecoder`; protobuf: `PbWriter`, `PbReader` |
| Reverse proxy (`cwist.proxy`) | `proxyConfigure`, `proxyRoute`, `proxyPortForward`, `proxyTcpForward`, `proxyUdpForward`, `proxyListen`, `proxyReset` |
| Databases (`cwist.db`) | SQLite: `Db` (`open`, `openMemory`, `exec`, `execParams`, `query`, `queryParams`, `queryStrict`, `insertHealed`, `serialize`), `DbPool` (`exec`, `execParams`, `query`, `queryParams`, `acquire`/`tryAcquire`) with `PooledDb` leases, `app.useDb`/`db`/`useDbPool`/`dbPool`/`useNukeDb`, NukeDB (`nukeInit`, `nukeSync`, `nukeSerialize`, `nukeDeserialize`, `nukeClose`), `migrateUp`/`migrateDown`/`migrateVersion`, sealed snapshots (`dbSeal`, `dbOpen`, `dbSyncServe`, `dbSyncPull`); servers: `Postgres` (`ping`, `timeout`), `PostgresPool`/`PooledPostgres`, `MySql` (`ping`), `MySqlPool`/`PooledMySql`, `rdbmsProbePort`, `app.autoRdbms`; `Orm` (`insert`, `insertReturning`, `update`, `remove`, `select`, `selectOne`, `query`, `queryTyped` with `OrmResult`); `requestDb(req)` |
| Redis (`cwist.redis`) | `Redis` (commands, binary-safe arguments, `reply` trees, `subscribe`, `psubscribe`), `RedisPool` (`setAuth`, `setDb`), `app.useRedis`/`redisPool`, `redisRateLimitMiddleware` |
| NATS (`cwist.nats`) | `Nats` (`connect`, `subscribe`, `unsubscribe`, `publish`, `publishBytes`, `flush`, `dispatch`) |
| Jobs (`cwist.jobs`) | `Scheduler` (`submit`, `schedule`, `cancelPending`), `app.useScheduler`/`scheduler`, durable `JobQueue` over Redis or NATS with `Job` (`enqueue`, `enqueueDelayed`, `claim`, `extendLease`, `ack`, `nack`, `deadCount`, `replayDead`) |
| HTML (`cwist.html`) | `Element` (`create`, `attr`, `id`, `addClass`, `text`, `add`, `render`), `Component` (`create` with a render delegate, `instantiate`), `Response.setHtml`/`setView`/`addOob` taking elements and a layout component, colours (`hexToRgb`, `rgbToHex`, `rgbToHsl`, `hslToRgb`), `cssConfig`, `cssVariables`, `cssUtilityClasses`, `cssStylesheet`, `cssMinify`, `cssBundle`, `CssScope`, `renderTemplate`, `renderTemplateFile` (`TemplateException` carries the diagnostic) |
| Validation (`cwist.validate`) | `req.bindJson`/`bindForm`/`bindQuery`/`bindJsonOr400`/`bindQueryOr400` into a D struct with `@Required`, `@MinLen`, `@MaxLen`, `@Min`, `@Max`, `@Pattern`, `@Email`, `@Check!pred`, `@Key`; `Schema` with `zodValidate`/`zodParse`; `jsonHeal` with `HealOptions`, `schemaAlign` |
| JWT (`cwist.jwt`) | `jwtSign`/`jwtVerify` (HS256, leeway), `jwtSignEs256`/`jwtVerifyEs256` (with leeway), `jwtSignEd25519`/`jwtVerifyEd25519` (with leeway), `jwtSignRs256`/`jwtVerifyRs256`, `JwtClaims` (`get`, `json`, `checkClaims`), `jwtClaims(req)` behind `jwtAuthMiddleware`, `jwtSplit`/`jwtJoin`/`jwtSignChunks`/`jwtVerifyChunks` |
| Sequenced payloads (`cwist.seq`) | `seqSplit`, `seqParse`, `seqHeader`, `SeqAssembler` (`feed`, `missing`, `data`), `SeqAuth` (`wrap`, `unwrap`, `markComplete`), `seqAuthRandom` |
| Utilities (`cwist.util`) | `sipHash24`, `hashSeed`, `coreLog`/`coreLogLevel`/`coreLogInit`, `availableRam`, `ramCritical`, `fullGc`/`fullGcEnabled`/`fullGcLocked`, `gcScopeFlush`, `gcPipelineTick` |
| TLS and protocols | `useHttps`, `reloadTls`, `useHttp2`, `useHttps2`, `useHttp3`, `useHttps3`, `usePqc`, `tlsGroups`, `useEch` (fails unless the TLS library has ECH) |
| Static files and assets | `staticDir` (with optional Cache-Control), `maxMemSpace`, `assetPrefix`, `assetAdd`, `assetAddFile`, `assetUrl` |
| Built-in endpoints | `enableHealthz`, `enableMetrics`, `enableOpenApi`, `openApiAnnotate`, `enableSwagger`, `configureBdr` |
| Testing | `TestClient` (`get`, `post`, `postJson`, `put`, `patch`, `delete_`, `request`, `postMultipart`, cookie jar) |
| Operations (`cwist.ops`) | `Config`, `Logger`, `logAsyncStart`/`Flush`/`Stop`, `registerHealthProbe`/`addHealthProbe`/`checkHealthKind`/`runHealthProbes`/`serveHealthz`, `Metrics`, `Bdr` |
| Router (`cwist.mux`) | `Router`, `MuxGroup`, `MuxRoute`; handlers as delegates or plain C functions |
| HTTP messages (`cwist.http`) | `Request`: `queryParams`, `queryParamAll`, `pathParams`, `cookies`/`cookie`, `multipart`, `clientIp`, `wantsFragment`, `fragmentTarget`, `defer`, `sseOpen`. `Response`: `removeHeader`, `setCookie`/`setCookieEx`/`deleteCookie`, `sendFile`, `bodyPinned`/`bodyBorrowed`, `streamBegin`/`streamWrite`/`streamEnd`, `sseInit`/`sseEvent`/`sseComment`, `setHtml`/`setView`/`addOob`/`htmlRedirect`, `addSecurityHeaders`, `addHsts`, `altSvc`, `serialize`, `stringify`. `OwnedRequest.parse`, `OwnedResponse`, `QueryMap` (`getAll`), `Multipart`, `parseCookies`, `encodeCookie`/`decodeCookie`, `statusReason`, `methodName`, `parseMethod`, `formatHttpDate`/`parseHttpDate` |
| Deferred responses | `Request.defer` returns an `Async`: `respond`, `respondWith`, `abort`, `timeout`, `waitDispatched`, `forget` |
| Server-Sent Events | response mode on `Response`; stream mode with `SseStream` (`send`, `comment`, `close`) |
| JSON (`cwist.json`) | `JsonBuilder` (`add` for string/int/long/ulong/double/bool, `addNull`, `addRaw`) |
| Memory and strings (`cwist.base`) | `Arena`, `SString`, `cwistAlloc`/`cwistDup`/`cwistFree`, `cz` (NUL-checked C strings) |

Each wrapper type exposes `ptr()` (or `handle`) for calling the raw API.

### What stays raw only

`api-unwrapped.txt` lists, function by function and with the reason, what
the idiomatic layer does not call. Everything in it is still callable
through `cwist.c`. The groups:

- allocator and GC internals (`alloc.h`, `gc.h`, `intercept.h`);
- reactor, handler pool, io queue and io_uring primitives, `writer_fast`;
- HTTP/2 and QUIC flow-control internals and the per-connection entry points
  of the server loops;
- socket-level helpers (raw fd request and response I/O, accept loops);
- WebTransport, which is not bound;
- NUL-terminated or unchecked twins of a function the wrapper calls in its
  length-carrying or checked form.

`api-unbound.txt` lists the bare-metal (lwIP) port functions, which are not
declared at all.

### Remaining limits of the C API

- GraphQL resolvers, subscriptions and auth callbacks, WebRTC handlers and
  HTTP/3 datagram callbacks have a context pointer but no destroy hook.
  Their delegates are kept until the owning wrapper value (`GraphqlSchema`,
  `GraphqlWs`, `WebRtc`, `Http3Server`) or `App` is destroyed, also when a
  registration is replaced.
- A health probe's result name and message are read by C after the probe
  returned. The wrapper keeps one copy of each distinct text for the life of
  the process (at most 256); probes registered via `registerHealthProbe`
  release their delegate when unregistered or replaced, while kind-filtered
  probes registered via `addHealthProbe` stay rooted for the life of the
  process because `cwist_healthz_add_probe_ex` has no destroy hook.
- `req.session` reads the `session` field of the request struct: there is
  no accessor function for it.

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
- Owning values (`Db`, `DbPool`, `Postgres`, `PostgresPool`, `PooledPostgres`,
  `MySql`, `MySqlPool`, `PooledMySql`, `Orm`, `Redis`, `RedisPool`, `Nats`,
  `Scheduler`, `JobQueue`, `HttpClient`, `Http3Client`, `GrpcClient`,
  `GrpcChannel`, `HttpsContext`, `Element`, `Component`, `CssScope`,
  `JwtClaims`, `SeqAssembler`, `SeqAuth`, ...) are not copyable (`@disable this(this)`),
  free their C object in the destructor and have an idempotent `close()` (or
  `release()` for pool leases). A call after `close()` throws `CwistException`.
  Memory CWIST allocated is released with the function C documents for it
  (`cwist_free`, `free`, `sqlite3_free`, `cJSON_Delete`); results are copied
  into GC memory first.
- Hand-over is explicit: `Element.add`, `Response.setHtml`/`setView`/`addOob`
  and `Component.instantiate` consume the elements they are given, and the
  value is null afterwards.
- Thread safety is stated on each type. In short: the pools (`DbPool`,
  `RedisPool`), `Scheduler`, `Schema` and the free functions are safe to
  share; a single connection or builder value (`Db`, `Orm`, `Redis`, `Nats`,
  `HttpClient`, `Element`, `SeqAssembler`, ...) belongs to one thread at a
  time.
- A delegate that throws inside a C callback never unwinds into C: a handler
  answers 500, a GraphQL resolver resolves to null, a gRPC handler reports
  INTERNAL, a component fails to render, a validation predicate rejects, a
  pub/sub or NATS message is dropped, a job is counted as failed.
- A stand-alone `HttpsConnection` or `Http3Server` user must ignore SIGPIPE
  itself; `App.listen` does that for its own sockets.
- Delegates registered with a C release hook (routes, middleware, error
  handlers, `wsAsync`, gRPC methods, `Router` routes, health probes) are
  released by C when the registration ends: replaced, unregistered, or its
  owner destroyed.

## Tests and API coverage

- `dub test`: unit tests of every module (in-memory dispatcher, SQLite,
  ORM over a socket pair, templates, validation, JWT, ...).
- `cd tests && dub run`: real-socket tests on ephemeral loopback ports. The
  binding's own clients talk to its own servers where both exist: HTTP/1.1,
  HTTPS and HTTP/2 (through curl), HTTP/3 with datagrams, WebSocket in both
  modes, SSE, GraphQL over WebSocket, LiveMsg, gRPC unary and streaming, the
  reverse proxy, the database snapshot transfer, HTML responses, request
  binding and JWT.
- Redis, NATS, PostgreSQL and MySQL cases run only when a server is named:
  `CWIST_REDIS_HOST` (and `CWIST_REDIS_PORT`), `CWIST_NATS_URL`,
  `CWIST_PG_CONNINFO`, `CWIST_MYSQL_CONNINFO`. Without one, only their
  failure paths run and the test prints `skip:`.
- Building the socket tests also runs a compile-time check that every
  function in `docs/api/v4.0-api-baseline.txt` is declared in `cwist.c`,
  except those in `api-unbound.txt`. The list may only shrink.
- `scripts/ci/check_binding_coverage.py d` runs the same check without a D
  compiler on every PR. It also checks the idiomatic layer: every declared
  function must be called by `source/cwist/*.d` or be listed in
  `api-unwrapped.txt` (reachable through `cwist.c` only). That list may only
  shrink too.
