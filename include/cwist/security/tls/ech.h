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
 * @brief Enable Encrypted Client Hello (ECH) on the application's TLS context.
 *
 * On BoringSSL builds, loads the HPKE private key from @p ech_key and one or
 * more serialized ECHConfig files from @p ech_dir (which may be a single
 * ECHConfig/ECHConfigList file or a directory of `.ech` / `.echconfig` / `.bin`
 * files), then installs them on the context created by cwist_app_use_https()
 * via SSL_ECH_KEYS_add() + SSL_CTX_set1_ech_keys().
 *
 * On builds without server-side ECH support (such as the mbedTLS backend),
 * this call enables nothing and fails closed with CWIST_FAILURE.
 *
 * @param app     Application to configure (cwist_app_use_https() must have been called).
 * @param ech_key Path to the raw HPKE private key file (32-byte X25519 or P-256 scalar).
 * @param ech_dir Path to a serialized ECHConfig/ECHConfigList file or directory.
 * @return cwist_error_t with err_i16 == 0 when ECH keys were installed;
 *         CWIST_ERROR_INVALID_PARAM when @p app is NULL; CWIST_FAILURE on
 *         missing TLS context, invalid/unreadable files, or unsupported backend.
 */
cwist_error_t cwist_app_use_ech(cwist_app *app, const char *ech_key, const char *ech_dir);

#ifdef __cplusplus
}
#endif

#endif
