# WASM 컴포넌트 모델에서 동작하는 CWIST

**상태:** 지원됨(이슈 #203). WASI 컴포넌트 파이프라인은 브라우저(jco 트랜스파일 사용), 서비스 워커,
Node, 엣지 런타임에서 CWIST를 실행하는 표준 WebAssembly 경로입니다. 레거시 Emscripten 빌드는 지원을
종료했습니다.

## 배경

v3.6은 WASM 종류 세 가지를 제공했습니다. 지원 대상인 Emscripten 브라우저 번들, WASI preview1
스모크, WASI 0.2 소켓 서버(`docs/ko/api/wasi.md`)입니다. 이 가운데 preview1 스모크는 이번 작업으로
지원을 종료했고 그 용도는 WASI 0.2가 대신합니다. 툴체인 세 개를 유지하는 비용은 얻는 것보다 크고,
Emscripten 경로는 운영하기도 번거롭습니다. emsdk가 무겁고, 글루 코드가 버전에 민감하며, EM_JS 포매팅
사고(#176)도 있었습니다. 최종 목표는 파이프라인 하나입니다. wasi-sdk로 컴파일해 어디서나 실행하되,
브라우저에서는 jco로 트랜스파일한 JS 번들을 쓰고 엣지 런타임에서는 wasmtime을 씁니다.

## 경계

`wit/cwist.wit`는 `world cwist-guest`를 정의합니다. 이 world는
`include/cwist/wasm/wasm_entry.h`에 대응하는 컴포넌트 모델 쪽 인터페이스입니다.

- `dispatch(request: list<u8>) -> result<list<u8>, dispatch-error>`:
  직렬화한 HTTP/1.1을 받아 직렬화한 HTTP/1.1을 돌려줍니다. 지금 `_cwist_wasm_dispatch`가
  처리하는 것과 정확히 같으므로 앱 쪽 파서는 바꿀 필요가 없습니다.
- `use-session(secret: option<string>)`: 호스트가 주입하는 세션 서명 시크릿입니다.
  `_cwist_wasm_use_session`과 계약이 같습니다.
- 지금은 `_cwist_wasm_dispose`를 명시적으로 한 번 더 호출해야 하는 버퍼 해제가 암묵적으로
  바뀝니다. canonical ABI가 결과를 게스트 선형 메모리 밖으로 복사하고, 게스트는 반환한 뒤 자기
  버퍼를 직접 해제합니다.
- 스트리밍은 별도의 `cwist-guest-stream` world에 있으며 0.3 전용입니다.
  `host.send-chunk`가 백프레셔를 걸면서 청크를 전달하고,
  `dispatch-stream`은 `_cwist_wasm_dispatch_stream`에 대응합니다. 이미 반영했고
  스모크 테스트도 마쳤습니다. 자세한 내용은 아래에 있습니다.

## 툴체인 현황 (2026-09-21 측정)

- WASI 0.3: WASI 서브그룹이 비준했습니다. `wasi:cli 0.3.0`이 공식 버전이며
  컴포넌트 모델 async를 네이티브로 지원합니다.
- wasi-sdk 34(2026-08-25): `wasm32-wasip3` sysroot가 들어 있습니다. CWIST는
  `make wasip2-smoke WASIP2_TARGET=wasm32-wasip3`으로 수정 없이 빌드하고 링크할 수 있습니다.
  wasip3 libc가 해당 심볼을 제공하므로 레시피가 `-lwasi-emulated-pthread`를 자동으로 뺍니다.
  p1과 p2 sysroot에서는 이 라이브러리를 그대로 씁니다.
- wasmtime 48: 이렇게 만든 컴포넌트를 실행합니다. 시작, 인메모리 디스패치,
  소켓 listen이 모두 동작합니다.
- jco 1.34.0: 0.2 컴포넌트와 0.3 컴포넌트를 모두 JS로 트랜스파일합니다. 0.3 export는
  async 함수로 lowering되고, WASI 0.3 import는
  `@bytecodealliance/preview3-shim`이 채웁니다. 이 shim은 아래에서 평가합니다.

## 평가 완료: preview3-shim (2026-09-23)

`make component-smoke-p3`는 디스패치 게스트 전체를 0.3 컴포넌트로 실행합니다. 같은 게스트 C 소스를
wasi-sdk 34 이상에서 `wasm32-wasip3`용으로 빌드하고, `wasm-tools component embed`로 컴포넌트로
만들고, jco 1.34로 트랜스파일한 다음, node에서 preview3-shim 0.6.1로 호스팅해 0.2 스모크와 같은
어서션 다섯 개를 실행합니다. 결과는 PASS입니다. 주의할 점은 모두 호스트 쪽에 있습니다.

- node에 `--experimental-wasm-jspi`가 필요합니다. canonical ABI의 async lowering을
  JSPI가 구동하기 때문입니다. Makefile이 이 플래그를 넘기며, 브라우저 플래그를 어떻게 할지는
  정해 두지 않았습니다.
- jco는 0.3 export를 모두 async 함수로 lowering하므로 wasip3 게스트에서는
  `handle()`이 Promise를 반환합니다. `wasm/npm/component.js`가 이를 감지하므로
  두 타깃 모두에서 `await`가 똑같이 동작합니다.
- preview3-shim은 작업이 끝난 뒤에도 node 이벤트 루프를 살려 두므로
  스모크가 명시적으로 종료합니다.

## 반영 완료: 스트리밍과 SSE용 네이티브 async (2026-09-23)

SSE 경로는 현재 Emscripten에서 EM_JS 청크 콜백으로 동작합니다. 이 경로의 0.3 형태가 wit/cwist.wit의
`cwist-guest-stream` world이며, async 호스트 import인 `host.send-chunk`와 동기 export인
`dispatch-stream`으로 이루어집니다. `make component-stream-smoke-p3`가 이를 엔드투엔드로
검증합니다. SSE 라우트(`/events`)가 `cwist_app_dispatch_stream()`을 거쳐 디스패치되고, 직렬화한
청크가 하나씩 JS 호스트의 `sendChunk` 구현으로 넘어가며, 헤드가 먼저 오는 청크 순서를 어서션으로
확인합니다.

펌프에는 continuation 재작성이 필요 없었습니다. 청크 싱크가 async import를 시작하고, 호출이 바로
반환하지 않으면 waitable set에서 블로킹합니다. export 태스크는 펌프 도중에 멈췄다가 호스트가
호출을 resolve하면 다시 실행되므로, `cwist_app_dispatch_stream()`의 동기 `write_fn` 루프는 수정
없이 그대로 돕니다. 백프레셔는 호스트가 resolve를 늦추는 것만으로 자연스럽게 생깁니다. 이 기능을
반영하기 전에 스파이크로 확인한 내용은 다음과 같습니다. `async func`는 WIT에서 파싱과 검증을
통과합니다. wit-bindgen 0.62가 생성하는 waitable-set 및 callback 바인딩은 wasi-sdk 34에서
wasm32-wasip3용으로 컴파일됩니다. jco는 사용자 정의 호스트 import를 일반 ESM import로 노출하며,
스모크와 번들러를 쓰는 모든 사용자는 이 방식으로 `sendChunk`를 연결합니다.

npm 어댑터는 이 world를 `handle.stream(init, onChunk)`로 노출합니다.
`cwist-wasm/component`의 `createStreamHost()`가 `c4punks:cwist/host`
import이며, 같은 객체를 `streamHost`로 바인딩하면 청크가 진행 중인 스트림의
콜백으로 전달됩니다. 콜백이 실패하면 게스트에는 `send-chunk`의 `err` 분기로 전달되어
펌프가 중단되고, `stream()`은 콜백이 던진 에러 그대로 reject됩니다.
`make component-stream-smoke-p3`는 이 중단 경로까지 포함해 어댑터를 거쳐 게스트를 실행합니다.

이 world는 wasm32-wasip3에서만 빌드합니다. 0.2 컴포넌트는 async import를 lowering할 수 없기
때문입니다. 바인딩은 world별로 생성하며(`wit-bindgen --world`), `wasm-tools component embed`에는
world를 명시적으로 지정합니다(`--world cwist-guest[-stream]`).

## 해결됨: wasip3의 소켓 요청 경로 (2026-09-22 조사)

예전에는 wasip3 소켓 서버가 첫 HTTP 요청을 받으면 `serialize_headers`(`res->version->data`,
http.c:1885)에서 범위 밖 읽기로 트랩이 났습니다. 접근한 주소는 엉뚱한 음수 주소(~`0xffff9c00`)였고,
응답 객체는 send 호출 직전까지 멀쩡했습니다. 조사는 wasi-sdk 34, wasmtime 49, `-O1`과 `-O2`,
1 KiB와 2 KiB부터 8 KiB와 16 KiB까지의 버퍼 크기로 진행했으며, 소거법으로 다음을 밝혔습니다.

- CWIST의 메모리 버그가 아닙니다. 응답 객체는 send 호출 지점에서 유효하며,
  문제가 된 접근은 p3로 전환한 소켓 경로가 실행된 뒤에만
  오동작합니다.
- 버퍼 크기 문제가 아닙니다. 16배 범위에 걸쳐 똑같은 폴트가 납니다.
- 코드 생성에 민감합니다. 진입부에 출력문을 넣자 한 번 증상이 사라졌고, 그 때문에
  조사가 sibling call 제거라는 막다른 길로 빠졌습니다. 그 플래그만으로는
  `-O2`가 고쳐지지 않습니다.
- 근본 원인은 **스택 고갈**입니다. p3의 async lowering이 프레임 구성에 끼어들면
  wasm-ld의 기본 스택 64 KiB는 소켓 서빙 체인을 감당하기에 너무
  작습니다. `-z stack-size=131072`를 주면 `-O1`과 `-O2`에서 항상
  통과합니다. Makefile은 wasip2와 wasip3 게스트를 모두
  `-Wl,-z,stack-size=$(WASIP2_STACK_BYTES)`(기본값 1 MiB)로 링크하므로
  wasip3도 여유 있게 감당합니다.

CWIST 없이 accept, read, write만 하는 순수 BSD 소켓 최소 재현 코드는 같은 툴체인에서 수정 없이
통과하므로, 프레임이 작은 게스트는 영향을 받지 않습니다. 기본 한도를 넘기는 원인은 CWIST의 요청 및
응답 스택 버퍼 약 24 KiB에 p3 lowering 오버헤드가 더해진 것입니다.

## 단계

1. **WIT와 검증 (반영 완료).** world 정의, `make wit-check`,
   `make jco-transpile`, 그리고 이 문서입니다.
2. **jco 브라우저 스파이크 (반영 완료).** `tests/wasm_component_guest.c`는 wit-bindgen의
   canonical ABI shim을 통해 cwist-guest world를 export하는 디스패치 게스트입니다.
   공용 헬퍼는 `include/cwist/wasm/wasm_component.h`에 있습니다.
   `make component-smoke`는 이 게스트를 wasm32-wasip2용으로 빌드하고,
   `wasm-tools component embed`로 컴포넌트로 만들고, jco로 트랜스파일한 다음,
   `createCwistFromComponent` 어댑터(`wasm/npm/component.js`)를 거쳐 node에서 실행합니다.
   이때 Emscripten 래퍼 테스트와 같은 어서션을 쓰며, 서명 쿠키 세션 왕복과
   dispatch-error variant도 포함합니다. WASI
   import는 `@bytecodealliance/preview2-shim`이 채웁니다. 브라우저
   패키징의 게이트는 `make component-browser-smoke`입니다.
   `--no-nodejs-compat`로 다시 트랜스파일한 결과와 어댑터가 node 전용 import 없이
   esbuild의 `--platform=browser`로 번들되어야 합니다. 번들러를 쓰는 사용자에게
   필요한 성질이 바로 이것입니다. 번들 자체는 wasm 샤드를 fetch로 불러오며
   스모크에서는 실행하지 않습니다. npm 패키지는
   exports 맵(`cwist-wasm/component`)으로 어댑터를 노출합니다.
   Emscripten은 이와 상관없이 계속 지원합니다.
3. **0.3 전환 (조건부).** 두 선행 조건 모두 평가를
   통과했고, 스트리밍 경계는
   `cwist-guest-stream`에 반영했습니다. npm 어댑터에는 JS 진입점도 있습니다.
   `handle.stream()`이며 Emscripten 경로의 `Module.cwistStreamChunk`에
   대응합니다. 전환 전에 남은 일은 두 가지입니다. node와 브라우저에서 JSPI가
   플래그 없이 제공되는지 추적해야 하고, SSE 예제를
   EM_JS 콜백에서 옮겨야 합니다. 그 뒤에야 Emscripten 빌드를 CI에서 뺍니다.

   2026-10-20에 확인한 상태는 다음과 같습니다.
   - node에서 JSPI는 아직 플래그가 필요합니다. Node v24.16.0(`node --version`)에서
     `WebAssembly.promising`과 `WebAssembly.Suspending`은
     `--experimental-wasm-jspi`가 없으면 undefined이고 있으면 정의됩니다. 0.3
     스모크 타깃은 지금도 이 플래그를 넘깁니다. 브라우저 JSPI는 확인하지 않았습니다.
   - `example/` 아래에는 EM_JS 청크 콜백이나
     `cwist_app_dispatch_stream()`을 호출하는 예제가 없습니다. 콜백은
     `include/cwist/wasm/wasm_entry.h`에 정의되어 있으므로, 아직 옮길 예제가
     없습니다. 플래그 조건이 바뀔 때까지 3단계는 열어 둡니다.

## 브라우저 런타임 게이트 (WASI 0.2)

`make component-browser-smoke`는 여전히 패키징만 확인합니다. `make component-browser-test`는 그
빌드를 실행한 다음, 생성된 번들과 실제 WASM 샤드를 Playwright로 헤드리스 Chromium에서 실행합니다.
먼저 테스트 전용 의존성과 브라우저를 설치하세요.

```sh
npm ci --prefix tests/browser --ignore-scripts --no-audit --no-fund
(cd tests/browser && npx --no-install playwright install --only-shell chromium)
make component-browser-test NODE="$(command -v node)"
```

Linux CI에서는 Playwright 설치 명령에 `--with-deps`를 추가하세요. lockfile이 Playwright 버전을
고정하므로 Chromium 리비전도 함께 고정되며, 둘 다 프로덕션 `cwist-wasm` 패키지에는 들어가지
않습니다. 기존 컴포넌트 선행 조건(wasi-sdk 25, wasm-tools, wit-bindgen, jco)도 그대로 필요합니다.

러너는 생성된 산출물 가운데 허용 목록에 있는 것만 메모리에 올려 루프백 전용 임시 포트로
서빙합니다. GET `/hello`, 응답 헤더, 그리고 POST `/echo`를 확인하며, POST에는 Node 스모크와 같은
NUL 없는 바이너리 페이로드를 씁니다. 픽스처가 C 문자열을 쓰므로 임의의 NUL 바이트까지 검증하는
것은 아닙니다. 러너는 브라우저 어서션이 구조화된 결과를 돌려주고 WASM 샤드 요청이 실제로 발생해야
통과로 봅니다. 페이지 예외, 로드 실패, 의존성 누락, 타임아웃은 건너뛰지 않고 실패로 처리합니다.
종료할 때 브라우저와 서버를 닫습니다.

이 타깃은 네거티브 컨트롤 두 가지도 실행합니다. WASM 샤드를 불러올 수 없는 경우와 브라우저 예외를
주입한 경우입니다. 둘 다 각자의 진단 메시지를 내고 종료 코드 1로 끝나야 하며, 크래시나 타임아웃,
브라우저 누락은 기대한 실패로 인정하지 않습니다. 이미 빌드한 산출물로 다시 실행하려면 다음 명령을
씁니다.

```sh
node tests/browser/run.mjs --self-test
```

이 게이트는 Chromium의 WASI 0.2만 다룹니다. Service Worker 커버리지, WASI 0.3과 JSPI 지원,
Emscripten 대체까지 보장하지는 않습니다.

## 2단계를 구현하며 확인한 사실

- 처음 작성한 WIT는 wit-bindgen 검증을 한 번도 통과하지 못했습니다. 에러
  variant가 패키지 최상위에 있었기 때문입니다. 이를 `guest`
  인터페이스 안으로 옮겼고, 이제 `make wit-check`가 world를 실제로 검증합니다.
- `wasm-tools component embed`(1.259)는 최종 컴포넌트를 한 단계로
  만들어 냅니다. cwist-guest world를 wasi-sdk의 component-type
  섹션에 병합하므로 `component new` 단계를 따로 거칠 필요가 없습니다.
- wit-bindgen 0.62는 게스트 export를 bool을 반환하는 일반 C 함수로
  lowering하며, ok와 err는 출력 파라미터로 받습니다. 생성된 `cabi_post` 훅이 해제하므로
  반환하는 `list<u8>`은 libc로 할당한 것이어야 합니다. `cwist_alloc`은
  `__wasi__`에서 libc 기반이므로 디스패치 응답을 그대로 넘길 수 있고,
  설계한 대로 명시적인 dispose 진입점이 사라집니다.
- wit/에 world가 두 개 있으면 wit-bindgen과 `wasm-tools component
  embed` 모두 `--world`를 명시해야 합니다. 바인딩은 .wit-bindings 아래
  world별 디렉터리에 생성되고, 게스트마다 자기
  component-type 오브젝트를 링크합니다.

## 비목표

- 어느 단계에서도 `cwist-wasm` npm 래퍼의 ABI를 깨지 않습니다.
- 3단계가 끝나기 전에는 Emscripten 빌드를 제거하지 않습니다.
