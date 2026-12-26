# Middleware API

Middleware allows you to intercept and process requests before they reach the final handler.

## Functions

### `cwist_app_use`
Registers a global middleware. Middlewares are executed in the order they are registered.
```c
void cwist_app_use(cwist_app *app, cwist_middleware_func mw);
```

The chain runs for routes, assets and static files, and also for the 400, 404 and 405 answers CWIST gives when nothing serves the request, so access logs, request IDs, metrics, rate limits and CORS see those too. Requests the HTTP parser rejects before a request exists, such as a malformed request line or header or a query with an invalid escape, are answered without running the chain.

## Built-in Middlewares

### Request ID Middleware
Generates a unique ID for each request and adds it to the `X-Request-Id` header in both request and response.
```c
#include <cwist/sys/app/middleware.h>
cwist_app_use(app, cwist_mw_request_id(NULL));
```

### Access Log Middleware
Logs request details (method, path, status, latency) to stdout.
The logged size is the size of the response body, including static files and pointer bodies. It is 0 when no body is sent, as for `HEAD` requests and `304` responses.
For a response deferred with `cwist_async_defer()` the status and size are not known when the chain returns; they are logged as `-` (`null` in the JSON format).
```c
cwist_app_use(app, cwist_mw_access_log(CWIST_LOG_COMBINED));
```

#### Async log output

By default each access-log line, and each `cwist_logger_*` line, is written to stdout or stderr by the thread that handles the request, using block-buffered stdio (a TTY destination stays line-buffered), so lines may reach the fd in batches rather than one at a time. Call `cwist_log_async_start()` once at startup to have one background thread write them instead - that is also the way to get immediate per-line delivery. The request thread then only formats the line and copies it into a buffer.

```c
#include <cwist/sys/app/logger.h>

cwist_log_async_start(0);   /* 0 = 256 KiB buffer per stream */
cwist_app_use(app, cwist_mw_access_log(CWIST_LOG_COMBINED));
cwist_app_listen(app, 8080);
cwist_log_async_stop();     /* writes what is still queued */
```

- **Lines:** each line stays whole, and lines on one stream keep the order they were logged in.
- **Full buffer:** when the buffer is full, the caller waits for space. No line is dropped.
- **Long lines:** a line larger than the buffer is written synchronously, so it can land out of order.
- **Exit:** lines still queued at `exit()` are written by an `atexit` hook. Call `cwist_log_async_flush()` before `_exit()`.
- **Workers:** forked workers (`CWIST_WORKERS`) each start their own writer on their first line.
- **Mixing:** output written with `printf` on the same stream is not ordered against queued lines.
- **WASM:** not available. `cwist_log_async_start()` returns `false` and logging stays synchronous.

### Rate Limiter Middleware
Limits the number of requests per minute from a single IP. Each IP (IPv6 grouped by /64) has a token bucket that holds `requests_per_minute` tokens and refills continuously at that rate: a client can burst up to the limit, then sends at the refill rate. Over the limit the reply is 429 with `Retry-After`.
```c
cwist_app_use(app, cwist_mw_rate_limit_ip(60));
```
The buckets are in memory shared by the worker processes of one server (`CWIST_WORKERS`), so the limit holds for the whole server, not once per worker. Separate server processes or hosts each keep their own buckets. At most 1024 clients are tracked; past that the least recently seen one is dropped.

### Redis-backed shared rate limiter

The local limiter above keeps its buckets in one server. To share one
limit across independent server processes, give each process its own
**dedicated pool on DB 0, with the default user and no AUTH**, and use the
same prefix and limit. Replacement connections start fresh: AUTH, SELECT,
HELLO and other connection state are not replayed. Legacy calls that share
this pool may also receive fresh connections after a timed call discards one.
Limiters with different limits keep separate counters even when they
share a prefix, because the limit is part of the key.

```c
cwist_redis_pool_t *pool = cwist_redis_pool_create("127.0.0.1", 6379, 4);
cwist_rate_limit_redis_cfg_t cfg = {
    .pool = pool,
    .requests_per_minute = 60,
    .key_prefix = "my-service:rate:",
    .timeout_ms = 50,
    .fail_closed = true,
};
cwist_middleware_func limit = cwist_mw_rate_limit_ip_redis(&cfg);
/* Inside main: fail startup if registration did not succeed. */
if (!pool || !limit) return 1;
cwist_app_use(app, limit);
/* One process per instance: do not fork a live pool. */
cwist_app_listen_ex(app, 8080, 1, -1);
cwist_redis_pool_destroy(pool);
```

Each key is `prefix + limit + ":" + peer-IP`; IPv6 peers are grouped by
their /64, like the in-memory limiter. One Lua EVAL increments the counter and
sets a 60-second expiry on the first request. It repairs missing expiry
without extending a running window. The window starts at the first hit,
not a process-local clock boundary. Allowed and rejected attempts count.
Over-limit replies are 429 with `Retry-After` set to the seconds left in
the window, rounded up.

With `fail_closed = false` (default), backend errors allow the request.
With `true`, errors return 503, not 429. This includes timeout, pool
exhaustion, malformed replies, and a missing socket peer. A failed command
is never retried: it might already have incremented the counter. There is
no local fallback counter.

The request-time budget covers pool wait, cached-peer reconnect, write,
and reply I/O. Zero selects 50 ms; the maximum is 60000 ms. This is a
blocking middleware, not an async reactor call. Scheduling delays are not
a real-time guarantee. Initial pool creation and DNS are outside this
budget. The first backend failure per config and process emits a warning
with the error code and policy to stderr. Keys and credentials are not logged.
The Redis command budget does not bound application logging.
Failed initial pool creation or invalid config returns NULL.

Create pools after fork, separately in each serving process. Inherited
pools are rejected by the timed API. Keep the pool alive until every call
has stopped, then destroy it. Do not register a pre-fork pool for automatic
`CWIST_WORKERS` children; this API does not add a worker-start hook. Eight
distinct immutable configs fit per process; equal configs reuse a slot.
Prefixes are copied and limited to 128 bytes.

Only the socket peer is used. Forwarded headers cannot choose the key.
A request without a connected TCP peer fd (for example, a QUIC request)
follows the missing-peer failure policy; this API does not extract QUIC
path metadata. IPv6 keys use the full address (/128), not a /64 prefix;
clients that rotate IPv6 addresses obtain separate buckets.
Behind a reverse proxy, this limits the proxy address unless a trusted
upstream preserves client source addresses. Redis RESP2 is plaintext: use
loopback, a private network, or a separate TLS tunnel. The default user's
ACL must allow EVAL, INCR, PTTL, and PEXPIRE. A server requiring AUTH makes
every call fail; the configured failure policy then applies to every request.
Eviction, failover, or external deletion
can reset counters; this is not a global consistency guarantee across
Redis data loss.

Run `make redis-rate-limit-e2e` with redis-server installed. The runner
starts its own loopback Redis and never silently skips. Two C processes
create separate pools and invoke the middleware with real TCP peer fds.
Their 40 attempts share seven admissions. The test also checks TTL,
expiry, namespaces, and failure policies. The normal unit target skips
only the live-Redis part when no test port is supplied.

### Session Middleware
Keeps per-client data in a signed cookie (HMAC-SHA256). `cwist_app_use_session()` sets the signing secret; the middleware loads the session into `req->session` before the handler and writes the cookie after it when the session changed. Both calls are needed: without the middleware `req->session` stays NULL and no cookie is sent.
```c
#include <cwist/net/http/session.h>

cwist_app_use_session(app, getenv("SESSION_SECRET")); /* NULL: random per start */
cwist_app_use(app, cwist_mw_session(app));

/* In a handler: */
const char *n = cwist_session_get(req->session, "visits");
char buf[16];
snprintf(buf, sizeof(buf), "%d", n ? atoi(n) + 1 : 1);
cwist_session_set(req->session, "visits", buf);
```
Register it before middleware that reads the session. The data is signed, not encrypted: the client can read it, so keep secrets server-side. The cookie name defaults to `cwist_session` (`cwist_app_set_session_name()`) and the lifetime to one day (`cwist_app_set_session_max_age()`). `cwist_session_invalidate()` removes the cookie.

### CORS Middleware
Cross-origin access is disabled by default. Allow one exact origin explicitly, or use `"*"` only for intentionally public resources. Matching `OPTIONS` preflight requests return 204 No Content, also on paths that have no `OPTIONS` route; disallowed origins receive no CORS headers.
```c
cwist_app_use(app, cwist_mw_cors_allow_origin("https://app.example.com"));
```
`cwist_mw_cors()` remains as the no-cross-origin compatibility entry point. Wildcard access requires the explicit `cwist_mw_cors_allow_origin("*")` opt-in.

For multiple origins, credentials, custom methods or headers, and preflight caching, use `cwist_mw_cors_config()`:
```c
cwist_middleware_func cwist_mw_cors_config(const char *const *allowed_origins, size_t origin_count,
                                           bool allow_credentials, const char *allowed_methods,
                                           const char *allowed_headers, int max_age_seconds);
```
`allowed_origins` must contain at least one non-empty origin string (`origin_count > 0`); all configuration strings are copied (and disowned under full-GC). Setting `allow_credentials` to `true` emits `Access-Control-Allow-Credentials: true` and rejects wildcard `"*"` origins per the Fetch specification. Pass `NULL` for `allowed_methods` or `allowed_headers` to use the standard defaults, and a negative `max_age_seconds` to select `86400`. Returns `NULL` on invalid configuration or when configuration slots are exhausted.

### Prometheus Metrics Middleware
Exposes a `/metrics` endpoint in Prometheus exposition format. Tracks request counts, latency histograms, and active connections. The registry and the TLS and pipelining counters are in memory shared by the worker processes (`CWIST_WORKERS`), so every scrape shows the totals of all workers, whichever worker answers it.
```c
#include <cwist/sys/app/middleware.h>
cwist_app_use(app, cwist_mw_metrics());
```

The registry behind the endpoint can also be updated directly (`cwist/sys/metrics/metrics.h`). `cwist_metric_set()` and `cwist_metric_observe()` take a `long double`, which has no portable representation outside C. `cwist_metric_set_f64()` and `cwist_metric_observe_f64()` take a `double` and behave the same way otherwise: the value is stored as `round(value * 1000)`, and a NaN, an infinity or an out-of-range value is ignored. They are lock-free and safe from any thread.
```c
void cwist_metric_set_f64(cwist_metrics_registry_t *reg, cwist_metric_id_t id, double value);
void cwist_metric_observe_f64(cwist_metrics_registry_t *reg, cwist_metric_id_t id, double value);

cwist_metric_set_f64(cwist_metrics_registry(), CWIST_METRIC_FLOW_WINDOW_HEALTH, 87.5);
```

### JWT Auth Middleware
Validates a `Bearer` token in the `Authorization` header using HMAC-SHA256. Responds with `401 Unauthorized` and short-circuits the chain on failure. Decoded claims are available to downstream handlers via `cwist_mw_jwt_get_claims()`.
```c
cwist_app_use(app, cwist_mw_jwt_auth("my-secret"));

// Inside a handler behind the middleware:
const cwist_jwt_claims *claims = cwist_mw_jwt_get_claims(req);
```
`secret` is a null-terminated string. It is copied, so the caller's buffer need not outlive the call. One copy is kept per distinct secret for the life of the process, and registering the same secret again returns the same middleware without allocating. At most eight distinct secrets can be registered in one process.

`cwist_jwt_claims_get(claims, key)` returns string claims only. `cwist_jwt_claims_json()` (`cwist/security/jwt/jwt.h`) returns the whole verified payload as a cJSON object, which also gives numbers, booleans, arrays and nested objects:
```c
const cJSON *cwist_jwt_claims_json(const cwist_jwt_claims *claims);

const cJSON *exp = cJSON_GetObjectItemCaseSensitive(cwist_jwt_claims_json(claims), "exp");
```
The object is borrowed until `cwist_jwt_claims_destroy()`, which for middleware claims happens when the chain returns to the JWT middleware. Do not modify or delete it; use `cJSON_Duplicate()` to keep a copy. It returns NULL when `claims` is NULL.

### Compression Middleware
Inspects `Accept-Encoding`, compresses the response body with a registered backend, and adds `Content-Encoding`. If no backend is registered when the middleware is created, it registers the built-in ones: brotli, zstd, gzip and deflate, preferred in that order when the client rates them equally. To use your own set, call `cwist_compress_register_backend()` before `cwist_mw_compress()`. Only compresses bodies at or above `min_body_size` bytes. A response deferred with `cwist_async_defer()` is sent uncompressed: it belongs to its completion once the handler defers it.
```c
cwist_app_use(app, cwist_mw_compress(1024)); /* compress responses >= 1 KiB */
```

### OpenTelemetry Tracing Middleware
*Headers:* `<cwist/sys/app/middleware.h>`, `<cwist/sys/app/otel.h>`

Records one `SERVER` span per request covering the rest of the middleware chain (method, path, status, and start/end time) and exports batches as OTLP/HTTP JSON from a background thread in each worker process. Incoming requests with a valid W3C `traceparent` header continue the caller's trace; otherwise a new trace starts. Export is fail-open: a full queue drops the oldest span and a failed export drops the batch without slowing or failing requests. There is one exporter per process; the first `cwist_mw_otel_trace()` call fixes its configuration and later calls return the same middleware.
```c
typedef struct {
    const char *endpoint;     /* OTLP/HTTP traces URL; default "http://localhost:4318/v1/traces" */
    const char *service_name; /* service.name attribute; default "cwist" */
    size_t queue_cap;         /* Spans buffered per process; default 512 */
    size_t batch_size;        /* Spans per export request; default 64 */
} cwist_otel_cfg_t;

cwist_middleware_func cwist_mw_otel_trace(const cwist_otel_cfg_t *cfg);
const char *cwist_mw_otel_get_trace_id(const cwist_http_request *req);
cwist_error_t cwist_otel_set_header(const char *name, const char *value);
```
`cwist_mw_otel_get_trace_id()` returns the 32 lowercase hex characters of the active request span's trace ID, or `NULL` when `req` is not running behind the middleware on the calling thread.

`cwist_otel_set_header()` (declared in `<cwist/sys/app/otel.h>`) attaches or updates a custom HTTP header sent on OTLP/HTTP span exports, such as collector authentication (`"Authorization"`, `"Bearer <token>"`) or tenant routing headers. It may be called before or after `cwist_mw_otel_trace()`. Names and values are validated against CR/LF and control-character injection (and `:` in header names); passing `NULL` for `value` removes any previously configured header with `name`. Stored strings are disowned under full-GC mode and freed on process shutdown. Returns `CWIST_SUCCESS` on success, `CWIST_ERROR_INVALID_PARAM` on invalid input, or `CWIST_ERROR_NOMEM` on allocation failure.

## Creating Custom Middleware
A middleware is a function that takes `req`, `res`, and a `next` callback.

**Thread-Safety Note**: Middlewares are executed in a multithreaded environment. Any access to shared resources must be synchronized.

```c
static pthread_mutex_t count_mutex = PTHREAD_MUTEX_INITIALIZER;
static int total_requests = 0;

void my_middleware(cwist_http_request *req, cwist_http_response *res, cwist_handler_func next) {
    pthread_mutex_lock(&count_mutex);
    total_requests++;
    pthread_mutex_unlock(&count_mutex);
    
    next(req, res);
}
```


