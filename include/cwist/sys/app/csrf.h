/**
 * @file csrf.h
 * @brief CSRF protection via double-submit cookie pattern.
 */

#ifndef __CWIST_CSRF_H__
#define __CWIST_CSRF_H__

#include <cwist/sys/app/app.h>
#include <cwist/net/http/http.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief CSRF middleware factory.
 *
 * On safe requests (GET/HEAD/OPTIONS) a `csrf_token` cookie is issued if
 * missing. On unsafe requests the `X-CSRF-Token` header, `_csrf` form field,
 * or URL-encoded `_csrf` / `csrf_token` form field must match the cookie
 * value. Query-string tokens are not accepted because URLs leak easily.
 *
 * Tokens are signed with the app's session secret. Without one, a random key
 * is created when this function is called; create the middleware before the
 * server starts (and forks workers) so all workers share it. That key changes
 * on every restart, invalidating issued tokens, so configure a fixed secret
 * with cwist_app_use_session(app, secret) when tokens must survive restarts.
 *
 * @param app Application context.
 * @return Middleware function pointer.
 */
cwist_middleware_func cwist_mw_csrf(cwist_app *app);

/**
 * @brief Get the CSRF token for the current request.
 *
 * Useful for rendering forms or meta tags. Returns NULL if the middleware
 * has not yet populated the token.
 *
 * @param req Current request.
 * @return Token string, or NULL.
 */
const char *cwist_csrf_token(cwist_http_request *req);

/**
 * @brief Generate a fresh signed CSRF token, update @p req, and set the cookie
 *        on @p res.
 *
 * Useful after authentication or privilege changes to rotate the double-submit
 * CSRF token. Scans all Cookie header nodes when deriving the session binding.
 *
 * @param req Current request (updated so cwist_csrf_token(req) returns the new token).
 * @param res Outgoing response that receives the Set-Cookie header.
 * @return CWIST_ERR_INT16 with err_i16 == 0 on success, or negative errno on failure.
 */
cwist_error_t cwist_csrf_rotate_token(cwist_http_request *req, cwist_http_response *res);

#ifdef __cplusplus
}
#endif

#endif /* __CWIST_CSRF_H__ */
