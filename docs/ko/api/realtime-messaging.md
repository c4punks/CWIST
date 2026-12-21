# 실시간 메시징, WebRTC 및 리버스 프록시 API

*헤더:* `<cwist/net/redis/cwist_redis.h>`, `<cwist/net/nats/cwist_nats.h>`, `<cwist/net/webrtc.h>`, `<cwist/net/proxy/proxy.h>`

내장 RESP2 Redis 클라이언트 및 커넥션 풀, NATS 클라이언트 래퍼, DataChannel 전용 WebRTC 서버(ICE-lite + DTLS + SCTP), HTTP/1.1, HTTP/2, HTTP/3, TCP 및 UDP 리버스 프록시 API입니다.

## Redis 클라이언트 (RESP2)

*헤더:* `<cwist/net/redis/cwist_redis.h>`

### 타입 및 콜백
```c
typedef struct cwist_redis cwist_redis_t;
typedef struct cwist_redis_pool cwist_redis_pool_t;
typedef void (*cwist_redis_msg_cb)(const char *channel, const char *message, void *ctx);
typedef void (*cwist_redis_msg_bin_cb)(const char *channel, const char *payload,
                                       size_t payload_len, void *user_data);

typedef struct cwist_redis_reply {
    int type;
    char *str;
    size_t len;
    long long integer;
    struct cwist_redis_reply **element;
    size_t elements;
} cwist_redis_reply_t;
```
`cwist_redis_reply_t::type`은 RESP2 타입 바이트(`'+'`, `'-'`, `':'`, `'$'`, `'*'`)를 저장합니다. `'$'`와 `':'`에서는 `str`이 NUL 종료 문자열(`len`은 정확한 바이너리 길이)이며 `integer`에 파싱된 정수 값(nil 벌크 문자열이나 nil 배열이면 `-1`)이 담깁니다. `cwist_redis_msg_bin_cb`는 바이너리 안전한 pub/sub 페이로드를 정확한 바이트 길이 `payload_len`과 함께 전달합니다.

### 단일 연결 API
```c
cwist_redis_t *cwist_redis_connect(const char *host, int port);
int cwist_redis_set_timeout_ms(cwist_redis_t *r, int timeout_ms);
void cwist_redis_close(cwist_redis_t *r);
cwist_error_t cwist_redis_command(cwist_redis_t *r, const char *cmd, char **out);
cwist_error_t cwist_redis_command_argv(cwist_redis_t *r, size_t argc, const void *const *argv,
                                       const size_t *argv_lens, char **out, size_t *out_len);
cwist_error_t cwist_redis_command_argv_reply(cwist_redis_t *r, size_t argc, const void *const *argv,
                                             const size_t *argv_lens, cwist_redis_reply_t **reply);
void cwist_redis_reply_free(cwist_redis_reply_t *reply);
cwist_error_t cwist_redis_auth(cwist_redis_t *r, const char *username, const char *password);
cwist_error_t cwist_redis_select(cwist_redis_t *r, unsigned int database);
cwist_error_t cwist_redis_get(cwist_redis_t *r, const char *key, char **out_value);
cwist_error_t cwist_redis_set(cwist_redis_t *r, const char *key, const char *value);
cwist_error_t cwist_redis_setex(cwist_redis_t *r, const char *key, const char *value, int seconds);
cwist_error_t cwist_redis_del(cwist_redis_t *r, const char *key);
cwist_error_t cwist_redis_expire(cwist_redis_t *r, const char *key, int seconds);
cwist_error_t cwist_redis_publish(cwist_redis_t *r, const char *channel, const char *message);
cwist_error_t cwist_redis_subscribe(cwist_redis_t *r, const char **channels, cwist_redis_msg_cb cb,
                                    void *ctx);
cwist_error_t cwist_redis_psubscribe(cwist_redis_t *r, const char **patterns, size_t count,
                                     cwist_redis_msg_bin_cb cb, void *user_data);
```
연결은 5초 마감 시간을 적용하며, 레거시 I/O 기본 타임아웃은 30초(`cwist_redis_set_timeout_ms()`로 변경 가능)입니다. `cwist_redis_auth()`는 평문 RESP를 사용하므로 `CWIST_REDIS_ALLOW_INSECURE_AUTH=1`이 설정되지 않으면 루프백 외 피어를 거부합니다. `cwist_redis_command()`와 `cwist_redis_command_argv()`는 nil, 배열, 또는 Redis 오류 응답에서 `err_i16 == 0`과 `*out == NULL`을 반환합니다(`*out`은 `cwist_free()`로 해제). `cwist_redis_command_argv_reply()`는 전체 트리를 반환하며 Redis `'-'` 오류 응답에서는 `-EPROTO`를 반환하되 오류 노드를 `*reply`에 채워 줍니다(모든 경우 `cwist_redis_reply_free()` 호출). 타입 헬퍼(`auth`, `select`, `get`, `set`, `setex`, `del`, `expire`, `publish`)도 Redis 오류 응답 시 `-EPROTO`를 반환합니다. `cwist_redis_subscribe()`와 `cwist_redis_psubscribe()`는 전용 연결에서 블로킹 실행됩니다. `cwist_redis_psubscribe()`는 `count`개(`> 0`)의 채널 패턴(`PSUBSCRIBE`)을 구독하고 NUL 바이트를 포함할 수 있는 바이너리 페이로드를 `cb`로 전달하며, 정상 종료 시 `0`, 오류 시 음수 errno를 반환합니다. 두 함수 모두 다른 스레드나 `cb` 내부에서 `cwist_redis_close()`를 호출해 종료합니다.

### 커넥션 풀 Redis API
```c
cwist_redis_pool_t *cwist_redis_pool_create(const char *host, int port, size_t max_conns);
cwist_error_t cwist_redis_pool_set_auth(cwist_redis_pool_t *pool, const char *password);
cwist_error_t cwist_redis_pool_set_db(cwist_redis_pool_t *pool, int db_index);
void cwist_redis_pool_destroy(cwist_redis_pool_t *pool);
cwist_error_t cwist_redis_pool_get(cwist_redis_pool_t *pool, const char *key, char **out_value);
cwist_error_t cwist_redis_pool_set(cwist_redis_pool_t *pool, const char *key, const char *value);
cwist_error_t cwist_redis_pool_setex(cwist_redis_pool_t *pool, const char *key, const char *value,
                                     int seconds);
cwist_error_t cwist_redis_pool_del(cwist_redis_pool_t *pool, const char *key);
cwist_error_t cwist_redis_pool_publish(cwist_redis_pool_t *pool, const char *channel,
                                       const char *message);
cwist_error_t cwist_redis_pool_command_argv(cwist_redis_pool_t *pool, size_t argc,
                                            const void *const *argv, const size_t *argv_lens,
                                            char **out, size_t *out_len);
cwist_error_t cwist_redis_pool_command_argv_reply_timeout(cwist_redis_pool_t *pool, size_t argc,
                                                          const void *const *argv,
                                                          const size_t *argv_lens,
                                                          unsigned timeout_ms,
                                                          cwist_redis_reply_t **reply);
```
`cwist_redis_pool_set_auth()`는 풀 연결과 재연결에 자동으로 적용할 `AUTH` 비밀번호를 설정합니다. `NULL`이나 빈 문자열을 넘기면 저장된 비밀번호를 지우며, 비밀번호 버퍼는 교체되거나 풀이 파괴될 때 `OPENSSL_cleanse()`로 소거합니다. `cwist_redis_pool_set_db()`는 풀 연결과 재연결에 자동으로 적용할 논리 데이터베이스 인덱스(`SELECT`)를 설정합니다. `cwist_redis_pool_command_argv_reply_timeout()`은 풀 대기, 재연결(요청 시 DNS 조회나 `AUTH`/`SELECT` 상태 재적용 없음), 송신 및 엄격한 RESP2 파싱(최대 중첩 8단계, 65536 노드, 벌크 문자열당 8 MiB, 총 페이로드 16 MiB 제한) 전체를 단일 `CLOCK_MONOTONIC` 예산 내에서 수행합니다. `fork()`로 상속된 풀은 `-EPERM`으로 거부하며 오류 시 `-EINVAL`, `-ETIMEDOUT`, `-EIO`, `-EPROTO`, `-EBADMSG`(최상위 Redis 오류, 연결은 재사용 가능 유지), `-ENOMEM`을 반환합니다.

## NATS 클라이언트

*헤더:* `<cwist/net/nats/cwist_nats.h>`

### 타입 및 함수
```c
typedef struct cwist_nats cwist_nats_t;
typedef struct __natsConnection natsConnection;
typedef void (*cwist_nats_msg_cb)(const char *subject, const char *data, size_t len, void *ctx);

cwist_error_t cwist_nats_connect(cwist_nats_t **nats, const char *url);
cwist_error_t cwist_nats_subscribe(cwist_nats_t *nats, const char *subject, cwist_nats_msg_cb cb,
                                   void *ctx);
cwist_error_t cwist_nats_publish_string(cwist_nats_t *nats, const char *subject, const char *data);
cwist_error_t cwist_nats_publish_bytes(cwist_nats_t *nc, const char *subject, const void *data,
                                       size_t len);
cwist_error_t cwist_nats_flush(cwist_nats_t *nc, int timeout_ms);
cwist_error_t cwist_nats_unsubscribe(cwist_nats_t *nc);
void cwist_nats_dispatch(cwist_nats_t *nats);
void cwist_nats_destroy(cwist_nats_t *nats);
natsConnection *cwist_nats_native(cwist_nats_t *nats);
```
각 `cwist_nats_t` 핸들은 하나의 활성 구독만 지원하며 두 번째 `cwist_nats_subscribe()` 호출은 기존 구독을 유지한 채 오류를 반환합니다. `cwist_nats_publish_bytes()`는 메시지마다 블로킹 플러시 RTT를 발생시키지 않고 바이너리 페이로드를 발행하며, 배치 전달 확인이 필요할 때 `cwist_nats_flush()`를 호출합니다(`timeout_ms == 0`은 라이브러리 기본 플러시 타임아웃, 음수는 `CWIST_ERROR_INVALID_PARAM`). `cwist_nats_unsubscribe()`는 진행 중인 메시지 콜백이 끝날 때까지 기다린 뒤 활성 구독을 해지하고 파괴합니다(활성 구독이 없으면 `0`을 반환하는 no-op, 메시지 콜백 내부에서는 호출 금지). `cwist_nats_destroy()`는 진행 중인 메시지 콜백이 끝날 때까지 대기하므로 콜백 내부에서 호출하지 마세요. `cwist_nats_native()`는 소유권 이전 없이 하부 `cnats` `natsConnection *` 포인터를 빌려 옵니다.

## WebRTC DataChannel 서버

*헤더:* `<cwist/net/webrtc.h>`

ICE-lite, BoringSSL DTLS, `usrsctp`를 결합한 DataChannel 전용 WebRTC 서버(RFC 8831/8832)입니다. 모든 콜백은 컨텍스트의 리액터 스레드에서 실행되며 `cwist_webrtc_handle_offer()`, `cwist_webrtc_conn_send()`, `cwist_webrtc_conn_close()`, `cwist_webrtc_ctx_free()`는 어느 스레드에서나 안전하게 호출할 수 있습니다. 컨텍스트는 생성한 프로세스에 속하며 `fork()` 이후 자식 프로세스에서 공유할 수 없습니다.

### 타입 및 콜백
```c
typedef struct cwist_webrtc_ctx cwist_webrtc_ctx;
typedef struct cwist_webrtc_conn cwist_webrtc_conn;

typedef enum {
    CWIST_WEBRTC_DATA_BINARY = 0,
    CWIST_WEBRTC_DATA_STRING = 1
} cwist_webrtc_data_type;

typedef void (*cwist_webrtc_message_cb)(cwist_webrtc_conn *conn, uint16_t channel_id,
                                        const uint8_t *data, size_t len,
                                        cwist_webrtc_data_type type, void *user);
typedef void (*cwist_webrtc_channel_cb)(cwist_webrtc_conn *conn, uint16_t channel_id,
                                        const char *label, void *user);
typedef void (*cwist_webrtc_close_cb)(cwist_webrtc_conn *conn, void *user);
```

### 컨텍스트 및 연결 함수
```c
cwist_webrtc_ctx *cwist_webrtc_ctx_new(uint16_t port);
cwist_webrtc_ctx *cwist_webrtc_ctx_new_on(cwist_reactor_t *reactor, uint16_t port);
uint16_t cwist_webrtc_ctx_port(const cwist_webrtc_ctx *ctx);
void cwist_webrtc_ctx_set_message_handler(cwist_webrtc_ctx *ctx, cwist_webrtc_message_cb cb,
                                          void *user);
void cwist_webrtc_ctx_set_channel_handler(cwist_webrtc_ctx *ctx, cwist_webrtc_channel_cb cb,
                                          void *user);
void cwist_webrtc_ctx_set_close_handler(cwist_webrtc_ctx *ctx, cwist_webrtc_close_cb cb,
                                        void *user);
int cwist_webrtc_handle_offer(cwist_webrtc_ctx *ctx, const char *offer, char *answer_out,
                              size_t out_len);
int cwist_webrtc_ctx_connection_count(const cwist_webrtc_ctx *ctx);
int cwist_webrtc_conn_send(cwist_webrtc_conn *conn, uint16_t channel_id, const uint8_t *data,
                           size_t len, cwist_webrtc_data_type type);
size_t cwist_webrtc_conn_buffered_amount(const cwist_webrtc_conn *conn);
const char *cwist_webrtc_ctx_fingerprint(const cwist_webrtc_ctx *ctx);
void cwist_webrtc_conn_retain(cwist_webrtc_conn *conn);
void cwist_webrtc_conn_release(cwist_webrtc_conn *conn);
void cwist_webrtc_conn_close(cwist_webrtc_conn *conn);
void cwist_webrtc_ctx_free(cwist_webrtc_ctx *ctx);
```
`cwist_webrtc_ctx_new()`는 전용 리액터와 스레드를 생성하며(`port = 0`은 임시 UDP 포트 선택), `cwist_webrtc_ctx_new_on()`은 기존 리액터에 연결합니다. `cwist_webrtc_handle_offer()`는 ICE-lite `setup:passive` SDP 응답을 생성합니다(성공 `0`, 오류 `-1`, 피어 미접속 시 30초 후 정리). `cwist_webrtc_conn_send()`는 메시지당 최대 262144바이트(대기열 상한 4 MiB)를 송신 또는 대기열에 추가합니다. 콜백 외부에서 `cwist_webrtc_conn *`를 보관할 때는 `cwist_webrtc_conn_retain()`과 `cwist_webrtc_conn_release()`를 사용하세요.

## 리버스 프록시

*헤더:* `<cwist/net/proxy/proxy.h>`

HTTP/1.1, HTTP/2, HTTP/3 프런트 요청을 HTTP/1.1 업스트림으로 전달하며 원시 TCP 및 UDP 전송 포워딩도 지원합니다. 요청 파싱 후 재직렬화, hop-by-hop 및 클라이언트 제공 `X-Forwarded-*`/`X-Real-IP`/`Forwarded` 헤더 제거, 점 세그먼트 및 잘못된 퍼센트 이스케이프 `400` 거부, 업스트림 리다이렉트 미추적, 업스트림 TLS 인증서 검증을 기본 보안 정책으로 강제합니다.

### 전역 설정
```c
typedef struct cwist_proxy_config {
    bool h2_enabled;
    bool h3_enabled;
    bool http_auto_promote;
    const char *cert_path;
    const char *key_path;
    bool preserve_host;
    int connect_timeout_ms;
    int timeout_ms;
    size_t max_response_bytes;
    size_t workers;
    bool tls_auto_promote;
    const char *upstream_ca_path;
} cwist_proxy_config;

extern cwist_proxy_config cwist_proxy;
```
`cwist_proxy_listen()` 호출 전에 `cwist_proxy` 필드를 설정합니다. 기본값은 `connect_timeout_ms = 5000`, `timeout_ms = 30000`, `max_response_bytes = 64 MiB`, `workers = 8`입니다. `tls_auto_promote`가 `true`이면 프런트 리스너와 `https://` 업스트림 모두 하이브리드 양자내성 키 교환(`X25519MLKEM768`, TLS 1.3)을 요구하며 협상 실패 시 `502`를 반환합니다.

### 규칙 등록 및 생명주기
```c
cwist_error_t cwist_proxy_route(const char *origin, const char *origin_route, const char *target,
                                const char *target_route);
cwist_error_t cwist_proxy_port_forward(unsigned short origin_port, unsigned short target_port);
cwist_error_t cwist_proxy_tcp_forward(unsigned short origin_port, const char *target_host,
                                      unsigned short target_port);
cwist_error_t cwist_proxy_udp_forward(unsigned short origin_port, const char *target_host,
                                      unsigned short target_port);
int cwist_proxy_listen(void);
void cwist_proxy_reset(void);
```
`cwist_proxy_route()`는 정확한 `Host`(불일치 시 `421 Misdirected Request`)와 최장 경로 접두사(일치 없음 시 `404`)로 매칭합니다. `cwist_proxy_port_forward()`는 `origin_port`의 모든 `Host`를 `127.0.0.1:target_port`로 전달합니다. `cwist_proxy_tcp_forward()`와 `cwist_proxy_udp_forward()`는 Redis, NATS, DNS 같은 원시 TCP/UDP 트래픽을 중계합니다. `cwist_proxy_listen()`은 정상 종료까지 블로킹하며(`0` 반환, 등록 규칙 없음 또는 바인드 실패 시 `-1`), `cwist_proxy_reset()`은 비서빙 상태에서 모든 규칙과 설정을 초기화합니다.

## 예제

```c
#include <cwist/net/redis/cwist_redis.h>
#include <stdio.h>

int main(void) {
    cwist_redis_pool_t *pool = cwist_redis_pool_create("127.0.0.1", 6379, 4);
    if (!pool) return 1;

    const void *argv[] = { "PING" };
    const size_t lens[] = { 4 };
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err = cwist_redis_pool_command_argv_reply_timeout(
        pool, 1, argv, lens, 1000, &reply);
    if (err.error.err_i16 == 0 && reply) {
        printf("Redis reply (%c): %s\n", reply->type, reply->str ? reply->str : "");
    }
    cwist_redis_reply_free(reply);
    cwist_redis_pool_destroy(pool);
    return 0;
}
```
