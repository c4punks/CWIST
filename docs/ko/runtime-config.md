# 런타임 설정

프레임워크가 읽는 `CWIST_*` 환경 변수를 모두 여기에 적습니다.
`scripts/ci/check_env_knobs.py`(`make env-check`, CI에서 실행)는 `src/`가
이 문서에 없는 변수를 읽거나, 이 문서에 있는 변수를 `src/`가 더 이상 읽지
않으면 실패합니다. 그래서 표가 빠짐없이 유지됩니다.

대부분의 변수는 처음 쓸 때 한 번 읽고 저장해 둡니다. 서비스 중에 바꾸지 말고
프로세스 시작 전(또는 `cwist_app_listen()` 전)에 설정하세요. 비어 있거나
형식이 잘못된 값은, 행에 따로 적지 않은 한 기본값으로 돌아갑니다.

## 상태

변수마다 상태가 하나씩 있습니다. 상태는 v4가 그 변수에 대해 무엇을 약속하는지
나타냅니다.

| 상태 | v4 시리즈 동안의 약속 |
|------|----------------------|
| `supported` | 이름과 의미를 유지합니다. v5 전에는 제거하거나 다른 뜻으로 바꾸지 않으며, `v4` 태그 이후 사라지면 CI 검사가 실패합니다. |
| `tuning` | 이름은 유지하지만, 엔진이 바뀌면서 효과와 기본값은 마이너 릴리스 사이에 바뀔 수 있습니다. 값에 의존하기 전에 측정하세요. |
| `diagnostic` | 디버깅 전용입니다. 출력 형식과 동작은 안정적이지 않으며 어느 릴리스에서든 바뀌거나 없어질 수 있습니다. |

## 프로세스와 서버 모드

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_WORKERS` | supported | 정수 또는 `auto` | 온라인 CPU마다 하나 | 이벤트 루프 전에 fork하는 워커 프로세스 수. |
| `CWIST_C1M_MODE` | supported | `0` 또는 `false`면 끔 | `1` | `1`은 CWIST reactor(C1M)로 서비스하고, `0`은 classic 스레드 풀을 고릅니다. |
| `CWIST_PROFILE` | supported | `default`, `performance`, `lowmem`, `lowlat` | `default` | 환경에 설정되지 않은 다른 변수를 채우는 프리셋입니다(명시한 값이 우선). `default`: `CWIST_C1M_MODE=1`, `CWIST_REACTOR_DRAIN_CHUNK=8`. `performance`: 여기에 `CWIST_MALLOC_ARENA_MAX=1`, `CWIST_HTTP_BATCH=64` 추가. `lowmem`: `CWIST_C1M_MODE=1`, `CWIST_MALLOC_ARENA_MAX=1`, `CWIST_WORKERS=2`. `lowlat`: `CWIST_C1M_MODE=0`. 모르는 값이면 경고하고 `default`를 씁니다. |
| `CWIST_DRAIN_TIMEOUT` | supported | 초, `0`–`3600` | `5` | 종료 시 앱을 해제하기 전에 처리 중인 요청을 기다리는 시간. 범위 밖 값은 stderr에 알리고 무시합니다. |
| `CWIST_REUSEPORT` | supported | `0` 또는 `false`면 끔 | 켜짐 | TCP와 UDP(HTTP/3) 리슨 소켓에 SO_REUSEPORT를 설정해 두 번째 프로세스가 같은 포트를 바인드할 수 있게 합니다(무중단 재시작, [무중단 재시작](deployment/zero-downtime-restart.md) 참조). 끄면 포트 충돌 시 bind()가 실패하지만, 워커 프로세스는 fork 후 포트를 다시 바인드하므로 `CWIST_WORKERS=1`이 필요합니다. |
| `CWIST_FD_LIMIT_TARGET` | supported | 0보다 큰 정수 | `1050000` | 서버가 시작할 때 스스로 올리는 열린 파일 soft limit(hard limit까지). [C1M 파일 한도](c1m-file-limits.md) 참고. |
| `CWIST_MALLOC_ARENA_MAX` | tuning | 0 이상 정수 | 설정 안 함(glibc 기본값) | glibc 전용: `mallopt(M_ARENA_MAX)`. `1`은 할당기 동시성을 조금 내주고 RSS를 크게 줄입니다. |
| `CWIST_MALLOC_TRIM_IDLE_SEC` | tuning | 초, `0`–`86400` | `30` | glibc 전용(그 외 libc에서는 동작 없음): 이벤트 없이 유휴 상태가 누적된 시간이 이 값에 도달하면 리액터가 이벤트 없는 wake에서 `malloc_trim(0)`을 호출해 glibc 아레나 상단의 여유 메모리를 OS에 반환합니다. 유휴 wake에서만 동작해 핫 패스 비용은 없습니다. 로드 라운드 후 워커당 중간값 약 1.2 MiB 절감. `0`이면 끕니다. |

## Classic 스레드 풀

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_WORKER_THREADS` | supported | 0보다 큰 정수 | CPU 코어 수 | 풀의 기본 스레드 수. |
| `CWIST_POOL_PREWARM` | supported | 정수 | 기본 풀 크기 | 기본 풀보다 클 때 시작 시 미리 만드는 스레드 수(풀 최대치까지). 연결이 몰릴 때 스레드 생성을 피합니다. |
| `CWIST_POOL_IDLE_TIMEOUT_MS` | supported | 밀리초, 0 이상 | `2000` | 기본 풀을 넘는 스레드가 놀다가 종료하기까지의 시간. `0`이면 남는 스레드를 계속 유지합니다. |

## HTTP/1.1

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_HTTP_KEEP_ALIVE_TIMEOUT` | supported | 초, 0보다 큼 | `15` | keep-alive 연결을 닫기 전 유휴 시간. |
| `CWIST_ASYNC_STASH_IDLE_SEC` | tuning | 초, 0 이상 | `10` | C1M async HTTP: keep-alive 연결의 큰 rbuf/obuf stash를 re-arm 시 4 KiB 바닥으로 축소하기 전에 용량이 필요 없었던 시간. 바쁜 연결은 용량을 유지해 요청마다 일어나는 축소→재확장 realloc을 없애고, 유휴 연결은 이 시간만큼 늦게 바닥에 수렴합니다. `0`이면 기존처럼 즉시 축소합니다. |
| `CWIST_HTTP_BATCH` | tuning | `1`–`1024` | `16` | 이벤트 루프 한 턴에 디스패치하는 파이프라인 요청 수. 나머지는 다음 턴에 이어집니다. |
| `CWIST_HTTP_YIELD_BATCH` | tuning | `1`–`1024` | `CWIST_HTTP_BATCH` | 연결이 reactor 큐로 양보하기 전에 한 배치 안에서 처리하는 요청 수. |
| `CWIST_USE_TCP_CORK` | tuning | 0보다 큰 정수 | 꺼짐 | Linux, 평문 HTTP/1.1: 소켓을 cork해서 헤더, 본문, 파일 바이트를 꽉 찬 세그먼트로 보냅니다. |
| `CWIST_TCP_CORK_BURST` | tuning | 바이트, 16384 이상 | `262144` | `CWIST_USE_TCP_CORK`를 켰을 때 파일 본문을 한꺼번에가 아니라 이 바이트마다 내보냅니다. |

## HTTPS

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_HTTPS_IDLE_TIMEOUT_MS` | supported | 밀리초, 0보다 큼 | `30000` | HTTPS 연결을 닫기 전 유휴 시간. |
| `CWIST_HTTPS_WRITE_TIMEOUT_MS` | supported | 밀리초, 0보다 큼 | `300000` | HTTPS 응답 하나를 모두 쓰는 데 허용하는 전체 시간. 30초 동안 전송 진전이 없거나 애플리케이션 또는 풀이 종료되면 쓰기를 중단합니다. |
| `CWIST_HTTPS_MAX_THREADS` | tuning | 정수, `1`–`2048` | `256` | 프로세스마다 HTTPS 워커 풀의 상한입니다. 풀은 HTTP 스레드 수로 시작하고, 대기 중인 TLS 연결이 쉬는 스레드보다 많아지면 스레드를 하나 더 띄웁니다. 그래서 멈춘 연결 하나가 다른 연결을 막지 못합니다. |
| `CWIST_HTTPS_PARK` | tuning | `0`/`false`면 끔 | 켜짐 | 유휴 TLS 연결이 풀 스레드를 붙잡지 않고 reactor에 대기합니다. |
| `CWIST_HTTPS_REACTOR` | tuning | `0`/`false`면 끔 | 켜짐 | 핸드셰이크가 끝난 HTTP/1.1 TLS 연결을 C1M reactor에서 처리합니다. HTTP/2는 기존 HTTPS 풀을 사용하며, 끄면 HTTP/1.1도 기존 풀 경로로 돌아갑니다. |
| `CWIST_HTTPS_HS_SHARDS` | tuning | `1`–`16` | CPU 코어 수, `4`–`16`으로 제한 | 핸드셰이크 샤드 수. 연결 폭주 튜닝용. |
| `CWIST_HTTPS_HANDSHAKE_MAX_MS` | supported | 밀리초 > 0 | `90000`(스톨 예산의 2배) | 디스패치 시점부터 재는 총 TLS 핸드셰이크 예산. 클라이언트가 계속 진행하는 동안 스톨 타임아웃은 갱신될 수 있지만 이 상한을 넘지는 못하므로, 스톨 구간마다 1바이터를 흘려보내는 상대가 연결을 무한히 붙잡을 수 없습니다. |
| `CWIST_TLS_SESS_CACHE_SIZE` | tuning | 정수, `0`–`1048576` | `1024` | BoringSSL 서버측 세션 캐시 상한(`SSL_CTX_sess_set_cache_size`)으로, 모든 서버 TLS 컨텍스트(HTTP/1.1, HTTP/2, HTTP/3)에 적용됩니다. 워커 프로세스당 TLS 1.2 세션 ID 보유량을 제한합니다. `0`이면 BoringSSL 기본값(제한 없음)을 씁니다. 세션 삽입 시에만 참조합니다. |

## HTTP/2

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_HTTP2_IDLE_TIMEOUT_MS` | supported | 밀리초, 0보다 큼 | `300000` | HTTP/2 연결을 닫기 전 유휴 시간. 진행이 있는 프레임만 이 시간을 다시 잽니다. PING, SETTINGS, PRIORITY, 빈 DATA, 알 수 없는 프레임과 열린 스트림이 없을 때의 WINDOW_UPDATE는 해당하지 않습니다. |
| `CWIST_HTTP2_STREAM_TIMEOUT_MS` | tuning | 밀리초, 0보다 큼 | `60000` | 요청 스트림이 본문의 다음 부분(또는 다음 CONTINUATION 프레임의 헤더 블록)을 기다릴 수 있는 시간. 넘기면 CANCEL로 스트림을 리셋합니다(헤더 블록이 멈추면 연결을 닫습니다). HTTP/1 본문 유휴 타임아웃에 해당합니다. |
| `CWIST_HTTP2_CONN_BODY_BUDGET` | tuning | 바이트, 0보다 큼 | `33554432` (32 MiB) | HTTP/2 연결 하나가 스트림들의 요청 본문으로 한꺼번에 버퍼에 담아 둘 수 있는 바이트 수. 이를 넘기게 하는 DATA를 받은 스트림은 REFUSED_STREAM으로 리셋합니다(클라이언트는 다시 시도할 수 있습니다). 스트림이 끝나면 그 바이트는 풀립니다. |
| `CWIST_HTTP2_GOAWAY_GRACE_MS` | supported | 밀리초, 0 이상 | `2000` | GOAWAY를 보낸 뒤 연결을 닫기까지의 시간. 클라이언트가 이미 시작한 스트림을 끝내고, GOAWAY와 엇갈린 요청은 깔끔하게 거절되게 합니다. 이 시간이 끝날 때 GOAWAY가 알린 스트림이 아직 진행 중이면, 클라이언트가 `CWIST_HTTP2_STREAM_TIMEOUT_MS` 안에 진행을 보이는 동안 그 스트림이 끝날 때까지 연결을 유지합니다(종료 중에는 이 시간이 끝난 뒤 최대 `CWIST_DRAIN_TIMEOUT`까지). |
| `CWIST_HTTP2_YIELD_US` | tuning | 마이크로초, 0 이상 | `250` | 바쁜 HTTP/2 연결이 스트림 사이에서 자리를 내주기 전까지 스레드를 잡고 있는 시간. TLS 연결은 HTTPS 풀 스레드를 기다리는 연결 뒤로 대기열에 다시 들어가고, 평문 h2c 연결은 CPU를 양보합니다. `0`이면 끕니다. |
| `CWIST_HTTP2_MAX_RST_BURST` | supported | 0보다 큰 정수 | `100` | 연결을 닫기 전에 클라이언트가 한꺼번에 보낼 수 있는 스트림 리셋 수(rapid reset 방어, CVE-2023-44487). |
| `CWIST_HTTP2_MAX_RST_RATE` | supported | 초당 리셋 수, 0보다 큼 | `100` | 그 리셋 예산이 다시 차는 속도. |
| `CWIST_HTTP2_MAX_CTRL_BURST` | tuning | 0보다 큰 정수 | `1000` | ENHANCE_YOUR_CALM으로 연결을 닫기 전에 클라이언트가 한꺼번에 보낼 수 있는 SETTINGS, WINDOW_UPDATE, PRIORITY, 빈 DATA 프레임 수(제어 프레임 폭주 방어, CVE-2019-9515 / CVE-2019-9518). 서버가 DATA 프레임을 하나 보낼 때마다 한 개씩 늘어납니다. |
| `CWIST_HTTP2_MAX_CTRL_RATE` | tuning | 초당 프레임 수, 0보다 큼 | `1000` | 그 제어 프레임 예산이 다시 차는 속도. |
| `CWIST_H2_BATCH_BYTES` | tuning | 바이트, 4096 이상 | `65536` | 보낼 프레임을 모았다가 이만큼 쌓이면(또는 블로킹 대기 전에) 한 번에 씁니다. |
| `CWIST_GRPC_STREAM_QUEUE_BYTES` | tuning | 바이트, 0보다 큼 | `16777216` | 스트리밍 gRPC 호출이 읽지 않은 채로 보관할 수 있는 디코딩된(gzip 해제 후) 요청 바이트 수. 대기열이 비어 있으면 메시지 하나는 항상 받습니다. 이 상한이나 대기 메시지 4096개를 넘으면 호출이 RESOURCE_EXHAUSTED로 실패합니다. 프로세스당 한 번 읽습니다. |

## HTTP/3

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_H3_NO_GSO` | tuning | `1` | 꺼짐 | Linux: QUIC 데이터그램을 UDP GSO로 묶지 않고 하나씩 보냅니다. |
| `CWIST_H3_MAX_UNI_STREAMS` | tuning | 정수, `3`–`100` | `3` | HTTP/3 클라이언트가 열 수 있는 단방향 스트림 수입니다. 클라이언트에는 세 개(control, QPACK encoder·decoder)가 필요하며, 더 큰 값을 주면 적합성 검사 도구가 스트림을 더 열어 서버의 거절 동작을 확인할 수 있습니다. 서버 루프가 시작할 때 읽습니다. |
| `CWIST_H3_DEBUG` | diagnostic | 설정 | 설정 안 함 | lsquic 자체 로그를 stderr로 보냅니다(CONNECTION_CLOSE 코드 등). 서버 루프가 시작할 때 읽습니다. |

## WebSocket

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_WS_ALLOWED_ORIGINS` | supported | 쉼표로 구분한 origin, `same-origin`, `*` | 설정 안 함 | 자체 목록이 없는 모든 WebSocket 업그레이드에 적용하는 Origin 허용 목록입니다. `cwist_app_ws_allow_origins()`를 지정하지 않은 app 라우트, graphql-ws, 그리고 `cwist_websocket_upgrade()`, `cwist_websocket_upgrade_response()`, 목록에 `NULL`을 넘긴 `_ex()` 함수가 대상입니다. 다른 origin에서 온 핸드셰이크는 403을 받고, `Origin`이 없는 핸드셰이크도 목록에 `*`가 없으면 403을 받습니다. `*`는 모든 origin을 허용합니다. 설정하지 않으면 `Origin`이 있는 핸드셰이크는 same-origin이어야 합니다. 즉 scheme이 요청과 같아야 하는데 TLS 연결이면 `https`, 아니면 `http`입니다. 또 호스트와 포트가 `Host`와 같아야 하며, 포트를 생략하면 scheme의 기본 포트로 봅니다. `X-Forwarded-Proto`는 신뢰하지 않으므로 TLS를 종료하는 프록시 뒤에서는 페이지의 origin을 이 변수나 `cwist_app_ws_allow_origins()`에 등록해야 합니다. `Origin`이 없는 핸드셰이크는 브라우저가 아닌 클라이언트이므로 받아들입니다. 프로세스당 한 번 읽습니다. |
| `CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC` | supported | 초, 0 이상 | `300` | async(reactor) WebSocket을 닫기 전 유휴 시간. `0`이면 유휴 소켓을 닫지 않습니다. |
| `CWIST_WS_ASYNC_MAX_PARKED_BYTES` | tuning | 0보다 큰 정수 | `16777226` | async WebSocket 연결별 미전송 대기 바이트 상한. 새 프레임은 이 상한을 넘는 대신 backpressure를 반환합니다. |
| `CWIST_WS_MAX_INFLATED_BYTES` | tuning | 0보다 큰 정수 | `4194304` | permessage-deflate(RFC 7692) 메시지 하나의 압축 해제 후 최대 크기(blocking과 async 모두). 이보다 큰 메시지는 1009로 연결을 닫습니다. 압축되지 않은 메시지 상한도 함께 적용됩니다. 프로세스당 한 번 읽습니다. |
| `CWIST_WS_DEFLATE` | supported | `0`, `false`, `off`, `no`는 끔 | 켬 | 모든 WebSocket 업그레이드의 permessage-deflate(RFC 7692). 끄면 제안을 거절하고 메시지를 압축하지 않습니다. 라우트 하나만 끄려면 `cwist_app_ws_set_deflate()`를 쓰세요. 프로세스당 한 번 읽습니다. |
| `CWIST_WS_DEFLATE_MIN_BYTES` | tuning | 0 이상의 정수 | `128` | permessage-deflate가 협상된 연결에서 이보다 짧은 메시지와 압축해도 작아지지 않는 메시지는 압축하지 않고(RSV1 0) 보냅니다. 프로세스당 한 번 읽습니다. |
| `CWIST_WS_IDLE_TIMEOUT_SEC` | supported | 초, 0 이상 | `300` | blocking WebSocket(`cwist_websocket_receive()`, `cwist_app_ws()`): 상대에게서 1바이트도 받지 못한 채 읽기가 기다리는 시간. 지나면 Close 1001을 보내고 NULL을 반환합니다. `0`이면 무기한 기다립니다. 프로세스당 한 번 읽습니다. |
| `CWIST_WS_PING_INTERVAL_SEC` | supported | 초, 0 이상 | `60` | keepalive Ping 간격입니다. blocking WebSocket은 읽기를 기다리는 동안 이 시간만큼 트래픽이 없으면 Ping을 보냅니다. async(reactor) WebSocket은 이 시간 동안 아무것도 받지 못한 연결에 유휴 연결 정리 작업이 Ping을 보내며, 늦어도 간격의 1.5배 안에 나갑니다. 살아 있는 상대가 보낸 Pong 덕분에 연결은 유휴 제한에 걸리지 않고, 이 Pong은 내부에서 처리되어 핸들러나 `on_message`로 전달되지 않습니다. 보낸 Ping은 활동으로 치지 않으므로 응답하지 않는 상대는 유휴 제한에 따라 닫힙니다. `0`이면 Ping을 보내지 않습니다. 프로세스당 한 번 읽습니다. |
| `CWIST_WS_SEND_TIMEOUT_SEC` | supported | 초, 0 이상 | `30` | TCP 위의 blocking WebSocket: 이 시간 동안 진행이 없는 전송은 실패하고 연결을 닫힌 것으로 표시합니다. `0`이면 무기한 기다립니다. wss 전송은 HTTPS 쓰기 제한을 따릅니다. 프로세스당 한 번 읽습니다. |

## Reactor

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_REACTOR_BACKEND` | tuning | `epoll` | io_uring | Linux: A/B 측정용으로 epoll 백엔드를 강제합니다. |
| `CWIST_RX_URING` | tuning | `0`이면 끔 | 켜짐 | POLL + `recv` 대신 `IORING_OP_RECV`로 받습니다. |
| `CWIST_ACCEPT_URING` | tuning | `0`이면 끔 | 켜짐 | one-shot POLL + `accept4` 반복 대신 multishot `IORING_OP_ACCEPT` 하나로 새 연결을 받습니다. multishot accept를 지원하지 않는 커널은 조용히 poll 경로로 돌아갑니다. |
| `CWIST_RX_EPOLL` | tuning | `0`이면 끔 | 켜짐 | epoll reactor(io_uring ring이 없거나 `CWIST_REACTOR_BACKEND=epoll`)에서 keep-alive 연결을 edge-triggered로 등록해 둔 채 reactor가 직접 받습니다. 요청마다 `epoll_ctl`로 one-shot poll을 다시 거는 대신입니다. |
| `CWIST_REACTOR_DRAIN_CHUNK` | tuning | 0 이상 정수 | `8` (`CWIST_PROFILE`이 설정, 없으면 `64`) | 게시된 작업을 비우는 사이에 처리하는 연결 콜백 수. 모든 reactor 백엔드(io_uring, epoll, kqueue)에 적용됩니다. `0`이면 묶음 중간의 비우기를 끕니다(기존 동작). [협력적 큐잉](cooperative-queuing.md) 참고. |
| `CWIST_REACTOR_ROUND_BUDGET_US` | tuning | 마이크로초, 0 이상 | `2000` | reactor 라운드가 이 시간을 넘기면, 대기 중인 re-arm을 라운드 끝이 아니라 콜백 64개마다 커널에 넘깁니다. 라운드는 끝까지 실행됩니다. `0`이면 한도를 끕니다. |
| `CWIST_REACTOR_CQ_GRACE_NS` | tuning | 나노초, 0 이상 | `20000` | 커널에서 잠들기 전에 completion ring을 확인하며 도는 시간. `0`이면 돌지 않습니다. |

## 애플리케이션

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_COMPRESS_BROTLI_QUALITY` | tuning | `0`-`11` | `5` | 압축 미들웨어가 응답 본문에 쓰는 Brotli quality. 값이 클수록 요청 스레드에서 응답마다 CPU를 훨씬 많이 씁니다(11이 라이브러리 최댓값). 프로세스당 한 번 읽습니다. |
| `CWIST_STATIC_CACHE_MAX_FILE` | tuning | 바이트, 0 이상 | `8388608` | 정적 파일 메모리 캐시에 복사하는 가장 큰 파일 크기. 이보다 큰 파일은 시작할 때 읽지 않고 요청마다 디스크에서 스트리밍합니다. 프로세스당 한 번 읽습니다. |
| `CWIST_PROXY_CONNECT_MAX_TUNNELS` | tuning | `1`-`65536` | `256` | 리버스 프록시 프로세스 하나가 열어 두는 원시 릴레이 터널(CONNECT와 WebSocket 패스스루) 수. 넘으면 새 요청은 업스트림에 연결하기 전에 503으로 거절됩니다. 프로세스당 한 번 읽습니다. |

## Redis

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_REDIS_ALLOW_INSECURE_AUTH` | supported | `1`이면 허용 | 설정 안 함 | 루프백이 아닌 Redis 피어에 평문 AUTH를 허용합니다. 신뢰할 수 있는 터널이 연결을 보호하는 경우에만 설정하며, 루프백 AUTH에는 필요하지 않습니다. |

## 진단

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_ASYNC_DEBUG` | diagnostic | 설정 | 설정 안 함 | C1M async 경로와 reactor의 드문 실패(rearm, submit, SQ 가득 참)를 stderr에 기록합니다. 정상 동작에서는 출력이 없습니다. |
| `CWIST_ASYNC_STRICT` | diagnostic | `1` | 설정 안 함 | 지연 응답 오용 시 경고 한 번 대신 abort합니다(core를 남김). |
| `CWIST_LATENCY_PROBE` | diagnostic | `1` | 설정 안 함 | reactor마다 arm-to-dispatch와 콜백 시간 히스토그램을 기록하고, reactor가 해제될 때 stderr에 출력합니다(issue #166). |
