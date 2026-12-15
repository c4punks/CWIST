# 라이브 메시지 런타임(실험적)

`cwist_livemsg`는 WebSocket이나 WebRTC DataChannel 위에서 메시지 전체를 단위로
애플리케이션 콜백을 실행합니다. 전송, 코덱, 프레이밍, 선택적인 SDP 시그널링,
논블로킹 송신은 런타임이 맡고, 애플리케이션은 `process()`와 `respond()`를
제공합니다.

*헤더:* `<cwist/livemsg.h>`

이 API는 v4.x에서 실험적입니다. v4.0 API 보장은 바꾸지 않습니다.

## 최소 서버

```c
#include <cwist/livemsg.h>

static int process(cwist_livemsg_peer *peer, const void *msg, size_t len,
                   void **result, void *user_data) {
    (void)peer; (void)len; (void)user_data;
    *result = (void *)msg;
    return CWIST_LIVEMSG_OK;
}

static int respond(cwist_livemsg_peer *peer, void *result,
                   cwist_livemsg_reply *reply, void *user_data) {
    (void)peer; (void)user_data;
    return cwist_livemsg_reply_set_json(reply, result);
}

static cwist_livemsg_config make_config(void) {
    cwist_livemsg_config config;
    cwist_livemsg_config_init(&config, CWIST_LIVEMSG_TRANSPORT_WS);
    config.port = 8080;
    config.codec = CWIST_LIVEMSG_CODEC_JSON;
    config.process = process;
    config.respond = respond;
    return config;
}

int main(void) {
    return cwist_livemsg_serve(make_config);
}
```

`example/livemsg-websocket/livemsg-websocket`을 빌드해 실행한 뒤 WebSocket
클라이언트를 `ws://localhost:8080/`에 연결하세요. JSON 메시지를 파싱해 그대로
돌려줍니다. `example/livemsg-webrtc/livemsg-webrtc`는 같은 콜백을 쓰고,
`POST http://localhost:8080/signal`로 SDP를 받으며, ICE/DTLS/SCTP에는 UDP 포트
9000을 씁니다. 시그널링의 요청 본문과 응답 본문은 `application/sdp`를 씁니다.

## 설정

콜백과 포트를 설정하기 전에 `cwist_livemsg_config_init()`을 호출하세요. 이 함수는
`ws_path`를 `/`로 설정하고, WebRTC라면 `signaling_path`를 `/signal`로 설정합니다.
내장 HTTP 엔드포인트를 끄려면 `signaling_path`를 `NULL`로 설정하세요. `port`와
`udp_port`의 기본값은 0입니다. 애플리케이션은 포트를 명시적으로 골라야 합니다.
WebRTC UDP 포트를 의도적으로 임시 포트로 쓰는 경우만 예외입니다.

`transport`는 앞으로의 호환성을 고려한 비트마스크입니다. 버전 1은 다음 중 정확히
하나만 받습니다.

- `CWIST_LIVEMSG_TRANSPORT_WS`: C1M 리액터에서 동작하는 논블로킹 WebSocket.
- `CWIST_LIVEMSG_TRANSPORT_WEBRTC`: DataChannel마다 피어 하나. ICE/DTLS/SCTP
  상태는 한 프로세스가 소유합니다.

둘을 함께 고르거나 알 수 없는 전송을 고르면 serve 래퍼는 `-ENOTSUP`으로
실패합니다. `create()`는 대신 `NULL`을 반환하고 `errno`를 설정합니다. 두 콜백은
모두 필수입니다. 내장 코덱은 `RAW`와 `JSON`입니다. Protobuf와 FlatBuffers를 쓰는
애플리케이션은 `RAW`에 자체 시리얼라이저를 붙여 쓰며, Protobuf라면 `cwist_pb_*`를
쓸 수 있습니다. 룸과 여러 전송의 동시 사용은 v1 범위 밖입니다.

`cwist_livemsg_run()`은 항상 C1M 워커 프로세스 하나를 씁니다. `CWIST_WORKERS`를
상속하지 않습니다. fork된 워커는 WebRTC ICE/DTLS 상태를 공유할 수 없기 때문입니다.

## 메시지와 결과의 소유권

런타임은 들어오는 메시지마다 512 KiB급 아레나를 만들고, 와이어에서 받은 바이트를
거기에 복사한 뒤, `process()`와 `respond()`가 끝날 때까지 그 아레나를 유지합니다.
콜백 시퀀스가 끝나면 아레나와 응답 버퍼를 곧바로 파괴합니다. 애플리케이션용 해제
콜백은 없습니다.

- `RAW`에서는 `msg`가 복사된 바이트를 가리키고 `len`은 그 정확한 길이입니다.
- `JSON`에서는 `msg`가 빌린 `cJSON *`입니다. `len`은 그대로 와이어 길이입니다.
- 결과에 독립된 저장 공간이 필요하면 `cwist_livemsg_alloc(peer, size)`로
  할당하거나 디코딩된 입력 안을 가리켜야 합니다.
- 디코딩된 JSON 트리는 `respond()`가 끝난 뒤 런타임이 삭제합니다.
- `cwist_livemsg_reply_set_json()`은 빌린 트리를 삭제하지 않고 직렬화만
  합니다. 애플리케이션이 따로 만든 cJSON 트리는 여전히 애플리케이션 소유입니다.
- 입력, 결과, 아레나 할당, reply 핸들을 콜백 시퀀스 밖으로 가지고 나가면 안
  됩니다.

어느 콜백에서든 `CWIST_LIVEMSG_NO_REPLY`를 반환하거나, 응답 버퍼가 빈 채로 성공을
반환하면 패킷을 보내지 않습니다. 콜백이 0이 아닌 다른 값을 반환해도 응답을 보내지
않으며, 세션은 이후 메시지에 계속 쓸 수 있습니다.

## 응답, 푸시, 백프레셔

`cwist_livemsg_reply_write()`는 불투명한 응답 버퍼를 늘립니다. JSON 응답은 텍스트
메시지이고, RAW 응답은 바이너리 메시지입니다.

`cwist_livemsg_send_raw()`와 `cwist_livemsg_send_json()`은 서버가 먼저 보내는
푸시도 지원합니다. 브로드캐스트하려면 `cwist_livemsg_peer_ctx()`와
`cwist_livemsg_foreach_peer()`로 모든 피어를 순회하세요. 피어 포인터는 해당
피어의 `on_disconnect()`가 반환할 때까지만 유효하므로 보관하면 안 됩니다. 피어를
건드리거나 피어 목록을 순회하는 호출은 해당 전송의 리액터 스레드에서 실행해야
합니다. WebRTC 송신은 내부에 스레드 안전한 큐를 두고 있지만, v1의 피어 수명
규약은 의도적으로 리액터 범위로 제한했습니다.

두 전송 모두 같은 한도를 적용합니다.

- 수신 또는 송신 메시지의 최대 크기는 256 KiB입니다. API 호출이 이 크기를 넘으면
  `-EMSGSIZE`입니다. WebSocket은 크기를 넘은 입력을 상태 1009로, 잘못된 JSON을
  상태 1007로 닫습니다.
- WebSocket 피어 하나의 송신 대기 큐는 최대 4 MiB입니다. 한 WebRTC 연결의
  DataChannel은 그 연결의 4 MiB 큐를 함께 씁니다. 큐가 가득 차면 즉시
  `-EAGAIN`을 반환합니다. 리액터는 느린 수신 측을 기다리지 않습니다.

인자 오류와 상태 오류에는 `-EINVAL` 또는 `-ENOTSUP`을 쓰고, 할당 실패와 전송
실패에는 `-ENOMEM` 또는 `-EIO`를 씁니다.

## 외부 시그널링과 임베딩

내장 시그널링에는 한 줄짜리 serve 함수로 충분합니다. 이미 다른 경로로 SDP를
교환하는 애플리케이션은 수명 주기 API를 쓸 수 있습니다.

```c
cwist_livemsg_config config;
cwist_livemsg_config_init(&config, CWIST_LIVEMSG_TRANSPORT_WEBRTC);
config.signaling_path = NULL;
config.udp_port = 9000;
config.process = process;
config.respond = respond;

cwist_livemsg_ctx *ctx = cwist_livemsg_create(&config);
char *answer = NULL;
if (ctx && cwist_livemsg_webrtc_offer(ctx, offer_sdp, &answer) == 0) {
    /* answer를 애플리케이션의 시그널링 채널로 돌려줍니다. */
    cwist_free(answer);
}
/* cwist_livemsg_run(ctx)는 이 프로세스에서 선택적인 HTTP 포트를 서빙할 수 있습니다. */
cwist_livemsg_destroy(ctx);
```

`answer_sdp_out`은 `cwist_alloc()`으로 할당되므로 `cwist_free()`로 해제해야
합니다. 컨텍스트를 만들면 WebRTC 리액터가 시작되므로 `cwist_livemsg_run()`을
호출하기 전에도 offer를 처리할 수 있습니다. 컨텍스트는 실행 루프가 반환하고
외부에서 offer를 더 제출하지 않게 된 뒤에만 파괴하세요.

## 검증

`make test_livemsg`는 실제 WebSocket 서버에 동시 클라이언트를 붙여 RAW 에코와
JSON 에코, 무응답 동작, 아레나 결과, 푸시, 브로드캐스트, 메시지 한도, 송신 큐
포화를 검사합니다. `make test_livemsg_webrtc`는 외부 SDP 시그널링과 실제
ICE/DTLS/SCTP 루프백 채널을 구동하며, 푸시, 200000바이트 에코, 연결 종료 시
정리까지 확인합니다. 두 테스트 모두 프로젝트의 새니타이저 구성에서 실행됩니다.
