# 프레임워크와 앱 API

*헤더:* `<cwist/sys/app/app.h>` (제안)

웹 애플리케이션을 빠르게 만들 수 있는 고수준 추상화입니다.

### `cwist_app_create`
```c
cwist_app *cwist_app_create(void);
```
기본 보안 설정으로 새 웹 애플리케이션 인스턴스를 초기화합니다.

### `cwist_app_use_https`
```c
cwist_error_t cwist_app_use_https(cwist_app *app, const char *cert_path, const char *key_path);
```
애플리케이션에서 HTTPS를 켭니다.

### `cwist_app_use_https2` / `cwist_use_https2`
```c
cwist_error_t cwist_app_use_https2(cwist_app *app, bool enabled);

// 앱 변수 이름이 `app`일 때 쓰는 편의 매크로
cwist_use_https2(true);
```
명시적으로 켜기 전까지 기본 HTTPS 요청 경로는 기존 `HTTP/1.1` 모드로 유지됩니다.
켜면 CWIST는 HTTP/2와 호환되는 TLS 프로필로 TLS 컨텍스트를 다시 만들고, ALPN으로 `h2`를 협상하며, 앱의 요청 핸들러 슬롯을 HTTPS/2용으로 바꿉니다.
HTTP/2 핸들러는 디코딩한 요청을 기존 라우팅과 미들웨어 스택으로 넘기므로 핸들러 코드는 바꾸지 않아도 됩니다.
현재 구현은 의도적으로 범위를 좁혔습니다. TLS 연결 하나에서 한 번에 요청 스트림 하나만 처리하며, 표준 클라이언트 preface, `SETTINGS`, `HEADERS`, `CONTINUATION`, `DATA`, `PING`, `GOAWAY`를 지원합니다.

### `cwist_app_use_pqc_layer`
```c
void cwist_app_use_pqc_layer(cwist_app *app, bool enabled);
```
포스트 양자 암호(PQC) 하이브리드 TLS 계층을 켭니다.
`enabled`가 `true`이면 CWIST는 키 교환 그룹 목록을 `X25519MLKEM768:X25519:P-256`으로 강제하고, 최소 버전을 TLS 1.3으로 설정하며, 기존 TLSv1.0~1.2 암호 스위트를 모두 비활성화합니다.
NIST 표준 ML-KEM-768(Kyber)과 고전적인 X25519 ECDH를 결합한 하이브리드 방식이므로, 애플리케이션이 OpenSSL을 전혀 몰라도 **전송 계층의 양자 내성**을 얻습니다.
애플리케이션 코드는 BoringSSL을 직접 다루지 않습니다.

### `cwist_app_use_db`
```c
cwist_error_t cwist_app_use_db(cwist_app *app, const char *db_path);
cwist_db *cwist_app_get_db(cwist_app *app);
```
SQLite 데이터베이스를 열거나 다시 열고, 그 핸들을 `cwist_app`에 보관합니다. 들어오는 요청은 모두 `req->db`로 이 포인터를 자동으로 받으므로, 핸들러는 전역 변수를 연결하지 않고도 쿼리를 실행할 수 있습니다.
```c
void profile_handler(cwist_http_request *req, cwist_http_response *res) {
    cJSON *rows = NULL;
    if (cwist_db_query(req->db, "SELECT name FROM profiles LIMIT 1", &rows).error.err_i16 == 0) {
        char *json = cJSON_PrintUnformatted(rows);
        cwist_sstring_assign(res->body, json);
        free(json);
        cJSON_Delete(rows);
    }
}
```

## 라우팅

### `cwist_app_get` / `cwist_app_post`
표준 HTTP 핸들러를 등록합니다. `:name` 문법으로 경로 파라미터를 지원합니다.

```c
void user_handler(cwist_http_request *req, cwist_http_response *res) {
    char *user_id = cwist_query_map_get(req->path_params, "id");
    // ...
}

cwist_app_get(app, "/users/:id", user_handler);
```

매칭 순서는 다음과 같습니다. 정확히 일치하는 경로를 먼저 보고, 그다음 `:param` 라우트를 등록한
순서대로 보고, 마지막으로 `*`로 끝나는 와일드카드 라우트를 접두사가 긴 것부터 시도합니다. 따라서
등록 순서와 관계없이 `/static/*`를 `/*`보다 먼저 시도합니다. 라우트는 종류와 관계없이 끝에 붙은
슬래시 하나를 무시하므로 `/users`는 `/users/`에도 매칭됩니다.

### `cwist_app_get_ex` / `_post_ex` / `_put_ex` / `_delete_ex` / `_patch_ex`
핸들러가 컨텍스트 포인터도 함께 받는 라우트를 등록합니다. 그래서 전역 변수 없이 상태를 라우트에
묶을 수 있습니다. 언어 바인딩의 클로저가 그런 예입니다. 매칭, `:param` 경로, 미들웨어, 모든 전송
계층은 `cwist_app_get()`과 똑같이 동작합니다.

```c
typedef void (*cwist_handler_ex_func)(void *user_ctx, cwist_http_request *req,
                                      cwist_http_response *res);
typedef void (*cwist_handler_ctx_destroy_func)(void *user_ctx);

cwist_error_t cwist_app_get_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                               void *user_ctx, cwist_handler_ctx_destroy_func destroy);
```

호출할 때마다 `user_ctx`의 소유권은 앱으로 넘어갑니다. `destroy`가 NULL이 아니면 다음 중 한
시점에 `user_ctx`를 인자로 정확히 한 번 실행됩니다.

- 앱이 파괴될 때.
- `:param` 세그먼트가 없는 같은 메서드와 경로를 어떤 라우팅 함수로든 다시 등록할 때. 단, 새
  등록이 NULL이 아닌 같은 `user_ctx`를 넘기면 실행되지 않습니다.
- 등록이 실패하면 즉시. 이때 함수는 INT16 `-1`을 반환합니다. 성공하면 INT16 `0`입니다.

멀티포트 서브 앱은 컨텍스트를 소유하지 않고 공유합니다. 소유권을 호출자에게 남기려면
`destroy = NULL`을 넘기세요. 핸들러는 여러 워커 스레드에서 동시에 실행될 수 있으므로, 공유
컨텍스트는 직접 동기화해야 합니다.

```c
typedef struct { const char *greeting; } greeter;

static void greet(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    const greeter *g = user_ctx;
    (void)req;
    cwist_sstring_assign(res->body, g->greeting);
}

greeter *g = cwist_alloc(sizeof(*g));
g->greeting = "hello";
cwist_app_get_ex(app, "/greet", greet, g, cwist_free);
```

### `cwist_app_route_ex`
라우트 등록의 일반형입니다. `_ex` 함수처럼 컨텍스트를, `_opt` 함수처럼 엔드포인트 플래그를,
`_named` 함수처럼 `cwist_url_for()`에 쓸 이름을 받기 때문에 세 가지를 한 번의 호출로 함께 지정할 수
있습니다.

```c
cwist_error_t cwist_app_route_ex(cwist_app *app, cwist_http_method_t method, const char *path,
                                 const char *name, cwist_endpoint_opt_t opts,
                                 cwist_handler_ex_func handler, void *user_ctx,
                                 cwist_handler_ctx_destroy_func destroy);
```

`name`은 NULL이어도 되고, 넘기면 복사해서 저장합니다. `opts`가 0이면 `CWIST_ENDPOINT_DEFAULT`로
처리합니다. `method`는 실제 메서드여야 하며 `CWIST_HTTP_UNKNOWN`이나 범위를 벗어난 값을 넘기면
등록에 실패합니다. `user_ctx`의 소유권은 실패 시 해제를 포함해 위의 `cwist_app_get_ex()` 규칙을
그대로 따릅니다.

```c
cwist_app_route_ex(app, CWIST_HTTP_GET, "/users/:id", "user", CWIST_ENDPOINT_DEFAULT,
                   show_user, db, NULL);
```

### `cwist_app_dispatch_memory`
메모리 버퍼에 담긴 원시 HTTP/1.x 요청으로 라우터, 미들웨어, 핸들러 파이프라인 전체를 실행합니다.
소켓, 스레드, 이벤트 루프는 쓰지 않습니다. 응답은 상태 줄, 헤더, 본문 순서로 새로 할당한 버퍼에
직렬화되며, 호출자가 `cwist_free()`로 해제합니다. 요청 하나만 처리하는 `Connection: close` 방식으로
동작합니다. WASM 호스트 같은 임베디드 전송 계층이 쓰는 인메모리 진입점입니다.

```c
char *res_buf;
size_t res_len;
const char *req = "GET /users/7 HTTP/1.1\r\nHost: x\r\n\r\n";
if (cwist_app_dispatch_memory(app, req, strlen(req), &res_buf, &res_len) == 0) {
    fwrite(res_buf, 1, res_len, stdout);
    cwist_free(res_buf);
}
```


### `cwist_app_ws`
WebSocket 핸들러를 등록합니다.
```c
void cwist_app_ws(cwist_app *app, const char *path, cwist_ws_handler_func handler);
```

파라미터가 없는 라우트는 해시 테이블에 저장해 O(1)로 조회하고, 파라미터가 있는 패턴은 순차 매칭으로 처리합니다.

`cwist_app_use()`로 등록한 미들웨어는 WebSocket 라우트(`cwist_app_ws`, `cwist_app_ws_opt`, `cwist_app_ws_async`)의 업그레이드 요청에서도 업그레이드 전에 실행됩니다. 따라서 인증이나 속도 제한 미들웨어가 `next`를 호출하지 않고 응답하면 그 응답으로 업그레이드가 중단됩니다.

### `cwist_app_ws_ex` / `cwist_app_ws_opt_ex`
핸들러가 컨텍스트 포인터도 함께 받는 WebSocket 라우트를 등록합니다. 동작은 `cwist_app_ws()`,
`cwist_app_ws_opt()`와 같고, 핸들러는 `handler(user_ctx, ws)` 형태로 호출됩니다.

```c
typedef void (*cwist_ws_handler_ex_func)(void *user_ctx, cwist_websocket *ws);

cwist_error_t cwist_app_ws_ex(cwist_app *app, const char *path, cwist_ws_handler_ex_func handler,
                              void *user_ctx, cwist_handler_ctx_destroy_func destroy);
cwist_error_t cwist_app_ws_opt_ex(cwist_app *app, const char *path,
                                  cwist_ws_handler_ex_func handler, cwist_endpoint_opt_t opts,
                                  void *user_ctx, cwist_handler_ctx_destroy_func destroy);
```

`user_ctx`의 소유권은 `cwist_app_get_ex()` 규칙을 따릅니다. 인자가 NULL이거나, 라우트를 할당하지
못했거나, WebSocket 지원을 빼고 빌드한 경우(`CWIST_WS=0`)에는 컨텍스트를 해제한 뒤 INT16 `-1`을
반환합니다. 이렇게 등록한 라우트에도 `cwist_app_ws_allow_origins()`와 `cwist_app_ws_set_deflate()`를
쓸 수 있습니다. C1M 모드에서는 핸들러가 별도 스레드에서 실행되므로 `cwist_app_ws()` 핸들러와
마찬가지로 `cwist_app_destroy()` 이후에도 실행 중일 수 있습니다. 앱을 파괴하기 전에 서버를 멈추고
WebSocket 핸들러가 모두 반환되도록 하세요.

### `cwist_app_ws_allow_origins`
WebSocket 라우트가 받아들이는 `Origin` 헤더 값을 제한합니다.
```c
bool cwist_app_ws_allow_origins(cwist_app *app, const char *path, const char *const *origins,
                                size_t count);
```

브라우저는 WebSocket 핸드셰이크마다 페이지의 출처(origin)를 보내고 사이트의 쿠키를 붙이므로, 쿠키를 신뢰하는 라우트는 자기 페이지만 받아야 합니다(RFC 6455 10.2절). 항목은 정확한 출처(`"https://app.example.com"`), `"same-origin"`, `"*"` 중 하나입니다. `"same-origin"`은 스킴이 요청의 스킴과 같고 호스트와 포트가 요청의 `Host`와 같은 `Origin`을 받습니다. 요청의 스킴은 TLS 연결이면 `https`, 아니면 `http`입니다. `"*"`는 모든 출처를 받고 `Origin`이 없는 핸드셰이크도 받습니다. 목록을 설정하면 다른 출처에서 온 핸드셰이크는 403을 받습니다. `Origin`이 없는 핸드셰이크도 목록에 `"*"`가 없으면 403을 받습니다. 목록이 없는 라우트는 `CWIST_WS_ALLOWED_ORIGINS`가 설정되어 있으면 그 값을 씁니다. 이 환경 변수에는 같은 형식의 항목을 쉼표로 구분해 적습니다. 둘 다 설정하지 않으면 기본 정책을 적용합니다. `Origin`이 있는 핸드셰이크는 same-origin이어야 하고, `Origin`이 없는 핸드셰이크는 받습니다. 자세한 내용은 [websocket.md](websocket.md)의 "Origin 정책"을 참고하세요. 라우트를 등록한 뒤에 호출하세요. `NULL, 0`을 넘기면 목록을 지웁니다.

핸들러는 `cwist_websocket_request(ws)`로 업그레이드 요청의 경로, 쿼리, 헤더를 읽습니다. 비동기 라우트에서는 `cwist_websocket_async_request(ws)`를 사용합니다.

```c
static const char *const origins[] = {"https://app.example.com", "same-origin"};
cwist_app_ws(app, "/chat", chat_handler);
cwist_app_ws_allow_origins(app, "/chat", origins, 2);
```

### `cwist_app_ws_set_deflate`
WebSocket 라우트 하나의 RFC 7692 permessage-deflate를 켜거나 끕니다. 기본값은 켜짐이며, `CWIST_WS_DEFLATE`로 전체를 껐다면 꺼져 있습니다.
```c
bool cwist_app_ws_set_deflate(cwist_app *app, const char *path, bool enabled);
```

공격자가 고른 텍스트와 비밀 값을 함께 보내는 라우트는 압축을 꺼서 길이 기반 부채널을 피할 수 있습니다. `CWIST_WS_DEFLATE_MIN_BYTES`(128)보다 짧은 메시지와 DEFLATE로 줄어들지 않는 메시지는 항상 압축하지 않고 보냅니다. zlib 스트림은 메시지 하나를 처리하는 동안만 공유 풀에서 가져다 쓰므로, 유휴 연결은 압축기 메모리를 점유하지 않습니다.

### `cwist_endpoint_opt_t`
각 라우트에는 동작 플래그 비트마스크를 붙일 수 있습니다.

| 플래그 | 설명 |
| ---- | ----------- |
| `CWIST_DYNAMIC` | 기본 동적 핸들러 동작. |
| `CWIST_ENDPOINT_FIXED` | 라우트의 응답이 요청에 따라 달라지지 않는다는 힌트. **현재 리비전에서는 캐싱을 켜지 않으며**, 모든 요청을 평소처럼 디스패치합니다. `docs/fixed-cache-status.md`를 보세요. |
| `CWIST_ENDPOINT_FILE` | 엔드포인트가 파일을 스트리밍한다는 힌트. Linux와 BSD의 `sendfile` 빠른 경로를 켭니다. |

플래그는 `_opt` 헬퍼로 설정합니다.

```c
cwist_app_get_opt(app, "/feed", feed_handler, CWIST_ENDPOINT_FIXED);
cwist_app_get_opt(app,
                  "/download/:id",
                  download_handler,
                  CWIST_DYNAMIC | CWIST_ENDPOINT_FILE);
```

플래그를 OR로 묶으면 동작을 조합할 수 있습니다(예: `fixed + file`).

## 정적 에셋

### `cwist_app_static`
```c
cwist_error_t cwist_app_static(cwist_app *app, const char *url_prefix, const char *dir);
```
디렉터리를 URL 접두사에 마운트하며, 경로를 정규화하고 경로 순회를 막습니다. 정적 응답도 미들웨어 체인을 거치며 `Content-Length`, `ETag`, `Last-Modified`, `Accept-Ranges`를 담습니다. HEAD 요청에는 본문 없이 헤더만 보냅니다.

파일이 인메모리 캐시에 있으면 캐시에서 보내고, 없으면 디스크에서 스트리밍합니다. 시작할 때 `CWIST_STATIC_CACHE_MAX_FILE` 바이트(기본값 8 MiB) 이하인 파일을 캐시 예산이 남아 있는 동안 캐시에 채웁니다. 예산은 `cwist_app_set_max_memspace()`로 정한 값이고, 정하지 않았다면 정적 트리 크기의 두 배이되 256 MiB를 넘지 않습니다. 나중에 요청된 파일이 캐시에 없고 크기 제한 안이면 캐시 락 밖에서 읽어 캐시에 넣으며, 예산에 맞을 때까지 가장 오래 쓰이지 않은 파일부터 내보냅니다. 크기 제한이나 전체 예산보다 큰 파일은 요청마다 디스크에서 스트리밍합니다. 캐시된 파일이 디스크에서 바뀌면 핫 리로드가 그 파일을 교체합니다. 새 버전이 예산에 맞지 않으면 캐시 사본을 버리고 디스크에서 스트리밍합니다. 시작 시 스캔은 디렉터리를 가리키는 심볼릭 링크를 따라가지 않습니다. 다만 루트 안에 있는 그런 링크 아래의 파일도 요청이 오면 그대로 제공합니다.

## 에러 처리

### `cwist_app_set_error_handler`
400 이상의 상태 코드(예: 404 Not Found)를 처리하는 전역 에러 핸들러를 등록합니다.
```c
void cwist_app_set_error_handler(cwist_app *app, cwist_error_handler_func handler);
```

### `cwist_app_set_error_handler_ex` / `cwist_app_register_error_handler_ex`
전역 에러 핸들러나 특정 상태 코드의 에러 핸들러를 컨텍스트 포인터와 함께 등록합니다.

```c
typedef void (*cwist_error_handler_ex_func)(void *user_ctx, cwist_http_request *req,
                                            cwist_http_response *res,
                                            cwist_http_status_t status);

cwist_error_t cwist_app_set_error_handler_ex(cwist_app *app, cwist_error_handler_ex_func handler,
                                             void *user_ctx,
                                             cwist_handler_ctx_destroy_func destroy);
cwist_error_t cwist_app_register_error_handler_ex(cwist_app *app, cwist_http_status_t status,
                                                  cwist_error_handler_ex_func handler,
                                                  void *user_ctx,
                                                  cwist_handler_ctx_destroy_func destroy);
```

프레임워크는 직접 만들어 내는 에러, 즉 쓸 수 없는 요청 대상에 대한 400과 404, 405에서 에러 핸들러를
호출합니다. 상태 코드별 핸들러가 전역 핸들러보다 먼저 적용됩니다. 같은 자리에 이미 등록된 핸들러가
있으면 일반 함수로 등록했든 `_ex` 함수로 등록했든 새 핸들러로 바뀌고, 교체된 컨텍스트는 소멸자로
해제됩니다. 단, NULL이 아닌 같은 컨텍스트를 다시 등록하면 해제하지 않습니다.
`cwist_app_set_error_handler_ex(app, NULL, NULL, NULL)`을 호출하면 컨텍스트를 받는 전역 핸들러가
제거됩니다.

`user_ctx`의 소유권은 `cwist_app_get_ex()` 규칙을 따릅니다. 소멸자는 앱이 파괴될 때, 핸들러가
교체될 때, 호출이 실패했을 때(INT16 `-1`) 중 한 번만 실행됩니다. 멀티포트 서브 앱은 컨텍스트를
소유하지 않고 공유합니다.

### 사용하지 않는 변수
핸들러에서 쓰지 않는 파라미터 때문에 나오는 컴파일러 경고는 `CWIST_UNUSED()` 매크로로 없앱니다.
```c
void my_handler(cwist_http_request *req, cwist_http_response *res) {
    CWIST_UNUSED(req);
    cwist_sstring_assign(res->body, "Hello");
}
```

## 헬스 프로브

### `cwist_healthz_register_ex`
이름을 복사해 두고 컨텍스트에 해제 훅을 붙이는 헬스 프로브(`cwist/sys/health/healthz.h`)를
등록합니다. `cwist_healthz_register()`는 호출자가 넘긴 `name` 포인터를 그대로 보관하며 `ctx`를
해제하지 않습니다.

```c
bool cwist_healthz_register_ex(const char *name, cwist_health_probe_fn fn, void *ctx,
                               void (*destroy)(void *ctx));
```

`destroy`가 NULL이 아니면 다음 중 한 시점에 `destroy(ctx)`가 정확히 한 번 호출됩니다.

- `cwist_healthz_unregister()`가 프로브를 제거할 때.
- 나중의 등록이 같은 이름의 프로브를 교체할 때. 두 등록 함수 모두 해당하며, 같은 `ctx`를 다시
  넘겨도 호출됩니다.
- 호출이 실패해 `false`를 반환하는 경우에는 반환하기 전. `name`이나 `fn`이 NULL이거나, 프로브가
  이미 16개 등록되어 있거나, 메모리가 부족하면 실패합니다.

레지스트리는 프로세스 전체에서 하나이고 따로 정리되지 않으므로, 프로세스가 끝날 때까지 등록되어
있던 프로브는 해제되지 않습니다.

제거되기 전에 시작된 평가(`cwist_healthz_run()` 또는 `cwist_app_healthz()`)가 아직 프로브를
호출하는 중이면 훅은 실행되지 않습니다. 이때는 평가를 수행하던 스레드에서 실행되며, 그 시점은
`cwist_healthz_unregister()`가 반환한 뒤일 수 있습니다.

프로브가 반환하는 `cwist_health_probe_t`의 `name`과 `message` 문자열은 복사되지 않습니다. 이
문자열은 프로브가 반환한 뒤에, 그리고 컨텍스트가 이미 해제되었을 수 있는 시점에 읽히므로,
문자열 리터럴을 반환하거나 같은 스레드가 그 프로브를 다시 평가할 때까지 유효한 저장소를
쓰세요. 스레드 로컬 버퍼가 그런 예입니다. `destroy`가 해제하는 저장소를 가리키는 포인터를
반환하면 안 됩니다.

프로브가 반환한 `name`이 NULL이면 JSON에는 등록할 때 쓴 이름이 표시됩니다.

프로브는 여러 스레드에서 동시에 실행될 수 있고, `destroy`는 그중 어느 스레드에서든 실행될 수
있습니다.

### `cwist_healthz_add_probe_ex` / `cwist_healthz_check_kind`
라이브니스나 레디니스 플래그가 붙은 프로브를 등록하고 원하는 종류만 선택해 평가합니다
(`cwist/sys/health/healthz.h`).

```c
#define CWIST_HEALTHZ_LIVENESS  1
#define CWIST_HEALTHZ_READINESS 2
#define CWIST_HEALTHZ_ALL       3

typedef struct cwist_healthz cwist_healthz_t;
typedef cwist_health_probe_fn cwist_healthz_probe_fn;

cwist_error_t cwist_healthz_add_probe_ex(cwist_healthz_t *hz, const char *name,
                                         cwist_healthz_probe_fn fn, void *user_data, int flags);
bool cwist_healthz_check_kind(cwist_healthz_t *hz, int kind, char *out_json, size_t out_cap);
```

`hz`에 `NULL`을 넘기면 기본 프로세스 전역 레지스트리를 대상으로 동작합니다. `flags`와 `kind`는
`CWIST_HEALTHZ_LIVENESS`, `CWIST_HEALTHZ_READINESS`, `CWIST_HEALTHZ_ALL` 중 0이 아닌 비트마스크여야
합니다.

- `cwist_healthz_add_probe_ex()`는 `name`을 내부에 복사해 두며(나중에 `cwist_healthz_unregister()`로
  해제), 성공하면 `CWIST_SUCCESS`, 잘못된 입력이나 메모리 부족, 프로브 테이블이 가득 찬 경우에는
  에러를 반환합니다.
- `cwist_healthz_check_kind()`는 플래그가 `kind`와 겹치는 활성 프로브만 실행합니다. `out_json`이
  `NULL`이 아니고 `out_cap > 0`이면 JSON 요약(`{"status":...,"probes":[...]}`)을 `out_json`에
  기록합니다. 전체 상태가 `CWIST_HEALTH_OK`이고 요청한 경우 JSON 직렬화까지 성공하면 `true`,
  그렇지 않으면 `false`를 반환합니다.


## gRPC 메서드

### `cwist_app_grpc_unary_ex` / `cwist_app_grpc_stream_ex`
`cwist_app_grpc_unary()`와 `cwist_app_grpc_stream()`(`cwist/net/grpc/grpc.h`)에 메서드의
`user_ctx`를 해제하는 훅을 더한 함수입니다.

```c
typedef void (*cwist_grpc_release_func)(void *user_ctx);

int cwist_app_grpc_unary_ex(struct cwist_app *app, const char *service, const char *method,
                            cwist_grpc_unary_handler_func handler, void *user_ctx,
                            cwist_grpc_release_func release);
int cwist_app_grpc_stream_ex(struct cwist_app *app, const char *service, const char *method,
                             cwist_grpc_stream_handler_func handler, void *user_ctx,
                             cwist_grpc_release_func release);
```

`release`가 NULL이 아니면 다음 중 한 시점에 `user_ctx`를 인자로 정확히 한 번 호출됩니다.

- `cwist_app_grpc_unregister()`가 메서드를 제거할 때. 그 호출이 NULL이 아닌 `release`를 직접
  넘기면 등록할 때의 훅 대신 그 훅이 실행됩니다.
- 같은 서비스와 메서드를 다른 `user_ctx`로 다시 등록할 때. 네 가지 등록 함수 모두 해당합니다.
  NULL이 아닌 같은 포인터를 다시 등록하면 컨텍스트는 유지되고 훅만 새 호출의 것으로 바뀝니다.
- 앱이 파괴될 때.
- 호출이 실패해 `-1`을 반환하는 경우에는 반환하기 전. 단, 그 메서드가 이미 같은 포인터와 훅으로
  등록되어 있으면 기존 등록이 계속 소유하므로 호출되지 않습니다.

등록이 끝나는 시점에 실행 중이던 호출은 시작할 때의 핸들러와 `user_ctx`를 그대로 사용하며,
`release`는 그 호출들이 끝나기를 기다립니다. 실행 중인 호출이 없으면 즉시 실행되고, 있으면
마지막 호출을 끝내는 스레드에서 실행됩니다.

두 함수 모두 성공하면 `0`을 반환합니다. 인자가 NULL이거나 빈 문자열일 때, 할당에 실패했을 때,
내장 서비스의 이름을 넘겼을 때는 `-1`을 반환합니다. 핸들러는 여러 서버 스레드에서 동시에
실행되고 `release`는 그중 어느 스레드에서든 실행될 수 있습니다. 멀티포트 서브 앱은 컨텍스트를
소유하지 않고 공유합니다.


## 동시성과 스레드 안전성

- **멀티스레딩**: `cwist_app_listen`은 요청마다 스레드 하나를 쓰는 멀티스레드 서버를 시작합니다. 핸들러와 미들웨어는 반드시 스레드 안전해야 합니다.
- **전역 상태**: 핸들러에서는 전역 변수를 쓰지 마세요. 공유 상태가 필요하면 적절한 동기화 수단(예: `pthread_mutex_t`)으로 보호해야 합니다.
- **컨텍스트 전달**: 각 핸들러는 공유 인프라로 `req->app`과 `req->db`를 받습니다. `req->private_data`는 미들웨어끼리 데이터를 주고받는 용도로 계속 쓸 수 있습니다.

## 메모리 소유권 규칙

- **프레임워크 소유**: 핸들러에 전달되는 `cwist_http_request`와 `cwist_http_response` 객체는 프레임워크가 소유합니다. 핸들러 안에서 파괴하면 안 됩니다.
- **빌린 문자열**: `cwist_http_header_get`이나 `cwist_json_get_raw`가 반환하는 문자열은 빌린 것입니다. 빌더나 요청이 파괴된 뒤에도 써야 한다면 복사해 두어야 합니다.
- **명시적 파괴**: `_create`로 만든 객체(예: `cwist_json_builder_create`, `cwist_websocket_upgrade`)는 호출자가 짝이 되는 `_destroy` 함수로 반드시 파괴해야 합니다.

### `cwist_app_listen`
```c
int cwist_app_listen(cwist_app *app, int port);
```
지정한 포트에서 서버 루프를 시작합니다.

## 인메모리 테스트 클라이언트

*헤더:* `<cwist/sys/app/test_client.h>`

`cwist_test_client`는 소켓을 열지 않고 합성 HTTP 요청을 앱의 라우터와 미들웨어로 직접 디스패치합니다.
그래서 통합 테스트가 포트를 쓰지 않고 종료 시 경합도 없이 프로세스 안에서 실행됩니다.

### `cwist_test_client_create` / `cwist_test_client_destroy`
```c
cwist_test_client *cwist_test_client_create(cwist_app *app);
void               cwist_test_client_destroy(cwist_test_client *client);
```
`app`에 묶인 테스트 클라이언트를 만들고 파괴합니다. 클라이언트는 인스턴스마다 쿠키 저장소를
따로 유지하며, 저장된 쿠키를 이후 요청에 자동으로 실어 보냅니다.

### 요청 헬퍼
```c
cwist_http_response *cwist_test_client_get(cwist_test_client *client, const char *path);
cwist_http_response *cwist_test_client_post(cwist_test_client *client, const char *path,
                                            const char *body, const char *content_type);
cwist_http_response *cwist_test_client_post_json(cwist_test_client *client, const char *path,
                                                 const char *json_body);
cwist_http_response *cwist_test_client_put(cwist_test_client *client, const char *path,
                                           const char *body, const char *content_type);
cwist_http_response *cwist_test_client_delete(cwist_test_client *client, const char *path);
cwist_http_response *cwist_test_client_patch(cwist_test_client *client, const char *path,
                                             const char *body, const char *content_type);
```
각 함수는 호출자가 소유하는 `cwist_http_response *`를 반환합니다.
`cwist_http_response_destroy()`로 해제하세요.

헤더, 쿠키, 쿼리 문자열을 모두 직접 제어하려면 다음 함수를 사용합니다.
```c
cwist_http_response *cwist_test_client_request_ex(cwist_test_client *client,
                                                  cwist_http_method_t method, const char *path,
                                                  const cwist_test_client_request_options *opts);
```

### 쿠키 저장소
```c
void        cwist_test_client_set_cookie(cwist_test_client *client,
                                         const char *name, const char *value, const char *path);
const char *cwist_test_client_get_cookie(cwist_test_client *client, const char *name);
void        cwist_test_client_clear_cookies(cwist_test_client *client);
```

### 테스트 단언 매크로
```c
CWIST_ASSERT_STATUS(res, expected_status)
CWIST_ASSERT_HEADER(res, header_name, expected_value)
CWIST_ASSERT_BODY_CONTAINS(res, snippet)
```
각 매크로는 실패하면 파일과 줄 번호가 들어간 `[ASSERT FAIL]` 메시지를 출력하고 `exit(1)`을
호출합니다. 프레임워크 자체 테스트 스위트와 같은 방식입니다.
