/**
 * @file test_bind.c
 * @brief Unit tests for declarative schema validation and binding.
 */

#include <cwist/core/validation/bind.h>
#include <cwist/core/utils/zod.h>
#include <cwist/net/http/http.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/core/mem/alloc.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>

#ifdef CWIST_TEST_WRAP
static int fail_alloc;
void *__real_cwist_alloc(size_t size);
void *__wrap_cwist_alloc(size_t size) {
    if (fail_alloc > 0) {
        fail_alloc--;
        return NULL;
    }
    return __real_cwist_alloc(size);
}
#endif

typedef struct {
    char email[128];
    int age;
    char name[64];
    double score;
} user_t;

CWIST_BIND_RULES(email_rules, CWIST_RULE_REQUIRED(), CWIST_RULE_EMAIL());
CWIST_BIND_RULES(age_rules, CWIST_RULE_MIN_VAL(18), CWIST_RULE_MAX_VAL(120));
CWIST_BIND_RULES(name_rules, CWIST_RULE_REQUIRED(), CWIST_RULE_MIN_LEN(2), CWIST_RULE_MAX_LEN(50));
CWIST_BIND_RULES(score_rules, CWIST_RULE_MIN_VAL(0.0), CWIST_RULE_MAX_VAL(100.0));

static const cwist_bind_field_t user_fields[] = {
    CWIST_BIND_FIELD(user_t, email, "email", email_rules),
    CWIST_BIND_FIELD(user_t, age, "age", age_rules),
    CWIST_BIND_FIELD(user_t, name, "name", name_rules),
    CWIST_BIND_FIELD(user_t, score, "score", score_rules),
};

static const cwist_bind_schema_t user_schema = CWIST_BIND_SCHEMA(user_t, user_fields);

void test_bind_success(void) {
    printf("test_bind_success...\n");
    const char *json =
        "{\"email\":\"alice@example.com\",\"age\":30,\"name\":\"Alice\",\"score\":95.5}";
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, (char *)json);

    user_t out;
    memset(&out, 0, sizeof(out));
    cwist_bind_result_t result;

    bool ok = cwist_app_req_bind_json(req, &user_schema, &out, &result);
    assert(ok == true);
    assert(strcmp(out.email, "alice@example.com") == 0);
    assert(out.age == 30);
    assert(strcmp(out.name, "Alice") == 0);
    assert(out.score > 95.0 && out.score < 96.0);

    cwist_http_request_destroy(req);
    printf("  OK\n");
}

void test_bind_missing_required(void) {
    printf("test_bind_missing_required...\n");
    const char *json = "{\"age\":30,\"name\":\"Alice\",\"score\":95.5}";
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, (char *)json);

    user_t out;
    memset(&out, 0, sizeof(out));
    cwist_bind_result_t result;

    bool ok = cwist_app_req_bind_json(req, &user_schema, &out, &result);
    assert(ok == false);
    assert(result.error_count > 0);
    assert(strcmp(result.errors[0].key, "email") == 0);

    cwist_http_request_destroy(req);
    printf("  OK\n");
}

void test_bind_invalid_email(void) {
    printf("test_bind_invalid_email...\n");
    static const char *invalid[] = {
        "not-an-email", "a b@c.d", "x@@y.z",   "a@b..c",
        "a@-b.c",       ".a@b.c",  "a..b@c.d", "a@b.c\\r\\nBcc: victim@example.com",
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        char json[512];
        snprintf(json, sizeof(json),
                 "{\"email\":\"%s\",\"age\":30,\"name\":\"Alice\",\"score\":95.5}", invalid[i]);
        cwist_http_request *req = cwist_http_request_create();
        cwist_sstring_assign(req->body, json);
        user_t out = {0};
        cwist_bind_result_t result;
        bool ok = cwist_app_req_bind_json(req, &user_schema, &out, &result);
        assert(ok == false);
        assert(result.error_count > 0);
        cwist_http_request_destroy(req);
    }
    printf("  OK\n");
}

void test_bind_age_out_of_range(void) {
    printf("test_bind_age_out_of_range...\n");
    const char *json = "{\"email\":\"bob@example.com\",\"age\":5,\"name\":\"Bob\",\"score\":50}";
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, (char *)json);

    user_t out;
    memset(&out, 0, sizeof(out));
    cwist_bind_result_t result;

    bool ok = cwist_app_req_bind_json(req, &user_schema, &out, &result);
    assert(ok == false);
    assert(result.error_count > 0);

    cwist_http_request_destroy(req);
    printf("  OK\n");
}

void test_bind_auto_400_response(void) {
    printf("test_bind_auto_400_response...\n");
    const char *json = "{\"age\":5,\"name\":\"B\",\"score\":50}";
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    cwist_sstring_assign(req->body, (char *)json);

    user_t out;
    memset(&out, 0, sizeof(out));

    bool ok = cwist_app_req_bind_json_or_400(req, res, &user_schema, &out);
    assert(ok == false);
    assert(res->status_code == CWIST_HTTP_BAD_REQUEST);
    assert(strstr(res->body->data, "success") != NULL);
    assert(strstr(res->body->data, "errors") != NULL);

    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
    printf("  OK\n");
}

void test_bind_form_data(void) {
    printf("test_bind_form_data...\n");
    const char *form = "em%61il=carol%40example.com&age=25&name=Carol+Smith&score=88";
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, (char *)form);

    user_t out;
    memset(&out, 0, sizeof(out));
    cwist_bind_result_t result;

    bool ok = cwist_app_req_bind_form(req, &user_schema, &out, &result);
    assert(ok == true);
    assert(strcmp(out.email, "carol@example.com") == 0);
    assert(out.age == 25);
    assert(strcmp(out.name, "Carol Smith") == 0);

    cwist_http_request_destroy(req);
    printf("  OK\n");
}

void test_bind_regex(void) {
    printf("test_bind_regex...\n");
    typedef struct {
        char code[16];
    } code_t;
    CWIST_BIND_RULES(code_rules, CWIST_RULE_REQUIRED(), CWIST_RULE_REGEX("[A-Z]{3}[0-9]{4}"));
    static const cwist_bind_field_t code_fields[] = {
        CWIST_BIND_FIELD(code_t, code, "code", code_rules),
    };
    static const cwist_bind_schema_t code_schema = CWIST_BIND_SCHEMA(code_t, code_fields);

    const char *json_ok = "{\"code\":\"ABC1234\"}";
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, (char *)json_ok);
    code_t out;
    memset(&out, 0, sizeof(out));
    cwist_bind_result_t result;
    bool ok = cwist_app_req_bind_json(req, &code_schema, &out, &result);
    assert(ok == true);
    cwist_http_request_destroy(req);

    const char *json_bad = "{\"code\":\"xABC1234\"}";
    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, (char *)json_bad);
    memset(&out, 0, sizeof(out));
    ok = cwist_app_req_bind_json(req, &code_schema, &out, &result);
    assert(ok == false);
    cwist_http_request_destroy(req);
    printf("  OK\n");
}

void test_bind_utf8_length(void) {
    printf("test_bind_utf8_length...\n");
    typedef struct {
        char name[64];
    } name_t;
    CWIST_BIND_RULES(utf8_rules, CWIST_RULE_MIN_LEN(2), CWIST_RULE_MAX_LEN(4));
    static const cwist_bind_field_t fields[] = {
        CWIST_BIND_FIELD(name_t, name, "name", utf8_rules),
    };
    static const cwist_bind_schema_t schema = CWIST_BIND_SCHEMA(name_t, fields);
    static const struct {
        const char *json;
        bool expected;
    } cases[] = {
        {"{\"name\":\"\uAC00\uB098\uB2E4\uB77C\"}", true},
        {"{\"name\":\"\uAC00\uB098\uB2E4\uB77C\uB9C8\"}", false},
        {"{\"name\":\"\uAC00\"}", false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        cwist_http_request *req = cwist_http_request_create();
        cwist_sstring_assign(req->body, (char *)cases[i].json);
        name_t out = {0};
        cwist_bind_result_t result;
        bool ok = cwist_app_req_bind_json(req, &schema, &out, &result);
        assert(ok == cases[i].expected);
        cwist_http_request_destroy(req);
    }
    printf("  OK\n");
}

void test_bind_null_guards_and_numeric_validation(void) {
    printf("test_bind_null_guards_and_numeric_validation...\n");
    /* 1. Non-numeric value for numeric rule */
    const char *json_nan =
        "{\"email\":\"test@example.com\",\"age\":\"notanumber\",\"name\":\"Test\",\"score\":50.0}";
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, (char *)json_nan);
    user_t out;
    memset(&out, 0, sizeof(out));
    cwist_bind_result_t result;
    bool ok = cwist_app_req_bind_json(req, &user_schema, &out, &result);
    assert(ok == false);
    assert(result.error_count > 0);
    cwist_http_request_destroy(req);

    /* 2. NULL pattern regex rule safety */
    typedef struct {
        char val[16];
    } null_re_t;
    CWIST_BIND_RULES(null_re_rules, CWIST_RULE_REGEX(NULL));
    static const cwist_bind_field_t null_re_fields[] = {
        CWIST_BIND_FIELD(null_re_t, val, "val", null_re_rules),
    };
    static const cwist_bind_schema_t null_re_schema = CWIST_BIND_SCHEMA(null_re_t, null_re_fields);
    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "{\"val\":\"abc\"}");
    null_re_t out_re;
    memset(&out_re, 0, sizeof(out_re));
    ok = cwist_app_req_bind_json(req, &null_re_schema, &out_re, &result);
    assert(ok == false);
    cwist_http_request_destroy(req);

    /* 3. NULL custom callback rule safety */
    typedef struct {
        char val[16];
    } null_custom_t;
    CWIST_BIND_RULES(null_custom_rules, CWIST_RULE_CUSTOM(NULL, NULL));
    static const cwist_bind_field_t null_custom_fields[] = {
        CWIST_BIND_FIELD(null_custom_t, val, "val", null_custom_rules),
    };
    static const cwist_bind_schema_t null_custom_schema =
        CWIST_BIND_SCHEMA(null_custom_t, null_custom_fields);
    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "{\"val\":\"abc\"}");
    null_custom_t out_custom;
    memset(&out_custom, 0, sizeof(out_custom));
    ok = cwist_app_req_bind_json(req, &null_custom_schema, &out_custom, &result);
    assert(ok == false);
    cwist_http_request_destroy(req);

    printf("  OK\n");
}

typedef struct {
    unsigned char tiny;
    double score;
} numeric_target_t;

static void test_bind_rejects_invalid_numbers_and_shapes(void) {
    CWIST_BIND_RULES(score_rules, CWIST_RULE_MIN_VAL(0), CWIST_RULE_MAX_VAL(100));
    const cwist_bind_field_t fields[] = {
        {.json_key = "tiny",
         .target_type = CWIST_BIND_UINT,
         .target_offset = offsetof(numeric_target_t, tiny),
         .target_size = sizeof(unsigned char)},
        {.json_key = "score",
         .target_type = CWIST_BIND_DOUBLE,
         .target_offset = offsetof(numeric_target_t, score),
         .target_size = sizeof(double),
         .rules = score_rules},
    };
    const cwist_bind_schema_t schema = {fields, 2, sizeof(numeric_target_t)};
    const char *invalid[] = {
        "{\"tiny\":256,\"score\":50}",
        "{\"tiny\":-1,\"score\":50}",
        "{\"tiny\":1,\"score\":\"nan\"}",
        "{\"tiny\":1,\"score\":1e300}",
        "[1,2,3]",
        "{\"tiny\":1,\"score\":50} trailing",
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        cwist_http_request *req = cwist_http_request_create();
        cwist_sstring_assign(req->body, invalid[i]);
        numeric_target_t out = {0};
        cwist_bind_result_t result;
        assert(!cwist_app_req_bind_json(req, &schema, &out, &result));
        assert(result.error_count > 0);
        cwist_http_request_destroy(req);
    }

    cwist_http_request *req = cwist_http_request_create();
    char long_form[8192];
    memset(long_form, 'x', sizeof(long_form));
    memcpy(long_form, "score=", 6);
    memcpy(long_form + 4090, "&tiny=1", 8);
    cwist_sstring_assign_len(req->body, long_form, sizeof(long_form));
    numeric_target_t out = {0};
    cwist_bind_result_t result;
    assert(!cwist_app_req_bind_form(req, &schema, &out, &result));
    cwist_http_request_destroy(req);

    const cwist_bind_rule_t unsentinel[] = {CWIST_RULE_REQUIRED()};
    const cwist_bind_field_t sentinel_fields[] = {
        {.json_key = "tiny",
         .target_type = CWIST_BIND_UINT,
         .target_offset = offsetof(numeric_target_t, tiny),
         .target_size = sizeof(unsigned char),
         .rules = unsentinel,
         .rule_count = 1},
    };
    const cwist_bind_schema_t sentinel_schema = {sentinel_fields, 1, sizeof(numeric_target_t)};
    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "{\"tiny\":1}");
    assert(!cwist_app_req_bind_json(req, &sentinel_schema, &out, &result));
    cwist_http_request_destroy(req);
}

static void test_bind_schema_and_bare_form_keys(void) {
    typedef struct {
        char flag[8];
    } flag_t;
    const cwist_bind_field_t null_rules_fields[] = {
        {.json_key = "flag",
         .target_type = CWIST_BIND_STRING,
         .target_offset = offsetof(flag_t, flag),
         .target_size = sizeof(((flag_t *)0)->flag),
         .rules = NULL,
         .rule_count = 1},
    };
    const cwist_bind_schema_t null_rules_schema = {null_rules_fields, 1, sizeof(flag_t)};
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "{\"flag\":\"x\"}");
    flag_t out = {0};
    cwist_bind_result_t result;
    assert(!cwist_app_req_bind_json(req, &null_rules_schema, &out, &result));
    cwist_http_request_destroy(req);

    const cwist_bind_field_t fields[] = {
        {.json_key = "flag",
         .target_type = CWIST_BIND_STRING,
         .target_offset = offsetof(flag_t, flag),
         .target_size = sizeof(((flag_t *)0)->flag)},
    };
    const cwist_bind_schema_t schema = {fields, 1, sizeof(flag_t)};
    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "flag&unused=1");
    assert(cwist_app_req_bind_form(req, &schema, &out, &result));
    assert(strcmp(out.flag, "") == 0);
    cwist_http_request_destroy(req);
}

static void test_bind_form_insertion_oom(void) {
    typedef struct {
        char value[16];
    } form_t;
    const cwist_bind_field_t fields[] = {
        {.json_key = "value",
         .target_type = CWIST_BIND_STRING,
         .target_offset = offsetof(form_t, value),
         .target_size = sizeof(((form_t *)0)->value)},
    };
    const cwist_bind_schema_t schema = {fields, 1, sizeof(form_t)};
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "value=ok");
    form_t out = {0};
    cwist_bind_result_t result;
#ifdef CWIST_TEST_WRAP
    fail_alloc = 4;
    assert(!cwist_app_req_bind_form(req, &schema, &out, &result));
    fail_alloc = 0;
#endif
    cwist_http_request_destroy(req);

    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "value=first&value=second");
    memset(&out, 0, sizeof(out));
    assert(cwist_app_req_bind_form(req, &schema, &out, &result));
    assert(strcmp(out.value, "first") == 0);
    cwist_http_request_destroy(req);
}

static void test_bind_form_decoding_limits(void) {
    typedef struct {
        char value[8192];
    } long_form_t;
    const cwist_bind_field_t fields[] = {
        {.json_key = "value",
         .target_type = CWIST_BIND_STRING,
         .target_offset = offsetof(long_form_t, value),
         .target_size = sizeof(((long_form_t *)0)->value)},
    };
    const cwist_bind_schema_t schema = {fields, 1, sizeof(long_form_t)};
    char form[5010];
    memcpy(form, "value=", 6);
    memset(form + 6, 'x', 5000);
    form[5006] = '\0';
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, form);
    long_form_t out = {0};
    cwist_bind_result_t result;
    assert(cwist_app_req_bind_form(req, &schema, &out, &result));
    assert(strlen(out.value) == 5000);
    cwist_http_request_destroy(req);

    const char *invalid[] = {"value=%", "value=%0", "value=%GG", "value=%00"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        req = cwist_http_request_create();
        cwist_sstring_assign(req->body, invalid[i]);
        assert(!cwist_app_req_bind_form(req, &schema, &out, &result));
        assert(result.error_count > 0);
        cwist_http_request_destroy(req);
    }
}

static void test_bind_defensive_bounds(void) {
    printf("test_bind_defensive_bounds...\n");
    typedef struct {
        int x;
    } small_t;

    /* 1. NULL key field */
    cwist_bind_field_t bad_fields[] = {
        {.json_key = NULL,
         .target_type = CWIST_BIND_INT,
         .target_offset = 0,
         .target_size = sizeof(int)},
    };
    cwist_bind_schema_t bad_schema = {bad_fields, 1, sizeof(small_t)};
    small_t out = {0};
    cwist_bind_result_t result;
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "{\"x\":1}");

    bool ok = cwist_app_req_bind_json(req, &bad_schema, &out, &result);
    assert(!ok);
    assert(!result.ok);

    /* 2. OOB offset */
    cwist_bind_field_t oob_fields[] = {
        {.json_key = "x",
         .target_type = CWIST_BIND_INT,
         .target_offset = 100,
         .target_size = sizeof(int)},
    };
    cwist_bind_schema_t oob_schema = {oob_fields, 1, sizeof(small_t)};
    ok = cwist_app_req_bind_json(req, &oob_schema, &out, &result);
    assert(!ok);
    assert(!result.ok);

    cwist_http_request_destroy(req);
    printf("  OK\n");
}

static void test_bind_query(void) {
    printf("test_bind_query...\n");
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->query, "email=alice%40example.com&age=30&name=Alice&score=95.5");

    user_t out = {0};
    cwist_bind_result_t result;
    bool ok = cwist_app_req_bind_query(req, &user_schema, &out, &result);
    assert(ok);
    assert(strcmp(out.email, "alice@example.com") == 0);
    assert(out.age == 30);
    assert(strcmp(out.name, "Alice") == 0);
    assert(out.score > 95.0 && out.score < 96.0);

    /* Test query_or_400 */
    cwist_http_response *res = cwist_http_response_create();
    cwist_sstring_assign(req->query, "email=invalid-email&age=5");
    ok = cwist_app_req_bind_query_or_400(req, res, &user_schema, &out);
    assert(!ok);
    assert(res->status_code == CWIST_HTTP_BAD_REQUEST);
    assert(strstr(res->body->data, "\"success\":false") != NULL);

    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    printf("  OK\n");
}

static void test_bind_nul_and_precision(void) {
    const char *nul_json =
        "{\"email\":\"alice@example.com\",\"age\":30,\"name\":\"Al\\u0000ice\",\"score\":95.5}";
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, (char *)nul_json);
    user_t out = {0};
    cwist_bind_result_t result;
    assert(!cwist_app_req_bind_json(req, &user_schema, &out, &result));
    cwist_http_request_destroy(req);

    const char *literal_json =
        "{\"email\":\"alice@example.com\",\"age\":30,\"name\":\"Al\\\\u0000\",\"score\":95.5}";
    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, (char *)literal_json);
    assert(cwist_app_req_bind_json(req, &user_schema, &out, &result));
    cwist_http_request_destroy(req);

    const char *rounded_json =
        "{\"email\":\"alice@example.com\",\"age\":9007199254740992,\"name\":\"Alice\",\"score\":95.5}";
    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, (char *)rounded_json);
    assert(!cwist_app_req_bind_json(req, &user_schema, &out, &result));
    cwist_http_request_destroy(req);
}

/* 8-bit and 16-bit integer members bind as integers, with a range check. */
static void test_bind_small_integers(void) {
    typedef struct {
        uint16_t port;
        uint8_t level;
        int16_t delta;
        int8_t tiny;
    } small_t;
    CWIST_BIND_RULES(small_rules, CWIST_RULE_REQUIRED());
    static const cwist_bind_field_t small_fields[] = {
        CWIST_BIND_FIELD(small_t, port, "port", small_rules),
        CWIST_BIND_FIELD(small_t, level, "level", small_rules),
        CWIST_BIND_FIELD(small_t, delta, "delta", small_rules),
        CWIST_BIND_FIELD(small_t, tiny, "tiny", small_rules),
    };
    static const cwist_bind_schema_t small_schema = CWIST_BIND_SCHEMA(small_t, small_fields);
    assert(small_fields[0].target_type == CWIST_BIND_UINT);
    assert(small_fields[1].target_type == CWIST_BIND_UINT);
    assert(small_fields[2].target_type == CWIST_BIND_INT);
    assert(small_fields[3].target_type == CWIST_BIND_INT);

    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "{\"port\":8080,\"level\":7,\"delta\":-300,\"tiny\":-5}");
    small_t out;
    memset(&out, 0, sizeof(out));
    cwist_bind_result_t result;
    assert(cwist_app_req_bind_json(req, &small_schema, &out, &result));
    assert(out.port == 8080 && out.level == 7 && out.delta == -300 && out.tiny == -5);
    cwist_http_request_destroy(req);

    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "{\"port\":70000,\"level\":7,\"delta\":0,\"tiny\":0}");
    assert(!cwist_app_req_bind_json(req, &small_schema, &out, &result));
    cwist_http_request_destroy(req);
}

static bool opt_starts_with_a(const char *value, size_t len, void *ctx) {
    (void)ctx;
    return len > 0 && value[0] == 'a';
}

/* Only REQUIRED tests presence. A field that is absent (or JSON null) and
 * not required passes its other rules and is written as zero; the rules
 * still apply once a value is sent. */
static void test_bind_absent_optional_fields(void) {
    typedef struct {
        char code[16];
        char tag[16];
        char nick[16];
        char mail[64];
        int low;
        int high;
        char must[16];
    } opt_t;
    CWIST_BIND_RULES(code_rules, CWIST_RULE_REGEX("[0-9]+"));
    CWIST_BIND_RULES(tag_rules, CWIST_RULE_CUSTOM(opt_starts_with_a, NULL));
    CWIST_BIND_RULES(nick_rules, CWIST_RULE_MIN_LEN(3), CWIST_RULE_MAX_LEN(8));
    CWIST_BIND_RULES(mail_rules, CWIST_RULE_EMAIL());
    CWIST_BIND_RULES(low_rules, CWIST_RULE_MIN_VAL(5));
    CWIST_BIND_RULES(high_rules, CWIST_RULE_MAX_VAL(-5));
    CWIST_BIND_RULES(must_rules, CWIST_RULE_REQUIRED(), CWIST_RULE_MIN_LEN(2));
    const cwist_bind_field_t fields[] = {
        CWIST_BIND_FIELD(opt_t, code, "code", code_rules),
        CWIST_BIND_FIELD(opt_t, tag, "tag", tag_rules),
        CWIST_BIND_FIELD(opt_t, nick, "nick", nick_rules),
        CWIST_BIND_FIELD(opt_t, mail, "mail", mail_rules),
        CWIST_BIND_FIELD(opt_t, low, "low", low_rules),
        CWIST_BIND_FIELD(opt_t, high, "high", high_rules),
        CWIST_BIND_FIELD(opt_t, must, "must", must_rules),
    };
    const cwist_bind_schema_t schema = CWIST_BIND_SCHEMA(opt_t, fields);
    cwist_bind_result_t result;
    opt_t out;

    /* Absent in JSON, JSON null, absent in a form, absent in a query. */
    const char *json_bodies[] = {
        "{\"must\":\"ok\"}",
        "{\"must\":\"ok\",\"code\":null,\"tag\":null,\"nick\":null,\"mail\":null,"
        "\"low\":null,\"high\":null}",
    };
    for (size_t i = 0; i < sizeof(json_bodies) / sizeof(json_bodies[0]); i++) {
        cwist_http_request *req = cwist_http_request_create();
        cwist_sstring_assign(req->body, (char *)json_bodies[i]);
        memset(&out, 0x7f, sizeof(out));
        assert(cwist_app_req_bind_json(req, &schema, &out, &result));
        assert(result.ok && result.error_count == 0);
        assert(out.code[0] == '\0' && out.tag[0] == '\0' && out.nick[0] == '\0');
        assert(out.mail[0] == '\0' && out.low == 0 && out.high == 0);
        assert(strcmp(out.must, "ok") == 0);
        cwist_http_request_destroy(req);
    }
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "must=ok");
    assert(cwist_app_req_bind_form(req, &schema, &out, &result));
    cwist_http_request_destroy(req);
    req = cwist_http_request_create();
    cwist_sstring_assign(req->query, "must=ok");
    assert(cwist_app_req_bind_query(req, &schema, &out, &result));
    cwist_http_request_destroy(req);

    /* REQUIRED still rejects an absent field, with one error for it. */
    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "{}");
    assert(!cwist_app_req_bind_json(req, &schema, &out, &result));
    assert(result.error_count == 1 && strcmp(result.errors[0].key, "must") == 0);
    assert(strcmp(result.errors[0].message, "field is required") == 0);
    cwist_http_request_destroy(req);

    /* A value that is sent is checked: each optional field fails its rule. */
    req = cwist_http_request_create();
    cwist_sstring_assign(req->body,
                         "{\"must\":\"ok\",\"code\":\"x1\",\"tag\":\"b\",\"nick\":\"ab\","
                         "\"mail\":\"nope\",\"low\":4,\"high\":-4}");
    assert(!cwist_app_req_bind_json(req, &schema, &out, &result));
    assert(result.error_count == 6);
    cwist_http_request_destroy(req);

    /* An empty string is a value, not an absent field. */
    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "must=ok&nick=");
    assert(!cwist_app_req_bind_form(req, &schema, &out, &result));
    assert(result.error_count == 1 && strcmp(result.errors[0].key, "nick") == 0);
    cwist_http_request_destroy(req);
}

/* rule_count bounds the entries read and counts the sentinel: N + 1 for N
 * rules passes, N stops before the sentinel and fails. */
static void test_bind_rule_count_includes_sentinel(void) {
    typedef struct {
        char name[16];
    } rc_t;
    CWIST_BIND_RULES(rules, CWIST_RULE_REQUIRED(), CWIST_RULE_MIN_LEN(2));
    for (size_t count = 2; count <= 3; count++) {
        const cwist_bind_field_t fields[] = {
            {.json_key = "name",
             .target_type = CWIST_BIND_STRING,
             .target_offset = offsetof(rc_t, name),
             .target_size = sizeof(((rc_t *)0)->name),
             .rules = rules,
             .rule_count = count},
        };
        const cwist_bind_schema_t schema = {fields, 1, sizeof(rc_t)};
        cwist_http_request *req = cwist_http_request_create();
        cwist_sstring_assign(req->body, "{\"name\":\"ok\"}");
        rc_t out = {0};
        cwist_bind_result_t result;
        bool ok = cwist_app_req_bind_json(req, &schema, &out, &result);
        if (count == 3) {
            assert(ok && strcmp(out.name, "ok") == 0);
        } else {
            assert(!ok && result.error_count == 1);
            assert(strcmp(result.errors[0].message, "rule list is missing its sentinel") == 0);
        }
        cwist_http_request_destroy(req);
    }
}

/* #1666: missing schema or out must not build a response from an
 * uninitialized result. */
static void test_bind_or_400_missing_arguments(void) {
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->query, "age=30");
    cwist_sstring_assign(req->body, "{\"age\":30}");
    user_t out = {0};
    cwist_http_response *res = cwist_http_response_create();
    assert(!cwist_app_req_bind_query_or_400(req, res, NULL, &out));
    assert(res->status_code == CWIST_HTTP_INTERNAL_ERROR);
    cwist_http_response_destroy(res);
    res = cwist_http_response_create();
    assert(!cwist_app_req_bind_json_or_400(req, res, &user_schema, NULL));
    assert(res->status_code == CWIST_HTTP_INTERNAL_ERROR);
    cwist_http_response_destroy(res);

    cwist_bind_result_t result;
    memset(&result, 0x5a, sizeof(result));
    assert(!cwist_app_req_bind_query(req, NULL, &out, &result));
    assert(!result.ok && result.error_count == 1);
    cwist_http_request_destroy(req);
}

/* #1733: string truncation rejection, nested JSON NUL escape, raw NUL
 * payloads, and overflow-safe struct bounds check. */
static void test_bind_wave10_hardening(void) {
    typedef struct {
        char tag[8];
        cJSON *meta;
    } wave10_t;
    const cwist_bind_field_t fields[] = {
        {.json_key = "tag",
         .target_type = CWIST_BIND_STRING,
         .target_offset = offsetof(wave10_t, tag),
         .target_size = sizeof(((wave10_t *)0)->tag)},
        {.json_key = "meta",
         .target_type = CWIST_BIND_JSON_OBJECT,
         .target_offset = offsetof(wave10_t, meta),
         .target_size = sizeof(((wave10_t *)0)->meta)},
    };
    const cwist_bind_schema_t schema = {fields, 2, sizeof(wave10_t)};
    cwist_bind_result_t result;
    wave10_t out = {0};

    /* 1. String exceeding target buffer must fail instead of truncating. */
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "{\"tag\":\"12345678\"}");
    assert(!cwist_app_req_bind_json(req, &schema, &out, &result));
    assert(result.error_count > 0);
    cJSON_Delete(out.meta);
    out.meta = NULL;
    cwist_http_request_destroy(req);

    /* 2. Exact fit (7 chars + NUL) succeeds. */
    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "{\"tag\":\"1234567\"}");
    assert(cwist_app_req_bind_json(req, &schema, &out, &result));
    assert(strcmp(out.tag, "1234567") == 0);
    cJSON_Delete(out.meta);
    out.meta = NULL;
    cwist_http_request_destroy(req);

    /* 3. Nested JSON object from form field containing \u0000 must fail. */
    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "tag=ok&meta=%7B%22a%22%3A%22x%5Cu0000y%22%7D");
    assert(!cwist_app_req_bind_form(req, &schema, &out, &result));
    assert(out.meta == NULL);
    cwist_http_request_destroy(req);

    /* 4. Raw embedded NUL in JSON body, form body, and query string must fail. */
    static const char raw_json[] = "{\"tag\":\"ok\"}\0extra";
    req = cwist_http_request_create();
    cwist_sstring_assign_len(req->body, raw_json, sizeof(raw_json) - 1);
    assert(!cwist_app_req_bind_json(req, &schema, &out, &result));
    cwist_http_request_destroy(req);

    static const char raw_form[] = "tag=ok\0&extra=1";
    req = cwist_http_request_create();
    cwist_sstring_assign_len(req->body, raw_form, sizeof(raw_form) - 1);
    assert(!cwist_app_req_bind_form(req, &schema, &out, &result));
    cwist_http_request_destroy(req);

    req = cwist_http_request_create();
    cwist_sstring_assign_len(req->query, raw_form, sizeof(raw_form) - 1);
    assert(!cwist_app_req_bind_query(req, &schema, &out, &result));
    cwist_http_request_destroy(req);

    /* 5. Struct offset/size wraparound must fail cleanly. */
    const cwist_bind_field_t wrap_fields[] = {
        {.json_key = "tag",
         .target_type = CWIST_BIND_STRING,
         .target_offset = sizeof(wave10_t) - 1,
         .target_size = SIZE_MAX},
    };
    const cwist_bind_schema_t wrap_schema = {wrap_fields, 1, sizeof(wave10_t)};
    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "{\"tag\":\"ok\"}");
    assert(!cwist_app_req_bind_json(req, &wrap_schema, &out, &result));
    assert(result.error_count > 0);
    cwist_http_request_destroy(req);
    printf("  test_bind_wave10_hardening OK\n");
}

static void test_bind_zero_struct_size(void) {
    printf("test_bind_zero_struct_size...\n");
    const cwist_bind_field_t fields[] = {
        {.json_key = "x", .target_type = CWIST_BIND_INT, .target_offset = 0, .target_size = sizeof(int)},
    };
    const cwist_bind_schema_t zero_schema = {fields, 1, 0};
    int out = 0;
    cwist_bind_result_t result;
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "{\"x\":1}");
    assert(!cwist_app_req_bind_json(req, &zero_schema, &out, &result));
    assert(result.error_count > 0);
    assert(out == 0);
    cwist_http_request_destroy(req);
    printf("  test_bind_zero_struct_size OK\n");
}

static void test_bind_rejects_char_pointers(void) {
    printf("test_bind_rejects_char_pointers...\n");
    typedef struct {
        char *mutable_ptr;
        const char *const_ptr;
        char fixed_small[8];
        char fixed_buf[32];
    } ptr_struct_t;

    static const cwist_bind_field_t ptr_fields[] = {
        CWIST_BIND_FIELD(ptr_struct_t, mutable_ptr, "m", NULL),
        CWIST_BIND_FIELD(ptr_struct_t, const_ptr, "c", NULL),
        CWIST_BIND_FIELD(ptr_struct_t, fixed_small, "s", NULL),
        CWIST_BIND_FIELD(ptr_struct_t, fixed_buf, "b", NULL),
    };
    assert(ptr_fields[0].target_type != CWIST_BIND_STRING);
    assert(ptr_fields[1].target_type != CWIST_BIND_STRING);
    assert(ptr_fields[2].target_type == CWIST_BIND_STRING);
    assert(ptr_fields[3].target_type == CWIST_BIND_STRING);

    static const cwist_bind_schema_t bad_schema = CWIST_BIND_SCHEMA(ptr_struct_t, ptr_fields);
    char sentinel[] = "untouched";
    ptr_struct_t out = {
        .mutable_ptr = sentinel,
        .const_ptr = sentinel,
    };
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "{\"m\":\"boom\",\"c\":\"boom\",\"s\":\"ok\",\"b\":\"hello\"}");
    cwist_bind_result_t result;
    assert(!cwist_app_req_bind_json(req, &bad_schema, &out, &result));
    assert(result.error_count >= 2);
    assert(out.mutable_ptr == sentinel);
    assert(out.const_ptr == sentinel);
    cwist_http_request_destroy(req);
    printf("  OK\n");
}

static void test_bind_cjson_rollback_on_failure(void) {
    printf("test_bind_cjson_rollback_on_failure...\n");
    typedef struct {
        cJSON *meta;
        int age;
    } partial_t;
    CWIST_BIND_RULES(age_rules_min, CWIST_RULE_REQUIRED(), CWIST_RULE_MIN_VAL(18));
    static const cwist_bind_field_t fields[] = {
        CWIST_BIND_FIELD(partial_t, meta, "meta", NULL),
        CWIST_BIND_FIELD(partial_t, age, "age", age_rules_min),
    };
    static const cwist_bind_schema_t schema = CWIST_BIND_SCHEMA(partial_t, fields);

    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "{\"meta\":{\"k\":\"v\"},\"age\":10}");
    partial_t out = {0};
    cwist_bind_result_t result;
    assert(!cwist_app_req_bind_json(req, &schema, &out, &result));
    assert(out.meta == NULL);
    cwist_http_request_destroy(req);

    /* Succeeding call still populates meta cleanly. */
    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "{\"meta\":{\"k\":\"v\"},\"age\":25}");
    assert(cwist_app_req_bind_json(req, &schema, &out, &result));
    assert(out.meta != NULL && cJSON_IsObject(out.meta));
    assert(out.age == 25);
    cJSON_Delete(out.meta);
    cwist_http_request_destroy(req);
    printf("  OK\n");
}

static void test_bind_query_null_allowed_for_optional(void) {
    printf("test_bind_query_null_allowed_for_optional...\n");
    typedef struct {
        char search[32];
        int page;
    } opt_query_t;
    static const cwist_bind_field_t opt_fields[] = {
        CWIST_BIND_FIELD(opt_query_t, search, "search", NULL),
        CWIST_BIND_FIELD(opt_query_t, page, "page", NULL),
    };
    static const cwist_bind_schema_t opt_schema = CWIST_BIND_SCHEMA(opt_query_t, opt_fields);

    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_destroy(req->query);
    req->query = NULL;

    opt_query_t out;
    memset(&out, 0x55, sizeof(out));
    cwist_bind_result_t result;
    assert(cwist_app_req_bind_query(req, &opt_schema, &out, &result));
    assert(out.search[0] == '\0' && out.page == 0);

    /* Required query field still fails with "field is required", not "missing request body". */
    CWIST_BIND_RULES(req_search_rules, CWIST_RULE_REQUIRED());
    static const cwist_bind_field_t req_fields[] = {
        CWIST_BIND_FIELD(opt_query_t, search, "search", req_search_rules),
    };
    static const cwist_bind_schema_t req_schema = CWIST_BIND_SCHEMA(opt_query_t, req_fields);
    assert(!cwist_app_req_bind_query(req, &req_schema, &out, &result));
    assert(result.error_count == 1);
    assert(strcmp(result.errors[0].key, "search") == 0);
    assert(strcmp(result.errors[0].message, "field is required") == 0);

    cwist_http_request_destroy(req);
    printf("  OK\n");
}

static void test_bind_strict_json_types(void) {
    printf("test_bind_strict_json_types...\n");
    typedef struct {
        int age;
        char name[32];
        bool active;
        double score;
        cJSON *meta;
    } strict_t;
    static const cwist_bind_field_t fields[] = {
        CWIST_BIND_FIELD(strict_t, age, "age", NULL),
        CWIST_BIND_FIELD(strict_t, name, "name", NULL),
        CWIST_BIND_FIELD(strict_t, active, "active", NULL),
        CWIST_BIND_FIELD(strict_t, score, "score", NULL),
        CWIST_BIND_FIELD(strict_t, meta, "meta", NULL),
    };
    static const cwist_bind_schema_t schema = CWIST_BIND_SCHEMA(strict_t, fields);

    const char *wrong_types[] = {
        "{\"age\":\"25\"}",
        "{\"name\":123}",
        "{\"name\":true}",
        "{\"name\":{}}",
        "{\"active\":\"true\"}",
        "{\"active\":1}",
        "{\"score\":\"9.5\"}",
        "{\"meta\":123}",
    };
    for (size_t i = 0; i < sizeof(wrong_types) / sizeof(wrong_types[0]); i++) {
        cwist_http_request *req = cwist_http_request_create();
        cwist_sstring_assign(req->body, wrong_types[i]);
        strict_t out = {0};
        cwist_bind_result_t result;
        assert(!cwist_app_req_bind_json(req, &schema, &out, &result));
        assert(result.error_count > 0);
        assert(out.meta == NULL);
        cwist_http_request_destroy(req);
    }

    /* Valid strict JSON types pass. */
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(
        req->body, "{\"age\":25,\"name\":\"Ada\",\"active\":true,\"score\":9.5,\"meta\":{\"a\":1}}");
    strict_t out = {0};
    cwist_bind_result_t result;
    assert(cwist_app_req_bind_json(req, &schema, &out, &result));
    assert(out.age == 25 && strcmp(out.name, "Ada") == 0 && out.active == true &&
           out.score == 9.5 && out.meta != NULL);
    cJSON_Delete(out.meta);
    out.meta = NULL;
    cwist_http_request_destroy(req);

    /* Form mode still parses string representations. */
    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "age=25&name=Ada&active=true&score=9.5");
    assert(cwist_app_req_bind_form(req, &schema, &out, &result));
    assert(out.age == 25 && strcmp(out.name, "Ada") == 0 && out.active == true &&
           out.score == 9.5);
    cwist_http_request_destroy(req);
    printf("  OK\n");
}

static void test_bind_regex_cache_reuse(void) {
    printf("test_bind_regex_cache_reuse...\n");
    typedef struct {
        char code[16];
    } code_t;
    CWIST_BIND_RULES(code_rules, CWIST_RULE_REQUIRED(), CWIST_RULE_REGEX("[A-Z]{2}-[0-9]{3}"));
    static const cwist_bind_field_t code_fields[] = {
        CWIST_BIND_FIELD(code_t, code, "code", code_rules),
    };
    static const cwist_bind_schema_t code_schema = CWIST_BIND_SCHEMA(code_t, code_fields);

    for (int i = 0; i < 64; i++) {
        cwist_http_request *req = cwist_http_request_create();
        cwist_sstring_assign(req->body, (i % 2 == 0) ? "{\"code\":\"AB-123\"}" : "{\"code\":\"bad\"}");
        code_t out = {0};
        cwist_bind_result_t result;
        bool ok = cwist_app_req_bind_json(req, &code_schema, &out, &result);
        assert(ok == (i % 2 == 0));
        cwist_http_request_destroy(req);
    }
    printf("  OK\n");
}

static void test_bind_content_type_validation(void) {
    printf("test_bind_content_type_validation...\n");
    typedef struct {
        char name[32];
    } ct_t;
    CWIST_BIND_RULES(name_r, CWIST_RULE_REQUIRED());
    static const cwist_bind_field_t fields[] = {
        CWIST_BIND_FIELD(ct_t, name, "name", name_r),
    };
    static const cwist_bind_schema_t schema = CWIST_BIND_SCHEMA(ct_t, fields);

    const char *valid_json_cts[] = {
        "application/json",
        "application/json; charset=utf-8",
        " \tAPPLICATION/JSON ; charset=utf-8",
        "application/problem+json",
        "application/vnd.api+json; charset=utf-8",
    };
    for (size_t i = 0; i < sizeof(valid_json_cts) / sizeof(valid_json_cts[0]); ++i) {
        cwist_http_request *req = cwist_http_request_create();
        cwist_sstring_assign(req->body, "{\"name\":\"alice\"}");
        cwist_http_header_add(&req->headers, "Content-Type", valid_json_cts[i]);
        ct_t out = {0};
        cwist_bind_result_t result;
        assert(cwist_app_req_bind_json(req, &schema, &out, &result));
        assert(strcmp(out.name, "alice") == 0);
        cwist_http_request_destroy(req);
    }

    const char *bad_json_cts[] = {
        "application/x-www-form-urlencoded",
        "text/plain",
        "application/octet-stream",
        "",
        "application/json bogus",
        "application/+json",
    };
    for (size_t i = 0; i < sizeof(bad_json_cts) / sizeof(bad_json_cts[0]); ++i) {
        cwist_http_request *req = cwist_http_request_create();
        cwist_sstring_assign(req->body, "{\"name\":\"alice\"}");
        cwist_http_header_add(&req->headers, "Content-Type", bad_json_cts[i]);
        ct_t out = {0};
        cwist_bind_result_t result;
        assert(!cwist_app_req_bind_json(req, &schema, &out, &result));
        assert(result.error_count > 0);
        cwist_http_request_destroy(req);
    }

    /* Duplicate Content-Type rejected for both JSON and form. */
    {
        cwist_http_request *req = cwist_http_request_create();
        cwist_sstring_assign(req->body, "{\"name\":\"alice\"}");
        cwist_http_header_add(&req->headers, "Content-Type", "application/json");
        cwist_http_header_add(&req->headers, "Content-Type", "application/json");
        ct_t out = {0};
        cwist_bind_result_t result;
        assert(!cwist_app_req_bind_json(req, &schema, &out, &result));
        cwist_http_request_destroy(req);
    }
    {
        cwist_http_request *req = cwist_http_request_create();
        cwist_sstring_assign(req->body, "name=alice");
        cwist_http_header_add(&req->headers, "Content-Type", "  application/x-www-form-urlencoded; charset=utf-8");
        ct_t out = {0};
        cwist_bind_result_t result;
        assert(cwist_app_req_bind_form(req, &schema, &out, &result));
        assert(strcmp(out.name, "alice") == 0);
        cwist_http_request_destroy(req);
    }
    const char *bad_form_cts[] = {"application/json", "text/plain", "application/octet-stream", ""};
    for (size_t i = 0; i < sizeof(bad_form_cts) / sizeof(bad_form_cts[0]); ++i) {
        cwist_http_request *req = cwist_http_request_create();
        cwist_sstring_assign(req->body, "name=alice");
        cwist_http_header_add(&req->headers, "Content-Type", bad_form_cts[i]);
        ct_t out = {0};
        cwist_bind_result_t result;
        assert(!cwist_app_req_bind_form(req, &schema, &out, &result));
        cwist_http_request_destroy(req);
    }
    printf("  OK\n");
}

static void test_bind_undersized_scalar_targets_rejected(void) {
    printf("test_bind_undersized_scalar_targets_rejected...\n");
    unsigned char buf[16];

    /* CWIST_BIND_BOOL with target_size == 0 must be rejected without writing. */
    {
        static const cwist_bind_field_t fields[] = {
            {.json_key = "b", .target_offset = 0, .target_size = 0, .target_type = CWIST_BIND_BOOL},
        };
        cwist_bind_schema_t schema = {.fields = fields, .field_count = 1, .struct_size = sizeof(buf)};
        cwist_http_request *req = cwist_http_request_create();
        cwist_sstring_assign(req->body, "{\"b\":true}");
        memset(buf, 0xA5, sizeof(buf));
        cwist_bind_result_t result;
        assert(!cwist_app_req_bind_json(req, &schema, buf, &result));
        for (size_t i = 0; i < sizeof(buf); ++i) assert(buf[i] == 0xA5);
        cwist_http_request_destroy(req);
    }

    /* CWIST_BIND_FLOAT with target_size < sizeof(float) must not OOB write. */
    {
        static const cwist_bind_field_t fields[] = {
            {.json_key = "f", .target_offset = 0, .target_size = 1, .target_type = CWIST_BIND_FLOAT},
        };
        cwist_bind_schema_t schema = {.fields = fields, .field_count = 1, .struct_size = 1};
        cwist_http_request *req = cwist_http_request_create();
        cwist_sstring_assign(req->body, "{\"f\":1.5}");
        memset(buf, 0x5A, sizeof(buf));
        cwist_bind_result_t result;
        assert(!cwist_app_req_bind_json(req, &schema, buf, &result));
        for (size_t i = 0; i < sizeof(buf); ++i) assert(buf[i] == 0x5A);
        cwist_http_request_destroy(req);
    }

    /* CWIST_BIND_DOUBLE with target_size < sizeof(double) must not OOB write. */
    {
        static const cwist_bind_field_t fields[] = {
            {.json_key = "d", .target_offset = 0, .target_size = 4, .target_type = CWIST_BIND_DOUBLE},
        };
        cwist_bind_schema_t schema = {.fields = fields, .field_count = 1, .struct_size = 4};
        cwist_http_request *req = cwist_http_request_create();
        cwist_sstring_assign(req->body, "{\"d\":3.25}");
        memset(buf, 0xC3, sizeof(buf));
        cwist_bind_result_t result;
        assert(!cwist_app_req_bind_json(req, &schema, buf, &result));
        for (size_t i = 0; i < sizeof(buf); ++i) assert(buf[i] == 0xC3);
        cwist_http_request_destroy(req);
    }
    printf("  OK\n");
}

static void test_zod_large_object_duplicate_keys(void) {
    printf("test_zod_large_object_duplicate_keys...\n");
    static const cwist_schema_field_t fields[] = {
        {"k0", {NULL}, CWIST_FIELD_INT, true},
    };
    static const cwist_schema_t schema = {fields, 1};

    cJSON *obj = cJSON_CreateObject();
    assert(obj != NULL);
    char key[16];
    for (int i = 0; i < 10000; ++i) {
        snprintf(key, sizeof(key), "k%d", i);
        cJSON_AddNumberToObject(obj, key, i);
    }
    cwist_zod_result_t r = cwist_zod_validate(obj, &schema);
    assert(r.valid == true);

    /* Adding one duplicate key must be caught cleanly. */
    cJSON_AddNumberToObject(obj, "k5000", 99);
    r = cwist_zod_validate(obj, &schema);
    assert(r.valid == false);
    assert(r.error_count == 1);
    assert(strcmp(r.errors[0].field, "k5000") == 0);
    cJSON_Delete(obj);
    printf("  OK\n");
}

static void test_bind_rejects_duplicate_json_keys(void) {
    printf("test_bind_rejects_duplicate_json_keys...\n");
    typedef struct {
        char name[32];
        int age;
    } dup_t;
    static const cwist_bind_field_t fields[] = {
        CWIST_BIND_FIELD(dup_t, name, "name", NULL),
        CWIST_BIND_FIELD(dup_t, age, "age", age_rules),
    };
    static const cwist_bind_schema_t schema = {
        .fields = fields,
        .field_count = 2,
        .struct_size = sizeof(dup_t),
    };

    const char *bad_payloads[] = {
        "{\"age\":25,\"age\":999}",
        "{\"name\":\"alice\",\"age\":25,\"name\":\"bob\"}",
    };
    for (size_t i = 0; i < sizeof(bad_payloads) / sizeof(bad_payloads[0]); ++i) {
        cwist_http_request *req = cwist_http_request_create();
        cwist_sstring_assign(req->body, bad_payloads[i]);
        dup_t out = {.name = "keep", .age = 42};
        cwist_bind_result_t result;
        assert(!cwist_app_req_bind_json(req, &schema, &out, &result));
        assert(result.error_count >= 1);
        assert(strstr(result.errors[0].message, "duplicate") != NULL);
        assert(strcmp(out.name, "keep") == 0 && out.age == 42);
        cwist_http_request_destroy(req);
    }

    cwist_http_request *ok_req = cwist_http_request_create();
    cwist_sstring_assign(ok_req->body, "{\"name\":\"alice\",\"age\":25}");
    dup_t ok_out = {0};
    cwist_bind_result_t ok_res;
    assert(cwist_app_req_bind_json(ok_req, &schema, &ok_out, &ok_res));
    assert(strcmp(ok_out.name, "alice") == 0 && ok_out.age == 25);
    cwist_http_request_destroy(ok_req);
    printf("  OK\n");
}

#ifdef CWIST_TEST_WRAP
static void test_bind_sstring_assign_error(void) {
    printf("test_bind_sstring_assign_error...\n");
    typedef struct {
        cwist_sstring *s;
    } ss_t;
    static const cwist_bind_field_t fields[] = {
        {.json_key = "s",
         .target_offset = offsetof(ss_t, s),
         .target_size = sizeof(cwist_sstring *),
         .target_type = CWIST_BIND_SSTRING},
    };
    static const cwist_bind_schema_t schema = {
        .fields = fields,
        .field_count = 1,
        .struct_size = sizeof(ss_t),
    };

    cwist_sstring *ss = cwist_sstring_create();
    assert(ss != NULL);
    cwist_sstring_borrow(ss, "borrowed", 8);
    ss_t out = {.s = ss};

    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "{\"s\":\"updated\"}");
    cwist_bind_result_t result;
    fail_alloc = 1;
    bool ok = cwist_app_req_bind_json(req, &schema, &out, &result);
    fail_alloc = 0;
    assert(!ok);
    assert(result.error_count == 1);
    assert(strcmp(result.errors[0].key, "s") == 0);
    assert(ss->borrows_buffer == true && ss->data != NULL &&
           strcmp(ss->data, "borrowed") == 0);
    cwist_http_request_destroy(req);
    cwist_sstring_destroy(ss);
    printf("  OK\n");
}

static void test_sstring_assign_len_zero_oom(void) {
    printf("test_sstring_assign_len_zero_oom...\n");
    cwist_sstring *s = cwist_sstring_create();
    assert(s != NULL);
    cwist_sstring_borrow(s, "borrowed", 8);
    fail_alloc = 1;
    cwist_error_t err = cwist_sstring_assign_len(s, "", 0);
    fail_alloc = 0;
    assert(!cwist_error_is_ok(&err));
    cwist_error_dispose(&err);
    assert(s->borrows_buffer == true && s->data != NULL);
    cwist_sstring_destroy(s);
    printf("  OK\n");
}
#endif

int main(void) {
    test_bind_or_400_missing_arguments();
    test_bind_small_integers();
    test_bind_nul_and_precision();
    test_bind_rejects_invalid_numbers_and_shapes();
    test_bind_wave10_hardening();
    test_bind_zero_struct_size();
    test_bind_success();
    test_bind_missing_required();
    test_bind_invalid_email();
    test_bind_age_out_of_range();
    test_bind_auto_400_response();
    test_bind_form_data();
    test_bind_schema_and_bare_form_keys();
    test_bind_form_insertion_oom();
    test_bind_form_decoding_limits();
    test_bind_regex();
    test_bind_utf8_length();
    test_bind_null_guards_and_numeric_validation();
    test_bind_defensive_bounds();
    test_bind_query();
    test_bind_absent_optional_fields();
    test_bind_rule_count_includes_sentinel();
    test_bind_rejects_char_pointers();
    test_bind_cjson_rollback_on_failure();
    test_bind_query_null_allowed_for_optional();
    test_bind_strict_json_types();
    test_bind_regex_cache_reuse();
    test_bind_content_type_validation();
    test_bind_undersized_scalar_targets_rejected();
    test_zod_large_object_duplicate_keys();
    test_bind_rejects_duplicate_json_keys();
#ifdef CWIST_TEST_WRAP
    test_bind_sstring_assign_error();
    test_sstring_assign_len_zero_oom();
#endif
    printf("All bind tests passed.\n");
    return 0;
}
