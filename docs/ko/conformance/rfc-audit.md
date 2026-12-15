# RFC 적합성 감사

v4.4 릴리스 게이트(#1363, #1373)의 근거가 된 조항별 검토입니다. 각 행은 요구사항, CWIST가 그 요구사항을
충족하는 방식, 확인 방법을 적습니다. SHOULD나 MAY라고 표시하지 않은 요구사항은 MUST입니다. 자동화된
테스트 스위트는 push할 때마다 `scripts/ci/conformance.sh`에서 실행됩니다. "코드"는 구현을 읽어서 확인한
요구사항을 뜻합니다.

상태 표기는 다음과 같습니다. **준수**는 요구사항을 따른다는 뜻입니다. **수정됨**은 함께 적은 변경을
적용한 뒤에야 따르게 되었다는 뜻입니다. **해당 없음**은 그 기능을 제공하지 않는다는 뜻입니다.

2026-12-01에 dev에서 감사했습니다. 행에 해당하는 코드가 바뀌면 그 행을 다시 감사하세요.

## HTTP 시맨틱과 HTTP/1.1 (RFC 9110, 9111, 9112)

| 조항 | 요구사항 | 상태 | 확인 방법 |
|---|---|---|---|
| 9112 2.2 | request-line 앞의 빈 줄은 무시 | 준수 (#1352) | h1probe |
| 9112 2.2 | start-line과 첫 필드 사이의 공백은 거부하거나 무시 | 준수 (400) | h1probe |
| 9112 2.2 | 필드 값의 단독 CR은 거부하거나 치환 | 준수 | h1probe |
| 9112 3 | request-line 문법. 잘못된 버전 → 400 | 준수 | h1probe |
| 9112 3 | 잘못된 request-target(인코딩하지 않은 non-ASCII, 백슬래시, 잘못된 퍼센트 이스케이프)에는 400 (SHOULD) | 준수 | test_http, cwist-conformance h1-60, h1-75 |
| 9112 3 | 구현된 어떤 메서드보다 긴 메서드에는 501 (SHOULD) | 준수 | test_http, cwist-conformance h1-61 |
| 9110 2.5, 15.6.6 | HTTP/1.x는 1.1로 처리. 다른 메이저 버전 → 505 | 준수 (#1353, #1366) | h1probe |
| 9112 3.2 | HTTP/1.1에서 유효한 Host는 정확히 하나 | 준수 | h1probe |
| 9112 3.2.2 | absolute-form 대상이 Host보다 우선 | 준수 | h1probe |
| 9112 3.2.4 | asterisk-form은 OPTIONS에서만 허용 | 준수 | h1probe |
| 9112 5.1 | 필드 이름과 콜론 사이에 공백 금지 | 준수 | h1probe |
| 9112 5.2 | obs-fold는 거부하거나 SP로 치환 | 준수 (400) | h1probe |
| 9110 5.5 | 필드 값의 NUL은 거부 | 준수 | h1probe |
| 9112 6.1 | HTTP/1.0 요청의 Transfer-Encoding은 프레이밍 오류이므로 연결 종료 | 준수 | h1probe |
| 9112 6.1 | HTTP/1.0 클라이언트에는 chunked를 보내지 않음 | 준수 | h1probe, 코드 (`http.c` 시리얼라이저) |
| 9112 6.1, 6.3 | Content-Length와 Transfer-Encoding 동시 사용, chunked가 마지막이 아닌 경우, 알 수 없는 코딩 | 준수 (400 또는 501, 연결 종료) | h1probe |
| 9112 6.3 | 잘못되었거나 서로 충돌하는 Content-Length → 400 후 연결 종료 | 준수 | h1probe |
| 9112 7.1 | 청크 크기, 확장, 트레일러, 데이터 뒤의 CRLF | 준수 | h1probe |
| 9112 9.3 | HTTP/1.0은 keep-alive가 아니면 연결 종료. 파이프라인 응답은 순서대로 | 준수 | h1probe |
| 9112 9.6 | Connection: close는 응답 뒤에 연결을 종료 | 준수 | h1probe |
| 9110 5.3, 8.3 | Content-Type은 단일 값 필드. 서로 다른 값 두 개가 오면 400 | 준수 | test_http, cwist-conformance h1-70 |
| 9110 8.3 | 콘텐츠에는 Content-Type이 있어야 함 (SHOULD). 타입을 지정하지 않은 라우트 콘텐츠는 application/octet-stream | 준수 | test_dispatch_memory, cwist-conformance h1-79 |
| 9110 6.6.1 | 시계가 있는 서버는 모든 응답에 Date 포함 | 준수 | h1probe, REDbot |
| 9110 8.6 | 1xx와 204에는 Content-Length 없음 | 준수 | h1probe, 코드 |
| 9110 9.3.2 | HEAD는 GET과 같은 필드를 보내고 콘텐츠는 없음 | 준수 | h1probe, REDbot |
| 9110 9.3.7 | OPTIONS * | 준수 (#1356) | h1probe |
| 9110 10.1.1 | Expect: 100-continue (1.1에서만). 다른 expectation → 417 | 준수 (#1349) | h1probe |
| 9110 7.8 | Expect: 100-continue가 있는 Upgrade는 101보다 100을 먼저 보냄 | 준수 | test_http, cwist-conformance h1-59 |
| 9110 13.1, 13.2.2 | 전제 조건을 순서대로 평가. If-Match와 If-Unmodified-Since → 412. If-None-Match가 If-Modified-Since보다 우선. If-None-Match는 약한 비교. 잘못된 날짜는 무시 | 준수 (#1350) | 코드, REDbot, 수동 |
| 9110 13.1.5 | If-Range는 강한 비교 사용 | 준수 | 수동 |
| 9110 14.2 | 알 수 없는 range 단위는 무시. 충족할 수 없는 범위 → `Content-Range: bytes */len`과 함께 416 | 준수 | 수동, REDbot |
| 9110 15.3.5, 15.4.5 | 204와 304에는 콘텐츠 없음. 304는 ETag, Cache-Control, Date를 다시 보냄 | 준수 | 코드, 수동 |
| 9110 15.5.6 | 405는 Allow 포함 (동적 라우트, 정적 경로, WebSocket 라우트) | 준수 (#1355) | h1probe |
| 9110 15.5.22, 7.8 | 426은 Upgrade와 "upgrade" 연결 옵션 포함 | **수정됨** (이번 감사) | test_websocket |
| 9111 3.5 | 인증된 요청의 응답은 허용된 경우가 아니면 공유 캐시가 저장하지 않음 | **수정됨** (정적 파일의 기본 Cache-Control에서 `public` 제거, #1366) | REDbot, test_static_and_range |
| 9111 | 정적 파일과 에셋의 검증자, 신선도 | 준수 | REDbot |

## HTTP/2 (RFC 9113)와 HPACK (RFC 7541)

| 조항 | 요구사항 | 상태 | 확인 방법 |
|---|---|---|---|
| 9113 3.4 | 잘못된 preface → PROTOCOL_ERROR | 준수 (main의 #1366) | h2spec |
| 9113 3.4 | preface 뒤에는 SETTINGS. 그 밖의 프레임 → PROTOCOL_ERROR | **수정됨** (이번 감사) | h2probe |
| 9113 4.2 | SETTINGS_MAX_FRAME_SIZE를 넘는 프레임 → FRAME_SIZE_ERROR | 준수 | h2spec |
| 9113 4.3, 6.10 | 헤더 블록의 연속성. CONTINUATION 규칙 | 준수 | h2spec |
| 9113 5.1 | 스트림 상태, idle 스트림과 closed 스트림의 프레임 | 준수 | h2spec |
| 9113 5.1.2 | MAX_CONCURRENT_STREAMS를 넘는 스트림은 거부 | 준수 | h2probe |
| 9113 5.3.1 | 자기 자신에 대한 의존 → PROTOCOL_ERROR | 준수 | h2spec |
| 9113 6.5 | SETTINGS 문법, 값, ACK | 준수 | h2spec, 코드 |
| 9113 6.9.1 | 흐름 제어 윈도, 0 증분, 오버플로 | 준수 | h2spec, 코드 |
| 9113 6.9.2 | SETTINGS_INITIAL_WINDOW_SIZE 오버플로 → FLOW_CONTROL_ERROR | **수정됨** (#1372) | test_http2 |
| 9113 8.1 | 트레일러. END_STREAM 없는 두 번째 HEADERS는 malformed | 준수 | h2probe, h2spec |
| 9113 8.1.1 | Content-Length는 DATA와 일치해야 함 | 준수 | h2spec |
| 9113 8.2.1 | 이름은 소문자. 값의 앞뒤 공백과 CR, LF, NUL 금지 | 준수 | h2spec, h2probe |
| 9113 8.2.2 | 연결 전용 필드는 malformed. TE는 "trailers"만 허용. 응답에는 보내지 않음 | 준수 | h2spec, h2probe |
| 9113 8.2.3 | 나뉜 Cookie 필드는 "; "로 이어 붙여 애플리케이션에 전달 | **수정됨** (이번 감사) | h2probe |
| 9113 8.3.1 | 요청 의사 헤더. Host와 :authority의 관계 (SHOULD) | 준수 | h2spec, h2probe |
| 9113 8.1.1, 8.3.1 | 인코딩하지 않은 non-ASCII나 백슬래시가 있는 :path는 malformed (HTTP/1과 같은 옥텟 규칙) | 준수 | test_http, cwist-conformance h2-08 |
| 9113 8.3.2 | 응답 의사 헤더는 :status뿐 | 준수 | h2probe |
| 9113 8.4 | 클라이언트의 PUSH_PROMISE → PROTOCOL_ERROR. 푸시는 비활성 | 준수 | h2spec |
| 9113 9.2 | TLS 1.2 이상, h2에서는 AEAD 암호만 사용, 압축과 재협상 없음 | 준수 | 수동 (openssl s_client) |
| RFC 8441 3 | SETTINGS_ENABLE_CONNECT_PROTOCOL 없는 :protocol은 malformed | 준수 (extended CONNECT 미제공) | h2probe |
| 7541 2-6 | 디코더: 인덱스, 정수, Huffman 패딩과 EOS, 테이블 크기 갱신 | 준수 | h2spec (hpack) |
| 7541 4.2, 6.3 | 상대가 SETTINGS_HEADER_TABLE_SIZE를 낮추면 인코더가 테이블 크기 갱신을 보냄 | **수정됨** (이번 감사) | h2probe |

## HTTP/3 (RFC 9114), QPACK (RFC 9204), QUIC (RFC 9000, 9001, 9368)

QUIC 전송 계층과 QPACK은 lsquic(c4punks 포크)의 구현입니다. 아래 조항은 h3spec 0.1.15(86개 케이스, 보류
없음)로 확인하고, `src/net/http/http3.c`의 CWIST 계층을 읽어서 확인했습니다.

| 조항 | 요구사항 | 상태 | 확인 방법 |
|---|---|---|---|
| 9114 4.1.2 | malformed 요청 → 스트림 에러 H3_MESSAGE_ERROR | **수정됨** (#1366) | h3spec, test_http3 |
| 9114 4.1.2 | Content-Length는 본문과 일치해야 함 | 준수 | 코드, test_http3 |
| 9114 4.2 | 이름은 소문자. 연결 전용 필드는 malformed이며 보내지 않음 | 준수 | h3spec, 코드 |
| 9114 4.2.1 | 나뉜 Cookie 필드는 "; "로 이어 붙임 | **수정됨** (이번 감사) | 코드 (HTTP/2와 같은 헬퍼) |
| 9114 4.3 | 의사 헤더 규칙 | 준수 | h3spec |
| 9114 4.1.2, 4.3.1 | 인코딩하지 않은 non-ASCII나 백슬래시가 있는 :path는 malformed (HTTP/1과 같은 옥텟 규칙) | 준수 | test_http, cwist-conformance h3-44 |
| 9114 5.2 | GOAWAY id는 커질 수 없음 | **수정됨** (#1366, lsquic) | h3spec |
| 9114 6.2 | 단방향 스트림의 타입과 한도 | 준수 | h3spec |
| 9114 7.1, 7.2.4 | 프레임과 SETTINGS의 문법, 중복 | **수정됨** (#1366, lsquic) | h3spec |
| 9204 4 | 인코더 스트림과 디코더 스트림, 용량 한도 | 준수 | h3spec |
| 9000 7.5 | CRYPTO 버퍼 한도 | **수정됨** (#1366, lsquic) | h3spec |
| 9000 12.4 | 프레임 인코딩 에러, 프레임과 패킷 타입 규칙 | **수정됨** (#1366, lsquic) | h3spec |
| 9000 8.1 | 0-RTT를 잃지 않는 주소 검증 (Retry) | **수정됨** (#1369, lsquic) | h3spec |
| 9001 4.4, 6 | Finished 이후 클라이언트 TLS 메시지 없음 (KeyUpdate) | **수정됨** (#1366, lsquic) | h3spec |
| 9368 | 호환 버전 협상 (클라이언트) | **수정됨** (#1360, lsquic) | test_proxy (HTTP/3) |
| 9114 4.1 | 트레일러 섹션을 받아서 검사함. 트레일러의 의사 헤더나 연결 전용 필드는 H3_MESSAGE_ERROR. 트레일러 뒤의 DATA는 H3_FRAME_UNEXPECTED | **수정됨** (#1605) | cwist-conformance h3-22, h3-23, h3-26. test_http3_request_stream |
| 9114 4.1 | 헤더 섹션이 오기 전에 끝난 스트림은 H3_REQUEST_INCOMPLETE로 중단 (SHOULD) | **수정됨** (#1605) | cwist-conformance h3-25. test_http3_request_stream |
| 9114 4.4, RFC 9220 3 | 처리할 핸들러가 없는 CONNECT와 extended CONNECT는 FIN을 기다리지 않고 헤더 섹션에서 501로 응답 | **수정됨** (#1606) | cwist-conformance h3-18, h3-19. test_http3_request_stream |
| RFC 9297 2 | 데이터그램 시맨틱이 없는 열린 요청 스트림에 HTTP Datagram이 오면 그 스트림을 H3_DATAGRAM_ERROR로 중단 | 미해결: lsquic 4.13.0에 없는 HTTP Datagram 콜백이 필요함 (예상된 실패 h3wt-07) | cwist-conformance |
| 9114 7.1 | 스트림의 마지막 프레임이 잘렸으면 H3_FRAME_ERROR | 미해결: lsquic이 FIN으로 잘린 DATA 프레임을 검사하지 않음 (예상된 실패 h3-38) | cwist-conformance |
| 9114 7.2.4.1 | SETTINGS에 예약된 설정 식별자를 포함 (SHOULD) | 미해결: lsquic의 SETTINGS 작성 코드 (예상된 실패 h3-31) | cwist-conformance |
| 9114 4.2.2 | 응답 헤더 섹션은 상대의 SETTINGS_MAX_FIELD_SECTION_SIZE 이내 (SHOULD NOT exceed) | 미해결: lsquic이 상대의 값을 무시하고 전달하지도 않음 (예상된 실패 h3-41) | cwist-conformance |
| RFC 9297 2.1 | 아직 열리지 않은 스트림의 데이터그램은 버리거나 버퍼링. 스트림 한도를 넘으면 H3_ID_ERROR (SHOULD) | 열리지 않은 스트림의 경우는 통과함 (h3wt-03). 미해결: 스트림 한도를 넘으면 H3_DATAGRAM_ERROR로 연결이 닫힘 (예상된 실패 h3wt-04) | cwist-conformance |

## WebSocket (RFC 6455)

| 조항 | 요구사항 | 상태 | 확인 방법 |
|---|---|---|---|
| 4.2.1 | 핸드셰이크: GET, HTTP/1.1 이상, Host, Upgrade, Connection, 16바이트 키, 버전 13 | 준수 | test_websocket, 수동 |
| 4.2.2 | 지원하지 않는 버전 → Sec-WebSocket-Version과 함께 426. 요청하지 않은 서브프로토콜이나 확장은 보내지 않음 | 준수 | test_websocket, 수동 |
| 4.1 | 101 이전의 프레임은 거부 | 준수 (#1366) | test_websocket_app_modes |
| 5, 6, 7 | 프레이밍, 마스킹, 단편화, 제어 프레임, 종료 코드 | 준수 | Autobahn (라우트 여섯 개, TCP와 TLS) |
| 8.1 | 잘못된 UTF-8은 즉시 연결을 실패 처리 | **수정됨** (#1366) | Autobahn, 단위 테스트 |
| 9, RFC 7692 | 요청이 있으면 permessage-deflate 협상. 양방향, 단편화된 메시지, `no_context_takeover`, window-bits 파라미터, 압축 해제 후 64 MiB 상한 | 준수 (#1500) | Autobahn 12.*와 13.* (blocking과 reactor) |
| RFC 8441, 9220 | HTTP/2와 HTTP/3 위의 WebSocket | 해당 없음 (광고하지 않음) | h2probe |
