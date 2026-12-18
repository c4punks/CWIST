/**
 * @file session.h
 * @brief Signed client-side session cookie API.
 */

#ifndef __CWIST_SESSION_H__
#define __CWIST_SESSION_H__

#include <cwist/net/http/http.h>
#include <cwist/sys/app/app.h>
#include <cwist/query.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Opaque session handle attached to a request.
 */
typedef struct cwist_session cwist_session_t;

/**
 * @brief Set the signing secret for the app's sessions.
 *
 * If secret is NULL, a random secret is generated. The secret is copied.
 *
 * This only configures sessions. Requests get req->session, and the cookie
 * is written, once the session middleware is in the chain:
 * @code
 * cwist_app_use_session(app, secret);
 * cwist_app_use(app, cwist_mw_session(app));
 * @endcode
 * Register the middleware before middleware that reads the session.
 *
 * @param app    Application context.
 * @param secret HMAC-SHA256 secret (at least 32 bytes recommended).
 * @return 0 on success, -1 on failure.
 */
int cwist_app_use_session(cwist_app *app, const char *secret);

/**
 * @brief Set session cookie name. Defaults to "cwist_session".
 */
void cwist_app_set_session_name(cwist_app *app, const char *name);

/**
 * @brief Set session lifetime in seconds. Defaults to 86400 (1 day).
 * The expiry is authenticated in the cookie and enforced by the server.
 */
void cwist_app_set_session_max_age(cwist_app *app, int seconds);

/**
 * @brief Load or create a session for the current request.
 *
 * Usually called automatically by the session middleware. Handlers can call
 * this if they need session access without the middleware.
 */
cwist_session_t *cwist_session_start(cwist_app *app, cwist_http_request *req,
                                     cwist_http_response *res);

/**
 * @brief Get a session value by key.
 * @return Pointer to value, or NULL if missing.
 */
const char *cwist_session_get(cwist_session_t *session, const char *key);

/**
 * @brief Set a session value. Value is copied.
 * @return 0 on success, -1 on failure.
 */
int cwist_session_set(cwist_session_t *session, const char *key, const char *value);

/**
 * @brief Delete a session key.
 */
void cwist_session_delete(cwist_session_t *session, const char *key);

/**
 * @brief Persist the session to the response cookie.
 *
 * The session middleware calls this automatically after the handler. If you
 * are not using the middleware, call it before sending the response.
 * A session that was not modified (no set, delete or invalidate) writes no
 * Set-Cookie. An invalidated session's cookie is removed with the same Path,
 * HttpOnly, Secure and SameSite attributes it was issued with.
 * Returns -1 without setting a cookie when the signed session would make the
 * cookie's name and value exceed 4096 bytes, which browsers silently drop;
 * keep large data server-side and store only a reference in the session.
 */
int cwist_session_commit(cwist_session_t *session, cwist_http_response *res);

/**
 * @brief Mark the session for destruction (clears cookie on commit).
 */
void cwist_session_invalidate(cwist_session_t *session);

/**
 * @brief Take the session of a request away from the request.
 *
 * cwist_session_start() stores the session in the request, and
 * cwist_http_request_destroy() destroys it with the request. This call
 * clears that link and returns the session, so a caller that needs the
 * session for longer than the request (a language binding whose session
 * object the handler may keep, or a job that finishes after the response)
 * owns it instead.
 *
 * Ownership: the caller owns the returned session and must release it with
 * cwist_session_destroy(), exactly once.
 *
 * What changes for the request: it has no session afterwards. The session
 * middleware commits only the session the request still holds, so it writes
 * no cookie for a detached one; call cwist_session_commit() with the
 * response yourself, before the response is sent, if the changes must reach
 * the client. The flash helpers work through the request's session and do
 * nothing for the rest of this request. A second cwist_session_start() on
 * the request creates a new, independent session.
 *
 * Lifetime: the session keeps a pointer to the app that started it (the
 * signing secret and cookie settings are read by cwist_session_commit()),
 * so it must be destroyed before cwist_app_destroy(). It does not refer to
 * the request any more.
 *
 * Thread safety: call it on the thread that is handling the request. A
 * session is not synchronized: after the detach it may be used from another
 * thread, by one thread at a time.
 *
 * @param req Request whose session to take.
 * @return The session, or NULL when @p req is NULL or has no session.
 */
cwist_session_t *cwist_session_detach(cwist_http_request *req);

/**
 * @brief Destroy a session handle and its data.
 */
void cwist_session_destroy(cwist_session_t *session);

/**
 * @brief Session middleware factory.
 *
 * For each request it loads the session from the cookie, or starts an empty
 * one, into req->session, runs the rest of the chain, then writes the cookie
 * when the session changed. Without a secret set by cwist_app_use_session()
 * it generates a random one, so sessions do not survive a restart and are
 * not shared between hosts.
 */
cwist_middleware_func cwist_mw_session(cwist_app *app);

#ifdef __cplusplus
}
#endif

#endif /* __CWIST_SESSION_H__ */
