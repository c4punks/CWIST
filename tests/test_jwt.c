/**
 * @file test_jwt.c
 * @brief Unit tests for cwist JWT sign/verify API.
 */

#include <cwist/security/jwt/jwt.h>
#include <cwist/core/mem/alloc.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <time.h>
#include <cwist/core/crypto/sha256.h>
#include <stdlib.h>
#include <cjson/cJSON.h>

#ifdef CWIST_TEST_WRAP
static int fail_string;
static int fail_number;
cJSON *__real_cJSON_AddStringToObject(cJSON *object, const char *string, const char *value);
cJSON *__wrap_cJSON_AddStringToObject(cJSON *object, const char *string, const char *value) {
    if (fail_string) return NULL;
    return __real_cJSON_AddStringToObject(object, string, value);
}
cJSON *__real_cJSON_AddNumberToObject(cJSON *object, const char *string, double number);
cJSON *__wrap_cJSON_AddNumberToObject(cJSON *object, const char *string, double number) {
    if (fail_number) return NULL;
    return __real_cJSON_AddNumberToObject(object, string, number);
}
#endif

#ifdef CWIST_TEST_WRAP
static void test_allocation_failures(void) {
    fail_string = 1;
    assert(cwist_jwt_sign("{\"sub\":\"user42\"}", "secret", 3600) == NULL);
    fail_string = 0;
    fail_number = 1;
    assert(cwist_jwt_sign("{\"sub\":\"user42\"}", "secret", 3600) == NULL);
    fail_number = 0;
}
#endif

static void test_sign_and_verify(void) {
    printf("Testing JWT sign and verify...\n");

    const char *secret = "supersecret";
    const char *payload = "{\"sub\":\"user42\",\"role\":\"admin\"}";

    char *token = cwist_jwt_sign(payload, secret, 3600);
    assert(token != NULL);
    printf("  Token: %.40s...\n", token);

    cwist_jwt_claims *claims = cwist_jwt_verify(token, secret);
    assert(claims != NULL);

    const char *sub = cwist_jwt_claims_get(claims, "sub");
    assert(sub != NULL);
    assert(strcmp(sub, "user42") == 0);

    const char *role = cwist_jwt_claims_get(claims, "role");
    assert(role != NULL);
    assert(strcmp(role, "admin") == 0);

    cwist_jwt_claims_destroy(claims);
    cwist_free(token);
    printf("  Passed sign and verify.\n");
}

static void test_wrong_secret(void) {
    printf("Testing JWT reject with wrong secret...\n");

    char *token = cwist_jwt_sign("{\"sub\":\"1\"}", "correct-secret", 3600);
    assert(token != NULL);

    cwist_jwt_claims *claims = cwist_jwt_verify(token, "wrong-secret");
    assert(claims == NULL); /* must be rejected */

    cwist_free(token);
    printf("  Passed wrong secret rejection.\n");
}

static void test_tampered_payload(void) {
    printf("Testing JWT reject tampered payload...\n");

    char *token = cwist_jwt_sign("{\"sub\":\"1\",\"role\":\"user\"}", "secret", 3600);
    assert(token != NULL);

    /* Tamper: change one character in the middle of the token */
    /* Find the second dot (start of signature) */
    char *dot1 = strchr(token, '.');
    char *dot2 = dot1 ? strchr(dot1 + 1, '.') : NULL;
    assert(dot2 != NULL);
    /* Flip a byte in the payload section */
    if (dot2 - token > 2) {
        token[dot2 - token - 1] ^= 0x01;
    }

    cwist_jwt_claims *claims = cwist_jwt_verify(token, "secret");
    assert(claims == NULL); /* must be rejected */

    cwist_free(token);
    printf("  Passed tampered payload rejection.\n");
}

static void test_expired_token(void) {
    printf("Testing JWT reject expired token...\n");

    /* exp_seconds = 0 means we supply our own exp in the payload */
    /* Use a timestamp that is clearly in the past (year 2000 = Unix 946684800) */
    const char *payload = "{\"sub\":\"old\",\"exp\":946684800}";
    char *token = cwist_jwt_sign(payload, "secret", 0);
    assert(token != NULL);

    cwist_jwt_claims *claims = cwist_jwt_verify(token, "secret");
    assert(claims == NULL); /* must be rejected as expired */

    cwist_free(token);

    char recent_payload[128];
    snprintf(recent_payload, sizeof(recent_payload), "{\"sub\":\"old\",\"exp\":%ld}",
             (long)(time(NULL) - 10));
    token = cwist_jwt_sign(recent_payload, "secret", 0);
    assert(token != NULL);
    assert(cwist_jwt_verify(token, "secret") == NULL);
    claims = cwist_jwt_verify_with_leeway(token, "secret", 30);
    assert(claims != NULL);
    cwist_jwt_claims_destroy(claims);
    assert(cwist_jwt_verify_with_leeway(token, "secret", -1) == NULL);
    cwist_free(token);
    printf("  Passed expired token rejection.\n");
}

static void test_no_exp(void) {
    printf("Testing JWT without exp claim...\n");

    /* Tokens with no exp claim verify; signing one takes the opt-in (#1685). */
    const char *payload = "{\"sub\":\"neverexpires\"}";
    assert(cwist_jwt_sign(payload, "secret", 0) == NULL);
    char *token = cwist_jwt_sign(payload, "secret", CWIST_JWT_NO_EXPIRY);
    assert(token != NULL);

    cwist_jwt_claims *claims = cwist_jwt_verify(token, "secret");
    assert(claims != NULL);

    const char *sub = cwist_jwt_claims_get(claims, "sub");
    assert(sub != NULL && strcmp(sub, "neverexpires") == 0);

    cwist_jwt_claims_destroy(claims);
    cwist_free(token);
    printf("  Passed no-exp token.\n");
}

static void test_nbf_token(void) {
    printf("Testing JWT nbf validation...\n");

    time_t now = time(NULL);
    /* Far future nbf (> now + 300) must be rejected */
    char payload_future[128];
    snprintf(payload_future, sizeof(payload_future), "{\"sub\":\"future\",\"nbf\":%ld}",
             (long)(now + 3600));
    char *tok_future = cwist_jwt_sign(payload_future, "secret", CWIST_JWT_NO_EXPIRY);
    assert(tok_future != NULL);
    cwist_jwt_claims *claims_future = cwist_jwt_verify(tok_future, "secret");
    assert(claims_future == NULL);
    cwist_free(tok_future);

    /* Past nbf (e.g. 100 seconds past epoch) must NOT underflow and must be accepted */
    const char *payload_past = "{\"sub\":\"valid_nbf\",\"nbf\":100}";
    char *tok_past = cwist_jwt_sign(payload_past, "secret", CWIST_JWT_NO_EXPIRY);
    assert(tok_past != NULL);
    cwist_jwt_claims *claims_past = cwist_jwt_verify(tok_past, "secret");
    assert(claims_past != NULL);
    cwist_jwt_claims_destroy(claims_past);
    cwist_free(tok_past);

    printf("  Passed nbf token tests.\n");
}

static void test_sequenced_chunks(void) {
    printf("Testing JWT sequenced chunks...\n");

    const char *secret = "chunk-secret";
    const char *payload =
        "{\"sub\":\"user99\",\"role\":\"user\",\"data\":\"CWIST-sequenced-chunk-test\"}";
    char *token = cwist_jwt_sign(payload, secret, 3600);
    assert(token != NULL);

    size_t count = 0;
    cwist_jwt_chunk_t *chunks = cwist_jwt_split_chunks(token, 8, &count);
    assert(chunks != NULL);
    assert(count >= 3);

    /* Reassemble out of order. */
    cwist_jwt_chunk_t *shuffled =
        (cwist_jwt_chunk_t *)cwist_alloc_array(count, sizeof(cwist_jwt_chunk_t));
    assert(shuffled != NULL);
    for (size_t i = 0; i < count; i++) {
        shuffled[i].data = chunks[i].data;
        shuffled[i].len = chunks[i].len;
    }
    /* Swap first two chunks. */
    cwist_jwt_chunk_t tmp = shuffled[0];
    shuffled[0] = shuffled[1];
    shuffled[1] = tmp;

    char *rejoined = cwist_jwt_join_chunks(shuffled, count);
    assert(rejoined != NULL);
    assert(strcmp(rejoined, token) == 0);

    cwist_jwt_claims *claims = cwist_jwt_verify(rejoined, secret);
    assert(claims != NULL);
    const char *sub = cwist_jwt_claims_get(claims, "sub");
    assert(sub != NULL && strcmp(sub, "user99") == 0);

    cwist_jwt_claims_destroy(claims);
    cwist_free(rejoined);
    cwist_free(shuffled);
    cwist_jwt_chunks_free(chunks, count);
    cwist_free(token);
    printf("  Passed sequenced chunks.\n");
}

static void test_sign_verify_chunks(void) {
    printf("Testing JWT sign_chunks -> verify_chunks roundtrip...\n");

    const char *secret = "login-secret";
    const char *payload = "{\"sub\":\"login-user\",\"role\":\"admin\"}";

    size_t count = 0;
    cwist_jwt_chunk_t *chunks = cwist_jwt_sign_chunks(payload, secret, 3600, 12, &count);
    assert(chunks != NULL);
    assert(count >= 3);

    /* Shuffle chunks to simulate out-of-order network arrival. */
    cwist_jwt_chunk_t *shuffled =
        (cwist_jwt_chunk_t *)cwist_alloc_array(count, sizeof(cwist_jwt_chunk_t));
    assert(shuffled != NULL);
    for (size_t i = 0; i < count; i++) {
        shuffled[i].data = chunks[i].data;
        shuffled[i].len = chunks[i].len;
    }
    for (size_t i = 0; i < count; i++) {
        size_t j = (i + 1) % count;
        cwist_jwt_chunk_t tmp = shuffled[i];
        shuffled[i] = shuffled[j];
        shuffled[j] = tmp;
    }

    cwist_jwt_claims *claims = cwist_jwt_verify_chunks(shuffled, count, secret);
    assert(claims != NULL);

    const char *sub = cwist_jwt_claims_get(claims, "sub");
    assert(sub != NULL && strcmp(sub, "login-user") == 0);

    const char *role = cwist_jwt_claims_get(claims, "role");
    assert(role != NULL && strcmp(role, "admin") == 0);

    cwist_jwt_claims_destroy(claims);
    cwist_free(shuffled);
    cwist_jwt_chunks_free(chunks, count);
    printf("  Passed sign/verify chunks.\n");
}

static void test_malformed_b64url_remainder(void) {
    printf("Testing JWT reject malformed base64 remainder (rem == 1)...\n");

    const char *secret = "secret";
    char *token = cwist_jwt_sign("{\"sub\":\"test\"}", secret, 3600);
    assert(token != NULL);

    /* Construct an invalid token by appending a single character to the payload (length % 4 == 1)
     */
    char malformed[512];
    char *dot1 = strchr(token, '.');
    char *dot2 = dot1 ? strchr(dot1 + 1, '.') : NULL;
    assert(dot1 && dot2);

    size_t header_len = (size_t)(dot1 - token);
    size_t payload_len = (size_t)(dot2 - dot1 - 1);
    /* Make payload section length % 4 == 1 */
    size_t new_payload_len = ((payload_len / 4) * 4) + 1;
    snprintf(malformed, sizeof(malformed), "%.*s.%.*s.%s", (int)header_len, token,
             (int)new_payload_len, dot1 + 1, dot2 + 1);

    cwist_jwt_claims *claims = cwist_jwt_verify(malformed, secret);
    assert(claims == NULL); /* Must be rejected */

    cwist_free(token);
    printf("  Passed malformed base64 remainder rejection.\n");
}

static void test_corrupt_chunk_feed(void) {
    printf("Testing JWT join chunks failure handling on feed error...\n");

    /* Single chunk with corrupted seq total (e.g. index > total) */
    cwist_jwt_chunk_t corrupt_chunk;
    corrupt_chunk.data = (uint8_t *)cwist_alloc(16);
    assert(corrupt_chunk.data != NULL);
    /* Manually craft chunk with chunk index 5 of 2 (invalid) */
    snprintf((char *)corrupt_chunk.data, 16, "[5/2]test");
    corrupt_chunk.len = strlen((char *)corrupt_chunk.data);

    char *joined = cwist_jwt_join_chunks(&corrupt_chunk, 1);
    assert(joined == NULL);

    cwist_free(corrupt_chunk.data);
    printf("  Passed corrupt chunk feed rejection.\n");
}

static void test_malformed_time_claim_types(void) {
    printf("Testing JWT malformed exp and nbf types...\n");
    const char *payloads[] = {"{\"sub\":\"bad\",\"exp\":\"0\"}", "{\"sub\":\"bad\",\"nbf\":null}"};
    for (size_t i = 0; i < 2; i++) {
        char *token = cwist_jwt_sign(payloads[i], "secret", CWIST_JWT_NO_EXPIRY);
        assert(token != NULL);
        cwist_jwt_claims *claims = cwist_jwt_verify(token, "secret");
        assert(claims == NULL);
        cwist_free(token);
    }
    printf("  Passed malformed time claim rejection.\n");
}

static void test_input_shape_and_time_bounds(void) {
    printf("Testing JWT input shapes and time bounds...\n");
    assert(cwist_jwt_sign("[1,2,3]", "secret", 0) == NULL);
    assert(cwist_jwt_sign("{\"sub\":\"1\"} trailing", "secret", 0) == NULL);
    assert(cwist_jwt_sign("{\"sub\":\"1\"}", "secret", LONG_MAX) == NULL);

    char *token = cwist_jwt_sign("{\"sub\":\"future\",\"nbf\":1e300}", "secret", CWIST_JWT_NO_EXPIRY);
    assert(token != NULL);
    assert(cwist_jwt_verify(token, "secret") == NULL);
    cwist_free(token);

    token = cwist_jwt_sign("{\"sub\":\"bad\",\"exp\":1e300}", "secret", 0);
    assert(token != NULL);
    assert(cwist_jwt_verify(token, "secret") == NULL);
    cwist_free(token);

    /* #1685: no lifetime and no "exp" is refused unless asked for. */
    assert(cwist_jwt_sign("{\"sub\":\"1\"}", "secret", 0) == NULL);
    assert(cwist_jwt_sign("{\"sub\":\"1\"}", "secret", -5) == NULL);
    token = cwist_jwt_sign("{\"sub\":\"1\"}", "secret", CWIST_JWT_NO_EXPIRY);
    assert(token != NULL);
    cwist_jwt_claims *claims = cwist_jwt_verify(token, "secret");
    assert(claims && !cJSON_GetObjectItemCaseSensitive(cwist_jwt_claims_json(claims), "exp"));
    cwist_jwt_claims_destroy(claims);
    cwist_free(token);
    /* A payload "exp" wins over exp_seconds. */
    token = cwist_jwt_sign("{\"sub\":\"1\",\"exp\":9999999999}", "secret", 60);
    assert(token != NULL);
    claims = cwist_jwt_verify(token, "secret");
    assert(claims);
    const cJSON *exp = cJSON_GetObjectItemCaseSensitive(cwist_jwt_claims_json(claims), "exp");
    assert(exp && cJSON_IsNumber(exp) && exp->valuedouble == 9999999999.0);
    cwist_jwt_claims_destroy(claims);
    cwist_free(token);
    /* #1733: 2^63 (INT64_MAX rounded up in double) must be rejected. */
    token = cwist_jwt_sign("{\"sub\":\"1\",\"exp\":9223372036854775808}", "secret", 0);
    assert(token != NULL);
    assert(cwist_jwt_verify(token, "secret") == NULL);
    cwist_free(token);

    token = cwist_jwt_sign("{\"sub\":\"1\",\"nbf\":9223372036854775808}", "secret",
                           CWIST_JWT_NO_EXPIRY);
    assert(token != NULL);
    assert(cwist_jwt_verify(token, "secret") == NULL);
    cwist_free(token);
    printf("  Passed input shape and time bounds.\n");
}

static void test_b64url(const unsigned char *input, size_t len, char *out) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t pos = 0;
    for (size_t i = 0; i < len; i += 3) {
        size_t remaining = len - i;
        uint32_t value = (uint32_t)input[i] << 16;
        if (remaining > 1) value |= (uint32_t)input[i + 1] << 8;
        if (remaining > 2) value |= input[i + 2];
        out[pos++] = alphabet[(value >> 18) & 63];
        out[pos++] = alphabet[(value >> 12) & 63];
        if (remaining > 1) out[pos++] = alphabet[(value >> 6) & 63];
        if (remaining > 2) out[pos++] = alphabet[value & 63];
    }
    out[pos] = '\0';
}

static char *sign_test_token(const char *header, const char *payload, const char *secret) {
    char header64[256], payload64[512], signature64[64];
    test_b64url((const unsigned char *)header, strlen(header), header64);
    test_b64url((const unsigned char *)payload, strlen(payload), payload64);
    char signing_input[1024];
    int input_len = snprintf(signing_input, sizeof(signing_input), "%s.%s", header64, payload64);
    assert(input_len > 0 && (size_t)input_len < sizeof(signing_input));
    unsigned char signature[CWIST_SHA256_DIGEST_LEN];
    assert(cwist_hmac_sha256((const uint8_t *)secret, strlen(secret),
                             (const uint8_t *)signing_input, (size_t)input_len, signature));
    test_b64url(signature, sizeof(signature), signature64);
    size_t token_len = strlen(signing_input) + strlen(signature64) + 2;
    char *token = malloc(token_len);
    assert(token != NULL);
    snprintf(token, token_len, "%s.%s", signing_input, signature64);
    return token;
}

static void test_crit_and_exact_expiry(void) {
    char *token = sign_test_token("{\"alg\":\"HS256\",\"typ\":\"JWT\",\"crit\":[\"exp\"]}",
                                  "{\"sub\":\"1\"}", "secret");
    assert(cwist_jwt_verify(token, "secret") == NULL);
    free(token);

    char payload[128];
    snprintf(payload, sizeof(payload), "{\"sub\":\"1\",\"exp\":%ld}", (long)time(NULL));
    token = sign_test_token("{\"alg\":\"HS256\",\"typ\":\"JWT\"}", payload, "secret");
    assert(cwist_jwt_verify(token, "secret") == NULL);
    free(token);
}

static void test_duplicate_members(void) {
    assert(cwist_jwt_sign("{\"sub\":\"first\",\"sub\":\"second\"}", "secret", 0) == NULL);

    char *token = sign_test_token("{\"alg\":\"HS256\",\"alg\":\"none\",\"typ\":\"JWT\"}",
                                  "{\"sub\":\"1\"}", "secret");
    assert(cwist_jwt_verify(token, "secret") == NULL);
    free(token);

    token = sign_test_token("{\"alg\":\"HS256\",\"typ\":\"JWT\"}",
                            "{\"exp\":4102444800,\"exp\":0}", "secret");
    assert(cwist_jwt_verify(token, "secret") == NULL);
    free(token);

    token = sign_test_token("{\"alg\":\"HS256\",\"typ\":\"JWT\"}",
                            "{\"nbf\":0,\"nbf\":4102444800}", "secret");
    assert(cwist_jwt_verify(token, "secret") == NULL);
    free(token);
}

static void test_embedded_nul_claims(void) {
    printf("Testing embedded NUL rejection in JWT claims...\n");
    assert(cwist_jwt_sign("{\"sub\":\"alice\\u0000suffix\"}", "secret", 0) == NULL);
    assert(cwist_jwt_sign("{\"sub\":\"alice\",\"jti\":\"token-id\\u0000suffix\"}", "secret", 0) == NULL);

    char *token = sign_test_token("{\"alg\":\"HS256\",\"typ\":\"JWT\"}",
                                  "{\"sub\":\"alice\\u0000suffix\"}", "secret");
    assert(cwist_jwt_verify(token, "secret") == NULL);
    free(token);

    token = sign_test_token("{\"alg\":\"HS256\",\"typ\":\"JWT\"}",
                            "{\"sub\":\"alice\",\"jti\":\"id-123\\u0000suffix\"}", "secret");
    assert(cwist_jwt_verify(token, "secret") == NULL);
    free(token);

    token = cwist_jwt_sign("{\"sub\":\"alice\\\\u0000suffix\",\"jti\":\"id\\\\u0000suffix\"}", "secret",
                           CWIST_JWT_NO_EXPIRY);
    assert(token != NULL);
    cwist_jwt_claims *claims = cwist_jwt_verify(token, "secret");
    assert(claims != NULL);
    assert(strcmp(cwist_jwt_claims_get(claims, "sub"), "alice\\u0000suffix") == 0);
    assert(strcmp(cwist_jwt_claims_get(claims, "jti"), "id\\u0000suffix") == 0);
    cwist_jwt_claims_destroy(claims);
    cwist_free(token);
    printf("  Passed embedded NUL claim rejection.\n");
}

/* #1508: an empty HS256 secret is a zero-length HMAC key, so anyone could
 * mint tokens. Signing and verification must both refuse it. */
static void test_empty_secret_rejected(void) {
    printf("Testing empty HS256 secret rejection...\n");
    assert(cwist_jwt_sign("{\"sub\":\"1\"}", "", 3600) == NULL);

    char *token = cwist_jwt_sign("{\"sub\":\"1\"}", "real-secret", 3600);
    assert(token != NULL);
    assert(cwist_jwt_verify(token, "") == NULL);
    assert(cwist_jwt_verify_with_leeway(token, "", 30) == NULL);
    cwist_free(token);

    /* Hand-build "header.payload.HMAC(key="")" and check it never verifies. */
    const char *signing_input = "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxIn0";
    uint8_t mac[32];
    assert(cwist_hmac_sha256((const uint8_t *)"", 0, (const uint8_t *)signing_input,
                             strlen(signing_input), mac));
    static const char b64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    char forged[256];
    size_t n = (size_t)snprintf(forged, sizeof(forged), "%s.", signing_input);
    for (size_t i = 0; i < 32; i += 3) {
        uint32_t v = (uint32_t)mac[i] << 16;
        if (i + 1 < 32) v |= (uint32_t)mac[i + 1] << 8;
        if (i + 2 < 32) v |= mac[i + 2];
        forged[n++] = b64[(v >> 18) & 63];
        forged[n++] = b64[(v >> 12) & 63];
        if (i + 1 < 32) forged[n++] = b64[(v >> 6) & 63];
        if (i + 2 < 32) forged[n++] = b64[v & 63];
    }
    forged[n] = '\0';
    assert(cwist_jwt_verify(forged, "") == NULL);
    size_t count = 0;
    assert(cwist_jwt_sign_chunks("{\"sub\":\"1\"}", "", 3600, 8, &count) == NULL);
}

/* #1868: exp_seconds == 0 requires a numeric "exp", and large leeway > now
 * must never bypass expiry for negative/far-past exp timestamps. */
static void test_non_numeric_exp_and_large_leeway(void) {
    printf("Testing non-numeric exp signing rejection and large leeway expiry...\n");

    assert(cwist_jwt_sign("{\"sub\":\"u\",\"exp\":\"never\"}", "secret", 0) == NULL);
    assert(cwist_jwt_sign("{\"sub\":\"u\",\"exp\":null}", "secret", 0) == NULL);
    assert(cwist_jwt_sign("{\"sub\":\"u\",\"exp\":true}", "secret", 0) == NULL);
    assert(cwist_jwt_sign("{\"sub\":\"u\",\"exp\":[]}", "secret", 0) == NULL);
    assert(cwist_jwt_sign("{\"sub\":\"u\",\"exp\":{}}", "secret", 0) == NULL);

    time_t now = time(NULL);
    assert(now > 0);
    long large_leeway = (long)now + 1000L; /* strictly greater than now */

    /* exp = -2000 -> exp + large_leeway = now - 1000 <= now -> must be expired. */
    char *tok_expired = cwist_jwt_sign("{\"sub\":\"u\",\"exp\":-2000}", "secret", 0);
    assert(tok_expired != NULL);
    assert(cwist_jwt_verify_with_leeway(tok_expired, "secret", large_leeway) == NULL);
    cwist_free(tok_expired);

    /* exp = -500 -> exp + large_leeway = now + 500 > now -> valid within leeway. */
    char *tok_valid = cwist_jwt_sign("{\"sub\":\"u\",\"exp\":-500}", "secret", 0);
    assert(tok_valid != NULL);
    cwist_jwt_claims *claims = cwist_jwt_verify_with_leeway(tok_valid, "secret", large_leeway);
    assert(claims != NULL);
    cwist_jwt_claims_destroy(claims);
    cwist_free(tok_valid);

    /* Very negative exp with huge leeway must still be rejected without overflow. */
    char *tok_ancient = cwist_jwt_sign("{\"sub\":\"u\",\"exp\":-1000000000000}", "secret", 0);
    assert(tok_ancient != NULL);
    assert(cwist_jwt_verify_with_leeway(tok_ancient, "secret", (long)now + 500000000000L) == NULL);
    cwist_free(tok_ancient);

    printf("  Passed non-numeric exp and large leeway checks.\n");
}

static void test_claims_check(void) {
    printf("Testing cwist_jwt_claims_check...\n");
    const char *secret = "claims-check-secret";

    assert(!cwist_jwt_claims_check(NULL, NULL, NULL, NULL));

    /* String aud + iss + sub */
    char *tok1 = cwist_jwt_sign(
        "{\"iss\":\"https://auth.example\",\"aud\":\"api\",\"sub\":\"user-7\"}", secret, 3600);
    assert(tok1 != NULL);
    cwist_jwt_claims *c1 = cwist_jwt_verify(tok1, secret);
    assert(c1 != NULL);
    assert(cwist_jwt_claims_check(c1, NULL, NULL, NULL));
    assert(cwist_jwt_claims_check(c1, "https://auth.example", "api", "user-7"));
    assert(cwist_jwt_claims_check(c1, "https://auth.example", NULL, NULL));
    assert(cwist_jwt_claims_check(c1, NULL, "api", NULL));
    assert(cwist_jwt_claims_check(c1, NULL, NULL, "user-7"));
    assert(!cwist_jwt_claims_check(c1, "https://other.example", "api", "user-7"));
    assert(!cwist_jwt_claims_check(c1, "https://auth.example", "web", "user-7"));
    assert(!cwist_jwt_claims_check(c1, "https://auth.example", "api", "user-8"));
    cwist_jwt_claims_destroy(c1);
    cwist_free(tok1);

    /* Array aud */
    char *tok2 = cwist_jwt_sign(
        "{\"iss\":\"issuer\",\"aud\":[\"svc-a\",\"svc-b\"],\"sub\":\"alice\"}", secret, 3600);
    assert(tok2 != NULL);
    cwist_jwt_claims *c2 = cwist_jwt_verify(tok2, secret);
    assert(c2 != NULL);
    assert(cwist_jwt_claims_check(c2, "issuer", "svc-a", "alice"));
    assert(cwist_jwt_claims_check(c2, "issuer", "svc-b", "alice"));
    assert(!cwist_jwt_claims_check(c2, "issuer", "svc-c", "alice"));
    cwist_jwt_claims_destroy(c2);
    cwist_free(tok2);

    /* Empty aud array and non-string aud/iss/sub rejected */
    char *tok3 = cwist_jwt_sign("{\"iss\":123,\"aud\":[],\"sub\":true}", secret, 3600);
    assert(tok3 != NULL);
    cwist_jwt_claims *c3 = cwist_jwt_verify(tok3, secret);
    assert(c3 != NULL);
    assert(!cwist_jwt_claims_check(c3, "123", NULL, NULL));
    assert(!cwist_jwt_claims_check(c3, NULL, "any", NULL));
    assert(!cwist_jwt_claims_check(c3, NULL, NULL, "true"));
    cwist_jwt_claims_destroy(c3);
    cwist_free(tok3);

    /* Mixed non-string element in aud array rejected */
    char *tok4 = cwist_jwt_sign("{\"aud\":[\"svc-a\",42]}", secret, 3600);
    assert(tok4 != NULL);
    cwist_jwt_claims *c4 = cwist_jwt_verify(tok4, secret);
    assert(c4 != NULL);
    assert(!cwist_jwt_claims_check(c4, NULL, "svc-a", NULL));
    cwist_jwt_claims_destroy(c4);
    cwist_free(tok4);

    printf("  Passed cwist_jwt_claims_check.\n");
}

int main(void) {
    test_empty_secret_rejected();
#ifdef CWIST_TEST_WRAP
    test_allocation_failures();
#endif
    test_input_shape_and_time_bounds();
    test_malformed_time_claim_types();
    test_non_numeric_exp_and_large_leeway();
    test_claims_check();
    test_sign_and_verify();
    test_wrong_secret();
    test_tampered_payload();
    test_expired_token();
    test_no_exp();
    test_nbf_token();
    test_sequenced_chunks();
    test_sign_verify_chunks();
    test_malformed_b64url_remainder();
    test_corrupt_chunk_feed();
    test_crit_and_exact_expiry();
    test_duplicate_members();
    test_embedded_nul_claims();
    printf("All JWT tests passed!\n");
    return 0;
}
