/**
 * @file test_jwt_asym.c
 * @brief Unit tests for the ES256/Ed25519 JWT sign/verify API (issue #401).
 */

#include <cwist/security/jwt/jwt.h>
#include <cwist/core/mem/alloc.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <time.h>

static const char EC256_PRIV[] =
    "-----BEGIN EC PRIVATE KEY-----\n"
    "MHcCAQEEIDC7BCqt+gWMBQEEX7581vxye5WCTZNUlp2OdYdHwbYSoAoGCCqGSM49\n"
    "AwEHoUQDQgAEQlZeTKbWplC+kWKJzbfp82Ig7o1N0Pdin5CkqfUEO+prdr/XnLjp\n"
    "vFFp2mMpAudMNv4Uw8BmpCLrUSeUF1jZKQ==\n"
    "-----END EC PRIVATE KEY-----\n";

static const char EC256_PUB[] =
    "-----BEGIN PUBLIC KEY-----\n"
    "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEQlZeTKbWplC+kWKJzbfp82Ig7o1N\n"
    "0Pdin5CkqfUEO+prdr/XnLjpvFFp2mMpAudMNv4Uw8BmpCLrUSeUF1jZKQ==\n"
    "-----END PUBLIC KEY-----\n";

/* A second, unrelated P-256 public key (wrong key for EC256_PRIV). */
static const char EC384_PUB[] =
    "-----BEGIN PUBLIC KEY-----\n"
    "MHYwEAYHKoZIzj0CAQYFK4EEACIDYgAEbXVPxWIYXmEE7dBlWKelC/KkxkNtUJR5\n"
    "UDg+kRhwUuQuxZhEwzcCWulAG0grdNytmLGBpLw6FrOCcK5SKnuRFRtedgalGaVA\n"
    "vsHAKcg5zwTC6LLEWoSzHh8/FqbfpGEl\n"
    "-----END PUBLIC KEY-----\n";

static const char ED25519_PRIV[] =
    "-----BEGIN PRIVATE KEY-----\n"
    "MC4CAQAwBQYDK2VwBCIEIOg0tgwevnUolReLx+S+Kq+tiity9wj7HtCnqnU45TLD\n"
    "-----END PRIVATE KEY-----\n";

static const char ED25519_PUB[] =
    "-----BEGIN PUBLIC KEY-----\n"
    "MCowBQYDK2VwAyEAm1eSBuXZV0PVcazp/ZYocHlQfQJVEDOmhcRNj3X1sdI=\n"
    "-----END PUBLIC KEY-----\n";

static const char RSA2048_PRIV[] =
    "-----BEGIN PRIVATE KEY-----\n"
    "MIIEvgIBADANBgkqhkiG9w0BAQEFAASCBKgwggSkAgEAAoIBAQD3BDjZgeCJ6SXk\n"
    "hRj2JlkLxgDyk1hBG9sPPM8h0WsCi4SFIsb5wfgyc9+ALaP1z8YervoNFI1Ss8KS\n"
    "MO04Iq7y3nOi1zi/pG4RooWmiTAyJ8pXPq5058M/4jz0Q1L7TFeJ97wUtKej+Oww\n"
    "ngnKLRmoIhJhUR+zkD3eJmg64VuwkjIj21s/WjNtw75nAOSysOPrOIxqh2qmNw95\n"
    "Q+EkmZCglsV6KgrKoJO52LeO1Ws3sVoOCVd311keJz5UmisolDPT9EQBVxlJYAZQ\n"
    "HgbzKvwQul6UloR5D4r8ZMrK7D4+v/OLTYTQEw8vOwAxVWe+Rk5jhwih9iqNRFK4\n"
    "HHlSWgHlAgMBAAECggEACkdDslFELZjk+cBMDJoF5IaFrZJR/suQ7u5h1A9pu35g\n"
    "skWDMAtRL5BAwY2kn+rYXJh9USQEyWcvdnPQuyA+VV7KQwFfnCHUbqlrlEVrGvsq\n"
    "4Tx7d+PY7QSV8rgGcOx5TAVh7x6hRyJpeZBp6d68jZF1YFVG02ryGBdTCPgtn4gw\n"
    "3nNEzfZUV2rYqLQkNvBes+O5I914Kz+3SVStdgcUGAE9Ji5c6wqkrx98B1qsHjEz\n"
    "NsN4hWLugIZOF/GEpWvzIzLPlyDWj0Is/tcguKoF2DaYVqTS1abMr4n8A4L4w7sQ\n"
    "b2B5Qn7NBpYAE96oi6Kw1as8VSfQbtTxD/WPzco9tQKBgQD8HzRHcYv5g7rufUHA\n"
    "xCx1IvGcxGFfhdZ2xxcThMAdph9fsqmBQtxU8qfIDETDS2aNuw5ePSvShExIQwsm\n"
    "ptK14lzbMqKdOQ/NMEiRqQUqV9Fx09gOpBZUz0O3gSz/P5fxV1d9KGD9FYR7RU/p\n"
    "7kARjaKKkZz9DMonXQkqrsnrRwKBgQD60On8sFDfiQr20eu9OUgapSChxUIb9Oxr\n"
    "6ai9OUk+fmzGbqWz7KFxZjOMxH5+WUCfFEz+l/C5EEBKEHf2blyF0L1a62QP6ND/\n"
    "S5GIdbrwxerYK+9rLeiQXAEbCIErB272nWR2VnyzP9L+yQfMpBF1aLVFy54HC8EO\n"
    "Q3Q1ooancwKBgQDqZwyQ+9V6xumN/7CZSwpWYYWnDcHGMMXDKriesgZ3ylJTA+Wq\n"
    "QwJcjDpHuHhZ5glT7jyei1rp34yYhpSge+tdpTZVqU8cw8eYKrLdkfo2cu1MWfv/\n"
    "KLmGYikAPD4clgBrJpw1xcveoRnKDhgNUzAH4dnj4RvG/RQZ4tq570XV0wKBgQDg\n"
    "89zY2N5ADq65vn87gJOt6ipBTSVE47/j7XZ8+FM77LHsqzKNFA+cIHjdqSJ2eeBe\n"
    "jRudQHMT2IKAqxKdAFCVaClc0UA2kK5aOtG1XTokVq6R4Z3jOBKc3xfSwibvi8Q3\n"
    "BeUjyeAf+H9qKq2HGiPadOYYSk5arW0iONeSf0lcBwKBgFRjxpyeqpXjp48aTR8c\n"
    "wL7BUkinFRgY8cZ2ytYjtEfRbTLCohBeaTjpLOtjY8po2j0N7z/VW3Nq/aVgZcsw\n"
    "rJSNUl22QbsmrKSaByoMOGJ798UsGYO+da6m2E2H/QDBel95girGTmv0Mnb/5m6c\n"
    "MJk3uaWj0gicc82durMbweIH\n"
    "-----END PRIVATE KEY-----\n";

static const char RSA2048_PUB[] =
    "-----BEGIN PUBLIC KEY-----\n"
    "MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA9wQ42YHgiekl5IUY9iZZ\n"
    "C8YA8pNYQRvbDzzPIdFrAouEhSLG+cH4MnPfgC2j9c/GHq76DRSNUrPCkjDtOCKu\n"
    "8t5zotc4v6RuEaKFpokwMifKVz6udOfDP+I89ENS+0xXife8FLSno/jsMJ4Jyi0Z\n"
    "qCISYVEfs5A93iZoOuFbsJIyI9tbP1ozbcO+ZwDksrDj6ziMaodqpjcPeUPhJJmQ\n"
    "oJbFeioKyqCTudi3jtVrN7FaDglXd9dZHic+VJorKJQz0/REAVcZSWAGUB4G8yr8\n"
    "ELpelJaEeQ+K/GTKyuw+Pr/zi02E0BMPLzsAMVVnvkZOY4cIofYqjURSuBx5UloB\n"
    "5QIDAQAB\n"
    "-----END PUBLIC KEY-----\n";

static const char RSA2048_OTHER_PUB[] =
    "-----BEGIN PUBLIC KEY-----\n"
    "MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAsHBSVntbdIC2LNtKvSmp\n"
    "9L151hbU/YpOhdYz34DVdX7worV5ocEYoXLBbcDSqc4/ATWWAabgiLPAiSibxbSF\n"
    "7ZytJ/VOrOa6FRRD+WJ93pSe6hfN5RnwHfrxSfJm23Y8ONt/gJG2aj5iebZD3Lan\n"
    "L3tBLslPVpG300tqLzbQPToZJwSq6EeUug8YI8RTZampWMWjzIbThBkkMze065Li\n"
    "7vjaqWLwkxJ49roKSpOIHFlycZxy77lToTm8iIev3yMIJXjBRymo3GmMgaNphH0K\n"
    "74QlXSegPiXpqfZpAKoqjnwNRVmMHWJ0+XHIbgkQPMdQkWgCKmFshtT+KV4tFgLE\n"
    "uQIDAQAB\n"
    "-----END PUBLIC KEY-----\n";

/* base64url of {"alg":"ES256","typ":"JWT"} */
static const char ES256_HDR[] = "eyJhbGciOiJFUzI1NiIsInR5cCI6IkpXVCJ9";
/* base64url of {"alg":"ES256","typ":"JWT","kid":"key-1"} */
static const char ES256_KID_HDR[] = "eyJhbGciOiJFUzI1NiIsInR5cCI6IkpXVCIsImtpZCI6ImtleS0xIn0";
/* base64url of {"alg":"RS256","typ":"JWT"} */
static const char RS256_HDR[] = "eyJhbGciOiJSUzI1NiIsInR5cCI6IkpXVCJ9";
/* base64url of {"alg":"EdDSA","typ":"JWT"} */
#ifndef CWIST_TLS_MBEDTLS
static const char EDDSA_HDR[] = "eyJhbGciOiJFZERTQSIsInR5cCI6IkpXVCJ9";
#endif

static void test_es256_round_trip(void) {
    printf("Testing ES256 sign/verify round trip...\n");

    char *token = cwist_jwt_sign_es256("{\"sub\":\"user42\",\"role\":\"admin\"}", EC256_PRIV, NULL,
                                       3600);
    assert(token != NULL);
    assert(strncmp(token, ES256_HDR, strlen(ES256_HDR)) == 0);

    cwist_jwt_claims *claims = cwist_jwt_verify_es256(token, EC256_PUB);
    assert(claims != NULL);
    const char *sub = cwist_jwt_claims_get(claims, "sub");
    assert(sub != NULL && strcmp(sub, "user42") == 0);
    const char *role = cwist_jwt_claims_get(claims, "role");
    assert(role != NULL && strcmp(role, "admin") == 0);
    cwist_jwt_claims_destroy(claims);

    /* The private key must verify too (public half is used). */
    claims = cwist_jwt_verify_es256(token, EC256_PRIV);
    assert(claims != NULL);
    cwist_jwt_claims_destroy(claims);

    cwist_free(token);
    printf("  Passed ES256 round trip.\n");
}

static void test_es256_kid_header(void) {
    printf("Testing ES256 kid header...\n");

    char *token = cwist_jwt_sign_es256("{\"sub\":\"1\"}", EC256_PRIV, "key-1", CWIST_JWT_NO_EXPIRY);
    assert(token != NULL);
    assert(strncmp(token, ES256_KID_HDR, strlen(ES256_KID_HDR)) == 0);

    cwist_jwt_claims *claims = cwist_jwt_verify_es256(token, EC256_PUB);
    assert(claims != NULL);
    cwist_jwt_claims_destroy(claims);
    cwist_free(token);
    printf("  Passed ES256 kid header.\n");
}

static void test_es256_wrong_key(void) {
    printf("Testing ES256 reject wrong key...\n");

    char *token = cwist_jwt_sign_es256("{\"sub\":\"1\"}", EC256_PRIV, NULL, 3600);
    assert(token != NULL);

    /* A P-384 key has the wrong curve; verification must fail, not crash. */
    assert(cwist_jwt_verify_es256(token, EC384_PUB) == NULL);

    cwist_free(token);
    printf("  Passed ES256 wrong key rejection.\n");
}

static void test_alg_confusion(void) {
    printf("Testing cross-algorithm rejection...\n");

    /* An HS256 token must never verify as ES256 or EdDSA. */
    char *hs = cwist_jwt_sign("{\"sub\":\"1\"}", "secret", 3600);
    assert(hs != NULL);
    assert(cwist_jwt_verify_es256(hs, EC256_PUB) == NULL);
    assert(cwist_jwt_verify_ed25519(hs, ED25519_PUB) == NULL);
    cwist_free(hs);

    /* An ES256 token must never verify as HS256 (RFC 8725 alg confusion). */
    char *es = cwist_jwt_sign_es256("{\"sub\":\"1\"}", EC256_PRIV, NULL, 3600);
    assert(es != NULL);
    assert(cwist_jwt_verify(es, "secret") == NULL);
    assert(cwist_jwt_verify_ed25519(es, ED25519_PUB) == NULL);
    cwist_free(es);

#ifndef CWIST_TLS_MBEDTLS
    /* An EdDSA token must never verify as HS256 or ES256. */
    char *ed = cwist_jwt_sign_ed25519("{\"sub\":\"1\"}", ED25519_PRIV, NULL, 3600);
    assert(ed != NULL);
    assert(cwist_jwt_verify(ed, "secret") == NULL);
    assert(cwist_jwt_verify_es256(ed, EC256_PUB) == NULL);
    cwist_free(ed);
#else
    /* EdDSA has no mbedTLS 3.6 implementation: signing fails, and failing
     * closed is itself the cross-algorithm safety property. */
    assert(cwist_jwt_sign_ed25519("{\"sub\":\"1\"}", ED25519_PRIV, NULL, 3600) == NULL);
#endif

    printf("  Passed cross-algorithm rejection.\n");
}

static void test_es256_key_type_mismatch(void) {
    printf("Testing ES256 key type mismatch...\n");

    /* An Ed25519 private key is not usable for ES256 signing. */
    assert(cwist_jwt_sign_es256("{\"sub\":\"1\"}", ED25519_PRIV, NULL, 0) == NULL);
    /* An EC P-384 private key is not usable for ES256 signing either: wrong curve. */
    assert(cwist_jwt_sign_ed25519("{\"sub\":\"1\"}", EC256_PRIV, NULL, 0) == NULL);
    /* Garbage PEM must fail cleanly. */
    assert(cwist_jwt_sign_es256("{\"sub\":\"1\"}", "not a pem", NULL, 0) == NULL);
    assert(cwist_jwt_verify_es256("a.b.c", "not a pem") == NULL);

    printf("  Passed ES256 key type mismatch.\n");
}

#ifndef CWIST_TLS_MBEDTLS
static void test_ed25519_round_trip(void) {
    printf("Testing Ed25519 sign/verify round trip...\n");

    char *token = cwist_jwt_sign_ed25519("{\"sub\":\"alice\",\"scope\":\"read\"}", ED25519_PRIV,
                                         NULL, 3600);
    assert(token != NULL);
    assert(strncmp(token, EDDSA_HDR, strlen(EDDSA_HDR)) == 0);

    cwist_jwt_claims *claims = cwist_jwt_verify_ed25519(token, ED25519_PUB);
    assert(claims != NULL);
    const char *sub = cwist_jwt_claims_get(claims, "sub");
    assert(sub != NULL && strcmp(sub, "alice") == 0);
    cwist_jwt_claims_destroy(claims);

    /* Tampered payload must not verify. */
    char *dot1 = strchr(token, '.');
    assert(dot1 != NULL && dot1[1] != '\0');
    dot1[1] = (dot1[1] == 'A') ? 'B' : 'A';
    assert(cwist_jwt_verify_ed25519(token, ED25519_PUB) == NULL);

    cwist_free(token);
    printf("  Passed Ed25519 round trip.\n");
}
#endif /* !CWIST_TLS_MBEDTLS */

static void test_es256_expired(void) {
    printf("Testing ES256 expired token rejection...\n");

    char payload[128];
    snprintf(payload, sizeof(payload), "{\"sub\":\"1\",\"exp\":%ld}",
             (long)(time(NULL) - 400)); /* beyond the 300s leeway */
    char *token = cwist_jwt_sign_es256(payload, EC256_PRIV, NULL, 0);
    assert(token != NULL);
    assert(cwist_jwt_verify_es256(token, EC256_PUB) == NULL);
    cwist_free(token);

    printf("  Passed ES256 expired rejection.\n");
}

static void test_asym_non_numeric_exp(void) {
    printf("Testing asymmetric sign rejects non-numeric exp when exp_seconds == 0...\n");

    assert(cwist_jwt_sign_es256("{\"sub\":\"1\",\"exp\":\"never\"}", EC256_PRIV, NULL, 0) == NULL);
    assert(cwist_jwt_sign_es256("{\"sub\":\"1\",\"exp\":null}", EC256_PRIV, NULL, 0) == NULL);
    assert(cwist_jwt_sign_es256("{\"sub\":\"1\",\"exp\":false}", EC256_PRIV, NULL, 0) == NULL);
#ifndef CWIST_TLS_MBEDTLS
    assert(cwist_jwt_sign_ed25519("{\"sub\":\"1\",\"exp\":\"never\"}", ED25519_PRIV, NULL, 0) ==
           NULL);
    assert(cwist_jwt_sign_ed25519("{\"sub\":\"1\",\"exp\":null}", ED25519_PRIV, NULL, 0) == NULL);
#endif

    printf("  Passed asymmetric non-numeric exp rejection.\n");
}

static void test_rs256_round_trip_and_security(void) {
    printf("Testing RS256 sign/verify round trip and security checks...\n");

    char *token = cwist_jwt_sign_rs256(
        "{\"iss\":\"cwist\",\"aud\":[\"api\",\"admin\"],\"sub\":\"rsa-user\"}", RSA2048_PRIV,
        3600);
    assert(token != NULL);
    assert(strncmp(token, RS256_HDR, strlen(RS256_HDR)) == 0);

    cwist_jwt_claims *claims = cwist_jwt_verify_rs256(token, RSA2048_PUB);
    assert(claims != NULL);
    assert(cwist_jwt_claims_check(claims, "cwist", "api", "rsa-user"));
    assert(cwist_jwt_claims_check(claims, "cwist", "admin", "rsa-user"));
    assert(!cwist_jwt_claims_check(claims, "cwist", "other", "rsa-user"));
    cwist_jwt_claims_destroy(claims);

    /* Private key also verifies (public half used). */
    claims = cwist_jwt_verify_rs256(token, RSA2048_PRIV);
    assert(claims != NULL);
    cwist_jwt_claims_destroy(claims);

    /* Wrong RSA key rejected. */
    assert(cwist_jwt_verify_rs256(token, RSA2048_OTHER_PUB) == NULL);

    /* Cross-algorithm confusion rejected. */
    assert(cwist_jwt_verify(token, "secret") == NULL);
    assert(cwist_jwt_verify_es256(token, EC256_PUB) == NULL);
    assert(cwist_jwt_verify_ed25519(token, ED25519_PUB) == NULL);

    /* Non-RS256 tokens rejected by RS256 verifier. */
    char *hs = cwist_jwt_sign("{\"sub\":\"1\"}", "secret", 3600);
    assert(hs != NULL);
    assert(cwist_jwt_verify_rs256(hs, RSA2048_PUB) == NULL);
    cwist_free(hs);

    /* Key type mismatch rejected. */
    assert(cwist_jwt_sign_rs256("{\"sub\":\"1\"}", EC256_PRIV, 3600) == NULL);
    assert(cwist_jwt_verify_rs256(token, EC256_PUB) == NULL);

    /* Tampered payload rejected. */
    char *dot1 = strchr(token, '.');
    assert(dot1 != NULL && dot1[1] != '\0');
    dot1[1] = (dot1[1] == 'A') ? 'B' : 'A';
    assert(cwist_jwt_verify_rs256(token, RSA2048_PUB) == NULL);
    cwist_free(token);

    /* Expired RS256 token rejected. */
    char expired_payload[128];
    snprintf(expired_payload, sizeof(expired_payload), "{\"sub\":\"1\",\"exp\":%ld}",
             (long)(time(NULL) - 60));
    token = cwist_jwt_sign_rs256(expired_payload, RSA2048_PRIV, 0);
    assert(token != NULL);
    assert(cwist_jwt_verify_rs256(token, RSA2048_PUB) == NULL);
    cwist_free(token);

    printf("  Passed RS256 round trip and security checks.\n");
}

static void test_asym_verify_with_leeway(void) {
    printf("Testing ES256 and Ed25519 verify_with_leeway...\n");

    time_t now = time(NULL);
    char exp_payload[128];
    snprintf(exp_payload, sizeof(exp_payload), "{\"sub\":\"leeway-user\",\"exp\":%ld}",
             (long)(now - 10));
    char nbf_payload[128];
    snprintf(nbf_payload, sizeof(nbf_payload), "{\"sub\":\"leeway-nbf\",\"nbf\":%ld}",
             (long)(now + 10));

    /* ES256 exp leeway */
    char *es_exp = cwist_jwt_sign_es256(exp_payload, EC256_PRIV, NULL, 0);
    assert(es_exp != NULL);
    assert(cwist_jwt_verify_es256(es_exp, EC256_PUB) == NULL);
    assert(cwist_jwt_verify_es256_with_leeway(es_exp, EC256_PUB, 5) == NULL);
    assert(cwist_jwt_verify_es256_with_leeway(es_exp, EC256_PUB, -1) == NULL);
    cwist_jwt_claims *c = cwist_jwt_verify_es256_with_leeway(es_exp, EC256_PUB, 30);
    assert(c != NULL);
    assert(strcmp(cwist_jwt_claims_get(c, "sub"), "leeway-user") == 0);
    cwist_jwt_claims_destroy(c);
    cwist_free(es_exp);

    /* ES256 nbf leeway */
    char *es_nbf = cwist_jwt_sign_es256(nbf_payload, EC256_PRIV, NULL, CWIST_JWT_NO_EXPIRY);
    assert(es_nbf != NULL);
    assert(cwist_jwt_verify_es256(es_nbf, EC256_PUB) == NULL);
    c = cwist_jwt_verify_es256_with_leeway(es_nbf, EC256_PUB, 30);
    assert(c != NULL);
    cwist_jwt_claims_destroy(c);
    cwist_free(es_nbf);

#ifndef CWIST_TLS_MBEDTLS
    /* Ed25519 exp leeway */
    char *ed_exp = cwist_jwt_sign_ed25519(exp_payload, ED25519_PRIV, NULL, 0);
    assert(ed_exp != NULL);
    assert(cwist_jwt_verify_ed25519(ed_exp, ED25519_PUB) == NULL);
    assert(cwist_jwt_verify_ed25519_with_leeway(ed_exp, ED25519_PUB, 5) == NULL);
    assert(cwist_jwt_verify_ed25519_with_leeway(ed_exp, ED25519_PUB, -1) == NULL);
    c = cwist_jwt_verify_ed25519_with_leeway(ed_exp, ED25519_PUB, 30);
    assert(c != NULL);
    assert(strcmp(cwist_jwt_claims_get(c, "sub"), "leeway-user") == 0);
    cwist_jwt_claims_destroy(c);
    cwist_free(ed_exp);

    /* Ed25519 nbf leeway */
    char *ed_nbf = cwist_jwt_sign_ed25519(nbf_payload, ED25519_PRIV, NULL, CWIST_JWT_NO_EXPIRY);
    assert(ed_nbf != NULL);
    assert(cwist_jwt_verify_ed25519(ed_nbf, ED25519_PUB) == NULL);
    c = cwist_jwt_verify_ed25519_with_leeway(ed_nbf, ED25519_PUB, 30);
    assert(c != NULL);
    cwist_jwt_claims_destroy(c);
    cwist_free(ed_nbf);
#else
    assert(cwist_jwt_verify_ed25519_with_leeway("a.b.c", ED25519_PUB, 30) == NULL);
#endif

    printf("  Passed ES256 and Ed25519 verify_with_leeway.\n");
}

int main(void) {
    test_es256_round_trip();
    test_es256_kid_header();
    test_es256_wrong_key();
    test_alg_confusion();
    test_es256_key_type_mismatch();
    test_asym_non_numeric_exp();
    test_rs256_round_trip_and_security();
    test_asym_verify_with_leeway();
#ifdef CWIST_TLS_MBEDTLS
    /* EdDSA is unavailable on the mbedTLS backend (no Ed25519 in 3.6 LTS). */
    printf("Skipping Ed25519 round trip on CWIST_TLS=mbedtls.\n");
#else
    test_ed25519_round_trip();
#endif
    test_es256_expired();
    printf("All JWT asymmetric tests passed!\n");
    return 0;
}
