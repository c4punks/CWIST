/**
 * @file bind.c
 * @brief Implementation of declarative schema validation and binding.
 */

#include <cwist/core/validation/bind.h>
#include "../utils/number_internal.h"
#include "../utils/json_internal.h"
#include <cwist/core/mem/alloc.h>
#include <pthread.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <math.h>
#include <ctype.h>
#include <stdint.h>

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

#define BIND_REGEX_CACHE_SIZE 32
#define BIND_REGEX_PATTERN_MAX 256

typedef struct {
    bool used;
    char pattern[BIND_REGEX_PATTERN_MAX];
    regex_t re;
    uint64_t last_used;
    size_t refcount;
} bind_regex_cache_entry_t;

static pthread_mutex_t g_regex_cache_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_regex_cache_once = PTHREAD_ONCE_INIT;
static bind_regex_cache_entry_t g_regex_cache[BIND_REGEX_CACHE_SIZE];
static uint64_t g_regex_cache_clock = 0;

static void bind_regex_cache_cleanup(void) {
    pthread_mutex_lock(&g_regex_cache_mtx);
    for (size_t i = 0; i < BIND_REGEX_CACHE_SIZE; i++) {
        if (g_regex_cache[i].used && g_regex_cache[i].refcount == 0) {
            regfree(&g_regex_cache[i].re);
            g_regex_cache[i].used = false;
            g_regex_cache[i].pattern[0] = '\0';
        }
    }
    pthread_mutex_unlock(&g_regex_cache_mtx);
}

static void bind_regex_cache_register_atexit(void) {
    atexit(bind_regex_cache_cleanup);
}

static bool bind_regex_match(const char *pattern, const char *value, size_t len,
                             bool *invalid_pattern) {
    *invalid_pattern = false;
    size_t pat_len = strlen(pattern);
    if (pat_len < BIND_REGEX_PATTERN_MAX) {
        pthread_once(&g_regex_cache_once, bind_regex_cache_register_atexit);
        pthread_mutex_lock(&g_regex_cache_mtx);
        size_t hit = BIND_REGEX_CACHE_SIZE;
        for (size_t i = 0; i < BIND_REGEX_CACHE_SIZE; i++) {
            if (g_regex_cache[i].used && strcmp(g_regex_cache[i].pattern, pattern) == 0) {
                hit = i;
                break;
            }
        }
        if (hit == BIND_REGEX_CACHE_SIZE) {
            size_t victim = BIND_REGEX_CACHE_SIZE;
            uint64_t oldest = UINT64_MAX;
            for (size_t i = 0; i < BIND_REGEX_CACHE_SIZE; i++) {
                if (!g_regex_cache[i].used) {
                    victim = i;
                    break;
                }
                if (g_regex_cache[i].refcount == 0 && g_regex_cache[i].last_used < oldest) {
                    oldest = g_regex_cache[i].last_used;
                    victim = i;
                }
            }
            if (victim < BIND_REGEX_CACHE_SIZE) {
                if (g_regex_cache[victim].used) {
                    regfree(&g_regex_cache[victim].re);
                    g_regex_cache[victim].used = false;
                    g_regex_cache[victim].pattern[0] = '\0';
                }
                if (regcomp(&g_regex_cache[victim].re, pattern, REG_EXTENDED) != 0) {
                    pthread_mutex_unlock(&g_regex_cache_mtx);
                    *invalid_pattern = true;
                    return false;
                }
                memcpy(g_regex_cache[victim].pattern, pattern, pat_len + 1);
                g_regex_cache[victim].used = true;
                g_regex_cache[victim].refcount = 0;
                hit = victim;
            }
        }
        if (hit < BIND_REGEX_CACHE_SIZE) {
            g_regex_cache[hit].last_used = ++g_regex_cache_clock;
            g_regex_cache[hit].refcount++;
            pthread_mutex_unlock(&g_regex_cache_mtx);

            regmatch_t match;
            int rc = regexec(&g_regex_cache[hit].re, value, 1, &match, 0);

            pthread_mutex_lock(&g_regex_cache_mtx);
            g_regex_cache[hit].refcount--;
            pthread_mutex_unlock(&g_regex_cache_mtx);

            return rc == 0 && match.rm_so == 0 && (size_t)match.rm_eo == len;
        }
        pthread_mutex_unlock(&g_regex_cache_mtx);
    }

    regex_t re;
    if (regcomp(&re, pattern, REG_EXTENDED) != 0) {
        *invalid_pattern = true;
        return false;
    }
    regmatch_t match;
    int rc = regexec(&re, value, 1, &match, 0);
    regfree(&re);
    return rc == 0 && match.rm_so == 0 && (size_t)match.rm_eo == len;
}

static int bind_key_compare(const void *a, const void *b) {
    const char *const *left = (const char *const *)a;
    const char *const *right = (const char *const *)b;
    return strcmp(*left, *right);
}

#ifndef CWIST_BIND_MAX_JSON_DEPTH
#define CWIST_BIND_MAX_JSON_DEPTH 64
#endif

static bool bind_has_duplicate_keys_depth(const cJSON *node, cwist_bind_result_t *r, size_t depth) {
    if (!node) return false;
    if (depth > CWIST_BIND_MAX_JSON_DEPTH) {
        bind_add_error(r, "(root)", "JSON nesting depth exceeded");
        return true;
    }
    if (cJSON_IsArray(node)) {
        bool dup = false;
        for (const cJSON *item = node->child; item != NULL; item = item->next) {
            if ((cJSON_IsObject(item) || cJSON_IsArray(item)) &&
                bind_has_duplicate_keys_depth(item, r, depth + 1)) {
                dup = true;
                if (r->error_count >= CWIST_BIND_MAX_ERRORS) break;
            }
        }
        return dup;
    }
    if (!cJSON_IsObject(node)) return false;

    size_t count = 0;
    for (const cJSON *item = node->child; item != NULL; item = item->next) {
        if (!item->string) {
            bind_add_error(r, "(root)", "object member has null key");
            return true;
        }
        count++;
    }
    bool dup = false;
    if (count >= 2) {
        if (count > SIZE_MAX / sizeof(const char *)) {
            bind_add_error(r, "(root)", "too many object members");
            return true;
        }
        const char **keys = (const char **)cwist_alloc(count * sizeof(*keys));
        if (!keys) {
            bind_add_error(r, "(root)", "out of memory while checking duplicate keys");
            return true;
        }
        size_t index = 0;
        for (const cJSON *item = node->child; item != NULL; item = item->next) {
            keys[index++] = item->string;
        }
        qsort(keys, count, sizeof(*keys), bind_key_compare);
        for (size_t i = 1; i < count; i++) {
            if (strcmp(keys[i - 1], keys[i]) == 0 &&
                (i == 1 || strcmp(keys[i - 2], keys[i]) != 0)) {
                char msg[CWIST_BIND_MSG_MAX];
                snprintf(msg, sizeof(msg), "duplicate field '%s'", keys[i]);
                bind_add_error(r, keys[i], msg);
                dup = true;
                if (r->error_count >= CWIST_BIND_MAX_ERRORS) break;
            }
        }
        cwist_free(keys);
    }
    if (r->error_count < CWIST_BIND_MAX_ERRORS) {
        for (const cJSON *item = node->child; item != NULL; item = item->next) {
            if ((cJSON_IsObject(item) || cJSON_IsArray(item)) &&
                bind_has_duplicate_keys_depth(item, r, depth + 1)) {
                dup = true;
                if (r->error_count >= CWIST_BIND_MAX_ERRORS) break;
            }
        }
    }
    return dup;
}

static bool bind_has_duplicate_keys(const cJSON *obj, cwist_bind_result_t *r) {
    return bind_has_duplicate_keys_depth(obj, r, 0);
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
            bool invalid_pattern = false;
            bool matched = bind_regex_match(rule->u.pattern, value, len, &invalid_pattern);
            if (invalid_pattern) {
                bind_add_error(r, key, "invalid regex pattern");
                return false;
            }
            if (!matched) {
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
            if (f->target_size != sizeof(bool)) {
                bind_add_error(r, f->json_key, "bad boolean target size");
                return false;
            }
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
            if (f->target_size != sizeof(float)) {
                bind_add_error(r, f->json_key, "bad float target size");
                return false;
            }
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
            if (f->target_size != sizeof(double)) {
                bind_add_error(r, f->json_key, "bad double target size");
                return false;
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
            cwist_error_t err = cwist_sstring_assign(ss, value ? value : "");
            bool ok = cwist_error_is_ok(&err);
            cwist_error_dispose(&err);
            if (!ok) {
                bind_add_error(r, f->json_key, "failed to assign string value");
                return false;
            }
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
                if (bind_has_duplicate_keys(*pp, r)) {
                    cJSON_Delete(*pp);
                    *pp = NULL;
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

static bool bind_target_type_valid(cwist_bind_field_type_t t) {
    switch (t) {
        case CWIST_BIND_BOOL:
        case CWIST_BIND_INT:
        case CWIST_BIND_UINT:
        case CWIST_BIND_FLOAT:
        case CWIST_BIND_DOUBLE:
        case CWIST_BIND_STRING:
        case CWIST_BIND_SSTRING:
        case CWIST_BIND_JSON_OBJECT:
            return true;
        default:
            return false;
    }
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
        if (bind_has_duplicate_keys(root, result)) {
            cJSON_Delete(root);
            return false;
        }
    } else {
        form = bind_parse_form(payload);
        if (!form) {
            bind_add_error(result, "(root)", "malformed form encoding");
            return false;
        }
    }

    size_t written_fields = 0;

    for (size_t i = 0; i < schema->field_count; ++i) {
        const cwist_bind_field_t *f = &schema->fields[i];
        if (!f->json_key || f->json_key[0] == '\0') {
            bind_add_error(result, "(schema)", "schema field key is missing");
            continue;
        }
        if (!bind_target_type_valid(f->target_type)) {
            bind_add_error(result, f->json_key, "unsupported bind target type");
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
            if (item && !cJSON_IsNull(item)) {
                switch (f->target_type) {
                    case CWIST_BIND_BOOL:
                        if (!cJSON_IsBool(item)) {
                            bind_add_error(result, f->json_key, "expected boolean");
                            continue;
                        }
                        raw_value = cJSON_IsTrue(item) ? "true" : "false";
                        break;
                    case CWIST_BIND_INT:
                    case CWIST_BIND_UINT:
                    case CWIST_BIND_FLOAT:
                    case CWIST_BIND_DOUBLE: {
                        if (!cJSON_IsNumber(item)) {
                            bind_add_error(result, f->json_key, "expected number");
                            continue;
                        }
                        double intpart;
                        if ((f->target_type == CWIST_BIND_INT ||
                             f->target_type == CWIST_BIND_UINT) &&
                            modf(item->valuedouble, &intpart) == 0.0 &&
                            (item->valuedouble > 9007199254740991.0 ||
                             item->valuedouble < -9007199254740991.0)) {
                            bind_add_error(result, f->json_key,
                                           "integer is not exactly representable");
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
                        break;
                    }
                    case CWIST_BIND_STRING:
                    case CWIST_BIND_SSTRING:
                        if (!cJSON_IsString(item)) {
                            bind_add_error(result, f->json_key, "expected string");
                            continue;
                        }
                        raw_value = item->valuestring;
                        break;
                    case CWIST_BIND_JSON_OBJECT:
                        if (!cJSON_IsObject(item) && !cJSON_IsArray(item)) {
                            bind_add_error(result, f->json_key, "expected JSON object or array");
                            continue;
                        }
                        allocated_json = cJSON_PrintUnformatted(item);
                        if (!allocated_json) {
                            bind_add_error(result, f->json_key, "out of memory");
                            continue;
                        }
                        raw_value = allocated_json;
                        break;
                    default:
                        bind_add_error(result, f->json_key, "unsupported bind target type");
                        continue;
                }
            }
        } else {
            raw_value = cwist_query_map_get(form, f->json_key);
        }

        size_t val_len = raw_value ? strlen(raw_value) : 0;

        if (!run_rules(f, raw_value, val_len, result)) {
            /* continue to collect more errors */
        }

        if (result->error_count == 0) {
            if (!write_value(f, raw_value, out, result)) {
                result->ok = false;
            } else {
                written_fields = i + 1;
            }
        }

        cJSON_free(allocated_json);
    }

    if (result->error_count > 0) {
        for (size_t k = 0; k < written_fields; ++k) {
            const cwist_bind_field_t *wf = &schema->fields[k];
            if (wf->target_type == CWIST_BIND_JSON_OBJECT &&
                wf->target_offset < schema->struct_size &&
                wf->target_size <= schema->struct_size - wf->target_offset &&
                wf->target_size >= sizeof(cJSON *)) {
                cJSON **pp = (cJSON **)((char *)out + wf->target_offset);
                if (*pp) {
                    cJSON_Delete(*pp);
                    *pp = NULL;
                }
            }
        }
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

static bool bind_media_token_char(unsigned char c) {
    return isalnum(c) || c == '!' || c == '#' || c == '$' || c == '%' || c == '&' || c == '\'' ||
           c == '*' || c == '+' || c == '-' || c == '.' || c == '^' || c == '_' || c == '`' ||
           c == '|' || c == '~';
}

/**
 * @brief Validate a request's Content-Type header against the binder's expected format.
 *
 * Duplicate Content-Type headers and embedded NUL bytes are always rejected.
 * When a Content-Type header is present, JSON binders accept application/json
 * and structured *+json types, while form binders accept
 * application/x-www-form-urlencoded (ignoring OWS, case, and parameters).
 * Headerless requests remain allowed for programmatic/unit-test callers
 * (and WAF screens headerless text bodies in both JSON and URL-decoded views).
 */
static bool bind_validate_content_type(const cwist_http_request *req, bool expect_json,
                                       cwist_bind_result_t *result) {
    if (!req) return true;
    const cwist_sstring *ct_val = NULL;
    for (const cwist_http_header_node *h = req->headers; h; h = h->next) {
        if (h->key && h->key->data && strcasecmp(h->key->data, "Content-Type") == 0) {
            if (ct_val != NULL) {
                if (!result) return false;
                memset(result, 0, sizeof(*result));
                bind_add_error(result, "(root)", "duplicate Content-Type header");
                return false;
            }
            ct_val = h->value;
        }
    }
    if (!ct_val) return true;

    if (bind_sstring_has_nul(ct_val) || !ct_val->data) {
        if (!result) return false;
        memset(result, 0, sizeof(*result));
        bind_add_error(result, "(root)", "unsupported Content-Type");
        return false;
    }

    const char *ct = ct_val->data;
    while (*ct == ' ' || *ct == '\t') ct++;
    const char *semi = strchr(ct, ';');
    size_t len = semi ? (size_t)(semi - ct) : strlen(ct);
    while (len > 0 && (ct[len - 1] == ' ' || ct[len - 1] == '\t')) len--;

    bool ok = false;
    if (expect_json) {
        if (len == 16 && strncasecmp(ct, "application/json", 16) == 0) {
            ok = true;
        } else if (len > 7 && strncasecmp(ct + len - 5, "+json", 5) == 0) {
            const char *slash = memchr(ct, '/', len);
            if (slash && slash > ct && (size_t)(slash - ct) + 1 < len - 5 &&
                memchr(slash + 1, '/', len - (size_t)(slash - ct) - 1) == NULL) {
                ok = true;
                for (size_t i = 0; i < len; ++i) {
                    if (ct + i == slash) continue;
                    if (!bind_media_token_char((unsigned char)ct[i])) {
                        ok = false;
                        break;
                    }
                }
            }
        }
    } else {
        if (len == 33 && strncasecmp(ct, "application/x-www-form-urlencoded", 33) == 0) {
            ok = true;
        }
    }

    if (!ok) {
        if (!result) return false;
        memset(result, 0, sizeof(*result));
        bind_add_error(result, "(root)", "unsupported Content-Type");
        return false;
    }
    return true;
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
    if (!bind_validate_content_type(req, true, result)) return false;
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
    if (!bind_validate_content_type(req, false, result)) return false;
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
    const char *payload = NULL;
    if (req) {
        payload = (req->query && req->query->data) ? req->query->data : "";
    }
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
