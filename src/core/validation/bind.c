/**
 * @file bind.c
 * @brief Implementation of declarative schema validation and binding.
 */

#include <cwist/core/validation/bind.h>
#include "../utils/number_internal.h"
#include "../utils/json_internal.h"
#include <cwist/core/mem/alloc.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <math.h>
#include <ctype.h>

/* -------------------------------------------------------------------------
 * Internal helpers
 * ---------------------------------------------------------------------- */

/**
 * @brief Append one error to the result accumulator.
 */
static void bind_add_error(cwist_bind_result_t *r, const char *key, const char *msg) {
    if (!r) return;
    r->ok = false;
    if (r->error_count >= CWIST_BIND_MAX_ERRORS) return;
    cwist_bind_error_t *e = &r->errors[r->error_count++];
    snprintf(e->key, sizeof(e->key), "%s", key ? key : "(unknown)");
    snprintf(e->message, sizeof(e->message), "%s", msg ? msg : "validation failed");
}

/**
 * @brief Simplified RFC 5322 email check.
 * Looks for: local@domain.tld with sane length limits.
 */
static bool is_email_like(const char *s, size_t len) {
    if (!s || len < 5 || len > 254) return false;
    size_t at = len;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '@') {
            if (at != len) return false;
            at = i;
        }
    }
    if (at == 0 || at >= len - 3 || at > 64) return false;

    bool local_dot = false;
    for (size_t i = 0; i < at; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '.') {
            if (i == 0 || local_dot) return false;
            local_dot = true;
        } else {
            local_dot = false;
            if (!(isalnum(c) || strchr("!#$%&'*+/=?^_`{|}~-", c))) return false;
        }
    }
    if (local_dot) return false;

    bool have_dot = false;
    size_t label_start = at + 1;
    for (size_t i = label_start; i <= len; i++) {
        if (i != len && s[i] != '.') continue;
        size_t label_len = i - label_start;
        if (label_len == 0 || label_len > 63 || !isalnum((unsigned char)s[label_start]) ||
            !isalnum((unsigned char)s[i - 1]))
            return false;
        for (size_t j = label_start + 1; j + 1 < i; j++) {
            unsigned char c = (unsigned char)s[j];
            if (!isalnum(c) && c != '-') return false;
        }
        if (i != len) have_dot = true;
        label_start = i + 1;
    }
    return have_dot;
}

static bool utf8_length(const char *s, size_t len, size_t *count) {
    size_t i = 0;
    *count = 0;
    while (i < len) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            i++;
        } else {
            size_t n;
            uint32_t cp;
            uint32_t min;
            if (c >= 0xc2 && c <= 0xdf) {
                n = 2;
                cp = c & 0x1f;
                min = 0x80;
            } else if (c >= 0xe0 && c <= 0xef) {
                n = 3;
                cp = c & 0x0f;
                min = 0x800;
            } else if (c >= 0xf0 && c <= 0xf4) {
                n = 4;
                cp = c & 0x07;
                min = 0x10000;
            } else {
                return false;
            }
            if (i + n > len) return false;
            for (size_t j = 1; j < n; j++) {
                unsigned char next = (unsigned char)s[i + j];
                if ((next & 0xc0) != 0x80) return false;
                cp = (cp << 6) | (next & 0x3f);
            }
            if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) return false;
            i += n;
        }
        (*count)++;
    }
    return true;
}

/**
 * @brief Run a single rule against a string value.
 * @return true when the rule passes.
 */
static bool check_rule(const cwist_bind_rule_t *rule, const char *value, size_t len,
                       cwist_bind_result_t *r, const char *key) {
    char buf[CWIST_BIND_MSG_MAX];

    switch (rule->type) {
        case CWIST_BIND_RULE_REQUIRED:
            if (!value || len == 0) {
                snprintf(buf, sizeof(buf), "%s",
                         rule->error_message ? rule->error_message : "field is required");
                bind_add_error(r, key, buf);
                return false;
            }
            break;

        case CWIST_BIND_RULE_MIN_LEN: {
            size_t char_len = 0;
            if (!value || !utf8_length(value, len, &char_len) || char_len < rule->u.min_len) {
                snprintf(buf, sizeof(buf), "%s: minimum length is %zu",
                         rule->error_message ? rule->error_message : "too short", rule->u.min_len);
                bind_add_error(r, key, buf);
                return false;
            }
            break;
        }

        case CWIST_BIND_RULE_MAX_LEN: {
            size_t char_len = 0;
            if (value && (!utf8_length(value, len, &char_len) || char_len > rule->u.max_len)) {
                snprintf(buf, sizeof(buf), "%s: maximum length is %zu",
                         rule->error_message ? rule->error_message : "too long", rule->u.max_len);
                bind_add_error(r, key, buf);
                return false;
            }
            break;
        }

        case CWIST_BIND_RULE_MIN_VAL: {
            char *end = NULL;
            long double v = 0.0L;
            if (value && *value) {
                errno = 0;
                v = strtold(value, &end);
            }
            if (!value || !end || end == value || *end != '\0' || errno == ERANGE ||
                !cwist_number_long_double_is_finite(v) || v < rule->u.min_val) {
                snprintf(buf, sizeof(buf), "%s: minimum value is %Lg",
                         rule->error_message ? rule->error_message : "value too small",
                         rule->u.min_val);
                bind_add_error(r, key, buf);
                return false;
            }
            break;
        }

        case CWIST_BIND_RULE_MAX_VAL: {
            char *end = NULL;
            long double v = 0.0L;
            if (value && *value) {
                errno = 0;
                v = strtold(value, &end);
            }
            if (!value || !end || end == value || *end != '\0' || errno == ERANGE ||
                !cwist_number_long_double_is_finite(v) || v > rule->u.max_val) {
                snprintf(buf, sizeof(buf), "%s: maximum value is %Lg",
                         rule->error_message ? rule->error_message : "value too large",
                         rule->u.max_val);
                bind_add_error(r, key, buf);
                return false;
            }
            break;
        }

        case CWIST_BIND_RULE_REGEX: {
            if (!value) {
                bind_add_error(r, key, "missing value for regex check");
                return false;
            }
            if (!rule->u.pattern) {
                bind_add_error(r, key, "invalid regex pattern");
                return false;
            }
            regex_t re;
            int rc = regcomp(&re, rule->u.pattern, REG_EXTENDED);
            if (rc != 0) {
                bind_add_error(r, key, "invalid regex pattern");
                return false;
            }
            regmatch_t match;
            rc = regexec(&re, value, 1, &match, 0);
            regfree(&re);
            if (rc != 0 || match.rm_so != 0 || (size_t)match.rm_eo != len) {
                snprintf(buf, sizeof(buf), "%s",
                         rule->error_message ? rule->error_message
                                             : "value does not match pattern");
                bind_add_error(r, key, buf);
                return false;
            }
            break;
        }

        case CWIST_BIND_RULE_EMAIL:
            if (!value || !is_email_like(value, len)) {
                snprintf(buf, sizeof(buf), "%s",
                         rule->error_message ? rule->error_message : "invalid email format");
                bind_add_error(r, key, buf);
                return false;
            }
            break;

        case CWIST_BIND_RULE_CUSTOM:
            if (!rule->u.custom.fn || !value ||
                !rule->u.custom.fn(value, len, rule->u.custom.ctx)) {
                snprintf(buf, sizeof(buf), "%s",
                         rule->error_message ? rule->error_message : "custom validation failed");
                bind_add_error(r, key, buf);
                return false;
            }
            break;

        default: break;
    }
    return true;
}

/**
 * @brief Run all rules for a field against a string value.
 *
 * A NULL @p value (the key is absent, or JSON null) is checked only by
 * CWIST_BIND_RULE_REQUIRED; every other rule is skipped for it.
 */
static bool run_rules(const cwist_bind_field_t *f, const char *value, size_t len,
                      cwist_bind_result_t *r) {
    if (!f->rules) {
        if (f->rule_count > 0) {
            bind_add_error(r, f->json_key, "rule list is missing");
            return false;
        }
        return true;
    }
    bool all_ok = true;
    bool terminated = false;
    size_t limit = f->rule_count > 0 && f->rule_count < CWIST_BIND_MAX_ERRORS
                       ? f->rule_count
                       : CWIST_BIND_MAX_ERRORS;
    for (size_t i = 0; i < limit; ++i) {
        if (f->rules[i].type == (cwist_bind_rule_type_t)-1) {
            terminated = true;
            break;
        }
        /* Only REQUIRED tests presence. An absent (or JSON null) field that
         * is not required passes its other rules and is written as zero. */
        if (!value && f->rules[i].type != CWIST_BIND_RULE_REQUIRED) continue;
        if (!check_rule(&f->rules[i], value, len, r, f->json_key)) all_ok = false;
    }
    if (!terminated) {
        bind_add_error(r, f->json_key, "rule list is missing its sentinel");
        all_ok = false;
    }
    return all_ok;
}

/**
 * @brief Write a typed value from a string into the struct at the given offset.
 */
static bool write_value(const cwist_bind_field_t *f, const char *value, void *out,
                        cwist_bind_result_t *r) {
    void *dest = (char *)out + f->target_offset;

    switch (f->target_type) {
        case CWIST_BIND_BOOL: {
            bool v = false;
            if (value) {
                if (strcmp(value, "true") == 0 || strcmp(value, "1") == 0)
                    v = true;
                else if (strcmp(value, "false") == 0 || strcmp(value, "0") == 0)
                    v = false;
                else {
                    bind_add_error(r, f->json_key, "expected boolean");
                    return false;
                }
            }
            memcpy(dest, &v, sizeof(v));
            break;
        }
        case CWIST_BIND_INT: {
            long long v = 0;
            if (value) {
                char *end = NULL;
                errno = 0;
                v = strtoll(value, &end, 10);
                if (errno == ERANGE || end == value || *end != '\0') {
                    bind_add_error(r, f->json_key, "expected integer");
                    return false;
                }
            }
            if (f->target_size == sizeof(int8_t) && v >= INT8_MIN && v <= INT8_MAX) {
                int8_t typed = (int8_t)v;
                memcpy(dest, &typed, sizeof(typed));
            } else if (f->target_size == sizeof(int16_t) && v >= INT16_MIN && v <= INT16_MAX) {
                int16_t typed = (int16_t)v;
                memcpy(dest, &typed, sizeof(typed));
            } else if (f->target_size == sizeof(int32_t) && v >= INT32_MIN && v <= INT32_MAX) {
                int32_t typed = (int32_t)v;
                memcpy(dest, &typed, sizeof(typed));
            } else if (f->target_size == sizeof(int64_t)) {
                int64_t typed = (int64_t)v;
                memcpy(dest, &typed, sizeof(typed));
            } else {
                bind_add_error(r, f->json_key, "integer is outside the target range");
                return false;
            }
            break;
        }
        case CWIST_BIND_UINT: {
            unsigned long long v = 0;
            if (value) {
                char *end = NULL;
                errno = 0;
                v = strtoull(value, &end, 10);
                /* strtoull() skips leading whitespace and then negates a '-'
                 * value, so " -5" would wrap to 2^64 - 5. */
                if (errno == ERANGE || end == value || *end != '\0' || strchr(value, '-')) {
                    bind_add_error(r, f->json_key, "expected unsigned integer");
                    return false;
                }
            }
            if (f->target_size == sizeof(uint8_t) && v <= UINT8_MAX) {
                uint8_t typed = (uint8_t)v;
                memcpy(dest, &typed, sizeof(typed));
            } else if (f->target_size == sizeof(uint16_t) && v <= UINT16_MAX) {
                uint16_t typed = (uint16_t)v;
                memcpy(dest, &typed, sizeof(typed));
            } else if (f->target_size == sizeof(uint32_t) && v <= UINT32_MAX) {
                uint32_t typed = (uint32_t)v;
                memcpy(dest, &typed, sizeof(typed));
            } else if (f->target_size == sizeof(uint64_t)) {
                uint64_t typed = (uint64_t)v;
                memcpy(dest, &typed, sizeof(typed));
            } else {
                bind_add_error(r, f->json_key, "unsigned integer is outside the target range");
                return false;
            }
            break;
        }
        case CWIST_BIND_FLOAT: {
            float v = 0.0f;
            if (value) {
                char *end = NULL;
                errno = 0;
                v = strtof(value, &end);
                if (errno == ERANGE || end == value || *end != '\0' ||
                    !cwist_number_long_double_is_finite(v)) {
                    bind_add_error(r, f->json_key, "expected finite float");
                    return false;
                }
            }
            memcpy(dest, &v, sizeof(v));
            break;
        }
        case CWIST_BIND_DOUBLE: {
            /* CWIST_BIND_TYPEOF maps long double here as well; writing an
             * 8-byte double into a long double member left garbage. */
            if (f->target_size == sizeof(long double) && sizeof(long double) != sizeof(double)) {
                long double lv = 0.0L;
                if (value) {
                    char *end = NULL;
                    errno = 0;
                    lv = strtold(value, &end);
                    if (errno == ERANGE || end == value || *end != '\0' ||
                        !cwist_number_long_double_is_finite(lv)) {
                        bind_add_error(r, f->json_key, "expected finite double");
                        return false;
                    }
                }
                memcpy(dest, &lv, sizeof(lv));
                break;
            }
            double v = 0.0;
            if (value) {
                char *end = NULL;
                errno = 0;
                v = strtod(value, &end);
                if (errno == ERANGE || end == value || *end != '\0' ||
                    !cwist_number_long_double_is_finite(v)) {
                    bind_add_error(r, f->json_key, "expected finite double");
                    return false;
                }
            }
            memcpy(dest, &v, sizeof(v));
            break;
        }
        case CWIST_BIND_STRING: {
            if (f->target_size == 0) {
                bind_add_error(r, f->json_key, "bad target size");
                return false;
            }
            if (value) {
                size_t copy = strlen(value);
                if (copy >= f->target_size) {
                    bind_add_error(r, f->json_key, "string exceeds target buffer size");
                    return false;
                }
                memcpy(dest, value, copy);
                ((char *)dest)[copy] = '\0';
            } else {
                ((char *)dest)[0] = '\0';
            }
            break;
        }
        case CWIST_BIND_SSTRING: {
            if (f->target_size < sizeof(cwist_sstring *)) {
                bind_add_error(r, f->json_key, "target size smaller than sstring pointer");
                return false;
            }
            cwist_sstring *ss = *(cwist_sstring **)dest;
            if (!ss) {
                bind_add_error(r, f->json_key, "null sstring target");
                return false;
            }
            if (value)
                cwist_sstring_assign(ss, (char *)value);
            else
                cwist_sstring_assign(ss, "");
            break;
        }
        case CWIST_BIND_JSON_OBJECT: {
            if (f->target_size < sizeof(cJSON *)) {
                bind_add_error(r, f->json_key, "target size smaller than cJSON pointer");
                return false;
            }
            cJSON **pp = (cJSON **)dest;
            if (!pp) {
                bind_add_error(r, f->json_key, "null cJSON target");
                return false;
            }
            if (*pp) {
                cJSON_Delete(*pp);
                *pp = NULL;
            }
            if (value) {
                if (cwist_json_has_nul_escape(value)) {
                    bind_add_error(r, f->json_key, "embedded NUL is not allowed");
                    return false;
                }
                *pp = cJSON_ParseWithOpts(value, NULL, true);
                if (!*pp) {
                    bind_add_error(r, f->json_key, "invalid nested JSON");
                    return false;
                }
            }
            break;
        }
        default: bind_add_error(r, f->json_key, "unsupported bind target type"); return false;
    }
    return true;
}

static int bind_form_hex(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *bind_form_decode(const char *src, size_t len) {
    if (!src) return NULL;
    if (len > 16 * 1024 * 1024) return NULL;
    if (memchr(src, '\0', len)) return NULL;
    char *decoded = cwist_alloc(len + 1);
    if (!decoded) return NULL;
    size_t out = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '+') {
            decoded[out++] = ' ';
        } else if (c == '%') {
            if (i + 2 >= len) {
                cwist_free(decoded);
                return NULL;
            }
            int hi = bind_form_hex((unsigned char)src[i + 1]);
            int lo = bind_form_hex((unsigned char)src[i + 2]);
            if (hi < 0 || lo < 0 || (hi == 0 && lo == 0)) {
                cwist_free(decoded);
                return NULL;
            }
            decoded[out++] = (char)((hi << 4) | lo);
            i += 2;
        } else {
            decoded[out++] = (char)c;
        }
    }
    decoded[out] = '\0';
    return decoded;
}

static cwist_query_map *bind_parse_form(const char *payload) {
    cwist_query_map *map = cwist_query_map_create();
    if (!map) return NULL;
    const char *cursor = payload;
    while (cursor && *cursor) {
        const char *amp = strchr(cursor, '&');
        const char *end = amp ? amp : cursor + strlen(cursor);
        const char *eq = memchr(cursor, '=', (size_t)(end - cursor));
        const char *value_start = eq ? eq + 1 : end;
        char *key = bind_form_decode(cursor, eq ? (size_t)(eq - cursor) : (size_t)(end - cursor));
        char *value = bind_form_decode(value_start, (size_t)(end - value_start));
        if (!key || !value) {
            cwist_free(key);
            cwist_free(value);
            cwist_query_map_destroy(map);
            return NULL;
        }
        if (!cwist_query_map_get(map, key)) {
            cwist_query_map_set(map, key, value);
            const char *stored = cwist_query_map_get(map, key);
            if (!stored || strcmp(stored, value) != 0) {
                cwist_free(key);
                cwist_free(value);
                cwist_query_map_destroy(map);
                return NULL;
            }
        }
        cwist_free(key);
        cwist_free(value);
        cursor = amp ? amp + 1 : NULL;
    }
    return map;
}

/**
 * @brief Core binding logic shared between JSON and Form parsers.
 */
static bool cwist_bind_generic(const cwist_bind_schema_t *schema, const char *payload, bool is_json,
                               void *out, cwist_bind_result_t *result) {
    if (!result) return false;
    memset(result, 0, sizeof(*result));
    result->ok = true;
    if (!schema || !out) {
        bind_add_error(result, "(schema)", "invalid arguments: schema and out are required");
        return false;
    }

    if (!payload) {
        bind_add_error(result, "(root)", "missing request body");
        return false;
    }

    if (!schema->fields && schema->field_count > 0) {
        bind_add_error(result, "(schema)", "invalid schema: null field array");
        return false;
    }

    if (schema->field_count > 0 && schema->struct_size == 0) {
        bind_add_error(result, "(schema)", "invalid schema: struct_size is required");
        return false;
    }

    cJSON *root = NULL;
    cwist_query_map *form = NULL;
    if (is_json) {
        if (cwist_json_has_nul_escape(payload)) {
            bind_add_error(result, "(root)", "embedded NUL is not allowed");
            return false;
        }
        root = cJSON_ParseWithOpts(payload, NULL, true);
        if (!root || !cJSON_IsObject(root)) {
            cJSON_Delete(root);
            bind_add_error(result, "(root)", "expected a JSON object");
            return false;
        }
    } else {
        form = bind_parse_form(payload);
        if (!form) {
            bind_add_error(result, "(root)", "malformed form encoding");
            return false;
        }
    }

    for (size_t i = 0; i < schema->field_count; ++i) {
        const cwist_bind_field_t *f = &schema->fields[i];
        if (!f->json_key || f->json_key[0] == '\0') {
            bind_add_error(result, "(schema)", "schema field key is missing");
            continue;
        }
        if (f->target_offset >= schema->struct_size ||
            f->target_size > schema->struct_size - f->target_offset) {
            bind_add_error(result, f->json_key,
                           "field target offset/size exceeds struct bounds");
            continue;
        }
        const char *raw_value = NULL;
        char *allocated_json = NULL;
        char numbuf[64];

        if (is_json && root) {
            const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, f->json_key);
            if (item) {
                if (cJSON_IsString(item)) {
                    raw_value = item->valuestring;
                } else if (cJSON_IsNumber(item)) {
                    /* Keep number as string for uniform validation then convert */
                    double intpart;
                    if ((f->target_type == CWIST_BIND_INT || f->target_type == CWIST_BIND_UINT) &&
                        modf(item->valuedouble, &intpart) == 0.0 &&
                        (item->valuedouble > 9007199254740991.0 ||
                         item->valuedouble < -9007199254740991.0)) {
                        bind_add_error(result, f->json_key, "integer is not exactly representable");
                        continue;
                    }
                    if (modf(item->valuedouble, &intpart) == 0.0 &&
                        item->valuedouble >= -9223372036854775808.0 &&
                        item->valuedouble < 9223372036854775808.0) {
                        snprintf(numbuf, sizeof(numbuf), "%lld", (long long)item->valuedouble);
                        raw_value = numbuf;
                    } else if (cwist_number_long_double_is_finite(item->valuedouble)) {
                        cwist_number_format_double(numbuf, sizeof(numbuf), item->valuedouble);
                        raw_value = numbuf;
                    } else {
                        bind_add_error(result, f->json_key,
                                       "number is outside the supported range");
                        continue;
                    }
                } else if (cJSON_IsBool(item)) {
                    raw_value = cJSON_IsTrue(item) ? "true" : "false";
                } else if (cJSON_IsNull(item)) {
                    raw_value = NULL;
                } else if (cJSON_IsObject(item) || cJSON_IsArray(item)) {
                    allocated_json = cJSON_PrintUnformatted(item);
                    raw_value = allocated_json;
                }
            }
        } else {
            raw_value = cwist_query_map_get(form, f->json_key);
        }

        size_t val_len = raw_value ? strlen(raw_value) : 0;

        if (!run_rules(f, raw_value, val_len, result)) {
            /* continue to collect more errors */
        }

        if (result->error_count == 0 || result->ok) {
            if (!write_value(f, raw_value, out, result)) {
                result->ok = false;
            }
        }

        cJSON_free(allocated_json);
    }

    if (root) cJSON_Delete(root);
    if (form) cwist_query_map_destroy(form);
    result->ok = (result->error_count == 0);
    return result->ok;
}

/* -------------------------------------------------------------------------
 * Public implementation
 * ---------------------------------------------------------------------- */

static bool bind_sstring_has_nul(const cwist_sstring *s) {
    return s && s->data && s->size > 0 && memchr(s->data, '\0', s->size) != NULL;
}

/**
 * @brief Validate and bind a JSON request body into a struct per the schema.
 *
 * Each schema field is looked up in the parsed JSON body, validated against
 * its rules, and converted into the struct field at @p f->target_offset.
 * The output struct is written even for fields with no matching key (zero
 * values are written for missing fields).
 *
 * @param req HTTP request whose body contains JSON text; may be NULL.
 * @param schema Declarative field schema; must not be NULL.
 * @param out Destination struct; must not be NULL.
 * @param result Accumulator for validation errors; reset at start.
 * @return true when every field passed validation, false otherwise.
 * @retval true Result is valid and @p out is fully written.
 * @retval false @p result contains one or more field errors.
 */
bool cwist_app_req_bind_json(cwist_http_request *req, const cwist_bind_schema_t *schema, void *out,
                             cwist_bind_result_t *result) {
    if (req && bind_sstring_has_nul(req->body)) {
        if (!result) return false;
        memset(result, 0, sizeof(*result));
        bind_add_error(result, "(root)", "embedded NUL is not allowed");
        return false;
    }
    const char *payload = (req && req->body && req->body->data) ? req->body->data : NULL;
    return cwist_bind_generic(schema, payload, true, out, result);
}

/**
 * @brief Validate and bind a form-encoded (key=value) request body into a struct per the schema.
 *
 * Decodes application/x-www-form-urlencoded keys and values before matching
 * and validation. Malformed escapes and decoded NUL bytes are rejected.
 *
 * @param req HTTP request whose body contains form text; may be NULL.
 * @param schema Declarative field schema; must not be NULL.
 * @param out Destination struct; must not be NULL.
 * @param result Accumulator for validation errors; reset at start.
 * @return true when every field passed validation, false otherwise.
 * @retval true Result is valid and @p out is fully written.
 * @retval false @p result contains one or more field errors.
 */
bool cwist_app_req_bind_form(cwist_http_request *req, const cwist_bind_schema_t *schema, void *out,
                             cwist_bind_result_t *result) {
    if (req && bind_sstring_has_nul(req->body)) {
        if (!result) return false;
        memset(result, 0, sizeof(*result));
        bind_add_error(result, "(root)", "embedded NUL is not allowed");
        return false;
    }
    const char *payload = (req && req->body && req->body->data) ? req->body->data : NULL;
    return cwist_bind_generic(schema, payload, false, out, result);
}

/**
 * @brief Validate and bind query parameters (req->query) into a struct per the schema.
 *
 * @param req HTTP request whose raw query string contains parameters; may be NULL.
 * @param schema Declarative field schema; must not be NULL.
 * @param out Destination struct; must not be NULL.
 * @param result Accumulator for validation errors; reset at start.
 * @return true when every field passed validation, false otherwise.
 */
bool cwist_app_req_bind_query(cwist_http_request *req, const cwist_bind_schema_t *schema, void *out,
                              cwist_bind_result_t *result) {
    if (req && bind_sstring_has_nul(req->query)) {
        if (!result) return false;
        memset(result, 0, sizeof(*result));
        bind_add_error(result, "(root)", "embedded NUL is not allowed");
        return false;
    }
    const char *payload = (req && req->query && req->query->data) ? req->query->data : NULL;
    return cwist_bind_generic(schema, payload, false, out, result);
}

static void bind_write_internal_error(cwist_http_response *res) {
    res->status_code = CWIST_HTTP_INTERNAL_ERROR;
    if (res->status_text) cwist_sstring_assign(res->status_text, "Internal Server Error");
}

/**
 * @brief Write a 400 Bad Request JSON error response from a bind result.
 *
 * Serializes the accumulated field errors as a JSON object
 * `{ "success": false, "errors": [ { "field", "message" }, ... ] }`,
 * sets the response status and Content-Type, and takes ownership of freeing
 * the temporary JSON builder.
 *
 * @param res Response to fill in; ignored when NULL.
 * @param result Bind result containing the errors; ignored when NULL.
 */
void cwist_bind_write_error_response(cwist_http_response *res, const cwist_bind_result_t *result) {
    if (!res || !result) return;
    res->status_code = CWIST_HTTP_BAD_REQUEST;
    if (res->status_text) cwist_sstring_assign(res->status_text, "Bad Request");

    cwist_json_builder *jb = cwist_json_builder_create();
    if (!jb) {
        bind_write_internal_error(res);
        return;
    }
    cwist_json_begin_object(jb);
    cwist_json_add_bool(jb, "success", false);
    cwist_json_begin_array(jb, "errors");
    for (size_t i = 0; i < result->error_count; ++i) {
        cwist_json_begin_object(jb);
        cwist_json_add_string(jb, "field", result->errors[i].key);
        cwist_json_add_string(jb, "message", result->errors[i].message);
        cwist_json_end_object(jb);
    }
    cwist_json_end_array(jb);
    cwist_json_end_object(jb);

    const char *json = cwist_json_get_raw(jb);
    if (!res->body || !json) {
        cwist_json_builder_destroy(jb);
        bind_write_internal_error(res);
        return;
    }
    cwist_error_t body_err = cwist_sstring_assign(res->body, (char *)json);
    cwist_json_builder_destroy(jb);
    if (!cwist_error_is_ok(&body_err)) {
        cwist_error_dispose(&body_err);
        bind_write_internal_error(res);
        return;
    }
    cwist_error_dispose(&body_err);
    cwist_error_t header_err = cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    if (!cwist_error_is_ok(&header_err)) {
        cwist_error_dispose(&header_err);
        bind_write_internal_error(res);
        return;
    }
    cwist_error_dispose(&header_err);
}

/**
 * @brief Bind a JSON request body, writing a 400 error response on failure.
 *
 * Convenience wrapper around cwist_app_req_bind_json() and
 * cwist_bind_write_error_response() for handlers that want automatic
 * error replies.
 *
 * @param req HTTP request whose body contains JSON text; may be NULL.
 * @param res Response receiving the error payload when binding fails.
 * @param schema Declarative field schema; must not be NULL.
 * @param out Destination struct; must not be NULL.
 * @return true when binding succeeded; false when an error response was written.
 * @retval true @p out is fully written, @p res untouched.
 * @retval false A 400 error response was written to @p res, or a 500 one
 *         when @p schema or @p out is NULL.
 */
bool cwist_app_req_bind_json_or_400(cwist_http_request *req, cwist_http_response *res,
                                    const cwist_bind_schema_t *schema, void *out) {
    if (!schema || !out) {
        /* A programming error, not a bad request (#1666). */
        if (res) bind_write_internal_error(res);
        return false;
    }
    cwist_bind_result_t result;
    if (!cwist_app_req_bind_json(req, schema, out, &result)) {
        cwist_bind_write_error_response(res, &result);
        return false;
    }
    return true;
}

/**
 * @brief Bind URL query parameters, writing a 400 error response on failure.
 *
 * @param req HTTP request whose query contains parameter text; may be NULL.
 * @param res Response receiving the error payload when binding fails.
 * @param schema Declarative field schema; must not be NULL.
 * @param out Destination struct; must not be NULL.
 * @return true when binding succeeded; false when an error response was written.
 */
bool cwist_app_req_bind_query_or_400(cwist_http_request *req, cwist_http_response *res,
                                     const cwist_bind_schema_t *schema, void *out) {
    if (!schema || !out) {
        /* A programming error, not a bad request (#1666). */
        if (res) bind_write_internal_error(res);
        return false;
    }
    cwist_bind_result_t result;
    if (!cwist_app_req_bind_query(req, schema, out, &result)) {
        cwist_bind_write_error_response(res, &result);
        return false;
    }
    return true;
}
