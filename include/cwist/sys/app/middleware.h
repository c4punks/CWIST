/**
 * @file middleware.h
 * @brief Built-in middleware factories.
 */

#ifndef __CWIST_MIDDLEWARE_H__
#define __CWIST_MIDDLEWARE_H__

#include <cwist/sys/app/app.h>
#include <cwist/sys/app/waf.h>
#include <cwist/security/jwt/jwt.h>
#include <cwist/net/redis/cwist_redis.h>
#include <stdbool.h>

/**
 * @brief Request ID middleware.
 * @param header_name NULL or "X-Request-Id".
 * @return Middleware function, or NULL for an unsupported custom header name.
 */
cwist_middleware_func cwist_mw_request_id(const char *header_name);

/** @brief Access log middleware output formats. */
typedef enum { CWIST_LOG_COMMON, CWIST_LOG_COMBINED, CWIST_LOG_JSON } cwist_log_format_t;

/** @brief Access log middleware factory. */
cwist_middleware_func cwist_mw_access_log(cwist_log_format_t format);

/**
 * @brief Per-IP token-bucket rate limiter middleware.
 *
 * Each client IP (IPv6 grouped by /64) gets a bucket of @p requests_per_minute
 * tokens that refills continuously at that rate, so a client may burst up to
 * the limit and then sends at the refill rate. Over the limit the reply is
 * 429 with Retry-After. The buckets are shared by the worker processes of
 * one cwist_app_listen() (CWIST_WORKERS), so the limit applies to the whole
 * server process group; separate server processes or hosts each have their
 * own limit, see cwist_mw_rate_limit_ip_redis() for one shared limit.
 * At most 1024 clients are tracked; past that the least recently seen one is
 * dropped.
 */
cwist_middleware_func cwist_mw_rate_limit_ip(int requests_per_minute);

/** @brief Redis-backed rate limiter configuration. Strings are copied. */
typedef struct {
    cwist_redis_pool_t *pool; /**< Borrowed; must outlive all middleware calls. */
    int requests_per_minute; /**< Positive shared limit per IP and window. */
    const char *key_prefix;  /**< Default "cwist:rl:"; at most 128 bytes. */
    unsigned timeout_ms;    /**< Total Redis I/O budget; zero selects 50 ms, max 60000. */
    bool fail_closed;        /**< False: allow on backend error; true: return 503. */
} cwist_rate_limit_redis_cfg_t;

/**
 * @brief Shared per-IP 60-second window using one atomic Redis Lua command.
 *
 * Uses the socket peer, never forwarded headers. A rejected request returns
 * 429 with Retry-After set to the seconds left in the window. Backend errors and missing peer addresses follow
 * fail_closed. The first backend failure per configuration in each process
 * writes its error code and policy to stderr (no keys or credentials).
 * No local fallback counter is used. Requests do not extend TTL.
 * Use a dedicated pool on DB 0, with the default user and no AUTH.
 *
 * Create the pool separately in every serving process after fork.
 * Pool creation and DNS are blocking; timeout_ms bounds request-time pool wait and I/O.
 * Use cwist_app_listen_ex() with one worker or CWIST_WORKERS=1, so the
 * application listener does not fork the initialized pool.
 * Do not destroy the pool while calls may still run. Eight distinct immutable
 * configurations are supported per process; equal configurations reuse a slot.
 * @return Middleware, or NULL for invalid configuration or exhausted slots.
 */
cwist_middleware_func cwist_mw_rate_limit_ip_redis(const cwist_rate_limit_redis_cfg_t *cfg);

/** @brief Reset the process-local IP table; Redis configs and keys are unchanged. */
void cwist_mw_rate_limit_reset(void);

/** @brief Prometheus metrics collection middleware. */
cwist_middleware_func cwist_mw_metrics(void);

/**
 * @brief Same-origin-only middleware with no cross-origin access by default.
 *
 * This compatibility entry point emits no Access-Control-Allow-Origin header.
 * Use cwist_mw_cors_allow_origin() to opt in to a specific origin or "*".
 */
cwist_middleware_func cwist_mw_cors(void);

/**
 * @brief Allow one exact Origin, or every origin when @p allowed_origin is "*".
 *
 * Matching requests receive CORS headers and valid preflights return 204.
 * Disallowed origins receive no CORS headers and continue through the chain.
 * The origin string is copied. Sixteen distinct configurations are supported.
 */
cwist_middleware_func cwist_mw_cors_allow_origin(const char *allowed_origin);

/**
 * @brief Configure CORS with an explicit origin allowlist, credentials flag,
 *        allowed methods/headers, and preflight max-age.
 *
 * All configuration strings are copied and disowned under full-GC. Wildcard
 * `"*"` is rejected when @p allow_credentials is true (Fetch specification).
 * Passing NULL for @p allowed_methods or @p allowed_headers selects the
 * standard defaults; passing a negative @p max_age_seconds selects 86400.
 *
 * @param allowed_origins   Array of allowed origin strings (non-NULL, non-empty).
 * @param origin_count      Number of entries in @p allowed_origins (must be > 0).
 * @param allow_credentials Emit Access-Control-Allow-Credentials: true when true.
 * @param allowed_methods   Optional Access-Control-Allow-Methods header value.
 * @param allowed_headers   Optional Access-Control-Allow-Headers header value.
 * @param max_age_seconds   Preflight cache lifetime in seconds (< 0 for 86400).
 * @return Middleware function pointer, or NULL on invalid config or exhausted slots.
 */
cwist_middleware_func cwist_mw_cors_config(const char *const *allowed_origins, size_t origin_count,
                                           bool allow_credentials, const char *allowed_methods,
                                           const char *allowed_headers, int max_age_seconds);

/**
 * @brief JWT authentication middleware factory.
 *
 * Reads the Authorization header, expects "Bearer <token>".
 * On success the decoded claims are available via cwist_mw_jwt_get_claims().
 * On failure responds with 401 Unauthorized and short-circuits the chain.
 *
 * The secret is copied: the caller's buffer need not outlive this call.
 * One copy is kept per distinct secret for the life of the process (the
 * returned function may stay installed in an app that long), and a call
 * with a secret that is already registered returns the same function
 * without allocating, so repeated calls do not grow memory. The copies are
 * never released. Thread-safe.
 *
 * @param secret HMAC-SHA256 signing secret (null-terminated).
 * @return Middleware function pointer, or NULL when @p secret is NULL or
 *         empty, eight distinct secrets are already registered in this
 *         process, or the copy cannot be allocated. Secrets shorter than 32
 *         bytes are accepted with a warning (RFC 7518 section 3.2 asks for
 *         at least 256 bits).
 */
cwist_middleware_func cwist_mw_jwt_auth(const char *secret);

/**
 * @brief Response compression middleware factory.
 *
 * Inspects Accept-Encoding, compresses the response body using a registered
 * backend, and adds the Content-Encoding header.
 *
 * @param min_body_size Minimum uncompressed body size (bytes) to trigger compression.
 * @return Middleware function pointer.
 */
cwist_middleware_func cwist_mw_compress(size_t min_body_size);

/** Create compression middleware with an independent threshold per registration. */
cwist_middleware_func_ex cwist_mw_compress_ex(size_t min_body_size, void **user_ctx,
                                              cwist_middleware_ctx_destroy_func *destroy);

/**
 * @brief Retrieve JWT claims stored by cwist_mw_jwt_auth from a request.
 *
 * Only valid inside a handler that sits behind the JWT middleware, on the
 * thread running that request's middleware chain; the claims are released
 * when the chain returns to the middleware.
 *
 * @param req The current HTTP request.
 * @return Read-only pointer to the claims, or NULL if not authenticated.
 */
const cwist_jwt_claims *cwist_mw_jwt_get_claims(const cwist_http_request *req);

/* ---- OpenTelemetry tracing middleware ------------------------------------ */

/**
 * @brief Configuration for cwist_mw_otel_trace().
 *
 * Every field is optional (NULL / 0 selects the default); the strings are
 * copied.
 */
typedef struct {
    const char *endpoint;     /**< OTLP/HTTP traces URL.
                               *   Default: "http://localhost:4318/v1/traces". */
    const char *service_name; /**< Resource attribute service.name. Default: "cwist". */
    size_t queue_cap;         /**< Spans buffered per process. Default: 512. */
    size_t batch_size;        /**< Spans per export request. Default: 64. */
} cwist_otel_cfg_t;

/**
 * @brief OpenTelemetry tracing middleware.
 *
 * Records one SERVER span per request covering the rest of the chain, with
 * the method, path, status and start/end time, and exports the spans to the
 * collector as OTLP/HTTP JSON from a background thread in each worker
 * process.  A valid W3C @c traceparent header makes the span a child of the
 * caller's span; otherwise a new trace starts.
 *
 * Export is fail-open: a full queue drops its oldest span and a failed export
 * drops the batch; requests are never slowed or failed by the collector.
 *
 * There is one exporter per process: the first call fixes the configuration
 * and later calls return the same middleware.
 *
 * @param cfg Exporter configuration, or NULL for the defaults.
 * @return The middleware, or NULL when memory could not be had.
 */
cwist_middleware_func cwist_mw_otel_trace(const cwist_otel_cfg_t *cfg);

/**
 * @brief Trace id of the span cwist_mw_otel_trace() opened for @p req.
 *
 * @param req The current request.
 * @return 32 lowercase hex characters (the caller's trace id when the request
 *         carried a valid @c traceparent, a fresh one otherwise), or NULL when
 *         @p req is not running behind the middleware on this thread.
 */
const char *cwist_mw_otel_get_trace_id(const cwist_http_request *req);

#endif
