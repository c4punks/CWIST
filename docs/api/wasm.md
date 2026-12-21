# CWIST on WebAssembly (WASI Component Pipeline)

> [!NOTE]
> The legacy Emscripten browser bundle has been retired and replaced by the
> WASI component pipeline (issue #203). See
> [wasm-component.md](wasm-component.md) for the WIT contract, WASI 0.2/0.3
> details, and browser/Node transpilation internals, and
> [wasi.md](wasi.md) for standalone WASI socket servers.

CWIST compiles to WebAssembly via `wasi-sdk` as a WASI component (`wit/cwist.wit`,
`world cwist-guest` / `world cwist-guest-stream`) and is driven from JS via
`jco` transpilation and the `cwist-wasm` adapter (`wasm/npm/`): an HTTP/1.1
request goes in as bytes, the router + middleware + handlers run inside the
WASM guest, and the serialized HTTP response comes back to the host.

This page documents what is in scope, how to build and test it, and the
in-memory dispatch, database, session, and streaming APIs. See
`tests/wasm_component_guest.c` for a complete minimal guest and
`example/wasm-service-worker/` for a full app running behind a Service Worker
host as `app.component.wasm`.

## Building

Requires `wasi-sdk` (`WASI_SDK`), `wit-bindgen`, `wasm-tools`, `wasmtime`, and
`node`/`npm` (for `jco` transpilation and the adapter tests).

```sh
make component-guest     # builds .component-build/<target>/guest.component.wasm
make component-smoke     # transpiles with jco and runs tests/wasm_component_test.js
make wasm-dist           # runs component-smoke and packs dist/cwist-wasm-<version>.tgz
make wasm-sw-example     # builds example/wasm-service-worker/build/app.component.wasm + site/
make wasm-sw-smoke       # runs example/wasm-service-worker/smoke.js under node
```

The WASI component build is separate from the native library and is **not**
part of `make test` or `make all`. For WASI 0.3 (`wasm32-wasip3`) guests and
streaming SSE over `cwist-guest-stream`, see `make component-smoke-p3` and
`make component-stream-smoke-p3` in [wasm-component.md](wasm-component.md).

## What is in the WASM build

Socket-independent subsystems only:

- App dispatch: router (`mux`), middleware pipeline, config, logger,
  in-memory request dispatch (`app.c`)
- HTTP/1.1 parser and serializer, query strings, cookies, sessions
- `sstring`, arena and allocator, siphash
- JSON (`json_builder`, `json_heal`, cJSON)
- Validation (`zod`, `validation/bind`)
- Templates and HTML (`template`, `html/builder`, `html/component`,
  `html/css_composer`), page/fragment responses (`net/http/html_response`)
  and content-hashed in-memory assets (`sys/app/assets`); see
  [html.md](html.md#rendering-the-same-views-in-wasm)
- `cwist_db` (SQLite) including `cwist_db_open_memory()` and
  `cwist_db_serialize()` for blob-shaped databases

Deliberately excluded: native sockets and the accept loop, TLS/BoringSSL,
QUIC/HTTP/3, gRPC (needs HTTP/2), WebSocket transport, threads/scheduler,
compression, and the DB pool/sync clients.

## Request dispatch from JS

`cwist_app_dispatch_memory()` runs one whole request through the app and
returns the serialized HTTP response. It is whole-request-in,
whole-response-out. For streaming delivery see `cwist_app_dispatch_stream()`
and `cwist_stream_req_begin/feed/end` below.

```c
char *res_buf = NULL;
size_t res_len = 0;
cwist_app_dispatch_memory(app, req_buf, req_len, &res_buf, &res_len);
/* res_buf is heap-allocated; free it with cwist_free() when done */
```

Guest components include `<cwist/wasm/wasm_component.h>` and wire their
`cwist_app` to `wit/cwist.wit`'s `dispatch` and `use-session` exports; on the
JS side, `createCwistFromComponent()` in `wasm/npm/component.js` exposes a
fetch-shaped `handle({ method, path, headers, body })` function.

## Databases under WASM

SQLite compiles into `libcwist_wasip2_<target>.a`, so `cwist_db` works in WASM
with two blob-oriented entry points suited to edge hosts that persist state
outside the WASM instance:

- `cwist_db_serialize(db, &out, &out_len)` dumps the database image to a
  buffer the caller owns (free with `cwist_free()`).
- `cwist_db_open_memory(&db, buf, len, readonly)` opens a database from a
  serialized image; the image is copied, so the caller keeps its buffer.
  Pass a non-NULL image: opening "nothing" is an error by design.

Typical round trip: open `:memory:`, apply migrations, serve reads, then
either serialize back to the host or open a read-only copy of the host's
image. `cwist_db_query()` returns rows as a cJSON array of objects with all
values as strings (SQLite `exec` callback semantics).

Because static archive linking pulls objects on demand and no core WASM object
references `cwist_db_*`, apps that do not call `cwist_db_*` pay zero SQLite
size overhead; only apps that use `cwist_db_*` pull in SQLite (`-Wl,--gc-sections`
strips unreferenced sections).

## Sessions and cookies

Sessions are **client-side signed cookies** (HMAC-SHA256 over a base64 JSON
payload), so session state travels with the request and instance lifetime
is irrelevant - what must survive across WASM instances is only the signing
secret:

- **Pin the secret.** Call `cwist_app_use_session(app, secret)` with a
  host-persisted secret (e.g. a constant baked into the fetch layer, or a
  value stored in KV/localStorage fetched at startup). A generated-per-boot
  secret invalidates every session whenever the host recycles the component.
- **JS injection points.** Components implementing `world cwist-guest` export
  `use-session(secret: option<string>)`. The `cwist-wasm` adapter exposes it as
  `handle.useSession(secret)` (call before the first session-bearing dispatch;
  pass `null` for the random dev-mode secret) and also applies a declarative
  `component.cwistSessionSecret` string once at binding time. Rotating the
  secret invalidates every existing session.
- **Crypto is bundled.** The WASM build verifies cookie signatures with the
  header-only SHA-256/HMAC in `include/cwist/core/crypto/sha256.h` (OpenSSL
  is not linked into the WASM archive).
- **The host carries the cookie.** A Service Worker or fetch-interception
  host must copy the `Set-Cookie` header from the dispatch response into
  its cookie store and send the stored `Cookie` header on subsequent
  requests - the browser's document cookie jar does not feed fetch events
  handled by a Service Worker automatically.

Verified end to end by `tests/test_wasm_stream.c` (native) and
`make component-smoke` (`tests/wasm_component_test.js`, covering JS-side
`useSession` round-trip and rotated-secret rejection): a session set on one
component instance reads back on a second instance with the same pinned secret,
and is rejected under a different secret.

## Streaming through the boundary

`cwist_app_dispatch_memory()` is whole-request-in, whole-response-out.
Boundary streaming adds incremental delivery without buffering an entire
response or request in one contiguous host buffer:

- `cwist_app_dispatch_stream(app, req, req_len, write_fn, ctx)` delivers
  the serialized response through a sink callback: the head (status line +
  headers) first, then the body in slices of at most `CWIST_STREAM_CHUNK`
  (64 KiB). Returning nonzero from the sink aborts the dispatch (-2).
- `cwist_stream_req_begin/feed/end` assembles a request body incrementally
  (large uploads without one contiguous host buffer); `Content-Length` is
  required and enforced, then `cwist_stream_req_dispatch` dispatches with
  a streaming response.
- `cwist_stream_req_destroy(req)` releases a request that was begun, and
  maybe fed, but will not be dispatched, for example after a cancelled
  upload or a failed feed. `cwist_stream_req_dispatch` always consumes the
  handle, also when it fails, so call exactly one of the two and never
  `cwist_stream_req_destroy` after a dispatch. NULL is a no-op.

In the WASI 0.3 `cwist-guest-stream` world (`wit/cwist.wit`),
`dispatch-stream` pumps each chunk through the async host import
`c4punks:cwist/host.send-chunk`, exposed by the `cwist-wasm` adapter as
`handle.stream(init, onChunk)` with backpressure (see
[wasm-component.md](wasm-component.md)).

## Runnable example: Service Worker app

`example/wasm-service-worker/` is an end-to-end WASI component app that uses
routing, zod validation, template rendering, `cwist_db`, and signed-cookie
sessions together behind a Service Worker fetch-interception host:

- `app.c` - CWIST app compiled by `make wasm-sw-example` into
  `example/wasm-service-worker/build/app.component.wasm` and transpiled with
  `jco` for both Node and browser targets: `GET /` renders a template page
  with the session visit counter and item list, `POST /items` zod-validates a
  JSON body before inserting it into an in-memory `cwist_db`, `GET /items`
  returns the rows as JSON, `GET /items/image` returns the serialized SQLite
  image (`cwist_db_serialize`), and unknown routes fall through to the
  router's 404.
- `sw.js` - bundled with `esbuild` into `build/site/sw.js`: intercepts
  same-origin GET/POST fetches, dispatches them through the `cwist-wasm`
  component adapter (`wasm/npm/component.js`), pins the session secret via
  `useSession`, and carries the session cookie in its own in-memory jar.
- `smoke.js` - Node smoke (`make wasm-sw-smoke`) driving the transpiled
  component through `cwist-wasm`; `make wasm-sw-browser-test` runs the bundled
  Service Worker end to end in headless Chromium via Playwright.

Built and run in CI (`.github/workflows/wasm.yml`).

## Streaming producer (handlers generate the body chunk-by-chunk)

`cwist_http_response_stream_begin/write/end()` (issue #201 Phase 1) close
the buffered-producer gap: a handler switches the response to chunked
mode, writes the body incrementally, and ends the stream.

- Under `cwist_app_dispatch_memory()` the framed bytes buffer and
  serialize like any other body (`Transfer-Encoding: chunked`, chunk
  framing applied at write time).
- Under `cwist_app_dispatch_stream()` each write reaches the host sink
  immediately, head first (sent lazily on the first write), so SSE-style
  handlers deliver chunks while still running; backpressure is the sink
  rejecting a write (-2 from the dispatch).
- A body assigned before `begin` is discarded; writes after `end` fail;
  a handler that returns without `end` is finalized implicitly.
- `cwist_http_response_stream_write(res, data, 0)` is a no-op (an empty
  chunk is the chunked terminator, never emitted mid-stream).
