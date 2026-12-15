# WebSocket API

WebSocket 모듈은 일반 HTTP 연결을 지속적인 WebSocket 연결로 업그레이드할 수 있게 해 줍니다.

## 함수

### `cwist_websocket_upgrade`
들어온 HTTP 요청을 WebSocket 연결로 업그레이드합니다.
```c
cwist_websocket *cwist_websocket_upgrade(cwist_http_request *req, int client_fd);
```
- 성공하면 `cwist_websocket` 컨텍스트를, 실패하면 `NULL`을 반환합니다.
- 핸드셰이크를 자동으로 처리하고 `101 Switching Protocols` 응답을 보냅니다.
- 아래의 기본 Origin 정책을 적용하고, 거부한 요청에는 403을 보냅니다.
- **소유권:** 반환된 포인터는 호출자가 소유하며 `cwist_websocket_destroy`로 파괴해야 합니다.

### `cwist_websocket_upgrade_ex`
```c
cwist_websocket *cwist_websocket_upgrade_ex(cwist_http_request *req, int client_fd,
                                            const char *const *allowed_origins,
                                            size_t origin_count);
```
업그레이드할 때 Origin 허용 목록을 적용합니다. 항목에는 정확한 origin, `"same-origin"`,
`"*"`를 쓸 수 있으며 `"*"`는 모든 origin과 Origin이 없는 요청을 허용합니다. 목록이 있으면
일치하지 않는 Origin은 403으로 거부하고, Origin이 없는 요청도 목록에 `"*"`가 없으면 403으로
거부합니다. `allowed_origins`에 `NULL`을 넘기면 아래의 기본 정책을 적용합니다. 지원하지 않는
WebSocket 버전은 모든 업그레이드에서 426과 `Sec-WebSocket-Version: 13`으로 거부합니다.
`Upgrade`와 `Connection`은 쉼표로 구분된 토큰 목록을 대소문자 구분 없이 처리합니다.

응답을 직접 구성할 때는 `cwist_websocket_upgrade_response_ex()`로 같은 검사를 적용할 수
있습니다.

### Origin 정책

브라우저는 RFC 6455 section 4.1에 따라 모든 WebSocket 핸드셰이크의 `Origin` 헤더에 페이지의
origin을 담아 보내고, 사이트의 쿠키도 함께 붙입니다. 따라서 아무 검사도 하지 않으면 다른 사이트의
페이지가 사용자의 세션으로 WebSocket을 열 수 있습니다. 이를 cross-site WebSocket hijacking이라고
하며 RFC 6455 section 10.2에서 다룹니다. 자체 목록이 없는 업그레이드는 모두 아래 규칙으로
검사합니다. `cwist_websocket_upgrade()`, `cwist_websocket_upgrade_response()`, 목록에 `NULL`을
넘긴 `_ex()` 함수, graphql-ws, `cwist_app_ws_allow_origins()`를 지정하지 않은 app 라우트가
여기에 해당합니다.

1. `CWIST_WS_ALLOWED_ORIGINS`가 설정되어 있으면 그 목록을 적용합니다. 항목 형식은 같고 쉼표로
   구분하며, `*`는 모든 origin을 허용합니다.
2. 설정되어 있지 않으면 `Origin`이 있는 핸드셰이크는 RFC 6454 section 5의 same-origin이어야
   합니다. Origin의 scheme은 요청 자신의 scheme과 같아야 하며, 연결이 TLS이면 `https`, 아니면
   `http`입니다. 호스트와 포트는 요청의 `Host`와 같아야 하고, 어느 쪽이든 포트를 생략하면 그
   scheme의 기본 포트인 `http`의 80, `https`의 443으로 봅니다. 다른 origin과 `Origin: null`은
   403을 받습니다.
3. `Origin`이 없는 핸드셰이크는 받아들입니다.

`Origin`이 없는 요청을 받아들이는 이유는 `Origin`이 브라우저를 위한 보호 장치이기 때문입니다.
브라우저는 WebSocket 핸드셰이크에 이 헤더를 항상 보내고 페이지가 이를 없앨 수 없으므로, 위의
공격에는 언제나 다른 사이트의 `Origin`이 붙어 있어 거부됩니다. `Origin`을 보내지 않는 CLI 도구나
서버 간 클라이언트는 브라우저가 아니어서 페이지 대신 쿠키를 붙이는 일도 없습니다. 이런
클라이언트를 거부해도 브라우저 공격은 하나도 막지 못하고 클라이언트만 동작하지 않게 됩니다. 이들은
업그레이드 요청에서도 실행되는 미들웨어(`cwist_app_use()`)로 인증하세요.

TLS를 종료하는 프록시 뒤에서는 서버가 평문 요청을 받지만 브라우저의 origin은 `https://`로
시작하므로, 기본 정책은 이런 페이지를 거부합니다. CWIST에는 신뢰할 프록시를 지정하는 설정이 없고,
어떤 클라이언트든 보낼 수 있는 `X-Forwarded-Proto`나 `Forwarded` 헤더에서 scheme을 가져오지
않습니다. 이렇게 배포한다면 `cwist_app_ws_allow_origins()`나 `CWIST_WS_ALLOWED_ORIGINS`에
`https://app.example.com`과 같이 자기 origin을 등록해야 합니다.

목록 항목 `"same-origin"`도 scheme을 포함해 같은 방식으로 검사합니다.

이전처럼 모든 origin을 허용하려면 `CWIST_WS_ALLOWED_ORIGINS="*"`를 설정하거나 라우트에
`{"*"}` 목록을 지정하세요.

### `cwist_websocket_request`
```c
const cwist_http_request *cwist_websocket_request(const cwist_websocket *ws);
```
연결을 만든 업그레이드 요청을 반환합니다. 핸들러는 이 요청에서 경로, 쿼리, 헤더를 읽을 수 있으며
토큰이나 쿠키 확인에 쓸 수 있습니다. 업그레이드할 때 만든 복사본이고 연결이 해제될 때까지
유효합니다. `cwist_app_ws` 핸들러라면 핸들러가 반환할 때까지입니다. 본문과 소켓은 들어 있지 않으며
`client_fd`는 -1입니다. 반환값을 수정하거나 해제하지 마세요.

```c
void chat_handler(cwist_websocket *ws) {
    const cwist_http_request *req = cwist_websocket_request(ws);
    const char *token = cwist_http_header_get(req->headers, "Authorization");
    /* ... */
}
```

async 연결에서는 `cwist_websocket_async_request(ws)`가 같은 역할을 합니다. 반환값은 `on_open`부터
`on_close`가 반환할 때까지 리액터 스레드에서 유효합니다.

### `cwist_websocket_receive`
WebSocket 프레임 하나를 받습니다.
```c
cwist_ws_frame *cwist_websocket_receive(cwist_websocket *ws);
```
- 프레임이 도착할 때까지 블로킹합니다.
- 연결이 닫혔거나 에러가 나면 `NULL`을 반환합니다.
- **소유권:** 반환된 프레임은 `cwist_websocket_frame_destroy`로 해제해야 합니다.

### `cwist_websocket_send`
데이터를 WebSocket 프레임으로 보냅니다.
```c
int cwist_websocket_send(cwist_websocket *ws, cwist_ws_opcode_t opcode, const uint8_t *data, size_t len);
```

## Opcode 종류
- `CWIST_WS_FRAME_TEXT`: 텍스트 데이터 (UTF-8)
- `CWIST_WS_FRAME_BINARY`: 바이너리 데이터
- `CWIST_WS_FRAME_CLOSE`: 연결 종료
- `CWIST_WS_FRAME_PING` / `CWIST_WS_FRAME_PONG`: 하트비트

## `cwist_app`과의 연동
WebSocket 라우트는 `cwist_app_ws`로 등록합니다.

```c
void my_ws_handler(cwist_websocket *ws) {
    // Handling logic
}

cwist_app_ws(app, "/chat", my_ws_handler);
```

프레임워크가 업그레이드를 수행하고 연결마다 핸들러를 한 번 호출하며, 핸들러가
반환하면 `ws`를 닫고 해제합니다. 핸들러 안에서 `cwist_websocket_close()`나
`cwist_websocket_destroy()`를 호출하지 마세요. 프레임워크가 한 번 더 해제하게 됩니다.

핸들러는 두 서버 모드 모두에서 자기 스레드에서 실행되므로 `cwist_websocket_receive()`에서
블록해도 됩니다. 하나의 연결은 한 번에 한 스레드에서만 사용하세요.

HTTPS를 제공하는 앱(`cwist_app_use_https()`)에서는 WebSocket 라우트가 같은 API로 TLS
(`wss://`) 위에서 제공됩니다. `cwist_app_ws`와 `cwist_app_ws_async` 모두 해당합니다.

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
`on_message(ws, frame, user_data)`를 호출합니다. `user_data`는 그대로 전달되는 불투명
포인터로, 핸들러별 상태(브로드캐스트 목록, 방 컨텍스트 등)에 사용합니다.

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
리액터의 단발성 쓰기 슬롯에 맡겨 두었다가 소켓이 쓰기 가능해지면 비웁니다. 성공하면 `0`,
실패하면 `-1`을 반환합니다.

### `cwist_websocket_async_close`
```c
void cwist_websocket_async_close(cwist_websocket_async *ws);
```
블로킹 없이 종료 핸드셰이크를 시작합니다. CLOSE 프레임을 큐에 넣고 연결 정리를 예약합니다.
`on_message` 콜백 안에서 호출해도 안전하며, `NULL`은 무시합니다. 리액터 타이머나
`cwist_reactor_post()`로 넘긴 작업처럼 콜백 밖에서 리액터 스레드가 호출해도 CLOSE 프레임을 보내는
즉시 연결이 끝납니다. `CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC=0`으로 유휴 연결 정리를 꺼 두었을 때도
마찬가지입니다.

async 연결이 `CWIST_WS_PING_INTERVAL_SEC`(기본값 60) 동안 아무것도 받지 못하면 keepalive Ping을
보냅니다. 상대의 Pong은 `CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC` 기준의 활동으로 치며 `on_message`로는
전달되지 않습니다.

## GraphQL 구독 (graphql-ws)

> v3.8부터 지원합니다. 이 기능은 명시적으로 켰을 때만 동작하며, 사용하지 않으면 기존 동작을
> 바꾸지 않습니다.

`cwist/graphql_ws.h`는 논블로킹 WebSocket 전송 위에서 `graphql-transport-ws` 서브 프로토콜을
구현합니다. HTTP 업그레이드에는 `cwist_graphql_ws_upgrade()` 또는
`cwist_graphql_ws_upgrade_response()`를 사용해 해당 서브 프로토콜을 요구하고 선택합니다.
이 함수들은 위의 기본 Origin 정책을 적용합니다. 엔드포인트별 허용 목록을 쓰려면
`cwist_graphql_ws_upgrade_ex()`나 `cwist_graphql_ws_upgrade_response_ex()`를 사용하며, 항목 형식은
`cwist_app_ws_allow_origins()`와 같습니다.
연결 후 5초 안에 `connection_init`이 오지 않으면 코드 4408로 닫습니다.
`cwist_graphql_ws_attach_ex()`로 밀리초 단위의 다른 제한 시간을 지정하거나 0으로 끌 수
있습니다.

- `connection_init` -> `connection_ack`. init 전에 `subscribe`를 보내면 코드 `4429`로 소켓을
  닫습니다.
- `subscribe {id, payload:{query,variables,operationName}}` -> 게시된 이벤트마다
  `next {id, payload:{data:{...}}}` 하나, 연산을 시작하지 못하면 `error {id, payload:[...]}`,
  끝나면 `complete {id}`.
- init 이후 `ping`/`pong` JSON keepalive. 잘못된 트래픽은 `4400`/`4401`로 닫고, 중복 연산 id는
  `4409`로 닫습니다.
- 연결 하나는 구독을 최대 100개(`CWIST_GRAPHQL_WS_DEFAULT_MAX_OPERATIONS`)까지 열 수 있습니다.
  이를 넘는 `subscribe`에는 `error`를 보내고 연결은 유지합니다. 엔드포인트별 한도는
  `cwist_graphql_ws_set_max_operations(gws, n)`으로 바꾸며, 0이면 한도가 없습니다.

구독 필드는 `cwist_graphql_ws_add_subscription()`으로 엔드포인트에 등록하며, 리졸버는 이벤트
소스(`cwist_graphql_event_source_create()` + `cwist_graphql_event_source_add_topic()`)를
반환합니다. 애플리케이션 코드는 프로세스 내 스레드 안전 토픽 브로커
`cwist_graphql_publish(topic, payload)`로 이벤트를 퍼뜨립니다. 실제 전송은 소유한 리액터
스레드에서 일어나므로 publish는 어느 스레드에서나 호출할 수 있습니다.

```c
cwist_graphql_ws_t *gws = cwist_graphql_ws_create(schema);
cwist_graphql_ws_add_subscription(gws, "counter", counter_subscribe, NULL);
cwist_graphql_ws_attach(gws, upgraded_fd, reactor, NULL, 0);
/* elsewhere, any thread: */
cwist_graphql_publish("counter", payload); /* -> next {data:{counter: payload}} */
```

클라이언트의 `complete {id}`와 소켓 종료 모두 누수 없이 구독을 정리합니다. 소켓 쌍으로 구동하는
리액터 위의 종단 간 예제는 `tests/test_graphql_subscriptions.c`를 보세요.
