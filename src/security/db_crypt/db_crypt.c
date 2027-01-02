#include <cwist/security/db_crypt/db_crypt.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/mem.h>
#include <openssl/rand.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

/* -------------------------------------------------------------------------
 * Internal helpers
 * ---------------------------------------------------------------------- */

static const unsigned char MAGIC[4] = {0x43, 0x57, 0x44, 0x42}; /* "CWDB" */
static const unsigned char LEGACY_VERSION = 0x01;
static const unsigned char VERSION = 0x03;
#define CWIST_DB_CRYPT_AUTH_TAG_LEN 32

static int db_crypt_derive_keys(const cwist_db_crypt_ctx_t *ctx,
                                unsigned char out[CWIST_DB_CRYPT_KEY_LEN * 2]) {
    static const unsigned char info[] = "CWIST db_crypt v3";
    unsigned char salt[CWIST_DB_CRYPT_KEY_LEN] = {0};
    unsigned char prk[CWIST_DB_CRYPT_KEY_LEN];
    unsigned char input[CWIST_DB_CRYPT_KEY_LEN + sizeof(info)];
    unsigned int len = 0;
    if (!HMAC(EVP_sha256(), salt, sizeof(salt), ctx->kek, CWIST_DB_CRYPT_KEY_LEN, prk, &len) ||
        len != CWIST_DB_CRYPT_KEY_LEN) {
        OPENSSL_cleanse(prk, sizeof(prk));
        return 0;
    }

    for (unsigned int i = 0; i < 2; i++) {
        size_t prefix = i * CWIST_DB_CRYPT_KEY_LEN;
        if (prefix) memcpy(input, out, prefix);
        memcpy(input + prefix, info, sizeof(info) - 1);
        input[prefix + sizeof(info) - 1] = (unsigned char)(i + 1);
        len = 0;
        if (!HMAC(EVP_sha256(), prk, sizeof(prk), input, prefix + sizeof(info),
                  out + i * CWIST_DB_CRYPT_KEY_LEN, &len) ||
            len != CWIST_DB_CRYPT_KEY_LEN) {
            OPENSSL_cleanse(prk, sizeof(prk));
            OPENSSL_cleanse(input, sizeof(input));
            return 0;
        }
    }
    OPENSSL_cleanse(prk, sizeof(prk));
    OPENSSL_cleanse(input, sizeof(input));
    return 1;
}

/**
 * AES-256-CBC encryption.
 * Returns cipher-text length (padded to 16), or -1 on error.
 * out must be at least (in_len + 16) bytes.
 */
static int aes256_encrypt(const unsigned char *key, const unsigned char *iv,
                          const unsigned char *in, size_t in_len, unsigned char *out) {
    if (in_len > (size_t)INT_MAX) return -1;
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return -1;

    int len1 = 0, len2 = 0;

    if (EVP_EncryptInit_ex(ctx, EVP_aes_256_cbc(), NULL, key, iv) != 1 ||
        EVP_EncryptUpdate(ctx, out, &len1, in, (int)in_len) != 1 ||
        EVP_EncryptFinal_ex(ctx, out + len1, &len2) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return -1;
    }

    EVP_CIPHER_CTX_free(ctx);
    if (len1 < 0 || len2 < 0 || len1 > INT_MAX - len2) return -1;
    return len1 + len2;
}

/**
 * AES-256-CBC decryption.
 * Returns plaintext length, or -1 on error.
 * out must be at least in_len bytes.
 */
static int aes256_decrypt(const unsigned char *key, const unsigned char *iv,
                          const unsigned char *in, size_t in_len, unsigned char *out) {
    if (in_len > (size_t)INT_MAX) return -1;
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return -1;

    int len1 = 0, len2 = 0;

    if (EVP_DecryptInit_ex(ctx, EVP_aes_256_cbc(), NULL, key, iv) != 1 ||
        EVP_DecryptUpdate(ctx, out, &len1, in, (int)in_len) != 1 ||
        EVP_DecryptFinal_ex(ctx, out + len1, &len2) != 1) {
        EVP_CIPHER_CTX_free(ctx);
        return -1;
    }

    EVP_CIPHER_CTX_free(ctx);
    if (len1 < 0 || len2 < 0 || len1 > INT_MAX - len2) return -1;
    return len1 + len2;
}

/* -------------------------------------------------------------------------
 * Public API
 * ---------------------------------------------------------------------- */

unsigned char *cwist_db_crypt_seal(const cwist_db_crypt_ctx_t *ctx,
                                   const unsigned char *sqlite_bytes, size_t sqlite_len,
                                   size_t *out_len) {
    if (!ctx || !sqlite_bytes || !out_len || sqlite_len > (size_t)INT_MAX - 16)
        return NULL;

    unsigned char dek[CWIST_DB_CRYPT_KEY_LEN];
    unsigned char kek_iv[CWIST_DB_CRYPT_IV_LEN];
    unsigned char dek_iv[CWIST_DB_CRYPT_IV_LEN];
    if (RAND_bytes(dek, sizeof(dek)) != 1 || RAND_bytes(kek_iv, sizeof(kek_iv)) != 1 ||
        RAND_bytes(dek_iv, sizeof(dek_iv)) != 1)
        return NULL;

    unsigned char keys[CWIST_DB_CRYPT_KEY_LEN * 2];
    unsigned char dek_plain[CWIST_DB_CRYPT_IV_LEN + CWIST_DB_CRYPT_KEY_LEN];
    unsigned char *ct = NULL;
    unsigned char *blob = NULL;
    if (!db_crypt_derive_keys(ctx, keys)) goto out;

    memcpy(dek_plain, dek_iv, CWIST_DB_CRYPT_IV_LEN);
    memcpy(dek_plain + CWIST_DB_CRYPT_IV_LEN, dek, CWIST_DB_CRYPT_KEY_LEN);
    unsigned char enc_dek[CWIST_DB_CRYPT_IV_LEN + CWIST_DB_CRYPT_KEY_LEN + 16];
    int enc_dek_len = aes256_encrypt(keys, kek_iv, dek_plain, sizeof(dek_plain), enc_dek);
    if (enc_dek_len <= 0) goto out;

    ct = (unsigned char *)cwist_alloc(sqlite_len + 17);
    if (!ct) goto out;
    int ct_len = aes256_encrypt(dek, dek_iv, sqlite_bytes, sqlite_len, ct);
    if (ct_len <= 0) goto out;

    size_t hdr_fixed =
        4 + 1 + CWIST_DB_CRYPT_IV_LEN + (size_t)enc_dek_len + CWIST_DB_CRYPT_IV_LEN + 8;
    if ((size_t)ct_len > SIZE_MAX - hdr_fixed - CWIST_DB_CRYPT_AUTH_TAG_LEN) goto out;
    size_t total = hdr_fixed + (size_t)ct_len;
    blob = (unsigned char *)cwist_alloc(total + CWIST_DB_CRYPT_AUTH_TAG_LEN);
    if (!blob) goto out;

    size_t off = 0;
    memcpy(blob + off, MAGIC, 4);
    off += 4;
    blob[off] = VERSION;
    off += 1;
    memcpy(blob + off, kek_iv, CWIST_DB_CRYPT_IV_LEN);
    off += CWIST_DB_CRYPT_IV_LEN;
    memcpy(blob + off, enc_dek, (size_t)enc_dek_len);
    off += (size_t)enc_dek_len;
    memcpy(blob + off, dek_iv, CWIST_DB_CRYPT_IV_LEN);
    off += CWIST_DB_CRYPT_IV_LEN;

    uint64_t ptlen_le = (uint64_t)sqlite_len;
    unsigned char ptlen_buf[8];
    for (int i = 0; i < 8; i++) ptlen_buf[i] = (unsigned char)(ptlen_le >> (8 * i));
    memcpy(blob + off, ptlen_buf, 8);
    off += 8;
    memcpy(blob + off, ct, (size_t)ct_len);

    unsigned int tag_len = 0;
    if (!HMAC(EVP_sha256(), keys + CWIST_DB_CRYPT_KEY_LEN, CWIST_DB_CRYPT_KEY_LEN, blob, total,
              blob + total, &tag_len) ||
        tag_len != CWIST_DB_CRYPT_AUTH_TAG_LEN) {
        cwist_free(blob);
        blob = NULL;
        goto out;
    }
    cwist_gc_scope_disown(blob);
    *out_len = total + CWIST_DB_CRYPT_AUTH_TAG_LEN;

out:
    cwist_free(ct);
    OPENSSL_cleanse(keys, sizeof(keys));
    OPENSSL_cleanse(dek, sizeof(dek));
    OPENSSL_cleanse(dek_plain, sizeof(dek_plain));
    return blob;
}

static unsigned char *db_crypt_open_decrypted(const unsigned char *wrap_key,
                                              const unsigned char *blob, size_t blob_len,
                                              size_t *out_len) {
    if (!wrap_key || !blob || !out_len || blob_len < CWIST_DB_CRYPT_HDR_LEN) return NULL;

    size_t off = 0;
    if (memcmp(blob + off, MAGIC, 4) != 0) return NULL;
    off += 4;
    if (blob[off] != LEGACY_VERSION && blob[off] != VERSION) return NULL;
    off += 1;

    const unsigned char *kek_iv = blob + off;
    off += CWIST_DB_CRYPT_IV_LEN;

    const size_t enc_dek_len = 64;
    if (blob_len < off + enc_dek_len + CWIST_DB_CRYPT_IV_LEN + 8) return NULL;

    unsigned char dek_plain[CWIST_DB_CRYPT_IV_LEN + CWIST_DB_CRYPT_KEY_LEN + 16];
    int dek_plain_len = aes256_decrypt(wrap_key, kek_iv, blob + off, enc_dek_len, dek_plain);
    if (dek_plain_len != (int)(CWIST_DB_CRYPT_IV_LEN + CWIST_DB_CRYPT_KEY_LEN)) {
        OPENSSL_cleanse(dek_plain, sizeof(dek_plain));
        return NULL;
    }
    off += enc_dek_len;

    const unsigned char *dek_iv = dek_plain;
    const unsigned char *dek = dek_plain + CWIST_DB_CRYPT_IV_LEN;
    const unsigned char *hdr_dek_iv = blob + off;
    if (CRYPTO_memcmp(hdr_dek_iv, dek_iv, CWIST_DB_CRYPT_IV_LEN) != 0) {
        OPENSSL_cleanse(dek_plain, sizeof(dek_plain));
        return NULL;
    }

    off += CWIST_DB_CRYPT_IV_LEN;

    uint64_t ptlen_le = 0;
    for (int i = 0; i < 8; i++) ptlen_le |= ((uint64_t)blob[off + i]) << (8 * i);
    off += 8;
    if (ptlen_le > (uint64_t)SIZE_MAX) {
        OPENSSL_cleanse(dek_plain, sizeof(dek_plain));
        return NULL;
    }
    size_t expected_pt_len = (size_t)ptlen_le;

    size_t ct_len = blob_len - off;
    if (ct_len == 0 || ct_len > INT_MAX || ct_len == SIZE_MAX) {
        OPENSSL_cleanse(dek_plain, sizeof(dek_plain));
        return NULL;
    }

    unsigned char *pt = (unsigned char *)cwist_alloc(ct_len + 1);
    if (!pt) {
        OPENSSL_cleanse(dek_plain, sizeof(dek_plain));
        return NULL;
    }

    int pt_len = aes256_decrypt(dek, dek_iv, blob + off, ct_len, pt);
    OPENSSL_cleanse(dek_plain, sizeof(dek_plain));
    if (pt_len < 0 || (size_t)pt_len != expected_pt_len) {
        OPENSSL_cleanse(pt, ct_len);
        cwist_free(pt);
        return NULL;
    }

    pt[expected_pt_len] = '\0';
    cwist_gc_scope_disown(pt);
    *out_len = expected_pt_len;
    return pt;
}

unsigned char *cwist_db_crypt_open_legacy(const cwist_db_crypt_ctx_t *ctx,
                                          const unsigned char *blob, size_t blob_len,
                                          size_t *out_len) {
    if (!ctx || !blob || !out_len || blob_len < CWIST_DB_CRYPT_HDR_LEN || blob[4] != LEGACY_VERSION)
        return NULL;
    return db_crypt_open_decrypted(ctx->kek, blob, blob_len, out_len);
}

unsigned char *cwist_db_crypt_open(const cwist_db_crypt_ctx_t *ctx, const unsigned char *blob,
                                   size_t blob_len, size_t *out_len) {
    /* Accept v3 only so wrap and MAC keys are always HKDF-derived subkeys,
     * rejecting v2 blobs that reused raw ctx->kek for both roles (#1703). */
    if (!ctx || !blob || !out_len ||
        blob_len < CWIST_DB_CRYPT_HDR_LEN + CWIST_DB_CRYPT_AUTH_TAG_LEN || blob[4] != VERSION)
        return NULL;

    unsigned char keys[CWIST_DB_CRYPT_KEY_LEN * 2];
    unsigned char *result = NULL;
    if (!db_crypt_derive_keys(ctx, keys)) goto out;
    const unsigned char *wrap_key = keys;
    const unsigned char *mac_key = keys + CWIST_DB_CRYPT_KEY_LEN;

    size_t authenticated_len = blob_len - CWIST_DB_CRYPT_AUTH_TAG_LEN;
    unsigned char expected[CWIST_DB_CRYPT_AUTH_TAG_LEN];
    unsigned int expected_len = 0;
    if (!HMAC(EVP_sha256(), mac_key, CWIST_DB_CRYPT_KEY_LEN, blob, authenticated_len, expected,
              &expected_len) ||
        expected_len != CWIST_DB_CRYPT_AUTH_TAG_LEN ||
        CRYPTO_memcmp(expected, blob + authenticated_len, CWIST_DB_CRYPT_AUTH_TAG_LEN) != 0)
        goto out;

    result = db_crypt_open_decrypted(wrap_key, blob, authenticated_len, out_len);

out:
    OPENSSL_cleanse(keys, sizeof(keys));
    return result;
}
