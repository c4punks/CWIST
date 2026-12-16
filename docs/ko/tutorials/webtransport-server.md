# CWIST로 WebTransport 서버 만들기

CWIST는 HTTP/3 서버 위에서 WebTransport를 제공합니다. WebTransport에는 TLS와 QUIC가 필요합니다.
브라우저는 개발 중에도 자신이 신뢰하는 인증서를 요구합니다.

> **플랫폼 참고:** HTTP/3 리스너는 Linux에서 `epoll`을, macOS와 BSD에서 이식 가능한 폴링 경로를
> 사용합니다. ECN 수신 메타데이터는 선택 사항이므로, BSD 소켓 확장이 없어도 WebTransport 빌드나
> 리스너 시작이 막히지 않습니다.

## 빌드

`CWIST_WEBTRANSPORT`에는 역할 목록을 쉼표로 구분해 지정합니다. 쓸 수 있는 값은 `server`,
`client,server`, `none`입니다. `make CWIST_WEBTRANSPORT=server`는 서버를 빌드하며 main의
기본값입니다. 클라이언트는 실험적 기능이며 `client`를 지정했을 때만 빌드됩니다.

서버는 다음 두 lsquic 어느 쪽으로도 빌드됩니다.

| `lib/lsquic`의 lsquic | 세션 | 상대가 연 bidi 스트림 | 상대가 연 uni 스트림 | 서버가 여는 스트림 | 데이터그램 |
| --- | --- | --- | --- | --- | --- |
| 기본 lsquic (main의 고정 버전) | 지원 | 지원 | lsquic이 버림 | 미지원: `cwist_webtransport_open_*_stream()`이 -1 반환 | 지원 |
| `lsquic_wt.h` 포함 (LSQUIC PR #629) | 지원 | 지원 | 지원 | 지원 | 지원 |

기본 lsquic은 draft-02 SETTINGS를 광고하며, 서버는 수락한 세션에
`sec-webtransport-http3-draft: draft02`로 응답합니다. 이 백엔드에서
`cwist_webtransport_close_session()`은 CLOSE_WEBTRANSPORT_SESSION capsule을 쓰고 CONNECT
스트림을 끝냅니다. `make webtransport-e2e`는 aioquic 클라이언트로 echo 서버를 테스트합니다. 이
타깃을 실행하려면 `pip install aioquic`이 필요합니다.

## 1. HTTP/3과 세션 핸들러 설정하기

```c
#include <cwist/sys/app/app.h>

static void on_webtransport(cwist_http_request *req,
                            cwist_http_response *res,
                            void *session) {
    (void)req;
    (void)session;
    res->status_code = CWIST_HTTP_OK; /* CONNECT 세션을 수락합니다. */
}

int main(void) {
    cwist_app *app = cwist_app_create();
    cwist_app_use_https3(app, true);       /* 또는 인증서와 키를 먼저 설정합니다. */
    cwist_app_use_webtransport(app, on_webtransport);
    int rc = cwist_app_listen(app, 4433);
    cwist_app_destroy(app);
    return rc;
}
```

`cwist_app_use_http3(app, true)`는 임시 인증서를 만들기 때문에 로컬에서 실험하기에 알맞습니다.
브라우저를 대상으로 배포할 때는 실제 TLS 인증서를 쓰고, 공개 엔드포인트에 UDP로 접근할 수 있게
하세요.

## 2. 세션 프로토콜 설계하기

WebTransport는 애플리케이션에 신뢰성 있는 스트림을 제공하고, 선택적으로 데이터그램도 제공합니다.
애플리케이션 메시지마다 버전 정보를 담은 작은 엔벨로프(envelope)를 씌우고, 메시지 크기에 상한을
두고, 명령을 받기 전에 세션을 인증하세요. CRUD, 채팅 기록, 확인 응답(ack)에는 스트림을 쓰세요.
데이터그램은 커서 위치나 게임 스냅숏처럼 새 값으로 덮어써도 되는 상태에만 쓰세요.

데이터그램이 반드시 도착한다거나, 한 번만 도착한다거나, 순서대로 도착한다고 가정하지 마세요. 단조
증가하는 시퀀스 번호를 넣고 오래된 업데이트는 버리세요. 신뢰성 있는 스트림 데이터의 경우, 프로토콜이
큰 메시지를 의도적으로 나눠 보낸다면 CWIST의 시퀀스 헬퍼로 애플리케이션 수준에서 조각난 페이로드를
다시 조립할 수 있습니다.

### WebTransport와 raw 데이터그램 함께 쓰기

WebTransport에 필요한 HTTP Datagram(RFC 9297)을 양쪽이 모두 켜면, 그 연결의 모든 QUIC DATAGRAM
프레임은 quarter stream ID로 시작합니다. 그래서 일반 RFC 9221 페이로드는 같은 연결을 함께 쓸 수
없습니다. CWIST는 둘을 다음과 같이 분리합니다.

- 서버: `cwist_http3_set_datagram_conn_callback()`을 등록합니다. 이 콜백은 raw 페이로드를 연결과
  함께 받으므로 `cwist_http3_send_datagram(conn, ...)`으로 응답할 수 있습니다. WebTransport 세션
  데이터그램은 지금처럼 `cwist_http3_set_datagram_callback()`으로 전달됩니다.
- 클라이언트: 연결하기 전에 `cwist_http3_client_enable_datagram_channel(client, 1)`을 호출합니다.
  WebTransport를 켠 서버가 상대라면 첫 `cwist_http3_client_send_datagram()` 호출이 데이터그램
  채널을 엽니다. 이 채널은 `:protocol`이 `cwist-datagram`인 extended CONNECT 스트림이며, raw
  페이로드는 이 채널 위에서 HTTP Datagram으로 양방향 전달됩니다. HTTP Datagram을 켜지 않은 서버가
  상대라면 일반 DATAGRAM 프레임을 씁니다.

채널 토큰은 CWIST 전용입니다. HTTP Datagram을 켠 다른 서버는 이 토큰을 거부합니다. 이때 전송 호출은
상대가 잘못 해석할 프레임을 내보내지 않고 실패합니다.

## 3. 안전하게 운영하기

동시 스트림 수, 버퍼에 쌓인 바이트 수, 유휴 시간에 세션별 한도를 설정하세요. 지원하지 않는 CONNECT
경로는 세션을 할당하기 전에 거부하세요. 요청 식별자, 협상된 출처(origin), 종료 사유, 전송 에러는
로그로 남기되, 인증 정보나 애플리케이션 페이로드는 절대 로그에 남기지 마세요. 공개 리스너에서 켜기
전에 WebTransport 회귀 테스트로 핸들러를 검증하세요.
