# WASI 타깃

지원하는 WASI 종류는 WASI 0.2(`wasm32-wasip2`)입니다. 실제 소켓을 바인딩하고 `wasi:sockets`로
HTTP를 서빙하며, CI에서는 `.github/workflows/wasm.yml`의 `wasip2` 작업이 게이트입니다. 이 작업은
wasi-sdk 25와 wasmtime 25에서 `make wasip2-smoke`를 실행합니다. Preview1(`wasm32-wasi`)은 인메모리
디스패치 범위만 다루며 소켓 런타임이 없습니다. 플랫폼별 특이 사항은 아래에서 설명하듯 CWIST 쪽에서
처리합니다.

## 종류 감지

`__wasi__`는 두 종류 모두에서 정의되지만 libc가 제공하는 기능은 크게 다릅니다. 그래서 CWIST는
sysroot가 실제로 제공하는 기능을 기준으로 기능 게이트를 겁니다(`include/cwist/sys/wasi.h`).

| | preview1 | wasip2 |
|---|---|---|
| 소켓 런타임 게이트 | `CWIST_WASI_NO_SOCKETS` | `CWIST_WASI_SOCKETS` |
| 소켓 | 자리만 채운 `sys/socket.h` | `wasi:sockets` 전체 |
| 판별 기준 | - | `<netdb.h>`(preview1에는 없음) |
| fork, 시그널, rlimit, 스레드 | 없음 | 없음 |
| `getpid` | 없음 | `libwasi-emulated-getpid` |
| `sendmsg(2)` | - | 없음. `send()` 한 번으로 합침 |
| UDP, TLS | - | UDP는 선택 사항. TLS는 링크하지 않음(평문) |

fork, 시그널, rlimit, 스레드를 제외하는 가드는 그대로 `__wasi__`를 기준으로 하고, 소켓 서버 런타임을
감싸는 가드는 `CWIST_WASI_(NO_)SOCKETS`를 기준으로 합니다.

## WASI 0.2 소켓 서버

빌드, 배포, 재시작 과정을 처음부터 끝까지 따라 하려면
[Wasmtime 어플라이언스 가이드](../deployment/wasmtime-appliance.md)를 보세요. 예제의 네트워크와
영속성 제약도 이 가이드에서 설명합니다.

`make wasip2-smoke`는 `libcwist_wasip2.a`를 빌드합니다. 이 라이브러리에는 `WASM_SRCS`와
`src/sys/wasi/compat.c`, `metrics.c`, `writer_fast.c`, `async.c`, `src/core/log/log.c`,
`src/sys/sys_info.c`, 그리고 서빙 경로가 끌어오는 libttak 유닛(`net/lattice.c`,
`net/mols_control.c`, `shared/shared.c`, `timing/deadline.c`, `mem/epoch.c`, `mem/mem.c`,
`mem/fastpath.c`, `mem/owner.c`, `mem/abstract.c`)이 들어갑니다. 빌드가 끝나면 다음 명령으로
`tests/wasip2_smoke.c`를 실행합니다.

```
wasmtime run -S preview2=y -S tcp=y -S inherit-network=y \
    --env CWIST_C1M_MODE=0 wasip2_smoke.wasm
```

스모크 바이너리는 인메모리 디스패치를 검증한 뒤 `cwist_app_listen()`으로 블로킹 accept 루프에서
평문 HTTP를 서빙합니다. 호스트가 단일 스레드이므로 워커 풀도, epoll 리액터도, fork도 없습니다.
Makefile 타깃은 curl로 서버를 확인한 다음 wasmtime 프로세스를 종료합니다. 실제로 측정한 출력은
다음과 같습니다.

```
wasip2: in-memory dispatch OK
wasip2: listening on port 18099
wasip2-smoke: PASS (socket server served /hello over wasi:sockets)
```

wasip2의 특이 사항을 CWIST 쪽에서 처리하는 방식은 다음과 같습니다.

- wasi-libc의 소켓 계층에는 `sendmsg`와 `recvmsg`가 없습니다. `wasi:sockets`에 scatter-gather가
  없기 때문입니다. 그래서 `cwist_http_sendmsg_all()`과 `cwist_http_sendmsg_speculative()`는 iov를
  버퍼 하나로 합친 뒤 일반 `send()`를 호출합니다.
- C1M 리액터는 epoll과 eventfd 기반입니다. `cwist_app_listen()`은 `__wasi__`에서 블로킹 accept
  폴백을 강제하며, 이때 `CWIST_C1M_MODE`는 무시합니다.
- BoringSSL이 없으므로 TLS 연결 핸들러는 컴파일에서 빠진 상태로 둡니다. WASI에서 SSL을 요청하면
  명확한 에러를 내며 실패합니다. 스레드와 프로세스가 없으므로 HTTP/3 UDP, 정적 캐시 감시 스레드,
  워커 fork와 회수는 꺼져 있습니다.
- 파킹된 쓰기 경로와 비동기 경로가 링크 시점에 참조하는 리액터 진입점은 `src/sys/wasi/compat.c`에
  있는 순수 C 스텁입니다. 같은 파일의 metrics 스텁과 writer-fast 스텁은 preview1 전용입니다.
  wasip2 빌드에는 실제 유닛이 들어가기 때문입니다.
- 요청을 서빙하는 호출 체인은 스택을 최대 96KB 가까이 씁니다. wasm-ld 기본값인 64KB를 넘는
  크기이며, 스택이 넘치면 트랩이 나지 않고 선형 메모리가 조용히 깨집니다. wasip2 바이너리는 더 큰
  스택으로 링크하세요(`-Wl,-z,stack-size=…`, Makefile의 `WASIP2_STACK_BYTES`).

## WASI preview1 (지원 종료)

preview1 타깃은 WASI 0.2로 대체하면서 제거했습니다. 0.2 빌드가 같은 인메모리 디스패치 범위를
다루면서 소켓 서버까지 제공하고, WASM 종류를 세 가지나 유지하는 비용이 얻는 것보다 컸기
때문입니다(이슈 #203). 아래 내용은 preview1 빌드가 있던 시절의 동작을 기록해 둔 것입니다.

`make wasi-smoke`는 wasi-sdk로 `WASM_SRCS` 부분 집합을 컴파일하고 wasmtime에서 디스패치와 세션
스모크를 실행했습니다. `WASI_SDK`(기본값 `~/toolchains/wasi-sdk-25.0-x86_64-linux`)와 PATH에 있는
`WASMTIME`, 그리고 `libwasi-emulated-pthread`가 필요했습니다.

### preview1 빌드에서 달랐던 점

- **libttak**(업스트림 `c4punks/libttak` main): `ttak/compat/pthread.h`는 sysroot에 `<pthread.h>`가
  있으면 그것을 우선 쓰고, 없으면 자체 내장한 단일 스레드 스텁으로 폴백합니다. `ttak/mem/mem.h`는
  `mincore`나 `VirtualQuery`가 없는 타깃에서 `page_base` 경고가 나지 않게 처리합니다.
- **소켓 서버 런타임**: `http.c`와 `app.c`의 소켓 관련 코드는 `CWIST_WASI_NO_SOCKETS`에서
  컴파일에서 빠집니다. `cwist_app_listen()`은 Emscripten에서처럼 -1을 반환하고, 호스트는
  `cwist_app_dispatch_memory()`로 요청을 처리합니다.
- **암호화**: `session.c`와 `seq_auth.c`는 번들된 헤더 전용 SHA-256과 HMAC
  (`include/cwist/core/crypto/sha256.h`)을 씁니다. 엔트로피는 `getentropy()`
  (`__wasi_random_get`)에서 얻습니다.
- **할당**: `alloc.c`와 `arena.c`는 `__wasi__`에서 단일 스레드 비호스트 경로를 타며, 기본 아레나
  버퍼를 처음 쓴 뒤부터 재활용합니다.
- **링크 모델**: `-fvisibility=hidden -Wl,--gc-sections -Wl,--allow-undefined
  -lwasi-emulated-pthread`를 씁니다. Emscripten 링크가 시스템 스텁 라이브러리와 binaryen DCE로
  같은 서버 전용 참조를 해결하는 방식을 그대로 따른 것입니다.

### 검증 (과거 기록)

`make wasi-smoke` 출력(wasmtime)은 다음과 같습니다.

```
WASI dispatch OK (73 bytes)
WASI 404 path handled (rc=-1, no trap)
WASI session secret OK
WASI SMOKE PASS
```

응답 버퍼 없이 404에서 rc=-1이 나오는 것은 Emscripten 타깃에서도 원래 그렇게 정한 계약입니다.
없는 라우트는 디스패치 실패가 아닙니다.
