/**
 * @file core_extra.c
 * @brief Node-API bindings for Wave 3C core, HTML/CSS, ORM, HTTP helper,
 *        scheduler, BDR, compression, JWT, NukeDB, log, shutdown, flash,
 *        and sequenced chunk utilities.
 */
#include "util.h"
#include <math.h>

static const napi_type_tag TAG_SSTRING = {0xaf88bc8bf9c1c843ULL, 0xc80bdca9ad365ad8ULL};
static const napi_type_tag TAG_JSON_BUILDER = {0x8b1716c621ea6cf8ULL, 0x6a8052c1b8576f30ULL};
static const napi_type_tag TAG_HTML_ELEMENT = {0xb6ab5ea5adf3a7daULL, 0x9d2f2b9e3235be3cULL};
static const napi_type_tag TAG_HTML_COMPONENT = {0x54e61a7d95ddc0eaULL, 0x9fb10228fbd56261ULL};
static const napi_type_tag TAG_CSS_SCOPE = {0x8a88c16ecedcf0feULL, 0x8bd56d0f22d37b3eULL};
static const napi_type_tag TAG_QUERY_MAP = {0xcd955691e783bc28ULL, 0xf96e22ed7a7b9fc0ULL};
static const napi_type_tag TAG_SCHEDULER = {0x82ed8d36e48a55e5ULL, 0x59505b469d43368aULL};
static const napi_type_tag TAG_TEST_CLIENT = {0x577e6fa74694b125ULL, 0x89d6b6b10444dbe7ULL};
static const napi_type_tag TAG_BDR = {0xae6d61974866dc07ULL, 0x787fa989c440ea9dULL};
static const napi_type_tag TAG_ARENA = {0x1e9fc59b7415de8fULL, 0xf1099c31ff2836d7ULL};
static const napi_type_tag TAG_ORM = {0xb8c386e9e9319d08ULL, 0xea4e429cb9abd4e4ULL};
static const napi_type_tag TAG_FLASH_STORE = {0x4e90d4cfa7d7a2f7ULL, 0x77e625348682d0dfULL};
static const napi_type_tag TAG_SEQ_ASSEMBLER = {0x298764cbf6b7132eULL, 0xf82233a1f2c6f7fbULL};

#include <limits.h>
#include <stdint.h>
#include <sys/socket.h>
#include <unistd.h>

/* --- Small local helpers -------------------------------------------------- */

static bool get_optional_text(napi_env env, napi_value value, char **out) {
    napi_valuetype type = napi_undefined;
    *out = NULL;
    if (napi_typeof(env, value, &type) != napi_ok) {
        throw_error(env, "cwist: cannot inspect argument type");
        return false;
    }
    if (type == napi_null || type == napi_undefined) return true;
    *out = get_text(env, value);
    return *out != NULL;
}

/* Copy a Buffer or UTF-8 string into a freshly malloc'd buffer (+NUL). */
static bool get_bytes_copy(napi_env env, napi_value value, char **out_buf, size_t *out_len) {
    bool is_buf = false;
    *out_buf = NULL;
    *out_len = 0;
    if (napi_is_buffer(env, value, &is_buf) != napi_ok) {
        throw_error(env, "cwist: cannot inspect buffer argument");
        return false;
    }
    if (is_buf) {
        void *data = NULL;
        size_t len = 0;
        if (napi_get_buffer_info(env, value, &data, &len) != napi_ok) {
            throw_error(env, "cwist: cannot read buffer argument");
            return false;
        }
        char *copy = malloc(len + 1);
        if (!copy) {
            throw_error(env, "cwist: out of memory");
            return false;
        }
        if (len > 0 && data) memcpy(copy, data, len);
        copy[len] = '\0';
        *out_buf = copy;
        *out_len = len;
        return true;
    }
    size_t len = 0;
    if (napi_get_value_string_utf8(env, value, NULL, 0, &len) != napi_ok) {
        throw_error(env, "cwist: expected a Buffer or string");
        return false;
    }
    char *copy = malloc(len + 1);
    if (!copy) {
        throw_error(env, "cwist: out of memory");
        return false;
    }
    if (napi_get_value_string_utf8(env, value, copy, len + 1, &len) != napi_ok) {
        free(copy);
        throw_error(env, "cwist: cannot read string argument");
        return false;
    }
    *out_buf = copy;
    *out_len = len;
    return true;
}

static napi_value make_string_or_null(napi_env env, const char *text) {
    napi_value out = NULL;
    if (text) {
        NAPI_OK(env, napi_create_string_utf8(env, text, NAPI_AUTO_LENGTH, &out));
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

static napi_value make_buffer_copy(napi_env env, const void *data, size_t len) {
    napi_value out = NULL;
    void *dst = NULL;
    NAPI_OK(env, napi_create_buffer_copy(env, len, len > 0 && data ? data : "", &dst, &out));
    return out;
}

static bool get_int64_arg(napi_env env, napi_value value, int64_t *out) {
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, value, &type) != napi_ok) {
        throw_error(env, "cwist: cannot inspect integer argument");
        return false;
    }
    if (type == napi_bigint) {
        bool lossless = false;
        if (napi_get_value_bigint_int64(env, value, out, &lossless) != napi_ok) {
            throw_error(env, "cwist: invalid BigInt argument");
            return false;
        }
        if (!lossless) {
            napi_throw_range_error(env, NULL, "value does not fit in int64");
            return false;
        }
        return true;
    }
    if (napi_get_value_int64(env, value, out) != napi_ok) {
        throw_error(env, "cwist: expected an integer or BigInt");
        return false;
    }
    return true;
}

static bool get_uint64_arg(napi_env env, napi_value value, uint64_t *out) {
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, value, &type) != napi_ok) {
        throw_error(env, "cwist: cannot inspect integer argument");
        return false;
    }
    if (type == napi_bigint) {
        bool lossless = false;
        if (napi_get_value_bigint_uint64(env, value, out, &lossless) != napi_ok) {
            throw_error(env, "cwist: invalid BigInt argument");
            return false;
        }
        if (!lossless) {
            napi_throw_range_error(env, NULL, "value does not fit in uint64");
            return false;
        }
        return true;
    }
    int64_t signed_val = 0;
    if (napi_get_value_int64(env, value, &signed_val) != napi_ok || signed_val < 0) {
        napi_throw_range_error(env, NULL, "expected a non-negative integer or uint64 BigInt");
        return false;
    }
    *out = (uint64_t)signed_val;
    return true;
}

static napi_value sstring_to_js_and_destroy(napi_env env, cwist_sstring *s) {
    napi_value out = NULL;
    if (!s) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_status st = napi_create_string_utf8(env, s->data ? s->data : "", s->size, &out);
    cwist_sstring_destroy(s);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create string from sstring");
    return out;
}

/* Temporary schema parser mirroring schema.c layout:
 * [[type, required, name, alias, ...], ...] */
typedef struct temp_schema {
    cwist_schema_t schema;
    uint32_t count;
    cwist_schema_field_t *fields;
} temp_schema;

static void temp_schema_free(temp_schema *ts) {
    if (!ts) return;
    for (uint32_t i = 0; i < ts->count; i++) {
        free((char *)ts->fields[i].name);
        for (int a = 0; a < CWIST_SCHEMA_MAX_ALIASES; a++) {
            free((char *)ts->fields[i].aliases[a]);
        }
    }
    free(ts->fields);
    ts->fields = NULL;
    ts->count = 0;
}

static bool temp_schema_parse(napi_env env, napi_value arr, temp_schema *ts) {
    memset(ts, 0, sizeof(*ts));
    uint32_t count = 0;
    if (napi_get_array_length(env, arr, &count) != napi_ok) {
        throw_error(env, "cwist: schema must be an array");
        return false;
    }
    if (count > 0) {
        ts->fields = calloc(count, sizeof(cwist_schema_field_t));
        if (!ts->fields) {
            throw_error(env, "cwist: out of memory");
            return false;
        }
    }
    ts->count = count;
    ts->schema.fields = ts->fields;
    ts->schema.field_count = (int)count;
    for (uint32_t i = 0; i < count; i++) {
        napi_value item, v;
        uint32_t len = 0;
        int32_t type = 0;
        if (napi_get_element(env, arr, i, &item) != napi_ok ||
            napi_get_array_length(env, item, &len) != napi_ok || len < 3 ||
            len > 3 + CWIST_SCHEMA_MAX_ALIASES ||
            napi_get_element(env, item, 0, &v) != napi_ok ||
            napi_get_value_int32(env, v, &type) != napi_ok ||
            napi_get_element(env, item, 1, &v) != napi_ok ||
            napi_get_value_bool(env, v, &ts->fields[i].required) != napi_ok) {
            temp_schema_free(ts);
            throw_error(env, "cwist: invalid schema field descriptor");
            return false;
        }
        ts->fields[i].type = (cwist_field_type_t)type;
        for (uint32_t j = 2; j < len; j++) {
            if (napi_get_element(env, item, j, &v) != napi_ok) {
                temp_schema_free(ts);
                throw_error(env, "cwist: cannot read schema field name");
                return false;
            }
            char *text = get_text(env, v);
            if (!text) {
                temp_schema_free(ts);
                return false;
            }
            if (j == 2) {
                ts->fields[i].name = text;
            } else {
                ts->fields[i].aliases[j - 3] = text;
            }
        }
    }
    return true;
}

static void populate_query_map_from_object(napi_env env, napi_value obj, cwist_query_map *map) {
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, obj, &type) != napi_ok || type != napi_object) return;
    bool is_arr = false;
    if (napi_is_array(env, obj, &is_arr) != napi_ok || is_arr) return;
    napi_value keys;
    uint32_t key_count = 0;
    if (napi_get_property_names(env, obj, &keys) != napi_ok ||
        napi_get_array_length(env, keys, &key_count) != napi_ok) {
        return;
    }
    for (uint32_t i = 0; i < key_count; i++) {
        napi_value k, v;
        if (napi_get_element(env, keys, i, &k) != napi_ok ||
            napi_get_property(env, obj, k, &v) != napi_ok) {
            continue;
        }
        char *ks = get_text(env, k);
        char *vs = ks ? get_text(env, v) : NULL;
        if (ks && vs) cwist_query_map_set(map, ks, vs);
        free(vs);
        free(ks);
    }
}

static bool has_named_prop(napi_env env, napi_value obj, const char *name, napi_value *out) {
    bool has = false;
    if (napi_has_named_property(env, obj, name, &has) != napi_ok || !has) return false;
    if (napi_get_named_property(env, obj, name, out) != napi_ok) return false;
    napi_valuetype t = napi_undefined;
    if (napi_typeof(env, *out, &t) != napi_ok || t == napi_undefined) return false;
    return true;
}

static bool read_kv_array(napi_env env, napi_value val, cwist_test_client_kv **out_kvs,
                          size_t *out_count, char ***out_ptrs, size_t *out_ptrs_count) {
    *out_kvs = NULL;
    *out_count = 0;
    *out_ptrs = NULL;
    *out_ptrs_count = 0;
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, val, &type) != napi_ok || type == napi_null || type == napi_undefined) {
        return true;
    }
    bool is_arr = false;
    if (napi_is_array(env, val, &is_arr) != napi_ok) return false;
    if (is_arr) {
        uint32_t len = 0;
        if (napi_get_array_length(env, val, &len) != napi_ok) return false;
        if (len == 0) return true;
        cwist_test_client_kv *kvs = calloc(len, sizeof(*kvs));
        char **ptrs = calloc((size_t)len * 2, sizeof(*ptrs));
        if (!kvs || !ptrs) {
            free(kvs);
            free(ptrs);
            throw_error(env, "cwist: out of memory");
            return false;
        }
        size_t pc = 0;
        for (uint32_t i = 0; i < len; i++) {
            napi_value pair, kv0, kv1;
            if (napi_get_element(env, val, i, &pair) != napi_ok ||
                napi_get_element(env, pair, 0, &kv0) != napi_ok ||
                napi_get_element(env, pair, 1, &kv1) != napi_ok) {
                for (size_t j = 0; j < pc; j++) free(ptrs[j]);
                free(ptrs);
                free(kvs);
                throw_error(env, "cwist: expected [key, value] pairs");
                return false;
            }
            char *k = get_text(env, kv0);
            char *v = k ? get_text(env, kv1) : NULL;
            if (!v) {
                free(k);
                for (size_t j = 0; j < pc; j++) free(ptrs[j]);
                free(ptrs);
                free(kvs);
                return false;
            }
            ptrs[pc++] = k;
            ptrs[pc++] = v;
            kvs[i].key = k;
            kvs[i].value = v;
        }
        *out_kvs = kvs;
        *out_count = len;
        *out_ptrs = ptrs;
        *out_ptrs_count = pc;
        return true;
    }
    if (type == napi_object) {
        napi_value keys;
        uint32_t len = 0;
        if (napi_get_property_names(env, val, &keys) != napi_ok ||
            napi_get_array_length(env, keys, &len) != napi_ok) {
            return false;
        }
        if (len == 0) return true;
        cwist_test_client_kv *kvs = calloc(len, sizeof(*kvs));
        char **ptrs = calloc((size_t)len * 2, sizeof(*ptrs));
        if (!kvs || !ptrs) {
            free(kvs);
            free(ptrs);
            throw_error(env, "cwist: out of memory");
            return false;
        }
        size_t pc = 0;
        for (uint32_t i = 0; i < len; i++) {
            napi_value k_val, v_val;
            if (napi_get_element(env, keys, i, &k_val) != napi_ok ||
                napi_get_property(env, val, k_val, &v_val) != napi_ok) {
                for (size_t j = 0; j < pc; j++) free(ptrs[j]);
                free(ptrs);
                free(kvs);
                return false;
            }
            char *k = get_text(env, k_val);
            char *v = k ? get_text(env, v_val) : NULL;
            if (!v) {
                free(k);
                for (size_t j = 0; j < pc; j++) free(ptrs[j]);
                free(ptrs);
                free(kvs);
                return false;
            }
            ptrs[pc++] = k;
            ptrs[pc++] = v;
            kvs[i].key = k;
            kvs[i].value = v;
        }
        *out_kvs = kvs;
        *out_count = len;
        *out_ptrs = ptrs;
        *out_ptrs_count = pc;
        return true;
    }
    throw_error(env, "cwist: expected an array or object of key/value pairs");
    return false;
}

static void free_kv_array(cwist_test_client_kv *kvs, char **ptrs, size_t ptrs_count) {
    for (size_t i = 0; i < ptrs_count; i++) free(ptrs[i]);
    free(ptrs);
    free(kvs);
}

/* --- 1. cwist_sstring_* --------------------------------------------------- */

typedef struct js_sstring {
    cwist_sstring *str;
    bool owns_struct;
    char *borrowed;
} js_sstring;

static void sstring_release(js_sstring *s) {
    if (!s) return;
    if (s->str) {
        cwist_sstring_destroy(s->str);
        if (s->owns_struct) free(s->str);
        s->str = NULL;
    }
    free(s->borrowed);
    s->borrowed = NULL;
}

static void sstring_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_sstring *s = (js_sstring *)data;
    sstring_release(s);
    free(s);
}

static js_sstring *require_sstring(napi_env env, napi_value value) {
    js_sstring *s = get_handle(env, value, &TAG_SSTRING);
    if (!s) return NULL;
    if (!s->str) {
        throw_error(env, "cwist: sstring is destroyed");
        return NULL;
    }
    return s;
}

static napi_value wrap_sstring(napi_env env, cwist_sstring *raw, bool owns_struct) {
    js_sstring *s = calloc(1, sizeof(*s));
    if (!s || !raw) {
        if (raw) {
            cwist_sstring_destroy(raw);
            if (owns_struct) free(raw);
        }
        free(s);
        return throw_error(env, "cwist: cannot allocate sstring handle");
    }
    s->str = raw;
    s->owns_struct = owns_struct;
    napi_value handle = NULL;
    if (make_handle(env, s, sstring_finalize, &TAG_SSTRING, &handle) != napi_ok) {
        sstring_release(s);
        free(s);
        return throw_error(env, "cwist: cannot create sstring handle");
    }
    return handle;
}

static napi_value sstring_create(napi_env env, napi_callback_info info) {
    (void)info;
    return wrap_sstring(env, cwist_sstring_create(), false);
}

static napi_value sstring_init_common(napi_env env, bool escaped) {
    cwist_sstring *raw = calloc(1, sizeof(*raw));
    if (!raw) return throw_error(env, "cwist: out of memory");
    cwist_error_t err = escaped ? cwist_sstring_init_escaped(raw) : cwist_sstring_init(raw);
    if (take_error(err)) {
        free(raw);
        return throw_error(env, "cwist_sstring_init failed");
    }
    return wrap_sstring(env, raw, true);
}

static napi_value sstring_init(napi_env env, napi_callback_info info) {
    (void)info;
    return sstring_init_common(env, false);
}

static napi_value sstring_init_escaped(napi_env env, napi_callback_info info) {
    (void)info;
    return sstring_init_common(env, true);
}

static napi_value sstring_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_sstring *s = get_handle(env, argv[0], &TAG_SSTRING);
    if (!s) return NULL;
    sstring_release(s);
    return NULL;
}

static napi_value sstring_assign(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    char *text = get_text(env, argv[1]);
    if (!text) return NULL;
    bool ok = !take_error(cwist_sstring_assign(s->str, text));
    free(text);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value sstring_assign_len(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    char *buf = NULL;
    size_t len = 0;
    if (!get_bytes_copy(env, argv[1], &buf, &len)) return NULL;
    bool ok = !take_error(cwist_sstring_assign_len(s->str, buf, len));
    free(buf);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value sstring_append(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    char *text = get_text(env, argv[1]);
    if (!text) return NULL;
    bool ok = !take_error(cwist_sstring_append(s->str, text));
    free(text);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value sstring_append_len(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    char *buf = NULL;
    size_t len = 0;
    if (!get_bytes_copy(env, argv[1], &buf, &len)) return NULL;
    bool ok = !take_error(cwist_sstring_append_len(s->str, buf, len));
    free(buf);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value sstring_append_escaped(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    char *text = get_text(env, argv[1]);
    if (!text) return NULL;
    bool ok = !take_error(cwist_sstring_append_escaped(s->str, text));
    free(text);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value sstring_append_sstring(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_sstring *dst = require_sstring(env, argv[0]);
    js_sstring *src = dst ? require_sstring(env, argv[1]) : NULL;
    if (!src) return NULL;
    bool ok = !take_error(cwist_sstring_append_sstring(dst->str, src->str));
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value sstring_append_sstring_escaped(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_sstring *dst = require_sstring(env, argv[0]);
    js_sstring *src = dst ? require_sstring(env, argv[1]) : NULL;
    if (!src) return NULL;
    bool ok = !take_error(cwist_sstring_append_sstring_escaped(dst->str, src->str));
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value sstring_borrow(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    char *copy = NULL;
    size_t len = 0;
    if (!get_bytes_copy(env, argv[1], &copy, &len)) return NULL;
    char *old = s->borrowed;
    bool ok = !take_error(cwist_sstring_borrow(s->str, copy, len));
    if (ok) {
        s->borrowed = copy;
        free(old);
    } else {
        free(copy);
    }
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value sstring_adopt_len(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    char *tmp = NULL;
    size_t len = 0;
    if (!get_bytes_copy(env, argv[1], &tmp, &len)) return NULL;
    char *owned = cwist_alloc(len + 1);
    if (!owned) {
        free(tmp);
        return throw_error(env, "cwist: out of memory");
    }
    if (len > 0) memcpy(owned, tmp, len);
    owned[len] = '\0';
    free(tmp);
    bool ok = !take_error(cwist_sstring_adopt_len(s->str, owned, len));
    if (!ok) cwist_free(owned);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value sstring_adopt_region(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    double offset_d = 0.0, len_d = 0.0;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    NAPI_OK(env, napi_get_value_double(env, argv[2], &offset_d));
    NAPI_OK(env, napi_get_value_double(env, argv[3], &len_d));
    char *tmp = NULL;
    size_t total = 0;
    if (!get_bytes_copy(env, argv[1], &tmp, &total)) return NULL;
    if (!isfinite(offset_d) || !isfinite(len_d) || offset_d < 0.0 || len_d < 0.0 ||
        offset_d > (double)SIZE_MAX || len_d > (double)SIZE_MAX) {
        free(tmp);
        napi_throw_range_error(env, NULL, "offset and length must be finite non-negative sizes");
        return NULL;
    }
    size_t offset = (size_t)offset_d;
    size_t len = (size_t)len_d;
    if (offset > total || len > total - offset) {
        free(tmp);
        napi_throw_range_error(env, NULL, "region exceeds buffer length");
        return NULL;
    }
    char *base = cwist_alloc(total + 1);
    if (!base) {
        free(tmp);
        return throw_error(env, "cwist: out of memory");
    }
    if (total > 0) memcpy(base, tmp, total);
    base[total] = '\0';
    free(tmp);
    bool ok = !take_error(cwist_sstring_adopt_region(s->str, base, offset, len));
    if (!ok) cwist_free(base);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value sstring_ltrim(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    NAPI_OK(env, napi_get_boolean(env, !take_error(cwist_sstring_ltrim(s->str)), &out));
    return out;
}

static napi_value sstring_rtrim(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    NAPI_OK(env, napi_get_boolean(env, !take_error(cwist_sstring_rtrim(s->str)), &out));
    return out;
}

static napi_value sstring_trim(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    NAPI_OK(env, napi_get_boolean(env, !take_error(cwist_sstring_trim(s->str)), &out));
    return out;
}

static napi_value sstring_change_size(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    double size_d = 0.0;
    bool blow_data = false;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    NAPI_OK(env, napi_get_value_double(env, argv[1], &size_d));
    NAPI_OK(env, napi_get_value_bool(env, argv[2], &blow_data));
    if (size_d < 0.0) {
        napi_throw_range_error(env, NULL, "size must be non-negative");
        return NULL;
    }
    bool ok = !take_error(cwist_sstring_change_size(s->str, (size_t)size_d, blow_data));
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value sstring_seek(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    int32_t location = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &location));
    if (!s->str->data || location < 0 || (size_t)location >= s->str->size) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    char *buf = malloc(s->str->size + 1);
    if (!buf) return throw_error(env, "cwist: out of memory");
    bool failed = take_error(cwist_sstring_seek(s->str, buf, location));
    if (failed) {
        free(buf);
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_status st = napi_create_string_utf8(env, buf, NAPI_AUTO_LENGTH, &out);
    free(buf);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create string");
    return out;
}

static napi_value sstring_copy(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    if (!s->str->data) {
        NAPI_OK(env, napi_create_string_utf8(env, "", 0, &out));
        return out;
    }
    char *buf = malloc(s->str->size + 1);
    if (!buf) return throw_error(env, "cwist: out of memory");
    bool failed = take_error(cwist_sstring_copy(s->str, buf));
    if (failed) {
        free(buf);
        return throw_error(env, "cwist_sstring_copy failed");
    }
    napi_status st = napi_create_string_utf8(env, buf, NAPI_AUTO_LENGTH, &out);
    free(buf);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create string");
    return out;
}

static napi_value sstring_copy_sstring(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_sstring *dst = require_sstring(env, argv[0]);
    js_sstring *src = dst ? require_sstring(env, argv[1]) : NULL;
    if (!src) return NULL;
    bool ok = !take_error(cwist_sstring_copy_sstring(dst->str, src->str));
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value sstring_compare(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    char *other = get_text(env, argv[1]);
    if (!other) return NULL;
    int cmp = cwist_sstring_compare(s->str, other);
    free(other);
    NAPI_OK(env, napi_create_int32(env, cmp, &out));
    return out;
}

static napi_value sstring_compare_sstring(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_sstring *left = require_sstring(env, argv[0]);
    js_sstring *right = left ? require_sstring(env, argv[1]) : NULL;
    if (!right) return NULL;
    NAPI_OK(env, napi_create_int32(env, cwist_sstring_compare_sstring(left->str, right->str), &out));
    return out;
}

static napi_value sstring_get_size(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    NAPI_OK(env, napi_create_double(env, (double)cwist_sstring_get_size(s->str), &out));
    return out;
}

static napi_value sstring_substr(napi_env env, napi_callback_info info) {
    napi_value argv[3], out = NULL;
    int32_t start = 0, length = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &start));
    NAPI_OK(env, napi_get_value_int32(env, argv[2], &length));
    cwist_sstring *sub = cwist_sstring_substr(s->str, start, length);
    if (!sub) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    return wrap_sstring(env, sub, false);
}

static napi_value sstring_to_string(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_sstring *s = require_sstring(env, argv[0]);
    if (!s) return NULL;
    NAPI_OK(env, napi_create_string_utf8(env, s->str->data ? s->str->data : "", s->str->size, &out));
    return out;
}

/* --- 2. cwist_json_* ------------------------------------------------------ */

typedef struct js_json_builder {
    cwist_json_builder *b;
} js_json_builder;

static void json_builder_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_json_builder *jb = (js_json_builder *)data;
    if (jb->b) {
        cwist_json_builder_destroy(jb->b);
        jb->b = NULL;
    }
    free(jb);
}

static cwist_json_builder *require_json_builder(napi_env env, napi_value value) {
    js_json_builder *jb = get_handle(env, value, &TAG_JSON_BUILDER);
    if (!jb) return NULL;
    if (!jb->b) {
        throw_error(env, "cwist: JSON builder is destroyed");
        return NULL;
    }
    return jb->b;
}

static napi_value json_builder_create(napi_env env, napi_callback_info info) {
    (void)info;
    js_json_builder *jb = malloc(sizeof(*jb));
    cwist_json_builder *raw = jb ? cwist_json_builder_create() : NULL;
    if (!jb || !raw) {
        free(jb);
        return throw_error(env, "cwist_json_builder_create failed");
    }
    jb->b = raw;
    napi_value handle = NULL;
    if (make_handle(env, jb, json_builder_finalize, &TAG_JSON_BUILDER, &handle) != napi_ok) {
        cwist_json_builder_destroy(raw);
        free(jb);
        return throw_error(env, "cwist: cannot create JSON builder handle");
    }
    return handle;
}

static napi_value json_builder_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_json_builder *jb = get_handle(env, argv[0], &TAG_JSON_BUILDER);
    if (!jb) return NULL;
    if (jb->b) {
        cwist_json_builder_destroy(jb->b);
        jb->b = NULL;
    }
    return NULL;
}

static napi_value json_begin_object(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_json_builder *b = require_json_builder(env, argv[0]);
    if (!b) return NULL;
    cwist_json_begin_object(b);
    return NULL;
}

static napi_value json_begin_object_key(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_json_builder *b = require_json_builder(env, argv[0]);
    if (!b) return NULL;
    char *key = NULL;
    if (!get_optional_text(env, argv[1], &key)) return NULL;
    cwist_json_begin_object_key(b, key);
    free(key);
    return NULL;
}

static napi_value json_end_object(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_json_builder *b = require_json_builder(env, argv[0]);
    if (!b) return NULL;
    cwist_json_end_object(b);
    return NULL;
}

static napi_value json_begin_array(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_json_builder *b = require_json_builder(env, argv[0]);
    if (!b) return NULL;
    char *key = NULL;
    if (!get_optional_text(env, argv[1], &key)) return NULL;
    cwist_json_begin_array(b, key);
    free(key);
    return NULL;
}

static napi_value json_end_array(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_json_builder *b = require_json_builder(env, argv[0]);
    if (!b) return NULL;
    cwist_json_end_array(b);
    return NULL;
}

static napi_value json_add_string(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_json_builder *b = require_json_builder(env, argv[0]);
    if (!b) return NULL;
    char *key = NULL;
    if (!get_optional_text(env, argv[1], &key)) return NULL;
    char *val = get_text(env, argv[2]);
    if (!val) {
        free(key);
        return NULL;
    }
    cwist_json_add_string(b, key, val);
    free(val);
    free(key);
    return NULL;
}

static napi_value json_add_int(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    int32_t val = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_json_builder *b = require_json_builder(env, argv[0]);
    if (!b) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[2], &val));
    char *key = NULL;
    if (!get_optional_text(env, argv[1], &key)) return NULL;
    cwist_json_add_int(b, key, val);
    free(key);
    return NULL;
}

static napi_value json_add_bool(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    bool val = false;
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_json_builder *b = require_json_builder(env, argv[0]);
    if (!b) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[2], &val));
    char *key = NULL;
    if (!get_optional_text(env, argv[1], &key)) return NULL;
    cwist_json_add_bool(b, key, val);
    free(key);
    return NULL;
}

static napi_value json_add_null(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_json_builder *b = require_json_builder(env, argv[0]);
    if (!b) return NULL;
    char *key = NULL;
    if (!get_optional_text(env, argv[1], &key)) return NULL;
    cwist_json_add_null(b, key);
    free(key);
    return NULL;
}

static napi_value json_add_int64(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    int64_t val = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_json_builder *b = require_json_builder(env, argv[0]);
    if (!b || !get_int64_arg(env, argv[2], &val)) return NULL;
    char *key = NULL;
    if (!get_optional_text(env, argv[1], &key)) return NULL;
    bool ok = !take_error(cwist_json_add_int64(b, key, val));
    free(key);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value json_add_uint64(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    uint64_t val = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_json_builder *b = require_json_builder(env, argv[0]);
    if (!b || !get_uint64_arg(env, argv[2], &val)) return NULL;
    char *key = NULL;
    if (!get_optional_text(env, argv[1], &key)) return NULL;
    bool ok = !take_error(cwist_json_add_uint64(b, key, val));
    free(key);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value json_add_double(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    double val = 0.0;
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_json_builder *b = require_json_builder(env, argv[0]);
    if (!b) return NULL;
    NAPI_OK(env, napi_get_value_double(env, argv[2], &val));
    char *key = NULL;
    if (!get_optional_text(env, argv[1], &key)) return NULL;
    bool ok = !take_error(cwist_json_add_double(b, key, val));
    free(key);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value json_add_raw(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_json_builder *b = require_json_builder(env, argv[0]);
    if (!b) return NULL;
    char *key = NULL;
    if (!get_optional_text(env, argv[1], &key)) return NULL;
    char *raw = get_text(env, argv[2]);
    if (!raw) {
        free(key);
        return NULL;
    }
    bool ok = !take_error(cwist_json_add_raw(b, key, raw));
    free(raw);
    free(key);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value json_get_raw(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_json_builder *b = require_json_builder(env, argv[0]);
    if (!b) return NULL;
    return make_string_or_null(env, cwist_json_get_raw(b));
}

static napi_value json_schema_align(napi_env env, napi_callback_info info) {
    napi_value argv[2], obj, v_count, v_json, v_log;
    if (!get_args(env, info, 2, argv)) return NULL;
    char *json_text = get_text(env, argv[0]);
    if (!json_text) return NULL;
    temp_schema ts;
    if (!temp_schema_parse(env, argv[1], &ts)) {
        free(json_text);
        return NULL;
    }
    cJSON *parsed = cJSON_Parse(json_text);
    free(json_text);
    if (!parsed) {
        temp_schema_free(&ts);
        return throw_error(env, "cwist: invalid JSON input");
    }
    char log[CWIST_HEAL_LOG_MAX];
    log[0] = '\0';
    int modified = cwist_json_schema_align(parsed, &ts.schema, log, sizeof(log));
    temp_schema_free(&ts);
    char *printed = cJSON_PrintUnformatted(parsed);
    cJSON_Delete(parsed);
    if (!printed) return throw_error(env, "cwist: out of memory");
    bool ok = napi_create_object(env, &obj) == napi_ok &&
              napi_create_int32(env, modified, &v_count) == napi_ok &&
              napi_create_string_utf8(env, printed, NAPI_AUTO_LENGTH, &v_json) == napi_ok &&
              napi_create_string_utf8(env, log, NAPI_AUTO_LENGTH, &v_log) == napi_ok &&
              napi_set_named_property(env, obj, "modified", v_count) == napi_ok &&
              napi_set_named_property(env, obj, "json", v_json) == napi_ok &&
              napi_set_named_property(env, obj, "log", v_log) == napi_ok;
    cJSON_free(printed);
    return ok ? obj : throw_error(env, "cwist: cannot build schema align result");
}

/* --- 3. cwist_html_* ------------------------------------------------------ */

typedef struct js_html_element {
    cwist_html_element_t *el;
} js_html_element;

static void html_element_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_html_element *e = (js_html_element *)data;
    if (e->el) {
        cwist_html_element_destroy(e->el);
        e->el = NULL;
    }
    free(e);
}

static js_html_element *require_html_element_box(napi_env env, napi_value value) {
    js_html_element *e = get_handle(env, value, &TAG_HTML_ELEMENT);
    if (!e) return NULL;
    if (!e->el) {
        throw_error(env, "cwist: HTML element is destroyed or owned by a parent");
        return NULL;
    }
    return e;
}

static napi_value wrap_html_element(napi_env env, cwist_html_element_t *raw) {
    js_html_element *e = malloc(sizeof(*e));
    if (!e || !raw) {
        if (raw) cwist_html_element_destroy(raw);
        free(e);
        return throw_error(env, "cwist: cannot create HTML element handle");
    }
    e->el = raw;
    napi_value handle = NULL;
    if (make_handle(env, e, html_element_finalize, &TAG_HTML_ELEMENT, &handle) != napi_ok) {
        cwist_html_element_destroy(raw);
        free(e);
        return throw_error(env, "cwist: cannot wrap HTML element handle");
    }
    return handle;
}

static napi_value html_element_create(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    char *tag = get_text(env, argv[0]);
    if (!tag) return NULL;
    cwist_html_element_t *raw = cwist_html_element_create(tag);
    free(tag);
    if (!raw) return throw_error(env, "cwist_html_element_create failed");
    return wrap_html_element(env, raw);
}

static napi_value html_element_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_html_element *e = get_handle(env, argv[0], &TAG_HTML_ELEMENT);
    if (!e) return NULL;
    if (e->el) {
        cwist_html_element_destroy(e->el);
        e->el = NULL;
    }
    return NULL;
}

static napi_value html_element_add_attr(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_html_element *e = require_html_element_box(env, argv[0]);
    if (!e) return NULL;
    char *key = get_text(env, argv[1]);
    char *val = key ? get_text(env, argv[2]) : NULL;
    if (!val) {
        free(key);
        return NULL;
    }
    cwist_html_element_add_attr(e->el, key, val);
    free(val);
    free(key);
    return NULL;
}

static napi_value html_element_set_id(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_html_element *e = require_html_element_box(env, argv[0]);
    if (!e) return NULL;
    char *id = get_text(env, argv[1]);
    if (!id) return NULL;
    cwist_html_element_set_id(e->el, id);
    free(id);
    return NULL;
}

static napi_value html_element_add_class(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_html_element *e = require_html_element_box(env, argv[0]);
    if (!e) return NULL;
    char *cls = get_text(env, argv[1]);
    if (!cls) return NULL;
    cwist_html_element_add_class(e->el, cls);
    free(cls);
    return NULL;
}

static napi_value html_element_set_text(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_html_element *e = require_html_element_box(env, argv[0]);
    if (!e) return NULL;
    char *text = get_text(env, argv[1]);
    if (!text) return NULL;
    cwist_html_element_set_text(e->el, text);
    free(text);
    return NULL;
}

static napi_value html_element_add_child(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_html_element *parent = require_html_element_box(env, argv[0]);
    js_html_element *child = parent ? require_html_element_box(env, argv[1]) : NULL;
    if (!child) return NULL;
    if (parent == child || parent->el == child->el) {
        return throw_error(env, "cwist: cannot attach an HTML element to itself");
    }
    int before = parent->el->child_count;
    cwist_html_element_add_child(parent->el, child->el);
    if (parent->el->child_count != before + 1) {
        return throw_error(env, "cwist_html_element_add_child failed");
    }
    /* Ownership transferred to parent; clear child handle to prevent UAF/double-free. */
    child->el = NULL;
    return NULL;
}

static napi_value html_render(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_html_element *e = require_html_element_box(env, argv[0]);
    if (!e) return NULL;
    return sstring_to_js_and_destroy(env, cwist_html_render(e->el));
}

typedef struct ce_component_props {
    const char *tag;
    const char *id;
    const char *class_name;
    const char *text;
} ce_component_props;

static cwist_html_element_t *ce_component_render(const void *props_ptr,
                                                 cwist_html_element_t **children,
                                                 size_t child_count) {
    const ce_component_props *props = (const ce_component_props *)props_ptr;
    const char *tag = (props && props->tag && props->tag[0]) ? props->tag : "div";
    cwist_html_element_t *root = cwist_html_element_create(tag);
    if (!root) {
        for (size_t i = 0; i < child_count; i++) cwist_html_element_destroy(children[i]);
        return NULL;
    }
    if (props) {
        if (props->id && props->id[0]) cwist_html_element_set_id(root, props->id);
        if (props->class_name && props->class_name[0]) {
            cwist_html_element_add_class(root, props->class_name);
        }
        if (props->text) cwist_html_element_set_text(root, props->text);
    }
    for (size_t i = 0; i < child_count; i++) {
        if (!children[i]) continue;
        int before = root->child_count;
        cwist_html_element_add_child(root, children[i]);
        if (root->child_count != before + 1) cwist_html_element_destroy(children[i]);
    }
    return root;
}

typedef struct js_html_component {
    cwist_html_component_t *comp;
} js_html_component;

static void html_component_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_html_component *c = (js_html_component *)data;
    if (c->comp) {
        cwist_html_component_destroy(c->comp);
        c->comp = NULL;
    }
    free(c);
}

static cwist_html_component_t *require_html_component(napi_env env, napi_value value) {
    js_html_component *c = get_handle(env, value, &TAG_HTML_COMPONENT);
    if (!c) return NULL;
    if (!c->comp) {
        throw_error(env, "cwist: HTML component is destroyed");
        return NULL;
    }
    return c->comp;
}

static napi_value html_component_create(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    char *name = get_text(env, argv[0]);
    if (!name) return NULL;
    js_html_component *c = malloc(sizeof(*c));
    cwist_html_component_t *raw = c ? cwist_html_component_create(name, ce_component_render) : NULL;
    free(name);
    if (!c || !raw) {
        free(c);
        return throw_error(env, "cwist_html_component_create failed");
    }
    c->comp = raw;
    napi_value handle = NULL;
    if (make_handle(env, c, html_component_finalize, &TAG_HTML_COMPONENT, &handle) != napi_ok) {
        cwist_html_component_destroy(raw);
        free(c);
        return throw_error(env, "cwist: cannot create HTML component handle");
    }
    return handle;
}

static napi_value html_component_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_html_component *c = get_handle(env, argv[0], &TAG_HTML_COMPONENT);
    if (!c) return NULL;
    if (c->comp) {
        cwist_html_component_destroy(c->comp);
        c->comp = NULL;
    }
    return NULL;
}

static napi_value html_component_name(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_html_component_t *comp = require_html_component(env, argv[0]);
    if (!comp) return NULL;
    return make_string_or_null(env, cwist_html_component_name(comp));
}

static napi_value html_component_instantiate(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_html_component_t *comp = require_html_component(env, argv[0]);
    if (!comp) return NULL;
    char *tag = NULL, *id = NULL, *cls = NULL, *text = NULL;
    napi_valuetype pt = napi_undefined;
    if (napi_typeof(env, argv[1], &pt) != napi_ok) return throw_error(env, "cwist: invalid props");
    if (pt == napi_object) {
        napi_value v;
        if (has_named_prop(env, argv[1], "tag", &v) && !get_optional_text(env, v, &tag)) goto err;
        if (has_named_prop(env, argv[1], "id", &v) && !get_optional_text(env, v, &id)) goto err;
        if (has_named_prop(env, argv[1], "className", &v) && !get_optional_text(env, v, &cls)) {
            goto err;
        }
        if (has_named_prop(env, argv[1], "text", &v) && !get_optional_text(env, v, &text)) goto err;
    }
    ce_component_props props = {tag, id, cls, text};

    uint32_t child_count = 0;
    napi_valuetype ct = napi_undefined;
    if (napi_typeof(env, argv[2], &ct) != napi_ok) goto err;
    cwist_html_element_t **raw_children = NULL;
    js_html_element **boxes = NULL;
    if (ct != napi_null && ct != napi_undefined) {
        if (napi_get_array_length(env, argv[2], &child_count) != napi_ok) {
            throw_error(env, "cwist: children must be an array");
            goto err;
        }
        if (child_count > 0) {
            raw_children = calloc(child_count, sizeof(*raw_children));
            boxes = calloc(child_count, sizeof(*boxes));
            if (!raw_children || !boxes) {
                free(raw_children);
                free(boxes);
                throw_error(env, "cwist: out of memory");
                goto err;
            }
            for (uint32_t i = 0; i < child_count; i++) {
                napi_value item;
                if (napi_get_element(env, argv[2], i, &item) != napi_ok) {
                    free(raw_children);
                    free(boxes);
                    throw_error(env, "cwist: cannot read child element");
                    goto err;
                }
                js_html_element *box = require_html_element_box(env, item);
                if (!box) {
                    free(raw_children);
                    free(boxes);
                    goto err;
                }
                for (uint32_t j = 0; j < i; j++) {
                    if (boxes[j] == box || boxes[j]->el == box->el) {
                        free(raw_children);
                        free(boxes);
                        throw_error(env, "cwist: duplicate child element");
                        goto err;
                    }
                }
                boxes[i] = box;
                raw_children[i] = box->el;
            }
            for (uint32_t i = 0; i < child_count; i++) boxes[i]->el = NULL;
        }
    }
    cwist_html_element_t *root =
        cwist_html_component_instantiate(comp, &props, raw_children, child_count);
    free(raw_children);
    free(boxes);
    free(tag);
    free(id);
    free(cls);
    free(text);
    if (!root) return throw_error(env, "cwist_html_component_instantiate failed");
    return wrap_html_element(env, root);

err:
    free(tag);
    free(id);
    free(cls);
    free(text);
    return NULL;
}

/* --- 4. cwist_css_* ------------------------------------------------------- */

static bool read_css_color(napi_env env, napi_value val, cwist_color_rgb *out) {
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, val, &type) != napi_ok) return false;
    if (type == napi_string) {
        char *hex = get_text(env, val);
        if (!hex) return false;
        *out = cwist_color_hex_to_rgb(hex);
        free(hex);
        return true;
    }
    if (type == napi_object) {
        napi_value vr, vg, vb;
        uint32_t r = 0, g = 0, b = 0;
        if (napi_get_named_property(env, val, "r", &vr) != napi_ok ||
            napi_get_named_property(env, val, "g", &vg) != napi_ok ||
            napi_get_named_property(env, val, "b", &vb) != napi_ok ||
            napi_get_value_uint32(env, vr, &r) != napi_ok ||
            napi_get_value_uint32(env, vg, &g) != napi_ok ||
            napi_get_value_uint32(env, vb, &b) != napi_ok || r > 255u || g > 255u || b > 255u) {
            throw_error(env, "cwist: invalid RGB color object");
            return false;
        }
        *out = (cwist_color_rgb){(unsigned char)r, (unsigned char)g, (unsigned char)b};
        return true;
    }
    throw_error(env, "cwist: color must be a hex string or {r, g, b}");
    return false;
}

static bool read_css_config(napi_env env, napi_value val, cwist_css_config *cfg) {
    cwist_css_config_init(cfg);
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, val, &type) != napi_ok) return false;
    if (type == napi_null || type == napi_undefined) return true;
    if (type != napi_object) {
        throw_error(env, "cwist: CSS config must be an object");
        return false;
    }
    napi_value prop;
    if (has_named_prop(env, val, "primaryColor", &prop) &&
        !read_css_color(env, prop, &cfg->primary_color)) {
        return false;
    }
    if (has_named_prop(env, val, "secondaryColor", &prop) &&
        !read_css_color(env, prop, &cfg->secondary_color)) {
        return false;
    }
    if (has_named_prop(env, val, "roundnessPx", &prop)) {
        double d = 0.0;
        if (napi_get_value_double(env, prop, &d) != napi_ok) return false;
        cfg->roundness_px = (float)d;
    }
    if (has_named_prop(env, val, "spacingBasePx", &prop)) {
        double d = 0.0;
        if (napi_get_value_double(env, prop, &d) != napi_ok) return false;
        cfg->spacing_base_px = (float)d;
    }
    if (has_named_prop(env, val, "isDarkMode", &prop)) {
        if (napi_get_value_bool(env, prop, &cfg->is_dark_mode) != napi_ok) return false;
    }
    return true;
}

static napi_value css_config_defaults(napi_env env, napi_callback_info info) {
    (void)info;
    cwist_css_config cfg;
    cwist_css_config_init(&cfg);
    napi_value obj, p, s, pr, pg, pb, sr, sg, sb, rnd, sp, dark;
    if (napi_create_object(env, &obj) != napi_ok || napi_create_object(env, &p) != napi_ok ||
        napi_create_object(env, &s) != napi_ok ||
        napi_create_uint32(env, cfg.primary_color.r, &pr) != napi_ok ||
        napi_create_uint32(env, cfg.primary_color.g, &pg) != napi_ok ||
        napi_create_uint32(env, cfg.primary_color.b, &pb) != napi_ok ||
        napi_set_named_property(env, p, "r", pr) != napi_ok ||
        napi_set_named_property(env, p, "g", pg) != napi_ok ||
        napi_set_named_property(env, p, "b", pb) != napi_ok ||
        napi_create_uint32(env, cfg.secondary_color.r, &sr) != napi_ok ||
        napi_create_uint32(env, cfg.secondary_color.g, &sg) != napi_ok ||
        napi_create_uint32(env, cfg.secondary_color.b, &sb) != napi_ok ||
        napi_set_named_property(env, s, "r", sr) != napi_ok ||
        napi_set_named_property(env, s, "g", sg) != napi_ok ||
        napi_set_named_property(env, s, "b", sb) != napi_ok ||
        napi_create_double(env, cfg.roundness_px, &rnd) != napi_ok ||
        napi_create_double(env, cfg.spacing_base_px, &sp) != napi_ok ||
        napi_get_boolean(env, cfg.is_dark_mode, &dark) != napi_ok ||
        napi_set_named_property(env, obj, "primaryColor", p) != napi_ok ||
        napi_set_named_property(env, obj, "secondaryColor", s) != napi_ok ||
        napi_set_named_property(env, obj, "roundnessPx", rnd) != napi_ok ||
        napi_set_named_property(env, obj, "spacingBasePx", sp) != napi_ok ||
        napi_set_named_property(env, obj, "isDarkMode", dark) != napi_ok) {
        return throw_error(env, "cwist: cannot build CSS config object");
    }
    return obj;
}

static napi_value css_generate_variables(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    cwist_css_config cfg;
    if (!get_args(env, info, 1, argv) || !read_css_config(env, argv[0], &cfg)) return NULL;
    return sstring_to_js_and_destroy(env, cwist_css_generate_variables(&cfg));
}

static napi_value css_generate_utility_classes(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    cwist_css_config cfg;
    if (!get_args(env, info, 1, argv) || !read_css_config(env, argv[0], &cfg)) return NULL;
    return sstring_to_js_and_destroy(env, cwist_css_generate_utility_classes(&cfg));
}

static napi_value css_generate_stylesheet(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    cwist_css_config cfg;
    if (!get_args(env, info, 1, argv) || !read_css_config(env, argv[0], &cfg)) return NULL;
    return sstring_to_js_and_destroy(env, cwist_css_generate_stylesheet(&cfg));
}

static napi_value css_bundle(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    bool minify = false;
    uint32_t count = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_array_length(env, argv[0], &count));
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &minify));
    char **parts = count > 0 ? calloc(count, sizeof(*parts)) : NULL;
    if (count > 0 && !parts) return throw_error(env, "cwist: out of memory");
    for (uint32_t i = 0; i < count; i++) {
        napi_value item;
        if (napi_get_element(env, argv[0], i, &item) != napi_ok ||
            !get_optional_text(env, item, &parts[i])) {
            for (uint32_t j = 0; j < i; j++) free(parts[j]);
            free(parts);
            return NULL;
        }
    }
    cwist_sstring *out = cwist_css_bundle((const char *const *)parts, count, minify);
    for (uint32_t i = 0; i < count; i++) free(parts[i]);
    free(parts);
    return sstring_to_js_and_destroy(env, out);
}

typedef struct js_css_scope {
    cwist_css_scope scope;
    bool active;
} js_css_scope;

static void css_scope_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_css_scope *s = (js_css_scope *)data;
    if (s->active) {
        cwist_css_scope_destroy(&s->scope);
        s->active = false;
    }
    free(s);
}

static cwist_css_scope *require_css_scope(napi_env env, napi_value value) {
    js_css_scope *s = get_handle(env, value, &TAG_CSS_SCOPE);
    if (!s) return NULL;
    if (!s->active) {
        throw_error(env, "cwist: CSS scope is destroyed");
        return NULL;
    }
    return &s->scope;
}

static napi_value css_scope_init(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *name = NULL;
    if (!get_optional_text(env, argv[0], &name)) return NULL;
    js_css_scope *s = calloc(1, sizeof(*s));
    if (!s) {
        free(name);
        return throw_error(env, "cwist: out of memory");
    }
    cwist_css_scope_init(&s->scope, name);
    s->active = true;
    free(name);
    if (make_handle(env, s, css_scope_finalize, &TAG_CSS_SCOPE, &handle) != napi_ok) {
        cwist_css_scope_destroy(&s->scope);
        free(s);
        return throw_error(env, "cwist: cannot create CSS scope handle");
    }
    return handle;
}

static napi_value css_scope_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_css_scope *s = get_handle(env, argv[0], &TAG_CSS_SCOPE);
    if (!s) return NULL;
    if (s->active) {
        cwist_css_scope_destroy(&s->scope);
        s->active = false;
    }
    return NULL;
}

static napi_value css_scope_class(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_css_scope *scope = require_css_scope(env, argv[0]);
    if (!scope) return NULL;
    char *base = get_text(env, argv[1]);
    if (!base) return NULL;
    const char *cls = cwist_css_scope_class(scope, base);
    free(base);
    return make_string_or_null(env, cls);
}

static napi_value css_scope_add_rule(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_css_scope *scope = require_css_scope(env, argv[0]);
    if (!scope) return NULL;
    char *base = get_text(env, argv[1]);
    char *decls = base ? get_text(env, argv[2]) : NULL;
    if (!decls) {
        free(base);
        return NULL;
    }
    int rc = cwist_css_scope_add_rule(scope, base, decls);
    free(decls);
    free(base);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

static napi_value css_scope_generate_stylesheet(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_css_scope *scope = require_css_scope(env, argv[0]);
    if (!scope) return NULL;
    return sstring_to_js_and_destroy(env, cwist_css_scope_generate_stylesheet(scope));
}

/* --- 5. cwist_cookie_* ---------------------------------------------------- */

static napi_value cookie_encode(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *val = get_text(env, argv[0]);
    if (!val) return NULL;
    char *enc = cwist_cookie_encode(val);
    free(val);
    if (!enc) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_status st = napi_create_string_utf8(env, enc, NAPI_AUTO_LENGTH, &out);
    cwist_free(enc);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create encoded cookie string");
    return out;
}

static napi_value cookie_decode(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *in = get_text(env, argv[0]);
    if (!in) return NULL;
    size_t cap = strlen(in) + 1;
    char *buf = malloc(cap);
    if (!buf) {
        free(in);
        return throw_error(env, "cwist: out of memory");
    }
    int n = cwist_cookie_decode(in, buf, cap);
    free(in);
    if (n < 0) {
        free(buf);
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_status st = napi_create_string_utf8(env, buf, (size_t)n, &out);
    free(buf);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create decoded cookie string");
    return out;
}

static napi_value cookie_get(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    char *header = get_text(env, argv[0]);
    char *name = header ? get_text(env, argv[1]) : NULL;
    if (!name) {
        free(header);
        return NULL;
    }
    cwist_query_map *map = cwist_query_map_create();
    if (!map) {
        free(name);
        free(header);
        return throw_error(env, "cwist_query_map_create failed");
    }
    cwist_cookie_parse(map, header);
    const char *val = cwist_cookie_get(map, name);
    out = make_string_or_null(env, val);
    cwist_query_map_destroy(map);
    free(name);
    free(header);
    return out;
}

static napi_value cookie_set(napi_env env, napi_callback_info info) {
    napi_value argv[3], out = NULL;
    if (!get_args(env, info, 3, argv)) return NULL;
    char *name = get_text(env, argv[0]);
    char *val = name ? get_text(env, argv[1]) : NULL;
    if (!val) {
        free(name);
        return NULL;
    }
    char *path = NULL, *domain = NULL, *same_site = NULL;
    cwist_cookie_options opts = {0};
    bool has_opts = false;
    napi_valuetype ot = napi_undefined;
    if (napi_typeof(env, argv[2], &ot) == napi_ok && ot == napi_object) {
        has_opts = true;
        napi_value prop;
        if (has_named_prop(env, argv[2], "path", &prop) && !get_optional_text(env, prop, &path)) {
            goto err;
        }
        if (has_named_prop(env, argv[2], "domain", &prop) &&
            !get_optional_text(env, prop, &domain)) {
            goto err;
        }
        if (has_named_prop(env, argv[2], "sameSite", &prop) &&
            !get_optional_text(env, prop, &same_site)) {
            goto err;
        }
        if (has_named_prop(env, argv[2], "maxAge", &prop)) {
            napi_get_value_int32(env, prop, &opts.max_age_seconds);
        }
        if (has_named_prop(env, argv[2], "httpOnly", &prop)) {
            napi_get_value_bool(env, prop, &opts.http_only);
        }
        if (has_named_prop(env, argv[2], "secure", &prop)) {
            napi_get_value_bool(env, prop, &opts.secure);
        }
        opts.path = path;
        opts.domain = domain;
        opts.same_site = same_site;
    }
    cwist_http_response *res = cwist_http_response_create();
    if (!res) {
        throw_error(env, "cwist_http_response_create failed");
        goto err;
    }
    int rc = cwist_cookie_set(res, name, val, has_opts ? &opts : NULL);
    const char *hdr = rc == 0 ? cwist_http_header_get(res->headers, "Set-Cookie") : NULL;
    out = make_string_or_null(env, hdr);
    cwist_http_response_destroy(res);
err:
    free(path);
    free(domain);
    free(same_site);
    free(val);
    free(name);
    return out;
}

static napi_value cookie_delete(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *name = get_text(env, argv[0]);
    if (!name) return NULL;
    cwist_http_response *res = cwist_http_response_create();
    if (!res) {
        free(name);
        return throw_error(env, "cwist_http_response_create failed");
    }
    int rc = cwist_cookie_delete(res, name);
    const char *hdr = rc == 0 ? cwist_http_header_get(res->headers, "Set-Cookie") : NULL;
    out = make_string_or_null(env, hdr);
    cwist_http_response_destroy(res);
    free(name);
    return out;
}

/* --- 6. cwist_query_map_* ------------------------------------------------- */

typedef struct js_query_map {
    cwist_query_map *map;
    cwist_arena_t *arena; /* optional owned arena when created via createInArena */
} js_query_map;

static void query_map_release(js_query_map *qm) {
    if (!qm) return;
    if (qm->map) {
        cwist_query_map_destroy(qm->map);
        qm->map = NULL;
    }
    if (qm->arena) {
        cwist_arena_destroy(qm->arena);
        qm->arena = NULL;
    }
}

static void query_map_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_query_map *qm = (js_query_map *)data;
    query_map_release(qm);
    free(qm);
}

static cwist_query_map *require_query_map(napi_env env, napi_value value) {
    js_query_map *qm = get_handle(env, value, &TAG_QUERY_MAP);
    if (!qm) return NULL;
    if (!qm->map) {
        throw_error(env, "cwist: query map is destroyed");
        return NULL;
    }
    return qm->map;
}

static napi_value query_map_create_common(napi_env env, bool in_arena, size_t gen_bytes) {
    js_query_map *qm = calloc(1, sizeof(*qm));
    if (!qm) return throw_error(env, "cwist: out of memory");
    if (in_arena) {
        qm->arena = cwist_arena_create(gen_bytes);
        if (!qm->arena) {
            free(qm);
            return throw_error(env, "cwist_arena_create failed");
        }
        qm->map = cwist_query_map_create_in_arena(qm->arena);
    } else {
        qm->map = cwist_query_map_create();
    }
    if (!qm->map) {
        query_map_release(qm);
        free(qm);
        return throw_error(env, "cwist_query_map_create failed");
    }
    napi_value handle = NULL;
    if (make_handle(env, qm, query_map_finalize, &TAG_QUERY_MAP, &handle) != napi_ok) {
        query_map_release(qm);
        free(qm);
        return throw_error(env, "cwist: cannot create query map handle");
    }
    return handle;
}

static napi_value query_map_create(napi_env env, napi_callback_info info) {
    (void)info;
    return query_map_create_common(env, false, 0);
}

static napi_value query_map_create_in_arena(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    double gen_bytes_d = 0.0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_double(env, argv[0], &gen_bytes_d));
    if (gen_bytes_d < 0.0) {
        napi_throw_range_error(env, NULL, "generationBytes must be non-negative");
        return NULL;
    }
    return query_map_create_common(env, true, (size_t)gen_bytes_d);
}

static napi_value query_map_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_query_map *qm = get_handle(env, argv[0], &TAG_QUERY_MAP);
    if (!qm) return NULL;
    query_map_release(qm);
    return NULL;
}

static napi_value query_map_parse(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_query_map *map = require_query_map(env, argv[0]);
    if (!map) return NULL;
    char *raw = get_text(env, argv[1]);
    if (!raw) return NULL;
    cwist_query_map_parse(map, raw);
    free(raw);
    return NULL;
}

static napi_value query_map_clear(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_query_map *map = require_query_map(env, argv[0]);
    if (!map) return NULL;
    cwist_query_map_clear(map);
    return NULL;
}

static napi_value query_map_get(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_query_map *map = require_query_map(env, argv[0]);
    if (!map) return NULL;
    char *key = get_text(env, argv[1]);
    if (!key) return NULL;
    const char *val = cwist_query_map_get(map, key);
    free(key);
    return make_string_or_null(env, val);
}

static napi_value query_map_get_all(napi_env env, napi_callback_info info) {
    napi_value argv[2], arr;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_query_map *map = require_query_map(env, argv[0]);
    if (!map) return NULL;
    char *key = get_text(env, argv[1]);
    if (!key) return NULL;
    size_t total = cwist_query_map_get_all(map, key, NULL, 0);
    NAPI_OK(env, napi_create_array_with_length(env, total, &arr));
    if (total > 0) {
        const char **vals = calloc(total, sizeof(*vals));
        if (!vals) {
            free(key);
            return throw_error(env, "cwist: out of memory");
        }
        size_t got = cwist_query_map_get_all(map, key, vals, total);
        for (size_t i = 0; i < got; i++) {
            napi_value item;
            if (napi_create_string_utf8(env, vals[i] ? vals[i] : "", NAPI_AUTO_LENGTH, &item) !=
                    napi_ok ||
                napi_set_element(env, arr, (uint32_t)i, item) != napi_ok) {
                free(vals);
                free(key);
                return throw_error(env, "cwist: cannot build query values array");
            }
        }
        free(vals);
    }
    free(key);
    return arr;
}

static napi_value query_map_set(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_query_map *map = require_query_map(env, argv[0]);
    if (!map) return NULL;
    char *key = get_text(env, argv[1]);
    char *val = key ? get_text(env, argv[2]) : NULL;
    if (!val) {
        free(key);
        return NULL;
    }
    cwist_query_map_set(map, key, val);
    free(val);
    free(key);
    return NULL;
}

static napi_value query_map_delete(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_query_map *map = require_query_map(env, argv[0]);
    if (!map) return NULL;
    char *key = get_text(env, argv[1]);
    if (!key) return NULL;
    cwist_query_map_delete(map, key);
    free(key);
    return NULL;
}

/* --- 7. cwist_scheduler_* and cwist_sched_p2c_select_worker --------------- */

typedef struct js_scheduler {
    cwist_scheduler_t *sched;
    _Atomic uint64_t executed;
    _Atomic uint64_t cancelled;
} js_scheduler;

static void sched_exec_job(void *arg) {
    js_scheduler *js_s = (js_scheduler *)arg;
    atomic_fetch_add(&js_s->executed, 1);
}

static void sched_drop_job(void *arg) {
    js_scheduler *js_s = (js_scheduler *)arg;
    atomic_fetch_add(&js_s->cancelled, 1);
}

static void scheduler_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_scheduler *js_s = (js_scheduler *)data;
    if (js_s->sched) {
        cwist_scheduler_destroy(js_s->sched);
        js_s->sched = NULL;
    }
    free(js_s);
}

static js_scheduler *require_scheduler(napi_env env, napi_value value) {
    js_scheduler *js_s = get_handle(env, value, &TAG_SCHEDULER);
    if (!js_s) return NULL;
    if (!js_s->sched) {
        throw_error(env, "cwist: scheduler is destroyed");
        return NULL;
    }
    return js_s;
}

static napi_value scheduler_create(napi_env env, napi_callback_info info) {
    napi_value argv[2], handle = NULL;
    uint32_t workers = 0, cap = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[0], &workers));
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &cap));
    js_scheduler *js_s = calloc(1, sizeof(*js_s));
    if (!js_s) return throw_error(env, "cwist: out of memory");
    atomic_init(&js_s->executed, 0);
    atomic_init(&js_s->cancelled, 0);
    js_s->sched = cwist_scheduler_create(workers, cap);
    if (!js_s->sched) {
        free(js_s);
        return throw_error(env, "cwist_scheduler_create failed");
    }
    if (make_handle(env, js_s, scheduler_finalize, &TAG_SCHEDULER, &handle) != napi_ok) {
        cwist_scheduler_destroy(js_s->sched);
        free(js_s);
        return throw_error(env, "cwist: cannot create scheduler handle");
    }
    return handle;
}

static napi_value scheduler_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_scheduler *js_s = get_handle(env, argv[0], &TAG_SCHEDULER);
    if (!js_s) return NULL;
    if (js_s->sched) {
        cwist_scheduler_destroy(js_s->sched);
        js_s->sched = NULL;
    }
    return NULL;
}

static napi_value scheduler_submit(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_scheduler *js_s = require_scheduler(env, argv[0]);
    if (!js_s) return NULL;
    bool ok = cwist_scheduler_submit(js_s->sched, sched_exec_job, js_s);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value scheduler_schedule(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    uint64_t delay_ms = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_scheduler *js_s = require_scheduler(env, argv[0]);
    if (!js_s || !get_uint64_arg(env, argv[1], &delay_ms)) return NULL;
    bool ok = cwist_scheduler_schedule(js_s->sched, sched_exec_job, js_s, delay_ms);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value scheduler_pending_count(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_scheduler *js_s = require_scheduler(env, argv[0]);
    if (!js_s) return NULL;
    NAPI_OK(env, napi_create_double(env, (double)cwist_scheduler_pending_count(js_s->sched), &out));
    return out;
}

static napi_value scheduler_cancel_pending(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_scheduler *js_s = require_scheduler(env, argv[0]);
    if (!js_s) return NULL;
    size_t n = cwist_scheduler_cancel_pending(js_s->sched, sched_drop_job);
    NAPI_OK(env, napi_create_double(env, (double)n, &out));
    return out;
}

static napi_value scheduler_stats(napi_env env, napi_callback_info info) {
    napi_value argv[1], obj, ve, vc;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_scheduler *js_s = get_handle(env, argv[0], &TAG_SCHEDULER);
    if (!js_s) return NULL;
    uint64_t exec_cnt = atomic_load(&js_s->executed);
    uint64_t cancel_cnt = atomic_load(&js_s->cancelled);
    if (napi_create_object(env, &obj) != napi_ok ||
        napi_create_double(env, (double)exec_cnt, &ve) != napi_ok ||
        napi_create_double(env, (double)cancel_cnt, &vc) != napi_ok ||
        napi_set_named_property(env, obj, "executed", ve) != napi_ok ||
        napi_set_named_property(env, obj, "cancelled", vc) != napi_ok) {
        return throw_error(env, "cwist: cannot build scheduler stats object");
    }
    return obj;
}

static napi_value sched_p2c_select_worker(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    uint32_t count = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_array_length(env, argv[0], &count));
    if (count == 0) {
        napi_throw_range_error(env, NULL, "worker loads array must not be empty");
        return NULL;
    }
    _Atomic uint32_t *loads = calloc(count, sizeof(*loads));
    if (!loads) return throw_error(env, "cwist: out of memory");
    for (uint32_t i = 0; i < count; i++) {
        napi_value item;
        uint32_t v = 0;
        if (napi_get_element(env, argv[0], i, &item) != napi_ok ||
            napi_get_value_uint32(env, item, &v) != napi_ok) {
            free(loads);
            return throw_error(env, "cwist: worker loads must be uint32 values");
        }
        atomic_init(&loads[i], v);
    }
    uint32_t selected = cwist_sched_p2c_select_worker(loads, count);
    free(loads);
    NAPI_OK(env, napi_create_uint32(env, selected, &out));
    return out;
}

/* --- 8. cwist_test_client_*, cwist_openapi_annotate, cwist_url_for -------- */

typedef struct tc_route_ctx {
    int status;
    char *body;
    size_t body_len;
    char *content_type;
} tc_route_ctx;

static void tc_route_ctx_free(void *ptr) {
    tc_route_ctx *ctx = (tc_route_ctx *)ptr;
    if (!ctx) return;
    free(ctx->body);
    free(ctx->content_type);
    free(ctx);
}

static void tc_static_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    tc_route_ctx *ctx = (tc_route_ctx *)user_ctx;
    res->status_code = (cwist_http_status_t)ctx->status;
    if (ctx->content_type && ctx->content_type[0]) {
        cwist_error_t err = cwist_http_header_add(&res->headers, "Content-Type", ctx->content_type);
        cwist_error_dispose(&err);
    }
    if (ctx->body) {
        cwist_http_response_set_body(res, ctx->body, ctx->body_len);
    }
}

typedef struct js_test_client {
    cwist_app *app;
    cwist_test_client *client;
} js_test_client;

static void test_client_release(js_test_client *tc) {
    if (!tc) return;
    if (tc->client) {
        cwist_test_client_destroy(tc->client);
        tc->client = NULL;
    }
    if (tc->app) {
        cwist_app_destroy(tc->app);
        tc->app = NULL;
    }
}

static void test_client_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_test_client *tc = (js_test_client *)data;
    test_client_release(tc);
    free(tc);
}

static js_test_client *require_test_client(napi_env env, napi_value value) {
    js_test_client *tc = get_handle(env, value, &TAG_TEST_CLIENT);
    if (!tc) return NULL;
    if (!tc->client || !tc->app) {
        throw_error(env, "cwist: test client is destroyed");
        return NULL;
    }
    return tc;
}

static napi_value test_response_to_js(napi_env env, cwist_http_response *res) {
    napi_value obj, v_status, v_body, headers;
    if (!res) return make_string_or_null(env, NULL);
    bool ok = napi_create_object(env, &obj) == napi_ok &&
              napi_create_int32(env, (int32_t)res->status_code, &v_status) == napi_ok &&
              napi_create_string_utf8(env, (res->body && res->body->data) ? res->body->data : "",
                                      res->body ? res->body->size : 0, &v_body) == napi_ok &&
              napi_create_object(env, &headers) == napi_ok &&
              napi_set_named_property(env, obj, "status", v_status) == napi_ok &&
              napi_set_named_property(env, obj, "body", v_body) == napi_ok;
    for (cwist_http_header_node *h = res->headers; ok && h; h = h->next) {
        if (!h->key || !h->key->data) continue;
        napi_value val;
        ok = napi_create_string_utf8(env, (h->value && h->value->data) ? h->value->data : "",
                                     h->value ? h->value->size : 0, &val) == napi_ok &&
             napi_set_named_property(env, headers, h->key->data, val) == napi_ok;
    }
    if (ok) ok = napi_set_named_property(env, obj, "headers", headers) == napi_ok;
    cwist_http_response_destroy(res);
    return ok ? obj : throw_error(env, "cwist: cannot build test response object");
}

static napi_value test_client_create(napi_env env, napi_callback_info info) {
    (void)info;
    js_test_client *tc = calloc(1, sizeof(*tc));
    if (!tc) return throw_error(env, "cwist: out of memory");
    tc->app = cwist_app_create();
    tc->client = tc->app ? cwist_test_client_create(tc->app) : NULL;
    if (!tc->app || !tc->client) {
        test_client_release(tc);
        free(tc);
        return throw_error(env, "cwist_test_client_create failed");
    }
    napi_value handle = NULL;
    if (make_handle(env, tc, test_client_finalize, &TAG_TEST_CLIENT, &handle) != napi_ok) {
        test_client_release(tc);
        free(tc);
        return throw_error(env, "cwist: cannot create test client handle");
    }
    return handle;
}

static napi_value test_client_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_test_client *tc = get_handle(env, argv[0], &TAG_TEST_CLIENT);
    if (!tc) return NULL;
    test_client_release(tc);
    return NULL;
}

static napi_value test_client_add_route(napi_env env, napi_callback_info info) {
    napi_value argv[7], out;
    int32_t method = 0, status = 200;
    if (!get_args(env, info, 7, argv)) return NULL;
    js_test_client *tc = require_test_client(env, argv[0]);
    if (!tc) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &method));
    NAPI_OK(env, napi_get_value_int32(env, argv[4], &status));
    if (method < CWIST_HTTP_GET || method >= CWIST_HTTP_UNKNOWN) {
        napi_throw_range_error(env, NULL, "invalid HTTP method");
        return NULL;
    }
    char *path = get_text(env, argv[2]);
    char *name = NULL, *content_type = NULL, *body = NULL;
    size_t body_len = 0;
    if (!path || !get_optional_text(env, argv[3], &name) ||
        !get_bytes_copy(env, argv[5], &body, &body_len) ||
        !get_optional_text(env, argv[6], &content_type)) {
        free(path);
        free(name);
        free(body);
        free(content_type);
        return NULL;
    }
    tc_route_ctx *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        free(path);
        free(name);
        free(body);
        free(content_type);
        return throw_error(env, "cwist: out of memory");
    }
    ctx->status = status;
    ctx->body = body;
    ctx->body_len = body_len;
    ctx->content_type = content_type;
    bool ok = !take_error(cwist_app_route_ex(tc->app, (cwist_http_method_t)method, path, name, 0,
                                             tc_static_handler, ctx, tc_route_ctx_free));
    if (!ok) tc_route_ctx_free(ctx);
    free(name);
    free(path);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value test_client_get(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_test_client *tc = require_test_client(env, argv[0]);
    if (!tc) return NULL;
    char *path = get_text(env, argv[1]);
    if (!path) return NULL;
    cwist_http_response *res = cwist_test_client_get(tc->client, path);
    free(path);
    return test_response_to_js(env, res);
}

static napi_value test_client_post(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_test_client *tc = require_test_client(env, argv[0]);
    if (!tc) return NULL;
    char *path = get_text(env, argv[1]);
    char *body = NULL;
    if (!path || !get_optional_text(env, argv[2], &body)) {
        free(path);
        return NULL;
    }
    cwist_http_response *res = cwist_test_client_post(tc->client, path, body);
    free(body);
    free(path);
    return test_response_to_js(env, res);
}

static napi_value test_client_post_json(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_test_client *tc = require_test_client(env, argv[0]);
    if (!tc) return NULL;
    char *path = get_text(env, argv[1]);
    char *body = path ? get_text(env, argv[2]) : NULL;
    if (!body) {
        free(path);
        return NULL;
    }
    cwist_http_response *res = cwist_test_client_post_json(tc->client, path, body);
    free(body);
    free(path);
    return test_response_to_js(env, res);
}

static napi_value test_client_put(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_test_client *tc = require_test_client(env, argv[0]);
    if (!tc) return NULL;
    char *path = get_text(env, argv[1]);
    char *body = NULL;
    if (!path || !get_optional_text(env, argv[2], &body)) {
        free(path);
        return NULL;
    }
    cwist_http_response *res = cwist_test_client_put(tc->client, path, body);
    free(body);
    free(path);
    return test_response_to_js(env, res);
}

static napi_value test_client_delete(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_test_client *tc = require_test_client(env, argv[0]);
    if (!tc) return NULL;
    char *path = get_text(env, argv[1]);
    if (!path) return NULL;
    cwist_http_response *res = cwist_test_client_delete(tc->client, path);
    free(path);
    return test_response_to_js(env, res);
}

static napi_value test_client_patch(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_test_client *tc = require_test_client(env, argv[0]);
    if (!tc) return NULL;
    char *path = get_text(env, argv[1]);
    char *body = NULL;
    if (!path || !get_optional_text(env, argv[2], &body)) {
        free(path);
        return NULL;
    }
    cwist_http_response *res = cwist_test_client_patch(tc->client, path, body);
    free(body);
    free(path);
    return test_response_to_js(env, res);
}

static napi_value test_client_request_ex(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    int32_t method = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_test_client *tc = require_test_client(env, argv[0]);
    if (!tc) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &method));
    if (method < CWIST_HTTP_GET || method >= CWIST_HTTP_UNKNOWN) {
        napi_throw_range_error(env, NULL, "invalid HTTP method");
        return NULL;
    }
    char *path = get_text(env, argv[2]);
    if (!path) return NULL;

    char *body = NULL, *content_type = NULL, *query = NULL;
    size_t body_len = 0;
    cwist_test_client_kv *headers = NULL, *cookies = NULL;
    char **hdr_ptrs = NULL, **ck_ptrs = NULL;
    size_t header_count = 0, cookie_count = 0, hdr_pc = 0, ck_pc = 0;
    cwist_test_client_request_options opts = {0};

    napi_valuetype ot = napi_undefined;
    if (napi_typeof(env, argv[3], &ot) == napi_ok && ot == napi_object) {
        napi_value prop;
        if (has_named_prop(env, argv[3], "body", &prop) &&
            !get_bytes_copy(env, prop, &body, &body_len)) {
            goto err;
        }
        if (has_named_prop(env, argv[3], "contentType", &prop) &&
            !get_optional_text(env, prop, &content_type)) {
            goto err;
        }
        if (has_named_prop(env, argv[3], "queryString", &prop) &&
            !get_optional_text(env, prop, &query)) {
            goto err;
        }
        if (has_named_prop(env, argv[3], "headers", &prop) &&
            !read_kv_array(env, prop, &headers, &header_count, &hdr_ptrs, &hdr_pc)) {
            goto err;
        }
        if (has_named_prop(env, argv[3], "cookies", &prop) &&
            !read_kv_array(env, prop, &cookies, &cookie_count, &ck_ptrs, &ck_pc)) {
            goto err;
        }
        opts.body = body;
        opts.body_len = body_len;
        opts.content_type = content_type;
        opts.query_string = query;
        opts.headers = headers;
        opts.header_count = header_count;
        opts.cookies = cookies;
        opts.cookie_count = cookie_count;
    }
    cwist_http_response *res =
        cwist_test_client_request_ex(tc->client, (cwist_http_method_t)method, path, &opts);
    free_kv_array(headers, hdr_ptrs, hdr_pc);
    free_kv_array(cookies, ck_ptrs, ck_pc);
    free(query);
    free(content_type);
    free(body);
    free(path);
    return test_response_to_js(env, res);

err:
    free_kv_array(headers, hdr_ptrs, hdr_pc);
    free_kv_array(cookies, ck_ptrs, ck_pc);
    free(query);
    free(content_type);
    free(body);
    free(path);
    return NULL;
}

static napi_value test_client_post_multipart(napi_env env, napi_callback_info info) {
    napi_value argv[6];
    if (!get_args(env, info, 6, argv)) return NULL;
    js_test_client *tc = require_test_client(env, argv[0]);
    if (!tc) return NULL;
    char *path = get_text(env, argv[1]);
    char *field = path ? get_text(env, argv[2]) : NULL;
    char *filename = field ? get_text(env, argv[3]) : NULL;
    char *ctype = filename ? get_text(env, argv[4]) : NULL;
    char *data = NULL;
    size_t data_len = 0;
    if (!ctype || !get_bytes_copy(env, argv[5], &data, &data_len)) {
        free(ctype);
        free(filename);
        free(field);
        free(path);
        return NULL;
    }
    cwist_http_response *res =
        cwist_test_client_post_multipart(tc->client, path, field, filename, ctype, data, data_len);
    free(data);
    free(ctype);
    free(filename);
    free(field);
    free(path);
    return test_response_to_js(env, res);
}

static napi_value test_client_set_cookie(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    if (!get_args(env, info, 4, argv)) return NULL;
    js_test_client *tc = require_test_client(env, argv[0]);
    if (!tc) return NULL;
    char *name = get_text(env, argv[1]);
    char *val = name ? get_text(env, argv[2]) : NULL;
    char *path = NULL;
    if (!val || !get_optional_text(env, argv[3], &path)) {
        free(val);
        free(name);
        return NULL;
    }
    cwist_test_client_set_cookie(tc->client, name, val, path);
    free(path);
    free(val);
    free(name);
    return NULL;
}

static napi_value test_client_get_cookie(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_test_client *tc = require_test_client(env, argv[0]);
    if (!tc) return NULL;
    char *name = get_text(env, argv[1]);
    if (!name) return NULL;
    const char *val = cwist_test_client_get_cookie(tc->client, name);
    free(name);
    return make_string_or_null(env, val);
}

static napi_value test_client_clear_cookies(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_test_client *tc = require_test_client(env, argv[0]);
    if (!tc) return NULL;
    cwist_test_client_clear_cookies(tc->client);
    return NULL;
}

static napi_value test_client_openapi_annotate(napi_env env, napi_callback_info info) {
    napi_value argv[5];
    if (!get_args(env, info, 5, argv)) return NULL;
    js_test_client *tc = require_test_client(env, argv[0]);
    if (!tc) return NULL;
    char *method = get_text(env, argv[1]);
    char *path = method ? get_text(env, argv[2]) : NULL;
    char *summary = NULL, *tags = NULL;
    if (!path || !get_optional_text(env, argv[3], &summary) ||
        !get_optional_text(env, argv[4], &tags)) {
        free(summary);
        free(path);
        free(method);
        return NULL;
    }
    cwist_openapi_annotate(tc->app, method, path, summary, tags);
    free(tags);
    free(summary);
    free(path);
    free(method);
    return NULL;
}

static napi_value test_client_url_for(napi_env env, napi_callback_info info) {
    napi_value argv[3], out = NULL;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_test_client *tc = require_test_client(env, argv[0]);
    if (!tc) return NULL;
    char *name = get_text(env, argv[1]);
    if (!name) return NULL;
    cwist_query_map *params = cwist_query_map_create();
    if (!params) {
        free(name);
        return throw_error(env, "cwist_query_map_create failed");
    }
    populate_query_map_from_object(env, argv[2], params);
    char *url = cwist_url_for(tc->app, name, params);
    cwist_query_map_destroy(params);
    free(name);
    if (!url) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_status st = napi_create_string_utf8(env, url, NAPI_AUTO_LENGTH, &out);
    cwist_free(url);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create URL string");
    return out;
}

/* --- 9. cwist_bdr_* ------------------------------------------------------- */

typedef struct js_bdr {
    cwist_bdr_t *bdr;
    cwist_bdr_cursor_t cursor;
} js_bdr;

static bool bdr_revalidate_noop(void *arg, void **out_data, size_t *out_len,
                                void (**out_free)(void *)) {
    (void)arg;
    (void)out_data;
    (void)out_len;
    (void)out_free;
    return false;
}

static void bdr_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_bdr *b = (js_bdr *)data;
    if (b->bdr) {
        cwist_bdr_destroy(b->bdr);
        b->bdr = NULL;
    }
    free(b);
}

static js_bdr *require_bdr(napi_env env, napi_value value) {
    js_bdr *b = get_handle(env, value, &TAG_BDR);
    if (!b) return NULL;
    if (!b->bdr) {
        throw_error(env, "cwist: BDR cache is destroyed");
        return NULL;
    }
    return b;
}

static napi_value bdr_create(napi_env env, napi_callback_info info) {
    (void)info;
    js_bdr *b = calloc(1, sizeof(*b));
    if (b) b->bdr = cwist_bdr_create();
    if (!b || !b->bdr) {
        free(b);
        return throw_error(env, "cwist_bdr_create failed");
    }
    napi_value handle = NULL;
    if (make_handle(env, b, bdr_finalize, &TAG_BDR, &handle) != napi_ok) {
        cwist_bdr_destroy(b->bdr);
        free(b);
        return throw_error(env, "cwist: cannot create BDR handle");
    }
    return handle;
}

static napi_value bdr_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_bdr *b = get_handle(env, argv[0], &TAG_BDR);
    if (!b) return NULL;
    if (b->bdr) {
        cwist_bdr_destroy(b->bdr);
        b->bdr = NULL;
        memset(&b->cursor, 0, sizeof(b->cursor));
    }
    return NULL;
}

static napi_value bdr_put_common(napi_env env, napi_callback_info info, int mode) {
    napi_value argv[4];
    if (!get_args(env, info, 4, argv)) return NULL;
    js_bdr *b = require_bdr(env, argv[0]);
    if (!b) return NULL;
    char *method = get_text(env, argv[1]);
    char *path = method ? get_text(env, argv[2]) : NULL;
    char *data = NULL;
    size_t len = 0;
    if (!path || !get_bytes_copy(env, argv[3], &data, &len)) {
        free(path);
        free(method);
        return NULL;
    }
    if (mode == 0) {
        cwist_bdr_put(b->bdr, method, path, data, len);
    } else if (mode == 1) {
        cwist_bdr_put_fixed(b->bdr, method, path, data, len);
    } else {
        cwist_bdr_put_revalidatable(b->bdr, method, path, data, len, bdr_revalidate_noop, NULL);
    }
    free(data);
    free(path);
    free(method);
    return NULL;
}

static napi_value bdr_put(napi_env env, napi_callback_info info) {
    return bdr_put_common(env, info, 0);
}

static napi_value bdr_put_fixed(napi_env env, napi_callback_info info) {
    return bdr_put_common(env, info, 1);
}

static napi_value bdr_put_revalidatable(napi_env env, napi_callback_info info) {
    return bdr_put_common(env, info, 2);
}

static napi_value bdr_get(napi_env env, napi_callback_info info) {
    napi_value argv[3], out = NULL;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_bdr *b = require_bdr(env, argv[0]);
    if (!b) return NULL;
    char *method = get_text(env, argv[1]);
    char *path = method ? get_text(env, argv[2]) : NULL;
    if (!path) {
        free(method);
        return NULL;
    }
    size_t len = 0;
    const void *data = cwist_bdr_get(b->bdr, method, path, &len);
    free(path);
    free(method);
    if (!data) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    return make_buffer_copy(env, data, len);
}

static napi_value bdr_copy_get(napi_env env, napi_callback_info info) {
    napi_value argv[3], out = NULL;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_bdr *b = require_bdr(env, argv[0]);
    if (!b) return NULL;
    char *method = get_text(env, argv[1]);
    char *path = method ? get_text(env, argv[2]) : NULL;
    if (!path) {
        free(method);
        return NULL;
    }
    size_t len = 0;
    void *data = cwist_bdr_copy_get(b->bdr, method, path, &len);
    free(path);
    free(method);
    if (!data) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    out = make_buffer_copy(env, data, len);
    cwist_free(data);
    return out;
}

static napi_value bdr_get_pinned(napi_env env, napi_callback_info info) {
    napi_value argv[3], out = NULL;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_bdr *b = require_bdr(env, argv[0]);
    if (!b) return NULL;
    char *method = get_text(env, argv[1]);
    char *path = method ? get_text(env, argv[2]) : NULL;
    if (!path) {
        free(method);
        return NULL;
    }
    size_t len = 0;
    bdr_blob_t *pin = NULL;
    const void *data = cwist_bdr_get_pinned(b->bdr, method, path, &len, &pin);
    free(path);
    free(method);
    if (!data) {
        if (pin) cwist_bdr_unpin(pin);
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    out = make_buffer_copy(env, data, len);
    cwist_bdr_unpin(pin);
    return out;
}

static napi_value bdr_get_pinned_cursor(napi_env env, napi_callback_info info) {
    napi_value argv[3], out = NULL;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_bdr *b = require_bdr(env, argv[0]);
    if (!b) return NULL;
    char *method = get_text(env, argv[1]);
    char *path = method ? get_text(env, argv[2]) : NULL;
    if (!path) {
        free(method);
        return NULL;
    }
    size_t len = 0;
    bdr_blob_t *pin = NULL;
    const void *data = cwist_bdr_get_pinned_cursor(b->bdr, method, path, strlen(path), &len, &pin,
                                                   &b->cursor);
    free(path);
    free(method);
    if (!data) {
        if (pin) cwist_bdr_unpin(pin);
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    out = make_buffer_copy(env, data, len);
    cwist_bdr_unpin(pin);
    return out;
}

static napi_value bdr_set_limits(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    double max_bytes_d = 0.0, max_age_d = 0.0;
    uint64_t reval_hits = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_bdr *b = require_bdr(env, argv[0]);
    if (!b) return NULL;
    NAPI_OK(env, napi_get_value_double(env, argv[1], &max_bytes_d));
    NAPI_OK(env, napi_get_value_double(env, argv[2], &max_age_d));
    if (!get_uint64_arg(env, argv[3], &reval_hits)) return NULL;
    if (max_bytes_d < 0.0) {
        napi_throw_range_error(env, NULL, "maxBytes must be non-negative");
        return NULL;
    }
    cwist_bdr_set_limits(b->bdr, (size_t)max_bytes_d, (time_t)max_age_d, reval_hits);
    return NULL;
}

/* --- 10. cwist_compress_* ------------------------------------------------- */

static const cwist_compress_backend *lookup_builtin_backend(const char *name) {
    if (strcmp(name, "brotli") == 0 || strcmp(name, "br") == 0) {
        return cwist_compress_backend_brotli();
    }
    if (strcmp(name, "deflate") == 0) return cwist_compress_backend_deflate();
    if (strcmp(name, "gzip") == 0) return cwist_compress_backend_gzip();
    if (strcmp(name, "zstd") == 0) return cwist_compress_backend_zstd();
    return NULL;
}

static napi_value compress_register_builtin(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *name = get_text(env, argv[0]);
    if (!name) return NULL;
    const cwist_compress_backend *backend = lookup_builtin_backend(name);
    free(name);
    if (backend) cwist_compress_register_backend(backend);
    NAPI_OK(env, napi_get_boolean(env, backend != NULL, &out));
    return out;
}

static napi_value compress_unregister_all(napi_env env, napi_callback_info info) {
    (void)env;
    (void)info;
    cwist_compress_unregister_all();
    return NULL;
}

static napi_value compress_available_backends(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value arr;
    NAPI_OK(env, napi_create_array(env, &arr));
    const cwist_compress_backend *list[] = {
        cwist_compress_backend_brotli(),
        cwist_compress_backend_zstd(),
        cwist_compress_backend_gzip(),
        cwist_compress_backend_deflate(),
    };
    uint32_t idx = 0;
    for (size_t i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
        if (!list[i] || !list[i]->encoding_name) continue;
        napi_value item;
        NAPI_OK(env, napi_create_string_utf8(env, list[i]->encoding_name, NAPI_AUTO_LENGTH, &item));
        NAPI_OK(env, napi_set_element(env, arr, idx++, item));
    }
    return arr;
}

/* --- 11. cwist_arena_* ---------------------------------------------------- */

typedef struct js_arena {
    cwist_arena_t *arena;
} js_arena;

static void arena_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_arena *a = (js_arena *)data;
    if (a->arena) {
        cwist_arena_destroy(a->arena);
        a->arena = NULL;
    }
    free(a);
}

static cwist_arena_t *require_arena(napi_env env, napi_value value) {
    js_arena *a = get_handle(env, value, &TAG_ARENA);
    if (!a) return NULL;
    if (!a->arena) {
        throw_error(env, "cwist: arena is destroyed");
        return NULL;
    }
    return a->arena;
}

static napi_value arena_create(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle = NULL;
    double gen_bytes_d = 0.0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_double(env, argv[0], &gen_bytes_d));
    if (gen_bytes_d < 0.0) {
        napi_throw_range_error(env, NULL, "generationBytes must be non-negative");
        return NULL;
    }
    js_arena *a = malloc(sizeof(*a));
    cwist_arena_t *raw = a ? cwist_arena_create((size_t)gen_bytes_d) : NULL;
    if (!a || !raw) {
        free(a);
        return throw_error(env, "cwist_arena_create failed");
    }
    a->arena = raw;
    if (make_handle(env, a, arena_finalize, &TAG_ARENA, &handle) != napi_ok) {
        cwist_arena_destroy(raw);
        free(a);
        return throw_error(env, "cwist: cannot create arena handle");
    }
    return handle;
}

static napi_value arena_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_arena *a = get_handle(env, argv[0], &TAG_ARENA);
    if (!a) return NULL;
    if (a->arena) {
        cwist_arena_destroy(a->arena);
        a->arena = NULL;
    }
    return NULL;
}

static napi_value arena_alloc(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    double size_d = 0.0;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_arena_t *arena = require_arena(env, argv[0]);
    if (!arena) return NULL;
    NAPI_OK(env, napi_get_value_double(env, argv[1], &size_d));
    if (size_d < 0.0) {
        napi_throw_range_error(env, NULL, "size must be non-negative");
        return NULL;
    }
    void *ptr = cwist_arena_alloc(arena, (size_t)size_d);
    if (!ptr) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    NAPI_OK(env, napi_create_bigint_uint64(env, (uint64_t)(uintptr_t)ptr, &out));
    return out;
}

static napi_value arena_owns(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    uint64_t addr = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_arena_t *arena = require_arena(env, argv[0]);
    if (!arena || !get_uint64_arg(env, argv[1], &addr)) return NULL;
    bool owns = cwist_arena_owns(arena, (const void *)(uintptr_t)addr);
    NAPI_OK(env, napi_get_boolean(env, owns, &out));
    return out;
}

/* --- 12. cwist_orm_* ------------------------------------------------------ */

typedef struct js_orm {
    cwist_orm_t *orm;
} js_orm;

static void orm_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_orm *o = (js_orm *)data;
    if (o->orm) {
        cwist_orm_close_socket(o->orm);
        o->orm = NULL;
    }
    free(o);
}

static cwist_orm_t *require_orm(napi_env env, napi_value value) {
    js_orm *o = get_handle(env, value, &TAG_ORM);
    if (!o) return NULL;
    if (!o->orm) {
        throw_error(env, "cwist: ORM session is closed");
        return NULL;
    }
    return o->orm;
}

static napi_value wrap_orm(napi_env env, cwist_orm_t *raw) {
    js_orm *o = malloc(sizeof(*o));
    if (!o || !raw) {
        if (raw) cwist_orm_close_socket(raw);
        free(o);
        return throw_error(env, "cwist: cannot create ORM handle");
    }
    o->orm = raw;
    napi_value handle = NULL;
    if (make_handle(env, o, orm_finalize, &TAG_ORM, &handle) != napi_ok) {
        cwist_orm_close_socket(raw);
        free(o);
        return throw_error(env, "cwist: cannot wrap ORM handle");
    }
    return handle;
}

static napi_value orm_socketpair_cloexec(napi_env env, napi_callback_info info) {
    (void)info;
    int sv[2] = {-1, -1};
    if (cwist_orm_socketpair_cloexec(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        return throw_error(env, "cwist_orm_socketpair_cloexec failed");
    }
    napi_value arr, v0, v1;
    if (napi_create_array_with_length(env, 2, &arr) != napi_ok ||
        napi_create_int32(env, sv[0], &v0) != napi_ok ||
        napi_create_int32(env, sv[1], &v1) != napi_ok ||
        napi_set_element(env, arr, 0, v0) != napi_ok ||
        napi_set_element(env, arr, 1, v1) != napi_ok) {
        close(sv[0]);
        close(sv[1]);
        return throw_error(env, "cwist: cannot return socketpair array");
    }
    return arr;
}

static napi_value orm_open_socket(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    int32_t fd = -1;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &fd));
    if (fd < 0) {
        napi_throw_range_error(env, NULL, "socket fd must be non-negative");
        return NULL;
    }
    cwist_orm_t *orm = cwist_orm_open_socket(fd);
    if (!orm) return throw_error(env, "cwist_orm_open_socket failed");
    return wrap_orm(env, orm);
}

static napi_value orm_open_sqlite(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    char *path = get_text(env, argv[0]);
    if (!path) return NULL;
    int fd = cwist_db_transfer_sqlite_to_socket(path);
    free(path);
    if (fd < 0) return throw_error(env, "cwist_db_transfer_sqlite_to_socket failed");
    cwist_orm_t *orm = cwist_orm_open_socket(fd);
    if (!orm) {
        close(fd);
        return throw_error(env, "cwist_orm_open_socket failed");
    }
    return wrap_orm(env, orm);
}

static napi_value orm_close(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_orm *o = get_handle(env, argv[0], &TAG_ORM);
    if (!o) return NULL;
    if (o->orm) {
        cwist_orm_close_socket(o->orm);
        o->orm = NULL;
    }
    return NULL;
}

static napi_value orm_immediate_commit(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    bool enable = false;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[0], &enable));
    cwist_orm_immediate_commit(enable);
    return NULL;
}

static napi_value orm_use_dialect(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t dialect = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &dialect));
    if (dialect < CWIST_ORM_SQLITE || dialect > CWIST_ORM_MSSQL) {
        napi_throw_range_error(env, NULL, "invalid ORM dialect");
        return NULL;
    }
    cwist_orm_use_dialect(orm, (cwist_orm_dialect_t)dialect);
    return NULL;
}

static napi_value orm_commit(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    NAPI_OK(env, napi_get_boolean(env, !take_error(cwist_orm_commit(orm)), &out));
    return out;
}

static napi_value orm_rollback(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    NAPI_OK(env, napi_get_boolean(env, !take_error(cwist_orm_rollback(orm)), &out));
    return out;
}

static napi_value orm_exec(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *sql = get_text(env, argv[1]);
    if (!sql) return NULL;
    bool ok = !take_error(cwist_orm_exec(orm, sql));
    free(sql);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value cjson_to_js_string_and_free(napi_env env, cJSON *json) {
    napi_value out = NULL;
    if (!json) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    char *text = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!text) return throw_error(env, "cwist: out of memory");
    napi_status st = napi_create_string_utf8(env, text, NAPI_AUTO_LENGTH, &out);
    cJSON_free(text);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create JSON string");
    return out;
}

static napi_value orm_query(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *sql = get_text(env, argv[1]);
    if (!sql) return NULL;
    cJSON *res = NULL;
    bool failed = take_error(cwist_orm_query(orm, sql, &res));
    free(sql);
    if (failed) {
        cJSON_Delete(res);
        return make_string_or_null(env, NULL);
    }
    return cjson_to_js_string_and_free(env, res);
}

static napi_value orm_query_typed(napi_env env, napi_callback_info info) {
    napi_value argv[2], obj = NULL, cols_arr, rows_arr;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *sql = get_text(env, argv[1]);
    if (!sql) return NULL;
    cwist_orm_result_t *res = NULL;
    bool failed = take_error(cwist_orm_query_typed(orm, sql, &res));
    free(sql);
    if (failed || !res) {
        cwist_orm_result_free(res);
        return make_string_or_null(env, NULL);
    }
    bool ok = napi_create_object(env, &obj) == napi_ok &&
              napi_create_array_with_length(env, res->column_count, &cols_arr) == napi_ok &&
              napi_create_array_with_length(env, res->row_count, &rows_arr) == napi_ok;
    for (size_t c = 0; ok && c < res->column_count; c++) {
        napi_value col_name;
        const char *name = res->columns[c] ? res->columns[c] : "";
        size_t idx = cwist_orm_result_column_index(res, name);
        (void)idx;
        ok = napi_create_string_utf8(env, name, NAPI_AUTO_LENGTH, &col_name) == napi_ok &&
             napi_set_element(env, cols_arr, (uint32_t)c, col_name) == napi_ok;
    }
    for (size_t r = 0; ok && r < res->row_count; r++) {
        napi_value row_arr;
        ok = napi_create_array_with_length(env, res->column_count, &row_arr) == napi_ok;
        for (size_t c = 0; ok && c < res->column_count; c++) {
            const cwist_orm_value_t *cell = cwist_orm_result_cell(res, r, c);
            napi_value val = NULL;
            if (!cell || cell->type == CWIST_ORM_TYPE_NULL) {
                ok = napi_get_null(env, &val) == napi_ok;
            } else if (cell->type == CWIST_ORM_TYPE_INTEGER) {
                ok = napi_create_bigint_int64(env, cell->i64, &val) == napi_ok;
            } else if (cell->type == CWIST_ORM_TYPE_REAL) {
                ok = napi_create_double(env, cell->real, &val) == napi_ok;
            } else if (cell->type == CWIST_ORM_TYPE_TEXT) {
                ok = napi_create_string_utf8(env, cell->text ? cell->text : "", NAPI_AUTO_LENGTH,
                                             &val) == napi_ok;
            } else if (cell->type == CWIST_ORM_TYPE_BLOB) {
                void *dst = NULL;
                ok = napi_create_buffer_copy(
                         env, cell->blob_len,
                         cell->blob_len > 0 && cell->blob ? (const void *)cell->blob : "",
                         &dst, &val) == napi_ok;
            }
            if (ok) ok = napi_set_element(env, row_arr, (uint32_t)c, val) == napi_ok;
        }
        if (ok) ok = napi_set_element(env, rows_arr, (uint32_t)r, row_arr) == napi_ok;
    }
    if (ok) {
        ok = napi_set_named_property(env, obj, "columns", cols_arr) == napi_ok &&
             napi_set_named_property(env, obj, "rows", rows_arr) == napi_ok;
    }
    cwist_orm_result_free(res);
    return ok ? obj : throw_error(env, "cwist: cannot build typed ORM result");
}

static napi_value orm_insert(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *table = get_text(env, argv[1]);
    char *json_text = table ? get_text(env, argv[2]) : NULL;
    cJSON *data = json_text ? cJSON_Parse(json_text) : NULL;
    free(json_text);
    if (!table || !data) {
        cJSON_Delete(data);
        free(table);
        return throw_error(env, "cwist: invalid insert arguments");
    }
    bool ok = !take_error(cwist_orm_insert(orm, table, data));
    cJSON_Delete(data);
    free(table);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value orm_update(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *table = get_text(env, argv[1]);
    char *json_text = table ? get_text(env, argv[2]) : NULL;
    char *where = NULL;
    if (!json_text || !get_optional_text(env, argv[3], &where)) {
        free(json_text);
        free(table);
        return NULL;
    }
    cJSON *data = cJSON_Parse(json_text);
    free(json_text);
    if (!data) {
        free(where);
        free(table);
        return throw_error(env, "cwist: invalid update JSON data");
    }
    bool ok = !take_error(cwist_orm_update(orm, table, data, where));
    cJSON_Delete(data);
    free(where);
    free(table);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value orm_delete(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *table = get_text(env, argv[1]);
    char *where = NULL;
    if (!table || !get_optional_text(env, argv[2], &where)) {
        free(table);
        return NULL;
    }
    bool ok = !take_error(cwist_orm_delete(orm, table, where));
    free(where);
    free(table);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value orm_select(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *table = get_text(env, argv[1]);
    char *columns = table ? get_text(env, argv[2]) : NULL;
    char *where = NULL;
    if (!columns || !get_optional_text(env, argv[3], &where)) {
        free(columns);
        free(table);
        return NULL;
    }
    cJSON *res = NULL;
    bool failed = take_error(cwist_orm_select(orm, table, columns, where, &res));
    free(where);
    free(columns);
    free(table);
    if (failed) {
        cJSON_Delete(res);
        return make_string_or_null(env, NULL);
    }
    return cjson_to_js_string_and_free(env, res);
}

static napi_value orm_insert_returning_int(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *table = get_text(env, argv[1]);
    char *json_text = table ? get_text(env, argv[2]) : NULL;
    char *col = json_text ? get_text(env, argv[3]) : NULL;
    cJSON *data = col ? cJSON_Parse(json_text) : NULL;
    free(json_text);
    if (!data) {
        free(col);
        free(table);
        return make_string_or_null(env, NULL);
    }
    int val = 0;
    bool failed = take_error(cwist_orm_insert_returning_int(orm, table, data, col, &val));
    cJSON_Delete(data);
    free(col);
    free(table);
    if (failed) return make_string_or_null(env, NULL);
    NAPI_OK(env, napi_create_int32(env, val, &out));
    return out;
}

static napi_value orm_insert_returning_long(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *table = get_text(env, argv[1]);
    char *json_text = table ? get_text(env, argv[2]) : NULL;
    char *col = json_text ? get_text(env, argv[3]) : NULL;
    cJSON *data = col ? cJSON_Parse(json_text) : NULL;
    free(json_text);
    if (!data) {
        free(col);
        free(table);
        return make_string_or_null(env, NULL);
    }
    long val = 0;
    bool failed = take_error(cwist_orm_insert_returning_long(orm, table, data, col, &val));
    cJSON_Delete(data);
    free(col);
    free(table);
    if (failed) return make_string_or_null(env, NULL);
    NAPI_OK(env, napi_create_bigint_int64(env, (int64_t)val, &out));
    return out;
}

static napi_value orm_insert_returning_llong(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *table = get_text(env, argv[1]);
    char *json_text = table ? get_text(env, argv[2]) : NULL;
    char *col = json_text ? get_text(env, argv[3]) : NULL;
    cJSON *data = col ? cJSON_Parse(json_text) : NULL;
    free(json_text);
    if (!data) {
        free(col);
        free(table);
        return make_string_or_null(env, NULL);
    }
    long long val = 0;
    bool failed = take_error(cwist_orm_insert_returning_llong(orm, table, data, col, &val));
    cJSON_Delete(data);
    free(col);
    free(table);
    if (failed) return make_string_or_null(env, NULL);
    NAPI_OK(env, napi_create_bigint_int64(env, (int64_t)val, &out));
    return out;
}

static napi_value orm_insert_returning_i64(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *table = get_text(env, argv[1]);
    char *json_text = table ? get_text(env, argv[2]) : NULL;
    char *col = json_text ? get_text(env, argv[3]) : NULL;
    cJSON *data = col ? cJSON_Parse(json_text) : NULL;
    free(json_text);
    if (!data) {
        free(col);
        free(table);
        return make_string_or_null(env, NULL);
    }
    int64_t val = 0;
    bool failed = take_error(cwist_orm_insert_returning_i64(orm, table, data, col, &val));
    cJSON_Delete(data);
    free(col);
    free(table);
    if (failed) return make_string_or_null(env, NULL);
    NAPI_OK(env, napi_create_bigint_int64(env, val, &out));
    return out;
}

static napi_value orm_insert_returning_json(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *table = get_text(env, argv[1]);
    char *json_text = table ? get_text(env, argv[2]) : NULL;
    char *col = json_text ? get_text(env, argv[3]) : NULL;
    cJSON *data = col ? cJSON_Parse(json_text) : NULL;
    free(json_text);
    if (!data) {
        free(col);
        free(table);
        return make_string_or_null(env, NULL);
    }
    cJSON *res = NULL;
    bool failed = take_error(cwist_orm_insert_returning_json(orm, table, data, col, &res));
    cJSON_Delete(data);
    free(col);
    free(table);
    if (failed) {
        cJSON_Delete(res);
        return make_string_or_null(env, NULL);
    }
    return cjson_to_js_string_and_free(env, res);
}

static napi_value orm_select_one_int(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *table = get_text(env, argv[1]);
    char *col = table ? get_text(env, argv[2]) : NULL;
    char *where = NULL;
    if (!col || !get_optional_text(env, argv[3], &where)) {
        free(col);
        free(table);
        return NULL;
    }
    int val = 0;
    bool failed = take_error(cwist_orm_select_one_int(orm, table, col, where, &val));
    free(where);
    free(col);
    free(table);
    if (failed) return make_string_or_null(env, NULL);
    NAPI_OK(env, napi_create_int32(env, val, &out));
    return out;
}

static napi_value orm_select_one_long(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *table = get_text(env, argv[1]);
    char *col = table ? get_text(env, argv[2]) : NULL;
    char *where = NULL;
    if (!col || !get_optional_text(env, argv[3], &where)) {
        free(col);
        free(table);
        return NULL;
    }
    long val = 0;
    bool failed = take_error(cwist_orm_select_one_long(orm, table, col, where, &val));
    free(where);
    free(col);
    free(table);
    if (failed) return make_string_or_null(env, NULL);
    NAPI_OK(env, napi_create_bigint_int64(env, (int64_t)val, &out));
    return out;
}

static napi_value orm_select_one_llong(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *table = get_text(env, argv[1]);
    char *col = table ? get_text(env, argv[2]) : NULL;
    char *where = NULL;
    if (!col || !get_optional_text(env, argv[3], &where)) {
        free(col);
        free(table);
        return NULL;
    }
    long long val = 0;
    bool failed = take_error(cwist_orm_select_one_llong(orm, table, col, where, &val));
    free(where);
    free(col);
    free(table);
    if (failed) return make_string_or_null(env, NULL);
    NAPI_OK(env, napi_create_bigint_int64(env, (int64_t)val, &out));
    return out;
}

static napi_value orm_select_one_i64(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *table = get_text(env, argv[1]);
    char *col = table ? get_text(env, argv[2]) : NULL;
    char *where = NULL;
    if (!col || !get_optional_text(env, argv[3], &where)) {
        free(col);
        free(table);
        return NULL;
    }
    int64_t val = 0;
    bool failed = take_error(cwist_orm_select_one_i64(orm, table, col, where, &val));
    free(where);
    free(col);
    free(table);
    if (failed) return make_string_or_null(env, NULL);
    NAPI_OK(env, napi_create_bigint_int64(env, val, &out));
    return out;
}

static napi_value orm_select_one_double(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *table = get_text(env, argv[1]);
    char *col = table ? get_text(env, argv[2]) : NULL;
    char *where = NULL;
    if (!col || !get_optional_text(env, argv[3], &where)) {
        free(col);
        free(table);
        return NULL;
    }
    double val = 0.0;
    bool failed = take_error(cwist_orm_select_one_double(orm, table, col, where, &val));
    free(where);
    free(col);
    free(table);
    if (failed) return make_string_or_null(env, NULL);
    NAPI_OK(env, napi_create_double(env, val, &out));
    return out;
}

static napi_value orm_select_one_string(napi_env env, napi_callback_info info) {
    napi_value argv[4], out = NULL;
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *table = get_text(env, argv[1]);
    char *col = table ? get_text(env, argv[2]) : NULL;
    char *where = NULL;
    if (!col || !get_optional_text(env, argv[3], &where)) {
        free(col);
        free(table);
        return NULL;
    }
    char *val = NULL;
    bool failed = take_error(cwist_orm_select_one_string(orm, table, col, where, &val));
    free(where);
    free(col);
    free(table);
    if (failed || !val) {
        cwist_free(val);
        return make_string_or_null(env, NULL);
    }
    napi_status st = napi_create_string_utf8(env, val, NAPI_AUTO_LENGTH, &out);
    cwist_free(val);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create string");
    return out;
}

static napi_value orm_select_one_json(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_orm_t *orm = require_orm(env, argv[0]);
    if (!orm) return NULL;
    char *table = get_text(env, argv[1]);
    char *col = table ? get_text(env, argv[2]) : NULL;
    char *where = NULL;
    if (!col || !get_optional_text(env, argv[3], &where)) {
        free(col);
        free(table);
        return NULL;
    }
    cJSON *res = NULL;
    bool failed = take_error(cwist_orm_select_one_json(orm, table, col, where, &res));
    free(where);
    free(col);
    free(table);
    if (failed) {
        cJSON_Delete(res);
        return make_string_or_null(env, NULL);
    }
    return cjson_to_js_string_and_free(env, res);
}

/* --- 13. cwist_otel_set_header -------------------------------------------- */

static napi_value otel_set_header(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    char *name = get_text(env, argv[0]);
    char *val = NULL;
    if (!name || !get_optional_text(env, argv[1], &val)) {
        free(name);
        return NULL;
    }
    bool ok = !take_error(cwist_otel_set_header(name, val));
    free(val);
    free(name);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

/* --- 14. cwist_zod_validate, cwist_zod_print_errors ----------------------- */

static napi_value zod_validate(napi_env env, napi_callback_info info) {
    napi_value argv[3], obj, v_valid, errs_arr;
    bool print_errs = false;
    if (!get_args(env, info, 3, argv)) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[2], &print_errs));
    char *json_text = get_text(env, argv[0]);
    if (!json_text) return NULL;
    temp_schema ts;
    if (!temp_schema_parse(env, argv[1], &ts)) {
        free(json_text);
        return NULL;
    }
    cJSON *parsed = cJSON_Parse(json_text);
    free(json_text);
    if (!parsed) {
        temp_schema_free(&ts);
        return throw_error(env, "cwist: invalid JSON input");
    }
    cwist_zod_result_t r = cwist_zod_validate(parsed, &ts.schema);
    cJSON_Delete(parsed);
    temp_schema_free(&ts);
    if (print_errs && !r.valid) cwist_zod_print_errors(&r);
    NAPI_OK(env, napi_create_object(env, &obj));
    NAPI_OK(env, napi_get_boolean(env, r.valid, &v_valid));
    NAPI_OK(env, napi_create_array_with_length(env, (size_t)r.error_count, &errs_arr));
    for (int i = 0; i < r.error_count; i++) {
        napi_value item, vf, vm;
        NAPI_OK(env, napi_create_object(env, &item));
        NAPI_OK(env, napi_create_string_utf8(env, r.errors[i].field, NAPI_AUTO_LENGTH, &vf));
        NAPI_OK(env, napi_create_string_utf8(env, r.errors[i].message, NAPI_AUTO_LENGTH, &vm));
        NAPI_OK(env, napi_set_named_property(env, item, "field", vf));
        NAPI_OK(env, napi_set_named_property(env, item, "message", vm));
        NAPI_OK(env, napi_set_element(env, errs_arr, (uint32_t)i, item));
    }
    NAPI_OK(env, napi_set_named_property(env, obj, "valid", v_valid));
    NAPI_OK(env, napi_set_named_property(env, obj, "errors", errs_arr));
    return obj;
}

static napi_value zod_print_errors(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    uint32_t count = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_array_length(env, argv[0], &count));
    cwist_zod_result_t r;
    memset(&r, 0, sizeof(r));
    if (count > CWIST_ZOD_MAX_ERRORS) count = CWIST_ZOD_MAX_ERRORS;
    r.valid = count == 0;
    r.error_count = (int)count;
    for (uint32_t i = 0; i < count; i++) {
        napi_value item, vf, vm;
        if (napi_get_element(env, argv[0], i, &item) != napi_ok) continue;
        if (napi_get_named_property(env, item, "field", &vf) == napi_ok) {
            char *f = get_text(env, vf);
            if (f) {
                snprintf(r.errors[i].field, sizeof(r.errors[i].field), "%s", f);
                free(f);
            }
        }
        if (napi_get_named_property(env, item, "message", &vm) == napi_ok) {
            char *m = get_text(env, vm);
            if (m) {
                snprintf(r.errors[i].message, sizeof(r.errors[i].message), "%s", m);
                free(m);
            }
        }
    }
    cwist_zod_print_errors(&r);
    return NULL;
}

/* --- 15. cwist_template_render, cwist_template_render_file ---------------- */

static napi_value template_render_simple(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    char *src = get_text(env, argv[0]);
    char *data = src ? get_text(env, argv[1]) : NULL;
    if (!data) {
        free(src);
        return NULL;
    }
    cJSON *ctx = cJSON_Parse(data);
    free(data);
    if (!ctx) {
        free(src);
        return throw_error(env, "cwist: invalid template context JSON");
    }
    cwist_sstring *rendered = cwist_template_render(src, ctx);
    cJSON_Delete(ctx);
    free(src);
    return sstring_to_js_and_destroy(env, rendered);
}

static napi_value template_render_file_simple(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    char *path = get_text(env, argv[0]);
    char *data = path ? get_text(env, argv[1]) : NULL;
    if (!data) {
        free(path);
        return NULL;
    }
    cJSON *ctx = cJSON_Parse(data);
    free(data);
    if (!ctx) {
        free(path);
        return throw_error(env, "cwist: invalid template context JSON");
    }
    cwist_sstring *rendered = cwist_template_render_file(path, ctx);
    cJSON_Delete(ctx);
    free(path);
    return sstring_to_js_and_destroy(env, rendered);
}

/* --- 16. cwist_jwt_* remaining -------------------------------------------- */

static napi_value jwt_claims_to_json_and_destroy(napi_env env, cwist_jwt_claims *claims) {
    napi_value out = NULL;
    if (!claims) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    char *json = cJSON_PrintUnformatted(cwist_jwt_claims_json(claims));
    cwist_jwt_claims_destroy(claims);
    if (!json) return throw_error(env, "cwist: out of memory");
    napi_status st = napi_create_string_utf8(env, json, NAPI_AUTO_LENGTH, &out);
    cJSON_free(json);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create JWT claims string");
    return out;
}

static napi_value jwt_verify(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    char *token = get_text(env, argv[0]);
    char *secret = token ? get_text(env, argv[1]) : NULL;
    if (!secret) {
        free(token);
        return NULL;
    }
    cwist_jwt_claims *claims = cwist_jwt_verify(token, secret);
    free(secret);
    free(token);
    return jwt_claims_to_json_and_destroy(env, claims);
}

static napi_value jwt_verify_es256(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    char *token = get_text(env, argv[0]);
    char *key = token ? get_text(env, argv[1]) : NULL;
    if (!key) {
        free(token);
        return NULL;
    }
    cwist_jwt_claims *claims = cwist_jwt_verify_es256(token, key);
    free(key);
    free(token);
    return jwt_claims_to_json_and_destroy(env, claims);
}

static napi_value jwt_verify_ed25519(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    char *token = get_text(env, argv[0]);
    char *key = token ? get_text(env, argv[1]) : NULL;
    if (!key) {
        free(token);
        return NULL;
    }
    cwist_jwt_claims *claims = cwist_jwt_verify_ed25519(token, key);
    free(key);
    free(token);
    return jwt_claims_to_json_and_destroy(env, claims);
}

static napi_value jwt_claim_get(napi_env env, napi_callback_info info) {
    napi_value argv[3], out = NULL;
    if (!get_args(env, info, 3, argv)) return NULL;
    char *token = get_text(env, argv[0]);
    char *secret = token ? get_text(env, argv[1]) : NULL;
    char *key = secret ? get_text(env, argv[2]) : NULL;
    if (!key) {
        free(secret);
        free(token);
        return NULL;
    }
    cwist_jwt_claims *claims = cwist_jwt_verify(token, secret);
    out = make_string_or_null(env, claims ? cwist_jwt_claims_get(claims, key) : NULL);
    cwist_jwt_claims_destroy(claims);
    free(key);
    free(secret);
    free(token);
    return out;
}

static napi_value jwt_chunks_to_js_and_free(napi_env env, cwist_jwt_chunk_t *chunks, size_t count) {
    napi_value arr = NULL;
    if (!chunks) {
        NAPI_OK(env, napi_get_null(env, &arr));
        return arr;
    }
    bool ok = napi_create_array_with_length(env, count, &arr) == napi_ok;
    for (size_t i = 0; ok && i < count; i++) {
        void *dst = NULL;
        napi_value buf;
        ok = napi_create_buffer_copy(env, chunks[i].len, chunks[i].data, &dst, &buf) == napi_ok &&
             napi_set_element(env, arr, (uint32_t)i, buf) == napi_ok;
    }
    cwist_jwt_chunks_free(chunks, count);
    return ok ? arr : throw_error(env, "cwist: cannot build JWT chunks array");
}

static bool read_jwt_chunks(napi_env env, napi_value arr, cwist_jwt_chunk_t **out_chunks,
                            size_t *out_count) {
    uint32_t count = 0;
    *out_chunks = NULL;
    *out_count = 0;
    if (napi_get_array_length(env, arr, &count) != napi_ok) {
        throw_error(env, "cwist: chunks must be an array of Buffers");
        return false;
    }
    if (count == 0) return true;
    cwist_jwt_chunk_t *chunks = calloc(count, sizeof(*chunks));
    if (!chunks) {
        throw_error(env, "cwist: out of memory");
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        napi_value item;
        void *data = NULL;
        size_t len = 0;
        if (napi_get_element(env, arr, i, &item) != napi_ok ||
            napi_get_buffer_info(env, item, &data, &len) != napi_ok) {
            free(chunks);
            throw_error(env, "cwist: each JWT chunk must be a Buffer");
            return false;
        }
        chunks[i].data = (uint8_t *)data;
        chunks[i].len = len;
    }
    *out_chunks = chunks;
    *out_count = count;
    return true;
}

static napi_value jwt_split_chunks(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    uint32_t chunk_size = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &chunk_size));
    if (chunk_size == 0 || chunk_size > UINT16_MAX) {
        napi_throw_range_error(env, NULL, "chunkPayloadSize must be between 1 and 65535");
        return NULL;
    }
    char *token = get_text(env, argv[0]);
    if (!token) return NULL;
    size_t count = 0;
    cwist_jwt_chunk_t *chunks = cwist_jwt_split_chunks(token, (uint16_t)chunk_size, &count);
    free(token);
    return jwt_chunks_to_js_and_free(env, chunks, count);
}

static napi_value jwt_sign_chunks(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    int64_t exp_seconds = 0;
    uint32_t chunk_size = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    if (!get_int64_arg(env, argv[2], &exp_seconds)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[3], &chunk_size));
    if (chunk_size == 0 || chunk_size > UINT16_MAX) {
        napi_throw_range_error(env, NULL, "chunkPayloadSize must be between 1 and 65535");
        return NULL;
    }
    char *payload = get_text(env, argv[0]);
    char *secret = payload ? get_text(env, argv[1]) : NULL;
    if (!secret) {
        free(payload);
        return NULL;
    }
    size_t count = 0;
    cwist_jwt_chunk_t *chunks =
        cwist_jwt_sign_chunks(payload, secret, (long)exp_seconds, (uint16_t)chunk_size, &count);
    free(secret);
    free(payload);
    return jwt_chunks_to_js_and_free(env, chunks, count);
}

static napi_value jwt_join_chunks(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_jwt_chunk_t *chunks = NULL;
    size_t count = 0;
    if (!read_jwt_chunks(env, argv[0], &chunks, &count)) return NULL;
    char *token = cwist_jwt_join_chunks(chunks, count);
    free(chunks);
    if (!token) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_status st = napi_create_string_utf8(env, token, NAPI_AUTO_LENGTH, &out);
    cwist_free(token);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create joined JWT string");
    return out;
}

static napi_value jwt_verify_chunks(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_jwt_chunk_t *chunks = NULL;
    size_t count = 0;
    if (!read_jwt_chunks(env, argv[0], &chunks, &count)) return NULL;
    char *secret = get_text(env, argv[1]);
    if (!secret) {
        free(chunks);
        return NULL;
    }
    cwist_jwt_claims *claims = cwist_jwt_verify_chunks(chunks, count, secret);
    free(secret);
    free(chunks);
    return jwt_claims_to_json_and_destroy(env, claims);
}

/* --- 17. cwist_nuke_* ----------------------------------------------------- */

static napi_value nuke_sync(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value out;
    NAPI_OK(env, napi_create_int32(env, cwist_nuke_sync(), &out));
    return out;
}

static napi_value nuke_serialize(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value out = NULL;
    sqlite3_int64 sz = 0;
    unsigned char *buf = cwist_nuke_serialize(&sz);
    if (!buf || sz < 0) {
        if (buf) sqlite3_free(buf);
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    out = make_buffer_copy(env, buf, (size_t)sz);
    sqlite3_free(buf);
    return out;
}

static napi_value nuke_deserialize(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    void *data = NULL;
    size_t len = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_buffer_info(env, argv[0], &data, &len));
    if (len == 0 || len > (size_t)INT64_MAX) {
        napi_throw_range_error(env, NULL, "invalid serialized NukeDB buffer length");
        return NULL;
    }
    unsigned char *copy = sqlite3_malloc((int)len);
    if (!copy) return throw_error(env, "cwist: sqlite3_malloc failed");
    memcpy(copy, data, len);
    /* Ownership of copy transfers to SQLite on both success and failure. */
    int rc = cwist_nuke_deserialize(copy, (sqlite3_int64)len);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

/* --- 18. cwist_log_* and cwist_logger_* ----------------------------------- */

static napi_value log_init(napi_env env, napi_callback_info info) {
    (void)env;
    (void)info;
    cwist_log_init();
    return NULL;
}

static napi_value log_write(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t level = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &level));
    if (level < CWIST_LOG_LEVEL_NONE || level > CWIST_LOG_LEVEL_ERROR) {
        napi_throw_range_error(env, NULL, "macro log level out of range");
        return NULL;
    }
    char *msg = get_text(env, argv[1]);
    if (!msg) return NULL;
    cwist_log_write((cwist_macro_log_level_t)level, "%s", msg);
    free(msg);
    return NULL;
}

static napi_value logger_level_helper(napi_env env, napi_callback_info info, int level) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    char *name = get_text(env, argv[0]);
    char *msg = name ? get_text(env, argv[1]) : NULL;
    if (!msg) {
        free(name);
        return NULL;
    }
    cwist_logger *log = cwist_logger_create(name);
    free(name);
    if (!log) {
        free(msg);
        return throw_error(env, "cwist_logger_create failed");
    }
    switch (level) {
        case 0: cwist_logger_debug(log, "%s", msg); break;
        case 1: cwist_logger_info(log, "%s", msg); break;
        case 2: cwist_logger_warn(log, "%s", msg); break;
        default: cwist_logger_error(log, "%s", msg); break;
    }
    cwist_logger_destroy(log);
    free(msg);
    return NULL;
}

static napi_value logger_debug(napi_env env, napi_callback_info info) {
    return logger_level_helper(env, info, 0);
}

static napi_value logger_info(napi_env env, napi_callback_info info) {
    return logger_level_helper(env, info, 1);
}

static napi_value logger_warn(napi_env env, napi_callback_info info) {
    return logger_level_helper(env, info, 2);
}

static napi_value logger_error(napi_env env, napi_callback_info info) {
    return logger_level_helper(env, info, 3);
}

/* --- 19. cwist_shutdown_* ------------------------------------------------- */

static napi_value shutdown_install_handlers(napi_env env, napi_callback_info info) {
    (void)env;
    (void)info;
    cwist_shutdown_install_handlers();
    return NULL;
}

static napi_value shutdown_restore_handlers(napi_env env, napi_callback_info info) {
    (void)env;
    (void)info;
    cwist_shutdown_restore_handlers();
    return NULL;
}

/* --- 20. cwist_apply_profile, cwist_tcp_cork_enabled, client IP ----------- */

static napi_value apply_profile(napi_env env, napi_callback_info info) {
    (void)env;
    (void)info;
    cwist_apply_profile();
    return NULL;
}

static napi_value tcp_cork_enabled(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value out;
    NAPI_OK(env, napi_get_boolean(env, cwist_tcp_cork_enabled(), &out));
    return out;
}

static napi_value get_client_ip_from_fd(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    int32_t fd = -1;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &fd));
    if (fd < 0) {
        napi_throw_range_error(env, NULL, "fd must be non-negative");
        return NULL;
    }
    return sstring_to_js_and_destroy(env, cwist_get_client_ip_from_fd(fd));
}

/* --- 21. cwist_flash_* ---------------------------------------------------- */

typedef struct js_flash_store {
    cwist_http_request *req;
} js_flash_store;

static void flash_store_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_flash_store *fs = (js_flash_store *)data;
    if (fs->req) {
        cwist_http_request_destroy(fs->req);
        fs->req = NULL;
    }
    free(fs);
}

static cwist_http_request *require_flash_req(napi_env env, napi_value value) {
    js_flash_store *fs = get_handle(env, value, &TAG_FLASH_STORE);
    if (!fs) return NULL;
    if (!fs->req) {
        throw_error(env, "cwist: flash store is destroyed");
        return NULL;
    }
    return fs->req;
}

static napi_value flash_store_create(napi_env env, napi_callback_info info) {
    (void)info;
    js_flash_store *fs = malloc(sizeof(*fs));
    cwist_http_request *req = fs ? cwist_http_request_create() : NULL;
    if (!fs || !req) {
        free(fs);
        return throw_error(env, "cwist_http_request_create failed");
    }
    fs->req = req;
    napi_value handle = NULL;
    if (make_handle(env, fs, flash_store_finalize, &TAG_FLASH_STORE, &handle) != napi_ok) {
        cwist_http_request_destroy(req);
        free(fs);
        return throw_error(env, "cwist: cannot create flash store handle");
    }
    return handle;
}

static napi_value flash_store_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_flash_store *fs = get_handle(env, argv[0], &TAG_FLASH_STORE);
    if (!fs) return NULL;
    if (fs->req) {
        cwist_http_request_destroy(fs->req);
        fs->req = NULL;
    }
    return NULL;
}

static napi_value flash_set(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_http_request *req = require_flash_req(env, argv[0]);
    if (!req) return NULL;
    char *key = get_text(env, argv[1]);
    char *val = key ? get_text(env, argv[2]) : NULL;
    if (!val) {
        free(key);
        return NULL;
    }
    cwist_flash_set(req, key, val);
    free(val);
    free(key);
    return NULL;
}

static napi_value flash_get(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_http_request *req = require_flash_req(env, argv[0]);
    if (!req) return NULL;
    char *key = get_text(env, argv[1]);
    if (!key) return NULL;
    const char *val = cwist_flash_get(req, key);
    free(key);
    if (!val) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_status st = napi_create_string_utf8(env, val, NAPI_AUTO_LENGTH, &out);
    cwist_free((void *)val);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create flash value string");
    return out;
}

static napi_value flash_peek(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_http_request *req = require_flash_req(env, argv[0]);
    if (!req) return NULL;
    char *key = get_text(env, argv[1]);
    if (!key) return NULL;
    const char *val = cwist_flash_peek(req, key);
    free(key);
    return make_string_or_null(env, val);
}

static napi_value flash_pop_all_json(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_http_request *req = require_flash_req(env, argv[0]);
    if (!req) return NULL;
    char *json = cwist_flash_pop_all_json(req);
    if (!json) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_status st = napi_create_string_utf8(env, json, NAPI_AUTO_LENGTH, &out);
    cwist_free(json);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create flash JSON string");
    return out;
}

/* --- 22. cwist_seq_* ------------------------------------------------------ */

typedef struct js_seq_assembler {
    cwist_seq_assembler_t *a;
} js_seq_assembler;

static void seq_assembler_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_seq_assembler *sa = (js_seq_assembler *)data;
    if (sa->a) {
        cwist_seq_assembler_destroy(sa->a);
        sa->a = NULL;
    }
    free(sa);
}

static cwist_seq_assembler_t *require_seq_assembler(napi_env env, napi_value value) {
    js_seq_assembler *sa = get_handle(env, value, &TAG_SEQ_ASSEMBLER);
    if (!sa) return NULL;
    if (!sa->a) {
        throw_error(env, "cwist: seq assembler is destroyed");
        return NULL;
    }
    return sa->a;
}

static napi_value seq_chunk_build_header(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    uint32_t seq = 0, total = 0, payload_len = 0, chunk_size = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[0], &seq));
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &total));
    NAPI_OK(env, napi_get_value_uint32(env, argv[2], &payload_len));
    NAPI_OK(env, napi_get_value_uint32(env, argv[3], &chunk_size));
    if (seq > UINT16_MAX || total > UINT16_MAX || payload_len > UINT16_MAX ||
        chunk_size > UINT16_MAX) {
        napi_throw_range_error(env, NULL, "chunk header fields must fit in uint16");
        return NULL;
    }
    uint8_t hdr[CWIST_SEQ_HEADER_SIZE];
    cwist_seq_chunk_build_header(hdr, (uint16_t)seq, (uint16_t)total, (uint16_t)payload_len,
                                 (uint16_t)chunk_size);
    return make_buffer_copy(env, hdr, sizeof(hdr));
}

static napi_value seq_chunk_parse(napi_env env, napi_callback_info info) {
    napi_value argv[1], obj, v_seq, v_total, v_plen, v_csize, v_payload;
    void *data = NULL;
    size_t len = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_buffer_info(env, argv[0], &data, &len));
    cwist_seq_chunk_t chunk;
    if (!cwist_seq_chunk_parse((const uint8_t *)data, len, &chunk)) {
        return make_string_or_null(env, NULL);
    }
    void *dst = NULL;
    if (napi_create_object(env, &obj) != napi_ok ||
        napi_create_uint32(env, chunk.seq, &v_seq) != napi_ok ||
        napi_create_uint32(env, chunk.total, &v_total) != napi_ok ||
        napi_create_uint32(env, chunk.payload_len, &v_plen) != napi_ok ||
        napi_create_uint32(env, chunk.chunk_size, &v_csize) != napi_ok ||
        napi_create_buffer_copy(
            env, chunk.payload_len,
            chunk.payload_len > 0 && chunk.payload ? (const void *)chunk.payload : "", &dst,
            &v_payload) != napi_ok ||
        napi_set_named_property(env, obj, "seq", v_seq) != napi_ok ||
        napi_set_named_property(env, obj, "total", v_total) != napi_ok ||
        napi_set_named_property(env, obj, "payloadLen", v_plen) != napi_ok ||
        napi_set_named_property(env, obj, "chunkSize", v_csize) != napi_ok ||
        napi_set_named_property(env, obj, "payload", v_payload) != napi_ok) {
        return throw_error(env, "cwist: cannot build parsed chunk object");
    }
    return obj;
}

static napi_value seq_assembler_wrap(napi_env env, cwist_seq_assembler_t *raw) {
    js_seq_assembler *sa = malloc(sizeof(*sa));
    if (!sa || !raw) {
        if (raw) cwist_seq_assembler_destroy(raw);
        free(sa);
        return throw_error(env, "cwist: cannot create seq assembler handle");
    }
    sa->a = raw;
    napi_value handle = NULL;
    if (make_handle(env, sa, seq_assembler_finalize, &TAG_SEQ_ASSEMBLER, &handle) != napi_ok) {
        cwist_seq_assembler_destroy(raw);
        free(sa);
        return throw_error(env, "cwist: cannot wrap seq assembler handle");
    }
    return handle;
}

static napi_value seq_assembler_create(napi_env env, napi_callback_info info) {
    (void)info;
    return seq_assembler_wrap(env, cwist_seq_assembler_create());
}

static napi_value seq_assembler_create_limited(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    double max_len_d = 0.0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_double(env, argv[0], &max_len_d));
    if (max_len_d < 0.0) {
        napi_throw_range_error(env, NULL, "maxDataLen must be non-negative");
        return NULL;
    }
    return seq_assembler_wrap(env, cwist_seq_assembler_create_limited((size_t)max_len_d));
}

static napi_value seq_assembler_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_seq_assembler *sa = get_handle(env, argv[0], &TAG_SEQ_ASSEMBLER);
    if (!sa) return NULL;
    if (sa->a) {
        cwist_seq_assembler_destroy(sa->a);
        sa->a = NULL;
    }
    return NULL;
}

static napi_value seq_assembler_feed(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    void *data = NULL;
    size_t len = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_seq_assembler_t *a = require_seq_assembler(env, argv[0]);
    if (!a) return NULL;
    NAPI_OK(env, napi_get_buffer_info(env, argv[1], &data, &len));
    cwist_seq_chunk_t chunk;
    if (!cwist_seq_chunk_parse((const uint8_t *)data, len, &chunk)) {
        NAPI_OK(env, napi_get_boolean(env, false, &out));
        return out;
    }
    NAPI_OK(env, napi_get_boolean(env, cwist_seq_assembler_feed(a, &chunk), &out));
    return out;
}

static napi_value seq_assembler_is_complete(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_seq_assembler_t *a = require_seq_assembler(env, argv[0]);
    if (!a) return NULL;
    NAPI_OK(env, napi_get_boolean(env, cwist_seq_assembler_is_complete(a), &out));
    return out;
}

static napi_value seq_assembler_recovery_targets(napi_env env, napi_callback_info info) {
    napi_value argv[1], arr;
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_seq_assembler_t *a = require_seq_assembler(env, argv[0]);
    if (!a) return NULL;
    size_t count = cwist_seq_assembler_recovery_targets(a, NULL, 0);
    NAPI_OK(env, napi_create_array_with_length(env, count, &arr));
    if (count > 0) {
        uint16_t *targets = calloc(count, sizeof(*targets));
        if (!targets) return throw_error(env, "cwist: out of memory");
        size_t got = cwist_seq_assembler_recovery_targets(a, targets, count);
        for (size_t i = 0; i < got; i++) {
            napi_value item;
            if (napi_create_uint32(env, targets[i], &item) != napi_ok ||
                napi_set_element(env, arr, (uint32_t)i, item) != napi_ok) {
                free(targets);
                return throw_error(env, "cwist: cannot build recovery targets array");
            }
        }
        free(targets);
    }
    return arr;
}

static napi_value seq_assembler_get_data(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_seq_assembler_t *a = require_seq_assembler(env, argv[0]);
    if (!a) return NULL;
    const uint8_t *data = NULL;
    size_t len = 0;
    if (!cwist_seq_assembler_get_data(a, &data, &len)) {
        return make_string_or_null(env, NULL);
    }
    return make_buffer_copy(env, data, len);
}

static napi_value seq_assembler_reset(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_seq_assembler_t *a = require_seq_assembler(env, argv[0]);
    if (!a) return NULL;
    cwist_seq_assembler_reset(a);
    return NULL;
}

bool register_core_extra(napi_env env, napi_value exports) {
    const napi_property_descriptor functions[] = {
        /* sstring */
        {"sstringCreate", NULL, sstring_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringInit", NULL, sstring_init, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringInitEscaped", NULL, sstring_init_escaped, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringDestroy", NULL, sstring_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringAssign", NULL, sstring_assign, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringAssignLen", NULL, sstring_assign_len, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringAppend", NULL, sstring_append, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringAppendLen", NULL, sstring_append_len, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringAppendEscaped", NULL, sstring_append_escaped, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"sstringAppendSstring", NULL, sstring_append_sstring, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"sstringAppendSstringEscaped", NULL, sstring_append_sstring_escaped, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"sstringBorrow", NULL, sstring_borrow, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringAdoptLen", NULL, sstring_adopt_len, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringAdoptRegion", NULL, sstring_adopt_region, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringLtrim", NULL, sstring_ltrim, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringRtrim", NULL, sstring_rtrim, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringTrim", NULL, sstring_trim, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringChangeSize", NULL, sstring_change_size, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringSeek", NULL, sstring_seek, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringCopy", NULL, sstring_copy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringCopySstring", NULL, sstring_copy_sstring, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringCompare", NULL, sstring_compare, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringCompareSstring", NULL, sstring_compare_sstring, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"sstringGetSize", NULL, sstring_get_size, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringSubstr", NULL, sstring_substr, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sstringToString", NULL, sstring_to_string, NULL, NULL, NULL, napi_enumerable, NULL},
        /* json builder & schema align */
        {"jsonBuilderCreate", NULL, json_builder_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jsonBuilderDestroy", NULL, json_builder_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jsonBeginObject", NULL, json_begin_object, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jsonBeginObjectKey", NULL, json_begin_object_key, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"jsonEndObject", NULL, json_end_object, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jsonBeginArray", NULL, json_begin_array, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jsonEndArray", NULL, json_end_array, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jsonAddString", NULL, json_add_string, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jsonAddInt", NULL, json_add_int, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jsonAddBool", NULL, json_add_bool, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jsonAddNull", NULL, json_add_null, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jsonAddInt64", NULL, json_add_int64, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jsonAddUint64", NULL, json_add_uint64, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jsonAddDouble", NULL, json_add_double, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jsonAddRaw", NULL, json_add_raw, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jsonGetRaw", NULL, json_get_raw, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jsonSchemaAlign", NULL, json_schema_align, NULL, NULL, NULL, napi_enumerable, NULL},
        /* html */
        {"htmlElementCreate", NULL, html_element_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"htmlElementDestroy", NULL, html_element_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"htmlElementAddAttr", NULL, html_element_add_attr, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"htmlElementSetId", NULL, html_element_set_id, NULL, NULL, NULL, napi_enumerable, NULL},
        {"htmlElementAddClass", NULL, html_element_add_class, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"htmlElementSetText", NULL, html_element_set_text, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"htmlElementAddChild", NULL, html_element_add_child, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"htmlRender", NULL, html_render, NULL, NULL, NULL, napi_enumerable, NULL},
        {"htmlComponentCreate", NULL, html_component_create, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"htmlComponentDestroy", NULL, html_component_destroy, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"htmlComponentName", NULL, html_component_name, NULL, NULL, NULL, napi_enumerable, NULL},
        {"htmlComponentInstantiate", NULL, html_component_instantiate, NULL, NULL, NULL,
         napi_enumerable, NULL},
        /* css */
        {"cssConfigDefaults", NULL, css_config_defaults, NULL, NULL, NULL, napi_enumerable, NULL},
        {"cssGenerateVariables", NULL, css_generate_variables, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"cssGenerateUtilityClasses", NULL, css_generate_utility_classes, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"cssGenerateStylesheet", NULL, css_generate_stylesheet, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"cssBundle", NULL, css_bundle, NULL, NULL, NULL, napi_enumerable, NULL},
        {"cssScopeInit", NULL, css_scope_init, NULL, NULL, NULL, napi_enumerable, NULL},
        {"cssScopeDestroy", NULL, css_scope_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"cssScopeClass", NULL, css_scope_class, NULL, NULL, NULL, napi_enumerable, NULL},
        {"cssScopeAddRule", NULL, css_scope_add_rule, NULL, NULL, NULL, napi_enumerable, NULL},
        {"cssScopeGenerateStylesheet", NULL, css_scope_generate_stylesheet, NULL, NULL, NULL,
         napi_enumerable, NULL},
        /* cookie */
        {"cookieEncode", NULL, cookie_encode, NULL, NULL, NULL, napi_enumerable, NULL},
        {"cookieDecode", NULL, cookie_decode, NULL, NULL, NULL, napi_enumerable, NULL},
        {"cookieGet", NULL, cookie_get, NULL, NULL, NULL, napi_enumerable, NULL},
        {"cookieSet", NULL, cookie_set, NULL, NULL, NULL, napi_enumerable, NULL},
        {"cookieDelete", NULL, cookie_delete, NULL, NULL, NULL, napi_enumerable, NULL},
        /* query map */
        {"queryMapCreate", NULL, query_map_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"queryMapCreateInArena", NULL, query_map_create_in_arena, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"queryMapDestroy", NULL, query_map_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"queryMapParse", NULL, query_map_parse, NULL, NULL, NULL, napi_enumerable, NULL},
        {"queryMapClear", NULL, query_map_clear, NULL, NULL, NULL, napi_enumerable, NULL},
        {"queryMapGet", NULL, query_map_get, NULL, NULL, NULL, napi_enumerable, NULL},
        {"queryMapGetAll", NULL, query_map_get_all, NULL, NULL, NULL, napi_enumerable, NULL},
        {"queryMapSet", NULL, query_map_set, NULL, NULL, NULL, napi_enumerable, NULL},
        {"queryMapDelete", NULL, query_map_delete, NULL, NULL, NULL, napi_enumerable, NULL},
        /* scheduler */
        {"schedulerCreate", NULL, scheduler_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"schedulerDestroy", NULL, scheduler_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"schedulerSubmit", NULL, scheduler_submit, NULL, NULL, NULL, napi_enumerable, NULL},
        {"schedulerSchedule", NULL, scheduler_schedule, NULL, NULL, NULL, napi_enumerable, NULL},
        {"schedulerPendingCount", NULL, scheduler_pending_count, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"schedulerCancelPending", NULL, scheduler_cancel_pending, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"schedulerStats", NULL, scheduler_stats, NULL, NULL, NULL, napi_enumerable, NULL},
        {"schedP2cSelectWorker", NULL, sched_p2c_select_worker, NULL, NULL, NULL, napi_enumerable,
         NULL},
        /* test client, openapi_annotate, url_for */
        {"testClientCreate", NULL, test_client_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"testClientDestroy", NULL, test_client_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"testClientAddRoute", NULL, test_client_add_route, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"testClientGet", NULL, test_client_get, NULL, NULL, NULL, napi_enumerable, NULL},
        {"testClientPost", NULL, test_client_post, NULL, NULL, NULL, napi_enumerable, NULL},
        {"testClientPostJson", NULL, test_client_post_json, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"testClientPut", NULL, test_client_put, NULL, NULL, NULL, napi_enumerable, NULL},
        {"testClientDelete", NULL, test_client_delete, NULL, NULL, NULL, napi_enumerable, NULL},
        {"testClientPatch", NULL, test_client_patch, NULL, NULL, NULL, napi_enumerable, NULL},
        {"testClientRequestEx", NULL, test_client_request_ex, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"testClientPostMultipart", NULL, test_client_post_multipart, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"testClientSetCookie", NULL, test_client_set_cookie, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"testClientGetCookie", NULL, test_client_get_cookie, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"testClientClearCookies", NULL, test_client_clear_cookies, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"testClientOpenApiAnnotate", NULL, test_client_openapi_annotate, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"testClientUrlFor", NULL, test_client_url_for, NULL, NULL, NULL, napi_enumerable, NULL},
        /* bdr */
        {"bdrCreate", NULL, bdr_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"bdrDestroy", NULL, bdr_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"bdrPut", NULL, bdr_put, NULL, NULL, NULL, napi_enumerable, NULL},
        {"bdrPutFixed", NULL, bdr_put_fixed, NULL, NULL, NULL, napi_enumerable, NULL},
        {"bdrPutRevalidatable", NULL, bdr_put_revalidatable, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"bdrGet", NULL, bdr_get, NULL, NULL, NULL, napi_enumerable, NULL},
        {"bdrCopyGet", NULL, bdr_copy_get, NULL, NULL, NULL, napi_enumerable, NULL},
        {"bdrGetPinned", NULL, bdr_get_pinned, NULL, NULL, NULL, napi_enumerable, NULL},
        {"bdrGetPinnedCursor", NULL, bdr_get_pinned_cursor, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"bdrSetLimits", NULL, bdr_set_limits, NULL, NULL, NULL, napi_enumerable, NULL},
        /* compress */
        {"compressRegisterBuiltin", NULL, compress_register_builtin, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"compressUnregisterAll", NULL, compress_unregister_all, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"compressAvailableBackends", NULL, compress_available_backends, NULL, NULL, NULL,
         napi_enumerable, NULL},
        /* arena */
        {"arenaCreate", NULL, arena_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"arenaDestroy", NULL, arena_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"arenaAlloc", NULL, arena_alloc, NULL, NULL, NULL, napi_enumerable, NULL},
        {"arenaOwns", NULL, arena_owns, NULL, NULL, NULL, napi_enumerable, NULL},
        /* orm */
        {"ormSocketpairCloexec", NULL, orm_socketpair_cloexec, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"ormOpenSocket", NULL, orm_open_socket, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormOpenSqlite", NULL, orm_open_sqlite, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormClose", NULL, orm_close, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormImmediateCommit", NULL, orm_immediate_commit, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormUseDialect", NULL, orm_use_dialect, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormCommit", NULL, orm_commit, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormRollback", NULL, orm_rollback, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormExec", NULL, orm_exec, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormQuery", NULL, orm_query, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormQueryTyped", NULL, orm_query_typed, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormInsert", NULL, orm_insert, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormUpdate", NULL, orm_update, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormDelete", NULL, orm_delete, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormSelect", NULL, orm_select, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormInsertReturningInt", NULL, orm_insert_returning_int, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"ormInsertReturningLong", NULL, orm_insert_returning_long, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"ormInsertReturningLlong", NULL, orm_insert_returning_llong, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"ormInsertReturningI64", NULL, orm_insert_returning_i64, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"ormInsertReturningJson", NULL, orm_insert_returning_json, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"ormSelectOneInt", NULL, orm_select_one_int, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormSelectOneLong", NULL, orm_select_one_long, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormSelectOneLlong", NULL, orm_select_one_llong, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormSelectOneI64", NULL, orm_select_one_i64, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ormSelectOneDouble", NULL, orm_select_one_double, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"ormSelectOneString", NULL, orm_select_one_string, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"ormSelectOneJson", NULL, orm_select_one_json, NULL, NULL, NULL, napi_enumerable, NULL},
        /* otel, zod, template */
        {"otelSetHeader", NULL, otel_set_header, NULL, NULL, NULL, napi_enumerable, NULL},
        {"zodValidate", NULL, zod_validate, NULL, NULL, NULL, napi_enumerable, NULL},
        {"zodPrintErrors", NULL, zod_print_errors, NULL, NULL, NULL, napi_enumerable, NULL},
        {"templateRenderSimple", NULL, template_render_simple, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"templateRenderFileSimple", NULL, template_render_file_simple, NULL, NULL, NULL,
         napi_enumerable, NULL},
        /* jwt extra */
        {"jwtVerify", NULL, jwt_verify, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jwtVerifyEs256", NULL, jwt_verify_es256, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jwtVerifyEd25519", NULL, jwt_verify_ed25519, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jwtClaimGet", NULL, jwt_claim_get, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jwtSplitChunks", NULL, jwt_split_chunks, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jwtSignChunks", NULL, jwt_sign_chunks, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jwtJoinChunks", NULL, jwt_join_chunks, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jwtVerifyChunks", NULL, jwt_verify_chunks, NULL, NULL, NULL, napi_enumerable, NULL},
        /* nuke extra */
        {"nukeSync", NULL, nuke_sync, NULL, NULL, NULL, napi_enumerable, NULL},
        {"nukeSerialize", NULL, nuke_serialize, NULL, NULL, NULL, napi_enumerable, NULL},
        {"nukeDeserialize", NULL, nuke_deserialize, NULL, NULL, NULL, napi_enumerable, NULL},
        /* log & logger extra */
        {"logInit", NULL, log_init, NULL, NULL, NULL, napi_enumerable, NULL},
        {"logWrite", NULL, log_write, NULL, NULL, NULL, napi_enumerable, NULL},
        {"loggerDebug", NULL, logger_debug, NULL, NULL, NULL, napi_enumerable, NULL},
        {"loggerInfo", NULL, logger_info, NULL, NULL, NULL, napi_enumerable, NULL},
        {"loggerWarn", NULL, logger_warn, NULL, NULL, NULL, napi_enumerable, NULL},
        {"loggerError", NULL, logger_error, NULL, NULL, NULL, napi_enumerable, NULL},
        /* shutdown */
        {"shutdownInstallHandlers", NULL, shutdown_install_handlers, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"shutdownRestoreHandlers", NULL, shutdown_restore_handlers, NULL, NULL, NULL,
         napi_enumerable, NULL},
        /* profile, tcp_cork, client ip */
        {"applyProfile", NULL, apply_profile, NULL, NULL, NULL, napi_enumerable, NULL},
        {"tcpCorkEnabled", NULL, tcp_cork_enabled, NULL, NULL, NULL, napi_enumerable, NULL},
        {"getClientIpFromFd", NULL, get_client_ip_from_fd, NULL, NULL, NULL, napi_enumerable, NULL},
        /* flash */
        {"flashStoreCreate", NULL, flash_store_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"flashStoreDestroy", NULL, flash_store_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"flashSet", NULL, flash_set, NULL, NULL, NULL, napi_enumerable, NULL},
        {"flashGet", NULL, flash_get, NULL, NULL, NULL, napi_enumerable, NULL},
        {"flashPeek", NULL, flash_peek, NULL, NULL, NULL, napi_enumerable, NULL},
        {"flashPopAllJson", NULL, flash_pop_all_json, NULL, NULL, NULL, napi_enumerable, NULL},
        /* seq */
        {"seqChunkBuildHeader", NULL, seq_chunk_build_header, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"seqChunkParse", NULL, seq_chunk_parse, NULL, NULL, NULL, napi_enumerable, NULL},
        {"seqAssemblerCreate", NULL, seq_assembler_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"seqAssemblerCreateLimited", NULL, seq_assembler_create_limited, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"seqAssemblerDestroy", NULL, seq_assembler_destroy, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"seqAssemblerFeed", NULL, seq_assembler_feed, NULL, NULL, NULL, napi_enumerable, NULL},
        {"seqAssemblerIsComplete", NULL, seq_assembler_is_complete, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"seqAssemblerRecoveryTargets", NULL, seq_assembler_recovery_targets, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"seqAssemblerGetData", NULL, seq_assembler_get_data, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"seqAssemblerReset", NULL, seq_assembler_reset, NULL, NULL, NULL, napi_enumerable, NULL},
    };
    return define_functions(env, exports, functions, sizeof(functions) / sizeof(functions[0]));
}
