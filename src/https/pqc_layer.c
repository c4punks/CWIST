/**
 * @file pqc_layer.c
 * @brief Post-Quantum Cryptography (PQC) TLS layer facade.
 *
 * Internal-only file. No application code should include this.
 */

#include <cwist/sys/app/app.h>
#include <cwist/core/log.h>
#include <openssl/ssl.h>
#include <string.h>

/**
 * @brief Snapshot PQC settings from an application context without retaining
 *        a borrowed cwist_app pointer.
 */
void cwist_tls_get_pqc_config(const cwist_app *app, bool *out_enabled, const char **out_groups) {
    bool enabled = app && app->pqc_layer_enabled;
    if (out_enabled) *out_enabled = enabled;
    if (out_groups) *out_groups = enabled ? app->tls_groups : NULL;
}

/**
 * @brief Apply PQC hybrid key exchange settings to an SSL context.
 * @param enabled True when the PQC layer is enabled.
 * @param groups Optional colon-separated TLS groups list (NULL uses default).
 * @param ctx OpenSSL/BoringSSL SSL_CTX to mutate.
 * @return true when PQC was applied or not needed; false on failure.
 */
bool cwist_tls_apply_pqc_config(bool enabled, const char *groups, SSL_CTX *ctx) {
    if (!ctx) return false;

    if (!enabled) return true;

#ifdef CWIST_TLS_MBEDTLS
    (void)groups;
    /* mbedTLS 3.6 LTS has no hybrid post-quantum key exchange (X25519MLKEM768
     * is BoringSSL-only): fail closed when PQC was explicitly requested so
     * callers never silently serve classical-only key exchange. */
    CWIST_LOG_ERROR("PQC layer: mbedTLS backend does not support hybrid post-quantum "
                    "key exchange");
    return false;
#else
    if (!groups) {
        groups = "X25519MLKEM768:X25519:P-256";
    }

    if (SSL_CTX_set1_groups_list(ctx, groups) != 1) {
        CWIST_LOG_ERROR("PQC layer rejected hybrid TLS groups: %s", groups);
        return false;
    }

    if (SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) != 1) {
        CWIST_LOG_ERROR("PQC layer requires TLS 1.3");
        return false;
    }

    SSL_CTX_set_options(ctx, SSL_OP_NO_TLSv1 | SSL_OP_NO_TLSv1_1 | SSL_OP_NO_TLSv1_2);

    CWIST_LOG_INFO("PQC Layer enabled: groups=%s protocol=TLS1.3", groups);

    return true;
#endif
}

/**
 * @brief Apply PQC hybrid key exchange settings to an SSL context.
 * @param app Application context containing PQC configuration.
 * @param ctx OpenSSL/BoringSSL SSL_CTX to mutate.
 * @return true when PQC was applied or not needed; false on failure.
 */
bool cwist_tls_apply_pqc_layer(cwist_app *app, SSL_CTX *ctx) {
    bool enabled = false;
    const char *groups = NULL;
    cwist_tls_get_pqc_config(app, &enabled, &groups);
    return cwist_tls_apply_pqc_config(enabled, groups, ctx);
}
