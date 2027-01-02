/**
 * @file schema.c
 * @brief JSON validation and repair.
 */
#include "util.h"

static const napi_type_tag TAG_SCHEMA = {0xd105fe07fbd074daULL, 0x1d1c82b13e6dc91bULL};

typedef struct js_schema {
    cwist_schema_t schema;
    uint32_t count;
    cwist_schema_field_t fields[]; /* Owns the names and aliases. */
} js_schema;

static void schema_free(js_schema *s) {
    for (uint32_t i = 0; s && i < s->count; i++) {
        free((char *)s->fields[i].name);
        for (int a = 0; a < CWIST_SCHEMA_MAX_ALIASES; a++) free((char *)s->fields[i].aliases[a]);
    }
    free(s);
}

static void schema_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    schema_free((js_schema *)data);
}

/* Fill @p field from [type, required, name, alias, ...]. */
static bool read_field(napi_env env, napi_value item, cwist_schema_field_t *field) {
    uint32_t length = 0;
    int32_t type = 0;
    napi_value value;
    if (napi_get_array_length(env, item, &length) != napi_ok || length < 3 ||
        length > 3 + CWIST_SCHEMA_MAX_ALIASES ||
        napi_get_element(env, item, 0, &value) != napi_ok ||
        napi_get_value_int32(env, value, &type) != napi_ok ||
        napi_get_element(env, item, 1, &value) != napi_ok ||
        napi_get_value_bool(env, value, &field->required) != napi_ok) {
        return false;
    }
    field->type = (cwist_field_type_t)type;
    for (uint32_t i = 2; i < length; i++) {
        if (napi_get_element(env, item, i, &value) != napi_ok) return false;
        char *text = get_text(env, value);
        if (!text) return false;
        if (i == 2) {
            field->name = text;
        } else {
            field->aliases[i - 3] = text;
        }
    }
    return true;
}

/* createSchema([[type, required, name, alias, ...], ...]) -> handle */
static napi_value create_schema(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle = NULL;
    uint32_t count = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_array_length(env, argv[0], &count));
    js_schema *s = calloc(1, sizeof(*s) + count * sizeof(s->fields[0]));
    if (!s) return throw_error(env, "cwist: out of memory");
    s->count = count;
    s->schema = (cwist_schema_t){s->fields, (int)count};
    for (uint32_t i = 0; i < count; i++) {
        napi_value item;
        if (napi_get_element(env, argv[0], i, &item) != napi_ok ||
            !read_field(env, item, &s->fields[i])) {
            schema_free(s);
            return throw_error(env, "cwist: cannot read the schema");
        }
    }
    if (make_handle(env, s, schema_finalize, &TAG_SCHEMA, &handle) != napi_ok) {
        schema_free(s);
        return throw_error(env, "cwist: cannot create a handle");
    }
    return handle;
}

/* checkSchema(schema, json) -> [field, message, field, message, ...] */
static napi_value check_schema(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_schema *s = get_handle(env, argv[0], &TAG_SCHEMA);
    char *json = s ? get_text(env, argv[1]) : NULL;
    if (!json) return NULL;
    cwist_zod_result_t result = cwist_zod_parse(json, &s->schema, NULL);
    free(json);
    NAPI_OK(env, napi_create_array(env, &out));
    for (int i = 0; i < result.error_count; i++) {
        napi_value field, message;
        const cwist_zod_error_t *e = &result.errors[i];
        NAPI_OK(env, napi_create_string_utf8(env, e->field, NAPI_AUTO_LENGTH, &field));
        NAPI_OK(env, napi_create_string_utf8(env, e->message, NAPI_AUTO_LENGTH, &message));
        NAPI_OK(env, napi_set_element(env, out, (uint32_t)i * 2, field));
        NAPI_OK(env, napi_set_element(env, out, (uint32_t)i * 2 + 1, message));
    }
    return out;
}

/* healJson(schema, text) -> [json or null, changed, log] */
static napi_value heal_json(napi_env env, napi_callback_info info) {
    napi_value argv[2], out, json, changed, log;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_schema *s = get_handle(env, argv[0], &TAG_SCHEMA);
    char *text = s ? get_text(env, argv[1]) : NULL;
    if (!text) return NULL;
    const cwist_heal_config_t config = {.schema = &s->schema};
    cwist_heal_result_t result = cwist_json_heal(text, &config);
    free(text);
    bool ok = (result.json ? napi_create_string_utf8(env, result.json, NAPI_AUTO_LENGTH, &json)
                           : napi_get_null(env, &json)) == napi_ok &&
              napi_get_boolean(env, result.healed, &changed) == napi_ok &&
              napi_create_string_utf8(env, result.log, NAPI_AUTO_LENGTH, &log) == napi_ok &&
              napi_create_array_with_length(env, 3, &out) == napi_ok &&
              napi_set_element(env, out, 0, json) == napi_ok &&
              napi_set_element(env, out, 1, changed) == napi_ok &&
              napi_set_element(env, out, 2, log) == napi_ok;
    cwist_heal_result_free(&result);
    return ok ? out : throw_error(env, "cwist: cannot return the repaired JSON");
}

bool register_schema(napi_env env, napi_value exports) {
    const napi_property_descriptor functions[] = {
        {"createSchema", NULL, create_schema, NULL, NULL, NULL, napi_enumerable, NULL},
        {"checkSchema", NULL, check_schema, NULL, NULL, NULL, napi_enumerable, NULL},
        {"healJson", NULL, heal_json, NULL, NULL, NULL, napi_enumerable, NULL},
    };
    return define_functions(env, exports, functions, sizeof(functions) / sizeof(functions[0]));
}
