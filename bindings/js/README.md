# CWIST for JavaScript

JavaScript bindings for CWIST, built on Node-API. HTTP parsing, routing and
socket I/O run in C on CWIST's threads; handlers are ordinary JavaScript
functions and run on the JavaScript thread. The binding covers 802 wrapped
CWIST C APIs organized across the core server, data, security, realtime,
HTTP/3, utility, and low-level server modules. Internal C allocator, garbage
collector, epoch-based reclamation (EBR), and low-level engine-loop symbols are
intentionally kept private to CWIST.

```js
const { createApp } = require('cwist');

const app = createApp();
app.use((req, res, next) => {
  res.set('X-Powered-By', 'CWIST');
  next();
});
app.get('/', (req, res) => res.send('Hello, World!'));
app.get('/users/:id', async (req, res) => {
  const user = await findUser(req.params.id);
  if (!user) return res.status(404).json({ error: 'no such user' });
  res.json(user);
});
app.post('/echo', (req, res) => res.json(req.json()));

app.listen(8080).then((port) => console.log(`listening on port ${port}`));
```

## Requirements

- Node.js 22 or newer on Linux or macOS, and what `node-gyp` needs to build
  an addon (Python 3, make, a C compiler).
- CWIST 4 from the same checkout or newer, installed with `make install` and
  found by `pkg-config`. Its bundled libraries must be position-independent,
  which they are when the Makefile sets `CMAKE_POSITION_INDEPENDENT_CODE`.
  Otherwise the linker stops with "recompile with -fPIC".

```sh
make && make install PREFIX=$HOME/.local
export PKG_CONFIG_PATH=$HOME/.local/lib/pkgconfig
cd bindings/js && npm install && npm test
```

## API

`index.d.ts` has the types.

| Object | Members |
|---|---|
| `App` (`createApp()`) | `get`, `post`, `put`, `delete`, `patch`, `route(method, path, handler)`, `use(middleware)`, `onError(handler)`, `onStatus(status, handler)`, `static(prefix, directory, options)`, `health()`, `rateLimit(requestsPerMinute)`, `useHttps(certificate, key, options)`, `reloadTls(certificate, key)`, `useHttp2()`, `listen(port, options)`, `close()`, `closed` |
| `Request` | `method`, `path`, `httpVersion`, `params`, `query` (`URLSearchParams`), `headers`, `get(name)`, `cookies`, `body` (`Buffer`), `text()`, `json()` |
| `Response` | `status(code)`, `set(name, value)`, `append(name, value)`, `get(name)`, `cookie(name, value, options)`, `clearCookie(name, options)`, `send(body)`, `json(value)`, `sent`, `statusCode` |

### Additional Modules (802 Wrapped APIs)

All exports are typed in `index.d.ts`.

| Module | Exports |
|---|---|
| Data & messaging (`lib/db.js`, `lib/messaging.js`) | `Db`, `DbPool`, `Postgres`, `MySql`, `migrate`, `nukeDb`, `cryptSeal`, `cryptOpen`, `Redis`, `RedisPool`, `Nats`, `JobQueue` |
| Security, client & platform (`lib/security.js`, `lib/client.js`, `lib/platform.js`) | `jwt`, `waf`, `csrf`, `session`, `crypto`, `seqAuth`, `HttpClient`, `multipart`, `query`, `proxy`, `metrics`, `config`, `logger`, `sysInfo`, `color`, `graphql`, `protobuf`, `template`, `Schema`, `SchemaError`, `health` |
| Realtime (`lib/realtime.js`) | `WS_OPCODE`, `websocketUpgradeResponse`, `WebSocketConnection`, `SseResponse`, `GraphqlEventSource`, `graphqlParseSubscription`, `graphqlPublish`, `graphqlServe`, `graphqlWsUpgradeResponse`, `graphqlWsUpgrade`, `GraphqlWsEndpoint`, `GRPC_STATUS`, `GRPC_LB_POLICY`, `GRPC_CHANNEL_STATE`, `grpcEncodeMessage`, `grpcDecodeMessage`, `grpcDecodeNextMessage`, `grpcParseTimeout`, `grpcMetadataGet`, `grpcMetadataGetBinary`, `grpcBuildResponse`, `grpcBuildError`, `GrpcDecoder`, `GrpcCall`, `GrpcClient`, `GrpcChannelCall`, `GrpcChannel`, `PB_WIRE_TYPE`, `ProtoWriter`, `ProtoReader`, `WEBRTC_DATA_TYPE`, `WebRtcConnection`, `WebRtcContext`, `LIVEMSG_TRANSPORT`, `LIVEMSG_CODEC`, `LiveMsg` |
| HTTP/3, WebTransport & pools (`lib/http3.js`) | `Http3Client`, `WebTransportClientSession`, `WebTransportClientStream`, `PgPool`, `PgPooledConn`, `MySqlPool`, `MySqlPooledConn`, `RedisPubClient`, `RedisPubPool`, `RedisSubscriber`, `NatsSubClient`, `MultipartStream`, `MemoryDb`, `cryptOpenLegacy`, `transferSqliteToSocket`, `dbSync`, `rdbms` |
| Core utilities (`lib/core_extra.js`) | `sstring`, `jsonExtra`, `html`, `css`, `cookieExtra`, `queryMap`, `scheduler`, `testClient`, `bdr`, `compress`, `arena`, `orm`, `otel`, `zod`, `templateExtra`, `jwtExtra`, `nukeExtra`, `log`, `shutdownExtra`, `runtime`, `flash`, `seq` |
| Server extras (`lib/server_extra.js`) | `httpExtra`, `httpsExtra`, `http2FlowControl`, `http3Extra`, `healthzExtra`, `metricsExtra`, `mux`, `middleware`, `reactor`, `ioQueue`, `connRegistry`, `streamReq`, `sockets`, `appExtra`, `multiport` |

Internal C allocator (`cwist_malloc`/`cwist_realloc`/`cwist_alloc`/`cwist_calloc`),
garbage collector (`cwist_gc_*`), epoch-based reclamation (`cwist_ebr_*`), and
low-level C server/engine-loop symbols are intentionally kept private to CWIST
rather than exposed directly to JavaScript.

- A handler may answer at once, after an `await`, or from a callback. When it
  throws or its promise rejects, the client gets 500 and the error is written
  to stderr. `onError` replaces that answer.
- Middleware runs in JavaScript, for requests that reach a JavaScript handler.
  Static files, and a 404 or 405 without an `onStatus` handler, are answered by
  CWIST and skip it.
- A handler that never answers leaves its request open. When the garbage
  collector frees the `Response`, CWIST answers 500.
- `res.cookie` percent-encodes the value and `req.cookies` decodes it. CWIST
  checks the options: `sameSite: 'None'`, `partitioned` and a `__Host-` name need
  `secure`, and a `__Host-` name also needs the path `/` and no `domain`.
- `res.clearCookie` needs the `path`, `domain` and `partitioned` the cookie was
  set with.
- CWIST writes `Content-Length`, `Transfer-Encoding` and `Connection` itself,
  so `set` refuses them.

## HTTPS and HTTP/2

```js
app.useHttps('/etc/ssl/site/fullchain.pem', '/etc/ssl/site/key.pem', { http2: true });
app.listen(443);

// After the certificate was renewed:
app.reloadTls('/etc/ssl/site/fullchain.pem', '/etc/ssl/site/key.pem');
```

- `useHttps` takes the paths of PEM files. The server then speaks HTTPS only.
  With `http2: true` a client can choose HTTP/2 during the TLS handshake;
  `req.httpVersion` tells which one it chose.
- `reloadTls` works while the server runs. Open connections keep the old
  certificate, new ones get the new one. If the files cannot be used, it throws
  and the old certificate stays.
- `useHttp2` is for HTTP/2 without TLS (h2c), for example behind a proxy.
  HTTP/1.1 clients still work on the same port. It cannot be combined with
  `useHttps`.
- Responses on HTTP/1.1 over TLS are written by up to 256 threads, one for each
  response that is being written. A client that does not read holds one of them
  until CWIST's write timeout.

## JSON Web Tokens

```js
const { jwt } = require('cwist');

const token = jwt.sign({ sub: user.id }, secret, { expiresIn: 3600 });
const claims = jwt.verify(token, secret); // null when the token is not valid
```

- HS256 takes a secret. ES256, RS256 and EdDSA take PEM keys: the private one to
  sign, the public one to verify.
- `verify` accepts only the algorithm it is called with, HS256 by default. It also
  checks `exp` and `nbf`, and `issuer`, `audience` and `subject` when they are given.
- `sign` needs either `expiresIn` or an `exp` claim. `expiresIn: null` makes a token that
  never expires.

## Templates

```js
const { template } = require('cwist');

app.get('/users/:id', async (req, res) => {
  const html = template.renderFile('views/user.html', { user: await findUser(req.params.id) });
  res.set('Content-Type', 'text/html; charset=utf-8').send(html);
});
```

- The language is the one of `cwist/core/template/template.h`: `{{ user.name }}`,
  filters such as `{{ name | upper }}`, `{% if %}`, `{% for %}`, `{% include %}`
  and `{% extends %}`. Values are HTML-escaped unless they pass the `safe` filter.
- With `includeRoot`, an include that leads outside that directory throws.
- An error has the members `code` (such as `UNCLOSED_TAG`), `offset` and `file`.
- Rendering runs on the JavaScript thread, and `renderFile` reads the files there.

## Validation

```js
const { Schema, SchemaError } = require('cwist');

const user = new Schema({
  name: 'string',
  age: { type: 'int', required: false, aliases: ['years'] },
});
app.post('/users', (req, res) => {
  const data = user.parse(req.body); // Throws a SchemaError.
  res.status(201).json(data);
});
app.onError((error, req, res) => {
  if (error instanceof SchemaError) return res.status(400).json(error.errors);
  console.error(error);
  res.send('Internal Server Error');
});
```

- The types are `string`, `int`, `float`, `bool`, `object` and `array`. A schema
  covers the top level of an object. Fields it does not name are allowed, and a
  name that occurs twice in the JSON text is an error.
- `check(value)` returns the errors of a JavaScript value.
- `heal(text)` repairs JSON that was written by hand or by a program that makes
  mistakes, and returns what it changed in `log`. Use `parse` for requests.

## Health checks and rate limits

```js
const { createApp, health } = require('cwist');

const app = createApp().health().rateLimit(600);
health.set('database', 'ok'); // Or 'degraded' or 'fail'; change it at any time.
```

- `app.health()` adds `GET /healthz` and `GET /ready`, which answer 200 when every
  status is `ok` and 503 otherwise, and `GET /live`, which always answers 200.
- CWIST serves these routes without calling JavaScript. They report the last
  status that was set, so a blocked event loop does not show in them.
- `app.rateLimit(n)` gives each client address `n` requests, which refill at `n`
  per minute. Above that CWIST answers 429 with `Retry-After`. Every request
  counts, also those for files and health checks.
- The `X-RateLimit-*` headers are on the answers CWIST writes itself, not on those
  of JavaScript handlers.

## Server behaviour

- One server per process: CWIST keeps the listening socket and the shutdown
  flag per process. A second `listen` rejects until the first server stopped.
  The server runs in one process; it does not fork workers.
- The server listens on all interfaces.
- While it runs, SIGTERM and SIGINT stop it like `close()`. Listeners that the
  application adds with `process.on` for these signals are called too.
  `app.closed` resolves when the server has stopped. With
  `listen(port, { signals: false })` both signals are left to the application,
  which can call `close()` itself.
- A server in a worker thread leaves both signals to the main thread, the only one
  that gets them from Node. Add a listener there that tells the worker to call
  `close()`; without one, the signal ends the process.
- `close()` waits for open requests, at most `drainTimeout` seconds, an option
  of `listen`. The default is `CWIST_DRAIN_TIMEOUT`, or 5. The connections of
  requests without an answer are closed then, and later answers are dropped.
- An idle keep-alive connection can delay `close()` by up to twice
  `drainTimeout`, because CWIST closes those in a periodic sweep.
- With HTTPS, a response on HTTP/1.1 that is ready after the stop began is sent
  once CWIST's own drain is over, and `close()` waits for it, at most
  `drainTimeout` more. CWIST cuts off a response that is only partly written
  when the stop begins.
- At most 65536 requests, with at most 256 MiB of bodies, wait for the
  JavaScript thread; more are answered with 503.
