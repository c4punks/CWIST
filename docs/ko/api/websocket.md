# WebSocket API

WebSocket 모듈을 쓰면 일반 HTTP 연결을 지속되는 WebSocket 연결로 업그레이드할 수 있습니다.

## 함수

### `cwist_websocket_upgrade`
들어온 HTTP 요청을 WebSocket 연결로 업그레이드합니다.
```c
cwist_websocket *cwist_websocket_upgrade(cwist_http_request *req, int client_fd);
```
- 성공하면 `cwist_websocket` 컨텍스트를, 실패하면 `NULL`을 반환합니다.
- 핸드셰이크를 자동으로 처리하고 `101 Switching Protocols` 응답을 보냅니다.
- 아래의 기본 Origin 정책을 적용하며, 거부한 요청에는 403을 보냅니다.
- **소유권:** 반환한 포인터는 호출자가 소유하며 `cwist_websocket_destroy`로 해제해야 합니다.

### `cwist_websocket_upgrade_ex`
```c
cwist_websocket *cwist_websocket_upgrade_ex(cwist_http_request *req, int client_fd,
                                            const char *const *allowed_origins,
                                            size_t origin_count);
```
업그레이드할 때 Origin 허용 목록을 적용합니다. 항목은 정확한 출처, `"same-origin"`, `"*"` 중
하나입니다. `"*"`는 모든 출처를 받고 Origin이 없는 요청도 받습니다. 목록이 있으면 일치하지 않는
Origin은 403으로 거부합니다. Origin이 없는 요청도 목록에 `"*"`가 없으면 403으로 거부합니다.
`allowed_origins`에 `NULL`을 넘기면 아래의 기본 정책을 적용합니다. 지원하지 않는 WebSocket 버전은
모든 업그레이드에서 426과 `Sec-WebSocket-Version: 13`으로 거부합니다. `Upgrade`와 `Connection`은
쉼표로 구분한 토큰 목록을 대소문자 구분 없이 받습니다.

응답을 직접 구성할 때는 `cwist_websocket_upgrade_response_ex()`로 같은 검사를 적용할 수
있습니다.

### Origin 정책

브라우저는 WebSocket 핸드셰이크마다 `Origin` 헤더에 페이지의 출처(origin)를 넣어 보내고(RFC 6455
4.1절) 사이트의 쿠키를 붙입니다. 따라서 검사하지 않으면 다른 사이트의 페이지가 사용자의 세션으로
WebSocket을 열 수 있습니다. 이것이 교차 사이트 WebSocket 하이재킹입니다(RFC 6455 10.2절). 자체
목록이 없는 업그레이드는 모두 아래 순서로 검사합니다. `cwist_websocket_upgrade()`,
`cwist_websocket_upgrade_response()`, `NULL`을 넘긴 `_ex()`, graphql-ws,
`cwist_app_ws_allow_origins()`를 호출하지 않은 앱 라우트가 여기에 해당합니다.

1. `CWIST_WS_ALLOWED_ORIGINS`가 설정되어 있으면 그 목록을 적용합니다. 항목 형식은 같으며 쉼표로
   구분합니다. `*`는 모든 출처를 받습니다.
2. 설정되어 있지 않으면 `Origin`이 있는 핸드셰이크는 same-origin이어야 합니다(RFC 6454 5절).
   Origin의 스킴은 요청의 스킴과 같아야 합니다. 요청의 스킴은 TLS 연결이면 `https`, 아니면
   `http`입니다. 호스트와 포트는 요청의 `Host`와 같아야 하며, 어느 쪽이든 포트를 생략하면 스킴의
   기본 포트로 봅니다. 기본 포트는 `http`가 80, `https`가 443입니다. 그 밖의 출처와
   `Origin: null`은 403을 받습니다.
3. `Origin`이 없는 핸드셰이크는 받습니다.

`Origin`이 없는 요청을 받는 이유는 `Origin`이 브라우저의 보호 장치이기 때문입니다. 브라우저는
WebSocket 핸드셰이크에 항상 `Origin`을 보내고 페이지는 이를 지울 수 없으므로, 위의 공격에는 항상
다른 사이트의 `Origin`이 실려 오고 서버는 이를 거부합니다. `Origin`을 보내지 않는 클라이언트는
브라우저가 아닙니다. CLI 도구나 서버 간 클라이언트가 그런 예입니다. 이런 클라이언트는 페이지를
대신해 쿠키를 붙이지 않으며, 거부해 봐야 브라우저 공격은 막지 못하고 해당 클라이언트만 동작하지
않게 됩니다. 이런 클라이언트는 미들웨어(`cwist_app_use()`)로 인증하세요. 미들웨어는 업그레이드
요청에서 실행됩니다.

TLS를 종료하는 프록시 뒤에서는 서버가 평문 요청을 받지만 브라우저의 출처는 `https://`이므로, 기본
정책은 그런 페이지를 거부합니다. CWIST에는 신뢰할 프록시를 지정하는 설정이 없고,
`X-Forwarded-Proto`나 `Forwarded`에서 스킴을 가져오지도 않습니다. 이 헤더들은 어떤 클라이언트든
보낼 수 있기 때문입니다. 이렇게 배포할 때는 `cwist_app_ws_allow_origins()`나
`CWIST_WS_ALLOWED_ORIGINS`에 출처를 명시해야 합니다. 예를 들면 `https://app.example.com`입니다.

목록 항목 `"same-origin"`도 스킴을 포함해 같은 방식으로 검사합니다.

이전처럼 모든 출처를 받으려면 `CWIST_WS_ALLOWED_ORIGINS="*"`를 설정하거나 라우트에 `{"*"}` 목록을
지정하세요.

### `cwist_websocket_request`
```c
const cwist_http_request *cwist_websocket_request(const cwist_websocket *ws);
```
연결을 만든 업그레이드 요청을 반환합니다. 핸들러는 이 요청에서 경로, 쿼리, 헤더를 읽을 수 있습니다.
토큰이나 쿠키를 읽는 경우가 그 예입니다. 이 요청은 업그레이드 시점에 만든 복사본이며 연결을 해제할
때까지 유효합니다. `cwist_app_ws` 핸들러에서는 핸들러가 반환할 때까지 유효합니다. 본문과 소켓은
없으며 `client_fd`는 -1입니다. 수정하거나 해제하지 마세요.

```c
void chat_handler(cwist_websocket *ws) {
    const cwist_http_request *req = cwist_websocket_request(ws);
    const char *token = cwist_http_header_get(req->headers, "Authorization");
    /* ... */
}
```

비동기 연결에서는 `cwist_websocket_async_request(ws)`가 같은 역할을 합니다. 반환한 요청은
`on_open`부터 `on_close`가 반환할 때까지 리액터 스레드에서 유효합니다.

### `cwist_websocket_receive`
WebSocket 프레임 하나를 받습니다.
```c
cwist_ws_frame *cwist_websocket_receive(cwist_websocket *ws);
```
- 프레임이 도착할 때까지 블로킹합니다.
- 연결이 닫혔거나 에러가 나면 `NULL`을 반환합니다.
- **소유권:** 반환한 프레임은 `cwist_websocket_frame_destroy`로 해제해야 합니다.

### `cwist_websocket_send`
데이터를 WebSocket 프레임으로 보냅니다.
```c
int cwist_websocket_send(cwist_websocket *ws, cwist_ws_opcode_t opcode, const uint8_t *data, size_t len);
```

## Opcode 종류
- `CWIST_WS_FRAME_TEXT`: 텍스트 데이터(UTF-8)
- `CWIST_WS_FRAME_BINARY`: 바이너리 데이터
- `CWIST_WS_FRAME_CLOSE`: 연결 종료
- `CWIST_WS_FRAME_PING` / `CWIST_WS_FRAME_PONG`: 하트비트

## `cwist_app`과의 연동
WebSocket 라우트는 `cwist_app_ws`로 등록합니다.

```c
void my_ws_handler(cwist_websocket *ws) {
    // 처리 로직
}

cwist_app_ws(app, "/chat", my_ws_handler);
```

프레임워크가 업그레이드를 처리하고 연결마다 핸들러를 한 번 호출하며, 핸들러가
반환하면 `ws`를 닫고 해제합니다. 핸들러 안에서 `cwist_websocket_close()`나
`cwist_websocket_destroy()`를 호출하지 마세요. 프레임워크가 한 번 더 해제하게 됩니다.

핸들러는 두 서버 모드 모두에서 전용 스레드에서 실행되므로 `cwist_websocket_receive()`에서
블로킹해도 됩니다. 연결 하나는 한 번에 한 스레드에서만 사용하세요.

HTTPS를 서빙하는 앱(`cwist_app_use_https()`)에서는 WebSocket 라우트도 같은 API를 통해
TLS(`wss://`)로 서빙합니다. `cwist_app_ws`와 `cwist_app_ws_async` 모두 해당합니다.

## 비동기 (C1M) WebSocket API

*헤더:* `<cwist/net/websocket/websocket_async.h>`

C1M 모드(`CWIST_C1M_MODE=1`)에서는 리액터가 소켓을 감시하다가 `cwist_websocket_receive`에서
블로킹하는 대신 완성된 메시지를 콜백으로 전달합니다. 이 경로의 라우트는 `cwist_app_ws_async`로
등록합니다.

### `cwist_app_ws_async`
```c
void cwist_app_ws_async(cwist_app *app, const char *path,
                        cwist_ws_on_message_t on_message, void *user_data);
```
리액터가 구동하는 WebSocket 라우트를 등록합니다. 완성된 메시지마다 리액터 스레드에서
`on_message(ws, frame, user_data)`를 호출합니다. `user_data`는 그대로 전달하는 불투명
포인터이며, 핸들러별 상태(브로드캐스트 목록, 방 컨텍스트 등)를 담는 데 씁니다.

### `cwist_app_ws_async_ex`
```c
typedef void (*cwist_ws_on_open_t)(cwist_websocket_async *ws, void *user_data);
typedef void (*cwist_ws_on_close_t)(cwist_websocket_async *ws, void *user_data);

cwist_error_t cwist_app_ws_async_ex(cwist_app *app, const char *path,
                                    cwist_ws_on_open_t on_open,
                                    cwist_ws_on_message_t on_message,
                                    cwist_ws_on_close_t on_close, void *user_data,
                                    cwist_handler_ctx_destroy_func destroy);
```
`cwist_app_ws_async()`에 연결 열림과 닫힘 알림, 그리고 앱이 소유하는 컨텍스트를 더한 함수입니다.
`on_open`과 `on_close`는 NULL이어도 됩니다. 콜백은 연결마다 그 연결을 맡은 리액터 스레드에서
실행됩니다. `on_open`이 한 번, `on_message`가 완성된 메시지마다 한 번, `on_close`가 한 번
호출됩니다. `on_open` 안에서 이미 그 연결로 메시지를 보낼 수 있고
`cwist_websocket_async_request()`도 읽을 수 있습니다.

- `on_close`는 `on_open`이 실행된 연결마다 정확히 한 번 실행됩니다. `on_open`이 NULL이면
  `on_open`이 실행되었을 연결이 기준입니다. 종료 핸드셰이크, 프로토콜 오류, 상대방의 연결 끊김,
  유휴 타임아웃 뒤에 모두 호출됩니다. 그 연결의 마지막 콜백이며, 반환한 뒤에는 `ws`를 쓸 수
  없습니다.
- 업그레이드가 거부된 요청(403, 426, 미들웨어의 응답)은 연결이 아니므로 두 훅 모두 실행되지
  않습니다.
- 서버가 멈출 때까지 열려 있던 연결은 정리되지 않으며 `on_close`도 실행되지 않습니다. 이 점이
  문제가 된다면 연결을 먼저 닫으세요.
- `destroy`가 NULL이 아니면 `destroy(user_data)`가 정확히 한 번 호출됩니다. 호출 시점은 앱이
  파괴될 때, 같은 경로를 GET 라우트나 WebSocket 라우트로 다시 등록할 때, 그리고 호출이 실패한
  경우에는 반환하기 전입니다. 단, 새 등록이 NULL이 아닌 같은 포인터를 넘기면 호출되지 않습니다.
  멀티포트 서브 앱은 컨텍스트를 소유하지 않고 공유합니다.
- 열려 있는 연결이 `user_data`를 살려 두지는 않습니다. 라우트를 교체하거나 앱을 파괴하는 일은
  연결이 모두 닫히고 서버가 멈춘 뒤에 하세요.
- 연결은 서로 다른 리액터 스레드에 있으므로 `user_data`는 여러 스레드에서 동시에 사용됩니다.

성공하면 INT16 `0`을 반환합니다. `app`, `path`, `on_message` 중 하나가 NULL이거나, 라우트를
할당하지 못했거나, WebSocket 지원이 빠진 빌드(`CWIST_WS=0`)이면 컨텍스트를 해제한 뒤 INT16
`-1`을 반환합니다.


### `cwist_ws_on_message_t`
```c
typedef void (*cwist_ws_on_message_t)(cwist_websocket_async *ws,
                                      cwist_ws_frame *frame,
                                      void *user_data);
```
완성된 메시지마다 한 번 호출되는 콜백입니다. 콜백은 **반드시** `cwist_websocket_frame_destroy()`로
`frame`을 해제해야 합니다. 이 콜백 안에서 `cwist_websocket_async_send()`와
`cwist_websocket_async_close()`를 호출해도 안전합니다.

### `cwist_websocket_async_send`
```c
int cwist_websocket_async_send(cwist_websocket_async *ws,
                               cwist_ws_opcode_t opcode,
                               const uint8_t *data, size_t len);
```
FIN으로 끝나는 프레임 하나를 블로킹 없이 보냅니다. `EAGAIN`이나 부분 쓰기가 발생하면 나머지를
리액터의 일회성 쓰기 슬롯에 파킹해 두었다가 소켓에 쓸 수 있게 되면 드레인합니다. 성공하면 `0`,
실패하면 `-1`을 반환합니다.

### `cwist_websocket_async_close`
```c
void cwist_websocket_async_close(cwist_websocket_async *ws);
```
블로킹 없이 종료 핸드셰이크를 시작합니다. CLOSE 프레임을 큐에 넣고 연결 정리를 예약합니다.
`on_message` 콜백 안에서 호출해도 안전하며, `NULL`은 무시합니다. 리액터 타이머나 post된 작업처럼
콜백 밖의 리액터 스레드에서 호출하면, 유휴 스윕의 실행 여부(`CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC=0`)와
관계없이 CLOSE 프레임을 쓰는 즉시 연결이 끝납니다.

`CWIST_WS_PING_INTERVAL_SEC`(기본값 60) 동안 아무것도 받지 못한 비동기 연결에는 keepalive Ping을
보냅니다. 상대방의 Pong은 `CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC`의 활동으로 집계하며 `on_message`에는
전달하지 않습니다.

## GraphQL 구독 (graphql-ws)

> v3.8부터 지원합니다. 이 기능은 옵트인 전용이며, 사용하지 않으면 기존 동작을
> 바꾸지 않습니다.

`cwist/graphql_ws.h`는 논블로킹 WebSocket 전송 위에 `graphql-transport-ws` 서브프로토콜을
구현합니다. HTTP 업그레이드 단계에서 이 서브프로토콜을 요구하고 선택하려면
`cwist_graphql_ws_upgrade()` 또는 `cwist_graphql_ws_upgrade_response()`를 사용하세요.
두 함수는 위의 기본 Origin 정책을 적용합니다. `cwist_graphql_ws_upgrade_ex()`와
`cwist_graphql_ws_upgrade_response_ex()`는 엔드포인트 자체의 허용 목록을 받으며, 항목 형식은
`cwist_app_ws_allow_origins()`와 같습니다.
연결을 붙인 뒤 5초 안에 `connection_init`을 보내지 않는 연결은 서버가 코드 4408로 닫습니다.
`cwist_graphql_ws_attach_ex()`에는 밀리초 단위 타임아웃을 직접 지정할 수 있고, 0을 넘기면
타임아웃을 끕니다.

- `connection_init` -> `connection_ack`. init 전에 `subscribe`를 보내면 코드 `4429`로 소켓을
  닫습니다.
- `subscribe {id, payload:{query,variables,operationName}}` -> 게시한 이벤트마다
  `next {id, payload:{data:{...}}}` 하나를 보냅니다. 오퍼레이션을 시작하지 못하면
  `error {id, payload:[...]}`를, 끝나면 `complete {id}`를 보냅니다.
- init 이후에는 `ping`과 `pong` JSON keepalive를 지원합니다. 형식이 잘못된 트래픽은 `4400`이나
  `4401`로 닫고, 오퍼레이션 id가 중복되면 `4409`로 닫습니다.
- 연결 하나는 구독을 최대 100개(`CWIST_GRAPHQL_WS_DEFAULT_MAX_OPERATIONS`)까지 열 수 있습니다.
  이를 넘는 `subscribe`에는 `error`를 보내고 연결은 유지합니다. 엔드포인트별 한도는
  `cwist_graphql_ws_set_max_operations(gws, n)`으로 바꾸며, 0이면 한도가 없습니다.

구독 필드는 `cwist_graphql_ws_add_subscription()`으로 엔드포인트에 등록하며, 리졸버는 이벤트
소스(`cwist_graphql_event_source_create()` + `cwist_graphql_event_source_add_topic()`)를
반환합니다. 애플리케이션 코드는 프로세스 내부의 스레드 안전 토픽 브로커인
`cwist_graphql_publish(topic, payload)`로 이벤트를 팬아웃합니다. 실제 전송은 연결을 소유한 리액터
스레드에서 이루어지므로 publish는 어느 스레드에서나 호출할 수 있습니다.

```c
cwist_graphql_ws_t *gws = cwist_graphql_ws_create(schema);
cwist_graphql_ws_add_subscription(gws, "counter", counter_subscribe, NULL);
cwist_graphql_ws_attach(gws, upgraded_fd, reactor, NULL, 0);
/* 다른 곳, 아무 스레드에서: */
cwist_graphql_publish("counter", payload); /* -> next {data:{counter: payload}} */
```

클라이언트가 `complete {id}`를 보내든 소켓이 닫히든 구독은 누수 없이 정리됩니다. socketpair로
구동하는 리액터에서 돌아가는 엔드투엔드 예제는 `tests/test_graphql_subscriptions.c`에 있습니다.

### `cwist_app_graphql_ws`
```c
cwist_error_t cwist_app_graphql_ws(cwist_app *app, const char *path, cwist_graphql_ws_t *gws);
```
엔드포인트를 앱 라우트로 제공합니다. 애플리케이션이 소켓을 직접 업그레이드하거나 리액터를 구할 필요가 없습니다. `cwist_graphql_ws_upgrade()`와 `cwist_graphql_ws_attach()`로 직접 하던 일을 앱이 대신합니다.

- 업그레이드 요청이 `graphql-transport-ws` 서브프로토콜을 제시하지 않으면 `400`으로 응답합니다. 요청을 받아들이면 `101` 응답에 이 서브프로토콜을 담아 보냅니다. `connection_init` 핸드셰이크가 5초 안에 끝나지 않으면 `4408`로 연결을 닫습니다.
- 일반 라우트와 똑같이 동작합니다. 업그레이드 요청에 미들웨어가 실행되고, `cwist_app_ws_allow_origins()`와 `cwist_app_ws_set_deflate()`를 `path`에 적용할 수 있으며, 같은 `path`를 다시 등록하면 기존 라우트를 교체합니다.
- 이 라우트는 `cwist_app_ws_async()`와 마찬가지로 C1M(리액터) 모드가 필요합니다. 클래식 모드에서는 업그레이드 요청에 `501`로 응답합니다.
- 라우트는 `gws`에 대한 참조를 따로 하나 가지며, 연결도 각자 참조를 가집니다. 호출자는 `cwist_graphql_ws_create()`로 받은 참조를 `cwist_graphql_ws_destroy()`로 직접 해제해야 하며, 등록한 뒤라면 언제 해제해도 됩니다. 엔드포인트는 마지막 참조가 사라질 때 해제됩니다. 스키마는 엔드포인트가 소유하지 않으므로 엔드포인트보다 오래 유지되어야 합니다.
- `cwist_graphql_publish()`는 호출한 프로세스에 있는 연결에만 전달됩니다. `cwist_app_listen()`은 워커를 fork하므로, 이벤트를 전달할 워커 안에서(요청 핸들러나 그 워커에서 시작한 스레드) publish하거나 워커를 하나만 실행하세요.
- int16 오류를 반환합니다. 성공하면 `0`이고, 인자가 NULL이거나 라우트를 등록할 수 없으면 `-1`입니다.

```c
cwist_graphql_ws_t *gws = cwist_graphql_ws_create(schema);
cwist_graphql_ws_add_subscription(gws, "counter", counter_subscribe, NULL);
cwist_app_graphql_ws(app, "/graphql", gws);
cwist_graphql_ws_destroy(gws); /* the route keeps the endpoint */
cwist_app_listen(app, 8080);
```


## 리액터를 직접 실행할 때

`cwist_graphql_ws_attach()`는 호출자가 `cwist_reactor_create()`로 만들고 `cwist_reactor_run()`으로 실행하는 리액터를 받습니다(`cwist/sys/io/reactor.h`). 이런 리액터에는 두 가지 규칙이 적용됩니다.

### `cwist_reactor_ignore_global_shutdown`
```c
void cwist_reactor_ignore_global_shutdown(cwist_reactor_t *reactor);
```
기본 동작에서 `cwist_reactor_run()`은 `cwist_reactor_stop()`이 호출되거나 프로세스 전역 실행 플래그가 꺼지면(SIGTERM, SIGINT, `cwist_shutdown_request()`) 반환합니다. 후자의 경우 연결이 붙어 있는 채로 루프가 끝나고, 그 연결들의 종료 콜백은 실행되지 않습니다. 이 함수를 호출하면 리액터는 전역 플래그를 무시하고 `cwist_reactor_stop()`이 호출될 때만 멈춥니다. `cwist_reactor_run()`을 호출하기 전에, 리액터를 설정하는 스레드에서 호출하세요. 한 번 설정하면 되돌릴 수 없으며 `NULL`은 무시합니다.

### 해제 순서
리액터는 디스크립터를 일회성 콜백에 연결해 줄 뿐입니다. 어떤 연결이 붙어 있는지 알지 못하므로 연결을 한꺼번에 닫는 함수가 없고, `cwist_reactor_destroy()`는 디스크립터를 닫지도 종료 콜백을 실행하지도 않습니다. 연결을 붙인 코드가 다음 순서로 정리해야 합니다.

1. 새 연결을 붙이는 일을 멈춥니다.
2. 리액터가 실행 중일 때 붙어 있는 연결을 모두 종료합니다. 그래야 종료 콜백이 실행 스레드에서 호출되어 연결 상태를 해제합니다. 실행 스레드에서 연결을 닫거나 상대방이 닫기를 기다리면 됩니다.
3. 마지막 종료 콜백이 반환한 뒤 `cwist_reactor_stop()`을 호출합니다. 어느 스레드에서든 호출할 수 있으며 실행 루프는 100ms 안에 이를 알아챕니다.
4. `cwist_reactor_run()`을 호출한 스레드를 join합니다.
5. `cwist_reactor_destroy()`를 호출한 다음, 연결이 참조하던 것을 해제합니다. 엔드포인트라면 `cwist_graphql_ws_destroy()`를 호출합니다.

연결이 붙어 있는 리액터를 파괴하면 연결 상태와 디스크립터가 누수됩니다. 비동기 WebSocket 연결이라면 해제 후 사용 오류까지 생깁니다. `CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC`와 `CWIST_WS_PING_INTERVAL_SEC`가 모두 `0`인 경우가 아니면, 연결이 하나라도 남아 있는 동안 워치독 스레드가 유휴 스윕을 그 리액터에 계속 게시하기 때문입니다.

```c
cwist_reactor_t *reactor = cwist_reactor_create();
cwist_reactor_ignore_global_shutdown(reactor);
pthread_create(&thread, NULL, run_reactor, reactor); /* cwist_reactor_run() */
/* ... attach connections, serve ... */
/* every connection has closed: */
cwist_reactor_stop(reactor);
pthread_join(thread, NULL);
cwist_reactor_destroy(reactor);
cwist_graphql_ws_destroy(gws);
```
