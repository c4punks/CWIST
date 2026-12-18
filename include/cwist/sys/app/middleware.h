/**
 * @file middleware.h
 * @brief Built-in middleware factories.
 */

#ifndef __CWIST_MIDDLEWARE_H__
#define __CWIST_MIDDLEWARE_H__

#include <cwist/sys/app/app.h>
#include <cwist/sys/app/waf.h>
#include <cwist/security/jwt/jwt.h>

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

/** @brief Reset the internal rate-limit IP bucket table (test helper). */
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
 * The origin string is copied. Eight distinct configurations are supported.
 */
cwist_middleware_func cwist_mw_cors_allow_origin(const char *allowed_origin);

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

#endif
