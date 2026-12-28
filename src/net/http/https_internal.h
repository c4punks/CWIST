#ifndef CWIST_NET_HTTP_HTTPS_INTERNAL_H
#define CWIST_NET_HTTP_HTTPS_INTERNAL_H

#include <cwist/net/http/https.h>

/* Rebuild the main and SNI contexts for new application settings. The public
 * context and its installed security policy survive the change. */
cwist_error_t cwist_https_reconfigure_context(cwist_https_context *ctx, const char *cert_path,
                                              const char *key_path, cwist_https_options options,
                                              const cwist_app *app);

#endif
