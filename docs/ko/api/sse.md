# Server-Sent Events API

*헤더:* `<cwist/net/http/sse.h>`

`text/event-stream` 데이터를 보내는 헬퍼입니다. 사용 방법은 두 가지입니다.

* **응답 모드**(`cwist_sse_response_*`): 일반 핸들러의 응답 본문에 프레임을 덧붙입니다.
  응답은 핸들러가 반환할 때 전송하므로 개수가 정해진 이벤트 배치에 알맞습니다.
* **스트림 모드**(`cwist_sse_stream_*`): 응답이 끝날 때까지 기다리지 않고 헤더와 이벤트를
  각각 보냅니다. 시간이 지나면서 생기는 이벤트에 알맞습니다.

함수 대부분은 `cwist_error_t`를 반환합니다. 인자가 잘못되어(`NULL` 포인터나 `-1`보다 작은
`retry_ms`) 거부되거나 프레임을 만들지 못한 호출은 `err_i16 == -1`을 반환합니다. 테스트는
`err.error.err_i16 == 0`으로 성공을 확인합니다.

이벤트는 모두 `field:value` 형식의 줄 여러 개와 그 뒤의 빈 줄 하나로 씁니다. 필드 순서는 `id`,
`event`, `retry`, `data`입니다. `NULL`인 `event`나 `id`는 생략합니다. 줄바꿈이 들어 있는
`data` 문자열은 줄마다 `data:` 줄 하나로 나누고, `data`가 `NULL`이면 빈 `data:` 줄을 만듭니다.
콜론 뒤에 공백이 없으므로 이벤트 `("update", "42", 1500, "first\nsecond")`는 다음과 같이
전송합니다.

```
id:42
event:update
retry:1500
data:first
data:second

```

## 타입

### `cwist_sse_event_t`
```c
typedef struct cwist_sse_event {
    const char *event;
    const char *id;
    int retry_ms;
    const char *data;
} cwist_sse_event_t;
```
`cwist_sse_response_write`와 `cwist_sse_stream_write`에 쓰는 구조화된 이벤트입니다.
`NULL` 필드는 생략합니다. `retry_ms`는 `0` 이상이면 보내고 `-1`이면 생략합니다.

### `cwist_sse_stream_t`
열려 있는 스트림을 가리키는 불투명 핸들이며 `cwist_sse_stream_open`으로 만듭니다.

## 응답 모드

### `cwist_sse_response_init`
```c
cwist_error_t cwist_sse_response_init(cwist_http_response *res);
```
`res`에 SSE 헤더를 추가하고 `res->keep_alive`를 `true`로 설정합니다. 헤더는 다음과 같습니다.

| 헤더 | 값 |
|--------|-------|
| `Content-Type` | `text/event-stream; charset=utf-8` |
| `Cache-Control` | `no-cache` |
| `X-Accel-Buffering` | `no` |

`res`가 `NULL`이거나 헤더를 추가하지 못하면 `err_i16 == -1`을 반환합니다.

### `cwist_sse_response_event`
```c
cwist_error_t cwist_sse_response_event(cwist_http_response *res, const char *event,
                                       const char *id, int retry_ms, const char *data);
```
응답 본문에 이벤트 하나를 덧붙입니다. 해당 필드를 생략하려면 `event`나 `id`에 `NULL`을,
`retry_ms`에 `-1`을 넘기세요. `-1`보다 작은 `retry_ms`는 `err_i16 == -1`로 거부합니다.

### `cwist_sse_response_write`
```c
cwist_error_t cwist_sse_response_write(cwist_http_response *res,
                                       const cwist_sse_event_t *event);
```
`cwist_sse_response_event`와 같지만 필드를 `cwist_sse_event_t`에서 가져옵니다. `event`가
`NULL`이면 `err_i16 == -1`을 반환합니다.

### `cwist_sse_response_comment`
```c
cwist_error_t cwist_sse_response_comment(cwist_http_response *res, const char *comment);
```
주석 줄(`:text`)과 빈 줄을 덧붙입니다. 클라이언트는 주석을 무시하므로 연결을 열어 두는
하트비트로 씁니다.

## 스트림 모드

### `cwist_sse_stream_open`
```c
cwist_sse_stream_t *cwist_sse_stream_open(cwist_http_request *req);
```
요청이 들어온 전송 계층에서 라이브 스트림을 엽니다. HTTP/1.x(평문 또는 HTTPS), HTTP/2,
HTTP/3에서 동작합니다. `200 OK` 상태와 SSE 헤더를 보내고 `req->upgraded`를 설정하므로
서버는 자체 응답을 쓰지 않습니다. 스트림은 핸들러가 반환한 뒤에도 계속 쓸 수 있습니다. 핸들을
보관해 두고 아무 스레드에서나 이벤트를 보낸 다음 `cwist_sse_stream_close()`로 해제하세요.
`HEAD` 요청에는 헤더만 보내고, 이미 닫힌 스트림을 반환합니다. `req`가 `NULL`이거나,
`req->upgraded`가 이미 설정되어 있거나, 스트림을 열 수 없으면 `NULL`을 반환합니다.

헤더를 보내는 시점은 전송 계층마다 다릅니다. HTTP/1.x에서는 이 함수가 반환하기 전에 헤더를 씁니다.
HTTP/2에서는 연결 스레드가 헤더를 보내며, 핸들러가 아직 실행 중일 때도 보냅니다. HTTP/3에서는
핸들러가 반환하기 전에는 헤더도 이벤트도 보내지 않습니다. 따라서 핸들러는 반환해야 하고, 이후의
이벤트는 다른 스레드에서 보내야 합니다.

HTTP/2에서는 스트림이 열려 있어도 아무것도 오가지 않는 연결은 유지되지 않습니다. 애플리케이션이
보내야 하는 하트비트는 `cwist_sse_stream_comment`에서 설명합니다.

### `cwist_sse_stream_send`
```c
cwist_error_t cwist_sse_stream_send(cwist_sse_stream_t *stream, const char *event,
                                    const char *id, int retry_ms, const char *data);
```
`cwist_sse_response_event`와 같은 필드 규칙으로 스트림에 이벤트 하나를 보냅니다. 쓰기는
뮤텍스로 직렬화하므로 스트림 하나를 여러 스레드에서 쓸 수 있습니다. 쓰기가 실패하면
스트림을 닫힘으로 표시하고, 그 뒤로 이 스트림에 보내는 호출은 모두 `err_i16 == -1`을 반환합니다.

### `cwist_sse_stream_write`
```c
cwist_error_t cwist_sse_stream_write(cwist_sse_stream_t *stream,
                                     const cwist_sse_event_t *event);
```
`cwist_sse_stream_send`와 같지만 필드를 `cwist_sse_event_t`에서 가져옵니다.

### `cwist_sse_stream_comment`
```c
cwist_error_t cwist_sse_stream_comment(cwist_sse_stream_t *stream, const char *comment);
```
스트림에 주석 줄을 보냅니다. 예를 들어 하트비트로 씁니다.

HTTP/2에서 이벤트 간격이 `CWIST_HTTP2_IDLE_TIMEOUT_MS`보다 길어질 수 있으면 애플리케이션이
직접 하트비트를 보내야 합니다. 이 시간 동안 연결에 진행이 없으면 SSE 스트림이 열려 있어도 서버가
GOAWAY를 보냅니다. 타임아웃이 모두 기본값일 때 그 뒤로도 보내는 이벤트가 없으면
`CWIST_HTTP2_GOAWAY_GRACE_MS`가 지난 시점에 스트림이 끊깁니다. 클라이언트는 END_STREAM을 받지
못하고, 이후 이 스트림에 보내는 호출은 `err_i16 == -1`을 반환합니다.

서버가 이벤트나 주석을 쓰면 이 시간을 처음부터 다시 잽니다. 설정한 타임아웃보다 여유 있게 짧은
간격으로 이벤트나 주석을 보내세요. 기본값인 300초라면 240초마다 주석 하나를 보내는 것이 한
예입니다. 타임아웃을 바꾸는 애플리케이션은 이 간격도 함께 바꿔야 합니다.

`CWIST_HTTP2_STREAM_TIMEOUT_MS`는 다른 제한입니다. 헤더 블록이나 본문이 더 도착하지 않는 요청에
적용되며, 하트비트를 보내도 늘어나지 않습니다. 세 설정은 모두
[런타임 설정](../runtime-config.md) 페이지에서 설명합니다.

### `cwist_sse_stream_close`
```c
void cwist_sse_stream_close(cwist_sse_stream_t *stream);
```
스트림을 끝내고 핸들을 해제합니다. HTTP/1.x에서는 소켓이나 TLS 세션을 닫습니다. HTTP/2와
HTTP/3에서는 해당 스트림만 끝냅니다. `NULL`을 넘겨도 됩니다.

## 편의 매크로

| 매크로 | 전개 결과 |
|-------|-----------|
| `CWIST_SSE_EVENT(payload)` | `data`만 설정된 `cwist_sse_event_t` |
| `CWIST_SSE_NAMED(name, payload)` | `event`와 `data`가 설정된 `cwist_sse_event_t` |
| `CWIST_SSE_JSON(payload)` | `CWIST_SSE_NAMED("message", payload)` |
| `CWIST_SSE_RESPONSE_SEND(res, event)` | `cwist_sse_response_write(res, &event)` |
| `CWIST_SSE_STREAM_SEND(stream, event)` | `cwist_sse_stream_write(stream, &event)` |

두 `SEND` 매크로는 이벤트의 주소를 가져오므로 이벤트를 lvalue로 받습니다.

## 예제

개수가 정해진 이벤트 배치를 보내는 핸들러입니다.
[튜토리얼 08](../../../tutorials/08-sse-realtime/README.md)에서 쓰는 패턴입니다.

```c
static void handle_events(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sse_response_init(res);
    cwist_sse_response_event(res, "message", "1", -1, "Welcome to Live SSE Stream");
    cwist_sse_response_event(res, "update", "2", -1, "Tick 1");
}
```

스트림을 열고 직접 이벤트를 보내는 핸들러입니다. HTTP/1.x와 HTTP/2에서는 핸들러가 아직 실행 중일 때
이벤트를 전송하고, HTTP/3에서는 핸들러가 반환한 뒤에 전송합니다.

```c
static void handle_stream(cwist_http_request *req, cwist_http_response *res) {
    (void)res;
    cwist_sse_stream_t *stream = cwist_sse_stream_open(req);
    if (!stream) return;

    cwist_sse_event_t ev = CWIST_SSE_NAMED("tick", "1");
    CWIST_SSE_STREAM_SEND(stream, ev);
    cwist_sse_stream_comment(stream, "heartbeat");

    cwist_sse_stream_close(stream);
}
```

각 호출의 정확한 출력은 `tests/test_sse.c`에서 확인할 수 있습니다.
