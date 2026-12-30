# CWIST Documentation Map

Everything you need to learn, use, and extend CWIST, in suggested reading order.

A Korean translation of this directory is in [ko/](ko/README.md). English is
the base: where the two differ, the English page is authoritative.

## 1. Getting started

* [README](../README.md) - install, hello world, feature tour, benchmarks.
* [Tutorial series](../tutorials/README.md) - 30 hands-on modules; each directory
  ships a runnable `main.c`, a `CMakeLists.txt`, and a step-by-step guide.
  Start at [01-hello-world](../tutorials/01-hello-world/README.md) and follow
  the numbering; later modules assume earlier concepts.

## 2. Task-oriented guides

Longer walkthroughs that combine several subsystems:

* [Wasmtime appliance deployment](deployment/wasmtime-appliance.md) - build,
  isolated state, restart verification, backup, and rollback of the WASI example.
* [TLS certificate hot reload](decisions/0002-tls-hot-reload-stek.md) - rotate certs on a
  live listener without dropping connections; STEK/session-resumption behavior.
* [Zero-downtime restart](deployment/zero-downtime-restart.md) - SO_REUSEPORT
  socket handoff, drain sequence, systemd integration, HTTP/3 behavior.
* [Prebuilt release assets](deployment/release-assets.md) - fat bundles per
  platform, amalgamation and cwist-wasm attached to every release.
* [Compile-time build options](build-options.md) - subsystem feature knobs and
  the opt-in SQLite FTS5 build.
* [Bare-metal STM32](embedded/stm32.md) - Cortex-M builds, deterministic memory,
  raw-lwIP HTTP/TLS, and the NUCLEO-H743ZI2 integration.
* [Build a CRUD blog with CWIST](tutorials/blog-crud.md) - routing + SQLite + JSON.
* [NATS integration](tutorials/nats-integration.md) - messaging from handlers.
* [WebTransport server](tutorials/webtransport-server.md) - experimental HTTP/3
  datagram/streams API.
* [OpenAPI and Swagger UI](tutorials/openapi-swagger.md) - annotate routes,
  generate `openapi.json`, and serve an interactive docs page.
* [CWIST tutorial (single page)](tutorial/cwist_tutorial.md) - the condensed
  one-file variant.

## 3. API reference

* [API module index](API.md) - per-module documentation under `docs/api/`.
* [Flat quick reference](api-quickref.md) - one-file listing of public calls.
* [REFERENCE.md](REFERENCE.md) - architecture and behavioral reference.
* [Runtime configuration](runtime-config.md) - every `CWIST_*` environment
  variable, its default, and what v4 promises about it.
* [Doxygen HTML](https://c4punks.github.io/CWIST/) - generated from
  annotated public headers (`include/cwist/`).

## 4. Runnable examples

Self-contained demos under [`example/`](../example/):

| Example | Demonstrates |
|---------|--------------|
| [simple-server](../example/simple-server) | Minimal HTTP server |
| [rust-hello](../example/rust-hello), [zig-hello](../example/zig-hello), [d-hello](../example/d-hello), [js-hello](../example/js-hello) | Hello world through the language bindings |
| [stm32](../example/stm32) | NUCLEO-H743ZI2 bare-metal HTTP over raw lwIP |
| [http](../example/http) | Step-by-step HTTP features |
| [db](../example/db) / [db-crypt](../example/db-crypt) | SQLite integration, transparent column encryption |
| [jwt](../example/jwt) | Token issuing and verification |
| [websocket / othello-web](../example/othello-web) | WebSocket game server |
| [livemsg-websocket](../example/livemsg-websocket) / [livemsg-webrtc](../example/livemsg-webrtc) | Experimental transport-independent JSON echo |
| [rps-showcase](../example/rps-showcase) | Static caching + throughput demo |
| [json-builder](../example/json-builder), [html](../example/html), [template](../example/template) | Rendering helpers |
| [micro](../example/micro), [mem](../example/mem), [siphash](../example/siphash), [sstring](../example/sstring) | Core utilities |
| [cde-json-viewer](../example/cde-json-viewer) | JSON viewer app |
| [webtransport](../example/webtransport) | Experimental WebTransport |

## 5. Benchmarks and methodology

* [Web server benchmark methodology](webserver-benchmark.md) - how the CI
  numbers in the README are produced.
* [Soak testing](soak-testing.md) - the sustained-load leak/degradation
  gate for the v4.0 cut, with PASS/FAIL criteria (`scripts/ci/soak.sh`).
* [benchmark-trends.svg](benchmark-trends.svg) / [webserver-benchmark-trends.svg](webserver-benchmark-trends.svg) -
  historical CI trends.

## 6. References

* [Mux router algorithm notes](references/mux_algorithm_references.md)
* [Release codename sequencing](versioning.md) - sequential propagation rules and the API stability gate.
* [Maintainer policies](maintaining.md) - release scope, dependency pins and
  patches, the release process, and the docs language rule.
* [ROADMAP.md](../ROADMAP.md) - feature status and the v3.4 milestone plan.
