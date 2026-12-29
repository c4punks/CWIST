# Security, Caching, Configuration, OpenAPI, Sequencing, and Arena API

*Headers:* `<cwist/security/jwt/jwt.h>`, `<cwist/sys/app/waf.h>`, `<cwist/sys/app/csrf.h>`, `<cwist/sys/app/config.h>`, `<cwist/sys/app/big_dumb_reply.h>`, `<cwist/openapi.h>`, `<cwist/core/seq/seq.h>`, `<cwist/core/seq/seq_auth.h>`, `<cwist/core/mem/arena.h>`

JWT signing and verification (HS256, ES256, EdDSA, RS256), request WAF and HTML sanitization, double-submit CSRF protection, `.env`/environment configuration, Big Dumb Reply (BDR) lock-free response caching, OpenAPI 3.1 serving, sequenced fragmentation with HMAC authentication, and request-scoped arena allocation.

## JWT Authentication

*Header:* `<cwist/security/jwt/jwt.h>`

### Types and Constants
```c
#define CWIST_JWT_NO_EXPIRY (-1L)

typedef struct cwist_jwt_claims cwist_jwt_claims;

typedef struct cwist_jwt_chunk {
    uint8_t *data;
    size_t len;
} cwist_jwt_chunk_t;
```

### Signing, Verification, and Claims Access
```c
char *cwist_jwt_sign(const char *payload_json, const char *secret, long exp_seconds);
cwist_jwt_claims *cwist_jwt_verify(const char *token, const char *secret);
cwist_jwt_claims *cwist_jwt_verify_with_leeway(const char *token, const char *secret,
                                               long leeway_seconds);
const char *cwist_jwt_claims_get(const cwist_jwt_claims *claims, const char *key);
const cJSON *cwist_jwt_claims_json(const cwist_jwt_claims *claims);
bool cwist_jwt_claims_check(const cwist_jwt_claims *claims, const char *expected_iss,
                            const char *expected_aud, const char *expected_sub);
void cwist_jwt_claims_destroy(cwist_jwt_claims *claims);
char *cwist_jwt_sign_es256(const char *payload_json, const char *pem_private_key, const char *kid,
                           long exp_seconds);
cwist_jwt_claims *cwist_jwt_verify_es256(const char *token, const char *pem_key);
cwist_jwt_claims *cwist_jwt_verify_es256_with_leeway(const char *token, const char *public_key_pem,
                                                     long leeway_seconds);
char *cwist_jwt_sign_ed25519(const char *payload_json, const char *pem_private_key, const char *kid,
                             long exp_seconds);
cwist_jwt_claims *cwist_jwt_verify_ed25519(const char *token, const char *pem_key);
cwist_jwt_claims *cwist_jwt_verify_ed25519_with_leeway(const char *token,
                                                       const char *public_key_pem,
                                                       long leeway_seconds);
char *cwist_jwt_sign_rs256(const char *payload_json, const char *private_key_pem, long exp_seconds);
cwist_jwt_claims *cwist_jwt_verify_rs256(const char *token, const char *public_key_pem);
```
`cwist_jwt_sign()` signs with HS256 (empty secret is rejected; free the token with `cwist_free()`). When `exp_seconds > 0`, `"exp"` and `"iat"` are added unless already present in `payload_json`. When `exp_seconds <= 0` (other than `CWIST_JWT_NO_EXPIRY`), `payload_json` must already contain `"exp"`. `cwist_jwt_verify_es256()` requires `"alg":"ES256"` (P-256), `cwist_jwt_verify_ed25519()` requires `"alg":"EdDSA"` (Ed25519), and `cwist_jwt_sign_rs256()` / `cwist_jwt_verify_rs256()` sign and verify RSASSA-PKCS1-v1_5 SHA-256 tokens using PKCS#1 or PKCS#8 PEM RSA keys (requiring `"alg":"RS256"`), preventing algorithm confusion. `cwist_jwt_verify_es256_with_leeway()` and `cwist_jwt_verify_ed25519_with_leeway()` accept an explicit nonnegative `exp`/`nbf` clock-skew leeway in seconds. `cwist_jwt_claims_get()` returns string claims; `cwist_jwt_claims_json()` borrows the full verified `cJSON` payload object (valid until `cwist_jwt_claims_destroy()`). `cwist_jwt_claims_check()` validates standard registered `"iss"`, `"aud"` (JSON string or array of strings per RFC 7519 section 4.1.3), and `"sub"` claims, skipping any expected parameter passed as `NULL`.

### Sequenced JWT Chunks
```c
cwist_jwt_chunk_t *cwist_jwt_split_chunks(const char *token, uint16_t chunk_payload_size,
                                          size_t *out_count);
void cwist_jwt_chunks_free(cwist_jwt_chunk_t *chunks, size_t count);
char *cwist_jwt_join_chunks(const cwist_jwt_chunk_t *chunks, size_t count);
cwist_jwt_chunk_t *cwist_jwt_sign_chunks(const char *payload_json, const char *secret,
                                         long exp_seconds, uint16_t chunk_payload_size,
                                         size_t *out_count);
cwist_jwt_claims *cwist_jwt_verify_chunks(const cwist_jwt_chunk_t *chunks, size_t count,
                                          const char *secret);
```
Splits large tokens into 8-byte-header sequenced chunks for out-of-order transmission across small frames, reassembles them (discarding duplicates), and verifies the joined token. Free chunk arrays with `cwist_jwt_chunks_free()` and joined token strings with `cwist_free()`.

## WAF-Lite and Output Sanitization

*Header:* `<cwist/sys/app/waf.h>`

```c
cwist_middleware_func cwist_mw_waf_lite(void);
bool cwist_waf_is_safe(const char *input, size_t length);
char *cwist_sanitize_html(const char *input);
int cwist_waf_add_rule(const char *pattern);
void cwist_waf_set_audit_mode(bool audit_only);
```
`cwist_mw_waf_lite()` screens decoded path/query, header names, form bodies, non-binary bodies, and multipart names/non-binary fields, rejecting matches with `400` while passing opaque binary bodies through bounded by body-size limits. `cwist_waf_add_rule()` registers a custom case-insensitive non-empty ASCII signature pattern (lowercased, whitespace collapsed, compiled into the Aho-Corasick automaton under a lock; duplicates succeed without growing the table; returns `0` on success or `-1` on invalid input, capacity exhaustion, or OOM). `cwist_waf_set_audit_mode()` toggles detect-only mode: when `audit_only` is `true`, flagged requests are logged and marked with `X-WAF-Audit: flagged` instead of being blocked. WAF-lite is a best-effort tripwire; still use parameterized queries and escape HTML output via `cwist_sanitize_html()` (free returned string with `cwist_free()`).

## CSRF Protection

*Header:* `<cwist/sys/app/csrf.h>`

```c
cwist_middleware_func cwist_mw_csrf(cwist_app *app);
const char *cwist_csrf_token(cwist_http_request *req);
cwist_error_t cwist_csrf_rotate_token(cwist_http_request *req, cwist_http_response *res);
```
Implements the double-submit cookie pattern: issues a signed `csrf_token` cookie on safe requests (`GET`/`HEAD`/`OPTIONS`) and requires `X-CSRF-Token`, `_csrf`, or `csrf_token` form fields to match on unsafe requests (query-string tokens are rejected). Call `cwist_mw_csrf()` before starting the server and configure `cwist_app_use_session(app, secret)` so tokens remain valid across restarts. `cwist_csrf_token()` returns the active request token for templates, or `NULL` if not populated. `cwist_csrf_rotate_token()` generates a fresh signed CSRF token (scanning all `Cookie` header nodes when deriving session binding), updates `req` so `cwist_csrf_token(req)` returns the new token, and emits the `Set-Cookie` header on `res` (returning `CWIST_ERR_INT16` with `err_i16 == 0` on success or negative errno on failure).

## Configuration Management

*Header:* `<cwist/sys/app/config.h>`

```c
typedef struct cwist_config_bucket {
    char *key;
    char *value;
    struct cwist_config_bucket *next;
} cwist_config_bucket;

typedef struct cwist_config {
    cwist_config_bucket **buckets;
    size_t bucket_count;
} cwist_config;

cwist_config *cwist_config_create(void);
void cwist_config_destroy(cwist_config *cfg);
void cwist_config_load_env(cwist_config *cfg, const char *prefix);
void cwist_config_load_file(cwist_config *cfg, const char *path);
const char *cwist_config_get(cwist_config *cfg, const char *key);
int cwist_config_get_int(cwist_config *cfg, const char *key, int default_val);
bool cwist_config_get_bool(cwist_config *cfg, const char *key, bool default_val);
void cwist_config_set(cwist_config *cfg, const char *key, const char *value);
```
`cwist_config_load_file()` parses `.env` files (`KEY=value`, optional leading `export `, quoted values without escape processing, `#` comments at start of value or after whitespace). A UTF-8 byte order mark at the start of the file is ignored. Unreadable files are ignored without error.

## Big Dumb Reply (BDR) Response Cache

*Header:* `<cwist/sys/app/big_dumb_reply.h>`

Lock-free read/learn auto-caching layer for serialized HTTP `GET` responses backed by epoch-based reclamation (`libttak` EBR).

### Types
```c
#define CWIST_BDR_CURSOR_PATH_MAX 128

typedef struct bdr_blob_t {
    void *mem;
    void (*free_fn)(void *);
    size_t len;
    const unsigned char *data;
} bdr_blob_t;

typedef bool (*cwist_bdr_revalidate_fn)(void *arg, void **out_data, size_t *out_len,
                                        void (**out_free)(void *));

typedef struct bdr_entry_t {
    uint64_t request_hash;
    _Atomic uint64_t response_hash;
    _Atomic bool is_stable;
    _Atomic bool retired;
    _Atomic(bdr_blob_t *) blob;
    _Atomic uint64_t hits;
    _Atomic int64_t created_at;
    cwist_bdr_revalidate_fn revalidate;
    void *revalidate_arg;
    _Atomic(struct bdr_entry_t *) next;
    struct bdr_entry_t *retire_next;
} bdr_entry_t;

typedef struct cwist_bdr_cursor {
    bdr_entry_t *entry;
    uint64_t req_hash;
    size_t path_len;
    char path[CWIST_BDR_CURSOR_PATH_MAX];
} cwist_bdr_cursor_t;

typedef struct cwist_bdr_t {
    pthread_mutex_t lock;
    _Atomic(bdr_entry_t *) *buckets;
    size_t bucket_count;
    int hit_threshold;
    int latency_threshold_ms;
    _Atomic size_t current_bytes;
    size_t max_bytes;
    time_t max_entry_age_sec;
    uint64_t revalidate_hits;
    size_t gc_cursor;
    _Atomic uint64_t put_count;
    bdr_entry_t *retired_entries;
    struct sqlite3 *disk_db;
    _Atomic bool is_disk_mode;
} cwist_bdr_t;
```

### Functions
```c
cwist_bdr_t *cwist_bdr_create(void);
void cwist_bdr_destroy(cwist_bdr_t *bdr);
const void *cwist_bdr_get(cwist_bdr_t *bdr, const char *method, const char *path, size_t *out_len);
const void *cwist_bdr_get_pinned(cwist_bdr_t *bdr, const char *method, const char *path,
                                 size_t *out_len, bdr_blob_t **out_pin);
const void *cwist_bdr_get_pinned_cursor(cwist_bdr_t *bdr, const char *method, const char *path,
                                        size_t path_len, size_t *out_len, bdr_blob_t **out_pin,
                                        cwist_bdr_cursor_t *cursor);
void cwist_bdr_unpin(bdr_blob_t *pin);
void *cwist_bdr_copy_get(cwist_bdr_t *bdr, const char *method, const char *path, size_t *out_len);
void cwist_bdr_put(cwist_bdr_t *bdr, const char *method, const char *path, const void *data,
                   size_t len);
void cwist_bdr_put_fixed(cwist_bdr_t *bdr, const char *method, const char *path, const void *data,
                         size_t len);
void cwist_bdr_put_revalidatable(cwist_bdr_t *bdr, const char *method, const char *path,
                                 const void *data, size_t len, cwist_bdr_revalidate_fn fn,
                                 void *arg);
void cwist_bdr_set_limits(cwist_bdr_t *bdr, size_t max_bytes, time_t max_entry_age_sec,
                          uint64_t revalidate_hits);
```
Prefer `cwist_bdr_get_pinned()` / `cwist_bdr_unpin()` (or `cwist_bdr_get_pinned_cursor()` for keep-alive connections) so blobs remain protected by an EBR epoch against concurrent replacement; `cwist_bdr_copy_get()` returns an owned copy freed via `cwist_free()`. `cwist_bdr_put_fixed()` marks an entry stable immediately; `cwist_bdr_put_revalidatable()` invokes `fn` on hits to atomically swap updated buffers without copying.

## OpenAPI 3.1 Generation

*Header:* `<cwist/openapi.h>`

```c
#define CWIST_OPENAPI_GET(app, path, handler) cwist_app_get((app), (path), (handler))
#define CWIST_OPENAPI_POST(app, path, handler) cwist_app_post((app), (path), (handler))
#define CWIST_OPENAPI_PUT(app, path, handler) cwist_app_put((app), (path), (handler))
#define CWIST_OPENAPI_DELETE(app, path, handler) cwist_app_delete((app), (path), (handler))
#define CWIST_OPENAPI_PATCH(app, path, handler) cwist_app_patch((app), (path), (handler))

typedef struct {
    const char *title;
    const char *version;
    const char *description;
    const char *server_url;
} cwist_openapi_meta_t;

void cwist_app_enable_openapi(cwist_app *app, const char *json_path,
                              const cwist_openapi_meta_t *meta);
void cwist_openapi_annotate(cwist_app *app, const char *method, const char *path,
                            const char *summary, const char *tags);
```
`cwist_app_enable_openapi()` registers `GET json_path` (default `"/openapi.json"`) to generate an OpenAPI 3.1 document from the live route table (converting `:id` segments to `{id}` parameters). Routes that differ only in parameter names, such as `/users/:id` and `/users/:uid`, share one path item and its parameter names. A second call on the same `app` is ignored. `cwist_openapi_annotate()` attaches a `summary` and comma-separated `tags` to an operation after OpenAPI is enabled.

## Sequenced Fragmentation and Authenticated Envelopes

*Headers:* `<cwist/core/seq/seq.h>`, `<cwist/core/seq/seq_auth.h>`

### Constants and Types
```c
#define CWIST_SEQ_HEADER_SIZE 8
#define CWIST_SEQ_DEFAULT_CHUNK_PAYLOAD 1024
#define CWIST_SEQ_MAX_CHUNKS 8192
#define CWIST_SEQ_MAX_REASSEMBLED_SIZE (64U * 1024U * 1024U)

#define CWIST_SEQ_AUTH_KEY_SIZE 32
#define CWIST_SEQ_AUTH_SESSION_ID_SIZE 16
#define CWIST_SEQ_AUTH_MESSAGE_ID_SIZE 16
#define CWIST_SEQ_AUTH_NONCE_SIZE 12
#define CWIST_SEQ_AUTH_TAG_SIZE 16
#define CWIST_SEQ_AUTH_HEADER_SIZE (CWIST_SEQ_HEADER_SIZE + CWIST_SEQ_AUTH_MESSAGE_ID_SIZE + CWIST_SEQ_AUTH_NONCE_SIZE + CWIST_SEQ_AUTH_TAG_SIZE)

typedef struct cwist_seq_chunk {
    uint16_t seq;
    uint16_t total;
    uint16_t payload_len;
    uint16_t chunk_size;
    const uint8_t *payload;
} cwist_seq_chunk_t;

typedef struct cwist_seq_message {
    uint8_t **chunks;
    size_t *chunk_lens;
    size_t count;
} cwist_seq_message_t;

typedef struct cwist_seq_assembler cwist_seq_assembler_t;
typedef struct cwist_seq_auth_context cwist_seq_auth_context_t;

typedef struct cwist_seq_auth_metadata {
    uint8_t message_id[CWIST_SEQ_AUTH_MESSAGE_ID_SIZE];
    uint8_t nonce[CWIST_SEQ_AUTH_NONCE_SIZE];
} cwist_seq_auth_metadata_t;
```

### Sequencing and Auth Envelope Functions
```c
bool cwist_seq_chunk_parse(const uint8_t *data, size_t len, cwist_seq_chunk_t *out);
void cwist_seq_chunk_build_header(uint8_t out[CWIST_SEQ_HEADER_SIZE], uint16_t seq, uint16_t total,
                                  uint16_t payload_len, uint16_t chunk_size);
bool cwist_seq_split(const uint8_t *data, size_t len, uint16_t chunk_payload_size,
                     cwist_seq_message_t *out);
void cwist_seq_message_free(cwist_seq_message_t *msg);
cwist_seq_assembler_t *cwist_seq_assembler_create(void);
cwist_seq_assembler_t *cwist_seq_assembler_create_limited(size_t max_data_len);
void cwist_seq_assembler_destroy(cwist_seq_assembler_t *a);
bool cwist_seq_assembler_feed(cwist_seq_assembler_t *a, const cwist_seq_chunk_t *chunk);
bool cwist_seq_assembler_is_complete(const cwist_seq_assembler_t *a);
size_t cwist_seq_assembler_recovery_targets(const cwist_seq_assembler_t *a, uint16_t *out,
                                            size_t out_cap);
bool cwist_seq_assembler_get_data(cwist_seq_assembler_t *a, const uint8_t **out_data,
                                  size_t *out_len);
void cwist_seq_assembler_reset(cwist_seq_assembler_t *a);

cwist_seq_auth_context_t *
cwist_seq_auth_context_create(const uint8_t key[CWIST_SEQ_AUTH_KEY_SIZE],
                              const uint8_t session_id[CWIST_SEQ_AUTH_SESSION_ID_SIZE],
                              size_t replay_window);
void cwist_seq_auth_context_destroy(cwist_seq_auth_context_t *ctx);
bool cwist_seq_auth_random(uint8_t *out, size_t len);
bool cwist_seq_auth_wrap(const cwist_seq_auth_context_t *ctx,
                         const uint8_t message_id[CWIST_SEQ_AUTH_MESSAGE_ID_SIZE],
                         const uint8_t nonce[CWIST_SEQ_AUTH_NONCE_SIZE], const uint8_t *chunk,
                         size_t chunk_len, uint8_t **out, size_t *out_len);
bool cwist_seq_auth_unwrap(cwist_seq_auth_context_t *ctx, const uint8_t *data, size_t len,
                           cwist_seq_auth_metadata_t *metadata, cwist_seq_chunk_t *chunk);
void cwist_seq_auth_mark_complete(cwist_seq_auth_context_t *ctx,
                                  const uint8_t message_id[CWIST_SEQ_AUTH_MESSAGE_ID_SIZE]);
```
Use `cwist_seq_assembler_create_limited()` for network-facing reassembly to cap allocation before buffering. `cwist_seq_assembler_recovery_targets()` reports missing 1-based sequence numbers for ARQ retransmission. `cwist_seq_auth_wrap()` and `cwist_seq_auth_unwrap()` add per-fragment HMAC-SHA-256 authentication, session binding, and bounded nonce/message-ID replay rejection (each retransmission must be re-wrapped with a fresh nonce).

## Request-Scoped Arena Allocator

*Header:* `<cwist/core/mem/arena.h>`

```c
#define CWIST_ARENA_DEFAULT_GENERATION_BYTES (8 * 1024)

typedef struct cwist_arena cwist_arena_t;

cwist_arena_t *cwist_arena_create(size_t generation_bytes);
void *cwist_arena_alloc(cwist_arena_t *arena, size_t size);
bool cwist_arena_owns(const cwist_arena_t *arena, const void *ptr);
void cwist_arena_destroy(cwist_arena_t *arena);
```
Wraps `libttak` arena generations so request/response allocations can bump-allocate from a recycled buffer (`generation_bytes == 0` uses `CWIST_ARENA_DEFAULT_GENERATION_BYTES`) and release in one shot via `cwist_arena_destroy()`. `cwist_arena_alloc()` returns uninitialized aligned memory or `NULL` when exhausted (fall back to `cwist_alloc()`).

## Example

```c
#include <cwist/security/jwt/jwt.h>
#include <cwist/core/mem/alloc.h>
#include <stdio.h>

int main(void) {
    char *token = cwist_jwt_sign("{\"sub\":\"42\",\"role\":\"admin\"}", "super-secret-key", 3600);
    if (!token) return 1;

    cwist_jwt_claims *claims = cwist_jwt_verify(token, "super-secret-key");
    if (claims) {
        const char *sub = cwist_jwt_claims_get(claims, "sub");
        printf("verified sub=%s\n", sub ? sub : "");
        cwist_jwt_claims_destroy(claims);
    }

    cwist_free(token);
    return 0;
}
```
