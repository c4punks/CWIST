# CWIST API 레퍼런스

## 에러 처리

### `make_error`
- `cwist_error_t make_error(cwist_errtype_t type)`
- 요청한 에러 타입으로 `cwist_error_t`를 만듭니다.

### `cwist_error_is_ok` / `cwist_error_is_ok_extern`
- `static inline bool cwist_error_is_ok(const cwist_error_t *err)`
- `bool cwist_error_is_ok_extern(const cwist_error_t *err)`
- 활성 채널의 값이 0이거나 비어 있으면 참입니다. NULL도 성공으로 봅니다. `_extern` 형태는
  같은 검사를 실제 심볼로 제공하며, 헤더에서 생성한 바인딩처럼 `static inline` 함수를
  쓸 수 없는 호출자가 사용합니다.

### 그 밖에 export한 inline 헬퍼
- `bool cwist_endpoint_has_extern(cwist_endpoint_opt_t opts, cwist_endpoint_opt_t flag)`는
  `cwist_endpoint_has()`의 out-of-line 버전입니다.
- `include/cwist/`의 `static inline` 헬퍼는 모두 이 방식으로 export하거나, CI가 실행하는
  `scripts/ci/check_inline_exports.py`에 사유와 함께 등록해 둡니다.

## SString (`cwist_sstring`)

### 라이프사이클
- `cwist_sstring *cwist_sstring_create(void)`
- `void cwist_sstring_destroy(cwist_sstring *str)`
- `cwist_error_t cwist_sstring_init(cwist_sstring *str)`

### 핵심 헬퍼
- `size_t cwist_sstring_get_size(cwist_sstring *str)`
- `cwist_error_t cwist_sstring_change_size(cwist_sstring *str, size_t size, bool blow_data)`
- `cwist_error_t cwist_sstring_assign(cwist_sstring *str, char *data)`

### 트림
- `cwist_error_t cwist_sstring_ltrim(cwist_sstring *str)`
- `cwist_error_t cwist_sstring_rtrim(cwist_sstring *str)`
- `cwist_error_t cwist_sstring_trim(cwist_sstring *str)`

### 덧붙이기와 복사
- `cwist_error_t cwist_sstring_append(cwist_sstring *str, const char *data)`
- `cwist_error_t cwist_sstring_append_sstring(cwist_sstring *str, const cwist_sstring *from)`
- `cwist_error_t cwist_sstring_copy(cwist_sstring *origin, char *destination)`
- `cwist_error_t cwist_sstring_copy_sstring(cwist_sstring *origin, const cwist_sstring *from)`

### 비교와 조회
- `int cwist_sstring_compare(cwist_sstring *str, const char *compare_to)`
- `int cwist_sstring_compare_sstring(cwist_sstring *left, const cwist_sstring *right)`
- `cwist_error_t cwist_sstring_seek(cwist_sstring *str, char *substr, int location)`
- `cwist_sstring *cwist_sstring_substr(cwist_sstring *str, int start, int length)`

## HTTP

### 요청 라이프사이클
- `cwist_http_request *cwist_http_request_create(void)`
- `void cwist_http_request_destroy(cwist_http_request *req)`
- `cwist_http_request *cwist_http_parse_request(const char *raw_request)`

### 응답 라이프사이클
- `cwist_http_response *cwist_http_response_create(void)`
- `void cwist_http_response_destroy(cwist_http_response *res)`
- `cwist_error_t cwist_http_send_response(int client_fd, cwist_http_response *res)`

### 헤더 헬퍼
- `cwist_error_t cwist_http_header_add(cwist_http_header_node **head, const char *key, const char *value)`
- `cwist_error_t cwist_http_response_header_add(cwist_http_response *res, const char *key, const char *value)`
- `char *cwist_http_header_get(cwist_http_header_node *head, const char *key)`
- `void cwist_http_header_free_all(cwist_http_header_node *head)`

### 메서드 헬퍼
- `const char *cwist_http_method_to_string(cwist_http_method_t method)`
- `cwist_http_method_t cwist_http_string_to_method(const char *method_str)`

### 소켓 헬퍼
- `int cwist_make_socket_ipv4(struct sockaddr_in *sockv4, const char *address, uint16_t port, uint16_t backlog)`
- `int cwist_make_socket_dual(struct sockaddr_in6 *sockv6, const char *address, uint16_t port, uint16_t backlog)`
- `cwist_error_t cwist_accept_socket(int server_fd, struct sockaddr *sockv4, void (*handler_func)(int client_fd))`
- `cwist_error_t cwist_http_server_loop(int server_fd, cwist_server_config *config, void (*handler)(int))`

## 세션 매니저

### 아레나
- `void session_arena_init(struct session_arena *arena, uint8_t *buffer, size_t capacity)`
- `void *session_arena_alloc(struct session_arena *arena, size_t size)`
- `void session_arena_reset(struct session_arena *arena)`

### 공유 세션 (침습형 참조 카운트)
- `void session_rc_init(struct session_rc_header *header, void (*destructor)(void *))`
- `void *session_shared_alloc(size_t payload_size, void (*destructor)(void *))`
- `void session_shared_inc(void *payload)`
- `void session_shared_dec(void *payload)`

### 매니저
- `void session_manager_init(struct session_manager *manager, uint8_t *buffer, size_t capacity)`
- `void session_manager_reset(struct session_manager *manager)`

## 쿼리와 쿠키

### 쿼리 맵 (`<cwist/net/http/query.h>`)
- `size_t cwist_query_map_get_all(cwist_query_map *map, const char *key, const char **out_values, size_t max_values)`

### 쿠키 (`<cwist/net/http/cookie.h>`)
- `cwist_error_t cwist_cookie_set_ex(cwist_http_response *res, const char *name, const char *value, const cwist_cookie_options *opts, const char *expires_http_date, bool partitioned)`

## JSON 빌더 (`<cwist/core/utils/json_builder.h>`)
- `cwist_error_t cwist_json_add_int64(cwist_json_builder *b, const char *key, int64_t val)`
- `cwist_error_t cwist_json_add_uint64(cwist_json_builder *b, const char *key, uint64_t val)`
- `cwist_error_t cwist_json_add_double(cwist_json_builder *b, const char *key, double val)`
- `cwist_error_t cwist_json_add_raw(cwist_json_builder *b, const char *key, const char *raw_json)`

## 데이터베이스와 커넥션 풀

### SQLite (`<cwist/core/db/sql.h>`, `<cwist/core/db/pool.h>`)
- `cwist_error_t cwist_db_exec_params(cwist_db *db, const char *sql, int n_params, const char *const *param_values)`
- `cwist_error_t cwist_db_query_params(cwist_db *db, const char *sql, int n_params, const char *const *param_values, cJSON **result)`
- `cwist_error_t cwist_db_pool_exec_params(cwist_db_pool_t *pool, const char *sql, int n_params, const char *const *param_values)`
- `cwist_error_t cwist_db_pool_query_params(cwist_db_pool_t *pool, const char *sql, int n_params, const char *const *param_values, cJSON **result)`

### PostgreSQL (`<cwist/core/db/pg.h>`)
- `bool cwist_pg_ping(cwist_pg_t *pg)`
- `void cwist_pg_set_timeout_ms(cwist_pg_t *pg, int query_timeout_ms)`
- `cwist_pg_pool_t *cwist_pg_pool_create(const char *conninfo, size_t size)`
- `void cwist_pg_pool_destroy(cwist_pg_pool_t *pool)`
- `cwist_pg_t *cwist_pg_pool_acquire(cwist_pg_pool_t *pool)`
- `void cwist_pg_pool_release(cwist_pg_pool_t *pool, cwist_pg_t *conn)`
- `cwist_error_t cwist_pg_pool_exec(cwist_pg_pool_t *pool, const char *sql)`
- `cwist_error_t cwist_pg_pool_exec_params(cwist_pg_pool_t *pool, const char *sql, int n_params, const char *const *param_values, cJSON **out_rows)`

### MySQL / MariaDB (`<cwist/core/db/mysql.h>`)
- `bool cwist_mysql_ping(cwist_mysql_t *mysql)`
- `cwist_mysql_pool_t *cwist_mysql_pool_create(const char *conninfo, size_t size)`
- `void cwist_mysql_pool_destroy(cwist_mysql_pool_t *pool)`
- `cwist_mysql_t *cwist_mysql_pool_acquire(cwist_mysql_pool_t *pool)`
- `void cwist_mysql_pool_release(cwist_mysql_pool_t *pool, cwist_mysql_t *conn)`
- `cwist_error_t cwist_mysql_pool_exec(cwist_mysql_pool_t *pool, const char *sql)`
- `cwist_error_t cwist_mysql_pool_exec_params(cwist_mysql_pool_t *pool, const char *sql, int n_params, const char *const *param_values, cJSON **out_rows)`

## HTTP 클라이언트 (`<cwist/net/http/http_client.h>`)
- `void cwist_http_client_set_connect_timeout_ms(cwist_http_client *client, long timeout_ms)`
- `cwist_error_t cwist_http_client_set_proxy(cwist_http_client *client, const char *proxy_url)`
- `cwist_error_t cwist_http_client_set_client_cert(cwist_http_client *client, const char *cert_path, const char *key_path)`

## GraphQL 구독 (`<cwist/net/graphql/graphql_ws.h>`)
- `void cwist_graphql_ws_set_auth_cb(cwist_graphql_ws_t *ws, cwist_graphql_ws_auth_fn cb, void *user_data)`

## Redis와 NATS

### Redis (`<cwist/net/redis/cwist_redis.h>`)
- `cwist_error_t cwist_redis_psubscribe(cwist_redis_t *r, const char **patterns, size_t count, cwist_redis_msg_bin_cb cb, void *user_data)`
- `cwist_error_t cwist_redis_pool_set_auth(cwist_redis_pool_t *pool, const char *password)`
- `cwist_error_t cwist_redis_pool_set_db(cwist_redis_pool_t *pool, int db_index)`

### NATS (`<cwist/net/nats/cwist_nats.h>`)
- `cwist_error_t cwist_nats_publish_bytes(cwist_nats_t *nc, const char *subject, const void *data, size_t len)`
- `cwist_error_t cwist_nats_flush(cwist_nats_t *nc, int timeout_ms)`
- `cwist_error_t cwist_nats_unsubscribe(cwist_nats_t *nc)`

## 보안, 미들웨어, 텔레메트리 및 헬스 프로브

### JWT (`<cwist/security/jwt/jwt.h>`)
- `cwist_jwt_claims *cwist_jwt_verify_es256_with_leeway(const char *token, const char *public_key_pem, long leeway_seconds)`
- `cwist_jwt_claims *cwist_jwt_verify_ed25519_with_leeway(const char *token, const char *public_key_pem, long leeway_seconds)`
- `char *cwist_jwt_sign_rs256(const char *payload_json, const char *private_key_pem, long exp_seconds)`
- `cwist_jwt_claims *cwist_jwt_verify_rs256(const char *token, const char *public_key_pem)`
- `bool cwist_jwt_claims_check(const cwist_jwt_claims *claims, const char *expected_iss, const char *expected_aud, const char *expected_sub)`

### WAF와 CSRF (`<cwist/sys/app/waf.h>`, `<cwist/sys/app/csrf.h>`)
- `int cwist_waf_add_rule(const char *pattern)`
- `void cwist_waf_set_audit_mode(bool audit_only)`
- `cwist_error_t cwist_csrf_rotate_token(cwist_http_request *req, cwist_http_response *res)`

### CORS와 OpenTelemetry (`<cwist/sys/app/middleware.h>`, `<cwist/sys/app/otel.h>`)
- `cwist_middleware_func cwist_mw_cors_config(const char *const *allowed_origins, size_t origin_count, bool allow_credentials, const char *allowed_methods, const char *allowed_headers, int max_age_seconds)`
- `cwist_middleware_func cwist_mw_otel_trace(const cwist_otel_cfg_t *cfg)`
- `const char *cwist_mw_otel_get_trace_id(const cwist_http_request *req)`
- `cwist_error_t cwist_otel_set_header(const char *name, const char *value)`

### 헬스 프로브 (`<cwist/sys/health/healthz.h>`)
- `cwist_error_t cwist_healthz_add_probe_ex(cwist_healthz_t *hz, const char *name, cwist_healthz_probe_fn fn, void *user_data, int flags)`
- `bool cwist_healthz_check_kind(cwist_healthz_t *hz, int kind, char *out_json, size_t out_cap)`

## 영속 작업 큐 (`<cwist/sys/job/durable_queue.h>`)
- `cwist_error_t cwist_job_queue_enqueue_delayed(cwist_job_queue_t *q, const char *type, const void *payload, size_t len, uint64_t delay_ms, char *out_id, size_t out_id_cap)`
- `cwist_error_t cwist_job_queue_extend_lease(cwist_job_queue_t *q, const cwist_job_t *job, uint64_t extra_ms)`
- `cwist_error_t cwist_job_queue_replay_dead(cwist_job_queue_t *q, size_t max_count, size_t *out_replayed)`
