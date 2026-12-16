# WASM에서 동작하는 CWIST (레거시 Emscripten)

> [!NOTE]
> Emscripten 브라우저 번들은 WASI 컴포넌트 파이프라인으로 대체되었습니다(이슈 #203).
> 지원하는 WASM 타깃은 [wasm-component.md](wasm-component.md)를
> 보세요.

CWIST는 원래 Emscripten으로 WebAssembly에 컴파일해 JS에서 구동했습니다. HTTP 요청이 바이트로
들어가면 라우터, 미들웨어, 핸들러가 WASM 안에서 실행되고, 직렬화한 HTTP 응답은 WASM 힙을 가리키는
제로 카피 `Uint8Array` 뷰로 돌아옵니다.

이 페이지는 지원 범위, 빌드 방법, 그리고 두 가지 연동 지점(`cwist_app_dispatch_memory`와 TypedArray
헬퍼)을 설명합니다. 그대로 실행할 수 있는 저수준 예제 전체는 `tests/wasm_smoke.c`에 있고, Service
Worker 호스트 뒤에서 동작하는 완전한 앱은 `example/wasm-service-worker/`에 있습니다.

## 빌드

Emscripten 툴체인(`emcc`, `emar`)이 필요하고, 스모크 테스트에는 `node`도
필요합니다.

```sh
make wasm               # libcwist_wasm.a 생성
make wasm-smoke         # tests/wasm_smoke.c를 빌드해 node에서 실행
```

WASM 아카이브는 네이티브 라이브러리와 별개인, 더 작은 빌드입니다. `make test`와 `make all`에는
포함되지 **않습니다**.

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

의도적으로 뺀 것은 소켓과 accept 루프, TLS와 BoringSSL, QUIC와 HTTP/3, gRPC(HTTP/2 필요), WebSocket
전송, 스레드와 스케줄러, 압축, DB 풀과 동기화 클라이언트입니다.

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

## 제로 카피 뷰: `cwist/wasm/typedarray.h`

이 헤더는 Emscripten 빌드 전용입니다. 포함하면 C 배열을 JS에 typed array 뷰로 노출하고
`Module.cwistView` 헬퍼 번들을 설치할 수 있습니다.

```c
static const int32_t g_samples[] = {10, -20, 30, 40};
CWIST_WASM_EXPOSE_I32(samples, g_samples, 4)
CWIST_WASM_INSTALL_VIEWS()
```

`CWIST_WASM_INSTALL_VIEWS()`는 번역 단위 한 곳에서 한 번만 전개해야 하고, JS 콜백이 하나라도
실행되기 전에 `main()`에서 한 번 호출해야 합니다. 이 매크로는 다음을 설치합니다.

- `Module.cwistView.u8(ptr, n)`  -> `Uint8Array`
- `Module.cwistView.i32(ptr, n)` -> `Int32Array`
- `Module.cwistView.f64(ptr, n)` -> `Float64Array`

뷰는 모두 복사 없이 WASM 힙을 직접 가리킵니다. `CWIST_WASM_EXPOSE_*`는 JS에서 호출할 수 있는
`_<name>_ptr()`와 `_<name>_len()` 접근자를 생성합니다.

## WASM에서의 데이터베이스

SQLite가 `libcwist_wasm.a`에 함께 컴파일되므로 `cwist_db`는 WASM에서도 동작합니다. blob을 다루는
진입점이 두 개 있으며, WASM 인스턴스 밖에 상태를 저장하는 엣지 호스트에
알맞습니다.

- `cwist_db_serialize(db, &out, &out_len)`는 데이터베이스 이미지를 호출자가 소유하는
  버퍼로 덤프합니다. 이 버퍼는 `cwist_free()`로 해제합니다.
- `cwist_db_open_memory(&db, buf, len, readonly)`는 직렬화한 이미지에서 데이터베이스를
  엽니다. 이미지를 복사하므로 버퍼는 호출자가 계속 소유합니다.
  이미지는 NULL이 아니어야 합니다. "빈 것"을 여는 호출은 의도적으로 에러로 처리합니다.

일반적인 왕복 흐름은 이렇습니다. `:memory:`를 열고 마이그레이션을 적용한 뒤 읽기 요청을 처리하고,
그다음 호스트로 다시 직렬화하거나 호스트 이미지의 읽기 전용 사본을 엽니다. `cwist_db_query()`는 행을
객체로 이루어진 cJSON 배열로 반환하며 값은 모두 문자열입니다. SQLite `exec` 콜백의 동작 그대로입니다.

## `cwist_db`가 번들 크기에 미치는 영향

`src/core/db/db.c`와 `lib/sqlite3/sqlite3.c`를 추가하면 SQLite 전체가 아카이브에 들어옵니다.
Emscripten 5.0.0에서 이 브랜치와 db 추가 이전 트리를 비교해 측정한 결과입니다.

| 산출물 | 이전 | 이후 | 비율 |
|---|---|---|---|
| `libcwist_wasm.a` | 328,518 B | 1,703,706 B | 5.2x |
| 링크한 `wasm_smoke.wasm` | 67,267 B | 1,052,405 B | 15.7x |

아카이브는 5배 커지는데 링크한 스모크 바이너리는 16배 커집니다. 스모크 테스트가 직접 db 왕복을
수행하고, 그 과정에서 cJSON 쿼리 결과 생성 코드까지 링크에 끌려오기 때문입니다. 사용자 입장에서
측정한 결과(2026-09-21)는 다음과 같습니다. 아카이브는 오브젝트 단위로 링크되고 핵심 WASM 오브젝트
가운데 `cwist_db_*`를 참조하는 것이 없으므로, db를 쓰지 않는 앱은 약 64.8 KB로 링크됩니다. db 추가
이전과 같은 크기입니다. `cwist_db_*`를 호출하는 앱만 약 1 MB짜리 amalgamation을 끌어오며, 이는
SQLite에서 실제로 도달 가능한 핵심 코드입니다. emcc -O2가 이미 모듈 간 DCE를 수행하므로
`-ffunction-sections`와 `--gc-sections`를 써도 약 300 B밖에 줄지 않습니다.

**결정(이슈 #93): 옵트아웃 빌드나 분리 빌드는 두지 않습니다.** 링크 크기 비용은 db 사용자만
부담하고, 그 비용은 SQLite 자체에서 나옵니다. 아카이브를 분리해도 이 비용은 줄지 않고
db 사용자가 아카이브 두 개를 링크해야 할 뿐입니다. 약 1 MB가
문제가 된다면 패키징이 아니라 `SQLITE_OMIT_*`로 기능을 빼는 쪽으로
해결해야 합니다.

## 세션과 쿠키

세션은 **클라이언트 측 서명 쿠키**(base64 JSON 페이로드에 HMAC-SHA256 적용)입니다. 세션 상태가
요청과 함께 이동하므로 인스턴스 수명은 상관이 없습니다. WASM 인스턴스가 바뀌어도 유지되어야 하는
것은 서명 시크릿뿐입니다. Phase 3 영속성 모델(이슈 #93)은 다음과 같습니다.

- **시크릿을 고정하세요.** 호스트가 보관하는 시크릿으로 `cwist_app_use_session(app, secret)`을
  호출하세요. 예를 들어 fetch 계층에 넣어 둔 상수나, KV 또는 localStorage에
  저장해 두고 시작할 때 가져오는 값을 쓸 수 있습니다. 부팅할 때마다 새로 만드는
  시크릿은 호스트가 모듈을 재활용할 때마다 모든 세션을 무효화합니다.
  자동 생성은 프로세스가 계속 살아 있는 네이티브 서버를 위한 편의
  기능입니다. WASM에서는 `/dev/urandom`이 없으면 `crypto.getRandomValues`나
  `getentropy()`로 폴백합니다. 데모에는 괜찮지만 프로덕션에는
  맞지 않습니다.
- **JS 주입 지점.** `CWIST_WASM_DEFINE_ENTRY`로 빌드한 모듈은
  `_cwist_wasm_use_session(secret)`을 export합니다. npm 래퍼는 이를
  `handle.useSession(secret)`으로 노출합니다. 세션을 쓰는 첫 디스패치 전에
  호출해야 하며, 무작위 개발용 시크릿을 쓰려면 `null`을 넘깁니다. 래퍼는 바인딩 시점에
  선언형 `Module.cwistSessionSecret` 문자열도 한 번 적용합니다.
  시크릿을 교체하면 기존 세션이 모두 무효화되며,
  강제 로그아웃은 이 방식으로 구현합니다.
- **암호화 코드는 번들되어 있습니다.** WASM 빌드는
  `include/cwist/core/crypto/sha256.h`의 헤더 전용 SHA-256과 HMAC으로 쿠키 서명을 검증합니다.
  OpenSSL은 `libcwist_wasm.a`에 링크하지 않습니다. 그래서 이제 Emscripten에서도 세션이 실제로
  동작합니다. Phase 3 이전에는 세션을 링크할 방법이 없었습니다.
- **쿠키는 호스트가 실어 나릅니다.** Service Worker나 fetch를 가로채는
  호스트는 디스패치 응답의 `Set-Cookie` 헤더를 자기 쿠키 저장소에
  복사해 두고, 이후 요청에는 저장해 둔 `Cookie` 헤더를 실어 보내야
  합니다. 브라우저의 문서 쿠키 저장소는 SW가 처리하는 fetch 이벤트에
  자동으로 전달되지 않기 때문입니다.

`tests/wasm_stream.c`(네이티브), Emscripten 스모크 테스트, `make wasm-wrapper-test`로 엔드투엔드
검증했습니다. `make wasm-wrapper-test`는 JS 쪽 `useSession` 왕복과 교체한 시크릿의 거부를
확인합니다. 한 앱 인스턴스에서 설정한 세션은 같은 고정 시크릿을 쓰는 두 번째 인스턴스에서 그대로
읽히고, 다른 시크릿에서는
거부됩니다.

## 경계를 넘나드는 스트리밍

`cwist_app_dispatch_memory()`는 요청 전체를 넣고 응답 전체를 받는 방식입니다.
Phase 3는 **경계**에 스트리밍을 추가합니다. 핸들러는 여전히 응답 본문을 메모리에 만듭니다.
청크 단위로 본문을 만드는 핸들러 API는 이제
`cwist_http_response_stream_begin/write/end`로 제공하며, 아래 "스트리밍 프로듀서" 절에서
설명합니다.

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

표준 진입 매크로인 `CWIST_WASM_DEFINE_ENTRY`는 `_cwist_wasm_dispatch_stream`도 export합니다.
호스트가 `Module.cwistStreamChunk(ptr, len)`을 정의해 두면 이 함수가 청크를 하나씩
그쪽으로 넘깁니다. 받은 청크는 `ReadableStream`으로 조립하거나
JS에서 모으면 됩니다.

## 실행 가능한 예제: Service Worker 앱

`example/wasm-service-worker/`(이슈 #93 Phase 4)는 라우팅, zod 검증, 템플릿 렌더링, `cwist_db`,
세션을 한데 쓰는 엔드투엔드 앱이며, fetch를 가로채는 Service Worker 호스트 뒤에서
동작합니다.

- `app.c`: `build.sh`가 `app.js`와 `app.wasm`으로 컴파일하는 CWIST 앱입니다.
  `GET /`는 세션 방문 횟수와 항목 목록을 담은 템플릿 페이지를
  렌더링합니다. `POST /items`는 JSON 본문을 zod로 검증한 뒤 인메모리
  `cwist_db`에 삽입합니다. `GET /items`는 행을 JSON으로 반환합니다.
  `GET /items/image`는 직렬화한 SQLite 이미지를 반환합니다. 이 이미지는
  `cwist_db_serialize`의 결과이며 엣지 호스트라면 영속 저장할 blob입니다.
  등록하지 않은 라우트는 라우터의 404로 넘어갑니다.
- `sw.js`: 호스트입니다. 같은 출처의 GET과 POST fetch를 가로채 모듈의
  진입점으로 디스패치합니다. 직렬화 방식은
  `wasm/npm/index.js`와 같으며, 예제가 독립적으로 동작하도록 인라인했습니다.
  `_cwist_wasm_use_session`으로 세션 시크릿을 고정하고 세션 쿠키도
  직접 실어 나릅니다. Service Worker는 문서 쿠키 저장소를 볼 수 없으므로,
  디스패치 응답의 `Set-Cookie`를 인메모리 저장소에 담아 두었다가
  이후 요청에 `Cookie` 헤더로 다시 보냅니다.
- `smoke.js`: cwist-wasm 래퍼로 같은 모듈을 실행하는 node
  스모크입니다. 200, 400, 201, 404 경로와 db 이미지 엔드포인트, 그리고
  모듈 인스턴스가 바뀌어도 세션이 유지되는지를 확인합니다. Service Worker 자체는
  브라우저에서 수동으로 검증하며, 절차는 예제의 README에 있습니다.

CI(`.github/workflows/wasm.yml`)에서 빌드하고 실행합니다. 빌드 방법과 로컬 서빙 방법은
예제의 README.md를 보세요.

## 아직 다루지 않는 것

- WASI 0.2(`wasm32-wasip2`)는 이제 지원하며 CI 게이트도 있습니다.
  `docs/ko/api/wasi.md`를 보세요. Cloudflare Workers와 Fastly Compute는 아직
  평가하지 않았으며, 이 페이지의 내용은 모두 Emscripten `Module` 호스트를 전제로 합니다.
- 배포된 npm 패키지나 릴리스 산출물이 없습니다. 지금은 모든 사용자가
  `make wasm`으로 소스에서 빌드합니다.
- WASM CI가 없습니다. `wasm-smoke`는 수동 확인이므로 `WASM_SRCS`나
  `typedarray.h`, `EM_JS` 관련 코드를 건드리기 전에 실행하세요.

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
