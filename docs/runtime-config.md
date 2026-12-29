# Runtime configuration

Every `CWIST_*` environment variable the framework reads is listed here.
`scripts/ci/check_env_knobs.py` (`make env-check`, run in CI) fails when
`src/` reads a variable this page does not list, or when this page lists one
`src/` no longer reads, so the table stays complete.

Most variables are read once, on first use, and cached: set them before the
process starts (or before `cwist_app_listen()`), not while it is serving.
An empty or malformed value falls back to the default unless the row says
otherwise.

## Status

Each variable has one status. The status says what v4 promises about it.

| Status | Promise for the v4 series |
|--------|---------------------------|
| `supported` | The name and meaning stay. A supported variable is not removed or repurposed before v5; the CI check fails if one disappears after the `v4` tag. |
| `tuning` | The name stays, but the effect and the default may change between minor releases as the engine changes. Measure before relying on a value. |
| `diagnostic` | For debugging only. Output format and behavior are not stable and may change or go away in any release. |

## Processes and server mode

| Variable | Status | Values | Default | Effect |
|----------|--------|--------|---------|--------|
| `CWIST_WORKERS` | supported | positive integer or `auto` | one per CPU | Worker processes forked before the event loop. |
| `CWIST_C1M_MODE` | supported | `0` or `false` disables | `1` | `1` serves on the CWIST reactor (C1M); `0` selects the classic thread pool. |
| `CWIST_PROFILE` | supported | `default`, `performance`, `lowmem`, `lowlat` | `default` | Preset that fills in other variables the environment leaves unset (explicit values win). `default`: `CWIST_C1M_MODE=1`, `CWIST_REACTOR_DRAIN_CHUNK=8`. `performance`: adds `CWIST_MALLOC_ARENA_MAX=1`, `CWIST_HTTP_BATCH=64`. `lowmem`: `CWIST_C1M_MODE=1`, `CWIST_MALLOC_ARENA_MAX=1`, `CWIST_WORKERS=2`. `lowlat`: `CWIST_C1M_MODE=0`. An unknown value warns and uses `default`. |
| `CWIST_DRAIN_TIMEOUT` | supported | seconds, `0`–`3600` | `5` | How long shutdown waits for in-flight requests before the app is destroyed. Out of range values are reported on stderr and ignored. |
| `CWIST_REUSEPORT` | supported | `0` or `false` disables | on | SO_REUSEPORT on the TCP and UDP (HTTP/3) listen sockets, so a second process can bind the same port for a zero-downtime restart; see [Zero-downtime restart](deployment/zero-downtime-restart.md). Disabling restores bind() failure on a port conflict, but worker processes re-bind the port after fork, so it requires `CWIST_WORKERS=1`. |
| `CWIST_FD_LIMIT_TARGET` | supported | integer > 0 | `1050000` | Open-file soft limit the server raises itself to at start (capped by the hard limit). See [C1M file limits](c1m-file-limits.md). |
| `CWIST_MALLOC_ARENA_MAX` | tuning | integer ≥ 0 | unset (glibc default) | glibc only: `mallopt(M_ARENA_MAX)`. `1` trades some allocator concurrency for a much lower RSS. |
| `CWIST_MALLOC_TRIM_IDLE_SEC` | tuning | seconds, `0`–`86400` | `30` | glibc only (no-op elsewhere): seconds of cumulative event-free reactor idleness after which the reactor calls `malloc_trim(0)` on a zero-event wake, returning the free arena top to the OS. Runs only on idle wakes, so the hot path pays nothing. Measured ≈1.2 MiB median per worker after a load round. `0` disables the trim. |

`CWIST_WORKERS` counts CPUs as follows: on Linux, the CPUs in the process
affinity mask; on other systems, the system CPU count. A value that is neither
a positive integer nor `auto` selects one worker.

## Classic thread pool

| Variable | Status | Values | Default | Effect |
|----------|--------|--------|---------|--------|
| `CWIST_WORKER_THREADS` | supported | integer > 0 | CPU cores | Base number of pool threads. |
| `CWIST_POOL_PREWARM` | supported | integer | base pool size | Threads spawned at start, when larger than the base pool (capped by the pool maximum). Avoids spawning during a connection ramp. |
| `CWIST_POOL_IDLE_TIMEOUT_MS` | supported | milliseconds ≥ 0 | `2000` | How long a thread above the base pool idles before it exits. `0` keeps surplus threads forever. |

## HTTP/1.1

| Variable | Status | Values | Default | Effect |
|----------|--------|--------|---------|--------|
| `CWIST_HTTP_KEEP_ALIVE_TIMEOUT` | supported | seconds > 0 | `15` | Idle time before a keep-alive connection is closed. In C1M mode a per-worker sweep runs every timeout/2 seconds (1–30 s) and closes connections that sent nothing, so worst-case close latency is about 1.5× the timeout. |
| `CWIST_ASYNC_STASH_IDLE_SEC` | tuning | seconds ≥ 0 | `10` | C1M async HTTP: seconds an oversized keep-alive rbuf/obuf stash must go unneeded before it is shrunk toward the 4 KiB floor at re-arm. Busy connections keep their capacity (no per-request shrink→regrow realloc); idle ones still converge to the floor, delayed by the window. `0` restores the legacy immediate shrink. |
| `CWIST_HTTP_BATCH` | tuning | `1`–`1024` | `16` | Pipelined requests dispatched per event-loop turn; the rest continue on the next turn. |
| `CWIST_HTTP_YIELD_BATCH` | tuning | `1`–`1024` | `CWIST_HTTP_BATCH` | Requests served within a batch before the connection yields back to the reactor queue. |
| `CWIST_USE_TCP_CORK` | tuning | integer > 0 | off | Linux, cleartext HTTP/1.1: cork the socket so headers, body and file bytes go out in full segments. |
| `CWIST_TCP_CORK_BURST` | tuning | bytes ≥ 16384 | `262144` | With `CWIST_USE_TCP_CORK`, a file body is flushed every this many bytes instead of in one clump. |

## HTTPS

| Variable | Status | Values | Default | Effect |
|----------|--------|--------|---------|--------|
| `CWIST_HTTPS_IDLE_TIMEOUT_MS` | supported | milliseconds > 0 | `30000` | Idle time before an HTTPS connection is closed. |
| `CWIST_HTTPS_WRITE_TIMEOUT_MS` | supported | milliseconds > 0 | `300000` | Total time allowed to write one complete HTTPS response. A write also stops after 30 seconds without progress or during application or pool shutdown. |
| `CWIST_HTTPS_MAX_THREADS` | tuning | integer, `1`–`2048` | `256` | Upper bound for the HTTPS worker pool of each process. The pool starts at the HTTP thread count and starts another thread when queued connections outnumber idle threads, so one stalled connection cannot hold back the others. The pool serves TLS connections and cleartext HTTP/2 (h2c) connections. |
| `CWIST_HTTPS_PARK` | tuning | `0`/`false` disables | on | Park idle TLS and h2c connections in the reactor instead of holding a pool thread. An HTTP/2 connection also parks while it waits for the rest of a frame, a header block or a request body, and between the events of SSE streams (`cwist_sse_stream_open()`). It keeps its thread while another open stream needs it. A parked connection notices the end of a timeout up to 1/16 of the wait plus 0.2 s late, and then it needs a free pool thread. |
| `CWIST_HTTPS_REACTOR` | tuning | `0`/`false` disables | on | Serve established HTTP/1.1 TLS connections on the C1M reactor. HTTP/2 remains on the HTTPS pool; disabling also restores the pool for HTTP/1.1. |
| `CWIST_HTTPS_HS_SHARDS` | tuning | `1`–`16` | CPU cores, clamped to `4`–`16` | Handshake shards. For connect-burst tuning. |
| `CWIST_HTTPS_HANDSHAKE_MAX_MS` | supported | milliseconds > 0 | `90000` (twice the stall budget) | Total TLS handshake budget counted from dispatch. The per-stall deadline may be refreshed while a client keeps progressing, but never past this cap, so a peer trickling one byte per stall window cannot hold the connection open forever. |
| `CWIST_TLS_SESS_CACHE_SIZE` | tuning | integer, `0`–`1048576` | `1024` | Cap on the BoringSSL server-side session cache (`SSL_CTX_sess_set_cache_size`), applied to every server TLS context (HTTP/1.1, HTTP/2, HTTP/3). Bounds TLS 1.2 session-ID retention per worker process. `0` leaves the BoringSSL default (uncapped). Consulted on session insert only. |

## HTTP/2

| Variable | Status | Values | Default | Effect |
|----------|--------|--------|---------|--------|
| `CWIST_HTTP2_IDLE_TIMEOUT_MS` | supported | milliseconds > 0 | `300000` | Idle time before an HTTP/2 connection is closed. Only frames that make progress reset it: PING, SETTINGS, PRIORITY, empty DATA and unknown frames do not, nor does WINDOW_UPDATE while no stream is open. An open SSE stream does not keep a quiet connection open either: an application whose events can be further apart has to call `cwist_sse_stream_comment()` more often than this time, for example every 240 s with the default. The same time limits a frame that is still arriving: the connection is closed when neither the end of the frame nor another 1 KiB of it arrives in time. |
| `CWIST_HTTP2_STREAM_TIMEOUT_MS` | tuning | milliseconds > 0 | `60000` | How long a request stream may wait for more of its body (or a header block for its next CONTINUATION frame) before it is reset with CANCEL (a stalled header block closes the connection). Each part of the body that arrives starts the time again, so it does not limit a whole upload. The HTTP/2 counterpart of the HTTP/1 body idle timeout. While a frame is still arriving, `CWIST_HTTP2_IDLE_TIMEOUT_MS` applies instead. |
| `CWIST_HTTP2_CONN_BODY_BUDGET` | tuning | bytes > 0 | `33554432` (32 MiB) | Request body bytes one HTTP/2 connection may hold buffered for its streams at once. It counts only these body bytes, separately for each connection. It does not limit all memory of a connection, and there is no limit for all connections of a process together. Uploads that do not fit wait with their stream window closed until another request of the connection ends. DATA that still goes past the budget resets its stream with REFUSED_STREAM (the client may retry it), which a client that respects its windows can only see with a budget under about 17 MiB. A `content-length` over the budget or the 10 MiB body limit is refused before the body is sent. Bytes are released when the stream ends. |
| `CWIST_HTTP2_GOAWAY_GRACE_MS` | supported | milliseconds ≥ 0 | `2000` | Time between GOAWAY and closing the connection, so a client can finish streams it already started and a request that raced the GOAWAY is refused cleanly. Streams the GOAWAY announced that are still in flight when it ends keep the connection open until they finish, while the client makes progress within `CWIST_HTTP2_STREAM_TIMEOUT_MS` (and during shutdown at most `CWIST_DRAIN_TIMEOUT` past the grace window). A frame that is still arriving counts as progress until `CWIST_HTTP2_IDLE_TIMEOUT_MS` ends it. Without such a stream the connection closes when the time ends, also in the middle of a frame. At shutdown a parked connection that is idle gets GOAWAY and is closed at once. |
| `CWIST_HTTP2_YIELD_US` | tuning | microseconds >= 0 | `250` | How long a busy HTTP/2 connection keeps its thread before stepping aside at a point where no stream needs the thread (none open, or every open one waiting for its route handler, an SSE event or more of its request): a connection the HTTPS pool serves (TLS or h2c) is re-queued behind connections waiting for a pool thread; a connection served on a thread of its own yields the CPU. `0` disables this. |
| `CWIST_HTTP2_HANDLER_THREADS` | tuning | integer, `1`-`2048` | `256` | Upper bound for the HTTP/2 route handler pool of each process. Route handlers of HTTP/2 requests run on this pool, not on the thread that reads and writes the connection's frames, so a slow handler does not hold back the other streams, PING or WINDOW_UPDATE of its connection. The pool starts another thread when queued handler calls outnumber idle threads. |
| `CWIST_HTTP2_CONN_HANDLERS` | tuning | integer, `1`-`100` | `16` | Route handlers one HTTP/2 connection may have running (or queued on the handler pool) at once. Further completed requests of the connection wait, in order, until one of its handlers returns, so one client cannot take the whole handler pool. |
| `CWIST_HTTP2_MAX_RST_BURST` | supported | integer > 0 | `100` | Stream resets a client may send in a burst before the connection is closed (rapid reset defence, CVE-2023-44487). |
| `CWIST_HTTP2_MAX_RST_RATE` | supported | resets per second > 0 | `100` | Refill rate of that reset budget. |
| `CWIST_HTTP2_MAX_CTRL_BURST` | tuning | integer > 0 | `1000` | SETTINGS, WINDOW_UPDATE, PRIORITY and empty DATA frames a client may send in a burst before the connection is closed with ENHANCE_YOUR_CALM (control frame flood defence, CVE-2019-9515 / CVE-2019-9518). DATA the server sends earns separate credit for WINDOW_UPDATE only: two frames per DATA frame plus one per KiB. |
| `CWIST_HTTP2_MAX_CTRL_RATE` | tuning | frames per second > 0 | `1000` | Refill rate of that control frame budget. |
| `CWIST_HTTP2_ENABLE_CONNECT_PROTOCOL` | supported | `0` or `1` | `0` | `1` advertises RFC 8441 Extended CONNECT (`SETTINGS_ENABLE_CONNECT_PROTOCOL = 1`) in server SETTINGS and allows `:protocol` on `CONNECT` requests. Set it only when the application handles `:protocol` itself: `cwist_app_ws()` routes serve WebSocket over HTTP/1.1 only, and a browser that sees the setting may open `wss://` over HTTP/2 instead. With `0`, `:protocol` is rejected with `PROTOCOL_ERROR`. |
| `CWIST_H2_BATCH_BYTES` | tuning | bytes ≥ 4096 | `65536` | Outgoing frames are coalesced and written once this many bytes are pending (or before any blocking wait). |
| `CWIST_GRPC_STREAM_QUEUE_BYTES` | tuning | bytes > 0 | `16777216` | Decoded (and gzip-inflated) request bytes a streaming gRPC call may hold unread. One message is always accepted when nothing is queued; past this limit, or 4096 queued messages, the call fails with RESOURCE_EXHAUSTED. Read once per process. |

## HTTP/3

| Variable | Status | Values | Default | Effect |
|----------|--------|--------|---------|--------|
| `CWIST_H3_NO_GSO` | tuning | `1` | off | Linux: send each QUIC datagram separately instead of with UDP GSO. |
| `CWIST_H3_MAX_UNI_STREAMS` | tuning | integer, `3`–`100` | `3` | Unidirectional streams an HTTP/3 client may open. A client needs three (control and QPACK encoder and decoder); a larger value lets conformance tools open more to check how the server rejects them. Read when the server loop starts. |
| `CWIST_H3_DEBUG` | diagnostic | set | unset | Routes lsquic's own log to stderr (CONNECTION_CLOSE codes and so on). Read when the server loop starts. |

## WebSocket

| Variable | Status | Values | Default | Effect |
|----------|--------|--------|---------|--------|
| `CWIST_WS_ALLOWED_ORIGINS` | supported | comma-separated origins, `same-origin` or `*` | unset | Origin allow-list for every WebSocket upgrade without a list of its own: app routes without `cwist_app_ws_allow_origins()`, graphql-ws, and `cwist_websocket_upgrade()` / `_response()` (or `_ex()` with `NULL`). A handshake with another origin gets 403, and so does one without `Origin` unless the list has `*`; `*` accepts any origin. Unset: a handshake with `Origin` must be same-origin (the request's scheme, `https` on TLS and `http` otherwise, and host and port equal to `Host`, with the scheme's default port when omitted), and one without `Origin` (a non-browser client) is accepted. `X-Forwarded-Proto` is not trusted, so behind a TLS-terminating proxy list the page's origin here or with `cwist_app_ws_allow_origins()`. Read once per process. |
| `CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC` | supported | seconds ≥ 0 | `300` | Idle time before an async (reactor) WebSocket is closed. `0` never closes idle sockets. |
| `CWIST_WS_ASYNC_MAX_PARKED_BYTES` | tuning | integer > 0 | `16777226` | Maximum unsent bytes queued per async WebSocket connection. New frames return backpressure instead of growing the queue past this limit. |
| `CWIST_WS_MAX_INFLATED_BYTES` | tuning | integer > 0 | `4194304` | Maximum size of one permessage-deflate (RFC 7692) message after decompression, blocking and async. A larger message closes the connection with 1009. Also capped by the uncompressed message limit. Read once per process. |
| `CWIST_WS_DEFLATE` | supported | `0`, `false`, `off` or `no` disables | on | permessage-deflate (RFC 7692) for every WebSocket upgrade. Off: offers are declined and messages are never compressed. `cwist_app_ws_set_deflate()` turns it off for one route. Read once per process. |
| `CWIST_WS_DEFLATE_MIN_BYTES` | tuning | integer ≥ 0 | `128` | With permessage-deflate negotiated, messages shorter than this, and messages that do not get smaller, are sent uncompressed (RSV1 clear). Read once per process. |
| `CWIST_WS_IDLE_TIMEOUT_SEC` | supported | seconds ≥ 0 | `300` | Blocking WebSocket (`cwist_websocket_receive()`, `cwist_app_ws()`): time a read waits without a byte from the peer before it sends Close 1001 and returns NULL. `0` waits for ever. Read once per process. |
| `CWIST_WS_PING_INTERVAL_SEC` | supported | seconds ≥ 0 | `60` | Keepalive Ping. Blocking WebSocket: while a read waits, a Ping goes out after this long without traffic. Async (reactor) WebSocket: a connection that received nothing for this long gets a Ping from the idle sweep, within about 1.5 intervals. A live peer's Pong keeps the connection inside the idle timeout; the Pong is consumed and never returned to the handler or `on_message`. The Ping itself does not count as activity, so a peer that never answers is still closed by the idle timeout. `0` sends no Pings. Read once per process. |
| `CWIST_WS_SEND_TIMEOUT_SEC` | supported | seconds ≥ 0 | `30` | Blocking WebSocket over TCP: a send that makes no progress for this long fails and marks the connection closed. `0` waits for ever. wss sends use the HTTPS write limits. Read once per process. |
| `CWIST_WS_BLOCKING_MAX_THREADS` | tuning | integer, `1`-`4096` | `256` | Maximum concurrent blocking WebSocket handler threads spawned from the C1M HTTP reactor (`cwist_app_ws()` / `cwist_app_ws_ex()`). Upgrades above this cap receive `503 Service Unavailable` before switching protocols. |

## Reactor

| Variable | Status | Values | Default | Effect |
|----------|--------|--------|---------|--------|
| `CWIST_REACTOR_BACKEND` | tuning | `epoll` | io_uring | Linux: force the epoll backend, for A/B measurement. |
| `CWIST_RX_URING` | tuning | `0` disables | on | Receive with `IORING_OP_RECV` instead of POLL + `recv`. |
| `CWIST_RX_PBUF` | tuning | `0` disables | on | Use per-reactor `io_uring` provided buffer rings (`IORING_REGISTER_PBUF_RING` + `IOSQE_BUFFER_SELECT`) for zero-stash idle keep-alive connections (Linux 5.19+, requires `CWIST_RX_URING`). |
| `CWIST_RX_PBUF_COUNT` | tuning | integer `16`–`16384` (rounded down to a power of 2) | `256` | Initial number of 4 KiB buffers in each reactor's provided buffer ring; non-power-of-two values within range are rounded down to the nearest power of two, and the ring grows dynamically up to 4 groups on `-ENOBUFS`. |
| `CWIST_ACCEPT_URING` | tuning | `0` disables | on | Accept new connections with a multishot `IORING_OP_ACCEPT` instead of a one-shot POLL + `accept4` drain loop. Kernels without multishot accept fall back to the poll loop silently. |
| `CWIST_RX_EPOLL` | tuning | `0` disables | on | On the epoll reactor (no io_uring ring, or `CWIST_REACTOR_BACKEND=epoll`), keep keep-alive connections registered edge-triggered and receive from the reactor, instead of re-arming a one-shot poll with `epoll_ctl` per request. |
| `CWIST_REACTOR_DRAIN_CHUNK` | tuning | integer ≥ 0 | `8` (set by `CWIST_PROFILE`; `64` without it) | Connection callbacks handled between drains of posted work, on every reactor backend (io_uring, epoll, kqueue). `0` disables the mid-batch drain (legacy). See [cooperative queuing](cooperative-queuing.md). |
| `CWIST_REACTOR_ROUND_BUDGET_US` | tuning | microseconds ≥ 0 | `2000` | Once a reactor round runs longer than this, parked re-arms are flushed to the kernel every 64 callbacks instead of at the end of the round. The round still runs to completion. `0` disables the bound. |
| `CWIST_REACTOR_CQ_GRACE_NS` | tuning | nanoseconds ≥ 0 | `20000` | How long the reactor spins on the completion ring before it sleeps in the kernel. `0` disables the spin. |

## Application

| Variable | Status | Values | Default | Effect |
|----------|--------|--------|---------|--------|
| `CWIST_COMPRESS_BROTLI_QUALITY` | tuning | `0`-`11` | `5` | Brotli quality the compression middleware uses for response bodies. Higher values cost much more CPU per response on the request thread (11 is the library maximum). Read once per process. |
| `CWIST_STATIC_CACHE_MAX_FILE` | tuning | bytes >= 0 | `8388608` | Largest static file copied into the in-memory static cache. Larger files are streamed from disk on each request instead of being read at startup. Read once per process. |
| `CWIST_STATIC_ALLOW_DOTFILES` | tuning | `1` | unset | Serve files and directories whose name starts with "." (such as `.env` or `.git`) from static directories. Without it they get 404 and are not cached; `.well-known` is always served. Read once per process. |
| `CWIST_PROXY_CONNECT_MAX_TUNNELS` | tuning | `1`-`65536` | `256` | Raw relay tunnels (CONNECT and WebSocket passthrough) one reverse-proxy process keeps open. Past it a new request is refused with 503 before the upstream is dialed. Read once per process. |
| `CWIST_MULTIPORT_MAX_CLIENTS` | tuning | `1`-`4096` | `256` | Maximum concurrent cleartext client worker threads accepted by a multiport listener (`cwist_app_listen_multiport()`). Past the limit, incoming connections are closed immediately instead of spawning unbounded threads. Read once per process. |

## Redis

| Variable | Status | Values | Default | Effect |
|----------|--------|--------|---------|--------|
| `CWIST_REDIS_ALLOW_INSECURE_AUTH` | supported | `1` enables | unset | Permit plaintext Redis AUTH to a non-loopback peer. Set only when a trusted tunnel protects the connection; loopback AUTH does not require this override. |

## Diagnostics

| Variable | Status | Values | Default | Effect |
|----------|--------|--------|---------|--------|
| `CWIST_ASYNC_DEBUG` | diagnostic | set | unset | Log rare failures of the C1M async path and the reactor (rearm, submit, full SQ) to stderr. Silent in normal operation. |
| `CWIST_ASYNC_STRICT` | diagnostic | `1` | unset | Deferred-response misuse aborts (leaving a core) instead of printing one warning. |
| `CWIST_LOG_LEVEL` | diagnostic | `none`, `debug`, `info`, `warn`, `error` | unset | Read by `cwist_log_init()` only: sets the level of CWIST's internal `CWIST_LOG_*` messages. Unset or unrecognized leaves the level as it is (`none` by default). |
| `CWIST_LATENCY_PROBE` | diagnostic | `1` | unset | Record arm-to-dispatch and callback-time histograms per reactor and print them to stderr when the reactor is destroyed (issue #166). |
