# HTML 컴포넌트, 스코프 CSS, 프래그먼트, 에셋

*헤더:* `<cwist/core/html/component.h>`, `<cwist/core/html/css_composer.h>`

컴포넌트는 `<cwist/core/html/builder.h>`의 요소 빌더 위에 만든, 이름이 붙은 렌더 함수입니다. CSS
스코프는 컴포넌트 하나에만 쓰이는 클래스 이름을 내주고, 실제로 쓰인 클래스의 규칙만 내보냅니다.
둘 다 소켓이나 스레드에 의존하지 않는 순수 C 코드이며 WASM 빌드에 포함됩니다.

## 컴포넌트

### `cwist_html_component_create` / `cwist_html_component_destroy`
```c
typedef cwist_html_element_t *(*cwist_html_component_render_fn)(const void *props,
                                                                cwist_html_element_t **children,
                                                                size_t child_count);

cwist_html_component_t *cwist_html_component_create(const char *name,
                                                    cwist_html_component_render_fn render_fn);
void cwist_html_component_destroy(cwist_html_component_t *comp);
const char *cwist_html_component_name(const cwist_html_component_t *comp);
```
`name`은 비어 있으면 안 되며 복사해서 보관합니다. 컴포넌트를 파괴해도 그 컴포넌트가 이미 만든
요소 트리에는 영향이 없습니다.

### `cwist_html_component_instantiate`
```c
cwist_html_element_t *cwist_html_component_instantiate(cwist_html_component_t *comp,
                                                       const void *props,
                                                       cwist_html_element_t **children,
                                                       size_t child_count);
```
렌더 함수를 실행하고 그 루트 요소를 반환합니다. 결과는 `cwist_html_element_create()`의 결과와
똑같이 호출자가 소유합니다. `cwist_html_element_destroy()`로 파괴하거나 부모에 붙이세요.

호출자는 이 함수를 호출하는 순간 `children`의 모든 요소를 넘겨주며, 그 뒤로는 이 요소를 쓰면 안
됩니다. 요소는 렌더 함수로 넘어가고, `comp`가 NULL이면 여기서 파괴됩니다. 각 요소는 한 번만
나열해야 하며, 이미 다른 트리에 속해 있으면 안 됩니다. 다른 항목의 트리도 마찬가지입니다.
`children`은 `child_count`가 0일 때만 NULL일 수 있습니다. 개수가 0이 아닌데 배열이 NULL이면
아무것도 렌더링하거나 해제하지 않고 NULL을 반환합니다. 개별 항목은 NULL이어도 됩니다.

렌더 함수는 받은 자식을 소유합니다. 성공하든 실패하든, 각 자식은 렌더 함수가 반환하는 트리에
들어가거나 렌더 함수가 직접 파괴해야 합니다. 트리에 들어간다는 것은
`cwist_html_element_add_child()`로 붙이거나 루트로 반환한다는 뜻입니다. 실패했을 때 만들다 만
트리를 파괴하면 이미 붙인 자식도 함께 해제되므로, 붙이지 않은 자식에만
`cwist_html_element_destroy()`를 호출하면 됩니다.

`props`는 손대지 않고 그대로 전달하므로, 컴포넌트마다 자기 props 구조체를 정의합니다.

## 스코프 CSS

### `cwist_css_scope_init` / `cwist_css_scope_destroy`
```c
void cwist_css_scope_init(cwist_css_scope *scope, const char *component_name);
void cwist_css_scope_destroy(cwist_css_scope *scope);
```
스코프는 호출자의 저장 공간에 두는 값 구조체입니다. 스코프가 내주는 클래스에는 모두 `-XXXXXXXX`
접미사가 붙습니다. 이 접미사는 `component_name`의 32비트 FNV-1a 해시를 소문자 16진수로 쓴
것입니다. 해시에는 일부러 시드를 쓰지 않습니다. 컴포넌트 이름이 같으면 어느 프로세스에서 몇 번을
실행하든 같은 클래스 이름이 나오므로, 마크업과 스타일시트가 서로 다른 prefork 워커에서 나와도
됩니다. 이 해시는 보안 경계가 아니며, 이론상 서로 다른 두 컴포넌트 이름이 같은 접미사를 받을 수
있습니다.

`cwist_css_scope_destroy()`는 모든 것을 해제하고, 반환했던 클래스 이름을 전부 무효화하며, 스코프를
빈 상태로 만듭니다. 두 번 호출해도 문제없습니다. 파괴했거나 0으로 초기화한 스코프는
`cwist_css_scope_init()`을 다시 호출할 때까지 새 클래스와 규칙을 거부합니다.

### `cwist_css_scope_class`
```c
const char *cwist_css_scope_class(cwist_css_scope *scope, const char *base_class);
```
스코프가 적용된 이름(`"btn"` -> `"btn-a1b2c3d4"`)을 반환하고 그 클래스를 사용한 것으로 표시합니다.
같은 기본 클래스를 넘기면 항상 같은 포인터를 반환하며, 이 포인터는 스코프가 소유합니다.
`base_class`는 단순한 ASCII 식별자여야 합니다. 영문자나 `_`로 시작하고, 그 뒤에 영문자, 숫자,
`_`, `-`가 옵니다. 맨 앞에는 `-` 하나를 붙여도 됩니다. CSS 식별자 문법 가운데 일부만 의도적으로
허용한 것이므로, 이스케이프, ASCII가 아닌 문자, `--`로 시작하는 이름은 거부합니다. 그 밖의 입력에는
NULL을 반환합니다.

### `cwist_css_scope_add_rule`
```c
int cwist_css_scope_add_rule(cwist_css_scope *scope, const char *base_class,
                             const char *declarations);
```
클래스에 선언 블록 본문을 붙이며, 앞서 붙인 것이 있으면 교체합니다. 성공하면 0을, 입력이
잘못되었거나 할당에 실패하면 -1을 반환합니다.

선언은 애플리케이션이 직접 작성한 신뢰할 수 있는 CSS로 보고 그대로 내보냅니다. 다만 몇 가지는
검사합니다. `<`는 거부하므로, 생성한 스타일시트가 자신을 감싼 `<style>` 요소를 끝내는 일은
없습니다. 중첩 블록을 걸러 내려고 `{`와 `}`도 거부합니다. 닫히지 않은 주석이나 문자열, 문자열 안의
줄바꿈, 끝에 붙은 백슬래시도 거부하므로, 선언 하나가 뒤따르는 규칙을 삼키지 못합니다. 그 밖에는
CSS를 검증하지 않으므로, 신뢰할 수 없는 입력으로 선언을 만들면 안 됩니다.

### `cwist_css_scope_generate_stylesheet`
```c
cwist_sstring *cwist_css_scope_generate_stylesheet(const cwist_css_scope *scope);
```
`cwist_css_scope_class()`로 요청했고 규칙도 붙인 클래스마다 `.<scoped> { <declarations> }`를
내보냅니다. 순서는 스코프가 각 클래스를 처음 본 순서입니다. 한 번도 요청하지 않은 클래스의 규칙은
빠집니다. 반환된 문자열은 호출자가 파괴합니다. `scope`가 NULL이거나 할당에 실패하면 NULL을
반환하며, 만들다 만 스타일시트를 반환하는 일은 없습니다.

단순한 클래스 선택자만 생성합니다. 가상 클래스, 자손 선택자, 미디어 쿼리는 스코프 API가 다루지
않습니다.

## HTML over the wire

*헤더:* `<cwist/net/http/html_response.h>`

이 헬퍼를 쓰면 핸들러 하나로 같은 URL의 일반 내비게이션과 프래그먼트 요청을 모두 처리할 수
있습니다. 클라이언트 스크립트가 없으면 모든 링크와 폼이 전체 페이지 로드로 동작합니다. 프래그먼트를
교체하는 클라이언트가 있으면 같은 핸들러가 바뀌는 부분만 반환합니다.

요청에 `HX-Request: true`(htmx)가 있거나 비어 있지 않은 `Turbo-Frame` 헤더(Hotwire Turbo 프레임)가
있으면 프래그먼트 요청입니다. 다만 htmx의 히스토리 복원(`HX-History-Restore-Request: true`)과 부스트
내비게이션(`HX-Boosted: true`)은 전체 페이지를 요청하므로 프래그먼트 요청이 아닙니다. 두 라이브러리
모두 필수가 아니며 번들에 들어 있지도 않습니다.

### `cwist_http_request_wants_fragment` / `cwist_http_request_fragment_target`
```c
bool cwist_http_request_wants_fragment(const cwist_http_request *req);
const char *cwist_http_request_fragment_target(const cwist_http_request *req);
```
대상은 `Turbo-Frame` 값이고, 없으면 `HX-Target`입니다. 프래그먼트 요청이 아니면 NULL입니다.

### `cwist_http_response_set_view`
```c
int cwist_http_response_set_view(const cwist_http_request *req, cwist_http_response *res,
                                 cwist_html_element_t *content, cwist_html_component_t *layout,
                                 const void *layout_props);
```
프래그먼트 요청은 `content`만 받습니다. 그 밖의 요청은 `<!DOCTYPE html>`로 시작하는 전체 문서를
받습니다. 전체 문서는 `content`를 `layout` 컴포넌트의 유일한 자식으로 넘겨 만든 결과이고,
`layout`이 NULL이면 `content` 자체입니다. 두 응답 모두 `Content-Type: text/html; charset=utf-8`과
`Vary: HX-Request, HX-Boosted, HX-History-Restore-Request, HX-Target, Turbo-Frame`이 붙으므로, HTTP
캐시는 두 표현을 구분해서 보관합니다. 같은 이유로 프로세스 내 응답 캐시(Big Dumb Reply)는 `Vary`가
붙은 응답을 학습하지 않습니다. 상태 코드는 핸들러가 설정한 그대로 둡니다.

`content`는 항상 소비됩니다. 전체 페이지 응답에서는 레이아웃의 렌더 함수로 넘어가며, 렌더 함수가
일반적인 컴포넌트 규칙에 따라 소유합니다.

### `cwist_http_response_set_html`
```c
int cwist_http_response_set_html(cwist_http_response *res, cwist_html_element_t *root,
                                 bool document);
```
한 단계 낮은 수준의 함수입니다. `root`를 본문에 렌더링하고, `document`가 참이면 doctype을 붙이며,
HTML 콘텐츠 타입을 설정합니다. `root`는 항상 소비됩니다. 이미 포인터 본문, 파일 본문, 스트리밍
본문을 쓰는 응답은 거부합니다.

### `cwist_http_response_add_oob`
```c
int cwist_http_response_add_oob(const cwist_http_request *req, cwist_http_response *res,
                                cwist_html_element_t *el);
```
프래그먼트 응답에 두 번째 영역을 추가합니다. 페이지의 다른 곳에 있는 카운터나 알림이 그런
예입니다. 프래그먼트 요청이면 요소에 `hx-swap-oob="true"`를 붙여 본문 뒤에 덧붙입니다. 요소에는
`id`가 있어야 하며, 이미 `hx-swap-oob` 값이 있으면 그 값을 그대로 둡니다. 전체 페이지 요청이면
요소를 버립니다. 페이지에 이미 그 영역이 들어 있기 때문입니다. htmx는 OOB(out-of-band) 요소를
적용하고, Turbo 프레임은 무시합니다. 주 콘텐츠를 설정한 뒤에 호출하세요.

### `cwist_http_response_html_redirect`
```c
int cwist_http_response_html_redirect(const cwist_http_request *req, cwist_http_response *res,
                                      const char *location);
```
htmx 요청은 `200`과 `HX-Redirect: <location>`을 받습니다. 스크립트가 보낸 요청은 3xx를 스스로
따라가므로, 일반 리다이렉트를 쓰면 다음 페이지가 프래그먼트 자리에 들어가 버립니다. Turbo 프레임을
포함한 그 밖의 요청은 모두 `303 See Other`와 `Location`을 받으며, 이 응답은 폼 POST를 GET으로
바꾸는 역할도 합니다. 본문은 비우고 `Vary: HX-Request`를 추가합니다. 제어 문자, 특히 CR과 LF가 든
location은 -1로 거부하며 아무것도 바꾸지 않습니다.

### 핸들러 예제

```c
static cwist_html_component_t *layout; /* 시작할 때 한 번 생성 */

static void items(cwist_http_request *req, cwist_http_response *res) {
    cwist_html_element_t *list = cwist_html_element_create("ul");
    cwist_html_element_set_id(list, "items");
    /* ... <li> 자식 추가 ... */
    if (cwist_http_response_set_view(req, res, list, layout, "Items") != 0) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
    }
}

static void add_item(cwist_http_request *req, cwist_http_response *res) {
    /* ... 항목 저장 ... */
    cwist_http_response_html_redirect(req, res, "/items");
}
```

`<a href="/items" hx-get="/items" hx-target="#items">`가 있으면, htmx가 없는 브라우저는 링크를 따라가
전체 페이지를 받고, htmx는 같은 핸들러에서 `<ul id="items">` 프래그먼트만 받습니다.

## 에셋 파이프라인

*헤더:* `<cwist/core/html/css_composer.h>`, `<cwist/sys/app/assets.h>`

시작할 때 만든 스타일시트는 별도의 프런트엔드 빌드 단계 없이 번들로 묶고, minify하고, 콘텐츠 해시가
들어간 URL로 제공할 수 있습니다. 스타일시트는 `cwist_css_config`, 컴포넌트 스코프, 파일 가운데
어느 것으로 만들어도 됩니다.

### `cwist_css_minify` / `cwist_css_bundle`
```c
cwist_sstring *cwist_css_minify(const char *css);
cwist_sstring *cwist_css_bundle(const char *const *parts, size_t count, bool minify);
```
minifier는 의도적으로 보수적으로 동작합니다. 주석을 지우되 `!`로 시작하는 주석(라이선스 고지)은
남기고, 공백은 CSS에서 필요할 리 없는 자리에서만 지웁니다. 그 자리는 `{ } ; , : > (` 뒤와
`{ } ; , > )` 앞입니다. `}` 앞의 `;`도 지웁니다. 그 밖의 연속된 공백은 공백 하나로 줄이므로
`div :hover`, `and (min-width: ...)`, 그리고 calc()에서 `+`와 `-` 양쪽에 필요한 공백은 그대로
남습니다. 문자열, `.md\:flex` 같은 이스케이프, 따옴표 없는 `url(...)` 인자는 그대로 복사합니다.
주석을 지워도 두 토큰이 붙지 않습니다. minifier의 출력에 minifier를 다시 실행해도 아무것도 바뀌지
않습니다.

`cwist_css_bundle()`은 각 부분을 순서대로, 사이에 줄바꿈을 넣어 이어 붙이며 결과를 minify할 수도
있습니다. `@import`는 해석하지 않습니다.

### `cwist_app_asset_add` / `cwist_app_asset_add_file` / `cwist_app_asset_url`
```c
cwist_error_t cwist_app_asset_prefix(cwist_app *app, const char *url_prefix);
cwist_error_t cwist_app_asset_add(cwist_app *app, const char *name, const void *data,
                                  size_t len, const char *content_type);
cwist_error_t cwist_app_asset_add_file(cwist_app *app, const char *name, const char *path,
                                       const char *content_type);
const char *cwist_app_asset_url(cwist_app *app, const char *name);
```
`css/app.css`로 등록한 에셋은 `/assets/css/app.<16진수 16자리>.css`에서 제공됩니다. 16자리는 에셋
바이트의 SHA-256 앞부분입니다. 응답에는 `ETag`와 `Cache-Control: public, max-age=31536000,
immutable`이 붙고, `If-None-Match`가 일치하면 `304 Not Modified`를 보냅니다. 바이트가 같으면 어느
프로세스에서든, 재시작한 뒤에도 항상 같은 URL이 나옵니다. 바이트가 바뀌면 새 URL이 나오고, 이전
URL은 앱이 파괴될 때까지 이전 바이트를 계속 제공합니다. 그래서 어딘가에 아직 캐시되어 있는 페이지도
스타일을 계속 불러올 수 있습니다. 해시를 알 수 없는 도구를 위해 논리 이름(`/assets/css/app.css`)도
`Cache-Control: no-cache`를 붙여 제공합니다.

에셋은 일치하는 라우트가 없을 때 정적 디렉터리보다 먼저, 앱의 미들웨어 체인을 거쳐 응답합니다.
파일 시스템이 필요 없으므로 WASM 빌드에서도 동작합니다. 콘텐츠 타입은 따로 주지 않으면 확장자로
정합니다. 이름은 영문자, 숫자, `.`, `-`, `_`, `~`로 이루어진 세그먼트를 `/`로 구분한 형태만
허용하며, `.`과 `..` 세그먼트는 거부합니다. 에셋은 `cwist_app_listen()`을 호출하기 전에 등록하세요.
prefork 워커는 fork된 시점에 있던 에셋만 봅니다. `cwist_multiport_get_app()`으로 분리한 포트는 그
시점에 등록되어 있던 에셋의 복사본을 받습니다. 모든 함수는 `err_i16` 채널로 0 또는 -1을 반환합니다.

### 한데 묶기

```c
/* 시작할 때, cwist_app_listen() 전에. */
cwist_sstring *scoped = cwist_css_scope_generate_stylesheet(&card_css);
const char *parts[] = {base_css, scoped->data};
cwist_sstring *bundle = cwist_css_bundle(parts, 2, true);
cwist_app_asset_add(app, "app.css", bundle->data, bundle->size, NULL);
cwist_sstring_destroy(bundle);
cwist_sstring_destroy(scoped);

/* 레이아웃 컴포넌트의 렌더 함수 안에서. */
cwist_html_element_t *link = cwist_html_element_create("link");
cwist_html_element_add_attr(link, "rel", "stylesheet");
cwist_html_element_add_attr(link, "href", cwist_app_asset_url(app, "app.css"));
```

## WASM에서 같은 뷰 렌더링하기

위에서 설명한 컴포넌트, 스코프 CSS, 페이지와 프래그먼트, 에셋 코드는 WASM 빌드에 포함됩니다. WASM
빌드는 `libcwist_wasm.a`와, 같은 소스 목록으로 빌드하는 WASI 0.2 아카이브를 말합니다. WASM으로
컴파일한 앱은 서버와 같은 함수로 렌더링하므로 렌더러는 둘이 아니라 하나입니다.

`cwist_app_dispatch_memory()`는 원시 요청 바이트를 받아 원시 응답 바이트를 반환하며,
`CWIST_WASM_DEFINE_ENTRY`가 JavaScript에 노출하는 함수가 바로 이것입니다. 그래서 뷰 코드 한 벌을
세 곳에서 쓸 수 있습니다.

- 서버에서 첫 페이지 로드를 처리할 때.
- Service Worker에서. 이후 페이지가 보내는 프래그먼트 요청에 네트워크 왕복 없이 응답할 수
  있습니다. `example/wasm-service-worker`의 `GET /items/list` 라우트를 참고하세요.
- HTTP 형태의 요청을 전달하는 그 밖의 모든 WASM 호스트에서.

`cwist_app_asset_add()`로 등록한 에셋은 파일 시스템을 전혀 쓰지 않으므로 WASM 앱도 제공합니다.
`cwist_app_asset_add_file()`에는 호스트가 제공하는 파일 시스템이 필요합니다.

이 동등성은 가정하지 않고 검사합니다. `tests/html_views_shared.h`는 레이아웃과 카드 컴포넌트, 해시가
붙은 에셋으로 번들한 스코프 스타일시트, 그리고 페이지, 프래그먼트, OOB, 리다이렉트 라우트를
정의하며, 각 요청이 만들어야 하는 정확한 응답 바이트도 함께 정의합니다. `test_html_parity`는
네이티브 빌드에서 이 검사를 실행하고, `make wasm-smoke`는 같은 검사를 Emscripten과 node에서
실행합니다. 여기에는 SHA-256에서 만든 에셋 URL과 FNV-1a 스코프 접미사도 포함됩니다.

## 예제

```c
#include <cwist/core/html/component.h>
#include <cwist/core/html/css_composer.h>

typedef struct {
    const char *title;
    cwist_css_scope *css;
} card_props;

static cwist_html_element_t *card_render(const void *props, cwist_html_element_t **children,
                                         size_t child_count) {
    const card_props *p = props;
    cwist_html_element_t *root = cwist_html_element_create("div");
    if (!root) {
        /* 렌더 함수는 실패했을 때도 자식을 소유합니다. */
        for (size_t i = 0; i < child_count; i++) cwist_html_element_destroy(children[i]);
        return NULL;
    }
    cwist_html_element_add_class(root, cwist_css_scope_class(p->css, "card"));

    cwist_html_element_t *h2 = cwist_html_element_create("h2");
    cwist_html_element_set_text(h2, p->title);
    cwist_html_element_add_child(root, h2);
    for (size_t i = 0; i < child_count; i++) cwist_html_element_add_child(root, children[i]);
    return root;
}

/* ... */
cwist_html_component_t *card = cwist_html_component_create("card", card_render);
cwist_css_scope css;
cwist_css_scope_init(&css, cwist_html_component_name(card));
cwist_css_scope_add_rule(&css, "card", "padding: 1rem; border-radius: 8px;");

cwist_html_element_t *body = cwist_html_element_create("p");
cwist_html_element_set_text(body, "Hello");
card_props props = {"Welcome", &css};
cwist_html_element_t *el = cwist_html_component_instantiate(card, &props, &body, 1);

cwist_sstring *html = cwist_html_render(el);             /* <div class="card-8827595f">... */
cwist_sstring *style = cwist_css_scope_generate_stylesheet(&css);
/* .card-8827595f { padding: 1rem; border-radius: 8px; } */
cwist_html_element_t *style_el = cwist_html_element_create("style");
cwist_html_element_set_text(style_el, style->data); /* 원시 텍스트: 이스케이프하지 않음 */

cwist_html_element_destroy(style_el);
cwist_sstring_destroy(style);
cwist_sstring_destroy(html);
cwist_html_element_destroy(el);
cwist_css_scope_destroy(&css);
cwist_html_component_destroy(card);
```
