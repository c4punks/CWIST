/** @file middleware.h
 * @brief middleware.h interface.
 */
#ifndef __CWIST_MIDDLEWARE_H__
#define __CWIST_MIDDLEWARE_H__

#include <cwist/app.h>
#include <cwist/sys/app/waf.h>

/**
 * @brief Request ID middleware factory.
 * @param header_name NULL or "X-Request-Id".
 * @return Middleware function, or NULL for an unsupported custom header name.
 */
cwist_middleware_func cwist_mw_request_id(const char *header_name);

/** @brief Access log middleware output formats. */
typedef enum { CWIST_LOG_COMMON, CWIST_LOG_COMBINED, CWIST_LOG_JSON } cwist_log_format_t;

/**
 * @brief Access log middleware factory.
 */
cwist_middleware_func cwist_mw_access_log(cwist_log_format_t format);

/**
 * @brief Per-IP token-bucket rate limiter middleware, shared by the workers
 *        of one server (see cwist/sys/app/middleware.h).
 */
cwist_middleware_func cwist_mw_rate_limit_ip(int requests_per_minute);

#endif
