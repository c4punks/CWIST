# WebAssembly에서 동작하는 CWIST (WASI 컴포넌트 파이프라인)

> [!NOTE]
> 레거시 Emscripten 브라우저 번들은 은퇴했고 WASI 컴포넌트 파이프라인으로
> 대체되었습니다(이슈 #203). WIT 계약, WASI 0.2/0.3 세부 사항, 브라우저 및 Node
> 트랜스파일링 내부 구조는 [wasm-component.md](wasm-component.md)를,
> 독립형 WASI 소켓 서버는 [wasi.md](wasi.md)를 참고하세요.

CWIST는 `wasi-sdk`를 통해 WASI 컴포넌트(`wit/cwist.wit`,
`world cwist-guest` / `world cwist-guest-stream`)로 컴파일되며,
`jco` 트랜스파일링과 `cwist-wasm` 어댑터(`wasm/npm/`)를 통해 JS에서 구동됩니다.
HTTP/1.1 요청이 바이트로 들어가면 라우터, 미들웨어, 핸들러가 WASM 게스트 안에서
실행되고, 직렬화한 HTTP 응답이 호스트로 돌아옵니다.

이 페이지는 지원 범위, 빌드 및 테스트 방법, 그리고 인메모리 디스패치, 데이터베이스,
세션, 스트리밍 API를 설명합니다. 최소 게스트 예제는 `tests/wasm_component_guest.c`에,
Service Worker 호스트 뒤에서 `app.component.wasm`으로 실행되는 전체 앱은
`example/wasm-service-worker/`에 있습니다.

## 빌드

`wasi-sdk`(`WASI_SDK`), `wit-bindgen`, `wasm-tools`, `wasmtime`과 `jco`
트랜스파일링 및 어댑터 테스트를 위한 `node`/`npm`이 필요합니다.

```sh
make component-guest     # .component-build/<target>/guest.component.wasm 생성
make component-smoke     # jco 트랜스파일 후 tests/wasm_component_test.js 실행
make wasm-dist           # component-smoke 실행 후 dist/cwist-wasm-<version>.tgz 패키징
make wasm-sw-example     # example/wasm-service-worker/build/app.component.wasm + site/ 빌드
make wasm-sw-smoke       # node에서 example/wasm-service-worker/smoke.js 실행
```

WASI 컴포넌트 빌드는 네이티브 라이브러리와 별도이며 `make test`나 `make all`에는
포함되지 **않습니다**. WASI 0.3(`wasm32-wasip3`) 게스트와 `cwist-guest-stream`
기반 SSE 스트리밍은 [wasm-component.md](wasm-component.md)의
`make component-smoke-p3`, `make component-stream-smoke-p3`를 참고하세요.

## WASM 빌드에 들어가는 것

소켓에 의존하지 않는 서브시스템만 들어갑니다.

- 앱 디스패치: 라우터(`mux`), 미들웨어 파이프라인, 설정, 로거,
  인메모리 요청 디스패치(`app.c`)
- HTTP/1.1 파서와 시리얼라이저, 쿼리 문자열, 쿠키, 세션
- `sstring`, 아레나와 할당자, siphash
- JSON(`json_builder`, `json_heal`, cJSON)
- 검증(`zod`, `validation/bind`)
- 템플릿과 HTML(`template`, `html/builder`, `html/component`,
  `html/css_composer`), 페이지와 프래그먼트 응답(`net/http/html_response`),
  콘텐츠 해시를 붙인 인메모리 에셋(`sys/app/assets`).
  [html.md](html.md#wasm에서-같은-뷰-렌더링하기)를 참고하세요.
- `cwist_db`(SQLite). blob 형태의 데이터베이스에 쓰는 `cwist_db_open_memory()`와
  `cwist_db_serialize()`도 포함합니다.

의도적으로 뺀 것은 네이티브 소켓과 accept 루프, TLS와 BoringSSL, QUIC와 HTTP/3,
gRPC(HTTP/2 필요), WebSocket 전송, 스레드와 스케줄러, 압축, DB 풀과 동기화
클라이언트입니다.

## JS에서 요청 디스패치하기

`cwist_app_dispatch_memory()`는 요청 하나를 통째로 앱에 통과시키고 직렬화한 HTTP 응답을
반환합니다. 요청 전체를 넣고 응답 전체를 받는 방식입니다. 스트리밍 전달은 아래의
`cwist_app_dispatch_stream()`과 `cwist_stream_req_begin/feed/end`를 참고하세요.

```c
char *res_buf = NULL;
size_t res_len = 0;
cwist_app_dispatch_memory(app, req_buf, req_len, &res_buf, &res_len);
/* res_buf는 힙에 할당됩니다. 다 쓰면 cwist_free()로 해제하세요 */
```

게스트 컴포넌트는 `<cwist/wasm/wasm_component.h>`를 포함해 `cwist_app`을
`wit/cwist.wit`의 `dispatch` 및 `use-session` export에 연결합니다. JS 쪽에서는
`wasm/npm/component.js`의 `createCwistFromComponent()`가 fetch 형태의
`handle({ method, path, headers, body })` 함수를 제공합니다.

## WASM에서의 데이터베이스

SQLite가 `libcwist_wasip2_<target>.a`에 함께 컴파일되므로 `cwist_db`는 WASM에서도
동작합니다. blob을 다루는 진입점이 두 개 있으며, WASM 인스턴스 밖에 상태를 저장하는
엣지 호스트에 알맞습니다.

- `cwist_db_serialize(db, &out, &out_len)`는 데이터베이스 이미지를 호출자가 소유하는
  버퍼로 덤프합니다. 이 버퍼는 `cwist_free()`로 해제합니다.
- `cwist_db_open_memory(&db, buf, len, readonly)`는 직렬화한 이미지에서 데이터베이스를
  엽니다. 이미지를 복사하므로 버퍼는 호출자가 계속 소유합니다.
  이미지는 NULL이 아니어야 합니다. "빈 것"을 여는 호출은 의도적으로 에러로 처리합니다.

일반적인 왕복 흐름은 이렇습니다. `:memory:`를 열고 마이그레이션을 적용한 뒤 읽기 요청을 처리하고,
그다음 호스트로 다시 직렬화하거나 호스트 이미지의 읽기 전용 사본을 엽니다. `cwist_db_query()`는 행을
객체로 이루어진 cJSON 배열로 반환하며 값은 모두 문자열입니다. SQLite `exec` 콜백의 동작 그대로입니다.

정적 아카이브 링크는 필요한 오브젝트만 끌어오고 핵심 WASM 오브젝트는 `cwist_db_*`를
참조하지 않으므로, `cwist_db_*`를 호출하지 않는 앱은 SQLite 크기 부담이 없습니다.
`cwist_db_*`를 사용하는 앱만 SQLite를 링크하며 `-Wl,--gc-sections`가 미사용 섹션을
제거합니다.

## 세션과 쿠키

세션은 **클라이언트 측 서명 쿠키**(base64 JSON 페이로드에 HMAC-SHA256 적용)입니다. 세션 상태가
요청과 함께 이동하므로 인스턴스 수명은 상관이 없습니다. WASM 인스턴스가 바뀌어도 유지되어야 하는
것은 서명 시크릿뿐입니다.

- **시크릿을 고정하세요.** 호스트가 보관하는 시크릿으로 `cwist_app_use_session(app, secret)`을
  호출하세요. 예를 들어 fetch 계층에 넣어 둔 상수나, KV 또는 localStorage에
  저장해 두고 시작할 때 가져오는 값을 쓸 수 있습니다. 부팅할 때마다 새로 만드는
  시크릿은 호스트가 컴포넌트를 재활용할 때마다 모든 세션을 무효화합니다.
- **JS 주입 지점.** `world cwist-guest`를 구현한 컴포넌트는
  `use-session(secret: option<string>)`을 export합니다. `cwist-wasm` 어댑터는 이를
  `handle.useSession(secret)`으로 노출합니다(세션을 쓰는 첫 디스패치 전에 호출해야 하며,
  무작위 개발용 시크릿은 `null`을 넘깁니다). 바인딩 시점에 선언형
  `component.cwistSessionSecret` 문자열도 한 번 적용합니다. 시크릿을 교체하면 기존
  세션이 모두 무효화됩니다.
- **암호화 코드는 번들되어 있습니다.** WASM 빌드는
  `include/cwist/core/crypto/sha256.h`의 헤더 전용 SHA-256과 HMAC으로 쿠키 서명을 검증합니다.
  OpenSSL은 WASM 아카이브에 링크하지 않습니다.
- **쿠키는 호스트가 실어 나릅니다.** Service Worker나 fetch를 가로채는
  호스트는 디스패치 응답의 `Set-Cookie` 헤더를 자기 쿠키 저장소에
  복사해 두고, 이후 요청에는 저장해 둔 `Cookie` 헤더를 실어 보내야
  합니다. 브라우저의 문서 쿠키 저장소는 Service Worker가 처리하는 fetch 이벤트에
  자동으로 전달되지 않기 때문입니다.

`tests/test_wasm_stream.c`(네이티브)와 `make component-smoke`(`tests/wasm_component_test.js`,
JS 쪽 `useSession` 왕복 및 교체한 시크릿 거부 확인)로 엔드투엔드 검증했습니다. 한 컴포넌트
인스턴스에서 설정한 세션은 같은 고정 시크릿을 쓰는 두 번째 인스턴스에서 그대로 읽히고,
다른 시크릿에서는 거부됩니다.

## 경계를 넘나드는 스트리밍

`cwist_app_dispatch_memory()`는 요청 전체를 넣고 응답 전체를 받는 방식입니다.
경계 스트리밍은 전체 요청이나 응답을 하나의 연속 호스트 버퍼에 담지 않고 점진적으로
전달할 수 있게 합니다.

- `cwist_app_dispatch_stream(app, req, req_len, write_fn, ctx)`는 직렬화한 응답을
  싱크 콜백으로 전달합니다. 헤드(상태 줄과 헤더)를
  먼저 보내고, 이어서 본문을 최대 `CWIST_STREAM_CHUNK`(64 KiB) 크기로 잘라
  보냅니다. 싱크가 0이 아닌 값을 반환하면 디스패치를 중단합니다(-2).
- `cwist_stream_req_begin/feed/end`는 요청 본문을 조금씩 조립합니다.
  큰 업로드를 연속된 호스트 버퍼 하나 없이 처리할 수 있습니다. `Content-Length`는
  필수이며 값을 강제합니다. 그다음 `cwist_stream_req_dispatch`가
  스트리밍 응답으로 디스패치합니다.
- `cwist_stream_req_destroy(req)`는 시작만 했거나 일부만 채웠지만 디스패치하지 않을 요청을
  해제합니다. 업로드가 취소되었거나 feed가 실패한 경우가 그렇습니다.
  `cwist_stream_req_dispatch`는 실패하더라도 항상 핸들을 소비하므로, 둘 중 하나만 호출해야
  하고 디스패치한 뒤에는 `cwist_stream_req_destroy`를 호출하면 안 됩니다. NULL을 넘기면 아무
  일도 하지 않습니다.

WASI 0.3 `cwist-guest-stream` 월드(`wit/cwist.wit`)에서는 `dispatch-stream`이
비동기 호스트 import `c4punks:cwist/host.send-chunk`로 각 청크를 전달하며,
`cwist-wasm` 어댑터는 이를 백프레셔가 있는 `handle.stream(init, onChunk)`으로
노출합니다([wasm-component.md](wasm-component.md) 참고).

## 실행 가능한 예제: Service Worker 앱

`example/wasm-service-worker/`는 라우팅, zod 검증, 템플릿 렌더링, `cwist_db`,
서명 쿠키 세션을 한데 쓰는 엔드투엔드 WASI 컴포넌트 앱이며, fetch를 가로채는 Service
Worker 호스트 뒤에서 동작합니다.

- `app.c`: `make wasm-sw-example`이
  `example/wasm-service-worker/build/app.component.wasm`으로 컴파일하고 `jco`로
  Node 및 브라우저용으로 트랜스파일하는 CWIST 앱입니다. `GET /`는 세션 방문 횟수와
  항목 목록을 담은 템플릿 페이지를 렌더링하고, `POST /items`는 JSON 본문을 zod로
  검증한 뒤 인메모리 `cwist_db`에 삽입합니다. `GET /items`는 행을 JSON으로 반환하고,
  `GET /items/image`는 직렬화한 SQLite 이미지(`cwist_db_serialize`)를 반환하며,
  등록하지 않은 라우트는 라우터의 404로 넘어갑니다.
- `sw.js`: `esbuild`로 `build/site/sw.js`에 번들됩니다. 같은 출처의 GET과 POST
  fetch를 가로채 `cwist-wasm` 컴포넌트 어댑터(`wasm/npm/component.js`)로 디스패치하고,
  `useSession`으로 세션 시크릿을 고정하며, 세션 쿠키를 자체 인메모리 저장소로 관리합니다.
- `smoke.js`: 트랜스파일된 컴포넌트를 `cwist-wasm`으로 구동하는 Node 스모크
  (`make wasm-sw-smoke`)입니다. `make wasm-sw-browser-test`는 번들된 Service Worker를
  Playwright 헤드리스 Chromium에서 엔드투엔드로 검증합니다.

CI(`.github/workflows/wasm.yml`)에서 빌드하고 실행합니다.

## 스트리밍 프로듀서 (핸들러가 본문을 청크 단위로 생성)

`cwist_http_response_stream_begin/write/end()`(이슈 #201 Phase 1)는 본문을 버퍼링해서만
만들 수 있던 한계를 없앱니다. 핸들러가 응답을 청크 모드로 전환하고,
본문을 조금씩 쓴 다음, 스트림을 끝냅니다.

- `cwist_app_dispatch_memory()`에서는 프레이밍한 바이트를 버퍼에 모았다가
  다른 본문과 똑같이 직렬화합니다. `Transfer-Encoding: chunked`를 쓰며
  청크 프레이밍은 쓰는 시점에 적용합니다.
- `cwist_app_dispatch_stream()`에서는 쓰기 호출이 곧바로 호스트 싱크에
  도달합니다. 헤드가 먼저 나가며 첫 쓰기 때 지연 전송합니다. 그래서 SSE 방식
  핸들러는 실행 중에도 청크를 전달할 수 있습니다. 백프레셔는 싱크가
  쓰기를 거부하는 형태로 나타나며, 이때 디스패치는 -2를 반환합니다.
- `begin` 전에 대입한 본문은 버립니다. `end` 뒤의 쓰기는 실패합니다.
  `end` 없이 반환한 핸들러는 암묵적으로 마무리합니다.
- `cwist_http_response_stream_write(res, data, 0)`은 아무 일도 하지 않습니다. 빈
  청크는 chunked 종료 표시이므로 스트림 중간에는 내보내지 않습니다.
