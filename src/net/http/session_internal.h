#ifndef CWIST_NET_HTTP_SESSION_INTERNAL_H
#define CWIST_NET_HTTP_SESSION_INTERNAL_H

/* Library-internal session hooks; not part of the public API. */

#include <stddef.h>

struct cwist_app;
struct cwist_session;

/** Return the loaded session's stable ID (__cwist_jti), or NULL if none. */
const char *cwist_session_internal_id(const struct cwist_session *session);

/** Return a cwist_strdup() copy of @p app->session_secret, or NULL if unset. */
char *cwist_session_internal_dup_secret(const struct cwist_app *app);

/** Return a cwist_strdup() copy of @p app->session_name, or NULL if unset. */
char *cwist_session_internal_dup_name(const struct cwist_app *app);

/** Drop every revocation recorded for @p app (called by cwist_app_destroy). */
void cwist_session_app_destroy(struct cwist_app *app);

/** Number of revocations currently held, expired ones included until pruned. */
size_t cwist_session_revocation_count(void);

/**
 * Set the revocation-set cap; 0 restores the built-in default
 * (CWIST_SESSION_REVOCATION_MAX). Returns the previous cap. Used by tests.
 */
size_t cwist_session_revocation_set_max(size_t max_entries);

#endif
