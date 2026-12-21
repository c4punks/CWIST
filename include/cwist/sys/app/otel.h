/**
 * @file otel.h
 * @brief OpenTelemetry OTLP/HTTP exporter configuration helpers.
 */

#ifndef __CWIST_OTEL_H__
#define __CWIST_OTEL_H__

#include <cwist/sys/app/middleware.h>
#include <cwist/sys/err/cwist_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Attach or update a custom HTTP header sent on OTLP/HTTP span exports.
 *
 * Useful for collector authentication (for example
 * `cwist_otel_set_header("Authorization", "Bearer <token>")`) or tenant
 * routing headers. Header names and values are validated against CR/LF and
 * control-character injection. Passing NULL for @p value removes any
 * previously configured header with @p name.
 *
 * May be called before or after cwist_mw_otel_trace(). Stored strings are
 * disowned under full-GC mode and freed on process shutdown.
 *
 * @param name  HTTP header field name (non-empty token without CR/LF or ':').
 * @param value HTTP header field value (without CR/LF), or NULL to remove.
 * @return CWIST_SUCCESS on success, CWIST_ERROR_INVALID_PARAM on invalid
 *         input, or CWIST_ERROR_NOMEM on allocation failure.
 */
cwist_error_t cwist_otel_set_header(const char *name, const char *value);

#ifdef __cplusplus
}
#endif

#endif /* __CWIST_OTEL_H__ */
