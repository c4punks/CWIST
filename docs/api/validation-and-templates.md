# Validation, Templates, JSON Recovery, and Multipart API

*Headers:* `<cwist/core/validation/bind.h>`, `<cwist/core/template/template.h>`, `<cwist/core/utils/zod.h>`, `<cwist/core/utils/json_heal.h>`, `<cwist/net/http/multipart.h>`

Declarative C struct request binding, HTML auto-escaping template engine, strict Zod-style JSON schema validation, three-tier JSON recovery, and RFC 7578 `multipart/form-data` parsing.

## Declarative Request Binding

*Header:* `<cwist/core/validation/bind.h>`

Maps JSON bodies, URL-encoded forms, and URL query strings directly into user-defined C structs while evaluating field-level validation rules.

### Rule and Field Types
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
Only `CWIST_BIND_RULE_REQUIRED` checks presence. When a key is absent or JSON `null`, all other rules are skipped and the destination member is zeroed. Rule arrays end with a `type == -1` sentinel (up to 31 rules before the sentinel); `CWIST_BIND_RULES()` appends this sentinel automatically.

### Error Result Types and Macros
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
Helper macros: `CWIST_BIND_TYPEOF(x)`, `CWIST_BIND_OFFSET(st, m)`, `CWIST_BIND_SIZEOF(st, m)`, `CWIST_BIND_RULES(name, ...)`, `CWIST_BIND_FIELD(StructType, MemberName, JsonKey, RulesArray)`, `CWIST_BIND_SCHEMA(StructType, FieldArray)`, and rule constructors `CWIST_RULE_REQUIRED()`, `CWIST_RULE_MIN_LEN(n)`, `CWIST_RULE_MAX_LEN(n)`, `CWIST_RULE_MIN_VAL(v)`, `CWIST_RULE_MAX_VAL(v)`, `CWIST_RULE_REGEX(pat)`, `CWIST_RULE_EMAIL()`, and `CWIST_RULE_CUSTOM(fn_ptr, ctx_ptr)`.

### Binding Functions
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
`cwist_bind_write_error_response()` formats `400 Bad Request` with `{"success":false,"errors":[{"field":"...","message":"..."}]}`. The `_or_400` helpers write `400` on validation failure or `500` if `schema` or `out` is `NULL`.

## Template Engine

*Header:* `<cwist/core/template/template.h>`

Supports HTML auto-escaped variables (`{{ key }}`, opt out with `| safe`), filter chains (`upper`, `escape`, `trim`, `length`, `default("...")`, `safe`), conditionals (`{% if %}`, `{% if not %}`, `{% else %}`, `{% endif %}`), array loops (`{% for item in array %}...{% endfor %}`), includes (`{% include "partial.html" %}`), template inheritance (`{% extends "base.html" %}`, `{% block name %}...{% endblock %}`), and comments (`{# ... #}`).

### Diagnostics Types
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
`cwist_template_error_t` is caller-owned and reset on every diagnostic render call (no init or cleanup needed). `byte_offset` points to the offending tag delimiter (or `0` for top-level file I/O errors), and `tag_type` is `"variable"`, `"control"`, `"if"`, `"for"`, `"include"`, or `NULL`.

### Render Functions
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
Every render function returns a newly allocated `cwist_sstring *` (caller frees with `cwist_sstring_destroy()`) or `NULL` on failure. The `_rooted` variants canonicalize every `{% include %}` target (resolving symlinks and `..`) and fail with `CWIST_TEMPLATE_ERROR_FORBIDDEN` if the target escapes `include_root`.

## Strict JSON Validation (Zod)

*Header:* `<cwist/core/utils/zod.h>`

Shares `cwist_schema_t` and `cwist_schema_field_t` with `json_heal.h` and strictly rejects payloads that miss required fields or have mismatched JSON types without coercion.

### Result Types and Functions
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
`cwist_zod_parse()` sets `*out` to a caller-owned `cJSON *` tree on success (`cJSON_Delete(*out)`), or `NULL` on parse or validation failure.

## Self-Healing JSON Recovery

*Header:* `<cwist/core/utils/json_heal.h>`

Three-tier pipeline: L1 syntax repair (BOM, line comments, trailing commas, bracket balancing; confidence `0.9`), L2 schema alias alignment and type coercion (confidence `1.0` when input already parses), and optional L3 user callback (`sllm_fn`; confidence `0.7`).

### Schema, Configuration, and Result Types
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
`cwist_sllm_heal_fn` must return a standard `malloc`-allocated string (released via `free()`). Because default `threshold` is `0.8`, L3 results (`confidence = 0.7`) are only accepted when `threshold <= 0.7`.

### Recovery Functions
```c
cwist_heal_result_t cwist_json_heal(const char *input, const cwist_heal_config_t *cfg);
int cwist_json_schema_align(cJSON *obj, const cwist_schema_t *schema, char *log, size_t log_sz);
void cwist_heal_result_free(cwist_heal_result_t *r);
```
`cwist_json_schema_align()` mutates `obj` in place and returns the count of modified fields or `-1` on error. Always release `cwist_heal_result_t` with `cwist_heal_result_free()`.

## Multipart Form-Data Parser

*Header:* `<cwist/net/http/multipart.h>`

### Types and Functions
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
`cwist_multipart_parse()` ignores preambles and trailing whitespace on delimiter lines (RFC 2046 section 5.1.1) and NUL-terminates each part's `data` after `data_len` bytes while preserving embedded binary bytes. `cwist_multipart_extract_boundary()` returns a caller-freed boundary string from a `Content-Type` header value, or `NULL` if absent.

## Example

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
