/** @file ech.h
 * @brief ech.h interface.
 */
#ifndef __CWIST_ECH_H__
#define __CWIST_ECH_H__

#include <cwist/sys/app/app.h>
#include <cwist/sys/err/cwist_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Ask for Encrypted Client Hello (ECH) on the application's TLS context.
 *
 * ECH is not available in the TLS libraries CWIST builds against (the
 * vendored BoringSSL build and the mbedTLS backend define no
 * SSL_OP_ENABLE_ECH), so on those builds this call enables nothing and
 * returns CWIST_FAILURE. On a TLS library that defines the option, the call
 * sets it on the context created by cwist_app_use_https(), which must have
 * been called first. No ECH key or ECHConfig is loaded on any build.
 *
 * @param app     Application to configure.
 * @param ech_key Not read.
 * @param ech_dir Not read.
 * @return cwist_error_t with err_i16 == 0 when the option was set;
 *         CWIST_ERROR_INVALID_PARAM when @p app is NULL; CWIST_FAILURE when
 *         nothing was enabled (no ECH option in the TLS library, or no TLS
 *         context yet).
 */
cwist_error_t cwist_app_use_ech(cwist_app *app, const char *ech_key, const char *ech_dir);

#ifdef __cplusplus
}
#endif

#endif
