# CWIST로 베어메탈 STM32 개발하기

CWIST는 `cwist_app_dispatch_memory()`나 raw lwIP 어댑터를 구동하는 작은 펌웨어를 위해 소켓이 없는
Cortex-M 경로를 지원합니다. 이 경로는 호스트 빌드와 같은 라우터, 미들웨어, 핸들러, JSON 헬퍼,
HTTP/1.1 파서를 씁니다. `cwist_app_listen()`, pthread, epoll, C1M 리액터는 포팅하지 않습니다.

## 지원 타깃과 검증

아래의 보드에는 **실제 보드 검증 완료**, **레퍼런스 통합(크로스 빌드와 QEMU)**, **계획됨** 가운데
정확히 하나의 라벨이 붙습니다.

| 보드 | 라벨 |
|------|------|
| STM32F769I-DISCO | 실제 보드 검증 완료(지금까지 유일) |
| NUCLEO-H743ZI2 | 레퍼런스 통합(크로스 빌드와 QEMU). 실제 보드에서는 실행하지 않음 |
| STM32F429I-DISCO | 계획 중인 저사양 타깃. 하드웨어는 확보했으나 검증하지 않음 |

- **레퍼런스 통합(크로스 빌드와 QEMU):** NUCLEO-H743ZI2(STM32H743, Cortex-M7, 플래시 2 MB, SRAM
  1 MB, RMII 이더넷, TRNG). `example/stm32/`에 애플리케이션, HAL 포트 훅, lwIP 옵션, CubeMX 통합,
  플래싱 방법이 들어 있습니다. 크로스 빌드는 했지만 실제 보드에서 실행하지는 않았습니다.
- **실제 보드 검증 완료:** STM32F769I-DISCO(STM32F769NI, Cortex-M7, 플래시 2 MB, SRAM 512 KB,
  LAN8742 RMII PHY). `example/stm32f769/`는 CubeMX 없이 그 자체로 완결된 빌드이며, 업스트림
  STM32CubeF7 HAL과 CWIST 베어메탈 아카이브로 구성됩니다. 실제 이더넷으로 HTML 와이어 인스펙터를
  서빙하며, 하드웨어에서 ping, 병렬 `curl`과 keep-alive `curl`, 브라우저 POST로 검증했습니다. rev-A
  RMII 에라타 우회 방법과 D-cache 제약은 해당 README를 참고하세요.
- **LCD 및 부하 데모:** `example/stm32f769-fortress/`는 실제 연결 풀 슬롯 288개를 보드의 800x480
  LCD와 브라우저 대시보드에 그리고, 최대 1 MiB까지 고를 수 있는 응답을 192바이트 TX 버퍼로
  스트리밍합니다. 함께 들어 있는 호스트 스크립트는 하드웨어에서 성공한 동시 연결 수를 측정합니다.
- **CI 타깃(하드웨어 검증이 아님):**
  - `.github/workflows/baremetal.yml`: `arm-none-eabi-gcc`로 빌드한 Cortex-M7 Thumb-2 펌웨어를
    `qemu-arm` 세미호스팅으로 실행합니다(`make baremetal-smoke`, 그다음 `make baremetal-size-gate`).
    컴파일된 명령어와 HTTP, lwIP, TLS 로직은 검증하지만 보드의 NVIC, PHY, 클럭 트리, RNG는 검증하지
    않습니다.
  - `.github/workflows/cross-compile.yml`: 임베디드 Linux 트리플릿(현재 `aarch64-linux-gnu`)용으로
    `make fat-dist`를 크로스 빌드하고 qemu-user에서 링크 스모크 테스트를 합니다. 툴체인과 링크가
    깨지는 경우만 잡아냅니다.
- **계획됨:** 저사양 타깃인 STM32F429I-DISCO(Cortex-M4F). `example/stm32/README.md`의 하드웨어
  스모크 테스트와 네트워크 테스트를 통과한 뒤에만 실제 보드 검증 완료로 옮깁니다.
- **메모리 규모 검토 후보:** STM32H7이 먼저이고, 그다음은 SRAM이 충분한 F767 및 F429급 부품입니다.
  Cortex-M4F 빌드와 F429 및 F767 빌드는 아직 검증된 타깃이 아닙니다. 실제 하드웨어 인수 테스트는
  여전히 수동 단계이며, QEMU에서 성공했다고 해서 통과한 것으로 추정하면 안 됩니다.

저사양 F0, F1, L0 부품과 SRAM이 약 128 KB 미만인 부품은 이 에픽의 범위 밖입니다. 작은 부품에서는
평문 HTTP에서 시작하는 것이 현실적이며, HTTPS는 H7급 메모리 예산을 전제로 합니다.

## 펌웨어 입력 빌드하기

newlib-nano가 포함된 ARM EABI GCC 툴체인을 설치한 뒤 다음을 실행합니다.

```sh
make CROSS_COMPILE=arm-none-eabi- CWIST_PLATFORM=baremetal CWIST_TINY=1 amalgamation fat-dist
make baremetal-dist-check
```

첫 번째 명령은 다음 두 가지를 모두 만듭니다.

- `dist/amalgamation/cwist.c`와 `dist/amalgamation/include/`: CubeIDE나 CMake에 넣을 C 파일 하나와
  그 헤더.
- `dist/cwist-fat/lib/libcwist_baremetal.a`와 `dist/cwist-fat/include/`: Cortex-M 아카이브와 헤더.

`baremetal-dist-check`는 베어메탈 출력 디렉터리에서 빌드를 다시 수행하고, 생성된 amalgamation을
크로스 컴파일한 다음, 아카이브 내용을 나열합니다. 펌웨어 이미지 하나에는 두 라이브러리 형태 가운데
하나만 쓰세요.

저수준 타깃도 그대로 쓸 수 있습니다.

```sh
make baremetal             # BAREMETAL_CROSS로 libcwist_baremetal.a 빌드
make baremetal-smoke       # qemu-arm 펌웨어 네 가지 실행
make baremetal-size-gate   # 스모크 테스트와 크기 및 할당 예산 검사
```

`BAREMETAL_CROSS`와 `BAREMETAL_ARCH`로 다른 접두사나 다른 Cortex-M FPU 및 CPU 프로파일을 선택할 수
있습니다. 서로 다른 ARM ABI로 빌드한 오브젝트를 섞지 마세요.

## 포트 훅과 런타임 계약

펌웨어는 `cwist/sys/port.h`에 선언된 다음 링크 타임 심볼을 제공해야 합니다.

```c
uint64_t cwist_port_monotonic_ns(void);
int cwist_port_entropy(void *buf, size_t len);
```

`cwist_port_entropy()`는 **필수**입니다. MCU의 RNG 주변 장치를 읽어야 하며 실패하면 0이 아닌 값을
반환해야 합니다. 상수 시드나 클럭에 `rand()`를 더한 폴백은 허용하지 않습니다. 해시 플러딩 방어용
시드, 세션 ID, TLS가 모두 이 엔트로피에 의존하기 때문입니다.

단조 시계 훅은 보통 SysTick, DWT, 타이머 중 하나를 씁니다. 로깅은 newlib의 `_write`를 거쳐 동기로
처리하며, 예제는 이를 USART3로 보냅니다. 백그라운드 로거, 스케줄러, GC 스레드, RTOS 락 훅은
없습니다. lwIP 어댑터 호출과 콜백은 모두 lwIP의 코어 컨텍스트에서 실행해야 합니다.

실시간 시계는 선택 사항입니다. RTC가 있으면 newlib의 `time()`과 `_gettimeofday`를 제공하세요.
없으면 CWIST는 RFC 9110의 요구대로 HTTP `Date` 헤더를 생략합니다. 컴파일해서 넣은 에셋은 파일
시스템에 접근하지 않고 기존 에셋 테이블을 씁니다.

## raw lwIP 위의 HTTP

`src/sys/port/lwip.c`를 펌웨어의 `lwipopts.h`와 함께 컴파일하고, lwIP를 초기화한 다음, lwIP의 코어
컨텍스트에서 서버를 만듭니다.

```c
cwist_lwip_config cfg;
cwist_lwip_config_init(&cfg);
cfg.max_conns = 4;
cfg.max_header_bytes = 4096;
cfg.max_body_bytes = 1024;
cwist_lwip_server *server = cwist_lwip_listen(app, &cfg);
```

어댑터는 Content-Length 프레이밍, keep-alive, 순서가 보장되는 파이프라이닝, `Expect: 100-continue`,
HEAD, 유휴 타임아웃, 연결 수 제한, 400, 413, 414, 431 응답을 지원합니다. Transfer-Encoding을 쓰는 요청
본문에는 501로 응답합니다. 연결 하나는 한 번에 요청과 응답 한 쌍만 처리하며, 백프레셔에는
`tcp_write`, `tcp_sent`, `tcp_poll`을 씁니다.

CubeMX 설정과 메인 루프 통합은 `example/stm32/README.md`를 참고하세요.

## 메모리 크기 산정

아래 수치는 루프백 클라이언트와 테스트 버퍼까지 포함한 **테스트 펌웨어** 전체의 값입니다. CWIST만의
비용이 아니라 크기를 산정할 때 쓰는 상한입니다. 현재의 정확한 예산과 측정값은
`scripts/ci/baremetal-budget.txt`에 기록되어 있습니다.

| 펌웨어 | 플래시 | 정적 RAM | 힙 최고 사용량 | 스택 | 요청당 할당 횟수 |
|---|---:|---:|---:|---:|---:|
| hello | 45,156 B | 1,840 B | 23,308 B | 8,352 B | 1 |
| hello-rtc | 45,132 B | 1,852 B | 23,312 B | 8,800 B | 1 |
| hello-lwip | 75,584 B | 62,432 B | 70,440 B | 8,616 B | 0 |
| hello-tls | 138,564 B | 75,608 B | 121,256 B | 8,740 B | 0 |

인메모리 경로의 할당 한 번은 `cwist_app_dispatch_memory()`가 호출자에게 반환하는 응답 버퍼입니다.
lwIP와 TLS 측정값은 이미 맺어진 연결에서 워밍업을 마친 뒤에 잰 것입니다. cJSON 핸들러처럼 할당을
하는 핸들러는 자체 할당이 추가로 생깁니다.

### 요청 아레나

요청 객체와 응답 객체는 아레나 두 개를 씁니다. 호스트가 아닌 빌드는 처음 사용한 뒤 아레나 구조체와
기본 크기 버퍼를 재활용하므로, 정상 상태의 요청이 힙을 반복해서 단편화하지 않습니다. 기본 설정은
8 KB 제너레이션 두 개를 확보하며, 버퍼와 구조체는 각각 최대 네 개까지 캐시합니다.

더 작은 부품에서는 일반적인 경우의 용량을 빌드할 때 재정의하세요.

```sh
make baremetal BAREMETAL_EXTRA_CFLAGS=-DCWIST_ARENA_DEFAULT_GENERATION_BYTES=4096
```

제너레이션 하나를 넘는 할당은 아레나에서 `NULL`을 반환하고 호출자의 힙 폴백을 씁니다. 아레나를
줄여도 요청 한도는 바뀌지 않으며, 핸들러의 할당이나 반환되는 응답의 할당이 없어지지도 않습니다.

### 연결과 응답

어댑터는 listen 시점에 슬롯 `max_conns`개로 된 정적 풀 하나를 할당합니다. 슬롯 하나의 크기는
`sizeof(conn) + rx_buffer_bytes + tx_buffer_bytes`이며 두 버퍼의 기본값은 각각 2048 B입니다. accept와
close는 슬롯을 프리 리스트와 활성 리스트 사이에서 옮기기만 하므로, 연결이나 응답마다 힙을 할당하고
해제하는 일이 없습니다. 32비트 ARM에서 슬롯의 제어 블록은 약 130바이트이며, 여기에 다음이 더해집니다.

- 슬롯의 고정 요청 버퍼(`rx_buffer_bytes`). 여기에 들어가지 않는 요청은 프로토콜 상한으로는
  허용되더라도 431이나 413으로 거부합니다.
- 슬롯의 고정 응답 버퍼(`tx_buffer_bytes`). 작은 스트리밍 본문은 첫 ACK를 기다리며 멈추지 않도록
  헤더 바로 뒤에서 직접 참조하고, 더 큰 본문은 상대가 ACK를 보내는 대로 크기가 제한된 버퍼 청크로
  나누어 보냅니다. 응답이 소유한 본문은 응답 객체를 유지하고, 애플리케이션이 소유한 포인터 본문은
  스트리밍하기 전에 응답 객체를 해제하므로 응답 크기 때문에 풀이 커지지 않습니다.
- lwIP 자체의 PCB, pbuf, 세그먼트, 타이머 풀.

풀 크기는 `max_conns * (conn + rx + tx)`로 산정하고 링커 맵으로 검증하세요. 버퍼를 줄이면 연결을 더
많이 받을 수 있지만, 요청 한도가 빡빡해지고 응답 청크가 늘어납니다. 현재 시리얼라이저와 파서를
위해 메인 스택을 최소 16 KB 확보하고, 최종 애플리케이션에서 그 여유가 충분한지 검증하세요.

TLS 어댑터는 여기에 더해 mbedTLS 세션, `MBEDTLS_SSL_IN_CONTENT_LEN + 2048`까지 커질 수 있는 암호문
입력, 같은 HTTP 버퍼를 보유합니다. 테스트 프로파일에서 서버 측 TLS 세션 하나는 어댑터 버퍼를 빼고
약 25 KB를 씁니다. 어떤 클라이언트든 최대 크기 레코드를 보낼 수 있으므로
`MBEDTLS_SSL_IN_CONTENT_LEN`은 16 KB로 유지합니다.

### lwIP 풀

예제는 다음 값에서 시작합니다. 링커 맵과, 디버그 빌드에서 켠 런타임 풀 통계를 보면서 조정하세요.

| 옵션 | 시작 값 | 효과 |
|---|---:|---|
| `MEM_SIZE` | 16 KB | lwIP 내부 힙. CWIST와 newlib의 힙과는 별개 |
| `MEMP_NUM_TCP_PCB` | 6 | 리스너, 최대 연결 네 개, 여유분 |
| `MEMP_NUM_TCP_SEG` | 16 | 큐에 쌓인 송신 세그먼트 |
| `PBUF_POOL_SIZE` | 12 | RX와 TX, 네트워크 드라이버용 패킷 버퍼 |
| `TCP_WND` | `4 * TCP_MSS` | 수신 윈도와 처리 중인 입력의 상한 |
| `TCP_SND_BUF` | `2 * TCP_MSS` | 송신 백프레셔. 스트리밍 경로를 제대로 시험함 |

제공하는 raw 전용 예제에는 `NO_SYS=1`, `LWIP_NETCONN=0`, `LWIP_SOCKET=0`이 필요합니다.
`MEMP_NUM_TCP_PCB`는 리스너와 accept한 모든 연결을 감당할 수 있어야 합니다. DHCP, DNS, 추가 netif를
켤 때는 풀을 늘리세요.

## HTTPS

어댑터를 `CWIST_LWIP_TLS`로 빌드하고 mbedTLS 3.6을 링크한 다음, `cfg.tls`에
`cwist_lwip_tls_create()`가 반환한 컨텍스트를 지정합니다. 현재 프로파일은 ECDHE-ECDSA P-256과
AES-128-GCM-SHA256을 쓰는 TLS 1.2 서버입니다. 인증서와 키 파싱, DRBG 시딩이 실패하면 서버를 열지
않으며, TLS 설정이 평문으로 폴백하는 일은 없습니다.

MCU의 CRYP, HASH, PKA 가속은 CWIST 훅이 아니라 펌웨어 쪽에서 `MBEDTLS_*_ALT`로 선택합니다. TLS 1.3,
세션 티켓, 세션 재개는 포함하지 않습니다. 테스트 프로파일에서 제품으로 넘어가기 전에 레코드 버퍼
크기를 검토하세요.

## 제한 사항

- 이 에픽에는 `cwist_app_listen()`, 소켓, 워커 풀, RTOS 및 netconn 변형, W5500 어댑터가 없습니다.
- 베어메탈 어댑터는 HTTP/2, HTTP/3, WebSocket 업그레이드, 지연 `cwist_async` 응답, 파일 시스템
  스트리밍을 지원하지 않습니다.
- 베어메탈 아카이브에는 요청 청크 재조립, DB와 SQLite, NATS와 Redis, OTel 런타임이 없습니다.
- `qemu-system-arm` 보드 모델을 지원한다거나 실제 보드 검증을 통과했다고 주장하지 않습니다. 필수인
  하드웨어 스모크 테스트와 네트워크 테스트는 `example/stm32/README.md`를 따르세요.
