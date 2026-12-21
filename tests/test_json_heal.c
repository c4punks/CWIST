/**
 * @file test_json_heal.c
 * @brief Unit tests for cwist_json_heal (L1/L2/L3), cwist_zod_validate,
 *        cwist_db_insert_healed, and cwist_db_query_strict.
 */

#include <cwist/core/utils/json_heal.h>
#include <cwist/core/utils/zod.h>
#include <cwist/core/db/sql.h>
#include <cjson/cJSON.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <stdlib.h>

#ifdef CWIST_TEST_WRAP
static int fail_replace;
static int fail_add;
static int fail_realloc;
cJSON_bool __real_cJSON_ReplaceItemInObjectCaseSensitive(cJSON *object, const char *string,
                                                       cJSON *newitem);
cJSON_bool __wrap_cJSON_ReplaceItemInObjectCaseSensitive(cJSON *object, const char *string,
                                                        cJSON *newitem) {
    if (fail_replace) return 0;
    return __real_cJSON_ReplaceItemInObjectCaseSensitive(object, string, newitem);
}
cJSON_bool __real_cJSON_AddItemToObject(cJSON *object, const char *string, cJSON *item);
cJSON_bool __wrap_cJSON_AddItemToObject(cJSON *object, const char *string, cJSON *item) {
    if (fail_add) return 0;
    return __real_cJSON_AddItemToObject(object, string, item);
}
void *__real_cwist_realloc(void *ptr, size_t new_size);
void *__wrap_cwist_realloc(void *ptr, size_t new_size) {
    if (fail_realloc) return NULL;
    return __real_cwist_realloc(ptr, new_size);
}
static int fail_duplicate;
static int fail_array;
cJSON *__real_cJSON_Duplicate(const cJSON *item, cJSON_bool recurse);
cJSON *__wrap_cJSON_Duplicate(const cJSON *item, cJSON_bool recurse) {
    if (fail_duplicate) return NULL;
    return __real_cJSON_Duplicate(item, recurse);
}
cJSON_bool __real_cJSON_AddItemToArray(cJSON *array, cJSON *item);
cJSON_bool __wrap_cJSON_AddItemToArray(cJSON *array, cJSON *item) {
    if (fail_array) return 0;
    return __real_cJSON_AddItemToArray(array, item);
}
#endif

/* --------------------------------------------------------------------------
 * Shared schema used by most tests
 * ------------------------------------------------------------------------ */

static const cwist_schema_field_t s_fields[] = {
    {"user_id", {"userId", "uid", NULL}, CWIST_FIELD_INT, true},
    {"name", {NULL}, CWIST_FIELD_STRING, true},
    {"active", {"is_active", NULL}, CWIST_FIELD_BOOL, false},
    {"score", {"Score", NULL}, CWIST_FIELD_FLOAT, false},
};
static const cwist_schema_t s_schema = {s_fields, 4};

/* ==========================================================================
 * L1 Syntax healing tests
 * ======================================================================== */

static void test_l1_already_valid(void) {
    printf("L1: already-valid JSON passes through unchanged...\n");
    const char *input = "{\"user_id\":1,\"name\":\"Alice\"}";
    cwist_heal_result_t r = cwist_json_heal(input, NULL);
    assert(r.json != NULL);
    assert(r.healed == false);
    assert(r.level == 0);
    assert(r.confidence == 1.0);

    /* Verify it round-trips through cJSON */
    cJSON *parsed = cJSON_Parse(r.json);
    assert(parsed != NULL);
    cJSON_Delete(parsed);

    cwist_heal_result_free(&r);
    printf("  Passed.\n");
}

static void test_l1_trailing_comma(void) {
    printf("L1: trailing comma before }...\n");
    const char *input = "{\"a\":1,\"b\":2,}";
    cwist_heal_result_t r = cwist_json_heal(input, NULL);
    assert(r.json != NULL);
    assert(r.healed == true);
    assert(r.level == 1);

    cJSON *parsed = cJSON_Parse(r.json);
    assert(parsed != NULL);
    cJSON *a = cJSON_GetObjectItem(parsed, "a");
    assert(a && a->valueint == 1);
    cJSON_Delete(parsed);

    cwist_heal_result_free(&r);
    printf("  Passed.\n");
}

static void test_l1_string_with_comma_and_closer(void) {
    printf("L1: comma followed by closer inside string literal preserved...\n");
    const char *input = "{\"query\":\"SELECT a, } FROM t\",\"items\":[\"x, ]\", 1,]}";
    cwist_heal_result_t r = cwist_json_heal(input, NULL);
    assert(r.json != NULL);
    assert(r.healed == true);
    assert(r.level == 1);

    cJSON *parsed = cJSON_Parse(r.json);
    assert(parsed != NULL);
    cJSON *q = cJSON_GetObjectItem(parsed, "query");
    assert(q && strcmp(q->valuestring, "SELECT a, } FROM t") == 0);
    cJSON *items = cJSON_GetObjectItem(parsed, "items");
    assert(items && cJSON_GetArraySize(items) == 2);
    cJSON *item0 = cJSON_GetArrayItem(items, 0);
    assert(item0 && strcmp(item0->valuestring, "x, ]") == 0);
    cJSON *item1 = cJSON_GetArrayItem(items, 1);
    assert(item1 && item1->valueint == 1);
    cJSON_Delete(parsed);

    cwist_heal_result_free(&r);
    printf("  Passed.\n");
}

static void test_l1_missing_closers(void) {
    printf("L1: missing closing brace and bracket...\n");
    const char *input = "{\"items\":[1,2,3";
    cwist_heal_result_t r = cwist_json_heal(input, NULL);
    assert(r.json != NULL);
    assert(r.healed == true);
    assert(r.level == 1);

    cJSON *parsed = cJSON_Parse(r.json);
    assert(parsed != NULL);
    cJSON *items = cJSON_GetObjectItem(parsed, "items");
    assert(items && cJSON_IsArray(items));
    assert(cJSON_GetArraySize(items) == 3);
    cJSON_Delete(parsed);

    cwist_heal_result_free(&r);
    printf("  Passed.\n");
}

static void test_l1_missing_closers_with_trailing_comma(void) {
    printf("L1: missing closing brace and bracket with trailing comma...\n");
    const char *input = "{\"items\":[1,2,3,";
    cwist_heal_result_t r = cwist_json_heal(input, NULL);
    assert(r.json != NULL);
    assert(r.healed == true);
    assert(r.level == 1);

    cJSON *parsed = cJSON_Parse(r.json);
    assert(parsed != NULL);
    cJSON *items = cJSON_GetObjectItem(parsed, "items");
    assert(items && cJSON_IsArray(items));
    assert(cJSON_GetArraySize(items) == 3);
    cJSON_Delete(parsed);

    cwist_heal_result_free(&r);
    printf("  Passed.\n");
}

static void test_l1_line_comment(void) {
    printf("L1: JavaScript-style // comment stripped...\n");
    const char *input = "{\"x\":42 // this is a comment\n}";
    cwist_heal_result_t r = cwist_json_heal(input, NULL);
    assert(r.json != NULL);
    assert(r.healed == true);

    cJSON *parsed = cJSON_Parse(r.json);
    assert(parsed != NULL);
    cJSON *x = cJSON_GetObjectItem(parsed, "x");
    assert(x && x->valueint == 42);
    cJSON_Delete(parsed);

    cwist_heal_result_free(&r);
    printf("  Passed.\n");
}

static void test_l1_bom(void) {
    printf("L1: UTF-8 BOM + trailing comma stripped...\n");
    /* Combine BOM with a trailing-comma error so L1 is definitely needed
     * even if cJSON happens to silently skip the BOM itself. */
    char input[64];
    input[0] = (char)0xEF;
    input[1] = (char)0xBB;
    input[2] = (char)0xBF;
    strcpy(input + 3, "{\"ok\":true,}");   /* trailing comma makes it invalid */

    cwist_heal_result_t r = cwist_json_heal(input, NULL);
    assert(r.json != NULL);
    assert(r.healed == true);
    assert(r.level == 1);

    cJSON *parsed = cJSON_Parse(r.json);
    assert(parsed != NULL);
    cJSON_Delete(parsed);

    cwist_heal_result_free(&r);
    printf("  Passed.\n");
}

/* ==========================================================================
 * L2 Schema-alignment tests
 * ======================================================================== */

static void test_l2_field_rename(void) {
    printf("L2: field alias 'userId' renamed to 'user_id'...\n");
    /* userId instead of canonical user_id */
    const char *input = "{\"userId\":7,\"name\":\"Bob\"}";
    cwist_heal_config_t cfg = {.threshold = 0.8, .schema = &s_schema};

    cwist_heal_result_t r = cwist_json_heal(input, &cfg);
    assert(r.json != NULL);
    assert(r.healed == true);
    assert(r.level == 2);

    cJSON *parsed = cJSON_Parse(r.json);
    assert(parsed != NULL);
    cJSON *uid = cJSON_GetObjectItem(parsed, "user_id");
    assert(uid && uid->valueint == 7);
    /* original alias key must be gone */
    assert(cJSON_GetObjectItem(parsed, "userId") == NULL);
    cJSON_Delete(parsed);

    cwist_heal_result_free(&r);
    printf("  Passed.\n");
}

static void test_l2_type_coercion_str_to_int(void) {
    printf("L2: string '42' coerced to number for user_id...\n");
    const char *input = "{\"user_id\":\"42\",\"name\":\"Carol\"}";
    cwist_heal_config_t cfg = {.threshold = 0.8, .schema = &s_schema};

    cwist_heal_result_t r = cwist_json_heal(input, &cfg);
    assert(r.json != NULL);
    assert(r.healed == true);
    assert(r.level == 2);

    cJSON *parsed = cJSON_Parse(r.json);
    assert(parsed != NULL);
    cJSON *uid = cJSON_GetObjectItem(parsed, "user_id");
    assert(uid && cJSON_IsNumber(uid));
    assert(uid->valueint == 42);
    cJSON_Delete(parsed);

    cwist_heal_result_free(&r);
    printf("  Passed.\n");
}

static void test_l2_type_coercion_str_to_bool(void) {
    printf("L2: string 'true' coerced to bool for active...\n");
    const char *input = "{\"user_id\":1,\"name\":\"Dan\",\"active\":\"true\"}";
    cwist_heal_config_t cfg = {.threshold = 0.8, .schema = &s_schema};

    cwist_heal_result_t r = cwist_json_heal(input, &cfg);
    assert(r.json != NULL);
    assert(r.healed == true);

    cJSON *parsed = cJSON_Parse(r.json);
    assert(parsed != NULL);
    cJSON *act = cJSON_GetObjectItem(parsed, "active");
    assert(act && cJSON_IsTrue(act));
    cJSON_Delete(parsed);

    cwist_heal_result_free(&r);
    printf("  Passed.\n");
}

static void test_l2_fuzzy_match(void) {
    printf("L2: fuzzy 'is_active' matches 'active' schema field...\n");
    const char *input = "{\"user_id\":2,\"name\":\"Eve\",\"is_active\":false}";
    cwist_heal_config_t cfg = {.threshold = 0.8, .schema = &s_schema};

    cwist_heal_result_t r = cwist_json_heal(input, &cfg);
    assert(r.json != NULL);
    assert(r.healed == true);

    cJSON *parsed = cJSON_Parse(r.json);
    assert(parsed != NULL);
    /* After alignment the canonical name 'active' should be present */
    assert(cJSON_GetObjectItem(parsed, "active") != NULL);
    cJSON_Delete(parsed);

    cwist_heal_result_free(&r);
    printf("  Passed.\n");
}

/* ==========================================================================
 * L3 SLLM callback test
 * ======================================================================== */

static char *mock_sllm(const char *broken_json, const cwist_schema_t *schema, void *userdata) {
    (void)broken_json;
    (void)schema;
    (void)userdata;
    /* Simulate SLLM returning a repaired object */
    return strdup("{\"user_id\":99,\"name\":\"SLLM-recovered\"}");
}

static void test_l3_sllm_callback(void) {
    printf("L3: SLLM callback used when L1 fails...\n");
    /* Completely unrecoverable by L1 */
    const char *input = "<<<garbage that no parser can fix>>>";

    cwist_heal_config_t cfg = {
        .threshold = 0.5,      /* below L3 confidence (0.7) → accepted */
        .schema = NULL,
        .sllm_fn = mock_sllm,
        .sllm_userdata = NULL,
    };

    cwist_heal_result_t r = cwist_json_heal(input, &cfg);
    assert(r.json != NULL);
    assert(r.healed == true);
    assert(r.level == 3);

    cJSON *parsed = cJSON_Parse(r.json);
    assert(parsed != NULL);
    cJSON *uid = cJSON_GetObjectItem(parsed, "user_id");
    assert(uid && uid->valueint == 99);
    cJSON_Delete(parsed);

    cwist_heal_result_free(&r);
    printf("  Passed.\n");
}

/* ==========================================================================
 * Threshold test
 * ======================================================================== */

static void test_threshold_rejects_low_confidence(void) {
    printf("Threshold: L3 result below threshold returns NULL json...\n");
    const char *input = "not json at all";

    cwist_heal_config_t cfg = {
        .threshold = 0.9,      /* L3 confidence (0.7) is below this */
        .schema = NULL,
        .sllm_fn = mock_sllm,
        .sllm_userdata = NULL,
    };

    cwist_heal_result_t r = cwist_json_heal(input, &cfg);
    assert(r.json == NULL);    /* confidence 0.7 < threshold 0.9 → rejected */
    assert(r.level == 3);      /* we still reached L3 */

    cwist_heal_result_free(&r);

    /* The default threshold (0.8) rejects an L3 result too; 0.7 accepts it. */
    cfg.threshold = 0.0;
    r = cwist_json_heal(input, &cfg);
    assert(r.json == NULL && r.level == 3 && r.confidence == 0.7);
    cwist_heal_result_free(&r);
    cfg.threshold = 0.7;
    r = cwist_json_heal(input, &cfg);
    assert(r.json != NULL && r.level == 3);
    cwist_heal_result_free(&r);
    printf("  Passed.\n");
}

/* ==========================================================================
 * Zod strict validation tests
 * ======================================================================== */

static void test_zod_valid_object(void) {
    printf("Zod: valid object passes...\n");
    const char *raw = "{\"user_id\":1,\"name\":\"Alice\",\"active\":true}";
    cJSON *out = NULL;
    cwist_zod_result_t r = cwist_zod_parse(raw, &s_schema, &out);
    assert(r.valid == true);
    assert(r.error_count == 0);
    assert(out != NULL);
    cJSON_Delete(out);
    printf("  Passed.\n");
}

static void test_zod_missing_required(void) {
    printf("Zod: missing required field 'name' is rejected...\n");
    const char *raw = "{\"user_id\":1}";
    cJSON *out = NULL;
    cwist_zod_result_t r = cwist_zod_parse(raw, &s_schema, &out);
    assert(r.valid == false);
    assert(r.error_count > 0);
    assert(out == NULL);

    cwist_zod_print_errors(&r);
    cwist_zod_print_errors(NULL);

    bool found = false;
    for (int i = 0; i < r.error_count; i++) {
        if (strcmp(r.errors[i].field, "name") == 0) {
            found = true;
            break;
        }
    }
    assert(found);
    printf("  Passed.\n");
}

static void test_zod_wrong_type(void) {
    printf("Zod: wrong type (string for INT user_id) is rejected...\n");
    const char *raw = "{\"user_id\":\"not-a-number\",\"name\":\"X\"}";
    cJSON *out = NULL;
    cwist_zod_result_t r = cwist_zod_parse(raw, &s_schema, &out);
    assert(r.valid == false);
    assert(out == NULL);

    bool found = false;
    for (int i = 0; i < r.error_count; i++) {
        if (strcmp(r.errors[i].field, "user_id") == 0) {
            found = true;
            break;
        }
    }
    assert(found);
    printf("  Passed.\n");
}

static void test_zod_invalid_json_syntax(void) {
    printf("Zod: invalid JSON syntax is rejected...\n");
    const char *raw = "{broken}";
    cJSON *out = NULL;
    cwist_zod_result_t r = cwist_zod_parse(raw, &s_schema, &out);
    assert(r.valid == false);
    assert(r.error_count > 0);
    assert(out == NULL);

    cwist_zod_print_errors(&r);
    cwist_zod_print_errors(NULL);
    printf("  Passed.\n");
}

/* ==========================================================================
 * DB: cwist_db_insert_healed + cwist_db_query_strict
 * ======================================================================== */

static void test_db_insert_healed(void) {
    printf("DB: insert_healed with broken JSON into SQLite...\n");

    cwist_db *db = NULL;
    cwist_error_t err = cwist_db_open(&db, ":memory:");
    assert(err.error.err_i16 == 0 && db != NULL);

    err = cwist_db_exec(db, "CREATE TABLE users "
                            "(user_id INTEGER, name TEXT, active INTEGER, score REAL);");
    assert(err.error.err_i16 == 0);

    /* Broken: missing closer, userId alias, active as string */
    const char *broken = "{\"userId\":5,\"name\":\"Healed\",\"active\":\"true\"";
    cwist_heal_config_t cfg = {.threshold = 0.8, .schema = &s_schema};

    err = cwist_db_insert_healed(db, "users", broken, &s_schema, &cfg);
    assert(err.error.err_i16 == 0);

    cJSON *rows = NULL;
    err = cwist_db_query(db, "SELECT user_id, name FROM users;", &rows);
    assert(err.error.err_i16 == 0 && rows != NULL);
    assert(cJSON_GetArraySize(rows) == 1);

    cJSON *row = cJSON_GetArrayItem(rows, 0);
    cJSON *uid = cJSON_GetObjectItem(row, "user_id");
    cJSON *name = cJSON_GetObjectItem(row, "name");
    assert(uid && strcmp(uid->valuestring, "5") == 0);
    assert(name && strcmp(name->valuestring, "Healed") == 0);

    cJSON_Delete(rows);
    cwist_db_close(db);
    printf("  Passed.\n");
}

static void test_db_insert_healed_rejects_invalid(void) {
    printf("DB: insert_healed rejects completely unrecoverable JSON...\n");

    cwist_db *db = NULL;
    cwist_error_t err = cwist_db_open(&db, ":memory:");
    assert(err.error.err_i16 == 0);

    err = cwist_db_exec(db, "CREATE TABLE t (x INTEGER);");
    assert(err.error.err_i16 == 0);

    const char *garbage = "<<< not json at all >>>";
    err = cwist_db_insert_healed(db, "t", garbage, NULL, NULL);
    assert(err.error.err_i16 == -1);  /* must fail */

    cwist_db_close(db);
    printf("  Passed.\n");
}

static void test_db_insert_healed_escapes_identifiers(void) {
    printf("DB: insert_healed escapes quoted identifiers...\n");

    cwist_db *db = NULL;
    cwist_error_t err = cwist_db_open(&db, ":memory:");
    assert(cwist_error_is_ok(&err));
    err = cwist_db_exec(db, "CREATE TABLE users (x TEXT); CREATE TABLE audit (msg TEXT);");
    assert(cwist_error_is_ok(&err));

    const char *malicious =
        "{\"x\\\") VALUES ('pwned'); INSERT INTO audit VALUES ('injected'); --\":\"ignored\"}";
    err = cwist_db_insert_healed(db, "users", malicious, NULL, NULL);
    assert(!cwist_error_is_ok(&err));
    cwist_error_dispose(&err);
    err = cwist_db_insert_healed(db, "users\"); INSERT INTO audit VALUES ('table-injected'); --",
                                 "{\"x\":\"safe\"}", NULL, NULL);
    assert(!cwist_error_is_ok(&err));
    cwist_error_dispose(&err);

    cJSON *rows = NULL;
    err = cwist_db_query(db, "SELECT count(*) AS n FROM audit;", &rows);
    assert(cwist_error_is_ok(&err));
    assert(strcmp(cJSON_GetObjectItem(cJSON_GetArrayItem(rows, 0), "n")->valuestring, "0") == 0);
    cJSON_Delete(rows);

    err = cwist_db_exec(db, "CREATE TABLE quoted (\"odd\"\"name\" TEXT);");
    assert(cwist_error_is_ok(&err));
    err = cwist_db_insert_healed(db, "quoted", "{\"odd\\\"name\":\"ok\"}", NULL, NULL);
    assert(cwist_error_is_ok(&err));

    cwist_db_close(db);
    printf("  Passed.\n");
}

static void test_db_insert_healed_preserves_long_values(void) {
    printf("DB: insert_healed preserves long values...\n");

    cwist_db *db = NULL;
    cwist_error_t err = cwist_db_open(&db, ":memory:");
    assert(cwist_error_is_ok(&err));
    err = cwist_db_exec(db, "CREATE TABLE long_values (value TEXT, nested TEXT);");
    assert(cwist_error_is_ok(&err));

    char *large = malloc(5001);
    char *nested_text = malloc(1001);
    assert(large && nested_text);
    memset(large, 'x', 5000);
    memset(nested_text, 'n', 1000);
    large[5000] = nested_text[1000] = '\0';
    cJSON *input = cJSON_CreateObject();
    cJSON_AddStringToObject(input, "value", large);
    cJSON *nested = cJSON_AddObjectToObject(input, "nested");
    cJSON_AddStringToObject(nested, "text", nested_text);
    char *json = cJSON_PrintUnformatted(input);
    assert(json != NULL);
    err = cwist_db_insert_healed(db, "long_values", json, NULL, NULL);
    assert(cwist_error_is_ok(&err));

    cJSON *rows = NULL;
    err = cwist_db_query(db, "SELECT value, nested FROM long_values;", &rows);
    assert(cwist_error_is_ok(&err));
    cJSON *row = cJSON_GetArrayItem(rows, 0);
    const char *stored = cJSON_GetObjectItem(row, "value")->valuestring;
    const char *stored_nested = cJSON_GetObjectItem(row, "nested")->valuestring;
    assert(strlen(stored) == 5000 && memcmp(stored, large, 5000) == 0);
    assert(strstr(stored_nested, nested_text) != NULL);

    cJSON_Delete(rows);
    cJSON_Delete(input);
    free(json);
    free(large);
    free(nested_text);
    cwist_db_close(db);
    printf("  Passed.\n");
}

static void test_db_insert_healed_preserves_long_identifiers(void) {
    printf("DB: insert_healed preserves long identifiers...\n");

    cwist_db *db = NULL;
    cwist_error_t err = cwist_db_open(&db, ":memory:");
    assert(cwist_error_is_ok(&err));

    char column[129];
    memset(column, 'c', sizeof(column) - 1);
    column[sizeof(column) - 1] = '\0';
    char create_sql[256];
    char json[256];
    char query_sql[256];
    assert(snprintf(create_sql, sizeof(create_sql),
                    "CREATE TABLE long_identifiers (\"%s\" TEXT);", column) > 0);
    assert(snprintf(json, sizeof(json), "{\"%s\":\"ok\"}", column) > 0);
    assert(snprintf(query_sql, sizeof(query_sql), "SELECT \"%s\" AS value FROM long_identifiers;",
                    column) > 0);

    err = cwist_db_exec(db, create_sql);
    assert(cwist_error_is_ok(&err));
    err = cwist_db_insert_healed(db, "long_identifiers", json, NULL, NULL);
    assert(cwist_error_is_ok(&err));

    cJSON *rows = NULL;
    err = cwist_db_query(db, query_sql, &rows);
    assert(cwist_error_is_ok(&err));
    cJSON *row = cJSON_GetArrayItem(rows, 0);
    assert(strcmp(cJSON_GetObjectItem(row, "value")->valuestring, "ok") == 0);

    cJSON_Delete(rows);
    cwist_db_close(db);
    printf("  Passed.\n");
}

static void test_db_query_strict(void) {
    printf("DB: query_strict filters non-conforming rows...\n");

    cwist_db *db = NULL;
    cwist_error_t err = cwist_db_open(&db, ":memory:");
    assert(err.error.err_i16 == 0);

    err = cwist_db_exec(db, "CREATE TABLE users (user_id INTEGER, name TEXT);"
                            "INSERT INTO users VALUES (1, 'Alice');"
                            "INSERT INTO users VALUES (2, 'Bob');");
    assert(err.error.err_i16 == 0);

    /* Schema: user_id (INT, required) + name (STRING, required) */
    static const cwist_schema_field_t qfields[] = {
        {"user_id", {NULL}, CWIST_FIELD_INT, true},
        {"name", {NULL}, CWIST_FIELD_STRING, true},
    };
    static const cwist_schema_t qschema = {qfields, 2};

    cJSON *rows = NULL;
    /* SQLite returns numbers as strings via exec callback, so all fields will
     * be strings here — query_strict's Zod check on the raw result will flag
     * user_id as wrong type.  This test verifies the filtering logic runs.
     * Both rows are returned when no schema is given. */
    err = cwist_db_query(db, "SELECT user_id, name FROM users;", &rows);
    assert(err.error.err_i16 == 0);
    assert(cJSON_GetArraySize(rows) == 2);
    cJSON_Delete(rows);

    /* With strict schema (user_id must be INT), query_strict preserves SQLite
     * storage classes via sqlite3_prepare_v2()/sqlite3_column_type(), so both
     * rows pass validation with numeric user_id values. */
    cJSON *strict_rows = NULL;
    err = cwist_db_query_strict(db, "SELECT user_id, name FROM users;", &strict_rows, &qschema);
    assert(err.error.err_i16 == 0);
    assert(cJSON_GetArraySize(strict_rows) == 2);
    cJSON *first = cJSON_GetArrayItem(strict_rows, 0);
    assert(cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(first, "user_id")));
    cJSON_Delete(strict_rows);

    cwist_db_close(db);
    printf("  Passed.\n");
}

#ifdef CWIST_TEST_WRAP
static void test_db_query_strict_allocation_failures(void) {
    static const cwist_schema_field_t fields[] = {
        {"n", {NULL}, CWIST_FIELD_STRING, true},
    };
    static const cwist_schema_t schema = {fields, 1};
    cwist_db *db = NULL;
    cwist_error_t err = cwist_db_open(&db, ":memory:");
    assert(cwist_error_is_ok(&err));
    cJSON *rows = (cJSON *)1;
    fail_duplicate = 1;
    err = cwist_db_query_strict(db, "SELECT 'x' AS n", &rows, &schema);
    fail_duplicate = 0;
    assert(!cwist_error_is_ok(&err) && rows == NULL);
    cwist_error_dispose(&err);

    rows = (cJSON *)1;
    fail_array = 1;
    err = cwist_db_query_strict(db, "SELECT 'x' AS n", &rows, &schema);
    fail_array = 0;
    assert(!cwist_error_is_ok(&err) && rows == NULL);
    cwist_error_dispose(&err);
    cwist_db_close(db);
}
#endif

static void test_strict_json_and_schema_boundaries(void) {
    printf("Strict JSON and schema boundaries...\n");

    cwist_heal_result_t healed = cwist_json_heal("{} trailing", NULL);
    assert(healed.json == NULL);
    cwist_heal_result_free(&healed);

    static const cwist_schema_field_t fields[] = {
        {"n", {NULL}, CWIST_FIELD_INT, true},
    };
    static const cwist_schema_t schema = {fields, 1};
    assert(!cwist_zod_parse("{\"n\":1.5}", &schema, NULL).valid);
    assert(!cwist_zod_parse("{\"n\":1} trailing", &schema, NULL).valid);

    cwist_heal_config_t cfg = {.schema = &schema};
    healed = cwist_json_heal("{\"n\":\"nan\"}", &cfg);
    assert(healed.json != NULL && strstr(healed.json, "\"nan\"") != NULL);
    cwist_heal_result_free(&healed);

    char long_a[96], long_b[96], long_c[96], long_input[256];
    memset(long_a, 'a', sizeof(long_a) - 1);
    memset(long_b, 'a', sizeof(long_b) - 1);
    memset(long_c, 'a', sizeof(long_c) - 1);
    long_a[sizeof(long_a) - 1] = long_b[sizeof(long_b) - 1] = long_c[sizeof(long_c) - 1] = '\0';
    long_a[sizeof(long_a) - 2] = 'x';
    long_b[sizeof(long_b) - 2] = 'y';
    long_c[sizeof(long_c) - 2] = 'z';
    snprintf(long_input, sizeof(long_input), "{\"%s\":1,\"%s\":2}", long_a, long_b);
    cwist_schema_field_t long_fields[] = {
        {.name = long_c, .type = CWIST_FIELD_INT, .required = false},
    };
    cwist_schema_t long_schema = {long_fields, 1};
    cwist_heal_config_t long_cfg = {.schema = &long_schema};
    healed = cwist_json_heal(long_input, &long_cfg);
    assert(healed.json != NULL && !healed.healed);
    cwist_heal_result_free(&healed);

    cwist_db *db = NULL;
    cwist_error_t err = cwist_db_open(&db, ":memory:");
    assert(cwist_error_is_ok(&err));
    cJSON *stale = (cJSON *)1;
    err = cwist_db_query_strict(db, "not sql", &stale, &schema);
    assert(!cwist_error_is_ok(&err) && stale == NULL);
    cwist_error_dispose(&err);
    err = cwist_db_query_strict(db, "SELECT 1 AS n", NULL, &schema);
    assert(!cwist_error_is_ok(&err));
    cwist_error_dispose(&err);
    cwist_db_close(db);
    printf("  Passed.\n");
}

static void test_schema_alignment_boundaries(void) {
    cJSON *obj = cJSON_Parse("{\"n\":\"\",\"b\":2}");
    assert(obj != NULL);
    static const cwist_schema_field_t fields[] = {
        {"n", {NULL}, CWIST_FIELD_INT, true},
        {"b", {NULL}, CWIST_FIELD_BOOL, true},
    };
    static const cwist_schema_t schema = {fields, 2};
    assert(cwist_json_schema_align(obj, &schema, NULL, 0) == 0);
    assert(strcmp(cJSON_GetObjectItem(obj, "n")->valuestring, "") == 0);
    assert(cJSON_GetObjectItem(obj, "b")->valuedouble == 2.0);
    cJSON_Delete(obj);

    obj = cJSON_Parse("{\"n\":\"1.5\"}");
    assert(obj != NULL);
    static const cwist_schema_field_t int_fields[] = {
        {"n", {NULL}, CWIST_FIELD_INT, true},
    };
    static const cwist_schema_t int_schema = {int_fields, 1};
    assert(cwist_json_schema_align(obj, &int_schema, NULL, 0) == 0);
    assert(strcmp(cJSON_GetObjectItem(obj, "n")->valuestring, "1.5") == 0);
    cJSON_Delete(obj);

    cwist_schema_t missing = {.fields = NULL, .field_count = 1};
    obj = cJSON_CreateObject();
    assert(cwist_json_schema_align(obj, &missing, NULL, 0) == -1);
    cwist_schema_field_t unnamed[] = {{.name = NULL, .type = CWIST_FIELD_INT}};
    cwist_schema_t bad_name = {.fields = unnamed, .field_count = 1};
    assert(cwist_json_schema_align(obj, &bad_name, NULL, 0) == -1);
    cwist_schema_t negative = {.fields = unnamed, .field_count = -1};
    assert(cwist_json_schema_align(obj, &negative, NULL, 0) == -1);
    cJSON_Delete(obj);
}

#ifdef CWIST_TEST_WRAP
static void test_schema_allocation_failures(void) {
    static const cwist_schema_field_t fields[] = {
        {"n", {"alias", NULL}, CWIST_FIELD_INT, true},
    };
    static const cwist_schema_t schema = {fields, 1};
    cJSON *obj = cJSON_Parse("{\"alias\":42}");
    fail_add = 1;
    assert(cwist_json_schema_align(obj, &schema, NULL, 0) == 0);
    fail_add = 0;
    assert(cJSON_GetObjectItem(obj, "alias") != NULL);
    assert(cJSON_GetObjectItem(obj, "n") == NULL);
    cJSON_Delete(obj);

    obj = cJSON_Parse("{\"n\":\"42\"}");
    fail_replace = 1;
    assert(cwist_json_schema_align(obj, &schema, NULL, 0) == 0);
    fail_replace = 0;
    assert(cJSON_IsString(cJSON_GetObjectItem(obj, "n")));
    cJSON_Delete(obj);

    char input[201];
    memset(input, '{', sizeof(input) - 1);
    input[sizeof(input) - 1] = '\0';
    fail_realloc = 1;
    cwist_heal_result_t healed = cwist_json_heal(input, NULL);
    fail_realloc = 0;
    assert(healed.json == NULL);
    cwist_heal_result_free(&healed);
}
#endif

static void test_zod_rejects_invalid_schema(void) {
    cwist_schema_t missing = {.fields = NULL, .field_count = 1};
    assert(!cwist_zod_parse("{\"n\":1}", &missing, NULL).valid);
    cwist_schema_field_t unnamed[] = {{.name = NULL, .type = CWIST_FIELD_INT, .required = true}};
    cwist_schema_t bad_name = {.fields = unnamed, .field_count = 1};
    assert(!cwist_zod_parse("{\"n\":1}", &bad_name, NULL).valid);
    cwist_schema_t negative = {.fields = unnamed, .field_count = -1};
    assert(!cwist_zod_parse("{\"n\":1}", &negative, NULL).valid);
}

static void test_zod_and_heal_nul_precision(void) {
    static const cwist_schema_field_t fields[] = {
        {"n", {NULL}, CWIST_FIELD_INT, true},
    };
    static const cwist_schema_t schema = {fields, 1};
    assert(!cwist_zod_parse("{\"n\":9007199254740992}", &schema, NULL).valid);
    assert(!cwist_zod_parse("{\"n\":9223372036854775807}", &schema, NULL).valid);
    cwist_heal_config_t cfg = {.schema = &schema};
    cwist_heal_result_t healed = cwist_json_heal("{\"n\":\"123\\u0000junk\"}", &cfg);
    assert(!healed.healed);
    cwist_heal_result_free(&healed);

    static const cwist_schema_field_t str_fields[] = {
        {"name", {NULL}, CWIST_FIELD_STRING, true},
    };
    static const cwist_schema_t str_schema = {str_fields, 1};
    cJSON *out = NULL;
    cwist_zod_result_t r_neg =
        cwist_zod_parse("{\"name\":\"prefix\\u0000suffix\"}", &str_schema, &out);
    assert(!r_neg.valid);
    assert(r_neg.error_count > 0);
    assert(out == NULL);

    assert(!cwist_zod_parse("{\"name\\u0000key\":\"value\"}", &str_schema, NULL).valid);

    out = NULL;
    cwist_zod_result_t r_pos =
        cwist_zod_parse("{\"name\":\"prefix\\\\u0000suffix\"}", &str_schema, &out);
    assert(r_pos.valid);
    assert(r_pos.error_count == 0);
    assert(out != NULL);
    cJSON_Delete(out);
}

/* ==========================================================================
 * main
 * ======================================================================== */

static void test_l1_consecutive_trailing_commas(void) {
    printf("L1: consecutive trailing commas...\n");
    const char *cases[] = {"[1,,]", "[1, , , ]", "{\"a\":1,,}", "{\"a\":[1,2,,],}"};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        cwist_heal_result_t r = cwist_json_heal(cases[i], NULL);
        assert(r.json != NULL && r.healed && r.level == 1);
        cJSON *parsed = cJSON_Parse(r.json);
        assert(parsed != NULL);
        cJSON_Delete(parsed);
        cwist_heal_result_free(&r);
    }
    printf("  Passed.\n");
}

static void test_zod_rejects_duplicate_keys(void) {
    printf("Zod: duplicate JSON object keys are rejected...\n");

    const char *dup_raw = "{\"user_id\":1,\"name\":\"ok\",\"name\":123}";
    cJSON *out = NULL;
    cwist_zod_result_t r = cwist_zod_parse(dup_raw, &s_schema, &out);
    assert(r.valid == false);
    assert(r.error_count > 0);
    assert(out == NULL);

    /* Duplicate key on an undeclared field is also rejected. */
    const char *dup_extra = "{\"user_id\":1,\"name\":\"ok\",\"extra\":1,\"extra\":2}";
    r = cwist_zod_parse(dup_extra, &s_schema, &out);
    assert(r.valid == false);
    assert(out == NULL);

    /* cwist_db_insert_healed rejects duplicate keys both with and without schema. */
    cwist_db *db = NULL;
    cwist_error_t err = cwist_db_open(&db, ":memory:");
    assert(cwist_error_is_ok(&err));
    err = cwist_db_exec(db, "CREATE TABLE users (user_id INTEGER, name TEXT);");
    assert(cwist_error_is_ok(&err));

    err = cwist_db_insert_healed(db, "users", dup_raw, &s_schema, NULL);
    assert(!cwist_error_is_ok(&err));
    cwist_error_dispose(&err);

    err = cwist_db_insert_healed(db, "users", dup_raw, NULL, NULL);
    assert(!cwist_error_is_ok(&err));
    cwist_error_dispose(&err);

    cwist_db_close(db);
    printf("  Passed.\n");
}

static void test_db_roundtrip_bool_object_array(void) {
    printf("DB: insert_healed -> query_strict round-trip for BOOL/OBJECT/ARRAY...\n");

    static const cwist_schema_field_t rt_fields[] = {
        {"id", {NULL}, CWIST_FIELD_INT, true},
        {"active", {NULL}, CWIST_FIELD_BOOL, true},
        {"meta", {NULL}, CWIST_FIELD_OBJECT, true},
        {"tags", {NULL}, CWIST_FIELD_ARRAY, true},
    };
    static const cwist_schema_t rt_schema = {rt_fields, 4};

    cwist_db *db = NULL;
    cwist_error_t err = cwist_db_open(&db, ":memory:");
    assert(cwist_error_is_ok(&err));

    err = cwist_db_exec(db, "CREATE TABLE items (id INTEGER, active INTEGER, meta TEXT, tags TEXT);");
    assert(cwist_error_is_ok(&err));

    err = cwist_db_insert_healed(
        db, "items",
        "{\"id\":1,\"active\":true,\"meta\":{\"role\":\"admin\"},\"tags\":[\"a\",\"b\"]}",
        &rt_schema, NULL);
    assert(cwist_error_is_ok(&err));

    err = cwist_db_insert_healed(
        db, "items",
        "{\"id\":2,\"active\":false,\"meta\":{\"role\":\"user\"},\"tags\":[]}",
        &rt_schema, NULL);
    assert(cwist_error_is_ok(&err));

    /* Corrupt rows must still be filtered out by query_strict. */
    err = cwist_db_exec(db, "INSERT INTO items VALUES (3, 2, '{\"k\":1}', '[]');"
                            "INSERT INTO items VALUES (4, 1, 'not-json', '[]');"
                            "INSERT INTO items VALUES (5, 1, '[1,2]', '[]');"
                            "INSERT INTO items VALUES (6, 1, '{}', '{\"not\":\"array\"}');");
    assert(cwist_error_is_ok(&err));

    cJSON *rows = NULL;
    err = cwist_db_query_strict(db, "SELECT id, active, meta, tags FROM items ORDER BY id;",
                                &rows, &rt_schema);
    assert(cwist_error_is_ok(&err));
    assert(rows != NULL);
    assert(cJSON_GetArraySize(rows) == 2);

    cJSON *r0 = cJSON_GetArrayItem(rows, 0);
    assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r0, "active")));
    cJSON *meta0 = cJSON_GetObjectItemCaseSensitive(r0, "meta");
    assert(cJSON_IsObject(meta0));
    assert(strcmp(cJSON_GetObjectItemCaseSensitive(meta0, "role")->valuestring, "admin") == 0);
    cJSON *tags0 = cJSON_GetObjectItemCaseSensitive(r0, "tags");
    assert(cJSON_IsArray(tags0) && cJSON_GetArraySize(tags0) == 2);

    cJSON *r1 = cJSON_GetArrayItem(rows, 1);
    assert(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(r1, "active")));
    assert(cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(r1, "meta")));
    assert(cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(r1, "tags")));

    cJSON_Delete(rows);
    cwist_db_close(db);
    printf("  Passed.\n");
}

int main(void) {
    printf("=== L1 Syntax Healing ===\n");
    test_l1_already_valid();
    test_l1_trailing_comma();
    test_l1_consecutive_trailing_commas();
    test_l1_string_with_comma_and_closer();
    test_l1_missing_closers();
    test_l1_missing_closers_with_trailing_comma();
    test_l1_line_comment();
    test_l1_bom();

    printf("\n=== L2 Schema Alignment ===\n");
    test_l2_field_rename();
    test_l2_type_coercion_str_to_int();
    test_l2_type_coercion_str_to_bool();
    test_l2_fuzzy_match();

    printf("\n=== L3 SLLM Callback ===\n");
    test_l3_sllm_callback();

    printf("\n=== Threshold Enforcement ===\n");
    test_threshold_rejects_low_confidence();

    printf("\n=== Zod Strict Validation ===\n");
    test_zod_valid_object();
    test_zod_missing_required();
    test_zod_wrong_type();
    test_zod_invalid_json_syntax();
    test_schema_alignment_boundaries();
#ifdef CWIST_TEST_WRAP
    test_schema_allocation_failures();
#endif
    test_zod_rejects_invalid_schema();
    test_zod_and_heal_nul_precision();
    test_zod_rejects_duplicate_keys();

    printf("\n=== DB Integration ===\n");
    test_db_insert_healed();
    test_db_insert_healed_rejects_invalid();
    test_db_insert_healed_escapes_identifiers();
    test_db_insert_healed_preserves_long_values();
    test_db_insert_healed_preserves_long_identifiers();
    test_db_query_strict();
    test_db_roundtrip_bool_object_array();
#ifdef CWIST_TEST_WRAP
    test_db_query_strict_allocation_failures();
#endif
    test_strict_json_and_schema_boundaries();

    printf("\nAll json_heal / zod / DB tests passed!\n");
    return 0;
}
