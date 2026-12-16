/** @file ech.c
 * @brief ech.c interface.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cwist/security/tls/ech.h>
#include <cwist/sys/err/cwist_err.h>
#include <openssl/ssl.h>
#include <openssl/opensslv.h>
#include <stdio.h>

/** @brief Ask for ECH (Encrypted Client Hello) on an application's TLS context.
 *
 * Sets SSL_OP_ENABLE_ECH on the application's SSL context when the TLS
 * library defines that option (an OpenSSL 3.2 or newer build with ECH).
 * The TLS libraries CWIST builds against (the vendored BoringSSL and the
 * mbedTLS backend) do not define it, so on those builds the call changes
 * nothing and fails. No ECH key or ECHConfig is loaded on any build: the
 * ech_key and ech_dir arguments are not read.
 *
 * @param app     Application whose SSL context is configured. Must not be
 *                NULL.
 * @param ech_key Not read.
 * @param ech_dir Not read.
 * @retval CWIST_ERROR_INVALID_PARAM @p app is NULL.
 * @retval CWIST_FAILURE Nothing was enabled: the TLS library has no ECH
 *         option, or the application has no TLS context yet.
 * @retval 0 The ECH option was set on the TLS context.
 */
cwist_error_t cwist_app_use_ech(cwist_app *app, const char *ech_key, const char *ech_dir) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    (void)ech_key;
    (void)ech_dir;
    if (!app) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    /* Reporting success here would tell the caller ECH is on when the
     * ClientHello is still sent in the clear. */
    err.error.err_i16 = CWIST_FAILURE;
#if defined(SSL_OP_ENABLE_ECH) && OPENSSL_VERSION_NUMBER >= 0x30200000L
    if (app->ssl_ctx && app->ssl_ctx->ctx) {
        SSL_CTX_set_options(app->ssl_ctx->ctx, SSL_OP_ENABLE_ECH);
        err.error.err_i16 = 0;
    }
#endif
    return err;
}
