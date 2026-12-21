# CWIST API Documentation

Welcome to the CWIST Library Reference. Start with the module index below, or
jump to the [flat quick reference](api-quickref.md) when you only need a
function signature.

## Modules

*   **[Framework & App](api/app.md)**: High-level application abstraction and routing.
*   **[HTTP Core](api/http.md)**: Low-level HTTP structures and parsing.
*   **[HTTPS](api/https.md)**: Secure SSL/TLS transport layer.
*   **[HTTP/3 & HTTP Client](api/http3-client.md)**: HTTP/3 server and client (`lsquic`), QUIC datagrams, WebTransport, and synchronous HTTP/1.1 and HTTP/2 client.
*   **[Database](api/sql.md)**: SQLite3 database wrapper and schema migrations.
*   **[Database Drivers & Pools](api/db-drivers.md)**: SQLite, PostgreSQL, and MySQL/MariaDB drivers and pools, migrations, NukeDB, encrypted blobs, and database sync.
*   **[ORM](api/orm.md)**: Socket-backed ORM layer over Unix domain sockets.
*   **[Query & URI](api/query.md)**: Query string parsing and URI utilities.
*   **[SString](api/sstring.md)**: Safe dynamic string manipulation.
*   **[JSON](api/json.md)**: JSON building and healing helpers.
*   **[Validation & Templates](api/validation-and-templates.md)**: Request struct binding, HTML template engine, Zod validation, JSON recovery, and multipart parsing.
*   **[HTML Components](api/html.md)**: Reusable HTML render units, component-scoped CSS, and page/fragment responses.
*   **[Middleware](api/middleware.md)**: Middleware pipeline, built-in middlewares, and OpenTelemetry tracing.
*   **[Security & Ops](api/security-and-ops.md)**: JWT authentication, WAF-lite, CSRF protection, `.env` configuration, BDR cache, OpenAPI 3.1, sequenced envelopes, and arena allocator.
*   **[GraphQL](api/graphql.md)**: GraphQL queries, mutations, and `graphql-transport-ws` subscriptions.
*   **[gRPC & Protobuf](api/grpc.md)**: gRPC server, HTTP/2 client, load-balancing channels, and Protobuf wire helpers.
*   **[WebSocket](api/websocket.md)**: WebSocket upgrade and framing.
*   **[Realtime Messaging & Proxy](api/realtime-messaging.md)**: Redis RESP2 client and pool, NATS client, WebRTC DataChannel server, and reverse proxy.
*   **[Jobs, Async I/O & lwIP](api/jobs-and-io.md)**: Durable Redis/NATS job queues, scheduler, async I/O queue, `io_uring` SQPOLL, and lwIP TCP adapter.
*   **[Live Messages](api/livemsg.md)**: Experimental message runtime over WebSocket and WebRTC DataChannel.
*   **[Server-Sent Events](api/sse.md)**: Event-stream responses and live streams.
*   **[Cookies](api/cookie.md)**: Cookie header parsing and Set-Cookie construction.
*   **[WebAssembly](api/wasm.md)**: CWIST on WebAssembly via the WASI component pipeline.
*   **[WASM Component Model](api/wasm-component.md)**: WIT contract and WASI 0.2/0.3 component architecture for browsers, Node, and edge runtimes.
*   **[WASI Targets](api/wasi.md)**: `wasm32-wasip2` socket targets and `wasm32-wasi` preview1 notes.

## See also

*   [docs/README.md](README.md) - documentation map (tutorials, guides, references).
*   [Doxygen HTML](https://c4punks.github.io/CWIST/) - generated from annotated headers.
