/**
 * @file http3.c
 * @brief HTTP/3 client, WebTransport client, PG/MySQL pools, Redis/NATS
 *        remaining ops, streaming multipart, db_sync, SQLite extras, and RDBMS probes.
 *
 * All handles created here are self-contained and use distinct magic tags
 * so this file never assumes the internal layout of structs defined in other
 * binding sources.
 */
#include "util.h"

#include <errno.h>
#include <limits.h>
#include <stdint.h>

/* --- Magic tags for internal handle validation ---------------------------- */

#define MAGIC_H3_CLIENT      0x4833434cu
#define MAGIC_WT_SESSION     0x57545345u
#define MAGIC_WT_STREAM      0x57545354u
#define MAGIC_PG_POOL        0x5047504cu
#define MAGIC_PG_POOLED      0x5047434eu
#define MAGIC_MYSQL_POOL     0x4d59504cu
#define MAGIC_MYSQL_POOLED   0x4d59434eu
#define MAGIC_REDIS_CLIENT   0x5244434cu
#define MAGIC_REDIS_SUB      0x52445342u
#define MAGIC_REDIS_PUB_POOL 0x52445050u
#define MAGIC_NATS_SUB       0x4e545342u
#define MAGIC_MP_STREAM      0x4d505354u
#define MAGIC_MEM_DB         0x4d444231u

/* --- Shared helpers ------------------------------------------------------- */

static napi_value throw_cwist_err(napi_env env, cwist_error_t err, const char *what) {
    char message[512];
    if (err.errtype == CWIST_ERR_INT16) {
        snprintf(message, sizeof(message), "%s (code %d)", what, (int)err.error.err_i16);
    } else if (err.errtype == CWIST_ERR_INT32) {
        snprintf(message, sizeof(message), "%s (code %d)", what, (int)err.error.err_i32);
    } else if (err.errtype == CWIST_ERR_JSON && err.error.err_json) {
        char *json = cJSON_PrintUnformatted(err.error.err_json);
        snprintf(message, sizeof(message), "%s: %s", what, json ? json : "error");
        cJSON_free(json);
    } else {
        snprintf(message, sizeof(message), "%s", what);
    }
    (void)take_error(err);
    return throw_error(env, message);
}

static const napi_type_tag TAG_H3_CLIENT = {0xccba0e2dfbdd427aULL, 0x7b5596c98f4ce277ULL};
static const napi_type_tag TAG_WT_SESSION = {0x01f04e27002d141aULL, 0xa315eaca4bf99fc8ULL};
static const napi_type_tag TAG_WT_STREAM = {0xb0e7eda4b5d65fbfULL, 0x9643e5c1ff511a5fULL};
static const napi_type_tag TAG_PG_POOL = {0xd926d92526a6fb0bULL, 0x41b61705369640c8ULL};
static const napi_type_tag TAG_PG_POOLED = {0xc1a3563511f5925dULL, 0x294f07e3d4606e7eULL};
static const napi_type_tag TAG_MYSQL_POOL = {0x7c98f163e2dfb3f7ULL, 0x44a1bdffb7247f2bULL};
static const napi_type_tag TAG_MYSQL_POOLED = {0x48c284c8c3d860ddULL, 0xfac306c2039f22ccULL};
static const napi_type_tag TAG_REDIS_CLIENT = {0x599cf9eeea5ac746ULL, 0x26cecd589e60907bULL};
static const napi_type_tag TAG_REDIS_SUB = {0x59d8e38333b6526dULL, 0x93103a32819055b9ULL};
static const napi_type_tag TAG_REDIS_PUB_POOL = {0x4e75a4eb49bd0ec3ULL, 0x6eb3368142d013cdULL};
static const napi_type_tag TAG_NATS_SUB = {0x783954e36eb1d191ULL, 0x4e31c811a5af8c0dULL};
static const napi_type_tag TAG_MP_STREAM = {0xdf27c57f613f6cfcULL, 0xb30782edd83e422bULL};
static const napi_type_tag TAG_MEM_DB = {0x3690aa4fbecd80e5ULL, 0x0a9aa8ec90e31007ULL};

static const napi_type_tag *tag_for_magic(uint32_t magic) {
    switch (magic) {
        case MAGIC_H3_CLIENT: return &TAG_H3_CLIENT;
        case MAGIC_WT_SESSION: return &TAG_WT_SESSION;
        case MAGIC_WT_STREAM: return &TAG_WT_STREAM;
        case MAGIC_PG_POOL: return &TAG_PG_POOL;
        case MAGIC_PG_POOLED: return &TAG_PG_POOLED;
        case MAGIC_MYSQL_POOL: return &TAG_MYSQL_POOL;
        case MAGIC_MYSQL_POOLED: return &TAG_MYSQL_POOLED;
        case MAGIC_REDIS_CLIENT: return &TAG_REDIS_CLIENT;
        case MAGIC_REDIS_SUB: return &TAG_REDIS_SUB;
        case MAGIC_REDIS_PUB_POOL: return &TAG_REDIS_PUB_POOL;
        case MAGIC_NATS_SUB: return &TAG_NATS_SUB;
        case MAGIC_MP_STREAM: return &TAG_MP_STREAM;
        case MAGIC_MEM_DB: return &TAG_MEM_DB;
        default: return NULL;
    }
}

static bool get_tagged_external(napi_env env, napi_value value, uint32_t expected_magic,
                                void **out, const char *what) {
    const napi_type_tag *tag = tag_for_magic(expected_magic);
    void *ptr = tag ? get_handle_ex(env, value, tag, what, false) : NULL;
    if (!ptr) {
        if (!tag) throw_error(env, what);
        return false;
    }
    *out = ptr;
    return true;
}

static bool read_buf(napi_env env, napi_value value, const uint8_t **data, size_t *len) {
    bool is_buf = false;
    if (napi_is_buffer(env, value, &is_buf) != napi_ok || !is_buf) {
        napi_throw_type_error(env, NULL, "expected a Buffer");
        return false;
    }
    void *ptr = NULL;
    size_t n = 0;
    if (napi_get_buffer_info(env, value, &ptr, &n) != napi_ok) {
        throw_error(env, "cwist: cannot read Buffer");
        return false;
    }
    static const uint8_t empty = 0;
    *data = (ptr && n > 0) ? (const uint8_t *)ptr : &empty;
    *len = n;
    return true;
}

static bool read_opt_text(napi_env env, napi_value value, char **out) {
    *out = NULL;
    napi_valuetype t = napi_undefined;
    if (napi_typeof(env, value, &t) != napi_ok) {
        throw_error(env, "cwist: cannot inspect optional string argument");
        return false;
    }
    if (t == napi_null || t == napi_undefined) return true;
    char *s = get_text(env, value);
    if (!s) return false;
    *out = s;
    return true;
}

static bool read_u64(napi_env env, napi_value value, uint64_t *out) {
    napi_valuetype t = napi_undefined;
    if (napi_typeof(env, value, &t) != napi_ok) {
        throw_error(env, "cwist: cannot inspect uint64 argument");
        return false;
    }
    if (t == napi_bigint) {
        bool lossless = false;
        if (napi_get_value_bigint_uint64(env, value, out, &lossless) != napi_ok || !lossless) {
            napi_throw_range_error(env, NULL, "value must fit in uint64");
            return false;
        }
        return true;
    }
    if (t == napi_number) {
        double d = 0.0;
        if (napi_get_value_double(env, value, &d) != napi_ok || d < 0.0 ||
            d > 9007199254740991.0) {
            napi_throw_range_error(env, NULL, "value must be a non-negative safe integer");
            return false;
        }
        *out = (uint64_t)d;
        return true;
    }
    napi_throw_type_error(env, NULL, "expected a non-negative integer or BigInt");
    return false;
}

static bool read_crypt_key(napi_env env, napi_value value, cwist_db_crypt_ctx_t *ctx) {
    const uint8_t *key = NULL;
    size_t key_len = 0;
    if (!read_buf(env, value, &key, &key_len)) return false;
    if (key_len != CWIST_DB_CRYPT_KEY_LEN) {
        napi_throw_range_error(env, NULL, "encryption key must be exactly 32 bytes");
        return false;
    }
    memcpy(ctx->kek, key, CWIST_DB_CRYPT_KEY_LEN);
    return true;
}

static napi_value rows_to_json_value(napi_env env, cJSON *rows) {
    napi_value out = NULL;
    if (!rows) {
        NAPI_OK(env, napi_create_string_utf8(env, "[]", 2, &out));
        return out;
    }
    char *json = cJSON_PrintUnformatted(rows);
    cJSON_Delete(rows);
    if (!json) return throw_error(env, "cwist: out of memory");
    napi_status st = napi_create_string_utf8(env, json, NAPI_AUTO_LENGTH, &out);
    cJSON_free(json);
    if (st != napi_ok) return throw_error(env, "cwist: cannot return query rows");
    return out;
}

typedef struct h3_sql_params {
    int count;
    const char **values;
    char **owned;
} h3_sql_params;

static void h3_sql_params_free(h3_sql_params *p) {
    if (!p) return;
    for (int i = 0; i < p->count; i++) free(p->owned[i]);
    free(p->owned);
    free(p->values);
    p->count = 0;
    p->owned = NULL;
    p->values = NULL;
}

static bool read_sql_param_array(napi_env env, napi_value value, h3_sql_params *out) {
    memset(out, 0, sizeof(*out));
    bool is_array = false;
    if (napi_is_array(env, value, &is_array) != napi_ok || !is_array) {
        throw_error(env, "cwist: SQL parameters must be an array");
        return false;
    }
    uint32_t length = 0;
    if (napi_get_array_length(env, value, &length) != napi_ok) {
        throw_error(env, "cwist: cannot read SQL parameter array length");
        return false;
    }
    if (length > (uint32_t)INT_MAX) {
        throw_error(env, "cwist: too many SQL parameters");
        return false;
    }
    if (length == 0) return true;
    out->values = calloc(length, sizeof(out->values[0]));
    out->owned = calloc(length, sizeof(out->owned[0]));
    if (!out->values || !out->owned) {
        h3_sql_params_free(out);
        throw_error(env, "cwist: out of memory");
        return false;
    }
    out->count = (int)length;
    for (uint32_t i = 0; i < length; i++) {
        napi_value item;
        napi_valuetype type = napi_undefined;
        if (napi_get_element(env, value, i, &item) != napi_ok ||
            napi_typeof(env, item, &type) != napi_ok) {
            h3_sql_params_free(out);
            throw_error(env, "cwist: cannot read SQL parameter");
            return false;
        }
        if (type == napi_null || type == napi_undefined) {
            out->values[i] = NULL;
            out->owned[i] = NULL;
        } else if (type == napi_string) {
            char *text = get_text(env, item);
            if (!text) {
                h3_sql_params_free(out);
                return false;
            }
            out->owned[i] = text;
            out->values[i] = text;
        } else {
            h3_sql_params_free(out);
            napi_throw_type_error(env, NULL, "SQL parameters must be strings or null");
            return false;
        }
    }
    return true;
}

static bool read_string_array(napi_env env, napi_value value, char ***out_arr, size_t *out_count) {
    *out_arr = NULL;
    *out_count = 0;
    bool is_array = false;
    if (napi_is_array(env, value, &is_array) != napi_ok || !is_array) {
        napi_throw_type_error(env, NULL, "expected an array of strings");
        return false;
    }
    uint32_t len = 0;
    if (napi_get_array_length(env, value, &len) != napi_ok || len == 0) {
        napi_throw_range_error(env, NULL, "array must contain at least one string");
        return false;
    }
    char **arr = calloc((size_t)len + 1, sizeof(arr[0]));
    if (!arr) {
        throw_error(env, "cwist: out of memory");
        return false;
    }
    for (uint32_t i = 0; i < len; i++) {
        napi_value item;
        if (napi_get_element(env, value, i, &item) != napi_ok) {
            for (uint32_t j = 0; j < i; j++) free(arr[j]);
            free(arr);
            throw_error(env, "cwist: cannot read array element");
            return false;
        }
        arr[i] = get_text(env, item);
        if (!arr[i]) {
            for (uint32_t j = 0; j < i; j++) free(arr[j]);
            free(arr);
            return false;
        }
    }
    arr[len] = NULL;
    *out_arr = arr;
    *out_count = (size_t)len;
    return true;
}

static void free_string_array(char **arr, size_t count) {
    if (!arr) return;
    for (size_t i = 0; i < count; i++) free(arr[i]);
    free(arr);
}

static napi_value build_http_response(napi_env env, cwist_http_response *res) {
    napi_value out = NULL, v_status = NULL, v_headers = NULL, v_body = NULL;
    size_t res_body_len = 0;
    const void *res_body = cwist_http_response_body(res, &res_body_len);
    bool ok = napi_create_object(env, &out) == napi_ok &&
              napi_create_int32(env, (int32_t)cwist_http_response_status(res), &v_status) ==
                  napi_ok &&
              napi_create_array(env, &v_headers) == napi_ok &&
              napi_create_buffer_copy(env, res_body_len, res_body_len > 0 ? res_body : "", NULL,
                                      &v_body) == napi_ok;
    uint32_t idx = 0;
    for (const cwist_http_header_node *n = res->headers; ok && n; n = n->next) {
        const char *k = (n->key && n->key->data) ? n->key->data : "";
        size_t kl = (n->key && n->key->data) ? n->key->size : 0;
        const char *v = (n->value && n->value->data) ? n->value->data : "";
        size_t vl = (n->value && n->value->data) ? n->value->size : 0;
        napi_value nk, nv;
        ok = napi_create_string_latin1(env, k, kl, &nk) == napi_ok &&
             napi_create_string_latin1(env, v, vl, &nv) == napi_ok &&
             napi_set_element(env, v_headers, idx++, nk) == napi_ok &&
             napi_set_element(env, v_headers, idx++, nv) == napi_ok;
    }
    if (ok) {
        ok = napi_set_named_property(env, out, "status", v_status) == napi_ok &&
             napi_set_named_property(env, out, "headers", v_headers) == napi_ok &&
             napi_set_named_property(env, out, "body", v_body) == napi_ok;
    }
    return ok ? out : throw_error(env, "cwist: cannot build HTTP/3 response object");
}

static bool read_header_pairs(napi_env env, napi_value value, cwist_http_header_node **out_head) {
    *out_head = NULL;
    uint32_t pair_len = 0;
    if (napi_get_array_length(env, value, &pair_len) != napi_ok || (pair_len % 2) != 0) {
        throw_error(env, "cwist: headers must be an even-length [name, value, ...] array");
        return false;
    }
    for (uint32_t i = 0; i < pair_len; i += 2) {
        napi_value vk, vv;
        if (napi_get_element(env, value, i, &vk) != napi_ok ||
            napi_get_element(env, value, i + 1, &vv) != napi_ok) {
            cwist_http_header_free_all(*out_head);
            *out_head = NULL;
            throw_error(env, "cwist: cannot read request headers");
            return false;
        }
        char *k = get_text(env, vk);
        char *v = k ? get_text(env, vv) : NULL;
        if (!v) {
            free(k);
            cwist_http_header_free_all(*out_head);
            *out_head = NULL;
            return false;
        }
        bool bad = take_error(cwist_http_header_add(out_head, k, v));
        free(v);
        free(k);
        if (bad) {
            cwist_http_header_free_all(*out_head);
            *out_head = NULL;
            throw_error(env, "cwist_http_header_add rejected header");
            return false;
        }
    }
    return true;
}

/* --- HTTP/3 client and WebTransport client lifetimes ---------------------- */

typedef struct js_wt_client_stream js_wt_client_stream;
typedef struct js_wt_client_session js_wt_client_session;

typedef struct js_http3_client {
    uint32_t magic;
    cwist_http3_client *client;
    size_t refs;
    bool destroyed;
    js_wt_client_session *sessions;
} js_http3_client;

struct js_wt_client_session {
    uint32_t magic;
    js_http3_client *owner;
    cwist_webtransport_client_session *session;
    size_t refs;
    bool closed;
    js_wt_client_session *prev;
    js_wt_client_session *next;
    js_wt_client_stream *streams;
};

struct js_wt_client_stream {
    uint32_t magic;
    js_wt_client_session *owner;
    void *stream;
    bool closed;
    js_wt_client_stream *prev;
    js_wt_client_stream *next;
};

static void h3_client_ref(js_http3_client *c) {
    c->refs++;
}

static void h3_client_unref(js_http3_client *c) {
    if (--c->refs != 0) return;
    free(c);
}

static void wt_session_invalidate_streams(js_wt_client_session *s) {
    for (js_wt_client_stream *st = s->streams; st; st = st->next) {
        st->closed = true;
        st->stream = NULL;
    }
}

static void h3_client_release_native(js_http3_client *c) {
    if (c->destroyed) return;
    c->destroyed = true;
    for (js_wt_client_session *s = c->sessions; s; s = s->next) {
        wt_session_invalidate_streams(s);
        s->closed = true;
        s->session = NULL;
    }
    if (c->client) {
        cwist_http3_client_destroy(c->client);
        c->client = NULL;
    }
}

static void h3_client_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_http3_client *c = (js_http3_client *)data;
    h3_client_release_native(c);
    h3_client_unref(c);
}

static void wt_session_ref(js_wt_client_session *s) {
    s->refs++;
}

static void wt_session_unref(js_wt_client_session *s) {
    if (--s->refs != 0) return;
    if (s->owner) {
        if (s->prev) s->prev->next = s->next;
        else if (s->owner->sessions == s) s->owner->sessions = s->next;
        if (s->next) s->next->prev = s->prev;
        h3_client_unref(s->owner);
        s->owner = NULL;
    }
    free(s);
}

static void wt_session_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_wt_client_session *s = (js_wt_client_session *)data;
    wt_session_invalidate_streams(s);
    s->closed = true;
    s->session = NULL;
    wt_session_unref(s);
}

static void wt_stream_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_wt_client_stream *st = (js_wt_client_stream *)data;
    if (st->owner) {
        if (st->prev) st->prev->next = st->next;
        else if (st->owner->streams == st) st->owner->streams = st->next;
        if (st->next) st->next->prev = st->prev;
        wt_session_unref(st->owner);
        st->owner = NULL;
    }
    st->closed = true;
    st->stream = NULL;
    free(st);
}

static js_http3_client *require_h3_client(napi_env env, napi_value value) {
    void *ptr = NULL;
    if (!get_tagged_external(env, value, MAGIC_H3_CLIENT, &ptr, "cwist: not an Http3Client handle")) {
        return NULL;
    }
    js_http3_client *c = (js_http3_client *)ptr;
    if (c->destroyed || !c->client) {
        throw_error(env, "cwist: Http3Client is closed");
        return NULL;
    }
    return c;
}

static js_wt_client_session *require_wt_session(napi_env env, napi_value value) {
    void *ptr = NULL;
    if (!get_tagged_external(env, value, MAGIC_WT_SESSION, &ptr,
                             "cwist: not a WebTransport session handle")) {
        return NULL;
    }
    js_wt_client_session *s = (js_wt_client_session *)ptr;
    if (s->closed || !s->session) {
        throw_error(env, "cwist: WebTransport session is closed");
        return NULL;
    }
    return s;
}

static js_wt_client_stream *require_wt_stream(napi_env env, napi_value value) {
    void *ptr = NULL;
    if (!get_tagged_external(env, value, MAGIC_WT_STREAM, &ptr,
                             "cwist: not a WebTransport stream handle")) {
        return NULL;
    }
    js_wt_client_stream *st = (js_wt_client_stream *)ptr;
    if (st->closed || !st->stream) {
        throw_error(env, "cwist: WebTransport stream is closed");
        return NULL;
    }
    return st;
}

/* --- HTTP/3 client functions ---------------------------------------------- */

static napi_value h3_client_create(napi_env env, napi_callback_info info) {
    (void)info;
    js_http3_client *c = calloc(1, sizeof(*c));
    cwist_http3_client *raw = c ? cwist_http3_client_create() : NULL;
    if (!c || !raw) {
        free(c);
        return throw_error(env, "cwist_http3_client_create failed");
    }
    c->magic = MAGIC_H3_CLIENT;
    c->client = raw;
    c->refs = 1;
    napi_value handle = NULL;
    if (make_handle(env, c, h3_client_finalize, &TAG_H3_CLIENT, &handle) != napi_ok) {
        h3_client_release_native(c);
        h3_client_unref(c);
        return throw_error(env, "cwist: cannot create Http3Client handle");
    }
    return handle;
}

static napi_value h3_client_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    void *ptr = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_H3_CLIENT, &ptr,
                             "cwist: not an Http3Client handle")) {
        return NULL;
    }
    h3_client_release_native((js_http3_client *)ptr);
    return NULL;
}

static napi_value h3_client_set_server(napi_env env, napi_callback_info info) {
    napi_value argv[3], out = NULL;
    uint32_t port = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[2], &port));
    if (port > 65535u) {
        napi_throw_range_error(env, NULL, "port must be between 0 and 65535");
        return NULL;
    }
    char *host = get_text(env, argv[1]);
    if (!host) return NULL;
    int rc = cwist_http3_client_set_server(c->client, host, (uint16_t)port);
    free(host);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

static napi_value h3_client_set_ca_bundle(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    char *path = NULL;
    if (!read_opt_text(env, argv[1], &path)) return NULL;
    int rc = cwist_http3_client_set_ca_bundle(c->client, (path && path[0]) ? path : NULL);
    free(path);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

static napi_value h3_client_set_insecure(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    bool enabled = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &enabled));
    cwist_http3_client_set_insecure(c->client, enabled ? 1 : 0);
    return NULL;
}

static napi_value h3_client_set_timeout_ms(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t timeout_ms = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &timeout_ms));
    cwist_http3_client_set_timeout_ms(c->client, (int)timeout_ms);
    return NULL;
}

static napi_value h3_client_enable_0rtt(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    bool enabled = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &enabled));
    cwist_http3_client_enable_0rtt(c->client, enabled ? 1 : 0);
    return NULL;
}

static napi_value h3_client_enable_datagrams(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    bool enabled = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &enabled));
    cwist_http3_client_enable_datagrams(c->client, enabled ? 1 : 0);
    return NULL;
}

static napi_value h3_client_enable_datagrams_checked(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    bool enabled = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &enabled));
    cwist_error_t err = cwist_http3_client_enable_datagrams_checked(c->client, enabled ? 1 : 0);
    if (!cwist_error_is_ok(&err)) {
        return throw_cwist_err(env, err, "cwist_http3_client_enable_datagrams_checked failed");
    }
    (void)take_error(err);
    return NULL;
}

static napi_value h3_client_enable_datagram_channel(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    bool enabled = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &enabled));
    int rc = cwist_http3_client_enable_datagram_channel(c->client, enabled ? 1 : 0);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

static napi_value h3_client_enable_datagram_channel_checked(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    bool enabled = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &enabled));
    cwist_error_t err =
        cwist_http3_client_enable_datagram_channel_checked(c->client, enabled ? 1 : 0);
    if (!cwist_error_is_ok(&err)) {
        return throw_cwist_err(env, err,
                               "cwist_http3_client_enable_datagram_channel_checked failed");
    }
    (void)take_error(err);
    return NULL;
}

static napi_value h3_client_set_max_retries(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t retries = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &retries));
    cwist_http3_client_set_max_retries(c->client, (int)retries);
    return NULL;
}

static napi_value h3_client_set_retry_delay_ms(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t delay_ms = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &delay_ms));
    cwist_http3_client_set_retry_delay_ms(c->client, (int)delay_ms);
    return NULL;
}

static napi_value h3_client_set_conn_timeout_ms(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t timeout_ms = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &timeout_ms));
    cwist_http3_client_set_conn_timeout_ms(c->client, (int)timeout_ms);
    return NULL;
}

/* http3ClientRequest(client, path, method, headerPairs, bodyBufOrNull) */
static napi_value h3_client_request(napi_env env, napi_callback_info info) {
    napi_value argv[5];
    if (!get_args(env, info, 5, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    char *path = get_text(env, argv[1]);
    char *method_str = path ? get_string(env, argv[2], true) : NULL;
    if (!method_str) {
        free(path);
        return NULL;
    }
    cwist_http_header_node *req_headers = NULL;
    if (!read_header_pairs(env, argv[3], &req_headers)) {
        free(method_str);
        free(path);
        return NULL;
    }
    napi_valuetype body_type = napi_undefined;
    const uint8_t *body_data = NULL;
    size_t body_len = 0;
    if (napi_typeof(env, argv[4], &body_type) != napi_ok) {
        cwist_http_header_free_all(req_headers);
        free(method_str);
        free(path);
        return throw_error(env, "cwist: cannot inspect body argument");
    }
    if (body_type != napi_null && body_type != napi_undefined) {
        if (!read_buf(env, argv[4], &body_data, &body_len)) {
            cwist_http_header_free_all(req_headers);
            free(method_str);
            free(path);
            return NULL;
        }
    }
    cwist_http_response *res = NULL;
    cwist_http_method_t method = cwist_http_string_to_method(method_str);
    cwist_error_t err = cwist_http3_client_request(
        c->client, path, method, req_headers,
        body_len > 0 ? (const char *)body_data : NULL, body_len, &res);
    cwist_http_header_free_all(req_headers);
    free(method_str);
    free(path);
    if (!cwist_error_is_ok(&err) || !res) {
        cwist_http_response_destroy(res);
        return throw_cwist_err(env, err, "cwist_http3_client_request failed");
    }
    (void)take_error(err);
    napi_value out = build_http_response(env, res);
    cwist_http_response_destroy(res);
    return out;
}

static napi_value h3_client_send_datagram(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    const uint8_t *data = NULL;
    size_t len = 0;
    if (!read_buf(env, argv[1], &data, &len)) return NULL;
    int rc = cwist_http3_client_send_datagram(c->client, data, len);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

static napi_value h3_client_recv_datagram(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    uint32_t max_bytes = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &max_bytes));
    if (max_bytes == 0 || max_bytes > 16u * 1024u * 1024u) {
        napi_throw_range_error(env, NULL, "maxBytes must be between 1 and 16777216");
        return NULL;
    }
    uint8_t *buf = malloc(max_bytes);
    if (!buf) return throw_error(env, "cwist: out of memory");
    errno = 0;
    ssize_t n = cwist_http3_client_recv_datagram(c->client, buf, max_bytes);
    if (n < 0) {
        int saved = errno;
        free(buf);
        if (saved == EAGAIN || saved == EWOULDBLOCK) {
            NAPI_OK(env, napi_get_null(env, &out));
            return out;
        }
        char msg[128];
        snprintf(msg, sizeof(msg), "cwist_http3_client_recv_datagram failed (errno %d)", saved);
        return throw_error(env, msg);
    }
    napi_status st = napi_create_buffer_copy(env, (size_t)n, buf, NULL, &out);
    free(buf);
    if (st != napi_ok) return throw_error(env, "cwist: cannot allocate datagram Buffer");
    return out;
}

static napi_value h3_client_get_datagram_stats(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL, v = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    cwist_http3_datagram_stats stats;
    memset(&stats, 0, sizeof(stats));
    cwist_http3_client_get_datagram_stats(c->client, &stats);
    NAPI_OK(env, napi_create_object(env, &out));
    NAPI_OK(env, napi_create_double(env, (double)stats.enqueued, &v));
    NAPI_OK(env, napi_set_named_property(env, out, "enqueued", v));
    NAPI_OK(env, napi_create_double(env, (double)stats.dequeued, &v));
    NAPI_OK(env, napi_set_named_property(env, out, "dequeued", v));
    NAPI_OK(env, napi_create_double(env, (double)stats.dropped_full, &v));
    NAPI_OK(env, napi_set_named_property(env, out, "droppedFull", v));
    NAPI_OK(env, napi_create_double(env, (double)stats.dropped_alloc, &v));
    NAPI_OK(env, napi_set_named_property(env, out, "droppedAlloc", v));
    NAPI_OK(env, napi_create_double(env, (double)stats.queue_depth, &v));
    NAPI_OK(env, napi_set_named_property(env, out, "queueDepth", v));
    return out;
}

/* --- WebTransport client functions ---------------------------------------- */

static napi_value h3_client_wt_connect(napi_env env, napi_callback_info info) {
    napi_value argv[3], handle = NULL;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    char *path = get_text(env, argv[1]);
    if (!path) return NULL;
    char *origin = NULL;
    if (!read_opt_text(env, argv[2], &origin)) {
        free(path);
        return NULL;
    }
    cwist_webtransport_client_session *raw = NULL;
    cwist_error_t err = cwist_http3_client_webtransport_connect(
        c->client, path, (origin && origin[0]) ? origin : NULL, &raw);
    free(origin);
    free(path);
    if (!cwist_error_is_ok(&err) || !raw) {
        return throw_cwist_err(env, err, "cwist_http3_client_webtransport_connect failed");
    }
    (void)take_error(err);
    js_wt_client_session *s = calloc(1, sizeof(*s));
    if (!s) return throw_error(env, "cwist: out of memory");
    s->magic = MAGIC_WT_SESSION;
    s->owner = c;
    s->session = raw;
    s->refs = 1;
    h3_client_ref(c);
    s->next = c->sessions;
    if (c->sessions) c->sessions->prev = s;
    c->sessions = s;
    if (make_handle(env, s, wt_session_finalize, &TAG_WT_SESSION, &handle) != napi_ok) {
        wt_session_unref(s);
        return throw_error(env, "cwist: cannot create WebTransport session handle");
    }
    return handle;
}

static napi_value wt_client_poll(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    int32_t timeout_ms = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_client *c = require_h3_client(env, argv[0]);
    if (!c) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &timeout_ms));
    int rc = cwist_webtransport_client_poll(c->client, (int)timeout_ms);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

static napi_value wt_client_is_open(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    void *ptr = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_WT_SESSION, &ptr,
                             "cwist: not a WebTransport session handle")) {
        return NULL;
    }
    js_wt_client_session *s = (js_wt_client_session *)ptr;
    bool open = !s->closed && s->session && cwist_webtransport_client_is_open(s->session) != 0;
    NAPI_OK(env, napi_get_boolean(env, open, &out));
    return out;
}

static napi_value wrap_wt_stream(napi_env env, js_wt_client_session *s, void *raw) {
    if (!raw) {
        napi_value out = NULL;
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    js_wt_client_stream *st = calloc(1, sizeof(*st));
    if (!st) return throw_error(env, "cwist: out of memory");
    st->magic = MAGIC_WT_STREAM;
    st->owner = s;
    st->stream = raw;
    wt_session_ref(s);
    st->next = s->streams;
    if (s->streams) s->streams->prev = st;
    s->streams = st;
    napi_value handle = NULL;
    if (make_handle(env, st, wt_stream_finalize, &TAG_WT_STREAM, &handle) != napi_ok) {
        if (st->prev) st->prev->next = st->next;
        else if (s->streams == st) s->streams = st->next;
        if (st->next) st->next->prev = st->prev;
        wt_session_unref(s);
        free(st);
        return throw_error(env, "cwist: cannot create WebTransport stream handle");
    }
    return handle;
}

static napi_value wt_client_open_bidi(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_wt_client_session *s = require_wt_session(env, argv[0]);
    if (!s) return NULL;
    return wrap_wt_stream(env, s, cwist_webtransport_client_open_bidi(s->session));
}

static napi_value wt_client_open_uni(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_wt_client_session *s = require_wt_session(env, argv[0]);
    if (!s) return NULL;
    return wrap_wt_stream(env, s, cwist_webtransport_client_open_uni(s->session));
}

static napi_value wt_client_stream_read(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    uint32_t max_bytes = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_wt_client_stream *st = require_wt_stream(env, argv[0]);
    if (!st) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &max_bytes));
    if (max_bytes == 0 || max_bytes > 16u * 1024u * 1024u) {
        napi_throw_range_error(env, NULL, "maxBytes must be between 1 and 16777216");
        return NULL;
    }
    uint8_t *buf = malloc(max_bytes);
    if (!buf) return throw_error(env, "cwist: out of memory");
    ssize_t n = cwist_webtransport_client_stream_read(st->stream, buf, max_bytes);
    if (n < 0) {
        free(buf);
        return throw_error(env, "cwist_webtransport_client_stream_read failed");
    }
    if (n == 0) {
        free(buf);
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_status res = napi_create_buffer_copy(env, (size_t)n, buf, NULL, &out);
    free(buf);
    if (res != napi_ok) return throw_error(env, "cwist: cannot allocate stream Buffer");
    return out;
}

static napi_value wt_client_stream_write(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_wt_client_stream *st = require_wt_stream(env, argv[0]);
    if (!st) return NULL;
    const uint8_t *data = NULL;
    size_t len = 0;
    if (!read_buf(env, argv[1], &data, &len)) return NULL;
    ssize_t n = cwist_webtransport_client_stream_write(st->stream, data, len);
    NAPI_OK(env, napi_create_double(env, (double)n, &out));
    return out;
}

static napi_value wt_client_stream_flush(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_wt_client_stream *st = require_wt_stream(env, argv[0]);
    if (!st) return NULL;
    int rc = cwist_webtransport_client_stream_flush(st->stream);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

static napi_value wt_client_stream_close(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    void *ptr = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_WT_STREAM, &ptr,
                             "cwist: not a WebTransport stream handle")) {
        return NULL;
    }
    js_wt_client_stream *st = (js_wt_client_stream *)ptr;
    int rc = 0;
    if (!st->closed && st->stream) {
        rc = cwist_webtransport_client_stream_close(st->stream);
        st->closed = true;
        st->stream = NULL;
    }
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

static napi_value wt_client_send_datagram(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_wt_client_session *s = require_wt_session(env, argv[0]);
    if (!s) return NULL;
    const uint8_t *data = NULL;
    size_t len = 0;
    if (!read_buf(env, argv[1], &data, &len)) return NULL;
    ssize_t n = cwist_webtransport_client_send_datagram(s->session, data, len);
    NAPI_OK(env, napi_create_double(env, (double)n, &out));
    return out;
}

static napi_value wt_client_close(napi_env env, napi_callback_info info) {
    napi_value argv[3], out = NULL;
    void *ptr = NULL;
    if (!get_args(env, info, 3, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_WT_SESSION, &ptr,
                             "cwist: not a WebTransport session handle")) {
        return NULL;
    }
    uint64_t code = 0;
    if (!read_u64(env, argv[1], &code)) return NULL;
    char *reason = NULL;
    if (!read_opt_text(env, argv[2], &reason)) return NULL;
    js_wt_client_session *s = (js_wt_client_session *)ptr;
    int rc = 0;
    if (!s->closed && s->session) {
        wt_session_invalidate_streams(s);
        rc = cwist_webtransport_client_close(s->session, code, reason ? reason : "");
        s->closed = true;
        s->session = NULL;
    }
    free(reason);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

/* --- PostgreSQL connection pool ------------------------------------------- */

typedef struct js_pg_pool {
    uint32_t magic;
    cwist_pg_pool_t *pool;
    size_t refs;
    size_t leased;
    bool closing;
} js_pg_pool;

typedef struct js_pg_pooled {
    uint32_t magic;
    js_pg_pool *pool;
    cwist_pg_t *conn;
    bool released;
} js_pg_pooled;

static void pg_pool_maybe_destroy(js_pg_pool *p) {
    if (p->closing && p->pool && p->leased == 0) {
        cwist_pg_pool_destroy(p->pool);
        p->pool = NULL;
    }
}

static void pg_pool_unref(js_pg_pool *p) {
    if (--p->refs != 0) return;
    p->closing = true;
    pg_pool_maybe_destroy(p);
    free(p);
}

static void pg_pool_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_pg_pool *p = (js_pg_pool *)data;
    p->closing = true;
    pg_pool_maybe_destroy(p);
    pg_pool_unref(p);
}

static void pg_pooled_release_native(js_pg_pooled *h) {
    if (h->released) return;
    h->released = true;
    js_pg_pool *p = h->pool;
    if (p && p->pool && h->conn) {
        cwist_pg_pool_release(p->pool, h->conn);
        p->leased--;
        pg_pool_maybe_destroy(p);
    }
    h->conn = NULL;
    h->pool = NULL;
    if (p) pg_pool_unref(p);
}

static void pg_pooled_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_pg_pooled *h = (js_pg_pooled *)data;
    pg_pooled_release_native(h);
    free(h);
}

static js_pg_pool *require_pg_pool(napi_env env, napi_value value) {
    void *ptr = NULL;
    if (!get_tagged_external(env, value, MAGIC_PG_POOL, &ptr, "cwist: not a PgPool handle")) {
        return NULL;
    }
    js_pg_pool *p = (js_pg_pool *)ptr;
    if (p->closing || !p->pool) {
        throw_error(env, "cwist: PostgreSQL pool is closed");
        return NULL;
    }
    return p;
}

static napi_value pg_pool_create(napi_env env, napi_callback_info info) {
    napi_value argv[2], handle = NULL;
    uint32_t size = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &size));
    if (size == 0) {
        napi_throw_range_error(env, NULL, "pool size must be at least 1");
        return NULL;
    }
    char *conninfo = get_text(env, argv[0]);
    if (!conninfo) return NULL;
    cwist_pg_pool_t *raw = cwist_pg_pool_create(conninfo, (size_t)size);
    free(conninfo);
    if (!raw) return throw_error(env, "cwist_pg_pool_create failed");
    js_pg_pool *p = calloc(1, sizeof(*p));
    if (!p) {
        cwist_pg_pool_destroy(raw);
        return throw_error(env, "cwist: out of memory");
    }
    p->magic = MAGIC_PG_POOL;
    p->pool = raw;
    p->refs = 1;
    if (make_handle(env, p, pg_pool_finalize, &TAG_PG_POOL, &handle) != napi_ok) {
        cwist_pg_pool_destroy(raw);
        free(p);
        return throw_error(env, "cwist: cannot create PgPool handle");
    }
    return handle;
}

static napi_value pg_pool_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    void *ptr = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_PG_POOL, &ptr, "cwist: not a PgPool handle")) {
        return NULL;
    }
    js_pg_pool *p = (js_pg_pool *)ptr;
    p->closing = true;
    pg_pool_maybe_destroy(p);
    return NULL;
}

static napi_value pg_pool_acquire(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_pg_pool *p = require_pg_pool(env, argv[0]);
    if (!p) return NULL;
    cwist_pg_t *raw = cwist_pg_pool_acquire(p->pool);
    if (!raw) {
        NAPI_OK(env, napi_get_null(env, &handle));
        return handle;
    }
    js_pg_pooled *h = calloc(1, sizeof(*h));
    if (!h) {
        cwist_pg_pool_release(p->pool, raw);
        return throw_error(env, "cwist: out of memory");
    }
    h->magic = MAGIC_PG_POOLED;
    h->pool = p;
    h->conn = raw;
    p->refs++;
    p->leased++;
    if (make_handle(env, h, pg_pooled_finalize, &TAG_PG_POOLED, &handle) != napi_ok) {
        pg_pooled_release_native(h);
        free(h);
        return throw_error(env, "cwist: cannot create pooled PostgreSQL handle");
    }
    return handle;
}

static napi_value pg_pool_release(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    void *ptr = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_PG_POOLED, &ptr,
                             "cwist: not a pooled PostgreSQL handle")) {
        return NULL;
    }
    pg_pooled_release_native((js_pg_pooled *)ptr);
    return NULL;
}

static napi_value pg_pool_exec(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_pg_pool *p = require_pg_pool(env, argv[0]);
    char *sql = p ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    cwist_error_t err = cwist_pg_pool_exec(p->pool, sql);
    free(sql);
    if (!cwist_error_is_ok(&err)) return throw_cwist_err(env, err, "cwist_pg_pool_exec failed");
    (void)take_error(err);
    return NULL;
}

static napi_value pg_pool_exec_params(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_pg_pool *p = require_pg_pool(env, argv[0]);
    char *sql = p ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    h3_sql_params params;
    if (!read_sql_param_array(env, argv[2], &params)) {
        free(sql);
        return NULL;
    }
    cJSON *rows = NULL;
    cwist_error_t err =
        cwist_pg_pool_exec_params(p->pool, sql, params.count, params.values, &rows);
    h3_sql_params_free(&params);
    free(sql);
    if (!cwist_error_is_ok(&err)) {
        cJSON_Delete(rows);
        return throw_cwist_err(env, err, "cwist_pg_pool_exec_params failed");
    }
    (void)take_error(err);
    return rows_to_json_value(env, rows);
}

static napi_value pg_pool_conn_exec(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    void *ptr = NULL;
    if (!get_args(env, info, 2, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_PG_POOLED, &ptr,
                             "cwist: not a pooled PostgreSQL handle")) {
        return NULL;
    }
    js_pg_pooled *h = (js_pg_pooled *)ptr;
    if (h->released || !h->conn) return throw_error(env, "cwist: pooled PostgreSQL handle is released");
    char *sql = get_text(env, argv[1]);
    if (!sql) return NULL;
    cwist_error_t err = cwist_pg_exec(h->conn, sql);
    free(sql);
    if (!cwist_error_is_ok(&err)) return throw_cwist_err(env, err, "cwist_pg_exec failed");
    (void)take_error(err);
    return NULL;
}

static napi_value pg_pool_conn_exec_params(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    void *ptr = NULL;
    if (!get_args(env, info, 3, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_PG_POOLED, &ptr,
                             "cwist: not a pooled PostgreSQL handle")) {
        return NULL;
    }
    js_pg_pooled *h = (js_pg_pooled *)ptr;
    if (h->released || !h->conn) return throw_error(env, "cwist: pooled PostgreSQL handle is released");
    char *sql = get_text(env, argv[1]);
    if (!sql) return NULL;
    h3_sql_params params;
    if (!read_sql_param_array(env, argv[2], &params)) {
        free(sql);
        return NULL;
    }
    cJSON *rows = NULL;
    cwist_error_t err = cwist_pg_exec_params(h->conn, sql, params.count, params.values, &rows);
    h3_sql_params_free(&params);
    free(sql);
    if (!cwist_error_is_ok(&err)) {
        cJSON_Delete(rows);
        return throw_cwist_err(env, err, "cwist_pg_exec_params failed");
    }
    (void)take_error(err);
    return rows_to_json_value(env, rows);
}

/* --- MySQL connection pool ------------------------------------------------ */

typedef struct js_mysql_pool {
    uint32_t magic;
    cwist_mysql_pool_t *pool;
    size_t refs;
    size_t leased;
    bool closing;
} js_mysql_pool;

typedef struct js_mysql_pooled {
    uint32_t magic;
    js_mysql_pool *pool;
    cwist_mysql_t *conn;
    bool released;
} js_mysql_pooled;

static void mysql_pool_maybe_destroy(js_mysql_pool *p) {
    if (p->closing && p->pool && p->leased == 0) {
        cwist_mysql_pool_destroy(p->pool);
        p->pool = NULL;
    }
}

static void mysql_pool_unref(js_mysql_pool *p) {
    if (--p->refs != 0) return;
    p->closing = true;
    mysql_pool_maybe_destroy(p);
    free(p);
}

static void mysql_pool_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_mysql_pool *p = (js_mysql_pool *)data;
    p->closing = true;
    mysql_pool_maybe_destroy(p);
    mysql_pool_unref(p);
}

static void mysql_pooled_release_native(js_mysql_pooled *h) {
    if (h->released) return;
    h->released = true;
    js_mysql_pool *p = h->pool;
    if (p && p->pool && h->conn) {
        cwist_mysql_pool_release(p->pool, h->conn);
        p->leased--;
        mysql_pool_maybe_destroy(p);
    }
    h->conn = NULL;
    h->pool = NULL;
    if (p) mysql_pool_unref(p);
}

static void mysql_pooled_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_mysql_pooled *h = (js_mysql_pooled *)data;
    mysql_pooled_release_native(h);
    free(h);
}

static js_mysql_pool *require_mysql_pool(napi_env env, napi_value value) {
    void *ptr = NULL;
    if (!get_tagged_external(env, value, MAGIC_MYSQL_POOL, &ptr, "cwist: not a MySqlPool handle")) {
        return NULL;
    }
    js_mysql_pool *p = (js_mysql_pool *)ptr;
    if (p->closing || !p->pool) {
        throw_error(env, "cwist: MySQL pool is closed");
        return NULL;
    }
    return p;
}

static napi_value mysql_pool_create(napi_env env, napi_callback_info info) {
    napi_value argv[2], handle = NULL;
    uint32_t size = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &size));
    if (size == 0) {
        napi_throw_range_error(env, NULL, "pool size must be at least 1");
        return NULL;
    }
    char *conninfo = get_text(env, argv[0]);
    if (!conninfo) return NULL;
    cwist_mysql_pool_t *raw = cwist_mysql_pool_create(conninfo, (size_t)size);
    free(conninfo);
    if (!raw) return throw_error(env, "cwist_mysql_pool_create failed");
    js_mysql_pool *p = calloc(1, sizeof(*p));
    if (!p) {
        cwist_mysql_pool_destroy(raw);
        return throw_error(env, "cwist: out of memory");
    }
    p->magic = MAGIC_MYSQL_POOL;
    p->pool = raw;
    p->refs = 1;
    if (make_handle(env, p, mysql_pool_finalize, &TAG_MYSQL_POOL, &handle) != napi_ok) {
        cwist_mysql_pool_destroy(raw);
        free(p);
        return throw_error(env, "cwist: cannot create MySqlPool handle");
    }
    return handle;
}

static napi_value mysql_pool_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    void *ptr = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_MYSQL_POOL, &ptr,
                             "cwist: not a MySqlPool handle")) {
        return NULL;
    }
    js_mysql_pool *p = (js_mysql_pool *)ptr;
    p->closing = true;
    mysql_pool_maybe_destroy(p);
    return NULL;
}

static napi_value mysql_pool_acquire(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_mysql_pool *p = require_mysql_pool(env, argv[0]);
    if (!p) return NULL;
    cwist_mysql_t *raw = cwist_mysql_pool_acquire(p->pool);
    if (!raw) {
        NAPI_OK(env, napi_get_null(env, &handle));
        return handle;
    }
    js_mysql_pooled *h = calloc(1, sizeof(*h));
    if (!h) {
        cwist_mysql_pool_release(p->pool, raw);
        return throw_error(env, "cwist: out of memory");
    }
    h->magic = MAGIC_MYSQL_POOLED;
    h->pool = p;
    h->conn = raw;
    p->refs++;
    p->leased++;
    if (make_handle(env, h, mysql_pooled_finalize, &TAG_MYSQL_POOLED, &handle) != napi_ok) {
        mysql_pooled_release_native(h);
        free(h);
        return throw_error(env, "cwist: cannot create pooled MySQL handle");
    }
    return handle;
}

static napi_value mysql_pool_release(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    void *ptr = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_MYSQL_POOLED, &ptr,
                             "cwist: not a pooled MySQL handle")) {
        return NULL;
    }
    mysql_pooled_release_native((js_mysql_pooled *)ptr);
    return NULL;
}

static napi_value mysql_pool_exec(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_mysql_pool *p = require_mysql_pool(env, argv[0]);
    char *sql = p ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    cwist_error_t err = cwist_mysql_pool_exec(p->pool, sql);
    free(sql);
    if (!cwist_error_is_ok(&err)) return throw_cwist_err(env, err, "cwist_mysql_pool_exec failed");
    (void)take_error(err);
    return NULL;
}

static napi_value mysql_pool_exec_params(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_mysql_pool *p = require_mysql_pool(env, argv[0]);
    char *sql = p ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    h3_sql_params params;
    if (!read_sql_param_array(env, argv[2], &params)) {
        free(sql);
        return NULL;
    }
    cJSON *rows = NULL;
    cwist_error_t err =
        cwist_mysql_pool_exec_params(p->pool, sql, params.count, params.values, &rows);
    h3_sql_params_free(&params);
    free(sql);
    if (!cwist_error_is_ok(&err)) {
        cJSON_Delete(rows);
        return throw_cwist_err(env, err, "cwist_mysql_pool_exec_params failed");
    }
    (void)take_error(err);
    return rows_to_json_value(env, rows);
}

static napi_value mysql_pool_conn_exec(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    void *ptr = NULL;
    if (!get_args(env, info, 2, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_MYSQL_POOLED, &ptr,
                             "cwist: not a pooled MySQL handle")) {
        return NULL;
    }
    js_mysql_pooled *h = (js_mysql_pooled *)ptr;
    if (h->released || !h->conn) return throw_error(env, "cwist: pooled MySQL handle is released");
    char *sql = get_text(env, argv[1]);
    if (!sql) return NULL;
    cwist_error_t err = cwist_mysql_exec(h->conn, sql);
    free(sql);
    if (!cwist_error_is_ok(&err)) return throw_cwist_err(env, err, "cwist_mysql_exec failed");
    (void)take_error(err);
    return NULL;
}

static napi_value mysql_pool_conn_exec_params(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    void *ptr = NULL;
    if (!get_args(env, info, 3, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_MYSQL_POOLED, &ptr,
                             "cwist: not a pooled MySQL handle")) {
        return NULL;
    }
    js_mysql_pooled *h = (js_mysql_pooled *)ptr;
    if (h->released || !h->conn) return throw_error(env, "cwist: pooled MySQL handle is released");
    char *sql = get_text(env, argv[1]);
    if (!sql) return NULL;
    h3_sql_params params;
    if (!read_sql_param_array(env, argv[2], &params)) {
        free(sql);
        return NULL;
    }
    cJSON *rows = NULL;
    cwist_error_t err = cwist_mysql_exec_params(h->conn, sql, params.count, params.values, &rows);
    h3_sql_params_free(&params);
    free(sql);
    if (!cwist_error_is_ok(&err)) {
        cJSON_Delete(rows);
        return throw_cwist_err(env, err, "cwist_mysql_exec_params failed");
    }
    (void)take_error(err);
    return rows_to_json_value(env, rows);
}

/* --- Standalone Redis expire/publish, subscriber, and publisher pool ------ */

typedef struct js_redis_client {
    uint32_t magic;
    cwist_redis_t *conn;
    bool closed;
} js_redis_client;

static void redis_client_release(js_redis_client *r) {
    if (r->closed) return;
    r->closed = true;
    if (r->conn) {
        cwist_redis_close(r->conn);
        r->conn = NULL;
    }
}

static void redis_client_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_redis_client *r = (js_redis_client *)data;
    redis_client_release(r);
    free(r);
}

static js_redis_client *require_redis_client(napi_env env, napi_value value) {
    void *ptr = NULL;
    if (!get_tagged_external(env, value, MAGIC_REDIS_CLIENT, &ptr,
                             "cwist: not a RedisClient handle")) {
        return NULL;
    }
    js_redis_client *r = (js_redis_client *)ptr;
    if (r->closed || !r->conn) {
        throw_error(env, "cwist: RedisClient is closed");
        return NULL;
    }
    return r;
}

static napi_value redis_client_open(napi_env env, napi_callback_info info) {
    napi_value argv[2], handle = NULL;
    int32_t port = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &port));
    if (port < 1 || port > 65535) {
        napi_throw_range_error(env, NULL, "port must be between 1 and 65535");
        return NULL;
    }
    char *host = get_text(env, argv[0]);
    if (!host) return NULL;
    cwist_redis_t *raw = cwist_redis_connect(host, (int)port);
    free(host);
    if (!raw) return throw_error(env, "cwist_redis_connect failed");
    js_redis_client *r = calloc(1, sizeof(*r));
    if (!r) {
        cwist_redis_close(raw);
        return throw_error(env, "cwist: out of memory");
    }
    r->magic = MAGIC_REDIS_CLIENT;
    r->conn = raw;
    if (make_handle(env, r, redis_client_finalize, &TAG_REDIS_CLIENT, &handle) != napi_ok) {
        redis_client_release(r);
        free(r);
        return throw_error(env, "cwist: cannot create RedisClient handle");
    }
    return handle;
}

static napi_value redis_client_close(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    void *ptr = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_REDIS_CLIENT, &ptr,
                             "cwist: not a RedisClient handle")) {
        return NULL;
    }
    redis_client_release((js_redis_client *)ptr);
    return NULL;
}

static napi_value redis_expire_cmd(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    int32_t seconds = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_redis_client *r = require_redis_client(env, argv[0]);
    if (!r) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[2], &seconds));
    char *key = get_text(env, argv[1]);
    if (!key) return NULL;
    cwist_error_t err = cwist_redis_expire(r->conn, key, (int)seconds);
    free(key);
    if (!cwist_error_is_ok(&err)) return throw_cwist_err(env, err, "cwist_redis_expire failed");
    (void)take_error(err);
    return NULL;
}

static napi_value redis_publish_cmd(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_redis_client *r = require_redis_client(env, argv[0]);
    if (!r) return NULL;
    char *channel = get_text(env, argv[1]);
    char *message = channel ? get_text(env, argv[2]) : NULL;
    if (!message) {
        free(channel);
        return NULL;
    }
    cwist_error_t err = cwist_redis_publish(r->conn, channel, message);
    free(message);
    free(channel);
    if (!cwist_error_is_ok(&err)) return throw_cwist_err(env, err, "cwist_redis_publish failed");
    (void)take_error(err);
    return NULL;
}

/* Redis publisher pool */
typedef struct js_redis_pub_pool {
    uint32_t magic;
    cwist_redis_pool_t *pool;
    bool closed;
} js_redis_pub_pool;

static void redis_pub_pool_release(js_redis_pub_pool *p) {
    if (p->closed) return;
    p->closed = true;
    if (p->pool) {
        cwist_redis_pool_destroy(p->pool);
        p->pool = NULL;
    }
}

static void redis_pub_pool_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_redis_pub_pool *p = (js_redis_pub_pool *)data;
    redis_pub_pool_release(p);
    free(p);
}

static napi_value redis_pub_pool_create(napi_env env, napi_callback_info info) {
    napi_value argv[3], handle = NULL;
    int32_t port = 0;
    uint32_t max_conns = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &port));
    NAPI_OK(env, napi_get_value_uint32(env, argv[2], &max_conns));
    if (port < 1 || port > 65535) {
        napi_throw_range_error(env, NULL, "port must be between 1 and 65535");
        return NULL;
    }
    if (max_conns == 0) {
        napi_throw_range_error(env, NULL, "maxConns must be at least 1");
        return NULL;
    }
    char *host = get_text(env, argv[0]);
    if (!host) return NULL;
    cwist_redis_pool_t *raw = cwist_redis_pool_create(host, (int)port, (size_t)max_conns);
    free(host);
    if (!raw) return throw_error(env, "cwist_redis_pool_create failed");
    js_redis_pub_pool *p = calloc(1, sizeof(*p));
    if (!p) {
        cwist_redis_pool_destroy(raw);
        return throw_error(env, "cwist: out of memory");
    }
    p->magic = MAGIC_REDIS_PUB_POOL;
    p->pool = raw;
    if (make_handle(env, p, redis_pub_pool_finalize, &TAG_REDIS_PUB_POOL, &handle) != napi_ok) {
        redis_pub_pool_release(p);
        free(p);
        return throw_error(env, "cwist: cannot create RedisPubPool handle");
    }
    return handle;
}

static napi_value redis_pub_pool_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    void *ptr = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_REDIS_PUB_POOL, &ptr,
                             "cwist: not a RedisPubPool handle")) {
        return NULL;
    }
    redis_pub_pool_release((js_redis_pub_pool *)ptr);
    return NULL;
}

static napi_value redis_pool_publish_cmd(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    void *ptr = NULL;
    if (!get_args(env, info, 3, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_REDIS_PUB_POOL, &ptr,
                             "cwist: not a RedisPubPool handle")) {
        return NULL;
    }
    js_redis_pub_pool *p = (js_redis_pub_pool *)ptr;
    if (p->closed || !p->pool) return throw_error(env, "cwist: RedisPubPool is closed");
    char *channel = get_text(env, argv[1]);
    char *message = channel ? get_text(env, argv[2]) : NULL;
    if (!message) {
        free(channel);
        return NULL;
    }
    cwist_error_t err = cwist_redis_pool_publish(p->pool, channel, message);
    free(message);
    free(channel);
    if (!cwist_error_is_ok(&err)) {
        return throw_cwist_err(env, err, "cwist_redis_pool_publish failed");
    }
    (void)take_error(err);
    return NULL;
}

/* Redis SUBSCRIBE / PSUBSCRIBE on a dedicated pthread + threadsafe function */
typedef struct sub_msg {
    bool is_close;
    bool is_binary;
    int close_code;
    char *channel;
    char *payload;
    size_t payload_len;
} sub_msg;

static void sub_msg_free(sub_msg *m) {
    if (!m) return;
    free(m->channel);
    free(m->payload);
    free(m);
}

static char *dup_bytes(const char *src, size_t len) {
    char *out = malloc(len + 1);
    if (!out) return NULL;
    if (len > 0 && src) memcpy(out, src, len);
    out[len] = '\0';
    return out;
}

static void sub_js_cb(napi_env env, napi_value js_cb, void *context, void *data) {
    (void)context;
    sub_msg *m = (sub_msg *)data;
    if (env && js_cb) {
        napi_value undef = NULL, argv[3];
        if (napi_get_undefined(env, &undef) == napi_ok) {
            if (m->is_close) {
                if (napi_create_string_latin1(env, "close", 5, &argv[0]) == napi_ok &&
                    napi_create_string_latin1(env, "", 0, &argv[1]) == napi_ok &&
                    napi_create_int32(env, m->close_code, &argv[2]) == napi_ok) {
                    napi_call_function(env, undef, js_cb, 3, argv, NULL);
                }
            } else {
                napi_status payload_st =
                    m->is_binary ? napi_create_buffer_copy(env, m->payload_len,
                                                           m->payload ? m->payload : "", NULL,
                                                           &argv[2])
                                 : napi_create_string_utf8(env, m->payload ? m->payload : "",
                                                           m->payload_len, &argv[2]);
                if (napi_create_string_latin1(env, "message", 7, &argv[0]) == napi_ok &&
                    napi_create_string_utf8(env, m->channel ? m->channel : "", NAPI_AUTO_LENGTH,
                                            &argv[1]) == napi_ok &&
                    payload_st == napi_ok) {
                    napi_call_function(env, undef, js_cb, 3, argv, NULL);
                }
            }
        }
    }
    sub_msg_free(m);
}

typedef struct js_redis_sub {
    uint32_t magic;
    pthread_mutex_t lock;
    pthread_cond_t cv;
    cwist_redis_t *conn;
    napi_threadsafe_function tsfn;
    pthread_t thread;
    bool thread_started;
    bool start_go;
    bool stop_requested;
    bool entered_subscribe;
    bool worker_done;
    bool is_pattern;
    bool stopped;
    bool cleanup_registered;
    char **names;
    size_t count;
} js_redis_sub;

static void redis_sub_post(js_redis_sub *s, sub_msg *m) {
    if (!m) return;
    pthread_mutex_lock(&s->lock);
    napi_threadsafe_function tsfn = s->tsfn;
    bool ok = tsfn && !s->stopped &&
              napi_call_threadsafe_function(tsfn, m, napi_tsfn_nonblocking) == napi_ok;
    pthread_mutex_unlock(&s->lock);
    if (!ok) sub_msg_free(m);
}

static void redis_sub_on_msg(const char *channel, const char *message, void *ctx) {
    js_redis_sub *s = (js_redis_sub *)ctx;
    sub_msg *m = calloc(1, sizeof(*m));
    if (!m) return;
    m->channel = dup_bytes(channel ? channel : "", channel ? strlen(channel) : 0);
    size_t mlen = message ? strlen(message) : 0;
    m->payload = dup_bytes(message ? message : "", mlen);
    m->payload_len = mlen;
    if (!m->channel || !m->payload) {
        sub_msg_free(m);
        return;
    }
    redis_sub_post(s, m);
}

static void redis_sub_on_bin_msg(const char *channel, const char *payload, size_t payload_len,
                                 void *user_data) {
    js_redis_sub *s = (js_redis_sub *)user_data;
    sub_msg *m = calloc(1, sizeof(*m));
    if (!m) return;
    m->is_binary = true;
    m->channel = dup_bytes(channel ? channel : "", channel ? strlen(channel) : 0);
    m->payload = dup_bytes(payload ? payload : "", payload_len);
    m->payload_len = payload_len;
    if (!m->channel || !m->payload) {
        sub_msg_free(m);
        return;
    }
    redis_sub_post(s, m);
}

static void *redis_sub_worker(void *arg) {
    js_redis_sub *s = (js_redis_sub *)arg;
    pthread_mutex_lock(&s->lock);
    while (!s->start_go && !s->stop_requested) {
        pthread_cond_wait(&s->cv, &s->lock);
    }
    if (s->stop_requested) {
        s->worker_done = true;
        pthread_cond_broadcast(&s->cv);
        pthread_mutex_unlock(&s->lock);
        return NULL;
    }
    s->entered_subscribe = true;
    cwist_redis_t *conn = s->conn;
    bool is_pattern = s->is_pattern;
    const char **names = (const char **)s->names;
    size_t count = s->count;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->lock);

    cwist_error_t err = is_pattern
                            ? cwist_redis_psubscribe(conn, names, count, redis_sub_on_bin_msg, s)
                            : cwist_redis_subscribe(conn, names, redis_sub_on_msg, s);
    int code = 0;
    if (!cwist_error_is_ok(&err)) {
        if (err.errtype == CWIST_ERR_INT16) code = (int)err.error.err_i16;
        else if (err.errtype == CWIST_ERR_INT32) code = (int)err.error.err_i32;
        else code = -1;
    }
    (void)take_error(err);
    sub_msg *m = calloc(1, sizeof(*m));
    if (m) {
        m->is_close = true;
        m->close_code = code;
        redis_sub_post(s, m);
    }
    pthread_mutex_lock(&s->lock);
    s->worker_done = true;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->lock);
    return NULL;
}

static void redis_sub_stop_native(js_redis_sub *s) {
    pthread_mutex_lock(&s->lock);
    if (s->stopped) {
        pthread_mutex_unlock(&s->lock);
        return;
    }
    s->stopped = true;
    s->stop_requested = true;
    s->start_go = true;
    bool thread_started = s->thread_started;
    bool entered = s->entered_subscribe;
    cwist_redis_t *conn = s->conn;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->lock);

    if (thread_started && entered && conn) {
        cwist_redis_close(conn);
        conn = NULL;
    }
    if (thread_started) {
        pthread_join(s->thread, NULL);
        pthread_mutex_lock(&s->lock);
        s->thread_started = false;
        pthread_mutex_unlock(&s->lock);
    }
    pthread_mutex_lock(&s->lock);
    if (conn) {
        cwist_redis_close(conn);
    }
    s->conn = NULL;
    napi_threadsafe_function tsfn = s->tsfn;
    s->tsfn = NULL;
    char **names = s->names;
    size_t count = s->count;
    s->names = NULL;
    s->count = 0;
    pthread_mutex_unlock(&s->lock);

    free_string_array(names, count);
    if (tsfn) {
        napi_release_threadsafe_function(tsfn, napi_tsfn_release);
    }
}

static void redis_sub_cleanup(void *arg) {
    js_redis_sub *s = (js_redis_sub *)arg;
    s->cleanup_registered = false;
    redis_sub_stop_native(s);
}

static void redis_sub_finalize(napi_env env, void *data, void *hint) {
    (void)hint;
    js_redis_sub *s = (js_redis_sub *)data;
    if (s->cleanup_registered) {
        napi_remove_env_cleanup_hook(env, redis_sub_cleanup, s);
        s->cleanup_registered = false;
    }
    redis_sub_stop_native(s);
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

static napi_value redis_sub_start(napi_env env, napi_callback_info info, bool is_pattern) {
    napi_value argv[4], name = NULL, handle = NULL;
    int32_t port = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &port));
    if (port < 1 || port > 65535) {
        napi_throw_range_error(env, NULL, "port must be between 1 and 65535");
        return NULL;
    }
    napi_valuetype cb_type = napi_undefined;
    NAPI_OK(env, napi_typeof(env, argv[3], &cb_type));
    if (cb_type != napi_function) {
        napi_throw_type_error(env, NULL, "callback must be a function");
        return NULL;
    }
    char *host = get_text(env, argv[0]);
    if (!host) return NULL;
    char **names = NULL;
    size_t count = 0;
    if (!read_string_array(env, argv[2], &names, &count)) {
        free(host);
        return NULL;
    }
    cwist_redis_t *raw = cwist_redis_connect(host, (int)port);
    free(host);
    if (!raw) {
        free_string_array(names, count);
        return throw_error(env, "cwist_redis_connect failed");
    }
    js_redis_sub *s = calloc(1, sizeof(*s));
    if (!s) {
        cwist_redis_close(raw);
        free_string_array(names, count);
        return throw_error(env, "cwist: out of memory");
    }
    s->magic = MAGIC_REDIS_SUB;
    if (pthread_mutex_init(&s->lock, NULL) != 0) {
        cwist_redis_close(raw);
        free_string_array(names, count);
        free(s);
        return throw_error(env, "cwist: cannot initialize Redis subscriber lock");
    }
    if (pthread_cond_init(&s->cv, NULL) != 0) {
        pthread_mutex_destroy(&s->lock);
        cwist_redis_close(raw);
        free_string_array(names, count);
        free(s);
        return throw_error(env, "cwist: cannot initialize Redis subscriber condvar");
    }
    s->conn = raw;
    s->is_pattern = is_pattern;
    s->names = names;
    s->count = count;
    if (napi_create_string_latin1(env, is_pattern ? "cwist:redis_psub" : "cwist:redis_sub",
                                  NAPI_AUTO_LENGTH, &name) != napi_ok ||
        napi_create_threadsafe_function(env, argv[3], NULL, name, 0, 1, NULL, NULL, s, sub_js_cb,
                                        &s->tsfn) != napi_ok) {
        pthread_cond_destroy(&s->cv);
        pthread_mutex_destroy(&s->lock);
        cwist_redis_close(s->conn);
        s->conn = NULL;
        free_string_array(s->names, s->count);
        free(s);
        return throw_error(env, "cwist: cannot create Redis subscriber callback queue");
    }
    if (napi_add_env_cleanup_hook(env, redis_sub_cleanup, s) != napi_ok) {
        redis_sub_stop_native(s);
        pthread_cond_destroy(&s->cv);
        pthread_mutex_destroy(&s->lock);
        free(s);
        return throw_error(env, "cwist: cannot register Redis subscriber cleanup hook");
    }
    s->cleanup_registered = true;
    if (pthread_create(&s->thread, NULL, redis_sub_worker, s) != 0) {
        napi_remove_env_cleanup_hook(env, redis_sub_cleanup, s);
        s->cleanup_registered = false;
        redis_sub_stop_native(s);
        pthread_cond_destroy(&s->cv);
        pthread_mutex_destroy(&s->lock);
        free(s);
        return throw_error(env, "cwist: cannot start Redis subscriber thread");
    }
    s->thread_started = true;
    if (make_handle(env, s, redis_sub_finalize, &TAG_REDIS_SUB, &handle) != napi_ok) {
        napi_remove_env_cleanup_hook(env, redis_sub_cleanup, s);
        s->cleanup_registered = false;
        redis_sub_stop_native(s);
        pthread_cond_destroy(&s->cv);
        pthread_mutex_destroy(&s->lock);
        free(s);
        return throw_error(env, "cwist: cannot create Redis subscriber handle");
    }
    pthread_mutex_lock(&s->lock);
    s->start_go = true;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->lock);
    return handle;
}

static napi_value redis_subscribe_cmd(napi_env env, napi_callback_info info) {
    return redis_sub_start(env, info, false);
}

static napi_value redis_psubscribe_cmd(napi_env env, napi_callback_info info) {
    return redis_sub_start(env, info, true);
}

static napi_value redis_sub_stop(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    void *ptr = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_REDIS_SUB, &ptr,
                             "cwist: not a RedisSubscriber handle")) {
        return NULL;
    }
    js_redis_sub *s = (js_redis_sub *)ptr;
    if (s->cleanup_registered) {
        napi_remove_env_cleanup_hook(env, redis_sub_cleanup, s);
        s->cleanup_registered = false;
    }
    redis_sub_stop_native(s);
    return NULL;
}

/* --- Standalone NATS client with subscribe/unsubscribe/publish/dispatch --- */

typedef struct js_nats_sub {
    uint32_t magic;
    pthread_mutex_t lock;
    cwist_nats_t *conn;
    napi_threadsafe_function tsfn;
    bool subscribed;
    bool stopping;
    bool closed;
    bool tainted;
    bool cleanup_registered;
} js_nats_sub;

static void nats_sub_on_msg(const char *subject, const char *data, size_t len, void *ctx) {
    js_nats_sub *s = (js_nats_sub *)ctx;
    if (!s) return;
    pthread_mutex_lock(&s->lock);
    if (s->stopping || s->closed || !s->tsfn) {
        pthread_mutex_unlock(&s->lock);
        return;
    }
    sub_msg *m = calloc(1, sizeof(*m));
    if (!m) {
        pthread_mutex_unlock(&s->lock);
        return;
    }
    m->is_binary = true;
    m->channel = dup_bytes(subject ? subject : "", subject ? strlen(subject) : 0);
    m->payload = dup_bytes(data ? data : "", len);
    m->payload_len = len;
    if (!m->channel || !m->payload ||
        napi_call_threadsafe_function(s->tsfn, m, napi_tsfn_nonblocking) != napi_ok) {
        sub_msg_free(m);
    }
    pthread_mutex_unlock(&s->lock);
}

static bool nats_sub_unsub_native(js_nats_sub *s, cwist_error_t *out_err) {
    pthread_mutex_lock(&s->lock);
    s->stopping = true;
    cwist_nats_t *conn = s->subscribed ? s->conn : NULL;
    s->subscribed = false;
    napi_threadsafe_function tsfn = s->tsfn;
    s->tsfn = NULL;
    pthread_mutex_unlock(&s->lock);

    bool ok = true;
    if (conn) {
        cwist_error_t err = cwist_nats_unsubscribe(conn);
        if (!cwist_error_is_ok(&err)) {
            ok = false;
            pthread_mutex_lock(&s->lock);
            s->tainted = true;
            pthread_mutex_unlock(&s->lock);
        }
        if (out_err) *out_err = err;
        else (void)take_error(err);
    }
    if (tsfn) {
        napi_release_threadsafe_function(tsfn, napi_tsfn_release);
    }
    return ok;
}

static void nats_sub_close_native(js_nats_sub *s) {
    pthread_mutex_lock(&s->lock);
    if (s->closed) {
        pthread_mutex_unlock(&s->lock);
        return;
    }
    pthread_mutex_unlock(&s->lock);

    (void)nats_sub_unsub_native(s, NULL);

    pthread_mutex_lock(&s->lock);
    s->closed = true;
    cwist_nats_t *conn = s->conn;
    s->conn = NULL;
    pthread_mutex_unlock(&s->lock);

    if (conn) {
        cwist_nats_destroy(conn);
    }
}

static void nats_sub_cleanup(void *arg) {
    js_nats_sub *s = (js_nats_sub *)arg;
    s->cleanup_registered = false;
    nats_sub_close_native(s);
}

static void nats_sub_finalize(napi_env env, void *data, void *hint) {
    (void)hint;
    js_nats_sub *s = (js_nats_sub *)data;
    if (s->cleanup_registered) {
        napi_remove_env_cleanup_hook(env, nats_sub_cleanup, s);
        s->cleanup_registered = false;
    }
    nats_sub_close_native(s);
    pthread_mutex_lock(&s->lock);
    bool tainted = s->tainted;
    pthread_mutex_unlock(&s->lock);
    /* If unsubscribe timed out with an active callback, retain s safely
     * instead of destroying the mutex or freeing s under the callback. */
    if (!tainted) {
        pthread_mutex_destroy(&s->lock);
        free(s);
    }
}

static js_nats_sub *require_nats_sub(napi_env env, napi_value value) {
    void *ptr = NULL;
    if (!get_tagged_external(env, value, MAGIC_NATS_SUB, &ptr,
                             "cwist: not a NatsSubClient handle")) {
        return NULL;
    }
    js_nats_sub *s = (js_nats_sub *)ptr;
    if (s->closed || !s->conn) {
        throw_error(env, "cwist: NatsSubClient is closed");
        return NULL;
    }
    return s;
}

static napi_value nats_sub_connect(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *url = get_text(env, argv[0]);
    if (!url) return NULL;
    cwist_nats_t *raw = NULL;
    cwist_error_t err = cwist_nats_connect(&raw, url);
    free(url);
    if (!cwist_error_is_ok(&err) || !raw) {
        if (raw) cwist_nats_destroy(raw);
        return throw_cwist_err(env, err, "cwist_nats_connect failed");
    }
    (void)take_error(err);
    js_nats_sub *s = calloc(1, sizeof(*s));
    if (!s) {
        cwist_nats_destroy(raw);
        return throw_error(env, "cwist: out of memory");
    }
    s->magic = MAGIC_NATS_SUB;
    if (pthread_mutex_init(&s->lock, NULL) != 0) {
        cwist_nats_destroy(raw);
        free(s);
        return throw_error(env, "cwist: cannot initialize NATS lock");
    }
    s->conn = raw;
    if (napi_add_env_cleanup_hook(env, nats_sub_cleanup, s) != napi_ok) {
        pthread_mutex_destroy(&s->lock);
        cwist_nats_destroy(raw);
        free(s);
        return throw_error(env, "cwist: cannot register NATS cleanup hook");
    }
    s->cleanup_registered = true;
    if (make_handle(env, s, nats_sub_finalize, &TAG_NATS_SUB, &handle) != napi_ok) {
        napi_remove_env_cleanup_hook(env, nats_sub_cleanup, s);
        s->cleanup_registered = false;
        nats_sub_close_native(s);
        pthread_mutex_destroy(&s->lock);
        free(s);
        return throw_error(env, "cwist: cannot create NatsSubClient handle");
    }
    return handle;
}

static napi_value nats_sub_subscribe(napi_env env, napi_callback_info info) {
    napi_value argv[3], name = NULL;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_nats_sub *s = require_nats_sub(env, argv[0]);
    if (!s) return NULL;
    pthread_mutex_lock(&s->lock);
    bool already = s->subscribed;
    bool tainted = s->tainted;
    pthread_mutex_unlock(&s->lock);
    if (tainted) return throw_error(env, "cwist: NatsSubClient subscription is tainted");
    if (already) return throw_error(env, "cwist: NatsSubClient already subscribed");
    napi_valuetype cb_type = napi_undefined;
    NAPI_OK(env, napi_typeof(env, argv[2], &cb_type));
    if (cb_type != napi_function) {
        napi_throw_type_error(env, NULL, "callback must be a function");
        return NULL;
    }
    char *subject = get_text(env, argv[1]);
    if (!subject) return NULL;
    napi_threadsafe_function tsfn = NULL;
    if (napi_create_string_latin1(env, "cwist:nats_sub", NAPI_AUTO_LENGTH, &name) != napi_ok ||
        napi_create_threadsafe_function(env, argv[2], NULL, name, 0, 1, NULL, NULL, s, sub_js_cb,
                                        &tsfn) != napi_ok) {
        free(subject);
        return throw_error(env, "cwist: cannot create NATS callback queue");
    }
    pthread_mutex_lock(&s->lock);
    if (s->closed || s->tainted || s->subscribed) {
        pthread_mutex_unlock(&s->lock);
        free(subject);
        napi_release_threadsafe_function(tsfn, napi_tsfn_release);
        return throw_error(env, "cwist: NatsSubClient cannot subscribe in current state");
    }
    s->stopping = false;
    s->tsfn = tsfn;
    pthread_mutex_unlock(&s->lock);
    cwist_error_t err = cwist_nats_subscribe(s->conn, subject, nats_sub_on_msg, s);
    free(subject);
    if (!cwist_error_is_ok(&err)) {
        pthread_mutex_lock(&s->lock);
        s->stopping = true;
        napi_threadsafe_function drop = s->tsfn;
        s->tsfn = NULL;
        pthread_mutex_unlock(&s->lock);
        if (drop) napi_release_threadsafe_function(drop, napi_tsfn_release);
        return throw_cwist_err(env, err, "cwist_nats_subscribe failed");
    }
    (void)take_error(err);
    pthread_mutex_lock(&s->lock);
    s->subscribed = true;
    pthread_mutex_unlock(&s->lock);
    return NULL;
}

static napi_value nats_sub_unsubscribe(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_nats_sub *s = require_nats_sub(env, argv[0]);
    if (!s) return NULL;
    pthread_mutex_lock(&s->lock);
    bool was_subscribed = s->subscribed;
    pthread_mutex_unlock(&s->lock);
    if (was_subscribed) {
        cwist_error_t err = {0};
        if (!nats_sub_unsub_native(s, &err)) {
            return throw_cwist_err(env, err, "cwist_nats_unsubscribe failed");
        }
        (void)take_error(err);
    }
    return NULL;
}

static napi_value nats_sub_publish_string(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_nats_sub *s = require_nats_sub(env, argv[0]);
    if (!s) return NULL;
    char *subject = get_text(env, argv[1]);
    char *data = subject ? get_text(env, argv[2]) : NULL;
    if (!data) {
        free(subject);
        return NULL;
    }
    cwist_error_t err = cwist_nats_publish_string(s->conn, subject, data);
    free(data);
    free(subject);
    if (!cwist_error_is_ok(&err)) {
        return throw_cwist_err(env, err, "cwist_nats_publish_string failed");
    }
    (void)take_error(err);
    return NULL;
}

static napi_value nats_sub_dispatch(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_nats_sub *s = require_nats_sub(env, argv[0]);
    if (!s) return NULL;
    cwist_nats_dispatch(s->conn);
    return NULL;
}

static napi_value nats_sub_close(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    void *ptr = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_NATS_SUB, &ptr,
                             "cwist: not a NatsSubClient handle")) {
        return NULL;
    }
    js_nats_sub *s = (js_nats_sub *)ptr;
    if (s->cleanup_registered) {
        napi_remove_env_cleanup_hook(env, nats_sub_cleanup, s);
        s->cleanup_registered = false;
    }
    nats_sub_close_native(s);
    return NULL;
}

/* --- Streaming multipart parser ------------------------------------------- */

typedef struct js_mp_stream {
    uint32_t magic;
    cwist_multipart_stream_t *stream;
    napi_ref on_begin;
    napi_ref on_data;
    napi_ref on_end;
    napi_env active_env;
    bool in_callback;
    bool destroy_pending;
    bool callback_threw;
    bool destroyed;
} js_mp_stream;

static int mp_should_abort(napi_env env, napi_value result, js_mp_stream *s) {
    if (s->destroy_pending) return -1;
    bool pending = false;
    if (napi_is_exception_pending(env, &pending) == napi_ok && pending) {
        s->callback_threw = true;
        return -1;
    }
    if (!result) return 0;
    napi_valuetype t = napi_undefined;
    if (napi_typeof(env, result, &t) != napi_ok) return 0;
    if (t == napi_number) {
        int32_t rc = 0;
        if (napi_get_value_int32(env, result, &rc) == napi_ok && rc != 0) return -1;
    } else if (t == napi_boolean) {
        bool ok = true;
        if (napi_get_value_bool(env, result, &ok) == napi_ok && !ok) return -1;
    }
    return 0;
}

static int mp_on_begin(const cwist_multipart_part_meta_t *meta, void *user_ctx) {
    js_mp_stream *s = (js_mp_stream *)user_ctx;
    if (!s || !s->active_env || !s->on_begin) return 0;
    napi_env env = s->active_env;
    napi_value cb = NULL, undef = NULL, obj = NULL, v = NULL;
    if (napi_get_reference_value(env, s->on_begin, &cb) != napi_ok ||
        napi_get_undefined(env, &undef) != napi_ok ||
        napi_create_object(env, &obj) != napi_ok) {
        return -1;
    }
    if (napi_create_string_utf8(env, meta && meta->name ? meta->name : "", NAPI_AUTO_LENGTH, &v) !=
            napi_ok ||
        napi_set_named_property(env, obj, "name", v) != napi_ok) {
        return -1;
    }
    if (meta && meta->filename) {
        if (napi_create_string_utf8(env, meta->filename, NAPI_AUTO_LENGTH, &v) != napi_ok) return -1;
    } else {
        if (napi_get_null(env, &v) != napi_ok) return -1;
    }
    if (napi_set_named_property(env, obj, "filename", v) != napi_ok) return -1;
    if (meta && meta->content_type) {
        if (napi_create_string_utf8(env, meta->content_type, NAPI_AUTO_LENGTH, &v) != napi_ok) {
            return -1;
        }
    } else {
        if (napi_get_null(env, &v) != napi_ok) return -1;
    }
    if (napi_set_named_property(env, obj, "contentType", v) != napi_ok) return -1;
    napi_value result = NULL;
    if (napi_call_function(env, undef, cb, 1, &obj, &result) != napi_ok) {
        s->callback_threw = true;
        return -1;
    }
    return mp_should_abort(env, result, s);
}

static int mp_on_data(const char *data, size_t len, void *user_ctx) {
    js_mp_stream *s = (js_mp_stream *)user_ctx;
    if (!s || !s->active_env || !s->on_data) return 0;
    napi_env env = s->active_env;
    napi_value cb = NULL, undef = NULL, buf = NULL, result = NULL;
    if (napi_get_reference_value(env, s->on_data, &cb) != napi_ok ||
        napi_get_undefined(env, &undef) != napi_ok ||
        napi_create_buffer_copy(env, len, len > 0 && data ? data : "", NULL, &buf) != napi_ok) {
        return -1;
    }
    if (napi_call_function(env, undef, cb, 1, &buf, &result) != napi_ok) {
        s->callback_threw = true;
        return -1;
    }
    return mp_should_abort(env, result, s);
}

static int mp_on_end(void *user_ctx) {
    js_mp_stream *s = (js_mp_stream *)user_ctx;
    if (!s || !s->active_env || !s->on_end) return 0;
    napi_env env = s->active_env;
    napi_value cb = NULL, undef = NULL, result = NULL;
    if (napi_get_reference_value(env, s->on_end, &cb) != napi_ok ||
        napi_get_undefined(env, &undef) != napi_ok) {
        return -1;
    }
    if (napi_call_function(env, undef, cb, 0, NULL, &result) != napi_ok) {
        s->callback_threw = true;
        return -1;
    }
    return mp_should_abort(env, result, s);
}

static void mp_stream_release(napi_env env, js_mp_stream *s) {
    if (s->destroyed) return;
    if (s->in_callback) {
        s->destroy_pending = true;
        return;
    }
    s->destroyed = true;
    if (s->stream) {
        cwist_multipart_stream_destroy(s->stream);
        s->stream = NULL;
    }
    if (s->on_begin) {
        napi_delete_reference(env, s->on_begin);
        s->on_begin = NULL;
    }
    if (s->on_data) {
        napi_delete_reference(env, s->on_data);
        s->on_data = NULL;
    }
    if (s->on_end) {
        napi_delete_reference(env, s->on_end);
        s->on_end = NULL;
    }
}

static void mp_stream_finalize(napi_env env, void *data, void *hint) {
    (void)hint;
    js_mp_stream *s = (js_mp_stream *)data;
    mp_stream_release(env, s);
    free(s);
}

static bool read_opt_cb_ref(napi_env env, napi_value value, napi_ref *out_ref) {
    *out_ref = NULL;
    napi_valuetype t = napi_undefined;
    if (napi_typeof(env, value, &t) != napi_ok) {
        throw_error(env, "cwist: cannot inspect callback argument");
        return false;
    }
    if (t == napi_null || t == napi_undefined) return true;
    if (t != napi_function) {
        napi_throw_type_error(env, NULL, "multipart callback must be a function or null");
        return false;
    }
    if (napi_create_reference(env, value, 1, out_ref) != napi_ok) {
        throw_error(env, "cwist: cannot retain multipart callback");
        return false;
    }
    return true;
}

/* multipartStreamCreate(contentType, onBegin, onData, onEnd, maxHeaderBytes, maxParts) */
static napi_value mp_stream_create(napi_env env, napi_callback_info info) {
    napi_value argv[6], handle = NULL;
    uint32_t max_hdr = 0, max_parts = 0;
    if (!get_args(env, info, 6, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[4], &max_hdr));
    NAPI_OK(env, napi_get_value_uint32(env, argv[5], &max_parts));
    char *ct = get_text(env, argv[0]);
    if (!ct) return NULL;
    js_mp_stream *s = calloc(1, sizeof(*s));
    if (!s) {
        free(ct);
        return throw_error(env, "cwist: out of memory");
    }
    s->magic = MAGIC_MP_STREAM;
    if (!read_opt_cb_ref(env, argv[1], &s->on_begin) ||
        !read_opt_cb_ref(env, argv[2], &s->on_data) ||
        !read_opt_cb_ref(env, argv[3], &s->on_end)) {
        free(ct);
        mp_stream_release(env, s);
        free(s);
        return NULL;
    }
    cwist_multipart_stream_callbacks_t cbs = {
        .on_part_begin = s->on_begin ? mp_on_begin : NULL,
        .on_part_data = s->on_data ? mp_on_data : NULL,
        .on_part_end = s->on_end ? mp_on_end : NULL,
    };
    s->stream = cwist_multipart_stream_create(ct, &cbs, s, (size_t)max_hdr, (size_t)max_parts);
    free(ct);
    if (!s->stream) {
        mp_stream_release(env, s);
        free(s);
        return throw_error(env, "cwist_multipart_stream_create failed");
    }
    if (make_handle(env, s, mp_stream_finalize, &TAG_MP_STREAM, &handle) != napi_ok) {
        mp_stream_release(env, s);
        free(s);
        return throw_error(env, "cwist: cannot create MultipartStream handle");
    }
    return handle;
}

static napi_value mp_stream_feed(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    void *ptr = NULL;
    if (!get_args(env, info, 2, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_MP_STREAM, &ptr,
                             "cwist: not a MultipartStream handle")) {
        return NULL;
    }
    js_mp_stream *s = (js_mp_stream *)ptr;
    if (s->destroyed || !s->stream) return throw_error(env, "cwist: MultipartStream is closed");
    if (s->in_callback) return throw_error(env, "cwist: reentrant MultipartStream feed");
    const uint8_t *data = NULL;
    size_t len = 0;
    if (!read_buf(env, argv[1], &data, &len)) return NULL;
    s->active_env = env;
    s->in_callback = true;
    s->destroy_pending = false;
    s->callback_threw = false;
    int rc = cwist_multipart_stream_feed(s->stream, (const char *)data, len);
    s->active_env = NULL;
    s->in_callback = false;
    if (s->destroy_pending) {
        s->destroy_pending = false;
        mp_stream_release(env, s);
    }
    if (s->callback_threw) return NULL;
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

static napi_value mp_stream_finish(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    void *ptr = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_MP_STREAM, &ptr,
                             "cwist: not a MultipartStream handle")) {
        return NULL;
    }
    js_mp_stream *s = (js_mp_stream *)ptr;
    if (s->destroyed || !s->stream) return throw_error(env, "cwist: MultipartStream is closed");
    if (s->in_callback) return throw_error(env, "cwist: reentrant MultipartStream finish");
    s->active_env = env;
    s->in_callback = true;
    s->destroy_pending = false;
    s->callback_threw = false;
    int rc = cwist_multipart_stream_finish(s->stream);
    s->active_env = NULL;
    s->in_callback = false;
    if (s->destroy_pending) {
        s->destroy_pending = false;
        mp_stream_release(env, s);
    }
    if (s->callback_threw) return NULL;
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

static napi_value mp_stream_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    void *ptr = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_MP_STREAM, &ptr,
                             "cwist: not a MultipartStream handle")) {
        return NULL;
    }
    mp_stream_release(env, (js_mp_stream *)ptr);
    return NULL;
}

/* --- In-memory SQLite, serialize, strict/healed, db_crypt legacy, db_sync - */

typedef struct js_mem_db {
    uint32_t magic;
    cwist_db *db;
    bool closed;
} js_mem_db;

static void mem_db_release(js_mem_db *h) {
    if (h->closed) return;
    h->closed = true;
    if (h->db) {
        cwist_db_close(h->db);
        h->db = NULL;
    }
}

static void mem_db_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_mem_db *h = (js_mem_db *)data;
    mem_db_release(h);
    free(h);
}

static js_mem_db *require_mem_db(napi_env env, napi_value value) {
    void *ptr = NULL;
    if (!get_tagged_external(env, value, MAGIC_MEM_DB, &ptr,
                             "cwist: not a MemoryDb handle")) {
        return NULL;
    }
    js_mem_db *h = (js_mem_db *)ptr;
    if (h->closed || !h->db || !h->db->conn) {
        throw_error(env, "cwist: MemoryDb handle is closed");
        return NULL;
    }
    return h;
}

typedef struct temp_schema {
    cwist_schema_t schema;
    cwist_schema_field_t *fields;
    uint32_t count;
    bool present;
} temp_schema;

static void temp_schema_free(temp_schema *ts) {
    for (uint32_t i = 0; i < ts->count; i++) {
        free((char *)ts->fields[i].name);
        for (int a = 0; a < CWIST_SCHEMA_MAX_ALIASES; a++) {
            free((char *)ts->fields[i].aliases[a]);
        }
    }
    free(ts->fields);
    memset(ts, 0, sizeof(*ts));
}

/* Parse optional [[type, required, name, alias, ...], ...]. */
static bool read_temp_schema(napi_env env, napi_value value, temp_schema *out) {
    memset(out, 0, sizeof(*out));
    napi_valuetype t = napi_undefined;
    if (napi_typeof(env, value, &t) != napi_ok) {
        throw_error(env, "cwist: cannot inspect schema argument");
        return false;
    }
    if (t == napi_null || t == napi_undefined) return true;
    uint32_t count = 0;
    if (napi_get_array_length(env, value, &count) != napi_ok) {
        napi_throw_type_error(env, NULL, "schema must be an array of field specs");
        return false;
    }
    out->fields = count ? calloc(count, sizeof(out->fields[0])) : NULL;
    if (count && !out->fields) {
        throw_error(env, "cwist: out of memory");
        return false;
    }
    out->count = count;
    for (uint32_t i = 0; i < count; i++) {
        napi_value entry, field;
        uint32_t elen = 0;
        int32_t ftype = 0;
        if (napi_get_element(env, value, i, &entry) != napi_ok ||
            napi_get_array_length(env, entry, &elen) != napi_ok || elen < 3 ||
            elen > 3 + CWIST_SCHEMA_MAX_ALIASES ||
            napi_get_element(env, entry, 0, &field) != napi_ok ||
            napi_get_value_int32(env, field, &ftype) != napi_ok ||
            napi_get_element(env, entry, 1, &field) != napi_ok ||
            napi_get_value_bool(env, field, &out->fields[i].required) != napi_ok) {
            temp_schema_free(out);
            throw_error(env, "cwist: invalid schema field entry");
            return false;
        }
        out->fields[i].type = (cwist_field_type_t)ftype;
        for (uint32_t j = 2; j < elen; j++) {
            if (napi_get_element(env, entry, j, &field) != napi_ok) {
                temp_schema_free(out);
                throw_error(env, "cwist: invalid schema field string");
                return false;
            }
            char *text = get_text(env, field);
            if (!text) {
                temp_schema_free(out);
                return false;
            }
            if (j == 2) out->fields[i].name = text;
            else out->fields[i].aliases[j - 3] = text;
        }
    }
    out->schema.fields = out->fields;
    out->schema.field_count = (int)count;
    out->present = true;
    return true;
}

static napi_value db_open_memory(napi_env env, napi_callback_info info) {
    napi_value argv[2], handle = NULL;
    bool readonly = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &readonly));
    const uint8_t *data = NULL;
    size_t len = 0;
    if (!read_buf(env, argv[0], &data, &len)) return NULL;
    cwist_db *raw = NULL;
    cwist_error_t err = cwist_db_open_memory(&raw, data, len, readonly ? 1 : 0);
    if (!cwist_error_is_ok(&err) || !raw) {
        if (raw) cwist_db_close(raw);
        return throw_cwist_err(env, err, "cwist_db_open_memory failed");
    }
    (void)take_error(err);
    js_mem_db *h = calloc(1, sizeof(*h));
    if (!h) {
        cwist_db_close(raw);
        return throw_error(env, "cwist: out of memory");
    }
    h->magic = MAGIC_MEM_DB;
    h->db = raw;
    if (make_handle(env, h, mem_db_finalize, &TAG_MEM_DB, &handle) != napi_ok) {
        mem_db_release(h);
        free(h);
        return throw_error(env, "cwist: cannot create MemoryDb handle");
    }
    return handle;
}

static napi_value db_close_memory(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    void *ptr = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged_external(env, argv[0], MAGIC_MEM_DB, &ptr, "cwist: not a MemoryDb handle")) {
        return NULL;
    }
    mem_db_release((js_mem_db *)ptr);
    return NULL;
}

static napi_value db_mem_exec(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_mem_db *h = require_mem_db(env, argv[0]);
    char *sql = h ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    cwist_error_t err = cwist_db_exec(h->db, sql);
    free(sql);
    if (!cwist_error_is_ok(&err)) return throw_cwist_err(env, err, "cwist_db_exec failed");
    (void)take_error(err);
    return NULL;
}

static napi_value db_serialize(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_mem_db *h = require_mem_db(env, argv[0]);
    if (!h) return NULL;
    void *raw = NULL;
    size_t len = 0;
    cwist_error_t err = cwist_db_serialize(h->db, &raw, &len);
    if (!cwist_error_is_ok(&err) || !raw) {
        if (raw) cwist_free(raw);
        return throw_cwist_err(env, err, "cwist_db_serialize failed");
    }
    (void)take_error(err);
    napi_status st = napi_create_buffer_copy(env, len, raw, NULL, &out);
    cwist_free(raw);
    if (st != napi_ok) return throw_error(env, "cwist: cannot allocate serialized DB Buffer");
    return out;
}

/* dbInsertHealed(memDb, table, jsonStr, schemaSpecOrNull, threshold) */
static napi_value db_insert_healed(napi_env env, napi_callback_info info) {
    napi_value argv[5];
    double threshold = 0.0;
    if (!get_args(env, info, 5, argv)) return NULL;
    js_mem_db *h = require_mem_db(env, argv[0]);
    if (!h) return NULL;
    NAPI_OK(env, napi_get_value_double(env, argv[4], &threshold));
    char *table = get_text(env, argv[1]);
    char *json_str = table ? get_text(env, argv[2]) : NULL;
    if (!json_str) {
        free(table);
        return NULL;
    }
    temp_schema ts;
    if (!read_temp_schema(env, argv[3], &ts)) {
        free(json_str);
        free(table);
        return NULL;
    }
    cwist_heal_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.threshold = threshold;
    cfg.schema = ts.present ? &ts.schema : NULL;
    cwist_error_t err = cwist_db_insert_healed(
        h->db, table, json_str, ts.present ? &ts.schema : NULL, &cfg);
    temp_schema_free(&ts);
    free(json_str);
    free(table);
    if (!cwist_error_is_ok(&err)) return throw_cwist_err(env, err, "cwist_db_insert_healed failed");
    (void)take_error(err);
    return NULL;
}

/* dbQueryStrict(memDb, sql, schemaSpecOrNull) -> JSON string */
static napi_value db_query_strict(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_mem_db *h = require_mem_db(env, argv[0]);
    char *sql = h ? get_text(env, argv[1]) : NULL;
    if (!sql) return NULL;
    temp_schema ts;
    if (!read_temp_schema(env, argv[2], &ts)) {
        free(sql);
        return NULL;
    }
    cJSON *rows = NULL;
    cwist_error_t err =
        cwist_db_query_strict(h->db, sql, &rows, ts.present ? &ts.schema : NULL);
    temp_schema_free(&ts);
    free(sql);
    if (!cwist_error_is_ok(&err)) {
        cJSON_Delete(rows);
        return throw_cwist_err(env, err, "cwist_db_query_strict failed");
    }
    (void)take_error(err);
    return rows_to_json_value(env, rows);
}

static napi_value db_crypt_open_legacy(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_db_crypt_ctx_t ctx;
    const uint8_t *blob = NULL;
    size_t blob_len = 0;
    if (!read_crypt_key(env, argv[0], &ctx) || !read_buf(env, argv[1], &blob, &blob_len)) {
        return NULL;
    }
    size_t out_len = 0;
    unsigned char *plain = cwist_db_crypt_open_legacy(&ctx, blob, blob_len, &out_len);
    if (!plain) return throw_error(env, "cwist_db_crypt_open_legacy failed");
    napi_status st = napi_create_buffer_copy(env, out_len, plain, NULL, &out);
    free(plain);
    if (st != napi_ok) return throw_error(env, "cwist: cannot allocate plaintext Buffer");
    return out;
}

static napi_value db_transfer_sqlite_to_socket(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *path = get_text(env, argv[0]);
    if (!path) return NULL;
    errno = 0;
    int fd = cwist_db_transfer_sqlite_to_socket(path);
    int saved = errno;
    free(path);
    if (fd < 0) {
        char msg[128];
        snprintf(msg, sizeof(msg), "cwist_db_transfer_sqlite_to_socket failed (errno %d)", saved);
        return throw_error(env, msg);
    }
    NAPI_OK(env, napi_create_int32(env, fd, &out));
    return out;
}

static napi_value db_sync_serve(napi_env env, napi_callback_info info) {
    napi_value argv[3], out = NULL;
    int32_t port = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_mem_db *h = require_mem_db(env, argv[0]);
    if (!h) return NULL;
    cwist_db_crypt_ctx_t ctx;
    if (!read_crypt_key(env, argv[1], &ctx)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[2], &port));
    if (port < 1 || port > 65535) {
        napi_throw_range_error(env, NULL, "port must be between 1 and 65535");
        return NULL;
    }
    int rc = cwist_db_sync_serve(h->db->conn, &ctx, (int)port);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

static napi_value db_sync_pull(napi_env env, napi_callback_info info) {
    napi_value argv[3], out = NULL;
    int32_t port = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &port));
    if (port < 1 || port > 65535) {
        napi_throw_range_error(env, NULL, "port must be between 1 and 65535");
        return NULL;
    }
    cwist_db_crypt_ctx_t ctx;
    if (!read_crypt_key(env, argv[2], &ctx)) return NULL;
    char *host = get_text(env, argv[0]);
    if (!host) return NULL;
    unsigned char *bytes = NULL;
    size_t len = 0;
    int rc = cwist_db_sync_pull(host, (int)port, &ctx, &bytes, &len);
    free(host);
    if (rc != CWIST_DB_SYNC_OK || !bytes) {
        free(bytes);
        char msg[96];
        snprintf(msg, sizeof(msg), "cwist_db_sync_pull failed (code %d)", rc);
        return throw_error(env, msg);
    }
    napi_status st = napi_create_buffer_copy(env, len, bytes, NULL, &out);
    free(bytes);
    if (st != napi_ok) return throw_error(env, "cwist: cannot allocate synced DB Buffer");
    return out;
}

/* --- RDBMS probe helpers -------------------------------------------------- */

static napi_value rdbms_provider_name(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    int32_t provider = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &provider));
    const char *name = cwist_rdbms_provider_name((cwist_rdbms_provider_t)provider);
    NAPI_OK(env, napi_create_string_utf8(env, name ? name : "", NAPI_AUTO_LENGTH, &out));
    return out;
}

static napi_value rdbms_probe_port(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    int32_t port = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &port));
    if (port < 1 || port > 65535) {
        napi_throw_range_error(env, NULL, "port must be between 1 and 65535");
        return NULL;
    }
    cwist_rdbms_provider_t p = cwist_rdbms_probe_port((int)port);
    NAPI_OK(env, napi_create_int32(env, (int32_t)p, &out));
    return out;
}

/* --- Module registration -------------------------------------------------- */

bool register_http3(napi_env env, napi_value exports) {
    const napi_property_descriptor functions[] = {
        {"http3ClientCreate", NULL, h3_client_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"http3ClientDestroy", NULL, h3_client_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"http3ClientSetServer", NULL, h3_client_set_server, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"http3ClientSetCaBundle", NULL, h3_client_set_ca_bundle, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"http3ClientSetInsecure", NULL, h3_client_set_insecure, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"http3ClientSetTimeoutMs", NULL, h3_client_set_timeout_ms, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"http3ClientEnable0Rtt", NULL, h3_client_enable_0rtt, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"http3ClientEnableDatagrams", NULL, h3_client_enable_datagrams, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"http3ClientEnableDatagramsChecked", NULL, h3_client_enable_datagrams_checked, NULL,
         NULL, NULL, napi_enumerable, NULL},
        {"http3ClientEnableDatagramChannel", NULL, h3_client_enable_datagram_channel, NULL, NULL,
         NULL, napi_enumerable, NULL},
        {"http3ClientEnableDatagramChannelChecked", NULL,
         h3_client_enable_datagram_channel_checked, NULL, NULL, NULL, napi_enumerable, NULL},
        {"http3ClientSetMaxRetries", NULL, h3_client_set_max_retries, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"http3ClientSetRetryDelayMs", NULL, h3_client_set_retry_delay_ms, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"http3ClientSetConnTimeoutMs", NULL, h3_client_set_conn_timeout_ms, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"http3ClientRequest", NULL, h3_client_request, NULL, NULL, NULL, napi_enumerable, NULL},
        {"http3ClientSendDatagram", NULL, h3_client_send_datagram, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"http3ClientRecvDatagram", NULL, h3_client_recv_datagram, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"http3ClientGetDatagramStats", NULL, h3_client_get_datagram_stats, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"http3ClientWebTransportConnect", NULL, h3_client_wt_connect, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"webTransportClientPoll", NULL, wt_client_poll, NULL, NULL, NULL, napi_enumerable, NULL},
        {"webTransportClientIsOpen", NULL, wt_client_is_open, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"webTransportClientOpenBidi", NULL, wt_client_open_bidi, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"webTransportClientOpenUni", NULL, wt_client_open_uni, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"webTransportClientStreamRead", NULL, wt_client_stream_read, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"webTransportClientStreamWrite", NULL, wt_client_stream_write, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"webTransportClientStreamFlush", NULL, wt_client_stream_flush, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"webTransportClientStreamClose", NULL, wt_client_stream_close, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"webTransportClientSendDatagram", NULL, wt_client_send_datagram, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"webTransportClientClose", NULL, wt_client_close, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"pgPoolCreate", NULL, pg_pool_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgPoolDestroy", NULL, pg_pool_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgPoolAcquire", NULL, pg_pool_acquire, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgPoolRelease", NULL, pg_pool_release, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgPoolExec", NULL, pg_pool_exec, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgPoolExecParams", NULL, pg_pool_exec_params, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgPoolConnExec", NULL, pg_pool_conn_exec, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pgPoolConnExecParams", NULL, pg_pool_conn_exec_params, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"mysqlPoolCreate", NULL, mysql_pool_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mysqlPoolDestroy", NULL, mysql_pool_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mysqlPoolAcquire", NULL, mysql_pool_acquire, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mysqlPoolRelease", NULL, mysql_pool_release, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mysqlPoolExec", NULL, mysql_pool_exec, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mysqlPoolExecParams", NULL, mysql_pool_exec_params, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"mysqlPoolConnExec", NULL, mysql_pool_conn_exec, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mysqlPoolConnExecParams", NULL, mysql_pool_conn_exec_params, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"redisClientOpen", NULL, redis_client_open, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisClientClose", NULL, redis_client_close, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisExpire", NULL, redis_expire_cmd, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisPublish", NULL, redis_publish_cmd, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisPubPoolCreate", NULL, redis_pub_pool_create, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"redisPubPoolDestroy", NULL, redis_pub_pool_destroy, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"redisPoolPublish", NULL, redis_pool_publish_cmd, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"redisSubscribe", NULL, redis_subscribe_cmd, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisPsubscribe", NULL, redis_psubscribe_cmd, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisSubStop", NULL, redis_sub_stop, NULL, NULL, NULL, napi_enumerable, NULL},
        {"natsSubConnect", NULL, nats_sub_connect, NULL, NULL, NULL, napi_enumerable, NULL},
        {"natsSubSubscribe", NULL, nats_sub_subscribe, NULL, NULL, NULL, napi_enumerable, NULL},
        {"natsSubUnsubscribe", NULL, nats_sub_unsubscribe, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"natsSubPublishString", NULL, nats_sub_publish_string, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"natsSubDispatch", NULL, nats_sub_dispatch, NULL, NULL, NULL, napi_enumerable, NULL},
        {"natsSubClose", NULL, nats_sub_close, NULL, NULL, NULL, napi_enumerable, NULL},
        {"multipartStreamCreate", NULL, mp_stream_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"multipartStreamFeed", NULL, mp_stream_feed, NULL, NULL, NULL, napi_enumerable, NULL},
        {"multipartStreamFinish", NULL, mp_stream_finish, NULL, NULL, NULL, napi_enumerable, NULL},
        {"multipartStreamDestroy", NULL, mp_stream_destroy, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"dbOpenMemory", NULL, db_open_memory, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbCloseMemory", NULL, db_close_memory, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbMemExec", NULL, db_mem_exec, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbSerialize", NULL, db_serialize, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbInsertHealed", NULL, db_insert_healed, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbQueryStrict", NULL, db_query_strict, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbCryptOpenLegacy", NULL, db_crypt_open_legacy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbTransferSqliteToSocket", NULL, db_transfer_sqlite_to_socket, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"dbSyncServe", NULL, db_sync_serve, NULL, NULL, NULL, napi_enumerable, NULL},
        {"dbSyncPull", NULL, db_sync_pull, NULL, NULL, NULL, napi_enumerable, NULL},
        {"rdbmsProviderName", NULL, rdbms_provider_name, NULL, NULL, NULL, napi_enumerable, NULL},
        {"rdbmsProbePort", NULL, rdbms_probe_port, NULL, NULL, NULL, napi_enumerable, NULL},
    };
    return define_functions(env, exports, functions, sizeof(functions) / sizeof(functions[0]));
}
