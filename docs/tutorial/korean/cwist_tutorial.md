# CWIST 웹 개발 튜토리얼 (A to Z)

> English: [../cwist_tutorial.md](../cwist_tutorial.md)

Spring Boot나 ReactJS를 이미 알고 있다면 더욱 환영합니다! CWIST는 C로 작성한 고성능 초경량 웹 프레임워크입니다. 이 튜토리얼은 CWIST의 철학과 구조를 빠르게 파악해 실제 웹 애플리케이션 개발에 바로 쓸 수 있도록 돕습니다.

> **철학**: "명시적이고, 가볍고, 안전하게." CWIST는 마법을 최소화하고 C의 성능을 100% 활용하면서도 현대적인 웹 개발 경험(라우팅, JSON, DB, JWT, WebSocket)을 제공합니다.

---

## 목차
1. [Hello World: 첫 서버 띄우기](#1-hello-world-첫-서버-띄우기)
2. [라우팅과 핸들러 (Mux Router)](#2-라우팅과-핸들러-mux-router)
3. [JSON 파싱과 Zod 스키마 검증](#3-json-파싱과-zod-스키마-검증)
4. [미들웨어 (CORS, 로깅)](#4-미들웨어-cors-로깅)
5. [데이터베이스와 마이그레이션 (SQLite)](#5-데이터베이스와-마이그레이션-sqlite)
6. [인증 (JWT와 DB 암호화)](#6-인증-jwt와-db-암호화)
7. [PQC TLS (양자 내성 하이브리드 키 교환)](#7-pqc-tls-양자 내성-하이브리드-키-교환)
8. [WebSocket 연동 (실시간 양방향 통신)](#8-websocket-연동-실시간-양방향-통신)
9. [템플릿 엔진과 정적 파일 제공](#9-템플릿-엔진과-정적-파일-제공)
10. [동적 CSS Composer (WASM과 SSR)](#10-동적-css-composer-wasm과-ssr)

---

## 1. Hello World: 첫 서버 띄우기

CWIST의 중심은 `cwist_app` 객체입니다. Spring의 `ApplicationContext`처럼 애플리케이션의 수명 주기를 관리합니다.

```c
#include <cwist/sys/app/app.h>
#include <cwist/core/sstring/sstring.h>

// 요청 핸들러 (Spring의 @GetMapping)
void hello_handler(cwist_http_request *req, cwist_http_response *res) {
    cwist_sstring_assign(res->body, "Hello, CWIST World!");
    cwist_http_header_add(&res->headers, "Content-Type", "text/plain");
}

int main() {
    // 1. 앱 생성
    cwist_app *app = cwist_app_create();
    
    // 2. 라우터 설정
    cwist_app_get(app, "/hello", hello_handler);
    
    // 3. 포트 8080에서 서버 실행 (블로킹)
    cwist_app_listen(app, 8080);
    
    cwist_app_destroy(app);
    return 0;
}
```

---

## 2. 라우팅과 핸들러 (Mux Router)

이 절에서는 동적 경로(경로 파라미터)와 쿼리 문자열(쿼리 파라미터)을 처리하는 방법을 살펴봅니다. CWIST는 React Router나 Express와 매우 비슷한 직관적인 패턴을 제공합니다.

```c
#include <cwist/app.h>
#include <stdio.h>

// 예: /users/:id?role=admin
void user_profile_handler(cwist_http_request *req, cwist_http_response *res) {
    // 경로 파라미터 읽기 (:id)
    const char *user_id = cwist_query_map_get(req->path_params, "id");
    
    // 쿼리 파라미터 읽기 (?role=admin)
    const char *role = cwist_query_map_get(req->query_params, "role");

    char buf[256];
    snprintf(buf, sizeof(buf), "User ID: %s, Role: %s", user_id, role ? role : "user");
    
    cwist_sstring_assign(res->body, buf);
}

int main() {
    cwist_app *app = cwist_app_create();
    
    // 동적 라우트 등록
    cwist_app_get(app, "/users/:id", user_profile_handler);
    // ...
}
```

---

## 3. JSON 파싱과 Zod 스키마 검증

TypeScript 진영의 `zod`에서 영감을 받은 강력한 런타임 스키마 검증기입니다. 클라이언트가 보낸 JSON을 안전하게 파싱하고 타입을 검증합니다.

```c
#include <cwist/app.h>
#include <cwist/core/utils/zod.h>
#include <cjson/cJSON.h>

// 1. 스키마 정의 (name은 필수 문자열, age는 필수 정수)
static const cwist_schema_field_t user_fields[] = {
    {"name", {NULL}, CWIST_FIELD_STRING, true},
    {"age", {NULL}, CWIST_FIELD_INT, true},
};
static const cwist_schema_t user_schema = {user_fields, 2};

void create_user_handler(cwist_http_request *req, cwist_http_response *res) {
    // 2. 검증 (Body -> JSON)
    cJSON *parsed_json = NULL;
    const char *raw = (req->body && req->body->data) ? req->body->data : "";
    cwist_zod_result_t z_res = cwist_zod_parse(raw, &user_schema, &parsed_json);

    if (!z_res.valid || !parsed_json) {
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->body,
                             z_res.error_count > 0 ? z_res.errors[0].message : "invalid JSON");
        return;
    }

    res->status_code = CWIST_HTTP_CREATED;

    // 3. JSON 응답 생성 (cJSON 빌더 패턴)
    cJSON *reply = cJSON_CreateObject();
    cJSON_AddStringToObject(reply, "status", "User created");
    cJSON_AddStringToObject(reply, "name", cJSON_GetObjectItem(parsed_json, "name")->valuestring);

    char *json_str = cJSON_PrintUnformatted(reply);
    cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    cwist_sstring_assign(res->body, json_str);

    cJSON_free(json_str);
    cJSON_Delete(reply);
    cJSON_Delete(parsed_json);
}
```

---

## 4. 미들웨어 (CORS, 로깅)

모든 요청이 거쳐 가는 파이프라인(Spring의 Interceptor, Express의 Middleware)을 쉽게 만들 수 있습니다.

```c
#include <cwist/app.h>

// CORS 처리 미들웨어: next를 호출하면 다음 단계(다음 미들웨어 또는 핸들러)로 진행
void cors_middleware(cwist_http_request *req, cwist_http_response *res, cwist_handler_func next) {
    cwist_http_header_add(&res->headers, "Access-Control-Allow-Origin", "*");
    cwist_http_header_add(&res->headers, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");

    // OPTIONS 요청에는 바로 응답 (next를 호출하지 않으면 체인 중단)
    if (req->method == CWIST_HTTP_OPTIONS) {
        res->status_code = CWIST_HTTP_NO_CONTENT;
        return;
    }

    if (next) next(req, res);
}

int main() {
    cwist_app *app = cwist_app_create();

    // 미들웨어 등록 (전역 적용)
    cwist_app_use(app, cors_middleware);
    // ...
}
```

---

## 5. 데이터베이스와 마이그레이션 (SQLite)

CWIST는 임베디드 SQLite를 완전히 지원하며, 앱 수명 주기에 연결된 커넥션 풀과 마이그레이션 도구를 제공합니다.

```c
#include <cwist/app.h>
#include <cwist/core/db/sql.h>
#include <cwist/core/db/migrate.h>

void get_users_handler(cwist_http_request *req, cwist_http_response *res) {
    // req->db는 cwist_app_use_db()로 앱에 연결한 DB 인스턴스
    cwist_db *db = req->db;

    sqlite3_stmt *stmt = NULL;
    if (!db || sqlite3_prepare_v2(db->conn, "SELECT id, name FROM users", -1, &stmt, NULL) !=
                   SQLITE_OK) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }

    cJSON *users_array = cJSON_CreateArray();
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        cJSON *user = cJSON_CreateObject();
        cJSON_AddNumberToObject(user, "id", sqlite3_column_int(stmt, 0));
        cJSON_AddStringToObject(user, "name", (const char *)sqlite3_column_text(stmt, 1));
        cJSON_AddItemToArray(users_array, user);
    }
    sqlite3_finalize(stmt);

    char *json_str = cJSON_PrintUnformatted(users_array);
    cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    cwist_sstring_assign(res->body, json_str);
    cJSON_free(json_str);
    cJSON_Delete(users_array);
}

// 스키마 마이그레이션 (버전 순서대로 한 번씩만 적용)
static const cwist_migration_t migrations[] = {
    {.version = 1,
     .name = "create_users",
     .up_sql = "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT);",
     .down_sql = "DROP TABLE users;"},
    {.version = 2,
     .name = "insert_seed",
     .up_sql = "INSERT INTO users (name) VALUES ('Alice'), ('Bob');",
     .down_sql = "DELETE FROM users;"},
};

int main() {
    cwist_app *app = cwist_app_create();

    // DB 연결 ("file.db" 또는 ":memory:")
    cwist_error_t err = cwist_app_use_db(app, "app_data.db");
    if (!cwist_error_is_ok(&err)) {
        cwist_error_dispose(&err);
        cwist_app_destroy(app);
        return 1;
    }

    // 스키마 마이그레이션 자동 적용
    if (cwist_migrate_up(cwist_app_get_db(app)->conn, migrations, 2) != CWIST_MIGRATE_OK) {
        cwist_app_destroy(app);
        return 1;
    }

    cwist_app_get(app, "/users", get_users_handler);
    cwist_app_listen(app, 8080);
    cwist_app_destroy(app);
    return 0;
}
```

---

## 6. 인증 (JWT와 DB 암호화)

현대 웹에 꼭 필요한 무상태(stateless) JWT 인증을 내장 함수로 지원합니다.

```c
#include <cwist/app.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/security/jwt/jwt.h>
#include <string.h>

#define SECRET_KEY "my_super_secret"

// 로그인 성공 시 JWT 발급
void login_handler(cwist_http_request *req, cwist_http_response *res) {
    cJSON *payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "user_id", "12345");
    cJSON_AddStringToObject(payload, "role", "admin");
    char *payload_json = cJSON_PrintUnformatted(payload);
    cJSON_Delete(payload);

    // 3600초(1시간) 동안 유효한 토큰 생성 (exp 클레임은 자동 추가)
    char *token = cwist_jwt_sign(payload_json, SECRET_KEY, 3600);
    cJSON_free(payload_json);

    if (!token) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_sstring_assign(res->body, token);
    cwist_free(token);
}

// API 요청의 JWT를 검증하는 미들웨어
void auth_middleware(cwist_http_request *req, cwist_http_response *res, cwist_handler_func next) {
    const char *auth_header = cwist_http_header_get(req->headers, "Authorization");

    if (auth_header && strncmp(auth_header, "Bearer ", 7) == 0) {
        // 서명과 exp 검증에 성공하면 클레임 객체, 실패하면 NULL 반환
        cwist_jwt_claims *claims = cwist_jwt_verify(auth_header + 7, SECRET_KEY);
        if (claims) {
            // 토큰이 유효하므로 통과! (예: cwist_jwt_claims_get(claims, "role"))
            cwist_jwt_claims_destroy(claims);
            if (next) next(req, res);
            return;
        }
    }

    // 실패 시 401 응답 (next를 호출하지 않으면 체인 중단)
    res->status_code = CWIST_HTTP_UNAUTHORIZED;
    cwist_sstring_assign(res->body, "{\"error\": \"Unauthorized\"}");
}
```

---

## 7. PQC TLS (양자 내성 하이브리드 키 교환)

CWIST는 코드 한 줄로 양자 내성(post-quantum) 하이브리드 TLS를 켤 수 있습니다. 기존 X25519 ECDH에 NIST 표준 ML-KEM-768(Kyber 계열)을 결합한 하이브리드 KEM이므로, 양자 컴퓨터를 상대로도 키 교환이 안전하게 유지됩니다.

```c
#include <cwist/sys/app/app.h>

int main() {
    cwist_app *app = cwist_app_create();

    // HTTPS 활성화
    cwist_app_use_https(app, "server.crt", "server.key");

    // PQC 하이브리드 레이어 활성화: 한 줄이면 충분
    cwist_app_use_pqc_layer(app, true);

    // 이제 모든 TLS 1.3 연결은 X25519MLKEM768:X25519:P-256 그룹을 사용합니다.
    // TLS 1.2 이하는 자동으로 비활성화됩니다.
    cwist_app_listen(app, 8443);
    cwist_app_destroy(app);
    return 0;
}
```

### 보안 정책 요약

| 항목 | 설정 |
|------|------|
| 키 교환 그룹 | `X25519MLKEM768:X25519:P-256` |
| 최소 TLS 버전 | 1.3 |
| 레거시 TLS | 비활성화 (1.0, 1.1, 1.2 제거) |
| 다운그레이드 방지 | 활성화 |

> **참고**: 이 설정은 **전송 계층**의 키 교환에만 적용됩니다. 인증서 서명까지 PQC로 바꾸려면 `cwist_app_use_pqc_cert()` 같은 별도 기능이 필요한데, 현재 생태계에서는 아직 지나치게 앞선 단계로 봅니다.

---

## 8. WebSocket 연동 (실시간 양방향 통신)

CWIST는 같은 포트에서 HTTP 트래픽을 WebSocket으로 쉽게 업그레이드할 수 있습니다. `cwist_app_ws()`로 경로를 등록하면 업그레이드 핸드셰이크는 프레임워크가 처리하고, 핸들러는 연결된 `cwist_websocket`만 다룹니다.

```c
#include <cwist/app.h>
#include <cwist/net/websocket/websocket.h>
#include <stdio.h>

// 연결마다 한 번 호출됩니다. 업그레이드(101 응답)는 프레임워크가 처리하며,
// 이 함수가 반환하면 연결이 정리됩니다.
void chat_handler(cwist_websocket *ws) {
    cwist_ws_frame *frame;
    // 연결이 닫히거나 에러가 나면 NULL (PING에 대한 PONG 응답은 자동)
    while ((frame = cwist_websocket_receive(ws)) != NULL) {
        if (frame->opcode == CWIST_WS_FRAME_CLOSE) {
            cwist_websocket_frame_destroy(frame);
            break;
        }
        if (frame->opcode == CWIST_WS_FRAME_TEXT) {
            printf("Received: %.*s\n", (int)frame->payload_len, (const char *)frame->payload);
            // 에코 응답 (클라이언트로 다시 전송)
            cwist_websocket_send(ws, CWIST_WS_FRAME_TEXT, frame->payload, frame->payload_len);
        }
        cwist_websocket_frame_destroy(frame);
    }
    printf("Client disconnected.\n");
}

int main() {
    cwist_app *app = cwist_app_create();
    cwist_app_ws(app, "/chat", chat_handler);
    cwist_app_listen(app, 8080);
    cwist_app_destroy(app);
    return 0;
}
```

---

## 9. 템플릿 엔진과 정적 파일 제공

HTML 기반 SSR(Server-Side Rendering) 프로젝트를 만들거나 React 빌드 결과물(정적 파일)을 제공할 때 유용합니다.

기존 렌더링 함수는 실패하면 NULL을 반환합니다. `cwist_template_render_ex`나
`cwist_template_render_file_ex`에 선택 인자인 `cwist_template_error_t`를 넘기면 에러 코드,
0부터 세는 바이트 오프셋, 소스 경로, 태그 종류도 함께 받을 수 있습니다. include된 파일 안에서 난
에러는 그 파일을 가리키고, include I/O 에러와 깊이 에러는 부모 소스의 include 태그를 가리킵니다.
진단 구조체는 경로의 복사본을 직접 소유하므로 초기화나 정리가 필요 없습니다.

사용자가 수정할 수 있는 테마처럼 신뢰도가 낮은 곳에서 템플릿을 가져온다면
`cwist_template_render_file_rooted`나 `cwist_template_render_rooted`로 include를 특정 디렉터리
안으로 제한하세요.

```c
#include <cwist/core/template/template.h>

cwist_sstring *render_theme(const cJSON *context) {
    cwist_template_error_t error;
    cwist_sstring *output =
        cwist_template_render_file_rooted("views/index.html", context, "views", &error);
    if (!output && error.code == CWIST_TEMPLATE_ERROR_FORBIDDEN) {
        /* include가 views/ 밖으로 나가려 했습니다. error.file_path가 해당 파일입니다. */
    }
    return output;
}
```

모든 `{% include %}`는 정규화되며, root 밖의 include는 `CWIST_TEMPLATE_ERROR_FORBIDDEN`으로
실패합니다. `..` 세그먼트, 절대 경로, root 밖을 가리키는 심볼릭 링크가 모두 여기에 해당합니다.
root는 include가 가리키는 파일을 바꾸지 않으며, root 밖의 파일을 거부할 뿐입니다. 메모리에 있는
템플릿에서는 상대 경로 include를 root 기준으로 해석합니다. 베어메탈 빌드에는 `realpath()`가
없으므로 모든 root를 거부합니다.

```c
#include <cwist/app.h>
#include <cwist/core/template/template.h>
#include <cjson/cJSON.h>
#include <stdio.h>

void render_home_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;

    // 데이터 주입 (예: {{ title }} 변수 치환)
    cJSON *context = cJSON_CreateObject();
    cJSON_AddStringToObject(context, "title", "CWIST Homepage");
    cJSON_AddStringToObject(context, "user", "Developer");

    // 템플릿 파일을 읽어 렌더링
    cwist_template_error_t error;
    cwist_sstring *output = cwist_template_render_file_ex("views/index.html", context, &error);
    cJSON_Delete(context);

    // 렌더링 후 응답
    if (output) {
        cwist_sstring_assign(res->body, output->data);
        cwist_sstring_destroy(output);
    } else {
        fprintf(stderr, "Template error %d at %s:%zu (%s)\n", (int)error.code,
                error.file_path, error.byte_offset, error.tag_type ? error.tag_type : "file");
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_sstring_assign(res->body, "Failed to render template");
    }
    cwist_http_header_add(&res->headers, "Content-Type", "text/html");
}

int main() {
    cwist_app *app = cwist_app_create();

    cwist_app_get(app, "/", render_home_handler);

    // 정적 디렉터리 마운트 (React나 Vue 빌드 결과물 제공용)
    // "/public" URL로 들어온 요청에는 "./public" 폴더의 파일을 제공
    cwist_app_static(app, "/public", "./public");

    cwist_app_listen(app, 8080);
    cwist_app_destroy(app);
    return 0;
}
```

---

## 10. 동적 CSS Composer (WASM과 SSR)

CWIST는 단순한 백엔드를 넘어, C의 강력한 수치 연산을 바탕으로 **디자인 시스템을 런타임에 합성하는 CSS Composer**를 제공합니다. 색상의 명도(lightness)에서 Hover와 Active 상태를 수학적으로 도출하고, 곡률(roundness)과 여백(spacing)을 동적으로 계산합니다.

대표적인 사용 방식 두 가지를 소개합니다.

### 방법 A: 100% 서버 사이드 렌더링 (SSR)
서버가 테마 CSS를 동적으로 생성해 렌더링 시점에 주입합니다. 사용자별 커스텀 테마를 제공할 때 매우 유용합니다.

```c
#include <cwist/app.h>
#include <cwist/core/html/css_composer.h>

void theme_css_handler(cwist_http_request *req, cwist_http_response *res) {
    cwist_css_config cfg;
    cwist_css_config_init(&cfg);

    // 쿼리 파라미터의 hex 코드를 파싱해 기본 색상(primary color)으로 지정
    const char *color = cwist_query_map_get(req->query_params, "color");
    if (color) {
        cfg.primary_color = cwist_color_hex_to_rgb(color);
    }
    
    // 다크 모드 여부 지정
    const char *dark = cwist_query_map_get(req->query_params, "dark");
    cfg.is_dark_mode = (dark && strcmp(dark, "1") == 0);

    // CSS 합성에 필요한 계산(HSL 변환 등)을 수행하고 스타일시트 문자열 반환
    cwist_sstring *css_output = cwist_css_generate_stylesheet(&cfg);

    cwist_sstring_assign(res->body, css_output->data);
    cwist_http_header_add(&res->headers, "Content-Type", "text/css");
    
    cwist_sstring_destroy(css_output);
}

int main() {
    cwist_app *app = cwist_app_create();
    
    // <link rel="stylesheet" href="/theme.css?color=ff5733&dark=1">로 접근 가능
    cwist_app_get(app, "/theme.css", theme_css_handler);
    
    cwist_app_listen(app, 8080);
    cwist_app_destroy(app);
    return 0;
}
```

### 방법 B: React + WebAssembly (WASM)로 클라이언트 사이드 합성
CWIST의 `css_composer.c`는 프레임워크와 독립적으로 작성되어 있습니다. 그래서 Emscripten으로 `.wasm`으로 빌드한 뒤 React 앱에 가져와 클라이언트에서 바로 연산을 실행할 수 있습니다.

1. **WASM 빌드 (Emscripten)**
```bash
emcc src/core/html/css_composer.c -Iinclude \
    -s EXPORTED_FUNCTIONS="['_cwist_color_hex_to_rgb', '_cwist_css_generate_stylesheet', '_malloc', '_free']" \
    -o public/css_composer.js
```

2. **React에서 사용하기 (동적 디자인 시스템)**
```javascript
import React, { useEffect, useState } from 'react';

function DynamicThemeApp() {
  const [themeColor, setThemeColor] = useState("#3B82F6");

  useEffect(() => {
    // 1. WASM 모듈 로드
    window.Module().then((module) => {
      // 2. 입력받은 hex 코드를 C의 RGB 구조체로 변환
      const hexPtr = module.allocateUTF8(themeColor);
      const rgb = module._cwist_color_hex_to_rgb(hexPtr);
      module._free(hexPtr);

      // (가상 예시) C의 config 구조체를 메모리에 구성한 뒤 CSS 합성
      // 실제로는 JS <-> C 브리지 함수(wrapper)를 만들어 호출하는 편이 쉽습니다.
      const cssStringPtr = module._cwist_css_generate_stylesheet(/* config_ptr */);
      const cssString = module.UTF8ToString(cssStringPtr);

      // 3. 브라우저 DOM에 즉시 주입
      document.getElementById('dynamic-theme').innerText = cssString;
    });
  }, [themeColor]);

  return (
    <div className="bg-body text-main">
      <style id="dynamic-theme"></style>
      <input type="color" value={themeColor} onChange={e => setThemeColor(e.target.value)} />
      <button className="bg-primary radius-md">CWIST Themed Button</button>
    </div>
  );
}
```

---

### 마치며
C 기반 환경에서도 웹 개발이 얼마나 친숙하고 선언적일 수 있는지 이 튜토리얼에서 확인하셨기를 바랍니다. `cwist_app` 구조체가 전체 수명 주기를 소유하고 `cwist_app_get()` 같은 등록 함수가 라우팅을 담당한다는 점만 기억하면, 요즘 모던 프레임워크와 같은 아키텍처로 개발할 수 있습니다.
