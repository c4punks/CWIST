/**
 * @file jwt.h
 * @brief JWT (JSON Web Token) generation and verification.
 *
 * Supports HS256 (HMAC-SHA256) signed tokens only.
 * Wrapper over OpenSSL, following the cwist security module convention.
 */

#ifndef __CWIST_SECURITY_JWT_H__
#define __CWIST_SECURITY_JWT_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Opaque JWT claims object returned after successful verification.
 */
typedef struct cwist_jwt_claims cwist_jwt_claims;

/**
 * @brief exp_seconds value for a token that never expires (no "exp" claim).
 *
 * cwist_jwt_verify() accepts such a token for as long as the secret is
 * valid, so use it only where that is intended.
 */
#define CWIST_JWT_NO_EXPIRY (-1L)

/**
 * @brief Sign a JWT token with HMAC-SHA256.
 *
 * @param payload_json  JSON object for the payload (e.g. "{\"sub\":\"1\"}").
 * @param secret        HMAC secret key (null-terminated, non-empty; an empty secret is rejected).
 * @param exp_seconds   Lifetime from now, in seconds:
 *                      - > 0: "exp" = now + exp_seconds and "iat" = now are
 *                        added, except that an "exp" or "iat" already in
 *                        @p payload_json is kept as it is (the payload wins).
 *                      - 0 or another value <= 0: nothing is added, and
 *                        @p payload_json must contain "exp"; without it the
 *                        call fails, so a token cannot lose its expiry by
 *                        accident.
 *                      - CWIST_JWT_NO_EXPIRY: nothing is added and no "exp"
 *                        is required; the token does not expire.
 * @return Heap-allocated null-terminated JWT string, or NULL on error.
 *         Caller must free with cwist_free().
 */
char *cwist_jwt_sign(const char *payload_json, const char *secret, long exp_seconds);

/**
 * @brief Verify a JWT token and return the decoded claims.
 *
 * Validates:
 *  - Structural integrity (three Base64URL-encoded parts).
 *  - HMAC-SHA256 signature.
 *  - "exp" claim (token must not be expired) if present. A token without
 *    "exp" is accepted and does not expire; cwist_jwt_sign() makes one only
 *    for CWIST_JWT_NO_EXPIRY.
 *
 * @param token   Null-terminated JWT string ("header.payload.sig").
 * @param secret  HMAC secret key (null-terminated, non-empty; an empty secret is rejected).
 * @return Pointer to a cwist_jwt_claims object on success, NULL on failure.
 *         Caller must free with cwist_jwt_claims_destroy().
 */
cwist_jwt_claims *cwist_jwt_verify(const char *token, const char *secret);

/** Verify an HS256 JWT with an explicit nonnegative exp/nbf leeway in seconds. */
cwist_jwt_claims *cwist_jwt_verify_with_leeway(const char *token, const char *secret,
                                               long leeway_seconds);

/**
 * @brief Retrieve a claim value by key from decoded claims.
 *
 * @param claims  Claims object returned by cwist_jwt_verify().
 * @param key     JSON key to look up (e.g. "sub").
 * @return Read-only pointer to the value string, or NULL if not found.
 *         The pointer is valid until cwist_jwt_claims_destroy() is called.
 */
const char *cwist_jwt_claims_get(const cwist_jwt_claims *claims, const char *key);

/**
 * @brief Free a claims object.
 *
 * @param claims  Object to free (may be NULL).
 */
void cwist_jwt_claims_destroy(cwist_jwt_claims *claims);

/**
 * @brief One sequenced JWT chunk produced by cwist_jwt_split_chunks().
 *
 * The data buffer is heap-allocated and includes the 8-byte sequence header
 * followed by a substring of the original token.
 */
typedef struct cwist_jwt_chunk {
    uint8_t *data;  ///< Chunk bytes (header + payload).
    size_t len;     ///< Length of @p data.
} cwist_jwt_chunk_t;

/**
 * @brief Split a JWT token into sequenced chunks.
 *
 * The returned chunks can be transmitted out of order and reassembled with
 * cwist_jwt_join_chunks().  This is useful when the token is too large for a
 * single UDP datagram, WebSocket frame, or HTTP/2 DATA frame.
 *
 * @param token JWT string to split.
 * @param chunk_payload_size Maximum token bytes per chunk (must be > 0).
 * @param out_count Receives the number of chunks.
 * @return Array of chunk objects, or NULL on error.  Caller must free with
 *         cwist_jwt_chunks_free().
 */
cwist_jwt_chunk_t *cwist_jwt_split_chunks(const char *token, uint16_t chunk_payload_size,
                                          size_t *out_count);

/**
 * @brief Free chunk objects returned by cwist_jwt_split_chunks().
 */
void cwist_jwt_chunks_free(cwist_jwt_chunk_t *chunks, size_t count);

/**
 * @brief Reassemble a JWT token from sequenced chunks.
 *
 * Duplicate chunks are discarded.  The chunks may be supplied in any order,
 * but all chunks for one token must be present.
 *
 * @param chunks Array of chunk objects.
 * @param count Number of chunks.
 * @return Heap-allocated token string, or NULL on error.  Caller must free
 *         with cwist_free().
 */
char *cwist_jwt_join_chunks(const cwist_jwt_chunk_t *chunks, size_t count);

/**
 * @brief Sign a JWT and immediately split it into sequenced chunks.
 *
 * This is a convenience helper for the login/authentication path: the caller
 * receives chunks that can be transmitted out of order and later verified with
 * cwist_jwt_verify_chunks().
 *
 * @param payload_json JSON payload for the new token.
 * @param secret HMAC secret key.
 * @param exp_seconds Lifetime in seconds (see cwist_jwt_sign()).
 * @param chunk_payload_size Maximum token bytes per chunk (must be > 0).
 * @param out_count Receives the number of chunks.
 * @return Array of chunk objects, or NULL on error.  Caller must free with
 *         cwist_jwt_chunks_free().
 */
cwist_jwt_chunk_t *cwist_jwt_sign_chunks(const char *payload_json, const char *secret,
                                         long exp_seconds, uint16_t chunk_payload_size,
                                         size_t *out_count);

/**
 * @brief Reassemble sequenced JWT chunks and verify the resulting token.
 *
 * Chunks may arrive in any order; duplicates are discarded.  The function
 * performs the same validation as cwist_jwt_verify() on the reassembled token.
 *
 * @param chunks Array of chunk objects received from the peer.
 * @param count Number of chunks.
 * @param secret HMAC secret key.
 * @return Claims object on success, NULL when reassembly or verification fails.
 *         Caller must free with cwist_jwt_claims_destroy().
 */
cwist_jwt_claims *cwist_jwt_verify_chunks(const cwist_jwt_chunk_t *chunks, size_t count,
                                          const char *secret);

#ifdef __cplusplus
}
#endif

#endif /* __CWIST_SECURITY_JWT_H__ */
