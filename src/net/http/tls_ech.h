/**
 * @file tls_ech.h
 * @brief Encrypted Client Hello (ECH) keys of an HTTPS context.
 *
 * Internal. Implemented in https.c.
 */

#ifndef CWIST_NET_HTTP_TLS_ECH_H
#define CWIST_NET_HTTP_TLS_ECH_H

#include <cwist/net/http/https.h>
#include <openssl/ssl.h>
#include <stdbool.h>

#if defined(OPENSSL_IS_BORINGSSL) && !defined(CWIST_TLS_MBEDTLS)
/**
 * Install @p keys on the live SSL_CTX of @p ctx and keep a reference to them,
 * so that cwist_https_reload_context() installs them on the replacement too.
 * Returns false, with the previous keys still in place, when @p ctx has no
 * SSL_CTX or BoringSSL refuses @p keys. The caller keeps its own reference.
 */
bool cwist_https_set_ech_keys(cwist_https_context *ctx, SSL_ECH_KEYS *keys);
#endif

#endif /* CWIST_NET_HTTP_TLS_ECH_H */
