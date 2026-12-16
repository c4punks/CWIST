# HTTPS API

*헤더:* `<cwist/net/http/https.h>`

BoringSSL을 사용하는 보안 전송 계층이며, 포스트 양자 암호(PQC)를 선택적으로 지원합니다.

### `cwist_https_init_context`
```c
cwist_error_t cwist_https_init_context(cwist_https_context **ctx, const char *cert_path, const char *key_path);
```
TLS 컨텍스트를 초기화하고 인증서를 불러옵니다.
컨텍스트는 TLS 1.3 이상을 강제하고 TLS 수준의 압축을 끕니다.
`cwist_app_use_pqc_layer()`로 PQC 계층을 켜면 컨텍스트는 키 교환도 하이브리드 그룹 `X25519MLKEM768:X25519:P-256`으로 제한합니다. 이 그룹은 NIST 표준 ML-KEM-768(Kyber)과 고전적인 X25519 ECDH를 결합해 양자 내성을 갖춘 전송을 제공합니다.

### `cwist_https_init_context_with_options`
```c
cwist_error_t cwist_https_init_context_with_options(cwist_https_context **ctx,
                                                    const char *cert_path,
                                                    const char *key_path,
                                                    const cwist_https_options *options);
```
전송 옵션을 명시적으로 지정해 TLS 컨텍스트를 만듭니다.
`options->enable_http2`가 참이면 CWIST는 ALPN 협상, 더 엄격한 암호 스위트 우선순위 같은 HTTP/2용 TLS 기본값을 기존 HTTPS 설정에 합칩니다.

### `cwist_https_accept`
```c
cwist_error_t cwist_https_accept(cwist_https_context *ctx, int client_fd, cwist_https_connection **conn);
```
accept한 TCP 소켓에서 SSL 핸드셰이크를 수행합니다.

### `cwist_https_send_response`
```c
cwist_error_t cwist_https_send_response(cwist_https_connection *conn, cwist_http_response *res);
```
응답을 직렬화하고 암호화해 클라이언트로 보냅니다.

### `cwist_https_connection_uses_http2`
```c
bool cwist_https_connection_uses_http2(const cwist_https_connection *conn);
```
TLS 연결에서 ALPN이 `h2`를 협상했는지 반환합니다.

### `cwist_http2_serve_connection`
```c
cwist_error_t cwist_http2_serve_connection(cwist_https_connection *conn,
                                           void *user_ctx,
                                           cwist_http2_request_handler_func handler);
```
HTTP/2 클라이언트 preface와 프레임 스트림을 읽어 요청 헤더와 본문을 디코딩하고, 앱 핸들러를 호출한 뒤, 응답을 HTTP/2 `HEADERS`와 `DATA` 프레임으로 내보냅니다.

핸들러는 이 함수를 호출한 스레드가 아니라 HTTP/2 핸들러 풀의 스레드에서 호출됩니다. 그래서 느린 핸들러가 같은 연결의 다른 스트림이나 PING, WINDOW_UPDATE를 막지 못합니다. 프레임은 호출한 스레드만 씁니다. 핸들러의 응답과 핸들러가 `cwist_http2_push_resource()`로 요청한 서버 푸시는 그 스레드로 넘겨집니다. 따라서 `cwist_http2_push_resource()`는 인자로 받은 요청의 핸들러 안에서만 동작하며, `PUSH_PROMISE`를 보낼 때까지 기다렸다가 그 결과를 반환합니다. 한 연결의 핸들러 여러 개가 동시에 실행될 수 있습니다(`CWIST_HTTP2_CONN_HANDLERS`, [런타임 설정](../runtime-config.md) 참고). 핸들러가 하나라도 실행 중이면 연결을 해제하지 않습니다.

## 애플리케이션에서 HTTP/3 사용하기

### `cwist_app_http3_context`
```c
struct cwist_http3_context *cwist_app_http3_context(cwist_app *app);
```
앱의 HTTP/3 서버 컨텍스트를 반환합니다. 데이터그램, 서버 푸시, 0-RTT처럼 앱에 래퍼가 없는 `cwist/net/http/http3.h` 설정을 적용할 때 씁니다. 앱에서 HTTP/3를 켜지 않았거나, 컨텍스트를 만들지 못했거나, HTTP/3가 빠진 빌드(`CWIST_HTTP3=0`)이면 NULL입니다.

- 컨텍스트는 빌려 쓰는 것입니다. HTTP/3를 켜는 호출(`cwist_app_use_http3()` 또는 `cwist_app_use_https3()`)이 끝난 시점부터 존재하며 `cwist_app_destroy()`가 파괴합니다. 그 뒤에 `cwist_app_use_http3()`, `cwist_app_use_https3()`, `cwist_app_use_https()`를 다시 호출하면 컨텍스트가 새것으로 바뀌므로, 포인터는 이 호출들을 모두 마친 뒤에 가져오세요. 이 포인터를 `cwist_http3_destroy_context()`나 `cwist_http3_server_loop()`에 넘기면 안 됩니다.
- 설정 함수(`cwist_http3_set_early_data()`, `cwist_http3_set_early_data_guard()`, `cwist_http3_set_push_enabled()`, `cwist_http3_set_datagram_enabled()`, `cwist_http3_set_datagram_callback()`, `cwist_http3_set_datagram_conn_callback()`, `cwist_webtransport_set_new_stream_handler()`)는 `cwist_app_listen()`을 호출하기 전에, 앱을 설정하는 스레드에서 호출하세요. 서버 루프는 이 필드들을 동기화 없이 읽습니다.
- 앱이 요청을 받는 동안에는 `cwist_http3_reload_context()`를 어느 스레드에서든 호출할 수 있습니다. `cwist_app_listen()`이 반환한 뒤에는 `cwist_http3_last_close_error()`를 읽을 수 있습니다.
- `cwist_app_listen()`은 워커 프로세스를 fork하며, 워커마다 컨텍스트의 복사본으로 요청을 처리합니다. 멀티포트 리스너는 시작할 때 이 설정을 복사한 별도의 컨텍스트를 사용합니다.

```c
cwist_app_use_http3(app, true);
cwist_http3_set_datagram_enabled(cwist_app_http3_context(app), 1);
```

### `cwist_http3_request_conn`
```c
void *cwist_http3_request_conn(const cwist_http_request *req);
```
처리 중인 HTTP/3 요청의 QUIC 연결을 `cwist_http3_send_datagram()`이 받는 핸들 형태로 반환합니다. 라우트 핸들러는 이 핸들로 요청을 보낸 클라이언트에게 데이터그램을 보낼 수 있습니다. `cwist_http_request`에는 이 연결에 닿을 수 있는 다른 경로가 없습니다.

요청 핸들러 안에서, 핸들러를 실행하는 스레드에서, 핸들러가 받은 요청을 넘겨 호출하세요. HTTP/3로 들어오지 않은 요청이나 핸들러 밖의 요청에는 NULL을 반환합니다. 지연 응답의 완료 콜백이 후자에 해당합니다. 핸들은 연결을 가리키므로 보관해 두었다가 어느 스레드에서든 쓸 수 있지만, `cwist_http3_send_datagram()`에만 넘겨야 합니다. 이 함수는 이미 닫힌 연결을 거부합니다. 데이터그램은 연결 단위로 전송되며, 원시 DATAGRAM 프레임으로 나가거나 상대방이 연 데이터그램 채널로 나갑니다. 요청 자신의 스트림에 묶인 HTTP Datagram은 아닙니다.

```c
static void notify(cwist_http_request *req, cwist_http_response *res) {
    void *conn = cwist_http3_request_conn(req);
    if (conn) cwist_http3_send_datagram(conn, "pong", 4);
    cwist_sstring_assign(res->body, "ok");
}
```
