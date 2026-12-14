#ifndef CWIST_HTTP3_GLOBAL_H
#define CWIST_HTTP3_GLOBAL_H

#include <cwist/core/sstring/sstring.h>
#include <cwist/net/http/http.h>

cwist_sstring *cwist_http_client_ip_from_sockaddr(const struct sockaddr *addr);
cwist_sstring *cwist_http3_request_client_ip(const cwist_http_request *req);

void cwist_h3_global_acquire(void);
void cwist_h3_global_release(void);

struct cwist_http3_context;
/**
 * Apply a key-exchange group list (BoringSSL syntax) to the context's
 * SSL_CTX and keep it for cwist_http3_reload_context(). Call before the
 * server loop accepts connections. Returns 0, or -1 when rejected.
 */
int cwist_http3_internal_set_tls_groups(struct cwist_http3_context *ctx, const char *groups);

struct lsquic_engine_settings;
/**
 * Fill @p settings with the lsquic server engine settings that
 * cwist_http3_server_loop() uses for @p ctx (timeouts converted to lsquic's
 * units, migration, flow control, WebTransport). Exposed for tests.
 */
void cwist_http3_internal_engine_settings(const struct cwist_http3_context *ctx,
                                          struct lsquic_engine_settings *settings);

#endif
