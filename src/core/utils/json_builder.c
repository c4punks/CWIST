#include <cwist/core/utils/json_builder.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/sys/err/cwist_err.h>
#include <cjson/cJSON.h>
#include "number_internal.h"
#include "simd_dispatch.h"
#include <inttypes.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

/**
 * @file json_builder.c
 * @brief Incremental JSON emission helpers backed by cwist_sstring.
 */

/**
 * @brief Allocate a new JSON builder with an empty output buffer.
 *
 * The builder keeps only a minimal amount of state: the backing string buffer
 * and whether the next value must be prefixed with a comma.
 *
 * @return Newly allocated builder, or NULL when allocation fails.
 */
/* #1677: the builder tracks which container it is in, so a value without
 * a key inside an object, or an end that does not match, fails
 * (cwist_json_get_raw() then returns NULL) instead of producing invalid
 * JSON. The public struct keeps its layout; the state follows it in the
 * same allocation. */
#define JB_MAX_DEPTH 256

typedef struct {
    cwist_json_builder pub; /* must stay first */
    unsigned depth;
    unsigned char in_object[JB_MAX_DEPTH / 8]; /* bit per level: 1 object, 0 array */
} jb_impl;

static jb_impl *jb_state(cwist_json_builder *b) {
    return (jb_impl *)b;
}

static void jb_fail(cwist_json_builder *b) {
    if (b->buffer) {
        cwist_sstring_destroy(b->buffer);
        b->buffer = NULL;
    }
}

static bool jb_top_is_object(const jb_impl *s) {
    if (s->depth == 0) return false;
    unsigned i = s->depth - 1;
    return (s->in_object[i / 8] >> (i % 8)) & 1;
}

/* Key rule for the value about to be written: only one root value is allowed,
 * so starting another at depth 0 after one finished fails the builder; inside
 * an object a key is required; inside an array or at the top level the key is
 * ignored. Returns the key to write. */
static const char *jb_value_key(cwist_json_builder *b, const char *key, bool *ok) {
    *ok = true;
    jb_impl *s = jb_state(b);
    if (s->depth == 0 && b->needs_comma) {
        *ok = false;
        jb_fail(b);
        return NULL;
    }
    if (!jb_top_is_object(s)) return NULL;
    if (!key) {
        *ok = false;
        jb_fail(b);
    }
    return key;
}

static bool jb_push(cwist_json_builder *b, bool object) {
    jb_impl *s = jb_state(b);
    if (s->depth >= JB_MAX_DEPTH) {
        jb_fail(b);
        return false;
    }
    unsigned i = s->depth++;
    if (object)
        s->in_object[i / 8] |= (unsigned char)(1u << (i % 8));
    else
        s->in_object[i / 8] &= (unsigned char)~(1u << (i % 8));
    return true;
}

static bool jb_pop(cwist_json_builder *b, bool object) {
    jb_impl *s = jb_state(b);
    if (s->depth == 0 || jb_top_is_object(s) != object) {
        jb_fail(b);
        return false;
    }
    s->depth--;
    return true;
}

cwist_json_builder *cwist_json_builder_create(void) {
    jb_impl *impl = (jb_impl *)cwist_alloc(sizeof(jb_impl));
    if (!impl) return NULL;
    memset(impl, 0, sizeof(*impl));
    cwist_json_builder *b = &impl->pub;
    b->buffer = cwist_sstring_create();
    if (!b->buffer) {
        cwist_free(b);
        return NULL;
    }
    b->needs_comma = false;
    return b;
}

/**
 * @brief Release a builder and its owned string buffer.
 * @param b Builder instance to destroy. NULL is ignored.
 */
void cwist_json_builder_destroy(cwist_json_builder *b) {
    if (b) {
        if (b->buffer) {
            cwist_sstring_destroy(b->buffer);
        }
        cwist_free(b);
    }
}

/**
 * @brief Append text to the builder, dropping the buffer on failure.
 *
 * A failed append (allocation failure) destroys the buffer and sets it to
 * NULL, so every later call is a no-op and cwist_json_get_raw() returns NULL
 * instead of truncated JSON (#972). The struct layout stays unchanged.
 *
 * @param b Builder to append to. NULL or a failed builder is ignored.
 * @param text NUL-terminated text to append.
 */
static void jb_append(cwist_json_builder *b, const char *text) {
    if (!b || !b->buffer) return;
    cwist_error_t err = cwist_sstring_append(b->buffer, text);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    if (!ok) {
        cwist_sstring_destroy(b->buffer);
        b->buffer = NULL;
    }
}

/**
 * @brief Append a comma separator when the builder is ready for the next value.
 *
 * Emits a comma only when the previous value or container was closed
 * (needs_comma set). Leaves the flag unchanged; callers reset it after
 * writing their value.
 *
 * @param b Builder whose buffer receives the comma. NULL or an invalid
 *          buffer is ignored.
 */
static void append_comma_if_needed(cwist_json_builder *b) {
    if (b && b->buffer && b->needs_comma) {
        jb_append(b, ",");
    }
}

/**
 * @brief Append a string to the buffer as a JSON string literal.
 *
 * Surrounds the payload with double quotes and escapes the mandatory JSON
 * control characters (quote, backslash, backspace, form feed, newline,
 * carriage return, tab). Remaining bytes below 0x20 are emitted as
 * \u00XX sequences; all other bytes pass through unmodified, so multi-byte
 * (e.g. UTF-8) content is not validated or re-encoded.
 *
 * @param b Builder whose buffer receives the literal.
 * @param str Payload to escape. NULL appends nothing.
 */
static void jb_append_len(cwist_json_builder *b, const char *data, size_t len) {
    if (!b || !b->buffer || !data || len == 0) return;
    cwist_error_t err = cwist_sstring_append_len(b->buffer, data, len);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    if (!ok) {
        cwist_sstring_destroy(b->buffer);
        b->buffer = NULL;
    }
}

static void append_json_escaped_str(cwist_json_builder *b, const char *str) {
    if (!str) return;
    jb_append_len(b, "\"", 1);
    size_t len = strlen(str);
    size_t pos = 0;
    const cwist_simd_ops_t *ops = len >= 16 ? cwist_simd_get_ops() : NULL;
    while (pos < len) {
        size_t rem = len - pos;
        size_t skip = 0;
        if (ops && rem >= 16) {
            skip = ops->find_json_escape(str + pos, rem);
        } else {
            while (skip < rem) {
                unsigned char c = (unsigned char)str[pos + skip];
                if (c < 0x20u || c == '"' || c == '\\') break;
                skip++;
            }
        }
        if (skip > 0) {
            jb_append_len(b, str + pos, skip);
            pos += skip;
        }
        if (pos >= len) break;
        unsigned char c = (unsigned char)str[pos++];
        switch (c) {
            case '"': jb_append_len(b, "\\\"", 2); break;
            case '\\': jb_append_len(b, "\\\\", 2); break;
            case '\b': jb_append_len(b, "\\b", 2); break;
            case '\f': jb_append_len(b, "\\f", 2); break;
            case '\n': jb_append_len(b, "\\n", 2); break;
            case '\r': jb_append_len(b, "\\r", 2); break;
            case '\t': jb_append_len(b, "\\t", 2); break;
            default: {
                char ucode[8];
                int n = snprintf(ucode, sizeof(ucode), "\\u%04x", c);
                if (n > 0) jb_append_len(b, ucode, (size_t)n);
                break;
            }
        }
    }
    jb_append_len(b, "\"", 1);
}

/**
 * @brief Append an escaped object member key followed by a colon separator.
 *
 * Does nothing when key is NULL, allowing callers to treat NULL as "array
 * element" without a separate branch.
 *
 * @param b Builder whose buffer receives the key. Assumed valid with a
 *          valid buffer.
 * @param key Member name to emit, or NULL to omit the key entirely.
 */
static void append_key_if_present(cwist_json_builder *b, const char *key) {
    if (key) {
        append_json_escaped_str(b, key);
        jb_append(b, ":");
    }
}

/**
 * @brief Begin a JSON object in the current builder context.
 * @param b Builder to update. NULL is ignored.
 */
void cwist_json_begin_object(cwist_json_builder *b) {
    cwist_json_begin_object_key(b, NULL);
}

/**
 * @brief Begin a JSON object as the value of an object member.
 * @param b Builder to update. NULL is ignored.
 * @param key Member name, or NULL to begin a bare object (same as
 *            cwist_json_begin_object()).
 */
void cwist_json_begin_object_key(cwist_json_builder *b, const char *key) {
    if (!b || !b->buffer) return;
    bool ok;
    key = jb_value_key(b, key, &ok);
    if (!ok || !jb_push(b, true)) return;
    append_comma_if_needed(b);
    append_key_if_present(b, key);
    jb_append(b, "{");
    b->needs_comma = false;
}

/**
 * @brief Close the current JSON object.
 * @param b Builder to update. NULL is ignored.
 */
void cwist_json_end_object(cwist_json_builder *b) {
    if (!b || !b->buffer || !jb_pop(b, true)) return;
    jb_append(b, "}");
    b->needs_comma = true;
}

/**
 * @brief Begin a JSON array, optionally as the value for an object key.
 * @param b Builder to update. NULL is ignored.
 * @param key Object member name, or NULL when emitting a bare array value.
 */
void cwist_json_begin_array(cwist_json_builder *b, const char *key) {
    if (!b || !b->buffer) return;
    bool ok;
    key = jb_value_key(b, key, &ok);
    if (!ok || !jb_push(b, false)) return;
    append_comma_if_needed(b);
    append_key_if_present(b, key);
    jb_append(b, "[");
    b->needs_comma = false;
}

/**
 * @brief Close the current JSON array.
 * @param b Builder to update. NULL is ignored.
 */
void cwist_json_end_array(cwist_json_builder *b) {
    if (!b || !b->buffer || !jb_pop(b, false)) return;
    jb_append(b, "]");
    b->needs_comma = true;
}

/**
 * @brief Append a JSON string value.
 * @param b Builder to update. NULL is ignored.
 * @param key Member name; required inside an object, ignored elsewhere.
 * @param value String payload to emit verbatim between quotes.
 */
void cwist_json_add_string(cwist_json_builder *b, const char *key, const char *value) {
    if (!b || !b->buffer) return;
    bool ok;
    key = jb_value_key(b, key, &ok);
    if (!ok) return;
    append_comma_if_needed(b);
    append_key_if_present(b, key);
    if (value) {
        append_json_escaped_str(b, value);
    } else {
        jb_append(b, "null");
    }
    b->needs_comma = true;
}

/**
 * @brief Append a JSON integer value.
 * @param b Builder to update. NULL is ignored.
 * @param key Member name; required inside an object, ignored elsewhere.
 * @param value Integer payload to format in base 10.
 */
void cwist_json_add_int(cwist_json_builder *b, const char *key, int value) {
    if (!b || !b->buffer) return;
    bool ok;
    key = jb_value_key(b, key, &ok);
    if (!ok) return;
    append_comma_if_needed(b);
    append_key_if_present(b, key);
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", value);
    jb_append(b, buf);
    b->needs_comma = true;
}

/**
 * @brief Append a JSON boolean literal.
 * @param b Builder to update. NULL is ignored.
 * @param key Member name; required inside an object, ignored elsewhere.
 * @param value Boolean payload to serialise as true or false.
 */
void cwist_json_add_bool(cwist_json_builder *b, const char *key, bool value) {
    if (!b || !b->buffer) return;
    bool ok;
    key = jb_value_key(b, key, &ok);
    if (!ok) return;
    append_comma_if_needed(b);
    append_key_if_present(b, key);
    jb_append(b, value ? "true" : "false");
    b->needs_comma = true;
}

/**
 * @brief Append a JSON null literal.
 * @param b Builder to update. NULL is ignored.
 * @param key Member name; required inside an object, ignored elsewhere.
 */
void cwist_json_add_null(cwist_json_builder *b, const char *key) {
    if (!b || !b->buffer) return;
    bool ok;
    key = jb_value_key(b, key, &ok);
    if (!ok) return;
    append_comma_if_needed(b);
    append_key_if_present(b, key);
    jb_append(b, "null");
    b->needs_comma = true;
}

static cwist_error_t jb_err(int16_t code) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = code;
    return err;
}

cwist_error_t cwist_json_add_int64(cwist_json_builder *b, const char *key, int64_t val) {
    if (!b || !b->buffer) return jb_err(CWIST_ERROR_INVALID_PARAM);
    bool ok;
    key = jb_value_key(b, key, &ok);
    if (!ok) return jb_err(CWIST_ERROR_INVALID_PARAM);
    append_comma_if_needed(b);
    append_key_if_present(b, key);
    char buf[32];
    snprintf(buf, sizeof(buf), "%" PRId64, val);
    jb_append(b, buf);
    if (!b->buffer) return jb_err(CWIST_ERROR_NOMEM);
    b->needs_comma = true;
    return jb_err(CWIST_SUCCESS);
}

cwist_error_t cwist_json_add_uint64(cwist_json_builder *b, const char *key, uint64_t val) {
    if (!b || !b->buffer) return jb_err(CWIST_ERROR_INVALID_PARAM);
    bool ok;
    key = jb_value_key(b, key, &ok);
    if (!ok) return jb_err(CWIST_ERROR_INVALID_PARAM);
    append_comma_if_needed(b);
    append_key_if_present(b, key);
    char buf[32];
    snprintf(buf, sizeof(buf), "%" PRIu64, val);
    jb_append(b, buf);
    if (!b->buffer) return jb_err(CWIST_ERROR_NOMEM);
    b->needs_comma = true;
    return jb_err(CWIST_SUCCESS);
}

cwist_error_t cwist_json_add_double(cwist_json_builder *b, const char *key, double val) {
    if (!b || !b->buffer) return jb_err(CWIST_ERROR_INVALID_PARAM);
    if (!cwist_number_double_is_finite(val)) return jb_err(CWIST_ERROR_INVALID_PARAM);
    bool ok;
    key = jb_value_key(b, key, &ok);
    if (!ok) return jb_err(CWIST_ERROR_INVALID_PARAM);
    append_comma_if_needed(b);
    append_key_if_present(b, key);
    char buf[64];
    cwist_number_format_double(buf, sizeof(buf), val);
    jb_append(b, buf);
    if (!b->buffer) return jb_err(CWIST_ERROR_NOMEM);
    b->needs_comma = true;
    return jb_err(CWIST_SUCCESS);
}

cwist_error_t cwist_json_add_raw(cwist_json_builder *b, const char *key, const char *raw_json) {
    if (!b || !b->buffer || !raw_json) return jb_err(CWIST_ERROR_INVALID_PARAM);
    const char *p = raw_json;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p == '\0') return jb_err(CWIST_ERROR_INVALID_PARAM);
    /* Validate that raw_json is exactly one syntactically valid JSON value
     * with no trailing garbage or sibling injection (#1896). */
    const char *parse_end = NULL;
    cJSON *parsed = cJSON_ParseWithOpts(raw_json, &parse_end, 1);
    if (!parsed) return jb_err(CWIST_ERROR_INVALID_PARAM);
    cJSON_Delete(parsed);
    bool ok;
    key = jb_value_key(b, key, &ok);
    if (!ok) return jb_err(CWIST_ERROR_INVALID_PARAM);
    append_comma_if_needed(b);
    append_key_if_present(b, key);
    jb_append(b, raw_json);
    if (!b->buffer) return jb_err(CWIST_ERROR_NOMEM);
    b->needs_comma = true;
    return jb_err(CWIST_SUCCESS);
}

/**
 * @brief Expose the builder's raw character buffer.
 * @param b Builder whose buffer should be observed.
 * @return Null-terminated JSON text, or NULL when the builder is invalid or
 *         an append failed (the output would have been truncated).
 */
const char *cwist_json_get_raw(cwist_json_builder *b) {
    if (!b || !b->buffer) return NULL;
    /* Containers still open: the text is not JSON yet. */
    if (jb_state(b)->depth != 0) return NULL;
    return b->buffer->data;
}
