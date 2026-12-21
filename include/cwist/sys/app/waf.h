/** @file waf.h @brief Deterministic request firewall and output sanitization. */
#ifndef __CWIST_WAF_H__
#define __CWIST_WAF_H__

#include <stdbool.h>
#include <stddef.h>
#include <cwist/sys/app/app.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Signature-based request screening middleware.
 *
 * Screens the decoded path and query, header names, URL-encoded form bodies,
 * every body whose Content-Type is not known opaque binary (scanned raw and
 * with JSON string escapes decoded), and multipart part names, file names,
 * and non-binary fields. Opaque binary bodies (images, audio, video, fonts,
 * archives, octet-stream, protobuf/gRPC) are passed to the handler unscanned
 * and are bounded by the body size limit instead. Whitespace runs and SQL
 * block comments are matched as one space. A rejected request gets 400.
 *
 * WAF-lite is a best-effort tripwire, not a security boundary: handlers must
 * still use parameterized queries and escape output (cwist_sanitize_html()).
 */
cwist_middleware_func cwist_mw_waf_lite(void);
bool cwist_waf_is_safe(const char *input, size_t length);
char *cwist_sanitize_html(const char *input);

/**
 * @brief Register a custom case-insensitive WAF signature pattern.
 *
 * Patterns are normalized (lowercased, whitespace collapsed) and compiled
 * into the WAF Aho-Corasick automaton under a lock. Duplicate patterns succeed
 * without growing the table.
 *
 * @param pattern Non-empty ASCII signature string.
 * @return 0 on success, or -1 on invalid input, capacity exhaustion, or OOM.
 */
int cwist_waf_add_rule(const char *pattern);

/**
 * @brief Toggle WAF audit (detect-only) mode.
 *
 * When @p audit_only is true, flagged requests are logged and marked with
 * `X-WAF-Audit: flagged` instead of being blocked.
 *
 * @param audit_only true for detect-only mode, false for blocking mode.
 */
void cwist_waf_set_audit_mode(bool audit_only);

#ifdef __cplusplus
}
#endif
#endif
