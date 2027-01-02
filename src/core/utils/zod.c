#include <cwist/core/utils/zod.h>
#include <cwist/core/mem/alloc.h>
#include "zod_internal.h"
#include "number_internal.h"
#include "json_internal.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * @file zod.c
 * @brief Lightweight schema validation helpers for cJSON payloads.
 */

/**
 * @brief Convert an enum field type into the human-readable validation label.
 * @param t Schema field type to stringify.
 * @return Static string describing the expected JSON type.
 */
static const char *field_type_name(cwist_field_type_t t) {
    switch (t) {
        case CWIST_FIELD_STRING: return "string";
        case CWIST_FIELD_INT: return "int";
        case CWIST_FIELD_FLOAT: return "float";
        case CWIST_FIELD_BOOL: return "bool";
        case CWIST_FIELD_OBJECT: return "object";
        case CWIST_FIELD_ARRAY: return "array";
        default: return "unknown";
    }
}

/**
 * @brief Check whether a cJSON item matches the requested schema type.
 * @param item JSON node being validated.
 * @param t Expected CWIST field type.
 * @return true when the node satisfies the schema type.
 */
static bool type_matches(const cJSON *item, cwist_field_type_t t) {
    switch (t) {
        case CWIST_FIELD_STRING: return cJSON_IsString(item);
        case CWIST_FIELD_INT:
            if (!cJSON_IsNumber(item) || !cwist_number_double_is_finite(item->valuedouble))
                return false;
            double intpart;
            return modf(item->valuedouble, &intpart) == 0.0 &&
                   item->valuedouble >= -9007199254740991.0 &&
                   item->valuedouble <= 9007199254740991.0;
        case CWIST_FIELD_FLOAT:
            return cJSON_IsNumber(item) && cwist_number_double_is_finite(item->valuedouble);
        case CWIST_FIELD_BOOL: return cJSON_IsBool(item);
        case CWIST_FIELD_OBJECT: return cJSON_IsObject(item);
        case CWIST_FIELD_ARRAY: return cJSON_IsArray(item);
        default: return false;
    }
}

/**
 * @brief Append one validation error to the result accumulator.
 * @param r Validation result being populated.
 * @param field Field name associated with the error.
 * @param msg Human-readable validation message.
 */
static void add_error(cwist_zod_result_t *r, const char *field, const char *msg) {
    if (r->error_count >= CWIST_ZOD_MAX_ERRORS) return;
    cwist_zod_error_t *e = &r->errors[r->error_count++];
    snprintf(e->field, CWIST_ZOD_FIELD_MAX, "%s", field);
    snprintf(e->message, CWIST_ZOD_MSG_MAX, "%s", msg);
    r->valid = false;
}

static int zod_key_compare(const void *a, const void *b) {
    const char *const *left = (const char *const *)a;
    const char *const *right = (const char *const *)b;
    return strcmp(*left, *right);
}

#ifndef CWIST_ZOD_MAX_JSON_DEPTH
#define CWIST_ZOD_MAX_JSON_DEPTH 64
#endif

static void check_duplicate_keys_depth(const cJSON *node, cwist_zod_result_t *r, size_t depth) {
    if (!node || r->error_count >= CWIST_ZOD_MAX_ERRORS) return;
    if (depth > CWIST_ZOD_MAX_JSON_DEPTH) {
        add_error(r, "(root)", "JSON nesting depth exceeded");
        return;
    }
    if (cJSON_IsArray(node)) {
        for (const cJSON *item = node->child; item != NULL; item = item->next) {
            if (cJSON_IsObject(item) || cJSON_IsArray(item)) {
                check_duplicate_keys_depth(item, r, depth + 1);
                if (r->error_count >= CWIST_ZOD_MAX_ERRORS) return;
            }
        }
        return;
    }
    if (!cJSON_IsObject(node)) return;

    size_t count = 0;
    for (const cJSON *item = node->child; item != NULL; item = item->next) {
        if (!item->string) {
            add_error(r, "(root)", "object member has null key");
            if (r->error_count >= CWIST_ZOD_MAX_ERRORS) return;
            continue;
        }
        count++;
    }
    if (count >= 2) {
        if (count > SIZE_MAX / sizeof(const char *)) {
            add_error(r, "(root)", "too many object members");
            return;
        }
        const char **keys = (const char **)cwist_alloc(count * sizeof(*keys));
        if (!keys) {
            add_error(r, "(root)", "out of memory while checking duplicate keys");
            return;
        }
        size_t index = 0;
        for (const cJSON *item = node->child; item != NULL; item = item->next) {
            if (item->string) keys[index++] = item->string;
        }
        qsort(keys, count, sizeof(*keys), zod_key_compare);
        for (size_t i = 1; i < count; i++) {
            if (strcmp(keys[i - 1], keys[i]) == 0 &&
                (i == 1 || strcmp(keys[i - 2], keys[i]) != 0)) {
                char msg[CWIST_ZOD_MSG_MAX];
                snprintf(msg, sizeof(msg), "duplicate field '%s'", keys[i]);
                add_error(r, keys[i], msg);
                if (r->error_count >= CWIST_ZOD_MAX_ERRORS) break;
            }
        }
        cwist_free(keys);
    }
    if (r->error_count < CWIST_ZOD_MAX_ERRORS) {
        for (const cJSON *item = node->child; item != NULL; item = item->next) {
            if (cJSON_IsObject(item) || cJSON_IsArray(item)) {
                check_duplicate_keys_depth(item, r, depth + 1);
                if (r->error_count >= CWIST_ZOD_MAX_ERRORS) return;
            }
        }
    }
}

static void check_duplicate_keys(const cJSON *json, cwist_zod_result_t *r) {
    check_duplicate_keys_depth(json, r, 0);
}

/**
 * @brief Validate a parsed JSON object against a flat CWIST schema.
 * @param json Parsed JSON object to inspect.
 * @param schema Expected field list and type requirements.
 * @return Validation result containing success flag and collected errors.
 */
cwist_zod_result_t cwist_zod_validate(const cJSON *json, const cwist_schema_t *schema) {
    cwist_zod_result_t r;
    memset(&r, 0, sizeof(r));
    r.valid = true;

    if (!json || !schema) {
        add_error(&r, "(root)", "null json or schema pointer");
        return r;
    }

    if (!cJSON_IsObject(json)) {
        add_error(&r, "(root)", "expected a JSON object at root");
        return r;
    }
    if (schema->field_count < 0 || (schema->field_count > 0 && !schema->fields)) {
        add_error(&r, "(schema)", "invalid field array");
        return r;
    }

    check_duplicate_keys(json, &r);

    for (int fi = 0; fi < schema->field_count; fi++) {
        const cwist_schema_field_t *fd = &schema->fields[fi];
        if (!fd->name || !fd->name[0]) {
            add_error(&r, "(schema)", "field name is missing");
            return r;
        }
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, fd->name);

        /* Missing field */
        if (!item) {
            if (fd->required) {
                char msg[CWIST_ZOD_MSG_MAX];
                snprintf(msg, sizeof(msg), "required field '%s' is missing", fd->name);
                add_error(&r, fd->name, msg);
            }
            continue;
        }

        /* Wrong type */
        if (!type_matches(item, fd->type)) {
            char msg[CWIST_ZOD_MSG_MAX];
            snprintf(msg, sizeof(msg), "expected type '%s'", field_type_name(fd->type));
            add_error(&r, fd->name, msg);
        }
    }

    return r;
}

/**
 * @brief Validate a JSON object against a schema and reject undeclared properties.
 * @param json Parsed JSON object to inspect.
 * @param schema Expected field list and type requirements.
 * @return Validation result containing success flag and collected errors.
 */
cwist_zod_result_t cwist_zod_validate_strict(const cJSON *json, const cwist_schema_t *schema) {
    cwist_zod_result_t r = cwist_zod_validate(json, schema);
    if (!r.valid) return r;

    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, json) {
        if (!item->string) {
            add_error(&r, "(root)", "object member has null key");
            continue;
        }
        bool allowed = false;
        for (int fi = 0; fi < schema->field_count; fi++) {
            if (strcmp(item->string, schema->fields[fi].name) == 0) {
                allowed = true;
                break;
            }
        }
        if (!allowed) {
            char msg[CWIST_ZOD_MSG_MAX];
            snprintf(msg, sizeof(msg), "unexpected field '%s'", item->string);
            add_error(&r, item->string, msg);
        }
    }

    return r;
}

/**
 * @brief Parse raw JSON text and validate it against a CWIST schema.
 * @param raw Raw JSON text to parse.
 * @param schema Expected field list and type requirements.
 * @param out Optional output pointer that receives the parsed cJSON object on success.
 * @return Validation result containing success flag and collected errors.
 */
cwist_zod_result_t cwist_zod_parse(const char *raw, const cwist_schema_t *schema, cJSON **out) {
    cwist_zod_result_t r;
    memset(&r, 0, sizeof(r));
    r.valid = false;

    if (out) *out = NULL;

    if (!raw) {
        add_error(&r, "(root)", "null input string");
        return r;
    }

    if (cwist_json_has_nul_escape(raw)) {
        add_error(&r, "(root)", "embedded NUL is not allowed");
        return r;
    }

    cJSON *parsed = cJSON_ParseWithOpts(raw, NULL, true);
    if (!parsed) {
        add_error(&r, "(root)", "JSON parse error: invalid syntax");
        return r;
    }

    r = cwist_zod_validate(parsed, schema);
    if (r.valid) {
        if (out)
            *out = parsed;
        else
            cJSON_Delete(parsed);
    } else {
        cJSON_Delete(parsed);
    }
    return r;
}

/**
 * @brief Print validation errors to stderr using the built-in ZOD-like format.
 * @param r Validation result to print.
 */
void cwist_zod_print_errors(const cwist_zod_result_t *r) {
    if (!r) return;
    for (int i = 0; i < r->error_count; i++) {
        fprintf(stderr, "[ZOD] %s: %s\n", r->errors[i].field, r->errors[i].message);
    }
}
