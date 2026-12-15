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
