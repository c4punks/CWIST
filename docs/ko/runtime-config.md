# 런타임 설정

프레임워크가 읽는 `CWIST_*` 환경 변수는 모두 이 문서에 있습니다.
`scripts/ci/check_env_knobs.py`(`make env-check`, CI에서 실행)는 `src/`가 이 문서에 없는 변수를
읽거나, 이 문서에 있는 변수를 `src/`가 더는 읽지 않으면 실패합니다. 그래서 표는 항상 빠짐없이
유지됩니다.

대부분의 변수는 처음 사용할 때 한 번 읽어서 캐시합니다. 서비스 중에 바꾸지 말고 프로세스를 시작하기
전이나 `cwist_app_listen()`을 호출하기 전에 설정하세요. 값이 비어 있거나 형식이 잘못되면, 해당
행에 다른 설명이 없는 한 기본값으로 폴백합니다.

## 상태

변수마다 상태가 하나씩 있습니다. 상태는 v4가 그 변수에 무엇을 약속하는지 나타냅니다.

| 상태 | v4 시리즈에서 지키는 약속 |
|------|---------------------------|
| `supported` | 이름과 의미를 유지합니다. supported 변수는 v5 전에는 제거하지도, 다른 용도로 바꾸지도 않습니다. `v4` 태그 이후에 사라지면 CI 검사가 실패합니다. |
| `tuning` | 이름은 유지하지만, 엔진이 바뀌면 효과와 기본값은 마이너 릴리스 사이에 달라질 수 있습니다. 특정 값에 의존하기 전에 직접 측정하세요. |
| `diagnostic` | 디버깅 전용입니다. 출력 형식과 동작은 안정적이지 않으며, 어느 릴리스에서든 바뀌거나 없어질 수 있습니다. |

## 프로세스와 서버 모드

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_WORKERS` | supported | 양의 정수 또는 `auto` | CPU당 하나 | 이벤트 루프에 들어가기 전에 fork하는 워커 프로세스 수. |
| `CWIST_C1M_MODE` | supported | `0` 또는 `false`면 끔 | `1` | `1`이면 CWIST 리액터(C1M)로 서비스하고, `0`이면 classic 스레드 풀을 선택합니다. |
| `CWIST_PROFILE` | supported | `default`, `performance`, `lowmem`, `lowlat` | `default` | 환경에서 설정하지 않은 다른 변수를 채워 주는 프리셋입니다(명시한 값이 우선). `default`: `CWIST_C1M_MODE=1`, `CWIST_REACTOR_DRAIN_CHUNK=8`. `performance`: 여기에 `CWIST_MALLOC_ARENA_MAX=1`, `CWIST_HTTP_BATCH=64`를 추가. `lowmem`: `CWIST_C1M_MODE=1`, `CWIST_MALLOC_ARENA_MAX=1`, `CWIST_WORKERS=2`. `lowlat`: `CWIST_C1M_MODE=0`. 알 수 없는 값이면 경고를 내고 `default`를 씁니다. |
| `CWIST_DRAIN_TIMEOUT` | supported | 초, `0`~`3600` | `5` | 종료할 때 앱을 destroy하기 전에 처리 중인 요청을 기다리는 시간. 범위를 벗어난 값은 stderr에 알리고 무시합니다. |
| `CWIST_REUSEPORT` | supported | `0` 또는 `false`면 끔 | 켜짐 | TCP와 UDP(HTTP/3) 리슨 소켓에 SO_REUSEPORT를 설정합니다. 그러면 두 번째 프로세스가 같은 포트에 바인드할 수 있어 무중단 재시작이 가능합니다. [무중단 재시작](deployment/zero-downtime-restart.md)을 참고하세요. 끄면 포트가 충돌할 때 bind()가 실패하는 동작으로 돌아갑니다. 다만 워커 프로세스는 fork 후에 포트를 다시 바인드하므로 `CWIST_WORKERS=1`이어야 합니다. |
| `CWIST_FD_LIMIT_TARGET` | supported | 0보다 큰 정수 | `1050000` | 서버가 시작할 때 스스로 올리는 열린 파일 소프트 한도(하드 한도까지만). [C1M 파일 한도](c1m-file-limits.md)를 참고하세요. |
| `CWIST_MALLOC_ARENA_MAX` | tuning | 0 이상의 정수 | 미설정(glibc 기본값) | glibc 전용: `mallopt(M_ARENA_MAX)`. `1`로 두면 할당자 동시성을 조금 내주는 대신 RSS가 크게 줄어듭니다. |
| `CWIST_MALLOC_TRIM_IDLE_SEC` | tuning | 초, `0`~`86400` | `30` | glibc 전용(다른 환경에서는 아무 동작도 하지 않음): 이벤트 없는 리액터 유휴 시간이 누적으로 이 값에 이르면, 리액터가 이벤트가 0개인 웨이크업에서 `malloc_trim(0)`을 호출해 아레나 상단의 빈 메모리를 OS에 돌려줍니다. 유휴 웨이크업에서만 실행하므로 핫 패스에는 비용이 없습니다. 부하 라운드 한 번 뒤에 워커당 중앙값 약 1.2 MiB를 돌려준 것으로 측정됐습니다. `0`이면 trim을 끕니다. |

`CWIST_WORKERS`의 CPU 수는 Linux에서는 프로세스 affinity 마스크에 포함된 CPU 수이고,
그 외 시스템에서는 시스템 CPU 수입니다. 양의 정수도 `auto`도 아닌 값을 주면 워커는
하나입니다.

## Classic 스레드 풀

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_WORKER_THREADS` | supported | 0보다 큰 정수 | CPU 코어 수 | 풀의 기본 스레드 수. |
| `CWIST_POOL_PREWARM` | supported | 정수 | 기본 풀 크기 | 시작할 때 만드는 스레드 수. 기본 풀보다 클 때만 적용되며 풀 최댓값을 넘지 않습니다. 연결이 늘어나는 도중에 스레드를 만들지 않아도 됩니다. |
| `CWIST_POOL_IDLE_TIMEOUT_MS` | supported | 밀리초, 0 이상 | `2000` | 기본 풀을 넘는 스레드가 유휴 상태로 있다가 종료하기까지의 시간. `0`이면 여분의 스레드를 계속 유지합니다. |

## HTTP/1.1

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_HTTP_KEEP_ALIVE_TIMEOUT` | supported | 초, 0보다 큼 | `15` | keep-alive 연결을 닫기까지의 유휴 시간. C1M 모드에서는 워커별 스윕이 타임아웃의 절반 주기(1~30초)로 돌면서 아무것도 보내지 않은 연결을 닫습니다. 그래서 최악의 경우 닫히기까지 걸리는 시간은 타임아웃의 약 1.5배입니다. |
| `CWIST_ASYNC_STASH_IDLE_SEC` | tuning | 초, 0 이상 | `10` | C1M async HTTP: 지나치게 커진 keep-alive rbuf, obuf stash가 이 시간 동안 필요 없는 상태로 있어야 re-arm 시점에 4 KiB 하한 쪽으로 줄입니다. 바쁜 연결은 용량을 유지하므로 요청마다 줄였다가 다시 늘리는 realloc이 없습니다. 유휴 연결은 이 시간만큼 늦어질 뿐 결국 하한으로 수렴합니다. `0`이면 기존처럼 즉시 줄입니다. |
| `CWIST_HTTP_BATCH` | tuning | `1`~`1024` | `16` | 이벤트 루프 한 턴에 디스패치하는 파이프라인 요청 수. 나머지는 다음 턴에 이어서 처리합니다. |
| `CWIST_HTTP_YIELD_BATCH` | tuning | `1`~`1024` | `CWIST_HTTP_BATCH` | 연결이 리액터 큐에 차례를 양보하기 전에 한 배치 안에서 처리하는 요청 수. |
| `CWIST_USE_TCP_CORK` | tuning | 0보다 큰 정수 | 꺼짐 | Linux, 평문 HTTP/1.1: 소켓을 cork해서 헤더, 본문, 파일 바이트를 꽉 채운 세그먼트로 내보냅니다. |
| `CWIST_TCP_CORK_BURST` | tuning | 바이트, 16384 이상 | `262144` | `CWIST_USE_TCP_CORK`를 켰을 때, 파일 본문을 한 덩어리로 보내지 않고 이 바이트 수마다 플러시합니다. |

## HTTPS

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_HTTPS_IDLE_TIMEOUT_MS` | supported | 밀리초, 0보다 큼 | `30000` | HTTPS 연결을 닫기까지의 유휴 시간. |
| `CWIST_HTTPS_WRITE_TIMEOUT_MS` | supported | 밀리초, 0보다 큼 | `300000` | HTTPS 응답 하나를 전부 쓰는 데 허용하는 총 시간. 30초 동안 진행이 없거나 애플리케이션 또는 풀이 종료 중일 때도 쓰기를 중단합니다. |
| `CWIST_HTTPS_MAX_THREADS` | tuning | 정수, `1`~`2048` | `256` | 프로세스별 HTTPS 워커 풀의 상한. 풀은 HTTP 스레드 수로 시작하고, 큐에서 기다리는 연결이 유휴 스레드보다 많아지면 스레드를 하나 더 시작합니다. 그래서 멈춘 연결 하나가 다른 연결을 막지 못합니다. 이 풀은 TLS 연결과 평문 HTTP/2(h2c) 연결을 처리합니다. |
| `CWIST_HTTPS_PARK` | tuning | `0` 또는 `false`면 끔 | 켜짐 | 유휴 TLS 연결과 h2c 연결이 풀 스레드를 붙잡지 않도록 리액터에 park합니다. HTTP/2 연결은 프레임, 헤더 블록, 요청 본문의 나머지를 기다리는 동안에도 park하고, SSE 스트림(`cwist_sse_stream_open()`)의 이벤트 사이에도 park합니다. 스레드가 필요한 다른 스트림이 열려 있으면 스레드를 계속 사용합니다. park된 연결은 타임아웃이 끝난 것을 최대 대기 시간의 1/16에 0.2초를 더한 만큼 늦게 알아차리며, 그 뒤에 비어 있는 풀 스레드가 필요합니다. |
| `CWIST_HTTPS_REACTOR` | tuning | `0` 또는 `false`면 끔 | 켜짐 | 수립이 끝난 HTTP/1.1 TLS 연결을 C1M 리액터에서 처리합니다. HTTP/2는 HTTPS 풀에 그대로 남으며, 끄면 HTTP/1.1도 풀로 돌아갑니다. |
| `CWIST_HTTPS_HS_SHARDS` | tuning | `1`~`16` | CPU 코어 수, `4`~`16` 범위로 제한 | 핸드셰이크 샤드 수. 연결 버스트 튜닝용입니다. |
| `CWIST_HTTPS_HANDSHAKE_MAX_MS` | supported | 밀리초, 0보다 큼 | `90000`(스톨 예산의 두 배) | 디스패치 시점부터 재는 TLS 핸드셰이크 총 예산. 클라이언트가 계속 진행하는 동안에는 스톨별 데드라인을 갱신할 수 있지만 이 상한을 넘지는 못합니다. 그래서 스톨 윈도마다 1바이트씩만 흘려보내는 상대가 연결을 끝없이 붙잡아 둘 수 없습니다. |
| `CWIST_TLS_SESS_CACHE_SIZE` | tuning | 정수, `0`~`1048576` | `1024` | BoringSSL 서버 측 세션 캐시의 상한(`SSL_CTX_sess_set_cache_size`). 모든 서버 TLS 컨텍스트(HTTP/1.1, HTTP/2, HTTP/3)에 적용합니다. 워커 프로세스당 보관하는 TLS 1.2 세션 ID 수를 제한합니다. `0`이면 BoringSSL 기본값(상한 없음)을 그대로 둡니다. 세션을 삽입할 때만 참조합니다. |

## HTTP/2

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_HTTP2_IDLE_TIMEOUT_MS` | supported | 밀리초, 0보다 큼 | `300000` | HTTP/2 연결을 닫기까지의 유휴 시간. 진행을 만들어 내는 프레임만 이 시간을 초기화합니다. PING, SETTINGS, PRIORITY, 빈 DATA, 알 수 없는 프레임은 초기화하지 않고, 열린 스트림이 없을 때의 WINDOW_UPDATE도 마찬가지입니다. SSE 스트림이 열려 있어도 주고받는 데이터가 없으면 연결은 유지되지 않습니다. 이벤트 간격이 더 길어질 수 있는 애플리케이션은 이 시간보다 짧은 간격으로 `cwist_sse_stream_comment()`를 호출해야 합니다. 기본값이라면 240초마다 호출하는 것이 한 예입니다. 아직 다 도착하지 않은 프레임에도 같은 시간이 적용됩니다. 이 시간 안에 프레임의 끝도, 그 프레임의 다음 1 KiB도 도착하지 않으면 연결을 닫습니다. |
| `CWIST_HTTP2_STREAM_TIMEOUT_MS` | tuning | 밀리초, 0보다 큼 | `60000` | 요청 스트림이 본문의 다음 부분을 기다릴 수 있는 시간이며, 헤더 블록이 다음 CONTINUATION 프레임을 기다리는 시간에도 적용됩니다. 넘기면 CANCEL로 스트림을 리셋하고, 헤더 블록이 멈춘 경우에는 연결을 닫습니다. 본문의 일부가 도착할 때마다 이 시간을 다시 재므로, 업로드 전체의 시간을 제한하지는 않습니다. HTTP/1의 본문 유휴 타임아웃에 대응하는 HTTP/2 설정입니다. 프레임이 아직 도착하는 중이면 대신 `CWIST_HTTP2_IDLE_TIMEOUT_MS`가 적용됩니다. |
| `CWIST_HTTP2_CONN_BODY_BUDGET` | tuning | 바이트, 0보다 큼 | `33554432` (32 MiB) | HTTP/2 연결 하나가 자기 스트림들의 요청 본문으로 한꺼번에 버퍼에 담아 둘 수 있는 바이트 수. 이 본문 바이트만 연결마다 따로 셉니다. 연결이 쓰는 메모리 전체를 제한하지는 않으며, 프로세스의 모든 연결을 합친 한도는 없습니다. 한도에 들어가지 않는 업로드는 같은 연결의 다른 요청이 끝날 때까지 스트림 윈도가 닫힌 채 기다립니다. 그래도 한도를 넘는 DATA가 오면 그 스트림을 REFUSED_STREAM으로 리셋하며, 클라이언트는 재시도할 수 있습니다. 윈도를 지키는 클라이언트라면 이 값이 약 17 MiB보다 작을 때만 겪습니다. `content-length`가 이 한도나 본문 한도 10 MiB를 넘으면 본문을 받기 전에 거부합니다. 스트림이 끝나면 해당 바이트를 반환합니다. |
| `CWIST_HTTP2_GOAWAY_GRACE_MS` | supported | 밀리초, 0 이상 | `2000` | GOAWAY를 보낸 뒤 연결을 닫기까지의 시간. 이 시간 덕분에 클라이언트는 이미 시작한 스트림을 끝낼 수 있고, GOAWAY와 엇갈려 들어온 요청은 깔끔하게 거절됩니다. GOAWAY가 알린 스트림이 이 시간이 끝날 때까지 처리 중이면, 그 스트림이 끝날 때까지 연결을 열어 둡니다. 단, 클라이언트가 `CWIST_HTTP2_STREAM_TIMEOUT_MS` 안에 계속 진행해야 하고, 종료 중에는 유예 시간이 끝난 뒤 최대 `CWIST_DRAIN_TIMEOUT`까지만 기다립니다. 아직 도착하는 중인 프레임은 `CWIST_HTTP2_IDLE_TIMEOUT_MS`가 끝내기 전까지 진행으로 봅니다. 그런 스트림이 없으면 프레임이 도착하는 중이라도 이 시간이 끝날 때 연결을 닫습니다. 종료할 때 유휴 상태로 park된 연결은 GOAWAY를 받고 바로 닫힙니다. |
| `CWIST_HTTP2_YIELD_US` | tuning | 마이크로초, 0 이상 | `250` | 바쁜 HTTP/2 연결이 자리를 비켜 주기 전까지 스레드를 잡고 있는 시간. 자리를 비키는 시점은 스레드가 필요한 스트림이 없을 때, 즉 열린 스트림이 없거나 열린 스트림이 모두 라우트 핸들러, SSE 이벤트, 요청의 나머지 부분 중 하나를 기다리고 있을 때입니다. HTTPS 풀이 처리하는 연결(TLS 또는 h2c)은 풀 스레드를 기다리는 연결들 뒤로 다시 큐에 들어가고, 전용 스레드에서 처리하는 연결은 CPU를 양보합니다. `0`이면 이 동작을 끕니다. |
| `CWIST_HTTP2_HANDLER_THREADS` | tuning | 정수, `1`~`2048` | `256` | 프로세스별 HTTP/2 라우트 핸들러 풀의 상한. HTTP/2 요청의 라우트 핸들러는 연결의 프레임을 읽고 쓰는 스레드가 아니라 이 풀에서 실행됩니다. 그래서 느린 핸들러가 같은 연결의 다른 스트림이나 PING, WINDOW_UPDATE를 막지 못합니다. 큐에서 기다리는 핸들러 호출이 유휴 스레드보다 많아지면 풀이 스레드를 하나 더 시작합니다. |
| `CWIST_HTTP2_CONN_HANDLERS` | tuning | 정수, `1`~`100` | `16` | HTTP/2 연결 하나가 동시에 실행 중이거나 핸들러 풀의 큐에 넣어 둘 수 있는 라우트 핸들러 수. 그 연결에서 수신이 끝난 나머지 요청은 핸들러 하나가 반환할 때까지 순서대로 기다립니다. 그래서 클라이언트 하나가 핸들러 풀 전체를 차지하지 못합니다. |
| `CWIST_HTTP2_MAX_RST_BURST` | supported | 0보다 큰 정수 | `100` | 클라이언트가 한꺼번에 보낼 수 있는 스트림 리셋 수. 넘으면 연결을 닫습니다(rapid reset 방어, CVE-2023-44487). |
| `CWIST_HTTP2_MAX_RST_RATE` | supported | 초당 리셋 수, 0보다 큼 | `100` | 위 리셋 예산이 다시 채워지는 속도. |
| `CWIST_HTTP2_MAX_CTRL_BURST` | tuning | 0보다 큰 정수 | `1000` | 클라이언트가 한꺼번에 보낼 수 있는 SETTINGS, WINDOW_UPDATE, PRIORITY, 빈 DATA 프레임 수. 넘으면 ENHANCE_YOUR_CALM으로 연결을 닫습니다(제어 프레임 플러드 방어, CVE-2019-9515, CVE-2019-9518). 서버가 보낸 DATA는 WINDOW_UPDATE에만 쓰는 별도 크레딧을 쌓습니다. DATA 프레임마다 두 개, 1 KiB마다 한 개입니다. |
| `CWIST_HTTP2_MAX_CTRL_RATE` | tuning | 초당 프레임 수, 0보다 큼 | `1000` | 위 제어 프레임 예산이 다시 채워지는 속도. |
| `CWIST_HTTP2_ENABLE_CONNECT_PROTOCOL` | supported | `0` 또는 `1` | `0` | `1`이면 서버 SETTINGS에 RFC 8441 Extended CONNECT(`SETTINGS_ENABLE_CONNECT_PROTOCOL = 1`)를 광고하고 `CONNECT` 요청의 `:protocol`을 허용합니다. 애플리케이션이 `:protocol`을 직접 처리할 때만 켜세요. `cwist_app_ws()` 라우트는 HTTP/1.1에서만 WebSocket을 제공하는데, 이 설정을 본 브라우저는 `wss://`를 HTTP/2로 열 수 있습니다. `0`이면 `:protocol`을 `PROTOCOL_ERROR`로 거부합니다. |
| `CWIST_H2_BATCH_BYTES` | tuning | 바이트, 4096 이상 | `65536` | 나가는 프레임을 모아 두었다가 대기 중인 바이트가 이만큼 쌓이면 한 번에 씁니다. 블로킹 대기에 들어가기 전에도 씁니다. |
| `CWIST_GRPC_STREAM_QUEUE_BYTES` | tuning | 바이트, 0보다 큼 | `16777216` | 스트리밍 gRPC 호출이 읽지 않은 채 들고 있을 수 있는 요청 바이트 수. 디코딩하고 gzip까지 푼 뒤의 크기입니다. 큐가 비어 있으면 메시지 하나는 항상 받습니다. 이 한도를 넘거나 큐에 쌓인 메시지가 4096개를 넘으면 호출이 RESOURCE_EXHAUSTED로 실패합니다. 프로세스당 한 번 읽습니다. |

## HTTP/3

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_H3_NO_GSO` | tuning | `1` | 꺼짐 | Linux: QUIC 데이터그램을 UDP GSO로 보내지 않고 하나씩 따로 보냅니다. |
| `CWIST_H3_MAX_UNI_STREAMS` | tuning | 정수, `3`~`100` | `3` | HTTP/3 클라이언트가 열 수 있는 단방향 스트림 수. 클라이언트에는 세 개(control, QPACK 인코더와 디코더)가 필요합니다. 값을 더 크게 주면 적합성 검사 도구가 스트림을 더 열어 서버가 어떻게 거절하는지 확인할 수 있습니다. 서버 루프가 시작할 때 읽습니다. |
| `CWIST_H3_DEBUG` | diagnostic | 설정 | 미설정 | lsquic 자체 로그(CONNECTION_CLOSE 코드 등)를 stderr로 보냅니다. 서버 루프가 시작할 때 읽습니다. |

## WebSocket

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_WS_ALLOWED_ORIGINS` | supported | 쉼표로 구분한 origin 목록, `same-origin` 또는 `*` | 미설정 | 자체 목록이 없는 모든 WebSocket 업그레이드에 적용하는 Origin 허용 목록. `cwist_app_ws_allow_origins()`를 호출하지 않은 앱 라우트, graphql-ws, `cwist_websocket_upgrade()`와 `_response()`, `NULL`을 넘긴 `_ex()`가 대상입니다. 목록에 없는 origin으로 온 핸드셰이크는 403을 받습니다. `Origin`이 없는 핸드셰이크도 목록에 `*`가 없으면 403을 받습니다. `*`는 모든 origin을 받습니다. 설정하지 않으면 `Origin`이 있는 핸드셰이크는 same-origin이어야 하고, 브라우저가 아닌 클라이언트가 보내는 `Origin` 없는 핸드셰이크는 받습니다. same-origin은 스킴이 요청의 스킴과 같고 호스트와 포트가 `Host`와 같다는 뜻입니다. 요청의 스킴은 TLS이면 `https`, 아니면 `http`이며, 포트를 생략하면 스킴의 기본 포트로 봅니다. `X-Forwarded-Proto`는 신뢰하지 않으므로, TLS를 종료하는 프록시 뒤에서는 페이지의 origin을 여기나 `cwist_app_ws_allow_origins()`에 명시하세요. 프로세스당 한 번 읽습니다. |
| `CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC` | supported | 초, 0 이상 | `300` | async(리액터) WebSocket을 닫기까지의 유휴 시간. `0`이면 유휴 소켓을 닫지 않습니다. |
| `CWIST_WS_ASYNC_MAX_PARKED_BYTES` | tuning | 0보다 큰 정수 | `16777226` | async WebSocket 연결 하나의 큐에 쌓아 둘 수 있는 미전송 바이트의 최댓값. 이 한도를 넘게 되면 큐를 더 키우지 않고 새 프레임에 백프레셔를 반환합니다. |
| `CWIST_WS_MAX_INFLATED_BYTES` | tuning | 0보다 큰 정수 | `4194304` | permessage-deflate(RFC 7692) 메시지 하나의 압축 해제 후 최대 크기. blocking과 async 모두에 적용합니다. 더 큰 메시지가 오면 1009로 연결을 닫습니다. 비압축 메시지 한도도 함께 적용됩니다. 프로세스당 한 번 읽습니다. |
| `CWIST_WS_DEFLATE` | supported | `0`, `false`, `off`, `no`면 끔 | 켜짐 | 모든 WebSocket 업그레이드에 적용하는 permessage-deflate(RFC 7692). 끄면 제안을 거절하고 메시지를 압축하지 않습니다. 라우트 하나만 끄려면 `cwist_app_ws_set_deflate()`를 씁니다. 프로세스당 한 번 읽습니다. |
| `CWIST_WS_DEFLATE_MIN_BYTES` | tuning | 0 이상의 정수 | `128` | permessage-deflate를 협상한 상태에서, 이보다 짧은 메시지와 압축해도 작아지지 않는 메시지는 압축하지 않고(RSV1 해제) 보냅니다. 프로세스당 한 번 읽습니다. |
| `CWIST_WS_IDLE_TIMEOUT_SEC` | supported | 초, 0 이상 | `300` | blocking WebSocket(`cwist_websocket_receive()`, `cwist_app_ws()`): 상대방에게서 한 바이트도 받지 못한 채 읽기가 기다리는 시간. 지나면 Close 1001을 보내고 NULL을 반환합니다. `0`이면 무한정 기다립니다. 프로세스당 한 번 읽습니다. |
| `CWIST_WS_PING_INTERVAL_SEC` | supported | 초, 0 이상 | `60` | keepalive Ping. blocking WebSocket: 읽기가 기다리는 동안 이 시간만큼 트래픽이 없으면 Ping을 보냅니다. async(리액터) WebSocket: 이 시간 동안 아무것도 받지 못한 연결에 유휴 스윕이 약 1.5 간격 안에 Ping을 보냅니다. 살아 있는 상대방이 Pong으로 답하므로 연결이 유휴 타임아웃 안에 머뭅니다. Pong은 내부에서 소비하며 핸들러나 `on_message`에 반환하지 않습니다. Ping 자체는 활동으로 집계하지 않으므로, 응답하지 않는 상대방은 그대로 유휴 타임아웃으로 닫힙니다. `0`이면 Ping을 보내지 않습니다. 프로세스당 한 번 읽습니다. |
| `CWIST_WS_SEND_TIMEOUT_SEC` | supported | 초, 0 이상 | `30` | TCP 위의 blocking WebSocket: 이 시간 동안 진행이 없는 전송은 실패하고, 연결을 닫힌 것으로 표시합니다. `0`이면 무한정 기다립니다. wss 전송에는 HTTPS 쓰기 한도를 적용합니다. 프로세스당 한 번 읽습니다. |
| `CWIST_WS_BLOCKING_MAX_THREADS` | tuning | 정수, `1`~`4096` | `256` | C1M HTTP 리액터에서 blocking WebSocket 핸들러(`cwist_app_ws()` / `cwist_app_ws_ex()`)를 위해 동시에 생성할 수 있는 최대 스레드 수. 상한에 도달하면 프로토콜 전환 전에 `503 Service Unavailable`을 반환합니다. |

## 리액터

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_REACTOR_BACKEND` | tuning | `epoll` | io_uring | Linux: epoll 백엔드를 강제합니다. A/B 측정용입니다. |
| `CWIST_RX_URING` | tuning | `0`이면 끔 | 켜짐 | POLL과 `recv` 조합 대신 `IORING_OP_RECV`로 수신합니다. |
| `CWIST_RX_PBUF` | tuning | `0`이면 끔 | 켜짐 | 유휴 keep-alive 연결의 4 KiB 스태시를 없애기 위해 리액터별 `io_uring` 제공 버퍼 링(`IORING_REGISTER_PBUF_RING` + `IOSQE_BUFFER_SELECT`)을 사용합니다(Linux 5.19+, `CWIST_RX_URING` 필요). |
| `CWIST_RX_PBUF_COUNT` | tuning | 정수 `16`–`16384` (2의 거듭제곱으로 내림) | `256` | 각 리액터의 제공 버퍼 링 초기 4 KiB 버퍼 개수입니다. 범위 내의 2의 거듭제곱이 아닌 값은 가장 가까운 2의 거듭제곱으로 내림하며, `-ENOBUFS` 발생 시 최대 4개 그룹까지 동적 확장됩니다. |
| `CWIST_ACCEPT_URING` | tuning | `0`이면 끔 | 켜짐 | 원샷 POLL과 `accept4` 드레인 루프 대신 multishot `IORING_OP_ACCEPT`로 새 연결을 받습니다. multishot accept를 지원하지 않는 커널에서는 별도 알림 없이 poll 루프로 폴백합니다. |
| `CWIST_RX_EPOLL` | tuning | `0`이면 끔 | 켜짐 | epoll 리액터(io_uring 링이 없거나 `CWIST_REACTOR_BACKEND=epoll`인 경우)에서 keep-alive 연결을 edge-triggered로 등록해 둔 채 리액터에서 수신합니다. 요청마다 `epoll_ctl`로 원샷 poll을 re-arm하지 않습니다. |
| `CWIST_REACTOR_DRAIN_CHUNK` | tuning | 0 이상의 정수 | `8` (`CWIST_PROFILE`이 설정하며, 프로파일이 없으면 `64`) | post된 작업을 드레인하는 사이사이에 처리하는 연결 콜백 수. 모든 리액터 백엔드(io_uring, epoll, kqueue)에 적용됩니다. `0`이면 배치 중간 드레인을 끕니다(기존 동작). [협력적 큐잉](cooperative-queuing.md)을 참고하세요. |
| `CWIST_REACTOR_ROUND_BUDGET_US` | tuning | 마이크로초, 0 이상 | `2000` | 리액터 라운드가 이 시간보다 길어지면, park해 둔 re-arm을 라운드 끝이 아니라 콜백 64개마다 커널로 플러시합니다. 라운드 자체는 끝까지 실행합니다. `0`이면 이 상한을 끕니다. |
| `CWIST_REACTOR_CQ_GRACE_NS` | tuning | 나노초, 0 이상 | `20000` | 리액터가 커널에서 잠들기 전에 completion 링을 두고 스핀하는 시간. `0`이면 스핀하지 않습니다. |

## 애플리케이션

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_COMPRESS_BROTLI_QUALITY` | tuning | `0`~`11` | `5` | 압축 미들웨어가 응답 본문에 쓰는 Brotli quality. 값이 클수록 요청 스레드에서 응답마다 CPU를 훨씬 많이 씁니다(11이 라이브러리 최댓값). 프로세스당 한 번 읽습니다. |
| `CWIST_STATIC_CACHE_MAX_FILE` | tuning | 바이트, 0 이상 | `8388608` | 인메모리 정적 캐시에 복사하는 정적 파일의 최대 크기. 이보다 큰 파일은 시작할 때 읽어 두지 않고 요청마다 디스크에서 스트리밍합니다. 프로세스당 한 번 읽습니다. |
| `CWIST_STATIC_ALLOW_DOTFILES` | tuning | `1` | 설정 안 함 | 정적 디렉터리에서 이름이 "."으로 시작하는 파일과 디렉터리(`.env`, `.git` 등)도 제공합니다. 설정하지 않으면 404로 응답하고 캐시에도 올리지 않습니다. `.well-known`은 항상 제공합니다. 프로세스당 한 번 읽습니다. |
| `CWIST_PROXY_CONNECT_MAX_TUNNELS` | tuning | `1`~`65536` | `256` | 리버스 프록시 프로세스 하나가 열어 두는 raw 릴레이 터널(CONNECT와 WebSocket 패스스루) 수. 이 수를 넘으면 새 요청은 업스트림에 연결하기 전에 503으로 거절됩니다. 프로세스당 한 번 읽습니다. |
| `CWIST_MULTIPORT_MAX_CLIENTS` | tuning | `1`~`4096` | `256` | 멀티포트 리스너(`cwist_app_listen_multiport()`)가 동시에 수락하는 평문 클라이언트 워커 스레드의 최대 수. 이 상한을 넘으면 스레드를 무한히 생성하지 않고 들어온 연결을 즉시 닫습니다. 프로세스당 한 번 읽습니다. |

## Redis

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_REDIS_ALLOW_INSECURE_AUTH` | supported | `1`이면 켬 | 미설정 | 루프백이 아닌 상대에게 평문 Redis AUTH를 보내도록 허용합니다. 신뢰할 수 있는 터널이 연결을 보호할 때만 설정하세요. 루프백 AUTH에는 이 설정이 필요 없습니다. |

## 진단

| 변수 | 상태 | 값 | 기본값 | 효과 |
|------|------|----|--------|------|
| `CWIST_ASYNC_DEBUG` | diagnostic | 설정 | 미설정 | C1M async 경로와 리액터에서 드물게 일어나는 실패(rearm, submit, SQ 가득 참)를 stderr에 기록합니다. 정상 동작 중에는 아무것도 출력하지 않습니다. |
| `CWIST_ASYNC_STRICT` | diagnostic | `1` | 미설정 | deferred 응답을 잘못 사용하면 경고를 한 번 출력하는 대신 abort합니다(코어 덤프를 남김). |
| `CWIST_LOG_LEVEL` | diagnostic | `none`, `debug`, `info`, `warn`, `error` | 미설정 | `cwist_log_init()`만 읽습니다. CWIST 내부 `CWIST_LOG_*` 메시지의 레벨을 설정합니다. 설정하지 않았거나 알 수 없는 값이면 레벨을 그대로 둡니다(기본값은 `none`). |
| `CWIST_LATENCY_PROBE` | diagnostic | `1` | 미설정 | 리액터별로 arm부터 디스패치까지의 시간과 콜백 시간 히스토그램을 기록하고, 리액터를 destroy할 때 stderr에 출력합니다(이슈 #166). |
