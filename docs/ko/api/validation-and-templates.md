# 검증, 템플릿, JSON 복구 및 멀티파트 API

*헤더:* `<cwist/core/validation/bind.h>`, `<cwist/core/template/template.h>`, `<cwist/core/utils/zod.h>`, `<cwist/core/utils/json_heal.h>`, `<cwist/net/http/multipart.h>`

선언적 C 구조체 요청 바인딩, HTML 자동 이스케이프 템플릿 엔진, 엄격한 Zod 스타일 JSON 스키마 검증, 3단계 JSON 복구 파이프라인, RFC 7578 `multipart/form-data` 파서 API입니다.

## 선언적 요청 바인딩

*헤더:* `<cwist/core/validation/bind.h>`

JSON 본문, URL 인코딩 폼 데이터, URL 쿼리 문자열을 필드 단위 검증 규칙과 함께 사용자 정의 C 구조체로 직접 매핑합니다.

### 규칙 및 필드 타입
```c
typedef enum cwist_bind_rule_type {
    CWIST_BIND_RULE_REQUIRED,
    CWIST_BIND_RULE_MIN_LEN,
    CWIST_BIND_RULE_MAX_LEN,
    CWIST_BIND_RULE_MIN_VAL,
    CWIST_BIND_RULE_MAX_VAL,
    CWIST_BIND_RULE_REGEX,
    CWIST_BIND_RULE_EMAIL,
    CWIST_BIND_RULE_CUSTOM,
} cwist_bind_rule_type_t;

typedef struct cwist_bind_rule {
    cwist_bind_rule_type_t type;
    union {
        size_t min_len;
        size_t max_len;
        long double min_val;
        long double max_val;
        const char *pattern;
        struct {
            bool (*fn)(const char *value, size_t len, void *ctx);
            void *ctx;
        } custom;
    } u;
    const char *error_message;
} cwist_bind_rule_t;

typedef enum cwist_bind_field_type {
    CWIST_BIND_BOOL,
    CWIST_BIND_INT,
    CWIST_BIND_UINT,
    CWIST_BIND_FLOAT,
    CWIST_BIND_DOUBLE,
    CWIST_BIND_STRING,
    CWIST_BIND_SSTRING,
    CWIST_BIND_JSON_OBJECT,
} cwist_bind_field_type_t;

typedef struct cwist_bind_field {
    const char *json_key;
    cwist_bind_field_type_t target_type;
    size_t target_offset;
    size_t target_size;
    const cwist_bind_rule_t *rules;
    size_t rule_count;
} cwist_bind_field_t;

typedef struct cwist_bind_schema {
    const cwist_bind_field_t *fields;
    size_t field_count;
    size_t struct_size;
} cwist_bind_schema_t;
```
존재 여부는 `CWIST_BIND_RULE_REQUIRED`만 검사합니다. 키가 없거나 JSON `null`이면 나머지 규칙은 건너뛰고 대상 멤버는 0으로 초기화됩니다. 규칙 배열은 `type == -1` 센티넬로 끝나야 하며(센티넬 앞 최대 31개), `CWIST_BIND_RULES()` 매크로가 이를 자동으로 붙입니다.

### 오류 결과 타입 및 매크로
```c
#define CWIST_BIND_MAX_ERRORS 32
#define CWIST_BIND_MSG_MAX 256
#define CWIST_BIND_KEY_MAX 64

typedef struct cwist_bind_error {
    char key[CWIST_BIND_KEY_MAX];
    char message[CWIST_BIND_MSG_MAX];
} cwist_bind_error_t;

typedef struct cwist_bind_result {
    bool ok;
    cwist_bind_error_t errors[CWIST_BIND_MAX_ERRORS];
    size_t error_count;
} cwist_bind_result_t;
```
헬퍼 매크로: `CWIST_BIND_TYPEOF(x)`, `CWIST_BIND_OFFSET(st, m)`, `CWIST_BIND_SIZEOF(st, m)`, `CWIST_BIND_RULES(name, ...)`, `CWIST_BIND_FIELD(StructType, MemberName, JsonKey, RulesArray)`, `CWIST_BIND_SCHEMA(StructType, FieldArray)`, 그리고 규칙 생성기 `CWIST_RULE_REQUIRED()`, `CWIST_RULE_MIN_LEN(n)`, `CWIST_RULE_MAX_LEN(n)`, `CWIST_RULE_MIN_VAL(v)`, `CWIST_RULE_MAX_VAL(v)`, `CWIST_RULE_REGEX(pat)`, `CWIST_RULE_EMAIL()`, `CWIST_RULE_CUSTOM(fn_ptr, ctx_ptr)`.

### 바인딩 함수
```c
bool cwist_app_req_bind_json(cwist_http_request *req, const cwist_bind_schema_t *schema, void *out,
                             cwist_bind_result_t *result);
bool cwist_app_req_bind_form(cwist_http_request *req, const cwist_bind_schema_t *schema, void *out,
                             cwist_bind_result_t *result);
bool cwist_app_req_bind_query(cwist_http_request *req, const cwist_bind_schema_t *schema, void *out,
                              cwist_bind_result_t *result);
void cwist_bind_write_error_response(cwist_http_response *res, const cwist_bind_result_t *result);
bool cwist_app_req_bind_json_or_400(cwist_http_request *req, cwist_http_response *res,
                                    const cwist_bind_schema_t *schema, void *out);
bool cwist_app_req_bind_query_or_400(cwist_http_request *req, cwist_http_response *res,
                                     const cwist_bind_schema_t *schema, void *out);
```
`cwist_bind_write_error_response()`는 `{"success":false,"errors":[{"field":"...","message":"..."}]}` 형식의 `400 Bad Request` 응답을 작성합니다. `_or_400` 헬퍼는 검증 실패 시 `400`, `schema`나 `out`이 `NULL`이면 `500`을 응답에 기록합니다.

## 템플릿 엔진

*헤더:* `<cwist/core/template/template.h>`

HTML 자동 이스케이프 변수(`{{ key }}`, `| safe`로 해제), 필터 체인(`upper`, `escape`, `trim`, `length`, `default("...")`, `safe`), 조건문(`{% if %}`, `{% if not %}`, `{% else %}`, `{% endif %}`), 배열 반복문(`{% for item in array %}...{% endfor %}`), 파일 포함(`{% include "partial.html" %}`), 템플릿 상속(`{% extends "base.html" %}`, `{% block name %}...{% endblock %}`), 주석(`{# ... #}`)을 지원합니다.

### 진단 타입
```c
typedef enum {
    CWIST_TEMPLATE_ERROR_NONE = 0,
    CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT,
    CWIST_TEMPLATE_ERROR_UNCLOSED_TAG,
    CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK,
    CWIST_TEMPLATE_ERROR_DEPTH,
    CWIST_TEMPLATE_ERROR_IO,
    CWIST_TEMPLATE_ERROR_NO_MEMORY,
    CWIST_TEMPLATE_ERROR_FORBIDDEN
} cwist_template_error_code_t;

typedef struct {
    cwist_template_error_code_t code;
    size_t byte_offset;
    const char *tag_type;
    char file_path[4096];
} cwist_template_error_t;
```
`cwist_template_error_t`는 호출자가 소유하며 진단 렌더링 호출마다 모든 필드가 초기화됩니다(별도 초기화나 해제 불필요). `byte_offset`은 문제가 발생한 태그 구분자 위치(최상위 파일 I/O 오류는 `0`), `tag_type`은 `"variable"`, `"control"`, `"if"`, `"for"`, `"include"`, 또는 `NULL`입니다.

### 렌더링 함수
```c
cwist_sstring *cwist_template_render(const char *template_str, const cJSON *context);
cwist_sstring *cwist_template_render_file(const char *file_path, const cJSON *context);
cwist_sstring *cwist_template_render_ex(const char *template_str, const cJSON *context,
                                        cwist_template_error_t *error);
cwist_sstring *cwist_template_render_file_ex(const char *file_path, const cJSON *context,
                                             cwist_template_error_t *error);
cwist_sstring *cwist_template_render_rooted(const char *template_str, const cJSON *context,
                                            const char *include_root,
                                            cwist_template_error_t *error);
cwist_sstring *cwist_template_render_file_rooted(const char *file_path, const cJSON *context,
                                                 const char *include_root,
                                                 cwist_template_error_t *error);
```
모든 렌더링 함수는 새로 할당한 `cwist_sstring *`(호출자가 `cwist_sstring_destroy()`로 해제)를 반환하며 실패 시 `NULL`을 반환합니다. `_rooted` 변형은 모든 `{% include %}` 대상 경로를 정규화(심볼릭 링크 및 `..` 해석)하여 `include_root` 외부를 가리키면 `CWIST_TEMPLATE_ERROR_FORBIDDEN`으로 거부합니다.

## 엄격한 JSON 검증 (Zod)

*헤더:* `<cwist/core/utils/zod.h>`

`json_heal.h`와 `cwist_schema_t`, `cwist_schema_field_t`를 공유하며, 암묵적 타입 변환 없이 필수 필드 누락이나 타입 불일치를 엄격하게 거부합니다.

### 결과 타입 및 함수
```c
#define CWIST_ZOD_MAX_ERRORS 32
#define CWIST_ZOD_FIELD_MAX 64
#define CWIST_ZOD_MSG_MAX 256

typedef struct cwist_zod_error {
    char field[CWIST_ZOD_FIELD_MAX];
    char message[CWIST_ZOD_MSG_MAX];
} cwist_zod_error_t;

typedef struct cwist_zod_result {
    bool valid;
    cwist_zod_error_t errors[CWIST_ZOD_MAX_ERRORS];
    int error_count;
} cwist_zod_result_t;

cwist_zod_result_t cwist_zod_validate(const cJSON *json, const cwist_schema_t *schema);
cwist_zod_result_t cwist_zod_parse(const char *raw, const cwist_schema_t *schema, cJSON **out);
void cwist_zod_print_errors(const cwist_zod_result_t *r);
```
`cwist_zod_parse()`는 성공 시 호출자 소유의 `cJSON *` 트리를 `*out`에 설정하며(`cJSON_Delete(*out)`로 해제), 파싱 또는 검증 실패 시 `*out`을 `NULL`로 설정합니다.

## 자가 복구 JSON 계층

*헤더:* `<cwist/core/utils/json_heal.h>`

3단계 복구 파이프라인을 제공합니다. L1 구문 복구(BOM, 한 줄 주석, 후행 쉼표, 괄호 균형 보정, 신뢰도 `0.9`), L2 스키마 별칭 정렬 및 타입 변환(원래 파싱 가능한 입력이면 신뢰도 `1.0`), 선택적 L3 사용자 콜백(`sllm_fn`, 신뢰도 `0.7`) 순으로 시도합니다.

### 스키마, 설정 및 결과 타입
```c
typedef enum {
    CWIST_FIELD_STRING = 0,
    CWIST_FIELD_INT,
    CWIST_FIELD_FLOAT,
    CWIST_FIELD_BOOL,
    CWIST_FIELD_OBJECT,
    CWIST_FIELD_ARRAY,
} cwist_field_type_t;

#define CWIST_SCHEMA_MAX_ALIASES 8
#define CWIST_HEAL_LOG_MAX 512

typedef struct cwist_schema_field {
    const char *name;
    const char *aliases[CWIST_SCHEMA_MAX_ALIASES];
    cwist_field_type_t type;
    bool required;
} cwist_schema_field_t;

typedef struct cwist_schema {
    const cwist_schema_field_t *fields;
    int field_count;
} cwist_schema_t;

typedef char *(*cwist_sllm_heal_fn)(const char *broken_json, const cwist_schema_t *schema,
                                    void *userdata);

typedef struct cwist_heal_config {
    double threshold;
    const cwist_schema_t *schema;
    cwist_sllm_heal_fn sllm_fn;
    void *sllm_userdata;
} cwist_heal_config_t;

typedef struct cwist_heal_result {
    char *json;
    bool healed;
    int level;
    double confidence;
    char log[CWIST_HEAL_LOG_MAX];
} cwist_heal_result_t;
```
`cwist_sllm_heal_fn`은 표준 `malloc`으로 할당된 문자열을 반환해야 합니다(`free()`로 해제). 기본 `threshold`가 `0.8`이므로 L3 결과(`confidence = 0.7`)를 채택하려면 `threshold <= 0.7`로 지정해야 합니다.

### 복구 함수
```c
cwist_heal_result_t cwist_json_heal(const char *input, const cwist_heal_config_t *cfg);
int cwist_json_schema_align(cJSON *obj, const cwist_schema_t *schema, char *log, size_t log_sz);
void cwist_heal_result_free(cwist_heal_result_t *r);
```
`cwist_json_schema_align()`은 `obj`를 제자리에서 수정하고 변경된 필드 수 또는 오류 시 `-1`을 반환합니다. `cwist_heal_result_t`는 항상 `cwist_heal_result_free()`로 해제하세요.

## 멀티파트 폼 데이터 파서

*헤더:* `<cwist/net/http/multipart.h>`

### 타입 및 함수
```c
typedef struct cwist_multipart_field {
    char *name;
    char *filename;
    char *content_type;
    char *data;
    size_t data_len;
    struct cwist_multipart_field *next;
} cwist_multipart_field;

typedef struct cwist_multipart_result {
    cwist_multipart_field *fields;
} cwist_multipart_result;

cwist_multipart_result *cwist_multipart_parse(const char *body, size_t body_len,
                                              const char *boundary);
void cwist_multipart_result_destroy(cwist_multipart_result *result);
char *cwist_multipart_extract_boundary(const char *content_type);
```
`cwist_multipart_parse()`는 프리앰블과 구분선 끝 공백을 무시하며(RFC 2046 5.1.1절) 바이너리 데이터를 보존한 채 각 파트의 `data` 뒤에 `data_len` 바이트 이후 NUL 종단을 보장합니다. `cwist_multipart_extract_boundary()`는 `Content-Type` 헤더에서 호출자가 해제해야 하는 바운더리 문자열을 추출하며 없으면 `NULL`을 반환합니다.

## 예제

```c
#include <cwist/core/validation/bind.h>
#include <cwist/core/template/template.h>
#include <stdio.h>

typedef struct {
    char email[128];
    int age;
} signup_t;

CWIST_BIND_RULES(email_rules, CWIST_RULE_REQUIRED(), CWIST_RULE_EMAIL());
CWIST_BIND_RULES(age_rules, CWIST_RULE_MIN_VAL(18), CWIST_RULE_MAX_VAL(120));

static const cwist_bind_field_t signup_fields[] = {
    CWIST_BIND_FIELD(signup_t, email, "email", email_rules),
    CWIST_BIND_FIELD(signup_t, age,   "age",   age_rules),
};

void handle_signup(cwist_http_request *req, cwist_http_response *res) {
    cwist_bind_schema_t schema = CWIST_BIND_SCHEMA(signup_t, signup_fields);
    signup_t input = {0};
    if (!cwist_app_req_bind_json_or_400(req, res, &schema, &input)) {
        return;
    }
    cJSON *ctx = cJSON_CreateObject();
    cJSON_AddStringToObject(ctx, "email", input.email);
    cwist_sstring *html = cwist_template_render("<p>Welcome, {{ email }}</p>", ctx);
    cJSON_Delete(ctx);
    if (html) {
        cwist_sstring_assign(res->body, html->data);
        cwist_sstring_destroy(html);
    }
}
```
