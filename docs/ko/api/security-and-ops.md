# 보안, 캐싱, 설정, OpenAPI, 시퀀싱 및 아레나 API

*헤더:* `<cwist/security/jwt/jwt.h>`, `<cwist/sys/app/waf.h>`, `<cwist/sys/app/csrf.h>`, `<cwist/sys/app/config.h>`, `<cwist/sys/app/big_dumb_reply.h>`, `<cwist/openapi.h>`, `<cwist/core/seq/seq.h>`, `<cwist/core/seq/seq_auth.h>`, `<cwist/core/mem/arena.h>`

JWT 서명/검증(HS256, ES256, EdDSA, RS256), 요청 WAF 및 HTML 새니타이징, 더블 서브밋 CSRF 보호, `.env`/환경 변수 설정 관리, Big Dumb Reply(BDR) 락프리 응답 캐시, OpenAPI 3.1 문서 서빙, HMAC 인증 시퀀스 분할 전송, 요청 단위 아레나 할당기 API입니다.

## JWT 인증

*헤더:* `<cwist/security/jwt/jwt.h>`

### 타입 및 상수
```c
#define CWIST_JWT_NO_EXPIRY (-1L)

typedef struct cwist_jwt_claims cwist_jwt_claims;

typedef struct cwist_jwt_chunk {
    uint8_t *data;
    size_t len;
} cwist_jwt_chunk_t;
```

### 서명, 검증 및 클레임 조회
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
`cwist_jwt_sign()`은 HS256으로 서명합니다(빈 비밀키는 거부되며 반환 토큰은 `cwist_free()`로 해제). `exp_seconds > 0`이면 `payload_json`에 없는 `"exp"`와 `"iat"`를 추가합니다. `CWIST_JWT_NO_EXPIRY`가 아닌 `exp_seconds <= 0`에서는 `payload_json`에 `"exp"`가 이미 존재해야 합니다. `cwist_jwt_verify_es256()`은 `"alg":"ES256"`(P-256)만, `cwist_jwt_verify_ed25519()`는 `"alg":"EdDSA"`(Ed25519)만 허용하며, `cwist_jwt_sign_rs256()`과 `cwist_jwt_verify_rs256()`은 PKCS#1 또는 PKCS#8 PEM RSA 키로 RSASSA-PKCS1-v1_5 SHA-256 토큰을 서명하고 검증(`"alg":"RS256"` 필수)해 알고리즘 혼동 공격을 차단합니다. `cwist_jwt_verify_es256_with_leeway()`와 `cwist_jwt_verify_ed25519_with_leeway()`는 초 단위의 음이 아닌 `exp`/`nbf` 시계 오차 허용치(leeway)를 명시적으로 받습니다. `cwist_jwt_claims_get()`은 문자열 클레임을, `cwist_jwt_claims_json()`은 검증된 전체 `cJSON` 페이로드 객체의 빌린 포인터를 반환합니다(`cwist_jwt_claims_destroy()` 전까지 유효). `cwist_jwt_claims_check()`는 표준 등록 클레임 `"iss"`, `"aud"`(RFC 7519 4.1.3절의 문자열 또는 문자열 배열), `"sub"`를 검증하며 `NULL`로 넘긴 항목은 건너뜁니다.

### 시퀀스 기반 JWT 청크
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
큰 토큰을 8바이트 시퀀스 헤더가 붙은 청크로 분할해 비순차 전송하고 중복을 제거하며 재조립 및 검증합니다. 청크 배열은 `cwist_jwt_chunks_free()`로, 결합된 토큰 문자열은 `cwist_free()`로 해제합니다.

## WAF-Lite 및 출력 새니타이징

*헤더:* `<cwist/sys/app/waf.h>`

```c
cwist_middleware_func cwist_mw_waf_lite(void);
bool cwist_waf_is_safe(const char *input, size_t length);
char *cwist_sanitize_html(const char *input);
int cwist_waf_add_rule(const char *pattern);
void cwist_waf_set_audit_mode(bool audit_only);
```
`cwist_mw_waf_lite()`는 디코딩된 경로/쿼리, 헤더 이름, 폼 본문, 비-바이너리 본문 및 멀티파트 이름/비-바이너리 필드를 검사해 일치 시 `400`으로 거부하고, 불투명 바이너리 본문은 본문 크기 제한 하에 통과시킵니다. `cwist_waf_add_rule()`은 대소문자를 구분하지 않는 비어 있지 않은 ASCII 시그니처 패턴을 등록합니다(소문자화 및 공백 축약 후 락 아래 Aho-Corasick 오토마톤에 컴파일, 중복 패턴은 테이블을 늘리지 않고 성공, 성공 시 `0`, 잘못된 입력이나 용량 초과 또는 메모리 부족 시 `-1` 반환). `cwist_waf_set_audit_mode()`는 탐지 전용(audit) 모드를 전환하며 `audit_only`가 `true`이면 차단 대신 로그를 남기고 `X-WAF-Audit: flagged` 헤더를 표시합니다. 보조 방어선으로 동작하므로 파라미터화 쿼리와 `cwist_sanitize_html()`(반환 문자열은 `cwist_free()`로 해제) 이스케이프를 함께 사용해야 합니다.

## CSRF 보호

*헤더:* `<cwist/sys/app/csrf.h>`

```c
cwist_middleware_func cwist_mw_csrf(cwist_app *app);
const char *cwist_csrf_token(cwist_http_request *req);
cwist_error_t cwist_csrf_rotate_token(cwist_http_request *req, cwist_http_response *res);
```
더블 서브밋 쿠키 패턴을 구현합니다. 안전한 요청(`GET`/`HEAD`/`OPTIONS`)에서 서명된 `csrf_token` 쿠키를 발급하고, 상태 변경 요청에서 `X-CSRF-Token` 헤더나 `_csrf`/`csrf_token` 폼 필드가 쿠키와 일치하는지 검사합니다(쿼리 문자열 토큰은 거부). 서버 시작 전에 `cwist_mw_csrf()`를 등록하고 재시작 후에도 토큰을 유지하려면 `cwist_app_use_session(app, secret)`으로 고정 비밀키를 설정하세요. `cwist_csrf_token()`은 템플릿 렌더링에 쓸 현재 요청의 토큰(미생성 시 `NULL`)을 반환합니다. `cwist_csrf_rotate_token()`은 세션 바인딩 계산을 위해 모든 `Cookie` 헤더 노드를 검사해 서명된 새 CSRF 토큰을 발급하고, `cwist_csrf_token(req)`가 새 토큰을 반환하도록 `req`를 갱신하며 `res`에 `Set-Cookie` 헤더를 추가합니다(성공 시 `err_i16 == 0`인 `CWIST_ERR_INT16`, 실패 시 음수 errno 반환).

## 설정 관리

*헤더:* `<cwist/sys/app/config.h>`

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
`cwist_config_load_file()`은 `.env` 형식(`KEY=value`, 선택적 선행 `export `, 이스케이프 해석 없는 따옴표 값, 값 시작 또는 공백 뒤 `#` 주석)을 파싱합니다. 파일 맨 앞의 UTF-8 바이트 순서 표식(BOM)은 무시합니다. 파일을 열 수 없으면 아무 항목도 적재하지 않고 넘어갑니다.

## Big Dumb Reply (BDR) 응답 캐시

*헤더:* `<cwist/sys/app/big_dumb_reply.h>`

에포크 기반 회수(`libttak` EBR)를 사용해 직렬화된 HTTP `GET` 응답을 락프리 읽기/학습 경로로 캐싱합니다.

### 타입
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

### 함수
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
동시 교체로부터 블롭을 EBR 에포크로 보호하려면 `cwist_bdr_get_pinned()`/`cwist_bdr_unpin()`(keep-alive 연결에서는 `cwist_bdr_get_pinned_cursor()`)을 사용하세요. `cwist_bdr_copy_get()`은 `cwist_free()`로 해제할 복사본을 반환합니다. `cwist_bdr_put_fixed()`는 첫 요청부터 안정 상태로 고정하고, `cwist_bdr_put_revalidatable()`은 캐시 적중마다 `fn`을 호출해 변경된 버퍼를 복사 없이 원자적으로 교체합니다.

## OpenAPI 3.1 생성

*헤더:* `<cwist/openapi.h>`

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
`cwist_app_enable_openapi()`는 `GET json_path`(기본 `"/openapi.json"`) 라우트를 등록해 실행 시점 라우트 테이블로부터 OpenAPI 3.1 문서를 생성합니다(`:id` 세그먼트를 `{id}` 경로 파라미터로 변환). `/users/:id`와 `/users/:uid`처럼 파라미터 이름만 다른 라우트는 하나의 path item과 그 파라미터 이름을 공유합니다. 같은 `app`에 대한 두 번째 호출은 무시됩니다. `cwist_openapi_annotate()`는 OpenAPI 활성화 이후 특정 연산에 `summary`와 쉼표 구분 `tags`를 연결합니다.

## 시퀀스 분할 및 인증 봉투

*헤더:* `<cwist/core/seq/seq.h>`, `<cwist/core/seq/seq_auth.h>`

### 상수 및 타입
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

### 시퀀싱 및 인증 봉투 함수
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
네트워크 입력 재조립에는 버퍼 할당 전에 크기 상한을 강제하는 `cwist_seq_assembler_create_limited()`를 사용하세요. `cwist_seq_assembler_recovery_targets()`는 ARQ 재전송을 위해 누락된 1 기반 시퀀스 번호를 반환합니다. `cwist_seq_auth_wrap()`과 `cwist_seq_auth_unwrap()`은 조각별 HMAC-SHA-256 인증, 세션 바인딩 및 제한된 논스/메시지 ID 재전송 방지를 제공합니다(재전송 시 반드시 새 논스로 다시 감싸야 합니다).

## 요청 단위 아레나 할당기

*헤더:* `<cwist/core/mem/arena.h>`

```c
#define CWIST_ARENA_DEFAULT_GENERATION_BYTES (8 * 1024)

typedef struct cwist_arena cwist_arena_t;

cwist_arena_t *cwist_arena_create(size_t generation_bytes);
void *cwist_arena_alloc(cwist_arena_t *arena, size_t size);
bool cwist_arena_owns(const cwist_arena_t *arena, const void *ptr);
void cwist_arena_destroy(cwist_arena_t *arena);
```
`libttak` 아레나 세대를 감싸 요청/응답 주기의 할당을 재활용 버퍼(`generation_bytes == 0`은 `CWIST_ARENA_DEFAULT_GENERATION_BYTES`)에서 범프 할당하고 `cwist_arena_destroy()`로 일괄 해제합니다. `cwist_arena_alloc()`은 초기화되지 않은 정렬 메모리를 반환하며 소진 시 `NULL`을 반환하므로 `cwist_alloc()`으로 폴백하세요.

## 예제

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
