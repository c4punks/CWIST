#define _POSIX_C_SOURCE 200809L
#include <cwist/core/utils/json_heal.h>
#include "number_internal.h"
#include "json_internal.h"
#include <cwist/core/mem/alloc.h>
#include <cjson/cJSON.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

/**
 * @file json_heal.c
 * @brief Multi-stage JSON recovery pipeline with optional schema alignment.
 */

/* ==========================================================================
 * Internal dynamic string buffer (heap-backed, cwist_alloc / cwist_realloc)
 * ======================================================================== */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} strbuf_t;

/**
 * @brief Initialise a heap-backed dynamic string buffer.
 * @param b Buffer to initialise; must not be NULL.
 * @param init_cap Initial capacity in bytes (one extra byte is reserved for the NUL terminator).
 * @retval true Buffer allocated and initialised.
 * @retval false Allocation failure; @p b is left uninitialised.
 */
static bool strbuf_init(strbuf_t *b, size_t init_cap) {
    b->data = (char *)cwist_alloc(init_cap + 1);
    if (!b->data) return false;
    b->len = 0;
    b->cap = init_cap;
    b->data[0] = '\0';
    return true;
}

/**
 * @brief Append a single character to the buffer, growing it if needed.
 * @param b Buffer to append to; must be initialised.
 * @param c Character to append (the NUL terminator is maintained automatically).
 * @retval true Character appended (possibly after reallocation).
 * @retval false Reallocation failure; buffer contents remain valid but @p c was not appended.
 */
static bool strbuf_push(strbuf_t *b, char c) {
    if (b->len == SIZE_MAX) return false;
    if (b->len >= b->cap) {
        if (b->cap > (SIZE_MAX - 65) / 2) return false;
        size_t new_cap = b->cap * 2 + 64;
        char *nd = (char *)cwist_realloc(b->data, new_cap + 1);
        if (!nd) return false;
        b->data = nd;
        b->cap = new_cap;
    }
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
    return true;
}

/**
 * @brief Release the buffer's backing allocation and reset it to empty state.
 * @param b Buffer to release; safe to call on an already-freed or never-initialised buffer.
 */
static void strbuf_free(strbuf_t *b) {
    if (b->data) {
        cwist_free(b->data);
        b->data = NULL;
    }
    b->len = b->cap = 0;
}

/* ==========================================================================
 * Log helper
 * ======================================================================== */

/**
 * @brief Append a message to a NUL-terminated log buffer, truncating at its end.
 * @param log Log buffer; NULL or a zero size is treated as no-op (log disabled).
 * @param log_sz Total size of @p log in bytes.
 * @param msg Message to append; silently dropped when the buffer is already (near) full.
 */
static void log_append(char *log, size_t log_sz, const char *msg) {
    if (!log || log_sz == 0) return;
    size_t cur = strlen(log);
    if (cur >= log_sz - 1) return;
    strncat(log, msg, log_sz - cur - 1);
}

/* ==========================================================================
 * L1 – Syntax healing
 *
 * Steps applied in order:
 *  1. Strip UTF-8 BOM.
 *  2. Remove JavaScript-style // line-comments (not valid JSON but common).
 *  3. Fix trailing commas before ] or }.
 *  4. Balance unmatched { } [ ] by appending missing closers at the end.
 *  5. Attempt cJSON_Parse; return NULL if it still fails.
 * ======================================================================== */

/**
 * @brief Remove trailing commas (",]" / ",}") inside a string buffer in place.
 *
 * String literals and escape sequences are respected: a comma immediately
 * preceding a ']' or '}' outside a string is deleted.
 * @param b Buffer holding the JSON text; its length is updated in place.
 */
static void remove_trailing_commas(strbuf_t *b) {
    char *d = b->data;
    size_t len = b->len;
    size_t w = 0;
    bool in_str = false;
    bool esc = false;

    for (size_t i = 0; i < len;) {
        char c = d[i];
        if (esc) {
            esc = false;
            d[w++] = c;
            i++;
            continue;
        }
        if (c == '\\' && in_str) {
            esc = true;
            d[w++] = c;
            i++;
            continue;
        }
        if (c == '"') {
            in_str = !in_str;
            d[w++] = c;
            i++;
            continue;
        }
        if (in_str || c != ',') {
            d[w++] = c;
            i++;
            continue;
        }

        size_t j = i;
        while (j < len && (d[j] == ',' || d[j] == ' ' || d[j] == '\t' || d[j] == '\r' ||
                           d[j] == '\n')) {
            j++;
        }
        bool trailing = (j < len && (d[j] == ']' || d[j] == '}'));
        for (size_t k = i; k < j; k++) {
            if (!trailing || d[k] != ',') d[w++] = d[k];
        }
        i = j;
    }
    d[w] = '\0';
    b->len = w;
}

/**
 * @brief Append missing closing brackets / braces at the end of the buffer.
 *
 * Opens seen outside string literals are pushed on a scratch-allocated stack;
 * unmatched closers are ignored (left for the parser to flag). When closers
 * are appended, a note is recorded in the log.
 * @param b Buffer holding the JSON text.
 * @param log Optional recovery log (NULL-safe).
 * @param log_sz Size of @p log in bytes.
 */
static bool balance_brackets(strbuf_t *b, char *log, size_t log_sz) {
    if (b->len == SIZE_MAX) return false;
    cwist_scratch_t stack_s CWIST_SCRATCH_DEFER = {0};
    char *stack = (char *)cwist_scratch_alloc(&stack_s, b->len + 1);
    if (!stack) {
        log_append(log, log_sz, "[L1] bracket-balance skipped (alloc failure); ");
        return false;
    }
    size_t top = 0;
    bool in_string = false;
    bool escaped = false;

    const char *d = b->data;
    size_t len = b->len;

    for (size_t i = 0; i < len; i++) {
        char c = d[i];
        if (escaped) {
            escaped = false;
            continue;
        }
        if (c == '\\' && in_string) {
            escaped = true;
            continue;
        }
        if (c == '"') {
            in_string = !in_string;
            continue;
        }
        if (in_string) continue;

        if (c == '{')
            stack[top++] = '}';
        else if (c == '[')
            stack[top++] = ']';
        else if (c == '}' || c == ']') {
            if (top > 0 && stack[top - 1] == c) top--;
            /* mismatched closer - ignore; cJSON will flag remaining issues */
        }
    }

    if (top > 0) {
        char msg[64];
        snprintf(msg, sizeof(msg), "[L1] appended %zu missing closer(s); ", top);
        log_append(log, log_sz, msg);
    }

    while (top > 0) {
        if (!strbuf_push(b, stack[--top])) return false;
    }
    return true;
}

/**
 * @brief Attempt L1 syntax repair of malformed JSON text.
 *
 * Applies, in order: BOM stripping, removal of // line comments outside
 * strings, bracket balancing, and trailing-comma removal, then verifies the
 * result with cJSON_Parse.
 * @param input Raw JSON text; NULL is rejected.
 * @param log Optional recovery log (NULL-safe).
 * @param log_sz Size of @p log in bytes.
 * @return Heap-allocated (cwist_alloc) NUL-terminated repaired string owned by
 *         the caller, or NULL if input is NULL, allocation fails, or the
 *         repaired text still does not parse.
 */
static char *l1_heal(const char *input, char *log, size_t log_sz) {
    if (!input) return NULL;
    size_t in_len = strlen(input);

    strbuf_t b;
    if (!strbuf_init(&b, in_len + 64)) return NULL;

    const char *p = input;

    /* 1. Strip UTF-8 BOM */
    if (in_len >= 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB &&
        (unsigned char)p[2] == 0xBF) {
        p += 3;
        log_append(log, log_sz, "[L1] stripped BOM; ");
    }

    /* 2. Copy, stripping // line-comments outside strings */
    bool in_str = false;
    bool esc = false;
    bool stripped = false;

    while (*p) {
        char c = *p;
        if (esc) {
            esc = false;
            if (!strbuf_push(&b, c)) goto oom;
            p++;
            continue;
        }
        if (c == '\\' && in_str) {
            esc = true;
            if (!strbuf_push(&b, c)) goto oom;
            p++;
            continue;
        }
        if (c == '"') {
            in_str = !in_str;
            if (!strbuf_push(&b, c)) goto oom;
            p++;
            continue;
        }
        if (!in_str && c == '/' && p[1] == '/') {
            while (*p && *p != '\n') p++;
            stripped = true;
            continue;
        }
        if (!strbuf_push(&b, c)) goto oom;
        p++;
    }
    if (stripped) log_append(log, log_sz, "[L1] removed line comment(s); ");

    /* 3. Balance brackets */
    if (!balance_brackets(&b, log, log_sz)) goto oom;

    /* 4. Fix trailing commas (including before newly balanced closers) */
    size_t old_len = b.len;
    remove_trailing_commas(&b);
    if (b.len != old_len) log_append(log, log_sz, "[L1] removed trailing comma(s); ");

    /* 5. Re-check for NUL escapes after comment stripping, then try to parse */
    if (cwist_json_has_nul_escape(b.data)) goto oom;
    cJSON *test = cJSON_ParseWithOpts(b.data, NULL, true);
    if (!test) goto oom;
    cJSON_Delete(test);
    return b.data; /* caller owns (cwist_alloc backing) */

oom:
    strbuf_free(&b);
    return NULL;
}

/* ==========================================================================
 * L2 – Schema alignment (field renaming + type coercion)
 * ======================================================================== */

/**
 * @brief Compare complete field names case-insensitively, ignoring '_'/'-'.
 * @param a First name.
 * @param b Second name.
 */
static bool names_fuzzy_match(const char *a, const char *b) {
    for (;;) {
        while (*a == '_' || *a == '-') a++;
        while (*b == '_' || *b == '-') b++;
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        if (!*a) return true;
        a++;
        b++;
    }
}

/**
 * @brief Find a cJSON child whose key fuzzy-matches `name`.
 * @param obj cJSON object to search; must be an object node.
 * @param name Name to fuzzy-match against each child's key.
 * @param found_key Optional output: pointer to the actual child key that matched.
 * @return The only matching child item, or NULL if absent or ambiguous.
 */
static cJSON *find_fuzzy(cJSON *obj, const char *name, const char **found_key) {
    cJSON *match = NULL;
    for (cJSON *child = obj->child; child; child = child->next) {
        if (!child->string) continue;
        if (!names_fuzzy_match(child->string, name)) continue;
        if (match) return NULL;
        match = child;
    }
    if (match && found_key) *found_key = match->string;
    return match;
}

/**
 * @brief Align a parsed JSON object with a schema in place (L2 stage).
 *
 * For each schema field, locates the corresponding object member by canonical
 * name, explicit alias, or fuzzy match; renames it to the canonical name when
 * found under another key, and coerces its value to the schema's declared type
 * (string/number/bool conversions). All edits and descriptions of each edit
 * are applied directly to @p obj and @p log.
 * @param obj cJSON object to align; must be an object node.
 * @param schema Field schema to enforce.
 * @param log Optional recovery log (NULL-safe).
 * @param log_sz Size of @p log in bytes.
 * @return Number of changes (renames + coercions) applied; negative on invalid arguments.
 */
static bool json_replace_item(cJSON *obj, const char *name, cJSON *item) {
    if (cJSON_ReplaceItemInObjectCaseSensitive(obj, name, item)) return true;
    cJSON_Delete(item);
    return false;
}

static bool json_number_is_int(double value) {
    double intpart;
    return cwist_number_double_is_finite(value) && modf(value, &intpart) == 0.0 &&
           value >= -9007199254740991.0 && value <= 9007199254740991.0;
}

/* Appends to @p log, which must already hold a NUL-terminated string. */
static int schema_align_append(cJSON *obj, const cwist_schema_t *schema, char *log, size_t log_sz) {
    if (!obj || !schema || !cJSON_IsObject(obj) || schema->field_count < 0 ||
        (schema->field_count > 0 && !schema->fields))
        return -1;

    int changes = 0;

    for (int fi = 0; fi < schema->field_count; fi++) {
        const cwist_schema_field_t *fd = &schema->fields[fi];
        if (!fd->name || !fd->name[0]) return -1;

        /* ---- Locate the field in the JSON object ---- */
        cJSON *item = NULL;
        const char *found_as = NULL;

        /* Try canonical name first */
        item = cJSON_GetObjectItemCaseSensitive(obj, fd->name);
        if (item) {
            found_as = fd->name;
        }

        /* Try explicit aliases */
        if (!item) {
            for (int ai = 0; ai < CWIST_SCHEMA_MAX_ALIASES; ai++) {
                if (!fd->aliases[ai]) break;
                item = cJSON_GetObjectItemCaseSensitive(obj, fd->aliases[ai]);
                if (item) {
                    found_as = fd->aliases[ai];
                    break;
                }
                /* fuzzy alias match */
                const char *fk = NULL;
                item = find_fuzzy(obj, fd->aliases[ai], &fk);
                if (item) {
                    found_as = fk;
                    break;
                }
            }
        }

        /* Fuzzy match on canonical name */
        if (!item) {
            const char *fk = NULL;
            item = find_fuzzy(obj, fd->name, &fk);
            if (item) found_as = fk;
        }

        if (!item) continue;

        /* ---- Rename to canonical name if needed ---- */
        if (strcmp(found_as, fd->name) != 0) {
            cJSON *clone = cJSON_Duplicate(item, 1);
            if (clone) {
                /* Format the log line first: for a fuzzy match found_as is
                 * the matched item's own key, which the delete frees (#980). */
                char msg[128];
                snprintf(msg, sizeof(msg), "[L2] '%s'→'%s'; ", found_as, fd->name);
                if (cJSON_AddItemToObject(obj, fd->name, clone)) {
                    cJSON *original = cJSON_DetachItemViaPointer(obj, item);
                    if (original) {
                        cJSON_Delete(original);
                        item = clone;
                        log_append(log, log_sz, msg);
                        changes++;
                    } else {
                        cJSON_DeleteItemFromObjectCaseSensitive(obj, fd->name);
                    }
                } else {
                    cJSON_Delete(clone);
                }
            }
        }

        /* ---- Type coercion ---- */
        bool type_ok;
        switch (fd->type) {
            case CWIST_FIELD_STRING: type_ok = cJSON_IsString(item); break;
            case CWIST_FIELD_INT:
                type_ok = cJSON_IsNumber(item) && json_number_is_int(item->valuedouble);
                break;
            case CWIST_FIELD_FLOAT:
                type_ok = cJSON_IsNumber(item) && cwist_number_double_is_finite(item->valuedouble);
                break;
            case CWIST_FIELD_BOOL: type_ok = cJSON_IsBool(item); break;
            case CWIST_FIELD_OBJECT: type_ok = cJSON_IsObject(item); break;
            case CWIST_FIELD_ARRAY: type_ok = cJSON_IsArray(item); break;
            default: type_ok = true; break;
        }

        if (type_ok) continue;

        char msg[128];

        /* String → Number */
        if ((fd->type == CWIST_FIELD_INT || fd->type == CWIST_FIELD_FLOAT) &&
            cJSON_IsString(item) && item->valuestring) {
            char *end = NULL;
            errno = 0;
            double v = strtod(item->valuestring, &end);
            if (end && end != item->valuestring && *end == '\0' && errno != ERANGE &&
                cwist_number_double_is_finite(v) &&
                (fd->type == CWIST_FIELD_FLOAT || json_number_is_int(v))) {
                cJSON *num = cJSON_CreateNumber(v);
                if (num && json_replace_item(obj, fd->name, num)) {
                    snprintf(msg, sizeof(msg), "[L2] '%s': str→num; ", fd->name);
                    log_append(log, log_sz, msg);
                    changes++;
                }
            }
        }
        /* Number → String */
        else if (fd->type == CWIST_FIELD_STRING && cJSON_IsNumber(item)) {
            char numstr[64];
            cwist_number_format_double(numstr, sizeof(numstr), item->valuedouble);
            cJSON *str = cJSON_CreateString(numstr);
            if (str && json_replace_item(obj, fd->name, str)) {
                snprintf(msg, sizeof(msg), "[L2] '%s': num→str; ", fd->name);
                log_append(log, log_sz, msg);
                changes++;
            }
        }
        /* String "true"/"false"/"1"/"0" → Bool */
        else if (fd->type == CWIST_FIELD_BOOL && cJSON_IsString(item) && item->valuestring) {
            int bval = -1;
            if (strcasecmp(item->valuestring, "true") == 0 || strcmp(item->valuestring, "1") == 0)
                bval = 1;
            if (strcasecmp(item->valuestring, "false") == 0 || strcmp(item->valuestring, "0") == 0)
                bval = 0;
            if (bval >= 0) {
                cJSON *bj = bval ? cJSON_CreateTrue() : cJSON_CreateFalse();
                if (bj) {
                    if (!json_replace_item(obj, fd->name, bj)) continue;
                    snprintf(msg, sizeof(msg), "[L2] '%s': str→bool; ", fd->name);
                    log_append(log, log_sz, msg);
                    changes++;
                }
            }
        }
        /* Number 0/1 → Bool */
        else if (fd->type == CWIST_FIELD_BOOL && cJSON_IsNumber(item) &&
                 (item->valuedouble == 0.0 || item->valuedouble == 1.0)) {
            cJSON *bj = item->valuedouble == 1.0 ? cJSON_CreateTrue() : cJSON_CreateFalse();
            if (bj && json_replace_item(obj, fd->name, bj)) {
                snprintf(msg, sizeof(msg), "[L2] '%s': num→bool; ", fd->name);
                log_append(log, log_sz, msg);
                changes++;
            }
        }
    }

    return changes;
}

int cwist_json_schema_align(cJSON *obj, const cwist_schema_t *schema, char *log, size_t log_sz) {
    /* The log is an output buffer: start it empty, so a caller's
     * uninitialized buffer is never scanned for its terminator. */
    if (log && log_sz) log[0] = '\0';
    return schema_align_append(obj, schema, log, log_sz);
}

/* ==========================================================================
 * Public API
 * ======================================================================== */

/**
 * @brief Recover malformed JSON using syntax repair, schema alignment, and an optional callback.
 *
 * The function first attempts a direct parse, then falls back to the internal
 * L1 syntax healer, and finally consults the user-provided SLLM callback when
 * configured. Each successful step records the recovery level, confidence, and
 * a short operator-facing log of the transformations that were applied.
 *
 * @param input Raw JSON text that may contain structural defects.
 * @param cfg Optional recovery configuration. NULL applies the built-in defaults.
 * @return Result structure describing the best recovery path that succeeded.
 */
cwist_heal_result_t cwist_json_heal(const char *input, const cwist_heal_config_t *cfg) {
    cwist_heal_result_t result;
    memset(&result, 0, sizeof(result));

    if (!input || cwist_json_has_nul_escape(input)) return result;

    double threshold = (cfg && cfg->threshold > 0.0) ? cfg->threshold : 0.8;

    /* ---- Try direct parse ---- */
    cJSON *parsed = cJSON_ParseWithOpts(input, NULL, true);
    if (parsed) {
        if (cfg && cfg->schema) {
            int changes =
                schema_align_append(parsed, cfg->schema, result.log, CWIST_HEAL_LOG_MAX);
            if (changes > 0) {
                result.healed = true;
                result.level = 2;
                result.confidence = 1.0;
            }
        }
        result.json = cJSON_PrintUnformatted(parsed);
        if (!result.healed) result.confidence = 1.0;
        cJSON_Delete(parsed);
        return result;
    }

    /* ---- L1: Syntax fix ---- */
    char *fixed = l1_heal(input, result.log, CWIST_HEAL_LOG_MAX);
    if (fixed) {
        parsed = cwist_json_has_nul_escape(fixed)
                     ? NULL
                     : cJSON_ParseWithOpts(fixed, NULL, true);
        cwist_free(fixed);
        if (parsed) {
            result.level = 1;
            result.healed = true;
            result.confidence = 0.9;

            if (cfg && cfg->schema) {
                int ch =
                    schema_align_append(parsed, cfg->schema, result.log, CWIST_HEAL_LOG_MAX);
                if (ch > 0) result.level = 2;
            }

            if (result.confidence >= threshold) result.json = cJSON_PrintUnformatted(parsed);

            cJSON_Delete(parsed);
            return result;
        }
    }

    /* ---- L3: SLLM callback ---- */
    if (cfg && cfg->sllm_fn) {
        char *recovered = cfg->sllm_fn(input, cfg->schema, cfg->sllm_userdata);
        if (recovered) {
            parsed = cwist_json_has_nul_escape(recovered)
                         ? NULL
                         : cJSON_ParseWithOpts(recovered, NULL, true);
            free(recovered); /* SLLM callback uses plain malloc per contract */
            if (parsed) {
                result.level = 3;
                result.healed = true;
                result.confidence = 0.7; /* heuristic */
                log_append(result.log, CWIST_HEAL_LOG_MAX, "[L3] SLLM recovery; ");

                if (result.confidence >= threshold) result.json = cJSON_PrintUnformatted(parsed);

                cJSON_Delete(parsed);
            }
        }
    }

    return result;
}

/**
 * @brief Free heap storage owned by a healing result.
 * @param r Result object previously populated by cwist_json_heal().
 */
void cwist_heal_result_free(cwist_heal_result_t *r) {
    if (!r) return;
    /* result.json comes from cJSON_PrintUnformatted and uses cJSON hooks. */
    if (r->json) {
        cJSON_free(r->json);
        r->json = NULL;
    }
}
