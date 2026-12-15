# OpenAPI와 Swagger UI로 API 문서화하기

이 가이드에서는 `CWIST_OPENAPI_*` 어노테이션으로 라우트를 기술하고, `cwist openapi` 명령으로
`openapi.json` 파일을 생성한 다음, `cwist_app_enable_swagger()`로 그 파일을 대화형 Swagger UI
페이지와 함께 제공하는 방법을 설명합니다.

## 1. 라우트에 어노테이션 달기

각 라우트는 대응하는 `cwist_app_<method>` 호출 대신 `<cwist/openapi.h>`의
`CWIST_OPENAPI_<METHOD>` 매크로로 선언합니다. 매크로(`GET`, `POST`, `PUT`, `DELETE`, `PATCH`)는
일반 라우팅 호출로 확장되므로 서버 동작은 같습니다. 이 매크로는 `cwist openapi`가 C 소스에서
라우트를 찾을 수 있게 하려고 둔 것입니다.

오퍼레이션을 설명하는 Doxygen 주석(`/** ... */`)은 매크로 바로 위에 둡니다.

```c
#include <cwist/sys/app/app.h>
#include <cwist/openapi.h>

static void list_users(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring_assign(res->body, "[{\"id\":1,\"name\":\"ada\"}]");
    cwist_http_header_add(&res->headers, "Content-Type", "application/json");
}

static void get_user(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring_assign(res->body, "{\"id\":1,\"name\":\"ada\"}");
    cwist_http_header_add(&res->headers, "Content-Type", "application/json");
}

int main(void) {
    cwist_app *app = cwist_app_create();

    /** @openapi.summary List users
     *  @openapi.description Returns all active users.
     *  @openapi.tags users,public
     *  @openapi.response 200 application/json User collection.
     *  @openapi.response 500 application/json Internal error. */
    CWIST_OPENAPI_GET(app, "/users", list_users);

    /** @openapi.summary Get one user
     *  @openapi.operation_id getUser
     *  @openapi.response 200 application/json The user.
     *  @openapi.response 404 application/json No such user. */
    CWIST_OPENAPI_GET(app, "/users/:id", get_user);

    cwist_app_enable_swagger(app, "/docs", "openapi.json");
    int rc = cwist_app_listen(app, 8099);
    cwist_app_destroy(app);
    return rc;
}
```

빌드 방법은 다른 CWIST 프로그램과 같습니다. [README](../../../README.md)를 참고하세요.

### 어노테이션 태그

태그는 주석 한 줄에 하나씩 씁니다.

| 태그 | `openapi.json`에 반영되는 항목 |
|-----|--------------------------|
| `@openapi.summary <text>` | `summary` |
| `@openapi.description <text>` | `description` |
| `@openapi.operation_id <id>` | `operationId` |
| `@openapi.tags a,b` | `tags`. 쉼표로 나눕니다 |
| `@openapi.response <code> <media-type> <text>` | `responses` 아래 항목 하나 |

도구는 소스를 다음과 같이 읽습니다.

* 라우트에는 매크로 위에서 가장 가까운 `/** ... */` 주석이 쓰입니다. 그 주석에 `@openapi.` 태그가
  없는 라우트도 문서에 나타나며, 이때는 설명이 "Success"인 `200` 응답 하나만 붙습니다.
* `@openapi.response`의 두 번째 단어는 항상 미디어 타입으로 읽습니다. 그러니 모든 줄에
  `application/json` 같은 미디어 타입을 쓰세요. `500 Internal error.`라고 쓰면 `Internal`을 미디어
  타입으로 보고 버리기 때문에 `"description": "error."`가 출력됩니다. 미디어 타입을 쓰면 스키마가
  `{"type": "object"}`인 `content` 항목이 만들어집니다. 요청 스키마와 응답 스키마는 생성하지
  않습니다.
* 라우트 경로의 `:name` 세그먼트는 `{name}`으로 바뀌고 필수 문자열 경로 파라미터로 나열됩니다.
  따라서 `/users/:id`는 `/users/{id}`로 출력됩니다.

## 2. `openapi.json` 생성하기

`cwist openapi`는 소스 파일이나 디렉터리를 받아 OpenAPI 3.1 문서를 씁니다. 디렉터리를 주면
`*.c`를 재귀적으로 찾습니다. 프로젝트 디렉터리에서 실행하세요.

```sh
cwist openapi src --title "Users API" --version 1.0.0
```

```
wrote openapi.json (2 paths)
```

| 옵션 | 의미 |
|--------|---------|
| `--output <file>` | 문서를 쓸 위치. 기본값: `openapi.json` |
| `--title <text>` | `info.title`. 기본값: `CWIST API` |
| `--version <text>` | `info.version`. 기본값: `0.1.0` |
| `--project <file>` | `.cwpro` 프로젝트 파일. 이 파일의 `openapi` 섹션이 위 기본값을 제공합니다 |

이 스크립트는 소스 트리의 `tools/cli/cwist`이며, `make install`을 실행하면 `cwist`라는 이름으로
설치됩니다. 소스 체크아웃에서는 `python3 tools/cli/cwist openapi ...`로 실행해도 됩니다.

다음은 위 프로그램으로 생성한 결과의 일부입니다.

```json
{
  "openapi": "3.1.0",
  "info": { "title": "Users API", "version": "1.0.0" },
  "paths": {
    "/users/{id}": {
      "get": {
        "summary": "Get one user",
        "operationId": "getUser",
        "parameters": [
          { "name": "id", "in": "path", "required": true, "schema": { "type": "string" } }
        ],
        "responses": {
          "200": { "description": "The user.", "content": { "application/json": { "schema": { "type": "object" } } } },
          "404": { "description": "No such user.", "content": { "application/json": { "schema": { "type": "object" } } } }
        }
      }
    }
  }
}
```

어노테이션을 고칠 때마다 명령을 다시 실행하세요. 서버가 이 파일을 직접 생성하지는 않습니다.

## 3. UI 제공하기

```c
void cwist_app_enable_swagger(cwist_app *app, const char *mount_path,
                              const char *openapi_json_path);
```

`cwist_app_enable_swagger(app, "/docs", "openapi.json")`은 GET 라우트 두 개를 등록합니다.

* `mount_path`는 Swagger UI를 불러오는 작은 HTML 페이지를 제공합니다. 여기서는 `"/docs"`이며,
  `NULL`을 넘겼을 때의 기본값도 `"/docs"`입니다.
* `/openapi.json`은 `openapi_json_path`에 있는 파일을 제공합니다. 요청마다 디스크에서 파일을
  읽으므로, 파일을 다시 생성하면 재시작하지 않아도 반영됩니다. 경로는 서버 프로세스의 작업
  디렉터리를 기준으로 해석하며, 파일이 없으면 `{"error":"openapi.json not found"}`와 함께 `404`를
  반환합니다.

`openapi.json`이 있는 디렉터리에서 서버를 시작하고 두 라우트를 확인하세요.

```sh
./users &
curl -i http://127.0.0.1:8099/docs
curl -i http://127.0.0.1:8099/openapi.json
```

둘 다 `200 OK`를 반환합니다. `/docs`는 `text/html`이고 `/openapi.json`은 `application/json`입니다.
브라우저에서 `http://127.0.0.1:8099/docs`를 열어 오퍼레이션을 직접 호출해 보세요.

알아 둘 점은 다음과 같습니다.

* HTML 페이지는 `mount_path`와 상관없이 항상 `/openapi.json`을 요청합니다.
* 페이지는 Swagger UI 스크립트와 스타일시트를 `https://unpkg.com/swagger-ui-dist@5/`에서
  불러오므로, 브라우저가 페이지를 렌더링하려면 인터넷에 연결되어 있어야 합니다. 서버는 인터넷
  연결이 필요 없습니다.
* 경로는 프로세스 전체에 하나뿐인 버퍼에 저장됩니다. 따라서 함수를 두 번째로 호출하면 프로세스 안의
  모든 앱이 쓰는 JSON 경로가 바뀝니다.
