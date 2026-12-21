# GraphQL 및 구독 API

*헤더:* `<cwist/net/graphql/graphql.h>`, `<cwist/net/graphql/graphql_ws.h>`

GraphQL 쿼리/뮤테이션 실행 엔진과 인프로세스 스레드 안전 pub/sub 브로커 기반의 `graphql-transport-ws` WebSocket 구독 API입니다.

## 쿼리 및 뮤테이션

*헤더:* `<cwist/net/graphql/graphql.h>`

### 제한 상수 및 타입

| 상수 | 값 | 의미 |
|---|---|---|
| `CWIST_GRAPHQL_MAX_QUERY_SIZE` | `65536` | 최대 GraphQL 쿼리 길이 (64 KiB) |
| `CWIST_GRAPHQL_MAX_FIELDS` | `128` | 선택 집합당 최대 필드 수 |
| `CWIST_GRAPHQL_MAX_DEPTH` | `16` | 최대 쿼리 중첩 깊이 |

```c
typedef struct cwist_graphql_schema cwist_graphql_schema_t;
typedef cJSON *(*cwist_graphql_resolver_fn)(const cJSON *args, const cJSON *variables, void *ctx);
```
`cwist_graphql_resolver_fn`은 빌린 `args`와 `variables` `cJSON` 객체(없으면 `NULL`)를 받아 새로 할당한 `cJSON *` 값을 반환하며, 성공 시 반환값의 소유권은 CWIST로 이전됩니다.

### 스키마 및 실행 함수
```c
cwist_graphql_schema_t *cwist_graphql_schema_create(void);
void cwist_graphql_schema_destroy(cwist_graphql_schema_t *schema);
bool cwist_graphql_add_query(cwist_graphql_schema_t *schema, const char *field,
                             cwist_graphql_resolver_fn resolver, void *ctx);
bool cwist_graphql_add_mutation(cwist_graphql_schema_t *schema, const char *field,
                                cwist_graphql_resolver_fn resolver, void *ctx);
cwist_error_t cwist_graphql_execute(cwist_graphql_schema_t *schema, const char *request_json,
                                    cwist_sstring **out_json);
bool cwist_graphql_parse_subscription(const char *query, const cJSON *variables, char *field_out,
                                      size_t field_cap, cJSON **args_out);
void cwist_graphql_serve(cwist_graphql_schema_t *schema, cwist_http_request *req,
                         cwist_http_response *res);
```
`cwist_graphql_add_query()`와 `cwist_graphql_add_mutation()`은 최상위 필드 리졸버를 등록하거나 교체합니다. `cwist_graphql_execute()`는 `query`와 선택적 `operationName`/`variables`를 담은 JSON 요청 본문을 실행하고 직렬화된 응답을 `*out_json`에 기록합니다. `cwist_graphql_parse_subscription()`은 `subscription` 연산의 루트 필드 이름과 인자를 추출합니다(`args_out`은 호출자 소유의 `cJSON` 객체 또는 `NULL`). `cwist_graphql_serve()`는 `application/json` 및 GraphQL 요청을 처리하는 CWIST HTTP POST 핸들러 어댑터입니다.

## 구독 (`graphql-transport-ws`)

*헤더:* `<cwist/net/graphql/graphql_ws.h>`

논블로킹 리액터 WebSocket 경로(`C1M` 모드) 위에서 `graphql-transport-ws` 서브프로토콜(`connection_init` -> `connection_ack`, `subscribe` -> `next`/`complete`/`error`, `ping`/`pong`)을 구현합니다.

### 상수 및 타입
```c
#define CWIST_GRAPHQL_WS_DEFAULT_MAX_OPERATIONS 100

typedef struct cwist_graphql_ws cwist_graphql_ws_t;
typedef struct cwist_graphql_event_source cwist_graphql_event_source_t;

typedef cwist_graphql_event_source_t *(*cwist_graphql_subscribe_fn)(const cJSON *args,
                                                                    const cJSON *variables,
                                                                    void *ctx);
typedef bool (*cwist_graphql_ws_auth_fn)(const cJSON *connection_params, void *user_data);
```
구독 리졸버는 `subscribe` 수신 시 리액터 스레드에서 호출됩니다. `NULL`을 반환하면 해당 연산은 GraphQL `error` 메시지로 거부됩니다. `cwist_graphql_ws_auth_fn`은 `connection_init` 단계에서 `payload` JSON 객체(`connection_params`, `NULL`일 수 있음)와 함께 호출되며 `true`를 반환하면 `connection_ack`를 보내고 `false`를 반환하면 종료 코드 `4401`로 연결을 닫습니다.

### 엔드포인트 생명주기 및 등록
```c
cwist_graphql_ws_t *cwist_graphql_ws_create(cwist_graphql_schema_t *schema);
void cwist_graphql_ws_destroy(cwist_graphql_ws_t *gws);
void cwist_graphql_ws_set_auth_cb(cwist_graphql_ws_t *ws, cwist_graphql_ws_auth_fn cb,
                                  void *user_data);
void cwist_graphql_ws_set_max_operations(cwist_graphql_ws_t *gws, size_t max);
bool cwist_graphql_ws_add_subscription(cwist_graphql_ws_t *gws, const char *field,
                                       cwist_graphql_subscribe_fn subscribe_fn, void *ctx);
cwist_error_t cwist_app_graphql_ws(struct cwist_app *app, const char *path,
                                   cwist_graphql_ws_t *gws);
```
`cwist_graphql_ws_create()`는 `schema`에 연결된 엔드포인트를 생성합니다(`schema`의 소유권은 갖지 않으므로 엔드포인트와 모든 활성 연결보다 오래 생존해야 합니다). `cwist_graphql_ws_set_auth_cb()`는 `connection_init` 시 호출할 인증 콜백을 등록하며 `NULL`을 넘기면 사용자 지정 인증을 비활성화합니다. `cwist_graphql_ws_set_max_operations()`는 연결당 동시 구독 수를 제한합니다(기본값 `100`, `0`은 무제한). `cwist_app_graphql_ws()`는 리액터(`C1M`) 모드에서 `app`에 `GET` WebSocket 라우트를 등록합니다(클래식 모드에서는 `501`, `graphql-transport-ws` 미제시 시 `400`, 5초 내 `connection_init` 미완료 시 `4408`로 종료). 라우트와 각 연결이 `gws`에 대한 내부 참조를 보유하므로 호출자는 등록 후 `cwist_graphql_ws_destroy()`로 자신의 참조를 해제할 수 있습니다.

### 저수준 업그레이드 및 리액터 연결
```c
bool cwist_graphql_ws_upgrade_response(cwist_http_request *req, cwist_http_response *res);
bool cwist_graphql_ws_upgrade_response_ex(cwist_http_request *req, cwist_http_response *res,
                                          const char *const *allowed_origins,
                                          size_t origin_count);
bool cwist_graphql_ws_upgrade(cwist_http_request *req, int client_fd);
bool cwist_graphql_ws_upgrade_ex(cwist_http_request *req, int client_fd,
                                 const char *const *allowed_origins, size_t origin_count);
bool cwist_graphql_ws_attach(cwist_graphql_ws_t *gws, int fd, cwist_reactor_t *reactor,
                             const uint8_t *initial, size_t initial_len);
bool cwist_graphql_ws_attach_ex(cwist_graphql_ws_t *gws, int fd, cwist_reactor_t *reactor,
                                const uint8_t *initial, size_t initial_len,
                                uint64_t init_timeout_ms);
```
`cwist_graphql_ws_upgrade_response()`와 `cwist_graphql_ws_upgrade()`는 `graphql-transport-ws` 협상과 WebSocket Origin 정책을 검사하며(거부된 Origin에는 `403`), `_ex` 변형은 명시적 허용 목록을 받습니다. `cwist_graphql_ws_attach()`는 5000 ms의 `connection_init` 타임아웃으로 `fd`를 `reactor`에 넘기며(`cwist_graphql_ws_attach_ex()`는 사용자 지정 타임아웃을 받고 `0`은 타이머를 끕니다), 실패 시 `fd`를 닫고 `false`를 반환합니다.

### 이벤트 소스와 브로커 발행
```c
cwist_graphql_event_source_t *cwist_graphql_event_source_create(void);
bool cwist_graphql_event_source_add_topic(cwist_graphql_event_source_t *src, const char *topic);
void cwist_graphql_event_source_destroy(cwist_graphql_event_source_t *src);
size_t cwist_graphql_publish(const char *topic, const cJSON *payload);
```
구독 리졸버는 `cwist_graphql_event_source_create()`로 이벤트 소스를 만들고 `cwist_graphql_event_source_add_topic()`으로 토픽을 추가해 반환합니다(구독 종료 시 엔드포인트가 자동 해제). `cwist_graphql_publish()`는 스레드 안전하며 호출 프로세스 내 일치하는 모든 구독에 `payload`(빌린 포인터, `NULL`이면 JSON `null`)를 담당 리액터 스레드로 전달하고 대기열에 추가된 `next` 메시지 수를 반환합니다.

## 예제

```c
#include <cwist/net/graphql/graphql.h>
#include <cwist/net/graphql/graphql_ws.h>

static cJSON *resolve_hello(const cJSON *args, const cJSON *vars, void *ctx) {
    (void)args; (void)vars; (void)ctx;
    return cJSON_CreateString("hello from CWIST");
}

static cwist_graphql_event_source_t *sub_ticks(const cJSON *args, const cJSON *vars, void *ctx) {
    (void)args; (void)vars; (void)ctx;
    cwist_graphql_event_source_t *src = cwist_graphql_event_source_create();
    if (src) cwist_graphql_event_source_add_topic(src, "ticks");
    return src;
}

void register_graphql(cwist_graphql_schema_t **out_schema, cwist_graphql_ws_t **out_ws) {
    cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
    cwist_graphql_add_query(schema, "hello", resolve_hello, NULL);

    cwist_graphql_ws_t *gws = cwist_graphql_ws_create(schema);
    cwist_graphql_ws_add_subscription(gws, "ticks", sub_ticks, NULL);

    *out_schema = schema;
    *out_ws = gws;
}
```
