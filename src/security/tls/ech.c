/** @file ech.c
 * @brief Encrypted Client Hello (ECH) configuration for CWIST HTTPS apps.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cwist/security/tls/ech.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/sys/err/cwist_err.h>
#include <openssl/ssl.h>
#include <openssl/opensslv.h>
#include <openssl/crypto.h>
#if defined(OPENSSL_IS_BORINGSSL) && !defined(CWIST_TLS_MBEDTLS)
#include <openssl/hpke.h>
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(OPENSSL_IS_BORINGSSL) && !defined(CWIST_TLS_MBEDTLS)

#define CWIST_ECH_MAX_FILE_BYTES 16384U

static bool cwist_ech_path_is_safe(const char *path) {
    if (!path || !*path) return false;
    size_t len = strlen(path);
    if (len >= PATH_MAX) return false;
    /* Reject directory traversal components (".."). */
    const char *p = path;
    while (*p) {
        if (p[0] == '.' && p[1] == '.' && (p[2] == '\0' || p[2] == '/') &&
            (p == path || p[-1] == '/')) {
            return false;
        }
        p++;
    }
    return true;
}

static bool cwist_ech_read_fd(int fd, uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    if (fd < 0) return false;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    if (st.st_size <= 0 || (uint64_t)st.st_size > CWIST_ECH_MAX_FILE_BYTES) return false;

    size_t sz = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)cwist_alloc(sz);
    if (!buf) return false;

    size_t total = 0;
    while (total < sz) {
        ssize_t n = read(fd, buf + total, sz - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            OPENSSL_cleanse(buf, sz);
            cwist_free(buf);
            return false;
        }
        if (n == 0) {
            OPENSSL_cleanse(buf, sz);
            cwist_free(buf);
            return false;
        }
        total += (size_t)n;
    }

    *out_buf = buf;
    *out_len = sz;
    return true;
}

static bool cwist_ech_read_file(const char *path, uint8_t **out_buf, size_t *out_len) {
    *out_buf = NULL;
    *out_len = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = cwist_ech_read_fd(fd, out_buf, out_len);
    close(fd);
    return ok;
}

static const EVP_HPKE_KEM *cwist_ech_kem_for_config(const uint8_t *cfg, size_t cfg_len) {
    /* RFC 9848 ECHConfig header:
     *   uint16 version (0xfe0d)
     *   uint16 length
     *   uint8  config_id
     *   uint16 kem_id (bytes 5..6)
     */
    if (cfg_len >= 7 && cfg[0] == 0xfe && cfg[1] == 0x0d) {
        uint16_t kem_id = (uint16_t)(((uint16_t)cfg[5] << 8) | cfg[6]);
        if (kem_id == EVP_HPKE_DHKEM_P256_HKDF_SHA256) return EVP_hpke_p256_hkdf_sha256();
        if (kem_id == EVP_HPKE_DHKEM_X25519_HKDF_SHA256) return EVP_hpke_x25519_hkdf_sha256();
    }
    return EVP_hpke_x25519_hkdf_sha256();
}

static bool cwist_ech_add_config_blob(SSL_ECH_KEYS *keys, const uint8_t *blob, size_t blob_len,
                                      const uint8_t *priv_key, size_t priv_key_len) {
    if (!keys || !blob || blob_len < 7 || !priv_key || priv_key_len == 0) return false;

    /* Accept either a single ECHConfig (starts with 0xfe 0x0d) or an
     * ECHConfigList (2-byte big-endian total length followed by one or more
     * ECHConfigs). */
    const uint8_t *p = blob;
    size_t rem = blob_len;
    if (blob_len >= 9 && !(blob[0] == 0xfe && blob[1] == 0x0d)) {
        uint16_t list_len = (uint16_t)(((uint16_t)blob[0] << 8) | blob[1]);
        if ((size_t)list_len + 2U == blob_len && blob[2] == 0xfe && blob[3] == 0x0d) {
            p = blob + 2;
            rem = list_len;
        }
    }

    size_t added = 0;
    while (rem >= 4) {
        uint16_t cfg_body_len = (uint16_t)(((uint16_t)p[2] << 8) | p[3]);
        size_t cfg_total = 4U + (size_t)cfg_body_len;
        if (cfg_total > rem) return false;

        EVP_HPKE_KEY hpke_key;
        EVP_HPKE_KEY_zero(&hpke_key);
        const EVP_HPKE_KEM *kem = cwist_ech_kem_for_config(p, cfg_total);
        if (!EVP_HPKE_KEY_init(&hpke_key, kem, priv_key, priv_key_len)) {
            EVP_HPKE_KEY_cleanup(&hpke_key);
            return false;
        }
        int ok = SSL_ECH_KEYS_add(keys, 1 /* is_retry_config */, p, cfg_total, &hpke_key);
        EVP_HPKE_KEY_cleanup(&hpke_key);
        if (!ok) return false;
        added++;
        p += cfg_total;
        rem -= cfg_total;
    }
    return added > 0 && rem == 0;
}

static bool cwist_ech_has_config_ext(const char *name) {
    size_t len = strlen(name);
    if (len > 4 && strcmp(name + len - 4, ".ech") == 0) return true;
    if (len > 10 && strcmp(name + len - 10, ".echconfig") == 0) return true;
    if (len > 4 && strcmp(name + len - 4, ".bin") == 0) return true;
    return false;
}

#endif /* OPENSSL_IS_BORINGSSL && !CWIST_TLS_MBEDTLS */

cwist_error_t cwist_app_use_ech(cwist_app *app, const char *ech_key, const char *ech_dir) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    err.error.err_i16 = CWIST_FAILURE;

    if (!app->ssl_ctx || !app->ssl_ctx->ctx || !ech_key || !*ech_key || !ech_dir || !*ech_dir) {
        return err;
    }

#if defined(OPENSSL_IS_BORINGSSL) && !defined(CWIST_TLS_MBEDTLS)
    if (!cwist_ech_path_is_safe(ech_key) || !cwist_ech_path_is_safe(ech_dir)) {
        return err;
    }

    uint8_t *priv_buf = NULL;
    size_t priv_len = 0;
    if (!cwist_ech_read_file(ech_key, &priv_buf, &priv_len)) {
        return err;
    }

    SSL_ECH_KEYS *keys = SSL_ECH_KEYS_new();
    if (!keys) {
        OPENSSL_cleanse(priv_buf, priv_len);
        cwist_free(priv_buf);
        return err;
    }

    size_t loaded = 0;
    int target_fd = open(ech_dir, O_RDONLY | O_CLOEXEC);
    if (target_fd >= 0) {
        struct stat st;
        if (fstat(target_fd, &st) == 0) {
            if (S_ISREG(st.st_mode)) {
                uint8_t *cfg_buf = NULL;
                size_t cfg_len = 0;
                if (cwist_ech_read_fd(target_fd, &cfg_buf, &cfg_len)) {
                    if (cwist_ech_add_config_blob(keys, cfg_buf, cfg_len, priv_buf, priv_len)) {
                        loaded++;
                    }
                    cwist_free(cfg_buf);
                }
                close(target_fd);
            } else if (S_ISDIR(st.st_mode)) {
                DIR *dir = fdopendir(target_fd);
                if (!dir) {
                    close(target_fd);
                } else {
                    int dfd = dirfd(dir);
                    struct dirent *ent;
                    while ((ent = readdir(dir)) != NULL) {
                        if (ent->d_name[0] == '.') continue;
                        if (!cwist_ech_has_config_ext(ent->d_name)) continue;
                        int ent_fd = openat(dfd, ent->d_name, O_RDONLY | O_CLOEXEC);
                        if (ent_fd < 0) continue;
                        uint8_t *cfg_buf = NULL;
                        size_t cfg_len = 0;
                        if (cwist_ech_read_fd(ent_fd, &cfg_buf, &cfg_len)) {
                            if (cwist_ech_add_config_blob(keys, cfg_buf, cfg_len, priv_buf,
                                                          priv_len)) {
                                loaded++;
                            }
                            cwist_free(cfg_buf);
                        }
                        close(ent_fd);
                    }
                    closedir(dir);
                }
            } else {
                close(target_fd);
            }
        } else {
            close(target_fd);
        }
    }

    OPENSSL_cleanse(priv_buf, priv_len);
    cwist_free(priv_buf);

    if (loaded > 0) {
        pthread_rwlock_wrlock(&app->ssl_ctx->ctx_lock);
        if (app->ssl_ctx->ctx && SSL_CTX_set1_ech_keys(app->ssl_ctx->ctx, keys) == 1) {
            err.error.err_i16 = 0;
        }
        pthread_rwlock_unlock(&app->ssl_ctx->ctx_lock);
    }

    SSL_ECH_KEYS_free(keys);
#elif defined(SSL_OP_ENABLE_ECH) && OPENSSL_VERSION_NUMBER >= 0x30200000L
    pthread_rwlock_wrlock(&app->ssl_ctx->ctx_lock);
    if (app->ssl_ctx->ctx) {
        SSL_CTX_set_options(app->ssl_ctx->ctx, SSL_OP_ENABLE_ECH);
        err.error.err_i16 = 0;
    }
    pthread_rwlock_unlock(&app->ssl_ctx->ctx_lock);
#endif
    return err;
}
