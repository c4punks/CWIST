# io_uring post 작업 웨이크업 회귀 (#25)

## 범위와 원인

`dev`의 `6afc4a3a506e6740d93ebb2630de917fafd7dea9`에 있던 웨이크업 회귀를 수정합니다. 이 회귀는
`7a67f87d`에서 들어왔습니다. 이 수정은 [#25](https://github.com/c4punks/CWIST/issues/25)에 부분적으로
기여할 뿐이며, 원래의 HTTP 동시성 64, 256, 512에서의 P99.999 문제가 완전히 해결됐다는 근거는
아닙니다.

`IORING_REGISTER_EVENTFD`는 **링에서 eventfd 방향으로 완료 알림**을 보냅니다. 그 eventfd에 쓴다고
해서 CQE가 큐에 들어가지도 않고, 완료를 기다리는 링이 깨어나지도 않습니다. 이전 코드는 이를 반대
방향으로 사용했고, wake fd의 입력 poll도 제거했습니다. 그래서 무관한 소켓 활동이 없으면 post된
작업이 run 루프의 100 ms 종료 확인 타임아웃까지 기다릴 수 있었습니다. 등록된 eventfd 알림이
`user_data == 0`인 CQE를 만들어 주지도 않습니다.

수정 후에는 io_uring에서 원샷 입력 poll과 기존 콜백, re-arm 경로를 되살립니다. post 스택이 빈
상태에서 비어 있지 않은 상태로 바뀔 때만 깨우는 웨이크업 병합은 계속 켜 둡니다. 공개 API와 연결
레이아웃은 바뀌지 않습니다.

참고 자료:

- [io_uring_register(2), IORING_REGISTER_EVENTFD](https://man7.org/linux/man-pages/man2/io_uring_register.2.html)
- [io_uring_register_eventfd(3)](https://man7.org/linux/man-pages/man3/io_uring_register_eventfd.3.html)

## 회귀 테스트

`test_reactor_wake`는 프로덕션 리액터를 테스트 전용 libc 할당자와 종료 플래그로 컴파일합니다. 커널
polling, eventfd, post, 디스패치는 대체하지 않습니다. 체크아웃한 libttak 헤더가 필요하지만
HTTP, TLS 스택이나 libttak 할당자 런타임은 링크하지 않습니다.

io_uring에서는 외부 스레드에서 노드 128개짜리 배치를 네 번 post합니다. 배치마다 실제 커널 완료가
있어야 하고, 배치 사이에 프로덕션 디스패치를 실행해 re-arm을 검증합니다. 타임아웃으로 완료를 대신할
수 없으며, 제출 수가 양수라는 것만으로도 충분하지 않습니다. 유휴 링 검사는 완료가 eventfd로
되돌아오는 피드백을 걸러 냅니다. 지원하는 모든 백엔드에서 외부 스레드 post 64개를 추가로 보내,
리액터 소유자 쪽에서 FIFO 순서로 정확히 한 번씩 전달되는지 확인합니다. 30초 알람은 멈춤을 잡는
watchdog일 뿐, 성능 승인 게이트가 아닙니다.

```sh
git submodule update --init lib/libttak
CWIST_TEST_REQUIRE_IO_URING=1 make WERROR=1 test_reactor_wake
CWIST_REACTOR_BACKEND=epoll make WERROR=1 test_reactor_wake
CWIST_TEST_REQUIRE_IO_URING=1 make WERROR=1 SANITIZE=address,undefined test_reactor_wake
CWIST_REACTOR_BACKEND=epoll make WERROR=1 SANITIZE=address,undefined test_reactor_wake
# macOS, 네이티브 kqueue:
make CC=clang WERROR=1 SANITIZE=address,undefined test_reactor_wake
```

Linux 명령은 `io_uring_setup`을 허용하는 호스트에서 실행하세요. 컨테이너의 seccomp 정책이 이를
막을 수 있습니다. 백엔드를 필수로 지정하는 변수를 설정하면, 이런 경우 조용히 epoll을 테스트하지
않고 명시적으로 실패합니다. 의도적으로 epoll을 테스트할 때는 이 변수를 남겨 두지 마세요. 새니타이저
CI 워크플로는 기존 전체 스위트와 함께 Linux 백엔드 두 가지를 모두 명시적으로 테스트합니다.

## 컴포넌트 측정 (2026-09-12)

환경은 Linux `6.8.0-117-generic`, GCC `13.3.0`, ARM64 Mac에서 돌린 x86_64 Colima, QEMU 게스트이며
vCPU 6개와 RAM 12 GiB를 할당했습니다. 공유 환경의 에뮬레이션 VM이므로 프로덕션 처리량 벤치마크가
아닙니다. 바이너리는 모두 같은 테스트와 `-std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread`로
빌드했고, 리액터 소스만 달랐습니다. `--bench`는 일부러 실패하게 둔 커널 회귀 게이트를 건너뛰고,
post 직전부터 콜백 실행까지의 시간을 `CLOCK_MONOTONIC`으로 기록합니다. 명시적인 워밍업은 없고,
소켓도 쓰지 않으며, 프로듀서 하나와 리액터 하나로 한 번에 post 하나씩만 순차적으로 처리했습니다.
기존의 100 ms run 루프 타임아웃은 바꾸지 않았습니다.

쌍으로 묶은 실행을 세 번 했고, 실행마다 바이너리별 샘플은 64개이며, 순서는 base/fixed, fixed/base,
base/fixed였습니다.

- base 실행 중앙값: 103.955, 103.537, 103.490 ms.
- fixed 실행 중앙값: 0.033433, 0.036471, 0.038093 ms.
- 바이너리별 샘플 192개 전체에서 base의 중앙값과 최댓값: 103.787046, 109.251727 ms.
- 바이너리별 샘플 192개 전체에서 fixed의 중앙값과 최댓값: 0.034446, 0.273538 ms.

회귀 게이트는 base에서 `posted wake did not generate a completion: Timer expired`로 실패하고, 수정
후에는 통과합니다. 대상을 좁힌 ASan, UBSan 검사는 Linux io_uring, 강제 epoll, 네이티브 macOS
kqueue에서 통과합니다. 이 검사들은 컴포넌트 검사이며, 할당자 통합이나 HTTP 처리량, P99.999를
측정한 것이 아닙니다. 원래 이슈의 HTTP 워크로드와 프로덕션 하드웨어는 여전히 별도의 엔드 투 엔드
검증을 거쳐야 합니다.
