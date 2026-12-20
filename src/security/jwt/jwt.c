#include <cwist/security/jwt/jwt.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/core/seq/seq.h>

#include "../../core/utils/number_internal.h"
#include "../../core/utils/json_internal.h"
#include <cjson/cJSON.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
#include <openssl/evp.h>

#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/**
 * @file jwt.c
 * @brief HS256 JWT signing, verification, and decoded-claims access helpers.
 */

/* --------------------------------------------------------------------------
 * Internal: Base64URL helpers
 * -------------------------------------------------------------------------- */

/** Return the Base64URL-encoded length for @p input_len raw bytes. */
static size_t b64url_encoded_len(size_t input_len) {
    return ((input_len + 2) / 3) * 4 + 1; /* +1 for '\0' */
}

/** Encode @p src_len bytes of @p src into @p dst (null-terminated). */
static void b64url_encode(const unsigned char *src, size_t src_len, char *dst) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t i = 0, j = 0;
    while (i + 2 < src_len) {
        uint32_t v = ((uint32_t)src[i] << 16) | ((uint32_t)src[i + 1] << 8) | src[i + 2];
        dst[j++] = tbl[(v >> 18) & 0x3F];
        dst[j++] = tbl[(v >> 12) & 0x3F];
        dst[j++] = tbl[(v >> 6) & 0x3F];
        dst[j++] = tbl[v & 0x3F];
        i += 3;
    }
    if (i + 1 == src_len) {
        uint32_t v = (uint32_t)src[i] << 4;
        dst[j++] = tbl[(v >> 6) & 0x3F];
        dst[j++] = tbl[v & 0x3F];
    } else if (i + 2 == src_len) {
        uint32_t v = ((uint32_t)src[i] << 10) | ((uint32_t)src[i + 1] << 2);
        dst[j++] = tbl[(v >> 12) & 0x3F];
        dst[j++] = tbl[(v >> 6) & 0x3F];
        dst[j++] = tbl[v & 0x3F];
    }
    dst[j] = '\0';
}

/**
 * @brief Decode one unpadded Base64URL segment of a JWS (RFC 7515 section 2).
 * @param src Base64URL input: only the URL-safe alphabet, no '=' padding, and
 *            unused trailing bits must be zero, so every segment has exactly
 *            one accepted spelling (no token malleability).
 * @param src_len Length of @p src in bytes.
 * @param out_len Set to the number of decoded bytes on success.
 * @return Heap-allocated decoded buffer, or NULL on invalid input or allocation failure.
 * @retval NULL Invalid input or allocation failure.
 *
 * Ownership of a non-NULL return passes to the caller; free with cwist_free().
 */
static unsigned char *b64url_decode(const char *src, size_t src_len, size_t *out_len) {
    /* Accept either standard or url-safe alphabet; strip '=' padding. */
    static const signed char lut[256] = {
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 62,
        -1, 62, -1, 63, /* '+' -> 62, '-' -> 62, '/' & '_' -> 63 */
        52, 53, 54, 55, 56, 57, 58, 59, 60, 61, -1, -1, -1, 0,  -1, -1, /* '0'-'9', '=' -> 0 */
        -1, 0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, /* 'A'-'O' */
        15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, -1, -1, -1, -1, 63, /* 'P'-'Z', '_' -> 63 */
        -1, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, /* 'a'-'o' */
        41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, -1, -1, -1, -1, -1, /* 'p'-'z' */
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    };

    for (size_t k = 0; k < src_len; k++) {
        unsigned char ch = (unsigned char)src[k];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
              ch == '-' || ch == '_'))
            return NULL;
    }

    /* Calculate how many padding chars to expect */
    size_t padded_len = src_len;
    while (padded_len > 0 && src[padded_len - 1] == '=') {
        padded_len--;
    }

    size_t decoded_len = (padded_len * 3) / 4;
    unsigned char *out = (unsigned char *)cwist_alloc(decoded_len + 1);
    if (!out) return NULL;

    size_t i = 0, j = 0;
    while (i + 3 < padded_len) {
        signed char a = lut[(unsigned char)src[i]];
        signed char b = lut[(unsigned char)src[i + 1]];
        signed char c = lut[(unsigned char)src[i + 2]];
        signed char d = lut[(unsigned char)src[i + 3]];
        if (a < 0 || b < 0 || c < 0 || d < 0) {
            cwist_free(out);
            return NULL;
        }
        out[j++] = (unsigned char)((a << 2) | (b >> 4));
        out[j++] = (unsigned char)((b << 4) | (c >> 2));
        out[j++] = (unsigned char)((c << 6) | d);
        i += 4;
    }

    size_t rem = padded_len - i;
    if (rem == 2) {
        signed char a = lut[(unsigned char)src[i]];
        signed char b = lut[(unsigned char)src[i + 1]];
        if (a < 0 || b < 0 || (b & 0x0F) != 0) {
            cwist_free(out);
            return NULL;
        }
        out[j++] = (unsigned char)((a << 2) | (b >> 4));
    } else if (rem == 3) {
        signed char a = lut[(unsigned char)src[i]];
        signed char b = lut[(unsigned char)src[i + 1]];
        signed char c = lut[(unsigned char)src[i + 2]];
        if (a < 0 || b < 0 || c < 0 || (c & 0x03) != 0) {
            cwist_free(out);
            return NULL;
        }
        out[j++] = (unsigned char)((a << 2) | (b >> 4));
        out[j++] = (unsigned char)((b << 4) | (c >> 2));
    } else if (rem == 1) {
        /* RFC 4648 section 4: 1 base64 character (6 bits) cannot encode a whole byte.
         * A remainder of 1 is malformed and must be rejected. */
        cwist_free(out);
        return NULL;
    }

    out[j] = '\0';
    *out_len = j;
    return out;
}

/* --------------------------------------------------------------------------
 * Internal: HMAC-SHA256
 * -------------------------------------------------------------------------- */

/** Compute HMAC-SHA256 of @p msg using @p key; writes to @p out (32 bytes). */
static bool hmac_sha256(const char *key, size_t key_len, const char *msg, size_t msg_len,
                        unsigned char out[32]) {
    unsigned int out_len = 0;
    unsigned char *r =
        HMAC(EVP_sha256(), key, (int)key_len, (const unsigned char *)msg, msg_len, out, &out_len);
    return r != NULL && out_len == 32;
}

/* --------------------------------------------------------------------------
 * JWT claims (opaque struct)
 * -------------------------------------------------------------------------- */

struct cwist_jwt_claims {
    cJSON *json; ///< Parsed payload JSON object.
};

static uintmax_t jwt_time_max(void) {
    if ((time_t)-1 > 0) return (uintmax_t)(time_t)-1;
    return ((uintmax_t)1 << (sizeof(time_t) * CHAR_BIT - 1)) - 1;
}

static bool jwt_time_from_number(double value, time_t *out) {
    if (!cwist_number_double_is_finite(value)) return false;
    long double wide = (long double)value;
    int bits = (int)(sizeof(time_t) * CHAR_BIT);
    if ((time_t)-1 > 0) {
        long double upper_excl = ldexpl(1.0L, bits);
        if (wide < 0.0L || wide >= upper_excl) return false;
    } else {
        long double upper_excl = ldexpl(1.0L, bits - 1);
        if (wide < -upper_excl || wide >= upper_excl) return false;
    }
    *out = (time_t)value;
    return true;
}

static int jwt_name_compare(const void *a, const void *b) {
    const char *const *left = a;
    const char *const *right = b;
    return strcmp(*left, *right);
}

static bool jwt_json_names_unique(const cJSON *object) {
    size_t count = 0;
    for (const cJSON *item = object ? object->child : NULL; item; item = item->next) {
        if (!item->string) return false;
        count++;
    }
    if (count < 2) return true;
    if (count > SIZE_MAX / sizeof(char *)) return false;
    const char **names = cwist_alloc(count * sizeof(*names));
    if (!names) return false;
    size_t index = 0;
    for (const cJSON *item = object->child; item; item = item->next) names[index++] = item->string;
    qsort(names, count, sizeof(*names), jwt_name_compare);
    bool unique = true;
    for (size_t i = 1; i < count; i++) {
        if (strcmp(names[i - 1], names[i]) == 0) {
            unique = false;
            break;
        }
    }
    cwist_free(names);
    return unique;
}

/* --------------------------------------------------------------------------
 * Public API
 * -------------------------------------------------------------------------- */

static bool jwt_sstring_append_ok(cwist_sstring *s, const char *text) {
    cwist_error_t err = cwist_sstring_append(s, text);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    return ok;
}

/**
 * @brief Sign a JSON payload as an HS256 JWT and optionally inject exp/iat claims.
 * @param payload_json Raw payload JSON string to sign.
 * @param secret Shared HS256 signing secret.
 * @param exp_seconds Lifetime in seconds to add when the payload lacks exp/iat;
 *        0 or less requires an "exp" in the payload, except CWIST_JWT_NO_EXPIRY.
 * @return Heap-allocated JWT string, or NULL on parse/signature allocation failure.
 */
char *cwist_jwt_sign(const char *payload_json, const char *secret, long exp_seconds) {
    if (!payload_json || !secret) return NULL;
    /* An empty HS256 secret is a zero-length HMAC key: anyone could mint
     * tokens that verify (#1508). */
    if (secret[0] == '\0') return NULL;
    if (cwist_json_has_nul_escape(payload_json)) return NULL;

    /* --- Build header JSON ------------------------------------------------ */
    static const char *HEADER_JSON = "{\"alg\":\"HS256\",\"typ\":\"JWT\"}";

    /* --- Optionally inject exp/iat into payload --------------------------- */
    cJSON *payload = cJSON_ParseWithOpts(payload_json, NULL, true);
    if (!payload || !cJSON_IsObject(payload) || !jwt_json_names_unique(payload)) {
        cJSON_Delete(payload);
        return NULL;
    }

    /* #1685: a token without "exp" never expires. Without a lifetime the
     * payload must carry its own "exp", unless the caller asks for a token
     * that does not expire with CWIST_JWT_NO_EXPIRY. */
    if (exp_seconds <= 0 && exp_seconds != CWIST_JWT_NO_EXPIRY &&
        !cJSON_GetObjectItemCaseSensitive(payload, "exp")) {
        cJSON_Delete(payload);
        return NULL;
    }

    if (exp_seconds > 0) {
        time_t now = time(NULL);
        if (now == (time_t)-1 || now < 0 ||
            (uintmax_t)exp_seconds > jwt_time_max() - (uintmax_t)now) {
            cJSON_Delete(payload);
            return NULL;
        }
        /* Only add if not already present */
        if (!cJSON_GetObjectItemCaseSensitive(payload, "iat")) {
            cJSON_AddNumberToObject(payload, "iat", (double)now);
        }
        if (!cJSON_GetObjectItemCaseSensitive(payload, "exp")) {
            cJSON_AddNumberToObject(payload, "exp", (double)(now + exp_seconds));
        }
    }

    char *final_payload_json = cJSON_PrintUnformatted(payload);
    cJSON_Delete(payload);
    if (!final_payload_json) return NULL;

    /* --- Base64URL encode header and payload ------------------------------ */
    size_t hdr_enc_len = b64url_encoded_len(strlen(HEADER_JSON));
    size_t pay_enc_len = b64url_encoded_len(strlen(final_payload_json));

    char *hdr_enc CWIST_DEFER_FREE = (char *)cwist_alloc(hdr_enc_len);
    char *pay_enc CWIST_DEFER_FREE = (char *)cwist_alloc(pay_enc_len);
    if (!hdr_enc || !pay_enc) {
        cJSON_free(final_payload_json);
        return NULL;
    }

    b64url_encode((const unsigned char *)HEADER_JSON, strlen(HEADER_JSON), hdr_enc);
    b64url_encode((const unsigned char *)final_payload_json, strlen(final_payload_json), pay_enc);
    cJSON_free(final_payload_json);

    /* --- Build "header.payload" signing input using sstring --------------- */
    cwist_sstring *signing_input = cwist_sstring_create();
    if (!signing_input) {
        return NULL;
    }
    if (!jwt_sstring_append_ok(signing_input, hdr_enc) ||
        !jwt_sstring_append_ok(signing_input, ".") ||
        !jwt_sstring_append_ok(signing_input, pay_enc)) {
        cwist_sstring_destroy(signing_input);
        return NULL;
    }

    /* --- Compute HMAC-SHA256 signature ------------------------------------ */
    unsigned char sig_raw[32];
    if (!hmac_sha256(secret, strlen(secret), signing_input->data, signing_input->size, sig_raw)) {
        cwist_sstring_destroy(signing_input);
        return NULL;
    }

    size_t sig_enc_len = b64url_encoded_len(32);
    char *sig_enc CWIST_DEFER_FREE = (char *)cwist_alloc(sig_enc_len);
    if (!sig_enc) {
        cwist_sstring_destroy(signing_input);
        return NULL;
    }
    b64url_encode(sig_raw, 32, sig_enc);

    /* --- Assemble final token using sstring ------------------------------- */
    cwist_sstring *token = cwist_sstring_create();
    if (!token) {
        cwist_sstring_destroy(signing_input);
        return NULL;
    }
    if (!jwt_sstring_append_ok(token, signing_input->data) ||
        !jwt_sstring_append_ok(token, ".") ||
        !jwt_sstring_append_ok(token, sig_enc)) {
        cwist_sstring_destroy(token);
        cwist_sstring_destroy(signing_input);
        return NULL;
    }

    char *result = cwist_strdup(token->data);

    cwist_sstring_destroy(token);
    cwist_sstring_destroy(signing_input);

    return result;
}

/**
 * @brief Verify a JWT signature, parse its payload, and enforce the exp claim when present.
 * @param token JWT string in header.payload.signature form.
 * @param secret Shared HS256 signing secret.
 * @return Heap-allocated claims object, or NULL when verification/parsing fails.
 */
static cwist_jwt_claims *jwt_verify_hs256(const char *token, const char *secret, time_t leeway) {
    if (!token || !secret || leeway < 0) return NULL;
    if (secret[0] == '\0') return NULL; /* #1508 */

    /* --- Split the token into three parts --------------------------------- */
    /* We need mutable copies to split on '.' */
    char *tok_copy = cwist_strdup(token);
    if (!tok_copy) return NULL;

    char *dot1 = strchr(tok_copy, '.');
    if (!dot1) {
        cwist_free(tok_copy);
        return NULL;
    }
    *dot1 = '\0';

    char *dot2 = strchr(dot1 + 1, '.');
    if (!dot2) {
        cwist_free(tok_copy);
        return NULL;
    }
    *dot2 = '\0';

    /* --- Validate the header: must declare alg=HS256 (RFC 8725 section 3.1) ----- */
    size_t hdr_json_len = 0;
    unsigned char *hdr_json = b64url_decode(tok_copy, strlen(tok_copy), &hdr_json_len);
    if (!hdr_json) {
        cwist_free(tok_copy);
        return NULL;
    }
    if (strlen((const char *)hdr_json) != hdr_json_len ||
        cwist_json_has_nul_escape((const char *)hdr_json)) {
        cwist_free(hdr_json);
        cwist_free(tok_copy);
        return NULL;
    }
    cJSON *hdr = cJSON_ParseWithLengthOpts((const char *)hdr_json, hdr_json_len + 1, NULL, true);
    cwist_free(hdr_json);
    if (!hdr || !cJSON_IsObject(hdr) || !jwt_json_names_unique(hdr)) {
        cJSON_Delete(hdr);
        cwist_free(tok_copy);
        return NULL;
    }
    cJSON *alg_item = cJSON_GetObjectItemCaseSensitive(hdr, "alg");
    bool alg_ok = alg_item && cJSON_IsString(alg_item) &&
                  strcmp(alg_item->valuestring, "HS256") == 0 &&
                  cJSON_GetObjectItemCaseSensitive(hdr, "crit") == NULL;
    cJSON_Delete(hdr);
    if (!alg_ok) {
        cwist_free(tok_copy);
        return NULL;
    }

    const char *pay_enc = dot1 + 1;
    const char *sig_enc = dot2 + 1;

    /* --- Re-build the signing input from the original token --------------- */
    /* signing_input = original "hdr_enc.pay_enc" (up to the second dot) */
    size_t first_two_len = (size_t)(dot2 - tok_copy);
    /* dot2 points inside tok_copy which is already modified; use original */
    cwist_sstring *signing_input = cwist_sstring_create();
    if (!signing_input) {
        cwist_free(tok_copy);
        return NULL;
    }
    cwist_sstring_assign_len(signing_input, token, first_two_len);

    /* --- Recompute expected signature ------------------------------------- */
    unsigned char expected_sig[32];
    if (!hmac_sha256(secret, strlen(secret), signing_input->data, signing_input->size,
                     expected_sig)) {
        cwist_sstring_destroy(signing_input);
        cwist_free(tok_copy);
        return NULL;
    }
    cwist_sstring_destroy(signing_input);

    /* --- Decode the provided signature ------------------------------------ */
    size_t provided_sig_len = 0;
    unsigned char *provided_sig = b64url_decode(sig_enc, strlen(sig_enc), &provided_sig_len);
    if (!provided_sig || provided_sig_len != 32) {
        cwist_free(tok_copy);
        cwist_free(provided_sig);
        return NULL;
    }

    /* --- Constant-time comparison ---------------------------------------- */
    int cmp = 0;
    for (int i = 0; i < 32; i++) {
        cmp |= expected_sig[i] ^ provided_sig[i];
    }
    cwist_free(provided_sig);

    if (cmp != 0) {
        cwist_free(tok_copy);
        return NULL; /* signature mismatch */
    }

    /* --- Decode and parse the payload ------------------------------------- */
    size_t pay_json_len = 0;
    unsigned char *pay_json = b64url_decode(pay_enc, strlen(pay_enc), &pay_json_len);
    cwist_free(tok_copy);

    if (!pay_json) return NULL;

    if (strlen((const char *)pay_json) != pay_json_len ||
        cwist_json_has_nul_escape((const char *)pay_json)) {
        cwist_free(pay_json);
        return NULL;
    }

    cJSON *json = cJSON_ParseWithLengthOpts((const char *)pay_json, pay_json_len + 1, NULL, true);
    cwist_free(pay_json);

    if (!json || !cJSON_IsObject(json) || !jwt_json_names_unique(json)) {
        cJSON_Delete(json);
        return NULL;
    }

    /* Expiry and not-before claims are exact unless the caller explicitly
     * configures clock-skew leeway. */
    time_t now = time(NULL);
    if (now == (time_t)-1) {
        cJSON_Delete(json);
        return NULL;
    }
    cJSON *exp_item = cJSON_GetObjectItemCaseSensitive(json, "exp");
    time_t exp_time;
    if (exp_item &&
        (!cJSON_IsNumber(exp_item) || !jwt_time_from_number(exp_item->valuedouble, &exp_time))) {
        cJSON_Delete(json);
        return NULL;
    }
    if (exp_item) {
        if (now >= leeway && exp_time <= now - leeway) {
            cJSON_Delete(json);
            return NULL; /* token expired */
        }
    }
    cJSON *nbf_item = cJSON_GetObjectItemCaseSensitive(json, "nbf");
    time_t nbf_time;
    if (nbf_item &&
        (!cJSON_IsNumber(nbf_item) || !jwt_time_from_number(nbf_item->valuedouble, &nbf_time))) {
        cJSON_Delete(json);
        return NULL;
    }
    if (nbf_item) {
        if (nbf_time > now && ((uintmax_t)nbf_time - (uintmax_t)now) > (uintmax_t)leeway) {
            cJSON_Delete(json);
            return NULL; /* token not yet valid */
        }
    }

    /* --- Build and return claims object ----------------------------------- */
    cwist_jwt_claims *claims = (cwist_jwt_claims *)cwist_alloc(sizeof(cwist_jwt_claims));
    if (!claims) {
        cJSON_Delete(json);
        return NULL;
    }
    claims->json = json;
    return claims;
}

cwist_jwt_claims *cwist_jwt_verify(const char *token, const char *secret) {
    return jwt_verify_hs256(token, secret, 0);
}

cwist_jwt_claims *cwist_jwt_verify_with_leeway(const char *token, const char *secret,
                                               long leeway_seconds) {
    return jwt_verify_hs256(token, secret, (time_t)leeway_seconds);
}

/**
 * @brief Retrieve one string-valued claim from a verified JWT payload.
 * @param claims Verified claims object.
 * @param key Claim name to retrieve.
 * @return Borrowed pointer to the claim string, or NULL when absent/non-string.
 */
const char *cwist_jwt_claims_get(const cwist_jwt_claims *claims, const char *key) {
    if (!claims || !key) return NULL;
    cJSON *item = cJSON_GetObjectItemCaseSensitive(claims->json, key);
    if (!item) return NULL;
    if (cJSON_IsString(item)) return item->valuestring;
    /* For numeric claims return the raw JSON representation */
    return NULL;
}

/**
 * @brief Destroy a verified claims object and its parsed JSON payload.
 * @param claims Claims object to destroy.
 */
void cwist_jwt_claims_destroy(cwist_jwt_claims *claims) {
    if (!claims) return;
    cJSON_Delete(claims->json);
    cwist_free(claims);
}

/* --------------------------------------------------------------------------
 * Sequenced JWT transport helpers
 * -------------------------------------------------------------------------- */

/**
 * @brief Split a JWT token into sequenced transport chunks.
 * @param token Null-terminated JWT string to split.
 * @param chunk_payload_size Maximum payload bytes per chunk; must be non-zero.
 * @param out_count Set to the number of chunks produced.
 * @return Heap-allocated array of @p out_count chunks, or NULL on invalid input,
 *         split failure, or allocation failure.
 *
 * Each chunk's @c data buffer is owned by the caller and must be released with
 * cwist_jwt_chunks_free().
 */
cwist_jwt_chunk_t *cwist_jwt_split_chunks(const char *token, uint16_t chunk_payload_size,
                                          size_t *out_count) {
    if (!token || chunk_payload_size == 0 || !out_count) return NULL;
    *out_count = 0;

    size_t token_len = strlen(token);
    if (token_len == 0) return NULL;

    cwist_seq_message_t msg;
    if (!cwist_seq_split((const uint8_t *)token, token_len, chunk_payload_size, &msg)) {
        return NULL;
    }

    cwist_jwt_chunk_t *chunks =
        (cwist_jwt_chunk_t *)cwist_alloc_array(msg.count, sizeof(cwist_jwt_chunk_t));
    if (!chunks) {
        cwist_seq_message_free(&msg);
        return NULL;
    }

    for (size_t i = 0; i < msg.count; i++) {
        chunks[i].data = msg.chunks[i];
        chunks[i].len = msg.chunk_lens[i];
        msg.chunks[i] = NULL; /* ownership transferred */
    }

    size_t count = msg.count;
    cwist_seq_message_free(&msg);
    *out_count = count;
    return chunks;
}

/**
 * @brief Free a chunk array produced by cwist_jwt_split_chunks() or cwist_jwt_sign_chunks().
 * @param chunks Chunk array to free; NULL is accepted as a no-op.
 * @param count Number of entries in @p chunks.
 */
void cwist_jwt_chunks_free(cwist_jwt_chunk_t *chunks, size_t count) {
    if (!chunks) return;
    for (size_t i = 0; i < count; i++) cwist_free(chunks[i].data);
    cwist_free(chunks);
}

/**
 * @brief Reassemble a JWT token from sequenced transport chunks.
 * @param chunks Array of sequenced chunks, in any order accepted by the assembler.
 * @param count Number of entries in @p chunks.
 * @return Heap-allocated null-terminated JWT string, or NULL when the chunk set is
 *         invalid/incomplete or assembly/allocation fails.
 *
 * The caller owns the returned string and must free it with cwist_free().
 */
char *cwist_jwt_join_chunks(const cwist_jwt_chunk_t *chunks, size_t count) {
    if (!chunks || count == 0) return NULL;

    cwist_seq_assembler_t *a = cwist_seq_assembler_create();
    if (!a) return NULL;

    for (size_t i = 0; i < count; i++) {
        cwist_seq_chunk_t chunk;
        if (!cwist_seq_chunk_parse(chunks[i].data, chunks[i].len, &chunk)) {
            cwist_seq_assembler_destroy(a);
            return NULL;
        }
        if (!cwist_seq_assembler_feed(a, &chunk)) {
            cwist_seq_assembler_destroy(a);
            return NULL;
        }
    }

    const uint8_t *data = NULL;
    size_t len = 0;
    bool ok = cwist_seq_assembler_get_data(a, &data, &len);
    char *token = NULL;
    if (ok && len > 0 && memchr(data, '\0', len) == NULL) {
        token = (char *)cwist_alloc(len + 1);
        if (token) {
            memcpy(token, data, len);
            token[len] = '\0';
        }
    }

    cwist_seq_assembler_destroy(a);
    return token;
}

/**
 * @brief Sign a payload as an HS256 JWT and split it into sequenced transport chunks.
 * @param payload_json Raw payload JSON string to sign.
 * @param secret Shared HS256 signing secret.
 * @param exp_seconds Lifetime in seconds to add when the payload lacks exp/iat.
 * @param chunk_payload_size Maximum payload bytes per chunk; must be non-zero.
 * @param out_count Set to the number of chunks produced.
 * @return Heap-allocated chunk array, or NULL when signing or chunking fails.
 *
 * Free the result with cwist_jwt_chunks_free().
 */
cwist_jwt_chunk_t *cwist_jwt_sign_chunks(const char *payload_json, const char *secret,
                                         long exp_seconds, uint16_t chunk_payload_size,
                                         size_t *out_count) {
    if (!payload_json || !secret || chunk_payload_size == 0 || !out_count) return NULL;
    *out_count = 0;

    char *token = cwist_jwt_sign(payload_json, secret, exp_seconds);
    if (!token) return NULL;

    cwist_jwt_chunk_t *chunks = cwist_jwt_split_chunks(token, chunk_payload_size, out_count);
    cwist_free(token);
    return chunks;
}

/**
 * @brief Reassemble sequenced chunks into a token, verify it, and return its claims.
 * @param chunks Array of sequenced chunks carrying the JWT token.
 * @param count Number of entries in @p chunks.
 * @param secret Shared HS256 signing secret.
 * @return Heap-allocated verified claims object, or NULL when assembly, parsing,
 *         signature verification, or claim validation fails.
 *
 * The caller owns the result and must release it with cwist_jwt_claims_destroy().
 */
cwist_jwt_claims *cwist_jwt_verify_chunks(const cwist_jwt_chunk_t *chunks, size_t count,
                                          const char *secret) {
    if (!chunks || count == 0 || !secret) return NULL;
    char *token = cwist_jwt_join_chunks(chunks, count);
    if (!token) return NULL;
    cwist_jwt_claims *claims = cwist_jwt_verify(token, secret);
    cwist_free(token);
    return claims;
}
