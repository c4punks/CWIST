# HTTP/3 서버, HTTP/3 클라이언트 및 HTTP 클라이언트 API

*헤더:* `<cwist/net/http/http3_client.h>`, `<cwist/net/http/http3.h>`, `<cwist/net/http/http_client.h>`

`lsquic`/BoringSSL 기반의 HTTP/3 서버 및 클라이언트(0-RTT 얼리 데이터, QUIC 데이터그램, WebTransport 포함)와 `libcurl` 기반의 동기식 HTTP/1.1 및 HTTP/2 클라이언트 API입니다.

## HTTP/3 클라이언트

*헤더:* `<cwist/net/http/http3_client.h>`

### 타입
```c
typedef struct cwist_http3_client cwist_http3_client;
typedef struct cwist_webtransport_client_session cwist_webtransport_client_session;

typedef struct cwist_http3_datagram_stats {
    uint64_t enqueued;
    uint64_t dequeued;
    uint64_t dropped_full;
    uint64_t dropped_alloc;
    size_t queue_depth;
} cwist_http3_datagram_stats;
```

### 생명주기 및 설정
```c
cwist_http3_client *cwist_http3_client_create(void);
void cwist_http3_client_destroy(cwist_http3_client *client);
int cwist_http3_client_set_server(cwist_http3_client *client, const char *host, uint16_t port);
int cwist_http3_client_set_ca_bundle(cwist_http3_client *client, const char *ca_path);
void cwist_http3_client_set_insecure(cwist_http3_client *client, int enabled);
void cwist_http3_client_set_timeout_ms(cwist_http3_client *client, int timeout_ms);
void cwist_http3_client_enable_0rtt(cwist_http3_client *client, int enabled);
void cwist_http3_client_enable_datagrams(cwist_http3_client *client, int enabled);
cwist_error_t cwist_http3_client_enable_datagrams_checked(cwist_http3_client *client, int enabled);
int cwist_http3_client_enable_datagram_channel(cwist_http3_client *client, int enabled);
cwist_error_t cwist_http3_client_enable_datagram_channel_checked(cwist_http3_client *client, int enabled);
void cwist_http3_client_set_max_retries(cwist_http3_client *client, int max_retries);
void cwist_http3_client_set_retry_delay_ms(cwist_http3_client *client, int delay_ms);
void cwist_http3_client_set_conn_timeout_ms(cwist_http3_client *client, int timeout_ms);
```
TLS 인증서 검증은 기본적으로 활성화되어 있습니다. `cwist_http3_client_set_ca_bundle(client, NULL)`은 시스템 기본 신뢰 저장소를 다시 불러오며, 자체 서명 개발 환경에서는 `cwist_http3_client_set_insecure(client, 1)`로 검증을 끌 수 있습니다. 기본값은 요청 타임아웃 `30000` ms, 연결 타임아웃 `5000` ms, 최대 재시도 `0`, 재시도 기본 지연 `1000` ms(매 재시도마다 2배 증가)입니다.

데이터그램 옵션은 첫 연결 전에 설정해야 합니다. `cwist_http3_client_enable_datagrams()`는 원시 RFC 9221 데이터그램을 활성화하고 WebTransport를 끕니다. `cwist_http3_client_enable_datagram_channel()`은 피어가 HTTP 데이터그램(RFC 9297)을 활성화한 경우 `:protocol`이 `CWIST_HTTP3_DATAGRAM_PROTOCOL`인 확장 CONNECT 스트림을 열어 하나의 연결에서 원시 데이터그램과 WebTransport를 함께 사용할 수 있게 합니다. `_checked` 변형은 `cwist_error_t`(`EINVAL`, `EBUSY`, `ENOMEM`, `ENOSYS`)를 반환합니다.

### 요청 실행 및 데이터그램
```c
cwist_error_t cwist_http3_client_request(cwist_http3_client *client, const char *path,
                                         cwist_http_method_t method,
                                         cwist_http_header_node *headers, const char *body,
                                         size_t body_len, cwist_http_response **out_response);
int cwist_http3_client_send_datagram(cwist_http3_client *client, const void *data, size_t len);
ssize_t cwist_http3_client_recv_datagram(cwist_http3_client *client, void *buf, size_t len);
void cwist_http3_client_get_datagram_stats(cwist_http3_client *client, cwist_http3_datagram_stats *stats);
```
`cwist_http3_client_request()`는 필요 시 QUIC 연결을 수립하고 응답 완료 또는 타임아웃까지 대기합니다(성공 시 `err_i16 == 0`). `cwist_http3_client_send_datagram()`은 이미 수립된 연결에 데이터그램 1개를 대기열에 넣습니다(피어 한도 초과 또는 이전 데이터그램 대기 중이면 실패). `cwist_http3_client_recv_datagram()`은 논블로킹이며 비어 있으면 `-1`(`errno == EAGAIN`), 버퍼가 작으면 데이터그램을 유지한 채 `-1`(`errno == EMSGSIZE`)을 반환합니다. 클라이언트에 백그라운드 스레드가 없으므로 요청 사이에 데이터그램을 송수신하려면 `cwist_webtransport_client_poll()`을 호출해 QUIC 엔진을 진행해야 합니다.

### WebTransport 클라이언트
```c
cwist_error_t
cwist_http3_client_webtransport_connect(cwist_http3_client *client, const char *path,
                                        const char *origin,
                                        cwist_webtransport_client_session **out_session);
int cwist_webtransport_client_poll(cwist_http3_client *client, int timeout_ms);
int cwist_webtransport_client_is_open(const cwist_webtransport_client_session *session);
void *cwist_webtransport_client_open_bidi(cwist_webtransport_client_session *session);
void *cwist_webtransport_client_open_uni(cwist_webtransport_client_session *session);
ssize_t cwist_webtransport_client_stream_read(void *stream, void *buf, size_t len);
ssize_t cwist_webtransport_client_stream_write(void *stream, const void *buf, size_t len);
int cwist_webtransport_client_stream_flush(void *stream);
int cwist_webtransport_client_stream_close(void *stream);
ssize_t cwist_webtransport_client_send_datagram(cwist_webtransport_client_session *session,
                                                const void *data, size_t len);
int cwist_webtransport_client_close(cwist_webtransport_client_session *session, uint64_t code,
                                    const char *reason);
```
`cwist_http3_client_webtransport_connect()`는 `client`가 소유하는 HTTP/3 확장 CONNECT WebTransport 세션을 엽니다. `cwist_webtransport_client_poll()`은 최대 `timeout_ms`(최소 `1` ms) 동안 UDP/QUIC 상태 머신을 진행하며 1회 실행 후 `0`, 활성 연결이 없으면 `-1`을 반환합니다.

## HTTP/3 서버

*헤더:* `<cwist/net/http/http3.h>`

### 상수, 콜백 및 컨텍스트
```c
#define CWIST_HTTP3_DATAGRAM_PROTOCOL "cwist-datagram"

typedef struct cwist_http3_context cwist_http3_context;

typedef void (*cwist_http3_request_handler_func)(void *user_ctx, cwist_http_request *req,
                                                 cwist_http_response *res);
typedef void (*cwist_webtransport_handler_func)(cwist_http_request *req, cwist_http_response *res,
                                                void *stream);
```
`struct cwist_http3_context`는 BoringSSL `SSL_CTX`, UDP 디스크립터, `lsquic` 엔진 핸들, 요청/데이터그램/WebTransport 콜백, 타임아웃 설정, `running` 중지 플래그(다른 스레드에서는 `__atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE)`로 중지) 및 마지막 수신 `CONNECTION_CLOSE` 진단 정보를 보관합니다.

### 생명주기, 핫 리로드 및 이벤트 루프
```c
cwist_error_t cwist_http3_init_context(cwist_http3_context **ctx, const char *cert_path,
                                       const char *key_path);
cwist_error_t cwist_http3_init_context_ephemeral(cwist_http3_context **ctx);
void cwist_http3_destroy_context(cwist_http3_context *ctx);
cwist_error_t cwist_http3_reload_context(cwist_http3_context *ctx, const char *cert_path,
                                         const char *key_path);
cwist_error_t cwist_http3_server_loop(int udp_fd, cwist_http3_context *ctx,
                                      cwist_http3_request_handler_func handler, void *user_ctx);
```
`cwist_http3_init_context()`는 PEM 인증서 체인과 키를 로드하고, `cwist_http3_init_context_ephemeral()`은 임시 자체 서명 인증서를 생성합니다. `cwist_http3_reload_context()`는 새 `SSL_CTX`를 검증한 뒤 스레드 안전하게 교체하면서 공유 세션 티켓 키를 유지해 리로드 이후에도 QUIC 세션 재개와 0-RTT가 유지되도록 합니다(실패 시 기존 인증서 유지).

### 0-RTT, 푸시 및 스트림 우선순위
```c
void cwist_http3_set_early_data(cwist_http3_context *ctx, bool enabled);
void cwist_http3_set_early_data_guard(cwist_http3_context *ctx, int enabled);
void cwist_http3_set_push_enabled(cwist_http3_context *ctx, int enabled);
int cwist_http3_push_resource(cwist_http_request *req, const char *path, const char *content_type);
int cwist_http3_set_stream_priority(cwist_http_request *req, unsigned priority);
```
0-RTT 얼리 데이터는 재전송 공격 가능성 때문에 기본 비활성화되어 있습니다. 활성화 시 `cwist_http3_set_early_data_guard()`가 기본 켜지며, 연결당 최초 4개의 본문 없는 `GET`/`HEAD`/`OPTIONS` 요청만 허용하고 나머지는 `425 Too Early`로 응답합니다. `cwist_http3_push_resource()`는 활성 HTTP/3 요청 핸들러 스레드 안에서 호출해야 합니다. `cwist_http3_set_stream_priority()`는 RFC 9218 `PRIORITY_UPDATE` 위반을 막기 위해 폐기되어 항상 `-1`을 반환하므로 대신 `Priority` 응답 헤더를 설정하세요.

### 서버 데이터그램
```c
void cwist_http3_set_datagram_enabled(cwist_http3_context *ctx, int enabled);
void cwist_http3_set_datagram_callback(cwist_http3_context *ctx,
                                       void (*cb)(const void *data, size_t len, void *user_ctx),
                                       void *user_ctx);
void cwist_http3_set_datagram_conn_callback(cwist_http3_context *ctx,
                                            void (*cb)(void *conn, const void *data, size_t len,
                                                       void *user_ctx),
                                            void *user_ctx);
int cwist_http3_send_datagram(void *conn, const void *data, size_t len);
void *cwist_http3_request_conn(const cwist_http_request *req);
```
`cwist_http3_set_datagram_conn_callback()`은 원시 RFC 9221 및 `CWIST_HTTP3_DATAGRAM_PROTOCOL` 채널 데이터그램을 해당 QUIC `conn` 핸들과 함께 전달합니다. `cwist_http3_request_conn()`은 현재 스레드에서 처리 중인 HTTP/3 요청의 빌린 QUIC 연결 핸들을 반환합니다(핸들러 외부나 비-HTTP/3 요청에서는 `NULL`). `cwist_http3_send_datagram()`은 스레드 안전하며 연결당 대기열을 최대 1024개 또는 1 MiB로 제한하고 이미 닫힌 연결은 거부합니다.

### 서버 WebTransport
```c
void cwist_http3_set_webtransport_handler(cwist_http3_context *ctx,
                                          cwist_webtransport_handler_func handler);
ssize_t cwist_webtransport_read(void *stream, void *buf, size_t len);
ssize_t cwist_webtransport_write(void *stream, const void *data, size_t len);
int cwist_webtransport_flush(void *stream);
int cwist_webtransport_close_stream(void *stream);
void cwist_webtransport_set_new_stream_handler(cwist_http3_context *ctx,
                                               void (*handler)(void *stream, void *user_ctx),
                                               void *user_ctx);
int cwist_webtransport_open_bidi_stream(void *session);
int cwist_webtransport_open_uni_stream(void *session);
ssize_t cwist_webtransport_send_datagram(void *session, const void *data, size_t len);
size_t cwist_webtransport_max_datagram_size(void *session);
int cwist_webtransport_close_session(void *session, uint64_t code, const char *reason);
```
HTTP/3 확장 CONNECT `:protocol=webtransport` 세션, 논블로킹 양방향/단방향 스트림, 세션 단위 HTTP 데이터그램을 처리합니다.

### 진단 및 네트워크 복원력 타임아웃
```c
int cwist_http3_last_close_error(const cwist_http3_context *ctx, bool *app_error_out,
                                 uint64_t *code_out, char *reason_buf, size_t buf_len);
void cwist_http3_set_idle_timeout(cwist_http3_context *ctx, int ms);
void cwist_http3_set_handshake_timeout(cwist_http3_context *ctx, int ms);
void cwist_http3_set_ping_period(cwist_http3_context *ctx, int ms);
void cwist_http3_set_noprogress_timeout(cwist_http3_context *ctx, int ms);
```
`cwist_http3_last_close_error()`는 `cwist_http3_server_loop()` 종료 후 마지막으로 수신된 피어 `CONNECTION_CLOSE` 프레임 정보를 조회합니다(기록 있음 `0`, 없음 `-1`). 타임아웃 `0`은 `lsquic` 기본값(유휴 30초, 핸드셰이크 10초, 서버 핑 없음, 무진행 60초)을 사용하며, 유휴 타임아웃은 초 단위로 올림되고 최대 600초로 제한됩니다.

## 통합 HTTP/1.1 및 HTTP/2 클라이언트

*헤더:* `<cwist/net/http/http_client.h>`

연결 및 TLS 세션 재사용, HTTP/2 멀티플렉싱, 선택적 Alt-Svc HTTP/3 업그레이드를 지원하는 `libcurl` 기반 동기식 클라이언트이며 요청 간 쿠키 저장소는 유지하지 않습니다. 단일 핸들의 요청은 직렬화되므로 병렬 전송에는 스레드당 하나의 클라이언트를 생성하세요.

### 함수
```c
typedef struct cwist_http_client cwist_http_client;

cwist_http_client *cwist_http_client_create(void);
void cwist_http_client_destroy(cwist_http_client *client);
void cwist_http_client_set_follow_redirects(cwist_http_client *client, int follow);
void cwist_http_client_set_timeout_ms(cwist_http_client *client, int timeout_ms);
void cwist_http_client_set_connect_timeout_ms(cwist_http_client *client, long timeout_ms);
cwist_error_t cwist_http_client_set_proxy(cwist_http_client *client, const char *proxy_url);
cwist_error_t cwist_http_client_set_client_cert(cwist_http_client *client, const char *cert_path,
                                                const char *key_path);
int cwist_http_client_set_file_root(cwist_http_client *client, const char *root_dir);
void cwist_http_client_set_ca_bundle(cwist_http_client *client, const char *path);
void cwist_http_client_enable_altsvc(cwist_http_client *client, int enabled);
void cwist_http_client_set_altsvc_db(cwist_http_client *client, const char *path);
cwist_error_t cwist_http_client_request(cwist_http_client *client, const char *url,
                                        cwist_http_method_t method, cwist_http_header_node *headers,
                                        const char *body, size_t body_len,
                                        cwist_http_response **out_response);
```
리다이렉트 추적은 기본 활성화(`1`)이지만 사용자 지정 헤더가 포함된 요청에서는 다른 출처로 자격 증명이 전달되지 않도록 리다이렉트를 따라가지 않습니다. `cwist_http_client_set_connect_timeout_ms()`는 TCP/TLS 연결 타임아웃을 밀리초 단위로 설정합니다(`0`은 `libcurl` 기본값, 음수는 무시). `cwist_http_client_set_proxy()`는 아웃바운드 HTTP/HTTPS/SOCKS 프록시 URL을 설정하며 `NULL`을 넘기면 해제합니다(빈 문자열이나 제어 문자는 거부하며 성공 시 `err_i16 == 0`, 실패 시 `-1` 반환). `cwist_http_client_set_client_cert()`는 mTLS용 클라이언트 PEM 인증서와 선택적 개인 키 경로를 설정합니다(둘 다 `NULL`이면 해제, PEM 파일에 인증서와 키가 함께 있으면 `cert_path`만 지정 가능, `cert_path` 없이 `key_path`만 지정하면 거부, 성공 시 `err_i16 == 0`, 실패 시 `-1` 반환). `file://` URL은 `cwist_http_client_set_file_root()`로 정규화된 루트 디렉터리를 지정하지 않으면 거부됩니다. 호출자는 `*out_response`를 `cwist_http_response_destroy()`로 해제해야 합니다.

## 예제

```c
#include <cwist/net/http/http3_client.h>
#include <stdio.h>

int main(void) {
    cwist_http3_client *client = cwist_http3_client_create();
    if (!client) return 1;

    cwist_http3_client_set_server(client, "127.0.0.1", 8443);
    cwist_http3_client_set_insecure(client, 1);
    cwist_http3_client_set_timeout_ms(client, 5000);

    cwist_http_response *res = NULL;
    cwist_error_t err = cwist_http3_client_request(
        client, "/health", CWIST_HTTP_GET, NULL, NULL, 0, &res);
    if (err.error.err_i16 == 0 && res) {
        printf("HTTP/3 status: %d\n", (int)res->status_code);
        cwist_http_response_destroy(res);
    }

    cwist_http3_client_destroy(client);
    return 0;
}
```
