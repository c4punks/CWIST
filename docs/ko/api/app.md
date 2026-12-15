# 프레임워크와 앱 API

*헤더:* `<cwist/sys/app/app.h>` (제안)

웹 애플리케이션을 빠르게 만들기 위한 고수준 추상화입니다.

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
켜면 CWIST는 HTTP/2와 호환되는 TLS 프로필로 TLS 컨텍스트를 다시 만들고, ALPN으로 `h2`를 협상하며, 앱의 HTTPS 요청 핸들러 슬롯을 HTTPS/2용으로 바꿉니다.
HTTP/2 핸들러는 디코딩한 요청을 기존 라우팅/미들웨어 스택으로 넘기므로 핸들러 코드를 바꿀 필요가 없습니다.
현재 구현은 의도적으로 범위가 좁습니다. TLS 연결 하나당 한 번에 요청 스트림 하나를 처리하며, 표준 클라이언트 preface, `SETTINGS`, `HEADERS`, `CONTINUATION`, `DATA`, `PING`, `GOAWAY`를 지원합니다.

### `cwist_app_use_pqc_layer`
```c
void cwist_app_use_pqc_layer(cwist_app *app, bool enabled);
```
포스트 양자 암호(PQC) 하이브리드 TLS 계층을 켭니다.
`enabled`가 `true`이면 CWIST는 키 교환 그룹 목록을 `X25519MLKEM768:X25519:P-256`으로 강제하고, 최소 버전을 TLS 1.3으로 설정하며, 기존 TLSv1.0-1.2 암호 스위트를 모두 비활성화합니다.
NIST 표준 ML-KEM-768(Kyber)과 고전적인 X25519 ECDH를 결합한 하이브리드 방식으로, 애플리케이션이 OpenSSL을 몰라도 **전송 계층의 양자 내성**을 얻습니다.
애플리케이션 코드는 BoringSSL을 직접 다루지 않습니다.

### `cwist_app_use_db`
```c
cwist_error_t cwist_app_use_db(cwist_app *app, const char *db_path);
cwist_db *cwist_app_get_db(cwist_app *app);
```
SQLite 데이터베이스를 열고(또는 다시 열고) 핸들을 `cwist_app`에 보관합니다. 들어오는 모든 요청은 `req->db`로 이 포인터를 자동으로 받으므로, 핸들러는 전역 변수 없이 쿼리를 실행할 수 있습니다.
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

매칭 순서: 정확한 경로가 먼저이고, 그다음 `:param` 라우트를 등록 순서대로, 마지막으로 `*`로
끝나는 와일드카드 라우트를 접두사가 긴 것부터 시도합니다 (등록 순서와 관계없이 `/static/*`가
`/*`보다 먼저 시도됩니다). 모든 종류의 라우트가 끝의 슬래시 하나를 무시하므로 `/users`는
`/users/`에도 매칭됩니다.

### `cwist_app_get_ex` / `_post_ex` / `_put_ex` / `_delete_ex` / `_patch_ex`
핸들러가 컨텍스트 포인터도 함께 받는 라우트를 등록합니다. 덕분에 전역 변수 없이 상태를 라우트에
묶을 수 있습니다 (예: 언어 바인딩의 클로저). 매칭, `:param` 경로, 미들웨어, 모든 전송 계층은
`cwist_app_get()`과 똑같이 동작합니다.

```c
typedef void (*cwist_handler_ex_func)(void *user_ctx, cwist_http_request *req,
                                      cwist_http_response *res);
typedef void (*cwist_handler_ctx_destroy_func)(void *user_ctx);

cwist_error_t cwist_app_get_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                               void *user_ctx, cwist_handler_ctx_destroy_func destroy);
```

호출할 때마다 `user_ctx`의 소유권은 앱으로 넘어갑니다. `destroy`가 NULL이 아니면
`user_ctx`를 인자로 정확히 한 번 호출됩니다.

- 앱이 파괴될 때;
- 같은 메서드와 경로(`:param` 세그먼트가 없는 경로)가 어떤 라우팅 함수로든 다시 등록될 때.
  단, 새 등록이 같은 NULL이 아닌 `user_ctx`를 넘기면 호출되지 않습니다;
- 등록이 실패하면 즉시. 이때 함수는 INT16 `-1`을 반환하고, 성공은 INT16 `0`입니다.

멀티포트 서브 앱은 컨텍스트를 소유하지 않고 공유합니다. 소유권을 호출자에게 남기려면
`destroy = NULL`을 넘기세요. 핸들러는 여러 워커 스레드에서 동시에 실행될 수 있으므로, 공유
컨텍스트는 자체 동기화가 필요합니다.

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
메모리 버퍼에 담긴 원시 HTTP/1.x 요청에 대해 라우터/미들웨어/핸들러 파이프라인 전체를
실행합니다. 소켓, 스레드, 이벤트 루프가 필요 없습니다. 응답은 새로 할당한 버퍼에 직렬화되며
(상태 줄 + 헤더 + 본문), 호출자가 `cwist_free()`로 해제합니다. 단발성 `Connection: close`
의미를 가지며, WASM 호스트 같은 내장 전송 계층을 위한 인메모리 진입점입니다.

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

파라미터가 없는 라우트는 해시 테이블에 저장되어 O(1)로 조회되고, 파라미터가 있는 패턴은 순차 매칭으로 처리됩니다.

`cwist_app_use()`로 등록한 미들웨어는 WebSocket 라우트(`cwist_app_ws`, `cwist_app_ws_opt`, `cwist_app_ws_async`)의 업그레이드 요청에서도 업그레이드 전에 실행됩니다. 인증이나 rate limit 미들웨어가 `next`를 부르지 않고 응답하면 그 응답으로 업그레이드가 멈춥니다.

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

브라우저는 모든 WebSocket 핸드셰이크에 페이지의 origin을 보내고 사이트의 쿠키를 붙이므로, 쿠키를 신뢰하는 라우트는 자기 페이지만 받아야 합니다(RFC 6455 section 10.2). 항목은 정확한 origin(`"https://app.example.com"`)이거나 `"same-origin"`이며, 후자는 호스트와 포트가 요청의 `Host`와 같은 `Origin`을 받습니다. 목록이 있으면 `Origin`이 없거나 다른 origin인 핸드셰이크는 403을 받습니다. 목록이 없는 라우트는 `CWIST_WS_ALLOWED_ORIGINS`(같은 항목을 쉼표로 구분)가 설정되어 있으면 그것을 쓰고, 아니면 모든 origin을 받습니다. 라우트를 등록한 뒤에 호출하세요. `NULL, 0`은 목록을 지웁니다.

```c
static const char *const origins[] = {"https://app.example.com", "same-origin"};
cwist_app_ws(app, "/chat", chat_handler);
cwist_app_ws_allow_origins(app, "/chat", origins, 2);
```

### `cwist_app_ws_set_deflate`
WebSocket 라우트 하나의 RFC 7692 permessage-deflate를 켜거나 끕니다(기본은 켬, `CWIST_WS_DEFLATE`로 전체를 끈 경우 제외).
```c
bool cwist_app_ws_set_deflate(cwist_app *app, const char *path, bool enabled);
```

공격자가 고른 텍스트와 비밀을 함께 보내는 라우트는 길이 부채널을 피하려고 압축을 끌 수 있습니다. `CWIST_WS_DEFLATE_MIN_BYTES`(128)보다 짧은 메시지와 DEFLATE로 줄지 않는 메시지는 항상 압축 없이 보냅니다. zlib 스트림은 메시지 하나를 처리하는 동안만 공유 풀에서 빌려 쓰므로 유휴 연결은 압축기 메모리를 갖지 않습니다.

### `cwist_endpoint_opt_t`
각 라우트에는 동작 플래그 비트마스크를 붙일 수 있습니다.

| 플래그 | 설명 |
| ---- | ----------- |
| `CWIST_DYNAMIC` | 기본 동적 핸들러 동작. |
| `CWIST_ENDPOINT_FIXED` | 라우트의 응답이 요청과 무관하다는 힌트. **현재 리비전에서는 캐싱을 켜지 않습니다.** 모든 요청은 평소처럼 디스패치됩니다. `docs/fixed-cache-status.md`와 ADR-0001(초안 PR #85)을 보세요. |
| `CWIST_ENDPOINT_FILE` | 엔드포인트가 파일을 스트리밍한다는 힌트로, Linux/BSD의 `sendfile` 빠른 경로를 켭니다. |

플래그는 `_opt` 도우미로 설정합니다.

```c
cwist_app_get_opt(app, "/feed", feed_handler, CWIST_ENDPOINT_FIXED);
cwist_app_get_opt(app,
                  "/download/:id",
                  download_handler,
                  CWIST_DYNAMIC | CWIST_ENDPOINT_FILE);
```

플래그는 OR로 묶어 동작을 조합할 수 있습니다 (예: `fixed + file`).

## 정적 자산

### `cwist_app_static`
```c
cwist_error_t cwist_app_static(cwist_app *app, const char *url_prefix, const char *dir);
```
디렉터리를 URL 접두사에 마운트합니다 (경로 정규화 + 경로 순회 방지). 정적 응답도 미들웨어 체인을 거치며 `Content-Length`, `ETag`, `Last-Modified`, `Accept-Ranges`를 담습니다. HEAD에는 본문 없이 헤더만 보냅니다.

파일은 메모리 캐시에 있으면 캐시에서, 없으면 디스크에서 스트리밍으로 보냅니다. 시작할 때 캐시는 예산이 허락하는 만큼 `CWIST_STATIC_CACHE_MAX_FILE` 바이트(기본 8 MiB) 이하의 파일로 채워집니다. 예산은 `cwist_app_set_max_memspace()` 값, 없으면 정적 트리 크기의 두 배이며 256 MiB를 넘지 않습니다. 캐시에 없는 파일이 요청되면 크기 제한 안일 때 캐시 잠금 밖에서 읽어 캐시에 넣고, 예산에 들어갈 때까지 가장 오래 쓰이지 않은 파일을 내보냅니다. 제한이나 전체 예산보다 큰 파일은 요청마다 디스크에서 스트리밍합니다. 캐시된 파일이 디스크에서 바뀌면 핫 리로드가 교체하며, 새 버전이 들어가지 않으면 캐시 사본을 버리고 디스크에서 스트리밍합니다. 시작 시 스캔은 디렉터리를 가리키는 심볼릭 링크를 따라가지 않으며, 루트 안을 가리키는 그런 링크 아래의 파일도 요청 시에는 그대로 제공됩니다.

## 에러 처리

### `cwist_app_set_error_handler`
상태 코드 400 이상(예: 404 Not Found)에 대한 전역 에러 핸들러를 등록합니다.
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
핸들러에서 쓰지 않는 파라미터에 대한 컴파일러 경고는 `CWIST_UNUSED()` 매크로로 끕니다.
```c
void my_handler(cwist_http_request *req, cwist_http_response *res) {
    CWIST_UNUSED(req);
    cwist_sstring_assign(res->body, "Hello");
}
```

## 동시성과 스레드 안전성

- **멀티스레딩**: `cwist_app_listen`은 멀티스레드 서버를 시작합니다 (요청당 스레드 하나). 핸들러와 미들웨어는 반드시 스레드 안전해야 합니다.
- **전역 상태**: 핸들러에서 전역 변수를 피하세요. 공유 상태가 필요하면 적절한 동기화 수단(예: `pthread_mutex_t`)으로 보호해야 합니다.
- **컨텍스트 전달**: 각 핸들러는 공유 인프라로 `req->app`/`req->db`를 받으며, `req->private_data`는 미들웨어 간 통신용으로 남아 있습니다.

## 메모리 소유권 규칙

- **프레임워크 소유**: 핸들러에 전달되는 `cwist_http_request`와 `cwist_http_response` 객체는 프레임워크가 소유합니다. 핸들러 안에서 파괴하지 마세요.
- **빌린 문자열**: `cwist_http_header_get`이나 `cwist_json_get_raw`가 반환하는 문자열은 빌린 것입니다. 빌더나 요청이 파괴된 뒤에도 필요하면 복사해야 합니다.
- **명시적 파괴**: `_create`로 만든 객체(예: `cwist_json_builder_create`, `cwist_websocket_upgrade`)는 호출자가 대응하는 `_destroy` 함수로 파괴해야 합니다.

### `cwist_app_listen`
```c
int cwist_app_listen(cwist_app *app, int port);
```
지정한 포트에서 서버 루프를 시작합니다.

## 인메모리 테스트 클라이언트

*헤더:* `<cwist/sys/app/test_client.h>`

`cwist_test_client`는 소켓을 열지 않고 합성 HTTP 요청을 앱의 라우터와 미들웨어로 직접
보냅니다. 그래서 통합 테스트가 포트도, 종료 경합도 없이 프로세스 안에서 실행됩니다.

### `cwist_test_client_create` / `cwist_test_client_destroy`
```c
cwist_test_client *cwist_test_client_create(cwist_app *app);
void               cwist_test_client_destroy(cwist_test_client *client);
```
`app`에 묶인 테스트 클라이언트를 만들고 파괴합니다. 클라이언트는 인스턴스별 쿠키 저장소를
유지하며, 이후 요청에 자동으로 실어 보냅니다.

### 요청 도우미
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

헤더, 쿠키, 쿼리 문자열을 모두 제어하려면 다음을 사용합니다.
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
각 매크로는 실패하면 파일과 줄 번호가 포함된 `[ASSERT FAIL]` 메시지를 출력하고
`exit(1)`을 호출합니다. 프레임워크 자체 테스트 스위트와 같은 방식입니다.
