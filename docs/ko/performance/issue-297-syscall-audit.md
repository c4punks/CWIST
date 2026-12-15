# 이슈 #297 시스템 호출 절감 감사 (로컬, 12코어 Ryzen 5600X)

날짜: 2026-10-10. 브랜치 `perf/297-syscall-reduction`. **결과: 제안된 시스템 호출 절감 항목 네 가지는
모두 측정 결과가 부정적이었거나 이미 구현되어 있었습니다. 반영된 코드는 없습니다.** 이 문서는 프로파일링
데이터와 측정으로 확인한 이유를 남겨, 같은 항목을 근거 없이 다시 시도하지 않게 합니다.

부하: the-benchmarker 계약 앱(`benchmarks/web-frameworks/main.c`), 평문 HTTP, C1M 리액터 경로(기본값).
keep-alive는 `wrk -t4`를 c400으로, churn은 `ab -n 20000 -c 64`로 실행했습니다. 시스템 호출 횟수는
`strace -f -c`로 셌습니다. strace 아래에서는 rps 절대값이 낮게 나오므로 횟수와 비율만 의미가 있습니다.

## 기준 시스템 호출 프로파일

keep-alive c400을 10초 실행한 결과입니다(요청 약 1.19M개).

| 시스템 호출 | 호출 수 | 요청당 | 비고 |
|---|---|---|---|
| sendmsg | 1,193,492 | 1.00 | 요청당 하나로 합쳐진 응답 쓰기 한 번 |
| io_uring_enter | 29,790 | 0.025 | CQE 배치당 GETEVENTS 대기 한 번과 지연 배치 flush |
| accept4 | 415 | ~0 | keep-alive에서는 연결이 오래 유지됨 |
| setsockopt | 814 | ~0 | accept한 연결당 2번 (TCP_NODELAY와 TCP_QUICKACK) |
| clock_gettime | 0 | 0 | vDSO와 CLOCK_MONOTONIC_COARSE, 커널에 진입하지 않음 |

churn 결과입니다(ab, 요청 20k개, 연결 20k개).

| 시스템 호출 | 호출 수 | 연결당 |
|---|---|---|
| io_uring_enter | 48,012 | 2.4 |
| setsockopt | 40,054 | 2.0 |
| accept4 | 26,311 | 1.3 (EAGAIN 재시도 포함) |
| sendmsg | 20,000 | 1.0 |

## 항목별 결과

### 1.1 io_uring multishot accept: 부정적 (되돌림)

`cwist_reactor_arm_multishot_accept()`를 구현했습니다. IORING_OP_ACCEPT와
IORING_ACCEPT_MULTISHOT을 쓰고, accept한 fd는 CQE로 전달되며, -EOPNOTSUPP, -EINVAL, -ENOSYS가 나오면
기존 POLL과 accept4 방식으로 폴백합니다. 시스템 호출 절감 효과는 실제로 있어서 churn에서 accept4가
26.3k -> 0으로 줄어듭니다. 그러나 처리량은 뚜렷하게 나빠졌습니다.

| 구성 | c100 | c400 | churn |
|---|---|---|---|
| 기준 | 350-355k | 342-354k | 13.4-15.4k |
| multishot, 모든 워커에 설정 | 272-281k | 282-292k | 13.6-13.7k |
| multishot, 워커 하나에만 설정 | 279-282k | 289-295k | 13.7-13.9k |

두 설정 방식 모두 keep-alive에서 -17-21%입니다. 원인은 다음과 같습니다. accept한
연결 하나하나가 별도의 CQE가 되고 디스패치 루프를 한 번씩 돌게 하므로,
리액터가 기존 경로보다 훨씬 자주 깨어나고 다시 대기합니다. 기존 경로는 POLL 웨이크업 한 번에
타이트한 accept4 루프로 여러 연결을 드레인합니다. io_uring_enter 횟수도 오히려
*늘어납니다*(요청 20k개당 48k -> 54k).
이슈에서도 이를 예상하고 "quirks around SO_REUSEPORT ordering and
backpressure; needs a load-test gate"라고 적었습니다. 부하 테스트 게이트가 실패했으므로
이 변경은 커밋하지 않고 되돌렸습니다.

다시 시도할 때 참고할 구현 메모입니다. `IORING_OP_ACCEPT`는 전처리기 매크로가 아니라 *enum 상수*입니다.
그래서 `#ifdef IORING_OP_ACCEPT`는 아무 경고 없이 코드를 비활성화합니다.
`__linux__`만으로 가드하세요.

### 1.2 더 큰 SQE 배치와 io_uring_enter 줄이기: 이미 구현됨, 나머지는 보류

이미 구현된 부분은 다음과 같습니다. 재설정(re-arm)과 recv는 깊이 1024의 지연 SQE
배열에 모아 두었다가 디스패치 라운드마다 `io_uring_enter` 한 번으로 flush합니다
(`queue_deferred`와 `flush_deferred`, src/sys/io/reactor.c:852-930).
남은 enter는 완료 대기(GETEVENTS)이며 CQE 배치당 한 번입니다.
이는 epoll_wait(2)에 해당하는 호출이므로, busy-polling을 하지 않는 한 배치를 더 키울
수 없습니다.

메인 리액터 링은 의도적으로 `IORING_SETUP_SQPOLL` *없이*
만듭니다(src/sys/io/reactor.c:677). 유휴 상태의 SQPOLL 링에서는
커널이 enter 타임아웃을 무시하므로, 리액터의 타이머 힙과 종료
웨이크업이 영영 동작하지 않기 때문입니다. 이 내용은 `cwist_reactor_stop`에 문서화되어 있습니다
(src/sys/io/reactor.c:1405-1416). SQPOLL로 옮기려면 먼저 timerfd 기반
타이머 소스와 종료 경로가 있어야 하므로 보류했습니다.

시작할 때 만드는 SQPOLL *탐지* 링(`[io_uring/SQPOLL] verified`)은
커널이 SQPOLL을 지원한다는 것만 확인합니다. 리액터의 링이 아닙니다.

### 1.3 accept마다 하는 setsockopt 제거: 부정적 (되돌림)

Linux 6.12에서 accept한 소켓은 리슨 소켓의 TCP_NODELAY를 *실제로* 상속합니다.
탐지용 프로그램으로 확인했습니다. 그래서 리슨 fd에 한 번만 설정하니
연결당 setsockopt 호출이 절반으로 줄었습니다(churn에서 40.1k -> 20.1k).
그러나 리슨 소켓에 TCP_NODELAY를 설정하는 것 자체가 keep-alive 처리량을 약 18%
떨어뜨렸습니다(c400: 372-385k -> 305-310k, 교차 실행 3라운드). 이 회귀는 상속과 무관하며,
accept마다 NODELAY를 그대로 설정해도 재현되었습니다. 리슨 소켓에 TCP_NODELAY를 설정하면
리스너와 SYN-ACK 경로가 실제 처리량에 영향을 줄 만큼 달라집니다. 따라서 accept마다 하는
setsockopt는 그대로 둡니다. TCP_QUICKACK은 처음부터 끝까지 건드리지 않았습니다.
HTTPS 경로에서 #307 TLS 핸드셰이크 정체 수정이 여기에 의존하기 때문입니다.

### 1.4 시간 캐싱: 이미 구현됨

두 프로파일 어디에도 `clock_gettime` 시스템 호출이 나타나지 않습니다. 핫 패스는
`cwist_fast_monotonic_sec()`(src/net/http/writer_fast.c:200)를 쓰고, 이 함수는
`CLOCK_MONOTONIC_COARSE`를 사용하므로 커널에 진입하지 않고 vDSO에서
처리됩니다. 캐싱할 것이 없습니다.

## 프로파일이 대신 권하는 작업 (우선순위순)

1. **시스템 호출 없는 응답 쓰기 (직렬화와 인접한 작업, 횟수가 가장 많음).**
   `sendmsg`는 요청당 정확히 1번입니다. c400으로 10초 실행하면 1.19M번 호출되며,
   다른 시스템 호출보다 100배 넘게 많습니다. SQPOLL send 링은
   이미 있지만(`cwist_io_uring_sqpoll_send`, src/sys/io/uring_sqpoll.c)
   탐지만 하고 쓰지는 않습니다. 합쳐진 `obuf` flush(src/net/http/http.c:3368)를
   IORING_OP_SEND SQE에 연결하면 요청당 시스템 호출 하나가
   없어집니다. 다만 완료 큐 리더가 있어야 하고, obuf의 수명을 CQE까지
   늘려야 하며, 응답과 close의 순서를 보장해야 합니다.
   지금은 obuf를 keep-alive 요청 사이에 재사용합니다. 이는 직렬화 경로의 변경이므로
   (이슈 #297 2.3절의 영역) 별도의 브랜치와 게이트가 필요합니다.
2. **미리 직렬화한 응답 캐시 (#297 2.1).** benchmarker
   계약 앱(본문이 빈 `GET /`, `GET /user/:id`)에서는 완성된
   200 응답을 미리 만들어 두면 serialize와 sendmsg 경로가 정적 쓰기 한 번으로
   줄어듭니다. (1)과 결합하면 남아 있는 요청당 시스템 호출 두 개가 모두
   없어집니다.
3. **SQPOLL 리액터 링 (#297 1.2 본래 항목).** timerfd 타이머와 종료 시
   링을 깨울 수단이 필요합니다. 지연 배치 flush의 enter를 없앱니다. 지금 요청당
   약 0.025번이므로, (1)이 반영되어 링이 send까지 처리하지 않는 한
   얻을 수 있는 최대 이득은 작습니다.
4. **accept 경로: 그대로 둡니다.** accept4는 keep-alive에서 요청당 약 0번이고,
   multishot 대안은 측정 결과가 확실히 더 나빴습니다.

## 측정 방법 메모

- `-f`를 붙인 strace는 모든 워커 프로세스를 따라가며 횟수를 셉니다. strace 아래에서는
  rps 절대값이 약 2-4배 낮아지므로, 횟수와 strace 없이 실행한 wrk, ab 수치만
  측정값으로 보고했습니다.
- 모든 A/B 실행은 기준과 실험을 번갈아 2-3라운드 수행했고, 다른 작업이 없는
  머신에서 실행했습니다. 계약 앱 바이너리는 브랜치 워크트리에서 다시 빌드했습니다.
