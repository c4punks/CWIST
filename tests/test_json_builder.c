/**
 * @file test_json_builder.c
 * @brief Unit tests for JSON builder string escaping, NULL guards, and formatting.
 */

#include <cwist/core/utils/json_builder.h>
#include <cjson/cJSON.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>

static void test_json_builder_null_guards(void) {
    printf("test_json_builder_null_guards...\n");
    cwist_json_builder_destroy(NULL);
    cwist_json_begin_object(NULL);
    cwist_json_end_object(NULL);
    cwist_json_begin_array(NULL, "arr");
    cwist_json_end_array(NULL);
    cwist_json_add_string(NULL, "k", "v");
    cwist_json_add_int(NULL, "k", 10);
    cwist_json_add_bool(NULL, "k", true);
    cwist_json_add_null(NULL, "k");
    assert(cwist_json_get_raw(NULL) == NULL);
}

static void test_json_builder_basic(void) {
    printf("test_json_builder_basic...\n");
    cwist_json_builder *b = cwist_json_builder_create();
    assert(b != NULL);

    cwist_json_begin_object(b);
    cwist_json_add_string(b, "name", "Alice");
    cwist_json_add_int(b, "age", 30);
    cwist_json_add_bool(b, "active", true);
    cwist_json_add_null(b, "nickname");
    cwist_json_end_object(b);

    const char *raw = cwist_json_get_raw(b);
    assert(raw != NULL);
    assert(strcmp(raw, "{\"name\":\"Alice\",\"age\":30,\"active\":true,\"nickname\":null}") == 0);

    cJSON *parsed = cJSON_Parse(raw);
    assert(parsed != NULL);
    assert(cJSON_GetObjectItem(parsed, "name") != NULL);
    assert(strcmp(cJSON_GetObjectItem(parsed, "name")->valuestring, "Alice") == 0);
    assert(cJSON_GetObjectItem(parsed, "age")->valueint == 30);
    assert(cJSON_IsTrue(cJSON_GetObjectItem(parsed, "active")));
    assert(cJSON_IsNull(cJSON_GetObjectItem(parsed, "nickname")));
    cJSON_Delete(parsed);

    cwist_json_builder_destroy(b);
}

static void test_json_builder_escaping(void) {
    printf("test_json_builder_escaping...\n");
    cwist_json_builder *b = cwist_json_builder_create();
    assert(b != NULL);

    cwist_json_begin_object(b);
    cwist_json_add_string(b, "quote_and_slash", "He said \"hello\" \\ world");
    cwist_json_add_string(b, "whitespace", "Line1\nLine2\r\tTabbed\b\f");
    char ctrl_str[4] = {0x01, 0x1f, 0, 0};
    cwist_json_add_string(b, "control", ctrl_str);
    cwist_json_end_object(b);

    const char *raw = cwist_json_get_raw(b);
    assert(raw != NULL);

    cJSON *parsed = cJSON_Parse(raw);
    assert(parsed != NULL);
    assert(strcmp(cJSON_GetObjectItem(parsed, "quote_and_slash")->valuestring,
                  "He said \"hello\" \\ world") == 0);
    assert(strcmp(cJSON_GetObjectItem(parsed, "whitespace")->valuestring,
                  "Line1\nLine2\r\tTabbed\b\f") == 0);
    assert(cJSON_GetObjectItem(parsed, "control")->valuestring[0] == 0x01);
    assert((unsigned char)cJSON_GetObjectItem(parsed, "control")->valuestring[1] == 0x1f);
    cJSON_Delete(parsed);

    cwist_json_builder_destroy(b);
}

static void test_json_builder_array_and_null_value(void) {
    printf("test_json_builder_array_and_null_value...\n");
    cwist_json_builder *b = cwist_json_builder_create();
    assert(b != NULL);

    cwist_json_begin_object(b);
    cwist_json_add_string(b, "null_str", NULL);
    cwist_json_begin_array(b, "items");
    cwist_json_add_string(b, NULL, "first");
    cwist_json_add_int(b, NULL, 42);
    cwist_json_add_bool(b, NULL, false);
    cwist_json_add_null(b, NULL);
    cwist_json_end_array(b);
    cwist_json_end_object(b);

    const char *raw = cwist_json_get_raw(b);
    assert(raw != NULL);
    assert(strcmp(raw, "{\"null_str\":null,\"items\":[\"first\",42,false,null]}") == 0);

    cJSON *parsed = cJSON_Parse(raw);
    assert(parsed != NULL);
    assert(cJSON_IsNull(cJSON_GetObjectItem(parsed, "null_str")));
    cJSON *items = cJSON_GetObjectItem(parsed, "items");
    assert(cJSON_IsArray(items));
    assert(cJSON_GetArraySize(items) == 4);
    cJSON_Delete(parsed);

    cwist_json_builder_destroy(b);
}

/* #1677: key rules and container matching. */
static void test_json_builder_key_rules(void) {
    /* A key inside an array is ignored; nested containers in arrays work. */
    cwist_json_builder *b = cwist_json_builder_create();
    cwist_json_begin_object(b);
    cwist_json_begin_array(b, "a");
    cwist_json_add_int(b, "ignored", 1);
    cwist_json_begin_object(b);
    cwist_json_add_string(b, "k", "v");
    cwist_json_end_object(b);
    cwist_json_begin_array(b, "x");
    cwist_json_end_array(b);
    cwist_json_end_array(b);
    cwist_json_end_object(b);
    const char *raw = cwist_json_get_raw(b);
    assert(raw && strcmp(raw, "{\"a\":[1,{\"k\":\"v\"},[]]}") == 0);
    cJSON *parsed = cJSON_Parse(raw);
    assert(parsed);
    cJSON_Delete(parsed);
    cwist_json_builder_destroy(b);

    /* A value without a key inside an object fails the builder. */
    b = cwist_json_builder_create();
    cwist_json_begin_object(b);
    cwist_json_add_string(b, NULL, "x");
    cwist_json_add_string(b, "later", "ignored");
    cwist_json_end_object(b);
    assert(cwist_json_get_raw(b) == NULL);
    cwist_json_builder_destroy(b);

    b = cwist_json_builder_create();
    cwist_json_begin_object(b);
    cwist_json_begin_array(b, NULL);
    assert(cwist_json_get_raw(b) == NULL);
    cwist_json_builder_destroy(b);

    /* Mismatched or extra ends fail; open containers give no text. */
    b = cwist_json_builder_create();
    cwist_json_begin_array(b, NULL);
    assert(cwist_json_get_raw(b) == NULL);
    cwist_json_end_object(b);
    assert(cwist_json_get_raw(b) == NULL);
    cwist_json_builder_destroy(b);

    b = cwist_json_builder_create();
    cwist_json_end_array(b);
    assert(cwist_json_get_raw(b) == NULL);
    cwist_json_builder_destroy(b);

    /* The outermost value ignores its key. */
    b = cwist_json_builder_create();
    cwist_json_add_int(b, "k", 7);
    assert(strcmp(cwist_json_get_raw(b), "7") == 0);
    cwist_json_builder_destroy(b);

    /* Nesting past the limit fails instead of losing track. */
    b = cwist_json_builder_create();
    for (int i = 0; i < 300; i++) cwist_json_begin_array(b, NULL);
    for (int i = 0; i < 300; i++) cwist_json_end_array(b);
    assert(cwist_json_get_raw(b) == NULL);
    cwist_json_builder_destroy(b);
    printf("Passed JSON builder key rules.\n");
}

/* #1733: a second root value after depth 0 completes must fail. */
static void test_json_builder_rejects_second_root(void) {
    for (int kind = 0; kind < 6; kind++) {
        cwist_json_builder *b = cwist_json_builder_create();
        assert(b != NULL);
        cwist_json_begin_object(b);
        cwist_json_end_object(b);
        assert(cwist_json_get_raw(b) != NULL);

        switch (kind) {
            case 0: cwist_json_begin_object(b); break;
            case 1: cwist_json_begin_array(b, NULL); break;
            case 2: cwist_json_add_string(b, NULL, "extra"); break;
            case 3: cwist_json_add_int(b, NULL, 2); break;
            case 4: cwist_json_add_bool(b, NULL, true); break;
            case 5: cwist_json_add_null(b, NULL); break;
        }
        assert(cwist_json_get_raw(b) == NULL);
        cwist_json_builder_destroy(b);
    }

    cwist_json_builder *b = cwist_json_builder_create();
    cwist_json_add_int(b, NULL, 1);
    assert(strcmp(cwist_json_get_raw(b), "1") == 0);
    cwist_json_add_int(b, NULL, 2);
    assert(cwist_json_get_raw(b) == NULL);
    cwist_json_builder_destroy(b);
    printf("Passed JSON builder second-root rejection.\n");
}

int main(void) {
    test_json_builder_key_rules();
    test_json_builder_rejects_second_root();
    test_json_builder_null_guards();
    test_json_builder_basic();
    test_json_builder_escaping();
    test_json_builder_array_and_null_value();
    printf("All test_json_builder tests passed!\n");
    return 0;
}
