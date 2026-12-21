# gRPC 및 Protobuf API

*헤더:* `<cwist/net/grpc/grpc.h>`, `<cwist/net/grpc/grpc_client.h>`, `<cwist/net/grpc/grpc_channel.h>`, `<cwist/net/grpc/protobuf.h>`

gRPC 서버 메서드 등록, 스트리밍 및 증분 프레이밍, HTTP/2 기반 gRPC 클라이언트, gRFC A6 재시도 정책을 갖춘 로드밸런싱 채널, 경량 Protobuf 와이어 직렬화 헬퍼 API입니다.

## 서버 및 프레이밍

*헤더:* `<cwist/net/grpc/grpc.h>`

### `cwist_grpc_status_t`
```c
typedef enum cwist_grpc_status {
    CWIST_GRPC_OK = 0,
    CWIST_GRPC_CANCELLED = 1,
    CWIST_GRPC_UNKNOWN = 2,
    CWIST_GRPC_INVALID_ARGUMENT = 3,
    CWIST_GRPC_DEADLINE_EXCEEDED = 4,
    CWIST_GRPC_NOT_FOUND = 5,
    CWIST_GRPC_ALREADY_EXISTS = 6,
    CWIST_GRPC_PERMISSION_DENIED = 7,
    CWIST_GRPC_RESOURCE_EXHAUSTED = 8,
    CWIST_GRPC_FAILED_PRECONDITION = 9,
    CWIST_GRPC_ABORTED = 10,
    CWIST_GRPC_OUT_OF_RANGE = 11,
    CWIST_GRPC_UNIMPLEMENTED = 12,
    CWIST_GRPC_INTERNAL = 13,
    CWIST_GRPC_UNAVAILABLE = 14,
    CWIST_GRPC_DATA_LOSS = 15,
    CWIST_GRPC_UNAUTHENTICATED = 16,
} cwist_grpc_status_t;
```
표준 gRPC 상태 코드(`0`~`16`)입니다.

### 핵심 타입 및 콜백
```c
typedef struct cwist_grpc_message {
    uint8_t compressed;
    const uint8_t *data;
    size_t len;
} cwist_grpc_message;

typedef struct cwist_grpc_stream {
    cwist_http_request *req;
    cwist_http_response *res;
    const cwist_grpc_message *messages;
    size_t message_count;
    cwist_grpc_status_t status;
    const char *status_message;
    int closed;
    int (*write_frame)(void *ctx, const uint8_t *frame, size_t frame_len, int end_stream);
    void *write_frame_ctx;
    void *session;
    int cancelled;
    uint64_t deadline_ms;
    size_t recv_pos;
    int retry_pushback_set;
    int32_t retry_pushback_ms;
} cwist_grpc_stream;

typedef struct cwist_grpc_decoder {
    uint8_t header[5];
    size_t header_len;
    uint8_t *payload;
    size_t payload_len;
    size_t payload_used;
    uint8_t compressed;
    size_t max_message_size;
} cwist_grpc_decoder;

typedef int (*cwist_grpc_message_callback)(void *ctx, const cwist_grpc_message *message);
typedef void (*cwist_grpc_unary_handler_func)(cwist_http_request *req, cwist_http_response *res,
                                              const cwist_grpc_message *message, void *user_ctx);
typedef void (*cwist_grpc_stream_handler_func)(cwist_grpc_stream *stream, void *user_ctx);
typedef void (*cwist_grpc_release_func)(void *user_ctx);
```
`cwist_grpc_message`는 디코딩된 단일 gRPC 길이 접두사 프레임을 나타냅니다. `cwist_grpc_stream`은 증분 HTTP/2 경로(`session != NULL`) 또는 버퍼링된 인프로세스 경로의 스트리밍 RPC를 표현합니다. `cwist_grpc_decoder`는 임의로 분할된 HTTP/2 `DATA` 청크에서 gRPC 프레임을 증분 재조립합니다.

### 메시지 인코딩, 디코딩 및 응답
```c
int cwist_grpc_decode_message(const void *frame, size_t frame_len, cwist_grpc_message *out);
int cwist_grpc_decode_next_message(const void *frames, size_t frames_len, size_t *offset,
                                   cwist_grpc_message *out);
int cwist_grpc_encode_message(const void *payload, size_t payload_len, uint8_t compressed,
                              uint8_t **out, size_t *out_len);
void cwist_grpc_set_response(cwist_http_response *res, cwist_grpc_status_t status,
                             const char *message, const void *payload, size_t payload_len);
void cwist_grpc_set_error(cwist_http_response *res, cwist_grpc_status_t status,
                          const char *message);
void cwist_grpc_decoder_init(cwist_grpc_decoder *decoder, size_t max_message_size);
void cwist_grpc_decoder_destroy(cwist_grpc_decoder *decoder);
int cwist_grpc_decoder_feed(cwist_grpc_decoder *decoder, const void *data, size_t len,
                            cwist_grpc_message_callback callback, void *ctx);
```
`cwist_grpc_encode_message()`는 5바이트 프레이밍이 적용된 버퍼를 `*out`에 할당합니다(`cwist_free()`로 해제). `cwist_grpc_decode_message()`와 `cwist_grpc_decode_next_message()`는 페이로드를 복사하지 않고 단일 프레임 또는 연속 프레임을 디코딩합니다. `cwist_grpc_set_response()`와 `cwist_grpc_set_error()`는 단항(unary) 응답의 헤더, 본문 및 gRPC 상태 트레일러를 설정합니다. `cwist_grpc_decoder_feed()`는 증분 청크에서 완성된 프레임마다 `callback`을 호출합니다.

### 스트림 조작 및 메타데이터
```c
int cwist_grpc_stream_send(cwist_grpc_stream *stream, const void *payload, size_t payload_len);
void cwist_grpc_stream_close(cwist_grpc_stream *stream, cwist_grpc_status_t status,
                             const char *message);
void cwist_grpc_stream_set_retry_pushback(cwist_grpc_stream *stream, int32_t ms);
void cwist_grpc_stream_set_writer(cwist_grpc_stream *stream,
                                  int (*write_frame)(void *, const uint8_t *, size_t, int),
                                  void *ctx);
int cwist_grpc_stream_recv(cwist_grpc_stream *stream, cwist_grpc_message *out);
int cwist_grpc_stream_cancelled(cwist_grpc_stream *stream);
uint64_t cwist_grpc_stream_deadline_remaining_ms(cwist_grpc_stream *stream);
const char *cwist_grpc_metadata_get(cwist_http_request *req, const char *key);
int cwist_grpc_metadata_get_binary(cwist_http_request *req, const char *key, uint8_t *out,
                                   size_t out_cap, size_t *out_len);
int cwist_grpc_parse_timeout(const char *value, uint64_t *out_ms);
```
`cwist_grpc_stream_recv()`는 HTTP/2 경로에서 블로킹 수신을 수행하며 메시지 도착 시 `1`(`out->data`는 다음 `recv`까지 유효), 클라이언트 half-close(`END_STREAM`) 시 `0`, 취소, 마감 시간 만료 또는 전송 오류 시 `-1`을 반환합니다(서버 종료 시 `stream->status`와 `stream->status_message` 갱신). `cwist_grpc_stream_cancelled()`는 취소 또는 만료 시 0이 아닌 값을 반환하고, `cwist_grpc_stream_deadline_remaining_ms()`는 남은 밀리초(`grpc-timeout` 미설정 시 `UINT64_MAX`)를 반환합니다. `cwist_grpc_stream_set_retry_pushback()`은 트레일러에 `grpc-retry-pushback-ms`를 첨부합니다(음수는 재시도 금지 요청). `cwist_grpc_metadata_get_binary()`는 `*-bin` 헤더를 base64 디코딩합니다(성공 `0`, 미존재/오류 `-1`, 버퍼 부족 `-2`이며 필요 크기를 `*out_len`에 기록). `cwist_grpc_parse_timeout()`은 `"100m"`, `"2S"` 등의 값을 밀리초로 파싱합니다(성공 `0`, 형식 오류 `-1`).

### 앱 등록, 내장 서비스 및 HTTP/2 훅
```c
int cwist_app_grpc_health(struct cwist_app *app);
int cwist_app_grpc_health_set_status(struct cwist_app *app, const char *service, int serving);
int cwist_app_grpc_health_watchers(struct cwist_app *app);
int cwist_app_grpc_reflection(struct cwist_app *app);
int cwist_app_grpc_unary(struct cwist_app *app, const char *service, const char *method,
                         cwist_grpc_unary_handler_func handler, void *user_ctx);
int cwist_app_grpc_stream(struct cwist_app *app, const char *service, const char *method,
                          cwist_grpc_stream_handler_func handler, void *user_ctx);
int cwist_app_grpc_unary_ex(struct cwist_app *app, const char *service, const char *method,
                            cwist_grpc_unary_handler_func handler, void *user_ctx,
                            cwist_grpc_release_func release);
int cwist_app_grpc_stream_ex(struct cwist_app *app, const char *service, const char *method,
                             cwist_grpc_stream_handler_func handler, void *user_ctx,
                             cwist_grpc_release_func release);
int cwist_app_grpc_unregister(struct cwist_app *app, const char *service, const char *method,
                              cwist_grpc_release_func release);
const cwist_http2_stream_hooks *cwist_grpc_http2_hooks(void);
void cwist_grpc_routes_destroy(struct cwist_app *app);
int cwist_grpc_routes_clone(struct cwist_app *dst, const struct cwist_app *src);
```
`cwist_app_grpc_health()`는 `grpc.health.v1.Health`(`Check`, `Watch`)를 등록하며 빈 서비스 이름 `""`은 서버 전체 상태(기본 `SERVING`)를 가리킵니다. `cwist_app_grpc_reflection()`은 `grpc.reflection.v1alpha.ServerReflection`을 등록합니다. `cwist_app_grpc_unary_ex()`와 `cwist_app_grpc_stream_ex()`는 등록 해제, 다른 `user_ctx`로 교체, 또는 앱 파괴 시 진행 중이던 호출이 모두 끝난 뒤 정확히 한 번 실행되는 `release` 콜백을 받습니다. `cwist_app_grpc_unregister()`는 새 호출을 즉시 `UNIMPLEMENTED`로 거부하되 실행 중인 호출은 정상 종료시키며, `Health` 메서드 중 하나를 해제하면 전체 헬스 서비스가 제거되고 활성 `Watch` 스트림은 `UNAVAILABLE`로 종료됩니다. `cwist_grpc_http2_hooks()`는 증분 스트리밍 전송을 위한 HTTP/2 스트림 훅을 반환합니다.

## gRPC 클라이언트

*헤더:* `<cwist/net/grpc/grpc_client.h>`

평문 `h2c`와 ALPN `"h2"` TLS를 지원하는 단일 연결 HTTP/2 gRPC 클라이언트입니다. 연결당 동시에 하나의 활성 호출만 허용합니다.

### `cwist_grpc_client_options`
```c
typedef struct cwist_grpc_client cwist_grpc_client;
typedef struct cwist_grpc_call cwist_grpc_call;

typedef struct cwist_grpc_client_options {
    const char *authority;
    int use_tls;
    int verify_peer;
    uint64_t connect_timeout_ms;
    const char *tls_server_name;
} cwist_grpc_client_options;
```
`authority`는 `:authority` 헤더를 지정합니다(기본값 `host:port`). `use_tls = 0`은 `h2c` 평문, `1`은 ALPN `"h2"` TLS를 사용합니다. `verify_peer >= 0`이면 인증서와 호스트명을 검증하고 `< 0`이면 검증을 끕니다. `connect_timeout_ms = 0`은 기본값 `10000`을 사용합니다. `tls_server_name`은 TLS SNI 호스트명을 지정합니다(기본값은 연결 대상 호스트).

### 클라이언트 및 호출 함수
```c
cwist_grpc_client *cwist_grpc_client_connect(const char *host, uint16_t port,
                                             const cwist_grpc_client_options *options);
void cwist_grpc_client_close(cwist_grpc_client *client);
int cwist_grpc_client_dead(cwist_grpc_client *client);
cwist_grpc_call *cwist_grpc_call_start(cwist_grpc_client *client, const char *method,
                                       const void *request, size_t request_len,
                                       uint64_t timeout_ms);
cwist_grpc_call *cwist_grpc_call_start_ex(cwist_grpc_client *client, const char *method,
                                          const void *request, size_t request_len,
                                          uint64_t timeout_ms, uint32_t previous_attempts);
int cwist_grpc_call_await_headers(cwist_grpc_call *call);
int cwist_grpc_call_committed(const cwist_grpc_call *call);
int cwist_grpc_call_refused(const cwist_grpc_call *call);
int cwist_grpc_call_retry_pushback_ms(const cwist_grpc_call *call, int32_t *out_ms);
cwist_grpc_status_t cwist_grpc_call_status(const cwist_grpc_call *call);
int cwist_grpc_call_recv(cwist_grpc_call *call, cwist_grpc_message *out);
cwist_grpc_status_t cwist_grpc_call_finish(cwist_grpc_call *call, const char **message);
void cwist_grpc_call_cancel(cwist_grpc_call *call);
void cwist_grpc_call_destroy(cwist_grpc_call *call);
```
`cwist_grpc_call_start()`는 프레이밍된 단일 protobuf 요청을 `END_STREAM`과 함께 `method`(예: `"/pkg.Service/Method"`)로 전송하며 `timeout_ms`를 `grpc-timeout` 헤더와 로컬 타이머 양쪽에 적용합니다(만료 시 `CWIST_GRPC_DEADLINE_EXCEEDED`). `cwist_grpc_call_start_ex()`는 `previous_attempts != 0`일 때 `grpc-previous-rpc-attempts` 헤더를 추가합니다. `cwist_grpc_call_await_headers()`는 응답 헤더 수신(`0`), 스트림 종료(`1`), 또는 인자 오류(`-1`)까지 펌프합니다. `cwist_grpc_call_recv()`는 메시지 수신 시 `1`(`out->data`는 다음 `recv` 또는 파괴 전까지 유효), 스트림 종료 시 `0`, 오류 시 `-1`을 반환합니다. `cwist_grpc_call_finish()`는 트레일러를 기다린 뒤 `grpc-status`를 반환하며 필요 시 `*message`에 `grpc-message`를 설정합니다. `cwist_grpc_call_cancel()`은 `RST_STREAM(CANCEL)`을 전송합니다.

## gRPC 클라이언트 채널

*헤더:* `<cwist/net/grpc/grpc_channel.h>`

대상 이름(`dns:`, `ipv4:`, `ipv6:`, 또는 스킴 없는 `host[:port]`)을 해석하고 지수 백오프로 지연 연결 서브채널을 관리하며, 클라이언트 측 로드밸런싱(`pick_first` 또는 `round_robin`)과 gRFC A6 재시도 정책 및 스로틀링을 제공합니다.

### 정책, 상태 및 옵션
```c
typedef struct cwist_grpc_channel cwist_grpc_channel;
typedef struct cwist_grpc_channel_call cwist_grpc_channel_call;

typedef enum cwist_grpc_lb_policy {
    CWIST_GRPC_LB_PICK_FIRST = 0,
    CWIST_GRPC_LB_ROUND_ROBIN = 1,
} cwist_grpc_lb_policy;

typedef enum cwist_grpc_channel_state {
    CWIST_GRPC_CHANNEL_IDLE = 0,
    CWIST_GRPC_CHANNEL_CONNECTING,
    CWIST_GRPC_CHANNEL_READY,
    CWIST_GRPC_CHANNEL_TRANSIENT_FAILURE,
    CWIST_GRPC_CHANNEL_SHUTDOWN,
} cwist_grpc_channel_state;

#define CWIST_GRPC_STATUS_BIT(code) (1u << (code))

typedef struct cwist_grpc_retry_policy {
    uint32_t max_attempts;
    uint64_t initial_backoff_ms;
    uint64_t max_backoff_ms;
    double backoff_multiplier;
    uint32_t retryable_status_mask;
} cwist_grpc_retry_policy;

typedef struct cwist_grpc_retry_throttle {
    double max_tokens;
    double token_ratio;
} cwist_grpc_retry_throttle;

typedef struct cwist_grpc_channel_options {
    const char *authority;
    int use_tls;
    int verify_peer;
    uint64_t connect_timeout_ms;
    cwist_grpc_lb_policy lb_policy;
    const cwist_grpc_retry_policy *retry_policy;
    const cwist_grpc_retry_throttle *retry_throttle;
    uint64_t per_rpc_buffer_limit;
    int wait_for_ready;
} cwist_grpc_channel_options;
```
`cwist_grpc_retry_policy`는 `max_attempts >= 2`(최대 `5`로 제한), 양수 `initial_backoff_ms`, `max_backoff_ms`와 유한한 양수 `backoff_multiplier`, 그리고 `0..16` 범위의 코드만 포함하는 비어 있지 않은 `retryable_status_mask`를 요구합니다. `cwist_grpc_retry_throttle`은 `(0, 1000]` 범위의 `max_tokens`와 `token_ratio > 0`을 요구합니다. `per_rpc_buffer_limit = 0`은 기본값 `256 KiB`입니다(이를 초과하는 요청은 전송하되 재시도하지 않습니다).

### 채널 함수
```c
cwist_grpc_channel *cwist_grpc_channel_connect(const char *target,
                                               const cwist_grpc_channel_options *options);
void cwist_grpc_channel_close(cwist_grpc_channel *channel);
cwist_grpc_channel_state cwist_grpc_channel_get_state(cwist_grpc_channel *channel);
int cwist_grpc_channel_apply_service_config_json(cwist_grpc_channel *channel, const char *json);
cwist_grpc_channel_call *cwist_grpc_channel_call_start(cwist_grpc_channel *channel,
                                                       const char *method, const void *request,
                                                       size_t request_len, uint64_t timeout_ms);
int cwist_grpc_channel_call_recv(cwist_grpc_channel_call *call, cwist_grpc_message *out);
cwist_grpc_status_t cwist_grpc_channel_call_finish(cwist_grpc_channel_call *call,
                                                   const char **message);
void cwist_grpc_channel_call_cancel(cwist_grpc_channel_call *call);
void cwist_grpc_channel_call_destroy(cwist_grpc_channel_call *call);
uint32_t cwist_grpc_channel_call_attempts(const cwist_grpc_channel_call *call);
cwist_grpc_status_t cwist_grpc_channel_unary(cwist_grpc_channel *channel, const char *method,
                                             const void *request, size_t request_len,
                                             uint64_t timeout_ms, uint8_t **response,
                                             size_t *response_len, char **status_message);
```
`cwist_grpc_channel_connect()`는 `target`을 해석하고 옵션을 검증하며, 잘못된 대상, 미지원 스킴, 해석 실패, 또는 유효하지 않은 재시도 설정 시 `NULL`을 반환합니다. `cwist_grpc_channel_apply_service_config_json()`은 JSON 서비스 설정(`loadBalancingConfig`, `loadBalancingPolicy`, `methodConfig`, `retryThrottling`)을 적용하며 검증 실패 시 채널 설정을 유지한 채 `-1`을 반환합니다. `cwist_grpc_channel_unary()`는 단항 RPC를 실행하고 힙에 할당된 `*response`와 선택적 `*status_message`를 반환합니다(호출자가 해제).

## Protobuf 와이어 헬퍼

*헤더:* `<cwist/net/grpc/protobuf.h>`

### 타입 및 상수
```c
typedef enum cwist_pb_wire_type {
    CWIST_PB_VARINT = 0,
    CWIST_PB_64BIT = 1,
    CWIST_PB_LEN = 2,
    CWIST_PB_32BIT = 5,
} cwist_pb_wire_type_t;

#define CWIST_PB_MAX_FIELD_NUMBER 536870911u

typedef struct cwist_pb_writer {
    uint8_t *data;
    size_t len;
    size_t cap;
} cwist_pb_writer;

typedef struct cwist_pb_reader {
    const uint8_t *data;
    size_t len;
    size_t pos;
} cwist_pb_reader;

typedef struct cwist_pb_field {
    uint32_t number;
    cwist_pb_wire_type_t wire_type;
    uint64_t varint;
    const uint8_t *bytes;
    size_t len;
} cwist_pb_field;
```

### 라이터 함수
```c
void cwist_pb_writer_init(cwist_pb_writer *w);
void cwist_pb_writer_free(cwist_pb_writer *w);
int cwist_pb_writer_reserve(cwist_pb_writer *w, size_t extra);
int cwist_pb_write_varint(cwist_pb_writer *w, uint64_t value);
int cwist_pb_write_key(cwist_pb_writer *w, uint32_t field_number, cwist_pb_wire_type_t wire_type);
int cwist_pb_write_uint64_field(cwist_pb_writer *w, uint32_t field_number, uint64_t value);
int cwist_pb_write_int64_field(cwist_pb_writer *w, uint32_t field_number, int64_t value);
int cwist_pb_write_bool_field(cwist_pb_writer *w, uint32_t field_number, int value);
int cwist_pb_write_raw32(cwist_pb_writer *w, uint32_t value);
int cwist_pb_write_raw64(cwist_pb_writer *w, uint64_t value);
int cwist_pb_write_fixed32_field(cwist_pb_writer *w, uint32_t field_number, uint32_t value);
int cwist_pb_write_fixed64_field(cwist_pb_writer *w, uint32_t field_number, uint64_t value);
int cwist_pb_write_float_field(cwist_pb_writer *w, uint32_t field_number, float value);
int cwist_pb_write_double_field(cwist_pb_writer *w, uint32_t field_number, double value);
int cwist_pb_write_bytes_field(cwist_pb_writer *w, uint32_t field_number, const void *data,
                               size_t len);
int cwist_pb_write_string_field(cwist_pb_writer *w, uint32_t field_number, const char *value);
```
라이터 함수는 필요에 따라 `w->data`를 확장하며 성공 시 `0`, 할당 또는 인자 오류 시 `-1`을 반환합니다. 사용 후 `cwist_pb_writer_free()`로 해제합니다.

### 리더, 비트 로드 및 ZigZag 헬퍼
```c
void cwist_pb_reader_init(cwist_pb_reader *r, const void *data, size_t len);
int cwist_pb_read_varint(cwist_pb_reader *r, uint64_t *out);
int cwist_pb_read_field(cwist_pb_reader *r, cwist_pb_field *field);
int cwist_pb_skip_field(cwist_pb_reader *r, const cwist_pb_field *field);
uint64_t cwist_pb_zigzag_encode(int64_t value);
int64_t cwist_pb_zigzag_decode(uint64_t value);

static inline uint32_t cwist_pb_load32_le(const uint8_t *p);
static inline uint64_t cwist_pb_load64_le(const uint8_t *p);
static inline uint32_t cwist_pb_float_bits(float value);
static inline uint64_t cwist_pb_double_bits(double value);
static inline float cwist_pb_load_float(const uint8_t *p);
static inline double cwist_pb_load_double(const uint8_t *p);
```
`cwist_pb_read_field()`는 필드를 읽으면 `1`, 버퍼 끝이면 `0`, 잘못된 와이어 데이터면 `-1`을 반환합니다. 인라인 헬퍼는 비정렬 접근 없이 리틀 엔디안 고정 폭 바이트와 IEEE-754 float/double 표현을 변환합니다.

## 예제

```c
#include <cwist/net/grpc/grpc_channel.h>
#include <cwist/net/grpc/protobuf.h>
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    cwist_grpc_channel_options opts = { .use_tls = 0, .lb_policy = CWIST_GRPC_LB_ROUND_ROBIN };
    cwist_grpc_channel *ch = cwist_grpc_channel_connect("ipv4:127.0.0.1:50051", &opts);
    if (!ch) return 1;

    cwist_pb_writer w;
    cwist_pb_writer_init(&w);
    cwist_pb_write_string_field(&w, 1, "world");

    uint8_t *resp = NULL;
    size_t resp_len = 0;
    char *msg = NULL;
    cwist_grpc_status_t st = cwist_grpc_channel_unary(
        ch, "/echo.EchoService/SayHello", w.data, w.len, 2000, &resp, &resp_len, &msg);

    printf("status=%d len=%zu msg=%s\n", (int)st, resp_len, msg ? msg : "");
    free(resp);
    free(msg);
    cwist_pb_writer_free(&w);
    cwist_grpc_channel_close(ch);
    return 0;
}
```
