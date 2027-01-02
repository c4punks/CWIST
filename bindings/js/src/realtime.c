/**
 * @file realtime.c
 * @brief WebSocket, SSE response, GraphQL subscriptions/HTTP, gRPC, Protobuf
 *        wire format, WebRTC DataChannel, and livemsg runtime bindings.
 */
#include "util.h"

static const napi_type_tag TAG_WS = {0xf4f6529214a4cb05ULL, 0xf6a952a6ff928f0dULL};
static const napi_type_tag TAG_SSE_RESPONSE = {0xd944ad3be9831e7aULL, 0x4927bd02d5d592b4ULL};
static const napi_type_tag TAG_GQL_EVENT_SOURCE = {0xea4e3e29d880fdb5ULL, 0xb3d243c054bbe869ULL};
static const napi_type_tag TAG_GQL_WS = {0x4764a830a0de199fULL, 0xd8907e6184043ec3ULL};
static const napi_type_tag TAG_GRPC_DECODER = {0x694a8291bbe19bdcULL, 0xb688f0e141ead1b3ULL};
static const napi_type_tag TAG_GRPC_CLIENT = {0x58020ed8571f7db5ULL, 0x30600f9a43f5ecc8ULL};
static const napi_type_tag TAG_GRPC_CALL = {0xa27d09ffb9db4df0ULL, 0x35cb23fd3db7088bULL};
static const napi_type_tag TAG_GRPC_CHANNEL = {0x72e0e3baab8f8737ULL, 0x3f1e2d52858a5f56ULL};
static const napi_type_tag TAG_GRPC_CHANNEL_CALL = {0x78ce2495345e46feULL, 0x8957fd24bbff52ceULL};
static const napi_type_tag TAG_PB_WRITER = {0xc96787d4b0875545ULL, 0xb18ec1908d38f66bULL};
static const napi_type_tag TAG_PB_READER = {0x18a38d204ed9349cULL, 0x4a710e78766845a8ULL};
static const napi_type_tag TAG_WEBRTC_CONN = {0xcfba2a964ab62a9bULL, 0x82aeeaed1b76a709ULL};
static const napi_type_tag TAG_WEBRTC_CTX = {0xacd8311cb7de7012ULL, 0x5ad49d2f6a14aabaULL};
static const napi_type_tag TAG_LIVEMSG = {0x170da86abdd30bf4ULL, 0x22cbfd4a5e7bad68ULL};

#include <limits.h>
#include <stdint.h>

/* --- Shared helpers ------------------------------------------------------- */

static bool read_bytes_or_string(napi_env env, napi_value value, unsigned char **owned,
                                 const void **out_ptr, size_t *out_len) {
    *owned = NULL;
    *out_ptr = "";
    *out_len = 0;
    bool is_buf = false;
    if (napi_is_buffer(env, value, &is_buf) == napi_ok && is_buf) {
        void *ptr = NULL;
        size_t len = 0;
        if (napi_get_buffer_info(env, value, &ptr, &len) != napi_ok) {
            throw_error(env, "cwist: cannot read Buffer argument");
            return false;
        }
        *out_ptr = ptr ? ptr : "";
        *out_len = len;
        return true;
    }
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, value, &type) != napi_ok || type != napi_string) {
        napi_throw_type_error(env, NULL, "expected a string or Buffer");
        return false;
    }
    size_t len = 0;
    if (napi_get_value_string_utf8(env, value, NULL, 0, &len) != napi_ok) {
        throw_error(env, "cwist: cannot read string argument");
        return false;
    }
    unsigned char *buf = malloc(len + 1);
    if (!buf) {
        throw_error(env, "cwist: out of memory");
        return false;
    }
    if (napi_get_value_string_utf8(env, value, (char *)buf, len + 1, &len) != napi_ok) {
        free(buf);
        throw_error(env, "cwist: cannot read string argument");
        return false;
    }
    *owned = buf;
    *out_ptr = buf;
    *out_len = len;
    return true;
}

static bool is_null_or_undef(napi_env env, napi_value value) {
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, value, &type) != napi_ok) return false;
    return type == napi_null || type == napi_undefined;
}

/* Optional UTF-8 string without NUL; NULL when JS passed null/undefined. */
static bool get_optional_text(napi_env env, napi_value value, char **out) {
    *out = NULL;
    if (is_null_or_undef(env, value)) return true;
    char *s = get_text(env, value);
    if (!s) return false;
    *out = s;
    return true;
}

static bool read_origin_list(napi_env env, napi_value value, const char *const **out_list,
                             char ***out_owned, size_t *out_count) {
    static const char *const empty_sentinel = "";
    *out_list = NULL;
    *out_owned = NULL;
    *out_count = 0;
    if (is_null_or_undef(env, value)) return true;
    bool is_array = false;
    if (napi_is_array(env, value, &is_array) != napi_ok || !is_array) {
        napi_throw_type_error(env, NULL, "allowedOrigins must be an array of strings or null");
        return false;
    }
    uint32_t len = 0;
    if (napi_get_array_length(env, value, &len) != napi_ok) {
        throw_error(env, "cwist: cannot read allowedOrigins length");
        return false;
    }
    if (len == 0) {
        /* Non-NULL empty list tells cwist to reject every upgrade request. */
        *out_list = &empty_sentinel;
        *out_count = 0;
        return true;
    }
    char **list = calloc(len, sizeof(list[0]));
    if (!list) {
        throw_error(env, "cwist: out of memory");
        return false;
    }
    for (uint32_t i = 0; i < len; i++) {
        napi_value item;
        if (napi_get_element(env, value, i, &item) != napi_ok) {
            for (uint32_t j = 0; j < i; j++) free(list[j]);
            free(list);
            throw_error(env, "cwist: cannot read allowedOrigins element");
            return false;
        }
        char *s = get_text(env, item);
        if (!s) {
            for (uint32_t j = 0; j < i; j++) free(list[j]);
            free(list);
            return false;
        }
        list[i] = s;
    }
    *out_list = (const char *const *)list;
    *out_owned = list;
    *out_count = len;
    return true;
}

static void free_origin_list(char **owned, size_t count) {
    if (!owned) return;
    for (size_t i = 0; i < count; i++) free(owned[i]);
    free(owned);
}

static int pack_header_entry(void *ctx, const char *name, size_t name_len, const char *value,
                             size_t value_len) {
    struct {
        napi_env env;
        napi_value obj;
        bool ok;
    } *p = ctx;
    if (!p->ok) return 1;
    napi_value k, v;
    if (napi_create_string_utf8(p->env, name ? name : "", name_len, &k) != napi_ok ||
        napi_create_string_utf8(p->env, value ? value : "", value_len, &v) != napi_ok ||
        napi_set_property(p->env, p->obj, k, v) != napi_ok) {
        p->ok = false;
        return 1;
    }
    return 0;
}

static napi_value http_request_to_js(napi_env env, const cwist_http_request *req) {
    napi_value out;
    if (!req) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_value v_method, v_path, v_query, v_version, v_headers;
    size_t len = 0;
    const char *method = cwist_http_method_to_string(cwist_http_request_method(req));
    const char *path = cwist_http_request_path(req, &len);
    NAPI_OK(env, napi_create_object(env, &out));
    NAPI_OK(env, napi_create_string_utf8(env, method ? method : "", NAPI_AUTO_LENGTH, &v_method));
    NAPI_OK(env, napi_create_string_utf8(env, path ? path : "", path ? len : 0, &v_path));
    len = 0;
    const char *query = cwist_http_request_query(req, &len);
    NAPI_OK(env, napi_create_string_utf8(env, query ? query : "", query ? len : 0, &v_query));
    len = 0;
    const char *version = cwist_http_request_version(req, &len);
    NAPI_OK(env,
            napi_create_string_utf8(env, version ? version : "", version ? len : 0, &v_version));
    NAPI_OK(env, napi_create_object(env, &v_headers));
    struct {
        napi_env env;
        napi_value obj;
        bool ok;
    } packer = {env, v_headers, true};
    cwist_http_request_foreach_header(req, pack_header_entry, &packer);
    if (!packer.ok) return throw_error(env, "cwist: cannot pack request headers");
    NAPI_OK(env, napi_set_named_property(env, out, "method", v_method));
    NAPI_OK(env, napi_set_named_property(env, out, "path", v_path));
    NAPI_OK(env, napi_set_named_property(env, out, "query", v_query));
    NAPI_OK(env, napi_set_named_property(env, out, "version", v_version));
    NAPI_OK(env, napi_set_named_property(env, out, "headers", v_headers));
    return out;
}

static napi_value http_response_headers_to_js(napi_env env, const cwist_http_response *res) {
    napi_value headers;
    NAPI_OK(env, napi_create_object(env, &headers));
    for (const cwist_http_header_node *node = res ? res->headers : NULL; node; node = node->next) {
        if (!node->key || !node->key->data) continue;
        const char *val = (node->value && node->value->data) ? node->value->data : "";
        size_t vlen = node->value ? node->value->size : 0;
        napi_value v;
        NAPI_OK(env, napi_create_string_utf8(env, val, vlen, &v));
        NAPI_OK(env, napi_set_named_property(env, headers, node->key->data, v));
    }
    return headers;
}

static napi_value http_response_to_js(napi_env env, cwist_http_response *res, bool has_ok, bool ok) {
    napi_value out, v_status, v_headers, v_body, v_raw;
    NAPI_OK(env, napi_create_object(env, &out));
    if (has_ok) {
        napi_value v_ok;
        NAPI_OK(env, napi_get_boolean(env, ok, &v_ok));
        NAPI_OK(env, napi_set_named_property(env, out, "ok", v_ok));
    }
    NAPI_OK(env, napi_create_int32(env, (int32_t)cwist_http_response_status(res), &v_status));
    v_headers = http_response_headers_to_js(env, res);
    if (!v_headers) return NULL;
    size_t body_len = 0;
    const void *body = cwist_http_response_body(res, &body_len);
    NAPI_OK(env, napi_create_buffer_copy(env, body_len, body ? body : "", NULL, &v_body));
    char *raw = NULL;
    size_t raw_len = 0;
    if (cwist_http_response_serialize(res, &raw, &raw_len) == 0 && raw) {
        napi_status st = napi_create_string_utf8(env, raw, raw_len, &v_raw);
        cwist_free(raw);
        if (st != napi_ok) return throw_error(env, "cwist: cannot create serialized response");
    } else {
        cwist_free(raw);
        NAPI_OK(env, napi_get_null(env, &v_raw));
    }
    NAPI_OK(env, napi_set_named_property(env, out, "status", v_status));
    NAPI_OK(env, napi_set_named_property(env, out, "headers", v_headers));
    NAPI_OK(env, napi_set_named_property(env, out, "body", v_body));
    NAPI_OK(env, napi_set_named_property(env, out, "rawResponse", v_raw));
    return out;
}

static cwist_http_request *parse_raw_request_arg(napi_env env, napi_value value) {
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, value, &owned, &ptr, &len)) return NULL;
    cwist_http_request *req = cwist_http_parse_request_len((const char *)ptr, len);
    free(owned);
    if (!req) throw_error(env, "cwist: invalid HTTP request");
    return req;
}

static bool get_named_bool(napi_env env, napi_value obj, const char *name, bool def, bool *out) {
    *out = def;
    bool has = false;
    if (napi_has_named_property(env, obj, name, &has) != napi_ok) return false;
    if (!has) return true;
    napi_value val;
    if (napi_get_named_property(env, obj, name, &val) != napi_ok) return false;
    if (is_null_or_undef(env, val)) return true;
    return napi_get_value_bool(env, val, out) == napi_ok;
}

static bool get_named_int32(napi_env env, napi_value obj, const char *name, int32_t def,
                            int32_t *out) {
    *out = def;
    bool has = false;
    if (napi_has_named_property(env, obj, name, &has) != napi_ok) return false;
    if (!has) return true;
    napi_value val;
    if (napi_get_named_property(env, obj, name, &val) != napi_ok) return false;
    if (is_null_or_undef(env, val)) return true;
    return napi_get_value_int32(env, val, out) == napi_ok;
}

static bool get_named_uint64(napi_env env, napi_value obj, const char *name, uint64_t def,
                             uint64_t *out) {
    *out = def;
    bool has = false;
    if (napi_has_named_property(env, obj, name, &has) != napi_ok) return false;
    if (!has) return true;
    napi_value val;
    if (napi_get_named_property(env, obj, name, &val) != napi_ok) return false;
    if (is_null_or_undef(env, val)) return true;
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, val, &type) != napi_ok) return false;
    if (type == napi_bigint) {
        bool lossless = false;
        if (napi_get_value_bigint_uint64(env, val, out, &lossless) != napi_ok || !lossless) {
            napi_throw_range_error(env, NULL, "value does not fit in uint64");
            return false;
        }
        return true;
    }
    int64_t num = 0;
    if (napi_get_value_int64(env, val, &num) != napi_ok || num < 0) {
        napi_throw_range_error(env, NULL, "expected a non-negative integer");
        return false;
    }
    *out = (uint64_t)num;
    return true;
}

static bool get_named_double(napi_env env, napi_value obj, const char *name, double def,
                             double *out) {
    *out = def;
    bool has = false;
    if (napi_has_named_property(env, obj, name, &has) != napi_ok) return false;
    if (!has) return true;
    napi_value val;
    if (napi_get_named_property(env, obj, name, &val) != napi_ok) return false;
    if (is_null_or_undef(env, val)) return true;
    return napi_get_value_double(env, val, out) == napi_ok;
}

static bool get_named_optional_text(napi_env env, napi_value obj, const char *name, char **out) {
    *out = NULL;
    bool has = false;
    if (napi_has_named_property(env, obj, name, &has) != napi_ok) return false;
    if (!has) return true;
    napi_value val;
    if (napi_get_named_property(env, obj, name, &val) != napi_ok) return false;
    return get_optional_text(env, val, out);
}

static bool read_uint64_arg(napi_env env, napi_value value, uint64_t *out) {
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, value, &type) != napi_ok) {
        throw_error(env, "cwist: cannot inspect integer argument");
        return false;
    }
    if (type == napi_bigint) {
        bool lossless = false;
        if (napi_get_value_bigint_uint64(env, value, out, &lossless) != napi_ok || !lossless) {
            napi_throw_range_error(env, NULL, "value does not fit in uint64");
            return false;
        }
        return true;
    }
    int64_t num = 0;
    if (napi_get_value_int64(env, value, &num) != napi_ok || num < 0) {
        napi_throw_range_error(env, NULL, "expected a non-negative integer or BigInt");
        return false;
    }
    *out = (uint64_t)num;
    return true;
}

static bool read_int64_arg(napi_env env, napi_value value, int64_t *out) {
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, value, &type) != napi_ok) {
        throw_error(env, "cwist: cannot inspect integer argument");
        return false;
    }
    if (type == napi_bigint) {
        bool lossless = false;
        if (napi_get_value_bigint_int64(env, value, out, &lossless) != napi_ok || !lossless) {
            napi_throw_range_error(env, NULL, "value does not fit in int64");
            return false;
        }
        return true;
    }
    if (napi_get_value_int64(env, value, out) != napi_ok) {
        napi_throw_type_error(env, NULL, "expected an integer or BigInt");
        return false;
    }
    return true;
}

/* --- WebSocket ------------------------------------------------------------ */

typedef struct js_ws {
    cwist_websocket *ws;
    bool destroyed;
} js_ws;

static void ws_release(js_ws *w) {
    if (!w || w->destroyed) return;
    w->destroyed = true;
    if (w->ws) {
        cwist_websocket_destroy(w->ws);
        w->ws = NULL;
    }
}

static void ws_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_ws *w = (js_ws *)data;
    ws_release(w);
    free(w);
}

static js_ws *require_ws(napi_env env, napi_value value) {
    js_ws *w = get_handle(env, value, &TAG_WS);
    if (!w) return NULL;
    if (w->destroyed || !w->ws) {
        throw_error(env, "cwist: WebSocket handle is destroyed");
        return NULL;
    }
    return w;
}

static napi_value ws_upgrade_response_common(napi_env env, napi_callback_info info, bool is_graphql) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    const char *const *origins = NULL;
    char **owned_origins = NULL;
    size_t origin_count = 0;
    bool use_ex = !is_null_or_undef(env, argv[1]);
    if (use_ex && !read_origin_list(env, argv[1], &origins, &owned_origins, &origin_count)) {
        return NULL;
    }
    cwist_http_request *req = parse_raw_request_arg(env, argv[0]);
    if (!req) {
        free_origin_list(owned_origins, origin_count);
        return NULL;
    }
    cwist_http_response *res = cwist_http_response_create();
    if (!res) {
        cwist_http_request_destroy(req);
        free_origin_list(owned_origins, origin_count);
        return throw_error(env, "cwist_http_response_create failed");
    }
    bool ok;
    if (is_graphql) {
        ok = use_ex ? cwist_graphql_ws_upgrade_response_ex(req, res, origins, origin_count)
                    : cwist_graphql_ws_upgrade_response(req, res);
    } else {
        ok = use_ex ? cwist_websocket_upgrade_response_ex(req, res, origins, origin_count)
                    : cwist_websocket_upgrade_response(req, res);
    }
    free_origin_list(owned_origins, origin_count);
    napi_value out = http_response_to_js(env, res, true, ok);
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    return out;
}

/* websocketUpgradeResponse(rawRequest, allowedOriginsOrNull) */
static napi_value websocket_upgrade_response(napi_env env, napi_callback_info info) {
    return ws_upgrade_response_common(env, info, false);
}

/* websocketUpgrade(rawRequest, clientFd, allowedOriginsOrNull) -> handle */
static napi_value websocket_upgrade(napi_env env, napi_callback_info info) {
    napi_value argv[3], handle;
    int32_t fd = -1;
    if (!get_args(env, info, 3, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &fd));
    if (fd < 0) return throw_error(env, "cwist: clientFd must be non-negative");
    const char *const *origins = NULL;
    char **owned_origins = NULL;
    size_t origin_count = 0;
    bool use_ex = !is_null_or_undef(env, argv[2]);
    if (use_ex && !read_origin_list(env, argv[2], &origins, &owned_origins, &origin_count)) {
        return NULL;
    }
    cwist_http_request *req = parse_raw_request_arg(env, argv[0]);
    if (!req) {
        free_origin_list(owned_origins, origin_count);
        return NULL;
    }
    cwist_websocket *raw = use_ex ? cwist_websocket_upgrade_ex(req, fd, origins, origin_count)
                                  : cwist_websocket_upgrade(req, fd);
    free_origin_list(owned_origins, origin_count);
    cwist_http_request_destroy(req);
    if (!raw) return throw_error(env, "cwist_websocket_upgrade failed");
    js_ws *w = calloc(1, sizeof(*w));
    if (!w) {
        cwist_websocket_destroy(raw);
        return throw_error(env, "cwist: out of memory");
    }
    w->ws = raw;
    if (make_handle(env, w, ws_finalize, &TAG_WS, &handle) != napi_ok) {
        cwist_websocket_destroy(raw);
        free(w);
        return throw_error(env, "cwist: cannot create WebSocket handle");
    }
    return handle;
}

/* websocketRequest(ws) -> object | null */
static napi_value websocket_request(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_ws *w = require_ws(env, argv[0]);
    if (!w) return NULL;
    return http_request_to_js(env, cwist_websocket_request(w->ws));
}

/* websocketSend(ws, opcode, data) -> number */
static napi_value websocket_send(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    int32_t opcode = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_ws *w = require_ws(env, argv[0]);
    if (!w) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &opcode));
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[2], &owned, &ptr, &len)) return NULL;
    int rc = cwist_websocket_send(w->ws, (cwist_ws_opcode_t)opcode, (const uint8_t *)ptr, len);
    free(owned);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

/* websocketSendFragments(ws, opcode, fragments) -> number */
static napi_value websocket_send_fragments(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    int32_t opcode = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_ws *w = require_ws(env, argv[0]);
    if (!w) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &opcode));
    bool is_array = false;
    if (napi_is_array(env, argv[2], &is_array) != napi_ok || !is_array) {
        napi_throw_type_error(env, NULL, "fragments must be an array");
        return NULL;
    }
    uint32_t count = 0;
    NAPI_OK(env, napi_get_array_length(env, argv[2], &count));
    cwist_ws_fragment *frags = count ? calloc(count, sizeof(frags[0])) : NULL;
    unsigned char **owned = count ? calloc(count, sizeof(owned[0])) : NULL;
    if (count && (!frags || !owned)) {
        free(frags);
        free(owned);
        return throw_error(env, "cwist: out of memory");
    }
    for (uint32_t i = 0; i < count; i++) {
        napi_value item;
        const void *ptr = NULL;
        size_t len = 0;
        if (napi_get_element(env, argv[2], i, &item) != napi_ok ||
            !read_bytes_or_string(env, item, &owned[i], &ptr, &len)) {
            for (uint32_t j = 0; j < i; j++) free(owned[j]);
            free(owned);
            free(frags);
            return NULL;
        }
        frags[i].data = len ? (const uint8_t *)ptr : NULL;
        frags[i].len = len;
    }
    int rc = cwist_websocket_send_fragments(w->ws, (cwist_ws_opcode_t)opcode, frags, count);
    for (uint32_t i = 0; i < count; i++) free(owned[i]);
    free(owned);
    free(frags);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

/* websocketSendSequenced(ws, data, chunkPayloadSize) -> number */
static napi_value websocket_send_sequenced(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    uint32_t chunk_size = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_ws *w = require_ws(env, argv[0]);
    if (!w) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[2], &chunk_size));
    if (chunk_size == 0 || chunk_size > UINT16_MAX) {
        napi_throw_range_error(env, NULL, "chunkPayloadSize must be between 1 and 65535");
        return NULL;
    }
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[1], &owned, &ptr, &len)) return NULL;
    int rc = cwist_websocket_send_sequenced(w->ws, (const uint8_t *)ptr, len, (uint16_t)chunk_size);
    free(owned);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

/* websocketReceive(ws) -> { fin, opcode, payload } | null */
static napi_value websocket_receive(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_ws *w = require_ws(env, argv[0]);
    if (!w) return NULL;
    cwist_ws_frame *frame = cwist_websocket_receive(w->ws);
    if (!frame) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_value v_fin, v_opcode, v_payload;
    if (napi_create_object(env, &out) != napi_ok ||
        napi_get_boolean(env, frame->fin, &v_fin) != napi_ok ||
        napi_create_int32(env, (int32_t)frame->opcode, &v_opcode) != napi_ok ||
        napi_create_buffer_copy(env, frame->payload_len, frame->payload ? frame->payload : (const uint8_t *)"",
                                NULL, &v_payload) != napi_ok ||
        napi_set_named_property(env, out, "fin", v_fin) != napi_ok ||
        napi_set_named_property(env, out, "opcode", v_opcode) != napi_ok ||
        napi_set_named_property(env, out, "payload", v_payload) != napi_ok) {
        cwist_websocket_frame_destroy(frame);
        return throw_error(env, "cwist: cannot build WebSocket frame object");
    }
    cwist_websocket_frame_destroy(frame);
    return out;
}

/* websocketReceiveSequenced(ws) -> Buffer | null */
static napi_value websocket_receive_sequenced(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_ws *w = require_ws(env, argv[0]);
    if (!w) return NULL;
    size_t len = 0;
    uint8_t *buf = cwist_websocket_receive_sequenced(w->ws, &len);
    if (!buf) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_status st = napi_create_buffer_copy(env, len, buf, NULL, &out);
    cwist_free(buf);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create sequenced payload Buffer");
    return out;
}

/* websocketClose(ws) */
static napi_value websocket_close(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_ws *w = require_ws(env, argv[0]);
    if (!w) return NULL;
    cwist_websocket_close(w->ws);
    return NULL;
}

/* websocketDestroy(ws) */
static napi_value websocket_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_ws *w = get_handle(env, argv[0], &TAG_WS);
    if (!w) return NULL;
    ws_release(w);
    return NULL;
}

/* --- SSE response builder ------------------------------------------------- */

typedef struct js_sse_response {
    cwist_http_response *res;
} js_sse_response;

static void sse_response_release(js_sse_response *s) {
    if (!s || !s->res) return;
    cwist_http_response_destroy(s->res);
    s->res = NULL;
}

static void sse_response_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_sse_response *s = (js_sse_response *)data;
    sse_response_release(s);
    free(s);
}

static js_sse_response *require_sse_response(napi_env env, napi_value value) {
    js_sse_response *s = get_handle(env, value, &TAG_SSE_RESPONSE);
    if (!s) return NULL;
    if (!s->res) {
        throw_error(env, "cwist: SSE response handle is destroyed");
        return NULL;
    }
    return s;
}

/* sseResponseCreate() -> handle */
static napi_value sse_response_create(napi_env env, napi_callback_info info) {
    (void)info;
    cwist_http_response *res = cwist_http_response_create();
    if (!res) return throw_error(env, "cwist_http_response_create failed");
    if (take_error(cwist_sse_response_init(res))) {
        cwist_http_response_destroy(res);
        return throw_error(env, "cwist_sse_response_init failed");
    }
    js_sse_response *s = calloc(1, sizeof(*s));
    if (!s) {
        cwist_http_response_destroy(res);
        return throw_error(env, "cwist: out of memory");
    }
    s->res = res;
    napi_value handle;
    if (make_handle(env, s, sse_response_finalize, &TAG_SSE_RESPONSE, &handle) != napi_ok) {
        sse_response_release(s);
        free(s);
        return throw_error(env, "cwist: cannot create SSE response handle");
    }
    return handle;
}

/* sseResponseEvent(handle, eventOrNull, idOrNull, retryMs, dataOrNull) */
static napi_value sse_response_event(napi_env env, napi_callback_info info) {
    napi_value argv[5];
    int32_t retry_ms = -1;
    if (!get_args(env, info, 5, argv)) return NULL;
    js_sse_response *s = require_sse_response(env, argv[0]);
    if (!s) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[3], &retry_ms));
    char *event = NULL;
    char *id = NULL;
    char *data = NULL;
    if (!get_optional_text(env, argv[1], &event) ||
        !get_optional_text(env, argv[2], &id) ||
        !get_optional_text(env, argv[4], &data)) {
        free(event);
        free(id);
        free(data);
        return NULL;
    }
    bool failed = take_error(cwist_sse_response_event(s->res, event, id, (int)retry_ms, data));
    free(event);
    free(id);
    free(data);
    if (failed) return throw_error(env, "cwist_sse_response_event failed");
    return NULL;
}

/* sseResponseComment(handle, comment) */
static napi_value sse_response_comment(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_sse_response *s = require_sse_response(env, argv[0]);
    char *comment = s ? get_text(env, argv[1]) : NULL;
    if (!comment) return NULL;
    bool failed = take_error(cwist_sse_response_comment(s->res, comment));
    free(comment);
    if (failed) return throw_error(env, "cwist_sse_response_comment failed");
    return NULL;
}

/* sseResponseWrite(handle, { event?, id?, retryMs?, data? }) */
static napi_value sse_response_write(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_sse_response *s = require_sse_response(env, argv[0]);
    if (!s) return NULL;
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, argv[1], &type) != napi_ok || type != napi_object) {
        napi_throw_type_error(env, NULL, "event must be an object");
        return NULL;
    }
    char *event = NULL;
    char *id = NULL;
    char *data = NULL;
    int32_t retry_ms = -1;
    if (!get_named_optional_text(env, argv[1], "event", &event) ||
        !get_named_optional_text(env, argv[1], "id", &id) ||
        !get_named_int32(env, argv[1], "retryMs", -1, &retry_ms) ||
        !get_named_optional_text(env, argv[1], "data", &data)) {
        free(event);
        free(id);
        free(data);
        return NULL;
    }
    cwist_sse_event_t ev = {
        .event = event,
        .id = id,
        .retry_ms = (int)retry_ms,
        .data = data,
    };
    bool failed = take_error(cwist_sse_response_write(s->res, &ev));
    free(event);
    free(id);
    free(data);
    if (failed) return throw_error(env, "cwist_sse_response_write failed");
    return NULL;
}

/* sseResponseToObject(handle) -> { status, headers, body, rawResponse } */
static napi_value sse_response_to_object(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_sse_response *s = require_sse_response(env, argv[0]);
    if (!s) return NULL;
    return http_response_to_js(env, s->res, false, false);
}

/* sseResponseDestroy(handle) */
static napi_value sse_response_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_sse_response *s = get_handle(env, argv[0], &TAG_SSE_RESPONSE);
    if (!s) return NULL;
    sse_response_release(s);
    return NULL;
}

/* --- GraphQL subscriptions and HTTP adapter ------------------------------- */

typedef struct js_gql_static_resolver {
    char *json_value;
    struct js_gql_static_resolver *next;
} js_gql_static_resolver;

typedef struct js_gql_topic_resolver {
    char **topics;
    size_t count;
    struct js_gql_topic_resolver *next;
} js_gql_topic_resolver;

typedef struct js_gql_event_source {
    cwist_graphql_event_source_t *src;
} js_gql_event_source;

typedef struct js_gql_ws {
    cwist_graphql_schema_t *schema;
    cwist_graphql_ws_t *gws;
    js_gql_static_resolver *static_resolvers;
    js_gql_topic_resolver *topic_resolvers;
} js_gql_ws;

static cJSON *rt_static_json_resolver(const cJSON *args, const cJSON *variables, void *ctx) {
    (void)args;
    (void)variables;
    js_gql_static_resolver *r = (js_gql_static_resolver *)ctx;
    return (r && r->json_value) ? cJSON_Parse(r->json_value) : cJSON_CreateNull();
}

static cwist_graphql_event_source_t *rt_static_topic_subscribe(const cJSON *args,
                                                               const cJSON *variables, void *ctx) {
    (void)args;
    (void)variables;
    js_gql_topic_resolver *r = (js_gql_topic_resolver *)ctx;
    cwist_graphql_event_source_t *src = cwist_graphql_event_source_create();
    if (!src) return NULL;
    if (r) {
        for (size_t i = 0; i < r->count; i++) {
            if (!cwist_graphql_event_source_add_topic(src, r->topics[i])) {
                cwist_graphql_event_source_destroy(src);
                return NULL;
            }
        }
    }
    return src;
}

static void free_static_resolvers(js_gql_static_resolver *list) {
    while (list) {
        js_gql_static_resolver *next = list->next;
        free(list->json_value);
        free(list);
        list = next;
    }
}

static void free_topic_resolvers(js_gql_topic_resolver *list) {
    while (list) {
        js_gql_topic_resolver *next = list->next;
        for (size_t i = 0; i < list->count; i++) free(list->topics[i]);
        free(list->topics);
        free(list);
        list = next;
    }
}

static bool populate_schema_map(napi_env env, napi_value map_obj, cwist_graphql_schema_t *schema,
                                js_gql_static_resolver **list_head, bool is_mutation) {
    napi_value keys;
    uint32_t count = 0;
    if (napi_get_property_names(env, map_obj, &keys) != napi_ok ||
        napi_get_array_length(env, keys, &count) != napi_ok) {
        throw_error(env, "cwist: cannot read GraphQL resolver map");
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        napi_value k, v;
        if (napi_get_element(env, keys, i, &k) != napi_ok ||
            napi_get_property(env, map_obj, k, &v) != napi_ok) {
            throw_error(env, "cwist: cannot read GraphQL resolver entry");
            return false;
        }
        char *field = get_text(env, k);
        char *json_val = field ? get_text(env, v) : NULL;
        if (!json_val) {
            free(field);
            return false;
        }
        js_gql_static_resolver *r = malloc(sizeof(*r));
        if (!r) {
            free(json_val);
            free(field);
            throw_error(env, "cwist: out of memory");
            return false;
        }
        r->json_value = json_val;
        r->next = NULL;
        bool ok = is_mutation
                      ? cwist_graphql_add_mutation(schema, field, rt_static_json_resolver, r)
                      : cwist_graphql_add_query(schema, field, rt_static_json_resolver, r);
        free(field);
        if (!ok) {
            free(r->json_value);
            free(r);
            throw_error(env, "cwist: cannot register GraphQL resolver");
            return false;
        }
        r->next = *list_head;
        *list_head = r;
    }
    return true;
}

static bool populate_schema_spec(napi_env env, napi_value spec, cwist_graphql_schema_t *schema,
                                 js_gql_static_resolver **list_head) {
    if (is_null_or_undef(env, spec)) return true;
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, spec, &type) != napi_ok || type != napi_object) {
        napi_throw_type_error(env, NULL, "schema spec must be an object");
        return false;
    }
    bool has = false;
    if (napi_has_named_property(env, spec, "query", &has) == napi_ok && has) {
        napi_value qmap;
        if (napi_get_named_property(env, spec, "query", &qmap) != napi_ok) return false;
        if (!is_null_or_undef(env, qmap) &&
            !populate_schema_map(env, qmap, schema, list_head, false)) {
            return false;
        }
    }
    has = false;
    if (napi_has_named_property(env, spec, "mutation", &has) == napi_ok && has) {
        napi_value mmap;
        if (napi_get_named_property(env, spec, "mutation", &mmap) != napi_ok) return false;
        if (!is_null_or_undef(env, mmap) &&
            !populate_schema_map(env, mmap, schema, list_head, true)) {
            return false;
        }
    }
    return true;
}

static void gql_event_source_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_gql_event_source *es = (js_gql_event_source *)data;
    if (es->src) {
        cwist_graphql_event_source_destroy(es->src);
        es->src = NULL;
    }
    free(es);
}

/* graphqlEventSourceCreate() -> handle */
static napi_value graphql_event_source_create(napi_env env, napi_callback_info info) {
    (void)info;
    cwist_graphql_event_source_t *src = cwist_graphql_event_source_create();
    if (!src) return throw_error(env, "cwist_graphql_event_source_create failed");
    js_gql_event_source *es = calloc(1, sizeof(*es));
    if (!es) {
        cwist_graphql_event_source_destroy(src);
        return throw_error(env, "cwist: out of memory");
    }
    es->src = src;
    napi_value handle;
    if (make_handle(env, es, gql_event_source_finalize, &TAG_GQL_EVENT_SOURCE, &handle) != napi_ok) {
        cwist_graphql_event_source_destroy(src);
        free(es);
        return throw_error(env, "cwist: cannot create GraphQL event source handle");
    }
    return handle;
}

/* graphqlEventSourceAddTopic(src, topic) -> boolean */
static napi_value graphql_event_source_add_topic(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_gql_event_source *es = get_handle(env, argv[0], &TAG_GQL_EVENT_SOURCE);
    if (!es) return NULL;
    if (!es->src) return throw_error(env, "cwist: GraphQL event source is destroyed");
    char *topic = get_text(env, argv[1]);
    if (!topic) return NULL;
    bool ok = cwist_graphql_event_source_add_topic(es->src, topic);
    free(topic);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

/* graphqlEventSourceDestroy(src) */
static napi_value graphql_event_source_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_gql_event_source *es = get_handle(env, argv[0], &TAG_GQL_EVENT_SOURCE);
    if (!es) return NULL;
    if (es->src) {
        cwist_graphql_event_source_destroy(es->src);
        es->src = NULL;
    }
    return NULL;
}

/* graphqlParseSubscription(query, variablesJsonOrNull) -> { field, argsJson } | null */
static napi_value graphql_parse_subscription(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    char *query = get_text(env, argv[0]);
    char *vars_json = NULL;
    if (!query || !get_optional_text(env, argv[1], &vars_json)) {
        free(query);
        free(vars_json);
        return NULL;
    }
    cJSON *vars = NULL;
    if (vars_json) {
        vars = cJSON_Parse(vars_json);
        free(vars_json);
        if (!vars) {
            free(query);
            return throw_error(env, "cwist: invalid variables JSON");
        }
    }
    char field[256];
    field[0] = '\0';
    cJSON *args = NULL;
    bool ok = cwist_graphql_parse_subscription(query, vars, field, sizeof(field), &args);
    free(query);
    if (vars) cJSON_Delete(vars);
    if (!ok) {
        if (args) cJSON_Delete(args);
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_value v_field, v_args;
    NAPI_OK(env, napi_create_object(env, &out));
    NAPI_OK(env, napi_create_string_utf8(env, field, NAPI_AUTO_LENGTH, &v_field));
    if (args) {
        char *printed = cJSON_PrintUnformatted(args);
        cJSON_Delete(args);
        if (!printed) return throw_error(env, "cwist: cannot print subscription args JSON");
        napi_status st = napi_create_string_utf8(env, printed, NAPI_AUTO_LENGTH, &v_args);
        cJSON_free(printed);
        if (st != napi_ok) return throw_error(env, "cwist: cannot create args JSON string");
    } else {
        NAPI_OK(env, napi_get_null(env, &v_args));
    }
    NAPI_OK(env, napi_set_named_property(env, out, "field", v_field));
    NAPI_OK(env, napi_set_named_property(env, out, "argsJson", v_args));
    return out;
}

/* graphqlPublish(topic, payloadJsonOrNull) -> number */
static napi_value graphql_publish(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    char *topic = get_text(env, argv[0]);
    char *payload_json = NULL;
    if (!topic || !get_optional_text(env, argv[1], &payload_json)) {
        free(topic);
        free(payload_json);
        return NULL;
    }
    cJSON *payload = NULL;
    if (payload_json) {
        payload = cJSON_Parse(payload_json);
        free(payload_json);
        if (!payload) {
            free(topic);
            return throw_error(env, "cwist: invalid payload JSON");
        }
    }
    size_t queued = cwist_graphql_publish(topic, payload);
    free(topic);
    if (payload) cJSON_Delete(payload);
    NAPI_OK(env, napi_create_double(env, (double)queued, &out));
    return out;
}

/* graphqlServe(rawRequest, specOrNull) -> { status, headers, body, rawResponse } */
static napi_value graphql_serve(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
    if (!schema) return throw_error(env, "cwist_graphql_schema_create failed");
    js_gql_static_resolver *resolvers = NULL;
    if (!populate_schema_spec(env, argv[1], schema, &resolvers)) {
        cwist_graphql_schema_destroy(schema);
        free_static_resolvers(resolvers);
        return NULL;
    }
    cwist_http_request *req = parse_raw_request_arg(env, argv[0]);
    if (!req) {
        cwist_graphql_schema_destroy(schema);
        free_static_resolvers(resolvers);
        return NULL;
    }
    cwist_http_response *res = cwist_http_response_create();
    if (!res) {
        cwist_http_request_destroy(req);
        cwist_graphql_schema_destroy(schema);
        free_static_resolvers(resolvers);
        return throw_error(env, "cwist_http_response_create failed");
    }
    cwist_graphql_serve(schema, req, res);
    napi_value out = http_response_to_js(env, res, false, false);
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    cwist_graphql_schema_destroy(schema);
    free_static_resolvers(resolvers);
    return out;
}

static void gql_ws_release(js_gql_ws *g) {
    if (!g) return;
    if (g->gws) {
        cwist_graphql_ws_destroy(g->gws);
        g->gws = NULL;
    }
    if (g->schema) {
        cwist_graphql_schema_destroy(g->schema);
        g->schema = NULL;
    }
    free_static_resolvers(g->static_resolvers);
    g->static_resolvers = NULL;
    free_topic_resolvers(g->topic_resolvers);
    g->topic_resolvers = NULL;
}

static void gql_ws_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_gql_ws *g = (js_gql_ws *)data;
    gql_ws_release(g);
    free(g);
}

static js_gql_ws *require_gql_ws(napi_env env, napi_value value) {
    js_gql_ws *g = get_handle(env, value, &TAG_GQL_WS);
    if (!g) return NULL;
    if (!g->gws) {
        throw_error(env, "cwist: GraphQL WS endpoint is destroyed");
        return NULL;
    }
    return g;
}

cwist_graphql_ws_t *unwrap_graphql_ws(napi_env env, napi_value value) {
    js_gql_ws *g = require_gql_ws(env, value);
    return g ? g->gws : NULL;
}

/* graphqlWsCreate(specOrNull) -> handle */
static napi_value graphql_ws_create(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_gql_ws *g = calloc(1, sizeof(*g));
    if (!g) return throw_error(env, "cwist: out of memory");
    g->schema = cwist_graphql_schema_create();
    if (!g->schema) {
        free(g);
        return throw_error(env, "cwist_graphql_schema_create failed");
    }
    if (!populate_schema_spec(env, argv[0], g->schema, &g->static_resolvers)) {
        gql_ws_release(g);
        free(g);
        return NULL;
    }
    g->gws = cwist_graphql_ws_create(g->schema);
    if (!g->gws) {
        gql_ws_release(g);
        free(g);
        return throw_error(env, "cwist_graphql_ws_create failed");
    }
    if (make_handle(env, g, gql_ws_finalize, &TAG_GQL_WS, &handle) != napi_ok) {
        gql_ws_release(g);
        free(g);
        return throw_error(env, "cwist: cannot create GraphQL WS handle");
    }
    return handle;
}

/* graphqlWsDestroy(handle) */
static napi_value graphql_ws_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_gql_ws *g = get_handle(env, argv[0], &TAG_GQL_WS);
    if (!g) return NULL;
    gql_ws_release(g);
    return NULL;
}

/* graphqlWsSetMaxOperations(handle, max) */
static napi_value graphql_ws_set_max_operations(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    uint32_t max_ops = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_gql_ws *g = require_gql_ws(env, argv[0]);
    if (!g) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &max_ops));
    cwist_graphql_ws_set_max_operations(g->gws, (size_t)max_ops);
    return NULL;
}

/* graphqlWsAddSubscription(handle, field, topicsArray) -> boolean */
static napi_value graphql_ws_add_subscription(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_gql_ws *g = require_gql_ws(env, argv[0]);
    if (!g) return NULL;
    char *field = get_text(env, argv[1]);
    if (!field) return NULL;
    bool is_array = false;
    if (napi_is_array(env, argv[2], &is_array) != napi_ok || !is_array) {
        free(field);
        napi_throw_type_error(env, NULL, "topics must be an array of strings");
        return NULL;
    }
    uint32_t count = 0;
    if (napi_get_array_length(env, argv[2], &count) != napi_ok) {
        free(field);
        return throw_error(env, "cwist: cannot read topics length");
    }
    js_gql_topic_resolver *r = calloc(1, sizeof(*r));
    if (!r) {
        free(field);
        return throw_error(env, "cwist: out of memory");
    }
    if (count > 0) {
        r->topics = calloc(count, sizeof(r->topics[0]));
        if (!r->topics) {
            free(r);
            free(field);
            return throw_error(env, "cwist: out of memory");
        }
    }
    r->count = count;
    for (uint32_t i = 0; i < count; i++) {
        napi_value item;
        if (napi_get_element(env, argv[2], i, &item) != napi_ok) {
            for (uint32_t j = 0; j < i; j++) free(r->topics[j]);
            free(r->topics);
            free(r);
            free(field);
            return throw_error(env, "cwist: cannot read topic element");
        }
        char *t = get_text(env, item);
        if (!t) {
            for (uint32_t j = 0; j < i; j++) free(r->topics[j]);
            free(r->topics);
            free(r);
            free(field);
            return NULL;
        }
        r->topics[i] = t;
    }
    bool ok = cwist_graphql_ws_add_subscription(g->gws, field, rt_static_topic_subscribe, r);
    free(field);
    if (ok) {
        r->next = g->topic_resolvers;
        g->topic_resolvers = r;
    } else {
        for (size_t i = 0; i < r->count; i++) free(r->topics[i]);
        free(r->topics);
        free(r);
    }
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

/* graphqlWsUpgradeResponse(rawRequest, allowedOriginsOrNull) */
static napi_value graphql_ws_upgrade_response(napi_env env, napi_callback_info info) {
    return ws_upgrade_response_common(env, info, true);
}

/* graphqlWsUpgrade(rawRequest, clientFd, allowedOriginsOrNull) -> boolean */
static napi_value graphql_ws_upgrade(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    int32_t fd = -1;
    if (!get_args(env, info, 3, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &fd));
    if (fd < 0) return throw_error(env, "cwist: clientFd must be non-negative");
    const char *const *origins = NULL;
    char **owned_origins = NULL;
    size_t origin_count = 0;
    bool use_ex = !is_null_or_undef(env, argv[2]);
    if (use_ex && !read_origin_list(env, argv[2], &origins, &owned_origins, &origin_count)) {
        return NULL;
    }
    cwist_http_request *req = parse_raw_request_arg(env, argv[0]);
    if (!req) {
        free_origin_list(owned_origins, origin_count);
        return NULL;
    }
    bool ok = use_ex ? cwist_graphql_ws_upgrade_ex(req, fd, origins, origin_count)
                     : cwist_graphql_ws_upgrade(req, fd);
    free_origin_list(owned_origins, origin_count);
    cwist_http_request_destroy(req);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

/* --- gRPC framing, decoder, metadata, timeout, responses ------------------ */

static napi_value grpc_message_to_js(napi_env env, const cwist_grpc_message *msg) {
    napi_value out, v_comp, v_data;
    NAPI_OK(env, napi_create_object(env, &out));
    NAPI_OK(env, napi_get_boolean(env, msg->compressed != 0, &v_comp));
    NAPI_OK(env,
            napi_create_buffer_copy(env, msg->len, msg->data ? msg->data : (const uint8_t *)"",
                                    NULL, &v_data));
    NAPI_OK(env, napi_set_named_property(env, out, "compressed", v_comp));
    NAPI_OK(env, napi_set_named_property(env, out, "data", v_data));
    return out;
}

/* grpcEncodeMessage(payload, compressed) -> Buffer */
static napi_value grpc_encode_message(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    bool compressed = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &compressed));
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[0], &owned, &ptr, &len)) return NULL;
    uint8_t *frame = NULL;
    size_t frame_len = 0;
    int rc = cwist_grpc_encode_message(ptr, len, compressed ? 1 : 0, &frame, &frame_len);
    free(owned);
    if (rc != 0 || !frame) {
        cwist_free(frame);
        return throw_error(env, "cwist_grpc_encode_message failed");
    }
    napi_status st = napi_create_buffer_copy(env, frame_len, frame, NULL, &out);
    cwist_free(frame);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create gRPC frame Buffer");
    return out;
}

/* grpcDecodeMessage(frame) -> { compressed, data } | null */
static napi_value grpc_decode_message(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[0], &owned, &ptr, &len)) return NULL;
    cwist_grpc_message msg = {0};
    int rc = cwist_grpc_decode_message(ptr, len, &msg);
    if (rc != 0) {
        free(owned);
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    out = grpc_message_to_js(env, &msg);
    free(owned);
    return out;
}

/* grpcDecodeNextMessage(frames, offset) -> { message, offset } | null */
static napi_value grpc_decode_next_message(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    uint64_t off_u64 = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    if (!read_uint64_arg(env, argv[1], &off_u64)) return NULL;
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[0], &owned, &ptr, &len)) return NULL;
    size_t offset = (size_t)off_u64;
    cwist_grpc_message msg = {0};
    int rc = cwist_grpc_decode_next_message(ptr, len, &offset, &msg);
    if (rc != 1) {
        free(owned);
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_value v_msg = grpc_message_to_js(env, &msg);
    free(owned);
    if (!v_msg) return NULL;
    napi_value v_off;
    NAPI_OK(env, napi_create_object(env, &out));
    NAPI_OK(env, napi_create_double(env, (double)offset, &v_off));
    NAPI_OK(env, napi_set_named_property(env, out, "message", v_msg));
    NAPI_OK(env, napi_set_named_property(env, out, "offset", v_off));
    return out;
}

typedef struct js_grpc_decoder {
    cwist_grpc_decoder dec;
    bool destroyed;
} js_grpc_decoder;

static void grpc_decoder_release(js_grpc_decoder *d) {
    if (!d || d->destroyed) return;
    d->destroyed = true;
    cwist_grpc_decoder_destroy(&d->dec);
}

static void grpc_decoder_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_grpc_decoder *d = (js_grpc_decoder *)data;
    grpc_decoder_release(d);
    free(d);
}

static js_grpc_decoder *require_grpc_decoder(napi_env env, napi_value value) {
    js_grpc_decoder *d = get_handle(env, value, &TAG_GRPC_DECODER);
    if (!d) return NULL;
    if (d->destroyed) {
        throw_error(env, "cwist: gRPC decoder is destroyed");
        return NULL;
    }
    return d;
}

typedef struct decoder_collect_ctx {
    napi_env env;
    napi_value array;
    uint32_t index;
    bool ok;
} decoder_collect_ctx;

static int decoder_collect_cb(void *ctx, const cwist_grpc_message *message) {
    decoder_collect_ctx *c = (decoder_collect_ctx *)ctx;
    if (!c->ok) return -1;
    napi_value item = grpc_message_to_js(c->env, message);
    if (!item || napi_set_element(c->env, c->array, c->index++, item) != napi_ok) {
        c->ok = false;
        return -1;
    }
    return 0;
}

/* grpcDecoderCreate(maxMessageSize) -> handle */
static napi_value grpc_decoder_create(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle;
    uint64_t max_size = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    if (!read_uint64_arg(env, argv[0], &max_size)) return NULL;
    js_grpc_decoder *d = calloc(1, sizeof(*d));
    if (!d) return throw_error(env, "cwist: out of memory");
    cwist_grpc_decoder_init(&d->dec, (size_t)max_size);
    if (make_handle(env, d, grpc_decoder_finalize, &TAG_GRPC_DECODER, &handle) != napi_ok) {
        grpc_decoder_release(d);
        free(d);
        return throw_error(env, "cwist: cannot create gRPC decoder handle");
    }
    return handle;
}

/* grpcDecoderFeed(handle, chunk) -> Array<{ compressed, data }> */
static napi_value grpc_decoder_feed(napi_env env, napi_callback_info info) {
    napi_value argv[2], array;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_grpc_decoder *d = require_grpc_decoder(env, argv[0]);
    if (!d) return NULL;
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[1], &owned, &ptr, &len)) return NULL;
    if (napi_create_array(env, &array) != napi_ok) {
        free(owned);
        return throw_error(env, "cwist: cannot create decoder result array");
    }
    decoder_collect_ctx c = {env, array, 0, true};
    int rc = cwist_grpc_decoder_feed(&d->dec, ptr, len, decoder_collect_cb, &c);
    free(owned);
    if (!c.ok) return throw_error(env, "cwist: failed to collect decoded gRPC message");
    if (rc != 0) return throw_error(env, "cwist_grpc_decoder_feed failed");
    return array;
}

/* grpcDecoderDestroy(handle) */
static napi_value grpc_decoder_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_decoder *d = get_handle(env, argv[0], &TAG_GRPC_DECODER);
    if (!d) return NULL;
    grpc_decoder_release(d);
    return NULL;
}

/* grpcParseTimeout(value) -> BigInt | null */
static napi_value grpc_parse_timeout(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *value = get_text(env, argv[0]);
    if (!value) return NULL;
    uint64_t ms = 0;
    int rc = cwist_grpc_parse_timeout(value, &ms);
    free(value);
    if (rc != 0) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    NAPI_OK(env, napi_create_bigint_uint64(env, ms, &out));
    return out;
}

/* grpcMetadataGet(rawRequest, key) -> string | null */
static napi_value grpc_metadata_get(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    char *key = get_text(env, argv[1]);
    if (!key) return NULL;
    cwist_http_request *req = parse_raw_request_arg(env, argv[0]);
    if (!req) {
        free(key);
        return NULL;
    }
    const char *val = cwist_grpc_metadata_get(req, key);
    free(key);
    if (val) {
        napi_status st = napi_create_string_utf8(env, val, NAPI_AUTO_LENGTH, &out);
        cwist_http_request_destroy(req);
        if (st != napi_ok) return throw_error(env, "cwist: cannot create metadata string");
        return out;
    }
    cwist_http_request_destroy(req);
    NAPI_OK(env, napi_get_null(env, &out));
    return out;
}

/* grpcMetadataGetBinary(rawRequest, key) -> Buffer | null */
static napi_value grpc_metadata_get_binary(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    char *key = get_text(env, argv[1]);
    if (!key) return NULL;
    cwist_http_request *req = parse_raw_request_arg(env, argv[0]);
    if (!req) {
        free(key);
        return NULL;
    }
    uint8_t stack_buf[256];
    size_t needed = 0;
    int rc = cwist_grpc_metadata_get_binary(req, key, stack_buf, sizeof(stack_buf), &needed);
    if (rc == 0) {
        free(key);
        cwist_http_request_destroy(req);
        NAPI_OK(env, napi_create_buffer_copy(env, needed, stack_buf, NULL, &out));
        return out;
    }
    if (rc == -2 && needed > 0) {
        uint8_t *heap = malloc(needed);
        if (!heap) {
            free(key);
            cwist_http_request_destroy(req);
            return throw_error(env, "cwist: out of memory");
        }
        size_t actual = 0;
        rc = cwist_grpc_metadata_get_binary(req, key, heap, needed, &actual);
        free(key);
        cwist_http_request_destroy(req);
        if (rc == 0) {
            napi_status st = napi_create_buffer_copy(env, actual, heap, NULL, &out);
            free(heap);
            if (st != napi_ok) return throw_error(env, "cwist: cannot create metadata Buffer");
            return out;
        }
        free(heap);
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    free(key);
    cwist_http_request_destroy(req);
    NAPI_OK(env, napi_get_null(env, &out));
    return out;
}

/* grpcBuildResponse(status, messageOrNull, payload) -> { status, headers, body, rawResponse } */
static napi_value grpc_build_response(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    int32_t status = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &status));
    char *message = NULL;
    if (!get_optional_text(env, argv[1], &message)) return NULL;
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[2], &owned, &ptr, &len)) {
        free(message);
        return NULL;
    }
    cwist_http_response *res = cwist_http_response_create();
    if (!res) {
        free(owned);
        free(message);
        return throw_error(env, "cwist_http_response_create failed");
    }
    cwist_grpc_set_response(res, (cwist_grpc_status_t)status, message, ptr, len);
    free(owned);
    free(message);
    napi_value out = http_response_to_js(env, res, false, false);
    cwist_http_response_destroy(res);
    return out;
}

/* grpcBuildError(status, messageOrNull) -> { status, headers, body, rawResponse } */
static napi_value grpc_build_error(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t status = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &status));
    char *message = NULL;
    if (!get_optional_text(env, argv[1], &message)) return NULL;
    cwist_http_response *res = cwist_http_response_create();
    if (!res) {
        free(message);
        return throw_error(env, "cwist_http_response_create failed");
    }
    cwist_grpc_set_error(res, (cwist_grpc_status_t)status, message);
    free(message);
    napi_value out = http_response_to_js(env, res, false, false);
    cwist_http_response_destroy(res);
    return out;
}

/* --- gRPC client & call --------------------------------------------------- */

typedef struct js_grpc_client {
    cwist_grpc_client *client;
    size_t refs;
    size_t active_calls;
    bool closed;
} js_grpc_client;

typedef struct js_grpc_call {
    cwist_grpc_call *call;
    js_grpc_client *parent;
    bool destroyed;
} js_grpc_call;

static void grpc_client_maybe_close(js_grpc_client *c) {
    if (c->closed && c->client && c->active_calls == 0) {
        cwist_grpc_client_close(c->client);
        c->client = NULL;
    }
}

static void grpc_client_unref(js_grpc_client *c) {
    if (--c->refs != 0) return;
    c->closed = true;
    grpc_client_maybe_close(c);
    free(c);
}

static void grpc_client_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_grpc_client *c = (js_grpc_client *)data;
    c->closed = true;
    grpc_client_maybe_close(c);
    grpc_client_unref(c);
}

static void grpc_call_release(js_grpc_call *call) {
    if (call->destroyed) return;
    call->destroyed = true;
    if (call->call) {
        cwist_grpc_call_destroy(call->call);
        call->call = NULL;
    }
    if (call->parent) {
        js_grpc_client *p = call->parent;
        call->parent = NULL;
        p->active_calls--;
        grpc_client_maybe_close(p);
        grpc_client_unref(p);
    }
}

static void grpc_call_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_grpc_call *call = (js_grpc_call *)data;
    grpc_call_release(call);
    free(call);
}

static js_grpc_client *require_grpc_client(napi_env env, napi_value value) {
    js_grpc_client *c = get_handle(env, value, &TAG_GRPC_CLIENT);
    if (!c) return NULL;
    if (c->closed || !c->client) {
        throw_error(env, "cwist: gRPC client is closed");
        return NULL;
    }
    return c;
}

static js_grpc_call *require_grpc_call(napi_env env, napi_value value) {
    js_grpc_call *call = get_handle(env, value, &TAG_GRPC_CALL);
    if (!call) return NULL;
    if (call->destroyed || !call->call) {
        throw_error(env, "cwist: gRPC call is destroyed");
        return NULL;
    }
    return call;
}

/* grpcClientConnect(host, port, optionsOrNull) -> handle */
static napi_value grpc_client_connect(napi_env env, napi_callback_info info) {
    napi_value argv[3], handle;
    uint32_t port = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    char *host = get_text(env, argv[0]);
    if (!host) return NULL;
    if (napi_get_value_uint32(env, argv[1], &port) != napi_ok || port == 0 || port > UINT16_MAX) {
        free(host);
        napi_throw_range_error(env, NULL, "port must be between 1 and 65535");
        return NULL;
    }
    char *authority = NULL;
    char *sni = NULL;
    bool use_tls = false;
    int32_t verify_peer = 0;
    uint64_t connect_timeout_ms = 0;
    cwist_grpc_client_options opts = {0};
    const cwist_grpc_client_options *opts_ptr = NULL;
    if (!is_null_or_undef(env, argv[2])) {
        napi_valuetype type = napi_undefined;
        if (napi_typeof(env, argv[2], &type) != napi_ok || type != napi_object) {
            free(host);
            napi_throw_type_error(env, NULL, "options must be an object or null");
            return NULL;
        }
        if (!get_named_optional_text(env, argv[2], "authority", &authority) ||
            !get_named_optional_text(env, argv[2], "tlsServerName", &sni) ||
            !get_named_bool(env, argv[2], "useTls", false, &use_tls) ||
            !get_named_int32(env, argv[2], "verifyPeer", 0, &verify_peer) ||
            !get_named_uint64(env, argv[2], "connectTimeoutMs", 0, &connect_timeout_ms)) {
            free(authority);
            free(sni);
            free(host);
            return NULL;
        }
        opts.authority = authority;
        opts.use_tls = use_tls ? 1 : 0;
        opts.verify_peer = (int)verify_peer;
        opts.connect_timeout_ms = connect_timeout_ms;
        opts.tls_server_name = sni;
        opts_ptr = &opts;
    }
    cwist_grpc_client *raw = cwist_grpc_client_connect(host, (uint16_t)port, opts_ptr);
    free(authority);
    free(sni);
    free(host);
    if (!raw) return throw_error(env, "cwist_grpc_client_connect failed");
    js_grpc_client *c = calloc(1, sizeof(*c));
    if (!c) {
        cwist_grpc_client_close(raw);
        return throw_error(env, "cwist: out of memory");
    }
    c->client = raw;
    c->refs = 1;
    if (make_handle(env, c, grpc_client_finalize, &TAG_GRPC_CLIENT, &handle) != napi_ok) {
        cwist_grpc_client_close(raw);
        free(c);
        return throw_error(env, "cwist: cannot create gRPC client handle");
    }
    return handle;
}

/* grpcClientClose(client) */
static napi_value grpc_client_close(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_client *c = get_handle(env, argv[0], &TAG_GRPC_CLIENT);
    if (!c) return NULL;
    c->closed = true;
    grpc_client_maybe_close(c);
    return NULL;
}

/* grpcClientDead(client) -> boolean */
static napi_value grpc_client_dead(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_client *c = require_grpc_client(env, argv[0]);
    if (!c) return NULL;
    NAPI_OK(env, napi_get_boolean(env, cwist_grpc_client_dead(c->client) != 0, &out));
    return out;
}

/* grpcCallStart(client, method, request, timeoutMs, previousAttempts) -> handle */
static napi_value grpc_call_start(napi_env env, napi_callback_info info) {
    napi_value argv[5], handle;
    uint64_t timeout_ms = 0;
    uint32_t prev_attempts = 0;
    if (!get_args(env, info, 5, argv)) return NULL;
    js_grpc_client *c = require_grpc_client(env, argv[0]);
    if (!c) return NULL;
    if (c->active_calls != 0) {
        return throw_error(env, "cwist: gRPC client already has an active call");
    }
    if (!read_uint64_arg(env, argv[3], &timeout_ms)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[4], &prev_attempts));
    char *method = get_text(env, argv[1]);
    if (!method) return NULL;
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[2], &owned, &ptr, &len)) {
        free(method);
        return NULL;
    }
    cwist_grpc_call *raw =
        prev_attempts > 0
            ? cwist_grpc_call_start_ex(c->client, method, ptr, len, timeout_ms, prev_attempts)
            : cwist_grpc_call_start(c->client, method, ptr, len, timeout_ms);
    free(owned);
    free(method);
    if (!raw) return throw_error(env, "cwist_grpc_call_start failed");
    js_grpc_call *call = calloc(1, sizeof(*call));
    if (!call) {
        cwist_grpc_call_destroy(raw);
        return throw_error(env, "cwist: out of memory");
    }
    call->call = raw;
    call->parent = c;
    c->refs++;
    c->active_calls++;
    if (make_handle(env, call, grpc_call_finalize, &TAG_GRPC_CALL, &handle) != napi_ok) {
        grpc_call_release(call);
        free(call);
        return throw_error(env, "cwist: cannot create gRPC call handle");
    }
    return handle;
}

/* grpcCallAwaitHeaders(call) -> number */
static napi_value grpc_call_await_headers(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_call *call = require_grpc_call(env, argv[0]);
    if (!call) return NULL;
    NAPI_OK(env, napi_create_int32(env, cwist_grpc_call_await_headers(call->call), &out));
    return out;
}

/* grpcCallCommitted(call) -> boolean */
static napi_value grpc_call_committed(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_call *call = require_grpc_call(env, argv[0]);
    if (!call) return NULL;
    NAPI_OK(env, napi_get_boolean(env, cwist_grpc_call_committed(call->call) != 0, &out));
    return out;
}

/* grpcCallRefused(call) -> boolean */
static napi_value grpc_call_refused(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_call *call = require_grpc_call(env, argv[0]);
    if (!call) return NULL;
    NAPI_OK(env, napi_get_boolean(env, cwist_grpc_call_refused(call->call) != 0, &out));
    return out;
}

/* grpcCallRetryPushbackMs(call) -> number | null */
static napi_value grpc_call_retry_pushback_ms(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_call *call = require_grpc_call(env, argv[0]);
    if (!call) return NULL;
    int32_t ms = 0;
    if (cwist_grpc_call_retry_pushback_ms(call->call, &ms) == 1) {
        NAPI_OK(env, napi_create_int32(env, ms, &out));
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

/* grpcCallStatus(call) -> number */
static napi_value grpc_call_status(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_call *call = require_grpc_call(env, argv[0]);
    if (!call) return NULL;
    NAPI_OK(env, napi_create_int32(env, (int32_t)cwist_grpc_call_status(call->call), &out));
    return out;
}

/* grpcCallRecv(call) -> { compressed, data } | null */
static napi_value grpc_call_recv(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_call *call = require_grpc_call(env, argv[0]);
    if (!call) return NULL;
    cwist_grpc_message msg = {0};
    int rc = cwist_grpc_call_recv(call->call, &msg);
    if (rc < 0) return throw_error(env, "cwist_grpc_call_recv failed");
    if (rc == 0) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    return grpc_message_to_js(env, &msg);
}

/* grpcCallFinish(call) -> { status, message } */
static napi_value grpc_call_finish(napi_env env, napi_callback_info info) {
    napi_value argv[1], out, v_status, v_msg;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_call *call = require_grpc_call(env, argv[0]);
    if (!call) return NULL;
    const char *msg = NULL;
    cwist_grpc_status_t st = cwist_grpc_call_finish(call->call, &msg);
    NAPI_OK(env, napi_create_object(env, &out));
    NAPI_OK(env, napi_create_int32(env, (int32_t)st, &v_status));
    if (msg) {
        NAPI_OK(env, napi_create_string_utf8(env, msg, NAPI_AUTO_LENGTH, &v_msg));
    } else {
        NAPI_OK(env, napi_get_null(env, &v_msg));
    }
    NAPI_OK(env, napi_set_named_property(env, out, "status", v_status));
    NAPI_OK(env, napi_set_named_property(env, out, "message", v_msg));
    return out;
}

/* grpcCallCancel(call) */
static napi_value grpc_call_cancel(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_call *call = require_grpc_call(env, argv[0]);
    if (!call) return NULL;
    cwist_grpc_call_cancel(call->call);
    return NULL;
}

/* grpcCallDestroy(call) */
static napi_value grpc_call_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_call *call = get_handle(env, argv[0], &TAG_GRPC_CALL);
    if (!call) return NULL;
    grpc_call_release(call);
    return NULL;
}

/* --- gRPC channel & channel call ------------------------------------------ */

typedef struct js_grpc_channel {
    cwist_grpc_channel *channel;
    size_t refs;
    size_t active_calls;
    bool closed;
} js_grpc_channel;

typedef struct js_grpc_channel_call {
    cwist_grpc_channel_call *call;
    js_grpc_channel *parent;
    bool destroyed;
} js_grpc_channel_call;

static void grpc_channel_maybe_close(js_grpc_channel *ch) {
    if (ch->closed && ch->channel && ch->active_calls == 0) {
        cwist_grpc_channel_close(ch->channel);
        ch->channel = NULL;
    }
}

static void grpc_channel_unref(js_grpc_channel *ch) {
    if (--ch->refs != 0) return;
    ch->closed = true;
    grpc_channel_maybe_close(ch);
    free(ch);
}

static void grpc_channel_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_grpc_channel *ch = (js_grpc_channel *)data;
    ch->closed = true;
    grpc_channel_maybe_close(ch);
    grpc_channel_unref(ch);
}

static void grpc_channel_call_release(js_grpc_channel_call *cc) {
    if (cc->destroyed) return;
    cc->destroyed = true;
    if (cc->call) {
        cwist_grpc_channel_call_destroy(cc->call);
        cc->call = NULL;
    }
    if (cc->parent) {
        js_grpc_channel *p = cc->parent;
        cc->parent = NULL;
        p->active_calls--;
        grpc_channel_maybe_close(p);
        grpc_channel_unref(p);
    }
}

static void grpc_channel_call_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_grpc_channel_call *cc = (js_grpc_channel_call *)data;
    grpc_channel_call_release(cc);
    free(cc);
}

static js_grpc_channel *require_grpc_channel(napi_env env, napi_value value) {
    js_grpc_channel *ch = get_handle(env, value, &TAG_GRPC_CHANNEL);
    if (!ch) return NULL;
    if (ch->closed || !ch->channel) {
        throw_error(env, "cwist: gRPC channel is closed");
        return NULL;
    }
    return ch;
}

static js_grpc_channel_call *require_grpc_channel_call(napi_env env, napi_value value) {
    js_grpc_channel_call *cc = get_handle(env, value, &TAG_GRPC_CHANNEL_CALL);
    if (!cc) return NULL;
    if (cc->destroyed || !cc->call) {
        throw_error(env, "cwist: gRPC channel call is destroyed");
        return NULL;
    }
    return cc;
}

/* grpcChannelConnect(target, optionsOrNull) -> handle */
static napi_value grpc_channel_connect(napi_env env, napi_callback_info info) {
    napi_value argv[2], handle;
    if (!get_args(env, info, 2, argv)) return NULL;
    char *target = get_text(env, argv[0]);
    if (!target) return NULL;
    char *authority = NULL;
    bool use_tls = false;
    bool wait_for_ready = false;
    int32_t verify_peer = 0;
    int32_t lb_policy = (int32_t)CWIST_GRPC_LB_PICK_FIRST;
    uint64_t connect_timeout_ms = 0;
    uint64_t per_rpc_buffer_limit = 0;
    cwist_grpc_retry_policy retry_policy = {0};
    cwist_grpc_retry_throttle retry_throttle = {0};
    cwist_grpc_channel_options opts = {0};
    const cwist_grpc_channel_options *opts_ptr = NULL;
    if (!is_null_or_undef(env, argv[1])) {
        napi_valuetype type = napi_undefined;
        if (napi_typeof(env, argv[1], &type) != napi_ok || type != napi_object) {
            free(target);
            napi_throw_type_error(env, NULL, "options must be an object or null");
            return NULL;
        }
        if (!get_named_optional_text(env, argv[1], "authority", &authority) ||
            !get_named_bool(env, argv[1], "useTls", false, &use_tls) ||
            !get_named_int32(env, argv[1], "verifyPeer", 0, &verify_peer) ||
            !get_named_uint64(env, argv[1], "connectTimeoutMs", 0, &connect_timeout_ms) ||
            !get_named_int32(env, argv[1], "lbPolicy", 0, &lb_policy) ||
            !get_named_uint64(env, argv[1], "perRpcBufferLimit", 0, &per_rpc_buffer_limit) ||
            !get_named_bool(env, argv[1], "waitForReady", false, &wait_for_ready)) {
            free(authority);
            free(target);
            return NULL;
        }
        opts.authority = authority;
        opts.use_tls = use_tls ? 1 : 0;
        opts.verify_peer = (int)verify_peer;
        opts.connect_timeout_ms = connect_timeout_ms;
        opts.lb_policy = (cwist_grpc_lb_policy)lb_policy;
        opts.per_rpc_buffer_limit = per_rpc_buffer_limit;
        opts.wait_for_ready = wait_for_ready ? 1 : 0;
        bool has_rp = false;
        if (napi_has_named_property(env, argv[1], "retryPolicy", &has_rp) == napi_ok && has_rp) {
            napi_value rp;
            if (napi_get_named_property(env, argv[1], "retryPolicy", &rp) == napi_ok &&
                !is_null_or_undef(env, rp)) {
                int32_t max_attempts = 0;
                int32_t mask = 0;
                if (!get_named_int32(env, rp, "maxAttempts", 0, &max_attempts) ||
                    !get_named_uint64(env, rp, "initialBackoffMs", 0,
                                      &retry_policy.initial_backoff_ms) ||
                    !get_named_uint64(env, rp, "maxBackoffMs", 0, &retry_policy.max_backoff_ms) ||
                    !get_named_double(env, rp, "backoffMultiplier", 0.0,
                                      &retry_policy.backoff_multiplier) ||
                    !get_named_int32(env, rp, "retryableStatusMask", 0, &mask)) {
                    free(authority);
                    free(target);
                    return NULL;
                }
                retry_policy.max_attempts = max_attempts > 0 ? (uint32_t)max_attempts : 0;
                retry_policy.retryable_status_mask = (uint32_t)mask;
                opts.retry_policy = &retry_policy;
            }
        }
        bool has_rt = false;
        if (napi_has_named_property(env, argv[1], "retryThrottle", &has_rt) == napi_ok && has_rt) {
            napi_value rt;
            if (napi_get_named_property(env, argv[1], "retryThrottle", &rt) == napi_ok &&
                !is_null_or_undef(env, rt)) {
                if (!get_named_double(env, rt, "maxTokens", 0.0, &retry_throttle.max_tokens) ||
                    !get_named_double(env, rt, "tokenRatio", 0.0, &retry_throttle.token_ratio)) {
                    free(authority);
                    free(target);
                    return NULL;
                }
                opts.retry_throttle = &retry_throttle;
            }
        }
        opts_ptr = &opts;
    }
    cwist_grpc_channel *raw = cwist_grpc_channel_connect(target, opts_ptr);
    free(authority);
    free(target);
    if (!raw) return throw_error(env, "cwist_grpc_channel_connect failed");
    js_grpc_channel *ch = calloc(1, sizeof(*ch));
    if (!ch) {
        cwist_grpc_channel_close(raw);
        return throw_error(env, "cwist: out of memory");
    }
    ch->channel = raw;
    ch->refs = 1;
    if (make_handle(env, ch, grpc_channel_finalize, &TAG_GRPC_CHANNEL, &handle) != napi_ok) {
        cwist_grpc_channel_close(raw);
        free(ch);
        return throw_error(env, "cwist: cannot create gRPC channel handle");
    }
    return handle;
}

/* grpcChannelClose(channel) */
static napi_value grpc_channel_close(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_channel *ch = get_handle(env, argv[0], &TAG_GRPC_CHANNEL);
    if (!ch) return NULL;
    ch->closed = true;
    grpc_channel_maybe_close(ch);
    return NULL;
}

/* grpcChannelGetState(channel) -> number */
static napi_value grpc_channel_get_state(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_channel *ch = require_grpc_channel(env, argv[0]);
    if (!ch) return NULL;
    NAPI_OK(env,
            napi_create_int32(env, (int32_t)cwist_grpc_channel_get_state(ch->channel), &out));
    return out;
}

/* grpcChannelApplyServiceConfigJson(channel, json) */
static napi_value grpc_channel_apply_service_config_json(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_grpc_channel *ch = require_grpc_channel(env, argv[0]);
    char *json = ch ? get_text(env, argv[1]) : NULL;
    if (!json) return NULL;
    int rc = cwist_grpc_channel_apply_service_config_json(ch->channel, json);
    free(json);
    if (rc != 0) return throw_error(env, "cwist_grpc_channel_apply_service_config_json failed");
    return NULL;
}

/* grpcChannelCallStart(channel, method, request, timeoutMs) -> handle */
static napi_value grpc_channel_call_start(napi_env env, napi_callback_info info) {
    napi_value argv[4], handle;
    uint64_t timeout_ms = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_grpc_channel *ch = require_grpc_channel(env, argv[0]);
    if (!ch) return NULL;
    if (!read_uint64_arg(env, argv[3], &timeout_ms)) return NULL;
    char *method = get_text(env, argv[1]);
    if (!method) return NULL;
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[2], &owned, &ptr, &len)) {
        free(method);
        return NULL;
    }
    cwist_grpc_channel_call *raw =
        cwist_grpc_channel_call_start(ch->channel, method, ptr, len, timeout_ms);
    free(owned);
    free(method);
    if (!raw) return throw_error(env, "cwist_grpc_channel_call_start failed");
    js_grpc_channel_call *cc = calloc(1, sizeof(*cc));
    if (!cc) {
        cwist_grpc_channel_call_destroy(raw);
        return throw_error(env, "cwist: out of memory");
    }
    cc->call = raw;
    cc->parent = ch;
    ch->refs++;
    ch->active_calls++;
    if (make_handle(env, cc, grpc_channel_call_finalize, &TAG_GRPC_CHANNEL_CALL, &handle) != napi_ok) {
        grpc_channel_call_release(cc);
        free(cc);
        return throw_error(env, "cwist: cannot create gRPC channel call handle");
    }
    return handle;
}

/* grpcChannelCallRecv(call) -> { compressed, data } | null */
static napi_value grpc_channel_call_recv(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_channel_call *cc = require_grpc_channel_call(env, argv[0]);
    if (!cc) return NULL;
    cwist_grpc_message msg = {0};
    int rc = cwist_grpc_channel_call_recv(cc->call, &msg);
    if (rc < 0) return throw_error(env, "cwist_grpc_channel_call_recv failed");
    if (rc == 0) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    return grpc_message_to_js(env, &msg);
}

/* grpcChannelCallFinish(call) -> { status, message } */
static napi_value grpc_channel_call_finish(napi_env env, napi_callback_info info) {
    napi_value argv[1], out, v_status, v_msg;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_channel_call *cc = require_grpc_channel_call(env, argv[0]);
    if (!cc) return NULL;
    const char *msg = NULL;
    cwist_grpc_status_t st = cwist_grpc_channel_call_finish(cc->call, &msg);
    NAPI_OK(env, napi_create_object(env, &out));
    NAPI_OK(env, napi_create_int32(env, (int32_t)st, &v_status));
    if (msg) {
        NAPI_OK(env, napi_create_string_utf8(env, msg, NAPI_AUTO_LENGTH, &v_msg));
    } else {
        NAPI_OK(env, napi_get_null(env, &v_msg));
    }
    NAPI_OK(env, napi_set_named_property(env, out, "status", v_status));
    NAPI_OK(env, napi_set_named_property(env, out, "message", v_msg));
    return out;
}

/* grpcChannelCallCancel(call) */
static napi_value grpc_channel_call_cancel(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_channel_call *cc = require_grpc_channel_call(env, argv[0]);
    if (!cc) return NULL;
    cwist_grpc_channel_call_cancel(cc->call);
    return NULL;
}

/* grpcChannelCallAttempts(call) -> number */
static napi_value grpc_channel_call_attempts(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_channel_call *cc = require_grpc_channel_call(env, argv[0]);
    if (!cc) return NULL;
    NAPI_OK(env, napi_create_uint32(env, cwist_grpc_channel_call_attempts(cc->call), &out));
    return out;
}

/* grpcChannelCallDestroy(call) */
static napi_value grpc_channel_call_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_grpc_channel_call *cc = get_handle(env, argv[0], &TAG_GRPC_CHANNEL_CALL);
    if (!cc) return NULL;
    grpc_channel_call_release(cc);
    return NULL;
}

/* grpcChannelUnary(channel, method, request, timeoutMs) -> { status, message, response } */
static napi_value grpc_channel_unary(napi_env env, napi_callback_info info) {
    napi_value argv[4], out, v_status, v_msg, v_res;
    uint64_t timeout_ms = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_grpc_channel *ch = require_grpc_channel(env, argv[0]);
    if (!ch) return NULL;
    if (!read_uint64_arg(env, argv[3], &timeout_ms)) return NULL;
    char *method = get_text(env, argv[1]);
    if (!method) return NULL;
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[2], &owned, &ptr, &len)) {
        free(method);
        return NULL;
    }
    uint8_t *resp = NULL;
    size_t resp_len = 0;
    char *status_msg = NULL;
    cwist_grpc_status_t st = cwist_grpc_channel_unary(ch->channel, method, ptr, len, timeout_ms,
                                                      &resp, &resp_len, &status_msg);
    free(owned);
    free(method);
    if (napi_create_object(env, &out) != napi_ok ||
        napi_create_int32(env, (int32_t)st, &v_status) != napi_ok) {
        cwist_free(resp);
        cwist_free(status_msg);
        return throw_error(env, "cwist: cannot build unary result object");
    }
    if (status_msg) {
        napi_status ns = napi_create_string_utf8(env, status_msg, NAPI_AUTO_LENGTH, &v_msg);
        cwist_free(status_msg);
        if (ns != napi_ok) {
            cwist_free(resp);
            return throw_error(env, "cwist: cannot create status message string");
        }
    } else {
        NAPI_OK(env, napi_get_null(env, &v_msg));
    }
    if (resp) {
        napi_status ns = napi_create_buffer_copy(env, resp_len, resp, NULL, &v_res);
        cwist_free(resp);
        if (ns != napi_ok) return throw_error(env, "cwist: cannot create response Buffer");
    } else {
        NAPI_OK(env, napi_get_null(env, &v_res));
    }
    NAPI_OK(env, napi_set_named_property(env, out, "status", v_status));
    NAPI_OK(env, napi_set_named_property(env, out, "message", v_msg));
    NAPI_OK(env, napi_set_named_property(env, out, "response", v_res));
    return out;
}

/* --- Protobuf wire writer & reader ---------------------------------------- */

typedef struct js_pb_writer {
    cwist_pb_writer w;
    bool freed;
} js_pb_writer;

typedef struct js_pb_reader {
    cwist_pb_reader r;
    uint8_t *owned;
    bool freed;
} js_pb_reader;

static void pb_writer_release(js_pb_writer *jw) {
    if (!jw || jw->freed) return;
    jw->freed = true;
    cwist_pb_writer_free(&jw->w);
}

static void pb_writer_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_pb_writer *jw = (js_pb_writer *)data;
    pb_writer_release(jw);
    free(jw);
}

static js_pb_writer *require_pb_writer(napi_env env, napi_value value) {
    js_pb_writer *jw = get_handle(env, value, &TAG_PB_WRITER);
    if (!jw) return NULL;
    if (jw->freed) {
        throw_error(env, "cwist: protobuf writer is freed");
        return NULL;
    }
    return jw;
}

static void pb_reader_release(js_pb_reader *jr) {
    if (!jr || jr->freed) return;
    jr->freed = true;
    free(jr->owned);
    jr->owned = NULL;
    jr->r.data = NULL;
    jr->r.len = 0;
    jr->r.pos = 0;
}

static void pb_reader_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_pb_reader *jr = (js_pb_reader *)data;
    pb_reader_release(jr);
    free(jr);
}

static js_pb_reader *require_pb_reader(napi_env env, napi_value value) {
    js_pb_reader *jr = get_handle(env, value, &TAG_PB_READER);
    if (!jr) return NULL;
    if (jr->freed) {
        throw_error(env, "cwist: protobuf reader is closed");
        return NULL;
    }
    return jr;
}

/* pbWriterCreate() -> handle */
static napi_value pb_writer_create(napi_env env, napi_callback_info info) {
    (void)info;
    js_pb_writer *jw = calloc(1, sizeof(*jw));
    if (!jw) return throw_error(env, "cwist: out of memory");
    cwist_pb_writer_init(&jw->w);
    napi_value handle;
    if (make_handle(env, jw, pb_writer_finalize, &TAG_PB_WRITER, &handle) != napi_ok) {
        pb_writer_release(jw);
        free(jw);
        return throw_error(env, "cwist: cannot create protobuf writer handle");
    }
    return handle;
}

/* pbWriterFree(w) */
static napi_value pb_writer_free(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_pb_writer *jw = get_handle(env, argv[0], &TAG_PB_WRITER);
    if (!jw) return NULL;
    pb_writer_release(jw);
    return NULL;
}

/* pbWriterReserve(w, extra) */
static napi_value pb_writer_reserve(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    uint64_t extra = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_pb_writer *jw = require_pb_writer(env, argv[0]);
    if (!jw || !read_uint64_arg(env, argv[1], &extra)) return NULL;
    if (cwist_pb_writer_reserve(&jw->w, (size_t)extra) != 0) {
        return throw_error(env, "cwist_pb_writer_reserve failed");
    }
    return NULL;
}

/* pbWriterToBuffer(w) -> Buffer */
static napi_value pb_writer_to_buffer(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_pb_writer *jw = require_pb_writer(env, argv[0]);
    if (!jw) return NULL;
    NAPI_OK(env, napi_create_buffer_copy(env, jw->w.len, jw->w.data ? jw->w.data : (const uint8_t *)"",
                                         NULL, &out));
    return out;
}

/* pbWriteVarint(w, value) */
static napi_value pb_write_varint(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    uint64_t val = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_pb_writer *jw = require_pb_writer(env, argv[0]);
    if (!jw || !read_uint64_arg(env, argv[1], &val)) return NULL;
    if (cwist_pb_write_varint(&jw->w, val) != 0) {
        return throw_error(env, "cwist_pb_write_varint failed");
    }
    return NULL;
}

/* pbWriteKey(w, fieldNumber, wireType) */
static napi_value pb_write_key(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    uint32_t field_number = 0;
    int32_t wire_type = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_pb_writer *jw = require_pb_writer(env, argv[0]);
    if (!jw) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &field_number));
    NAPI_OK(env, napi_get_value_int32(env, argv[2], &wire_type));
    if (cwist_pb_write_key(&jw->w, field_number, (cwist_pb_wire_type_t)wire_type) != 0) {
        return throw_error(env, "cwist_pb_write_key failed");
    }
    return NULL;
}

/* pbWriteRaw32(w, value) */
static napi_value pb_write_raw32(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    uint32_t val = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_pb_writer *jw = require_pb_writer(env, argv[0]);
    if (!jw) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &val));
    if (cwist_pb_write_raw32(&jw->w, val) != 0) {
        return throw_error(env, "cwist_pb_write_raw32 failed");
    }
    return NULL;
}

/* pbWriteRaw64(w, value) */
static napi_value pb_write_raw64(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    uint64_t val = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_pb_writer *jw = require_pb_writer(env, argv[0]);
    if (!jw || !read_uint64_arg(env, argv[1], &val)) return NULL;
    if (cwist_pb_write_raw64(&jw->w, val) != 0) {
        return throw_error(env, "cwist_pb_write_raw64 failed");
    }
    return NULL;
}

/* pbWriteUint64Field(w, fieldNumber, value) */
static napi_value pb_write_uint64_field(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    uint32_t field_number = 0;
    uint64_t val = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_pb_writer *jw = require_pb_writer(env, argv[0]);
    if (!jw) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &field_number));
    if (!read_uint64_arg(env, argv[2], &val)) return NULL;
    if (cwist_pb_write_uint64_field(&jw->w, field_number, val) != 0) {
        return throw_error(env, "cwist_pb_write_uint64_field failed");
    }
    return NULL;
}

/* pbWriteInt64Field(w, fieldNumber, value) */
static napi_value pb_write_int64_field(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    uint32_t field_number = 0;
    int64_t val = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_pb_writer *jw = require_pb_writer(env, argv[0]);
    if (!jw) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &field_number));
    if (!read_int64_arg(env, argv[2], &val)) return NULL;
    if (cwist_pb_write_int64_field(&jw->w, field_number, val) != 0) {
        return throw_error(env, "cwist_pb_write_int64_field failed");
    }
    return NULL;
}

/* pbWriteBoolField(w, fieldNumber, value) */
static napi_value pb_write_bool_field(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    uint32_t field_number = 0;
    bool val = false;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_pb_writer *jw = require_pb_writer(env, argv[0]);
    if (!jw) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &field_number));
    NAPI_OK(env, napi_get_value_bool(env, argv[2], &val));
    if (cwist_pb_write_bool_field(&jw->w, field_number, val ? 1 : 0) != 0) {
        return throw_error(env, "cwist_pb_write_bool_field failed");
    }
    return NULL;
}

/* pbWriteFixed32Field(w, fieldNumber, value) */
static napi_value pb_write_fixed32_field(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    uint32_t field_number = 0;
    uint32_t val = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_pb_writer *jw = require_pb_writer(env, argv[0]);
    if (!jw) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &field_number));
    NAPI_OK(env, napi_get_value_uint32(env, argv[2], &val));
    if (cwist_pb_write_fixed32_field(&jw->w, field_number, val) != 0) {
        return throw_error(env, "cwist_pb_write_fixed32_field failed");
    }
    return NULL;
}

/* pbWriteFixed64Field(w, fieldNumber, value) */
static napi_value pb_write_fixed64_field(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    uint32_t field_number = 0;
    uint64_t val = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_pb_writer *jw = require_pb_writer(env, argv[0]);
    if (!jw) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &field_number));
    if (!read_uint64_arg(env, argv[2], &val)) return NULL;
    if (cwist_pb_write_fixed64_field(&jw->w, field_number, val) != 0) {
        return throw_error(env, "cwist_pb_write_fixed64_field failed");
    }
    return NULL;
}

/* pbWriteFloatField(w, fieldNumber, value) */
static napi_value pb_write_float_field(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    uint32_t field_number = 0;
    double val = 0.0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_pb_writer *jw = require_pb_writer(env, argv[0]);
    if (!jw) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &field_number));
    NAPI_OK(env, napi_get_value_double(env, argv[2], &val));
    if (cwist_pb_write_float_field(&jw->w, field_number, (float)val) != 0) {
        return throw_error(env, "cwist_pb_write_float_field failed");
    }
    return NULL;
}

/* pbWriteDoubleField(w, fieldNumber, value) */
static napi_value pb_write_double_field(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    uint32_t field_number = 0;
    double val = 0.0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_pb_writer *jw = require_pb_writer(env, argv[0]);
    if (!jw) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &field_number));
    NAPI_OK(env, napi_get_value_double(env, argv[2], &val));
    if (cwist_pb_write_double_field(&jw->w, field_number, val) != 0) {
        return throw_error(env, "cwist_pb_write_double_field failed");
    }
    return NULL;
}

/* pbWriteBytesField(w, fieldNumber, bytes) */
static napi_value pb_write_bytes_field(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    uint32_t field_number = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_pb_writer *jw = require_pb_writer(env, argv[0]);
    if (!jw) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &field_number));
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[2], &owned, &ptr, &len)) return NULL;
    int rc = cwist_pb_write_bytes_field(&jw->w, field_number, ptr, len);
    free(owned);
    if (rc != 0) return throw_error(env, "cwist_pb_write_bytes_field failed");
    return NULL;
}

/* pbWriteStringField(w, fieldNumber, value) */
static napi_value pb_write_string_field(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    uint32_t field_number = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_pb_writer *jw = require_pb_writer(env, argv[0]);
    if (!jw) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &field_number));
    char *val = get_text(env, argv[2]);
    if (!val) return NULL;
    int rc = cwist_pb_write_string_field(&jw->w, field_number, val);
    free(val);
    if (rc != 0) return throw_error(env, "cwist_pb_write_string_field failed");
    return NULL;
}

/* pbReaderCreate(data) -> handle */
static napi_value pb_reader_create(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle;
    if (!get_args(env, info, 1, argv)) return NULL;
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[0], &owned, &ptr, &len)) return NULL;
    uint8_t *copy = owned;
    if (!copy) {
        copy = len ? malloc(len) : NULL;
        if (len && !copy) return throw_error(env, "cwist: out of memory");
        if (len) memcpy(copy, ptr, len);
    }
    js_pb_reader *jr = calloc(1, sizeof(*jr));
    if (!jr) {
        free(copy);
        return throw_error(env, "cwist: out of memory");
    }
    jr->owned = copy;
    cwist_pb_reader_init(&jr->r, copy, len);
    if (make_handle(env, jr, pb_reader_finalize, &TAG_PB_READER, &handle) != napi_ok) {
        pb_reader_release(jr);
        free(jr);
        return throw_error(env, "cwist: cannot create protobuf reader handle");
    }
    return handle;
}

/* pbReaderClose(r) */
static napi_value pb_reader_close(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_pb_reader *jr = get_handle(env, argv[0], &TAG_PB_READER);
    if (!jr) return NULL;
    pb_reader_release(jr);
    return NULL;
}

/* pbReaderReadVarint(r) -> BigInt | null */
static napi_value pb_reader_read_varint(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_pb_reader *jr = require_pb_reader(env, argv[0]);
    if (!jr) return NULL;
    uint64_t val = 0;
    if (cwist_pb_read_varint(&jr->r, &val) != 0) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    NAPI_OK(env, napi_create_bigint_uint64(env, val, &out));
    return out;
}

/* pbReaderReadField(r) -> { number, wireType, varint, bytes, len } | null */
static napi_value pb_reader_read_field(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_pb_reader *jr = require_pb_reader(env, argv[0]);
    if (!jr) return NULL;
    cwist_pb_field f = {0};
    int rc = cwist_pb_read_field(&jr->r, &f);
    if (rc == 0) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    if (rc < 0) return throw_error(env, "cwist_pb_read_field failed");
    napi_value v_num, v_wt, v_varint, v_bytes, v_len;
    NAPI_OK(env, napi_create_object(env, &out));
    NAPI_OK(env, napi_create_uint32(env, f.number, &v_num));
    NAPI_OK(env, napi_create_int32(env, (int32_t)f.wire_type, &v_wt));
    NAPI_OK(env, napi_create_bigint_uint64(env, f.varint, &v_varint));
    if (f.wire_type == CWIST_PB_LEN && f.bytes) {
        NAPI_OK(env, napi_create_buffer_copy(env, f.len, f.bytes, NULL, &v_bytes));
    } else if (f.wire_type == CWIST_PB_LEN && f.len == 0) {
        NAPI_OK(env, napi_create_buffer_copy(env, 0, "", NULL, &v_bytes));
    } else {
        NAPI_OK(env, napi_get_null(env, &v_bytes));
    }
    NAPI_OK(env, napi_create_double(env, (double)f.len, &v_len));
    NAPI_OK(env, napi_set_named_property(env, out, "number", v_num));
    NAPI_OK(env, napi_set_named_property(env, out, "wireType", v_wt));
    NAPI_OK(env, napi_set_named_property(env, out, "varint", v_varint));
    NAPI_OK(env, napi_set_named_property(env, out, "bytes", v_bytes));
    NAPI_OK(env, napi_set_named_property(env, out, "len", v_len));
    return out;
}

/* pbReaderSkipField(r, field) -> boolean */
static napi_value pb_reader_skip_field(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_pb_reader *jr = require_pb_reader(env, argv[0]);
    if (!jr) return NULL;
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, argv[1], &type) != napi_ok || type != napi_object) {
        napi_throw_type_error(env, NULL, "field must be an object");
        return NULL;
    }
    int32_t num = 0;
    int32_t wt = 0;
    uint64_t len = 0;
    if (!get_named_int32(env, argv[1], "number", 0, &num) ||
        !get_named_int32(env, argv[1], "wireType", 0, &wt) ||
        !get_named_uint64(env, argv[1], "len", 0, &len)) {
        return NULL;
    }
    cwist_pb_field f = {
        .number = num > 0 ? (uint32_t)num : 0,
        .wire_type = (cwist_pb_wire_type_t)wt,
        .len = (size_t)len,
    };
    int rc = cwist_pb_skip_field(&jr->r, &f);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

/* --- WebRTC DataChannel --------------------------------------------------- */

typedef struct js_webrtc_conn {
    cwist_webrtc_conn *conn;
    size_t js_refs;
} js_webrtc_conn;

typedef struct js_webrtc_ctx {
    cwist_webrtc_ctx *ctx;
    napi_threadsafe_function on_message;
    napi_threadsafe_function on_channel;
    napi_threadsafe_function on_close;
    bool offer_started;
    bool freed;
} js_webrtc_ctx;

typedef struct webrtc_msg_event {
    cwist_webrtc_conn *conn;
    uint16_t channel_id;
    cwist_webrtc_data_type type;
    uint8_t *data;
    size_t len;
} webrtc_msg_event;

typedef struct webrtc_channel_event {
    cwist_webrtc_conn *conn;
    uint16_t channel_id;
    char *label;
} webrtc_channel_event;

typedef struct webrtc_close_event {
    cwist_webrtc_conn *conn;
} webrtc_close_event;

static void webrtc_conn_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_webrtc_conn *jc = (js_webrtc_conn *)data;
    while (jc->conn && jc->js_refs > 0) {
        jc->js_refs--;
        cwist_webrtc_conn_release(jc->conn);
    }
    jc->conn = NULL;
    free(jc);
}

static napi_value wrap_webrtc_conn(napi_env env, cwist_webrtc_conn *conn) {
    js_webrtc_conn *jc = calloc(1, sizeof(*jc));
    if (!jc) {
        cwist_webrtc_conn_release(conn);
        return throw_error(env, "cwist: out of memory");
    }
    jc->conn = conn;
    jc->js_refs = 1;
    napi_value handle;
    if (make_handle(env, jc, webrtc_conn_finalize, &TAG_WEBRTC_CONN, &handle) != napi_ok) {
        cwist_webrtc_conn_release(conn);
        free(jc);
        return throw_error(env, "cwist: cannot create WebRTC connection handle");
    }
    return handle;
}

static void call_js_webrtc_message(napi_env env, napi_value js_cb, void *context, void *data) {
    (void)context;
    webrtc_msg_event *ev = (webrtc_msg_event *)data;
    if (!env || !js_cb) {
        cwist_webrtc_conn_release(ev->conn);
        free(ev->data);
        free(ev);
        return;
    }
    napi_value argv[4];
    napi_value undef;
    napi_get_undefined(env, &undef);
    argv[0] = wrap_webrtc_conn(env, ev->conn);
    if (!argv[0] ||
        napi_create_uint32(env, ev->channel_id, &argv[1]) != napi_ok ||
        napi_create_buffer_copy(env, ev->len, ev->data ? ev->data : (const uint8_t *)"", NULL,
                                &argv[2]) != napi_ok ||
        napi_create_int32(env, (int32_t)ev->type, &argv[3]) != napi_ok) {
        free(ev->data);
        free(ev);
        return;
    }
    free(ev->data);
    free(ev);
    napi_value result;
    (void)napi_call_function(env, undef, js_cb, 4, argv, &result);
}

static void call_js_webrtc_channel(napi_env env, napi_value js_cb, void *context, void *data) {
    (void)context;
    webrtc_channel_event *ev = (webrtc_channel_event *)data;
    if (!env || !js_cb) {
        cwist_webrtc_conn_release(ev->conn);
        free(ev->label);
        free(ev);
        return;
    }
    napi_value argv[3];
    napi_value undef;
    napi_get_undefined(env, &undef);
    argv[0] = wrap_webrtc_conn(env, ev->conn);
    if (!argv[0] ||
        napi_create_uint32(env, ev->channel_id, &argv[1]) != napi_ok ||
        napi_create_string_utf8(env, ev->label ? ev->label : "", NAPI_AUTO_LENGTH, &argv[2]) !=
            napi_ok) {
        free(ev->label);
        free(ev);
        return;
    }
    free(ev->label);
    free(ev);
    napi_value result;
    (void)napi_call_function(env, undef, js_cb, 3, argv, &result);
}

static void call_js_webrtc_close(napi_env env, napi_value js_cb, void *context, void *data) {
    (void)context;
    webrtc_close_event *ev = (webrtc_close_event *)data;
    if (!env || !js_cb) {
        cwist_webrtc_conn_release(ev->conn);
        free(ev);
        return;
    }
    napi_value argv[1];
    napi_value undef;
    napi_get_undefined(env, &undef);
    argv[0] = wrap_webrtc_conn(env, ev->conn);
    free(ev);
    if (!argv[0]) return;
    napi_value result;
    (void)napi_call_function(env, undef, js_cb, 1, argv, &result);
}

static void webrtc_on_message_trampoline(cwist_webrtc_conn *conn, uint16_t channel_id,
                                         const uint8_t *data, size_t len,
                                         cwist_webrtc_data_type type, void *user) {
    napi_threadsafe_function tsfn = (napi_threadsafe_function)user;
    if (!tsfn) return;
    webrtc_msg_event *ev = calloc(1, sizeof(*ev));
    if (!ev) return;
    if (len > 0) {
        ev->data = malloc(len);
        if (!ev->data) {
            free(ev);
            return;
        }
        memcpy(ev->data, data, len);
    }
    ev->conn = conn;
    ev->channel_id = channel_id;
    ev->type = type;
    ev->len = len;
    cwist_webrtc_conn_retain(conn);
    if (napi_call_threadsafe_function(tsfn, ev, napi_tsfn_nonblocking) != napi_ok) {
        cwist_webrtc_conn_release(conn);
        free(ev->data);
        free(ev);
    }
}

static void webrtc_on_channel_trampoline(cwist_webrtc_conn *conn, uint16_t channel_id,
                                         const char *label, void *user) {
    napi_threadsafe_function tsfn = (napi_threadsafe_function)user;
    if (!tsfn) return;
    webrtc_channel_event *ev = calloc(1, sizeof(*ev));
    if (!ev) return;
    if (label) {
        size_t len = strlen(label);
        ev->label = malloc(len + 1);
        if (!ev->label) {
            free(ev);
            return;
        }
        memcpy(ev->label, label, len + 1);
    }
    ev->conn = conn;
    ev->channel_id = channel_id;
    cwist_webrtc_conn_retain(conn);
    if (napi_call_threadsafe_function(tsfn, ev, napi_tsfn_nonblocking) != napi_ok) {
        cwist_webrtc_conn_release(conn);
        free(ev->label);
        free(ev);
    }
}

static void webrtc_on_close_trampoline(cwist_webrtc_conn *conn, void *user) {
    napi_threadsafe_function tsfn = (napi_threadsafe_function)user;
    if (!tsfn) return;
    webrtc_close_event *ev = calloc(1, sizeof(*ev));
    if (!ev) return;
    ev->conn = conn;
    cwist_webrtc_conn_retain(conn);
    if (napi_call_threadsafe_function(tsfn, ev, napi_tsfn_nonblocking) != napi_ok) {
        cwist_webrtc_conn_release(conn);
        free(ev);
    }
}

static void webrtc_ctx_release(js_webrtc_ctx *w) {
    if (!w || w->freed) return;
    w->freed = true;
    /* Stop and join the reactor thread before releasing TSFNs so no callback
     * can fire against a released threadsafe function. */
    if (w->ctx) {
        cwist_webrtc_ctx_free(w->ctx);
        w->ctx = NULL;
    }
    if (w->on_message) {
        napi_release_threadsafe_function(w->on_message, napi_tsfn_release);
        w->on_message = NULL;
    }
    if (w->on_channel) {
        napi_release_threadsafe_function(w->on_channel, napi_tsfn_release);
        w->on_channel = NULL;
    }
    if (w->on_close) {
        napi_release_threadsafe_function(w->on_close, napi_tsfn_release);
        w->on_close = NULL;
    }
}

static void webrtc_ctx_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_webrtc_ctx *w = (js_webrtc_ctx *)data;
    webrtc_ctx_release(w);
    free(w);
}

static js_webrtc_ctx *require_webrtc_ctx(napi_env env, napi_value value) {
    js_webrtc_ctx *w = get_handle(env, value, &TAG_WEBRTC_CTX);
    if (!w) return NULL;
    if (w->freed || !w->ctx) {
        throw_error(env, "cwist: WebRTC context is freed");
        return NULL;
    }
    return w;
}

static js_webrtc_conn *require_webrtc_conn(napi_env env, napi_value value) {
    js_webrtc_conn *jc = get_handle(env, value, &TAG_WEBRTC_CONN);
    if (!jc) return NULL;
    if (!jc->conn || jc->js_refs == 0) {
        throw_error(env, "cwist: WebRTC connection is released");
        return NULL;
    }
    return jc;
}

/* webrtcCtxCreate(port) -> handle */
static napi_value webrtc_ctx_create(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle;
    uint32_t port = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    if (napi_get_value_uint32(env, argv[0], &port) != napi_ok || port > UINT16_MAX) {
        napi_throw_range_error(env, NULL, "port must be between 0 and 65535");
        return NULL;
    }
    cwist_webrtc_ctx *raw = cwist_webrtc_ctx_new((uint16_t)port);
    if (!raw) return throw_error(env, "cwist_webrtc_ctx_new failed");
    js_webrtc_ctx *w = calloc(1, sizeof(*w));
    if (!w) {
        cwist_webrtc_ctx_free(raw);
        return throw_error(env, "cwist: out of memory");
    }
    w->ctx = raw;
    if (make_handle(env, w, webrtc_ctx_finalize, &TAG_WEBRTC_CTX, &handle) != napi_ok) {
        webrtc_ctx_release(w);
        free(w);
        return throw_error(env, "cwist: cannot create WebRTC context handle");
    }
    return handle;
}

/* webrtcCtxFree(ctx) */
static napi_value webrtc_ctx_free(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_webrtc_ctx *w = get_handle(env, argv[0], &TAG_WEBRTC_CTX);
    if (!w) return NULL;
    webrtc_ctx_release(w);
    return NULL;
}

/* webrtcCtxPort(ctx) -> number */
static napi_value webrtc_ctx_port(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_webrtc_ctx *w = require_webrtc_ctx(env, argv[0]);
    if (!w) return NULL;
    NAPI_OK(env, napi_create_uint32(env, cwist_webrtc_ctx_port(w->ctx), &out));
    return out;
}

/* webrtcCtxFingerprint(ctx) -> string | null */
static napi_value webrtc_ctx_fingerprint(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_webrtc_ctx *w = require_webrtc_ctx(env, argv[0]);
    if (!w) return NULL;
    const char *fp = cwist_webrtc_ctx_fingerprint(w->ctx);
    if (!fp) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    NAPI_OK(env, napi_create_string_utf8(env, fp, NAPI_AUTO_LENGTH, &out));
    return out;
}

/* webrtcCtxConnectionCount(ctx) -> number */
static napi_value webrtc_ctx_connection_count(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_webrtc_ctx *w = require_webrtc_ctx(env, argv[0]);
    if (!w) return NULL;
    NAPI_OK(env, napi_create_int32(env, cwist_webrtc_ctx_connection_count(w->ctx), &out));
    return out;
}

static bool create_webrtc_tsfn(napi_env env, napi_value cb_val, const char *name,
                               napi_threadsafe_function_call_js call_js,
                               napi_threadsafe_function *out) {
    *out = NULL;
    if (is_null_or_undef(env, cb_val)) return true;
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, cb_val, &type) != napi_ok || type != napi_function) {
        napi_throw_type_error(env, NULL, "handler must be a function or null");
        return false;
    }
    napi_value resource_name;
    if (napi_create_string_utf8(env, name, NAPI_AUTO_LENGTH, &resource_name) != napi_ok ||
        napi_create_threadsafe_function(env, cb_val, NULL, resource_name, 0, 1, NULL, NULL, NULL,
                                        call_js, out) != napi_ok) {
        throw_error(env, "cwist: cannot create threadsafe function");
        return false;
    }
    return true;
}

/* webrtcCtxSetMessageHandler(ctx, cbOrNull) */
static napi_value webrtc_ctx_set_message_handler(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_webrtc_ctx *w = require_webrtc_ctx(env, argv[0]);
    if (!w) return NULL;
    if (w->offer_started) {
        return throw_error(env, "cwist: WebRTC handlers must be set before handleOffer");
    }
    napi_threadsafe_function tsfn = NULL;
    if (!create_webrtc_tsfn(env, argv[1], "cwist_webrtc_message", call_js_webrtc_message, &tsfn)) {
        return NULL;
    }
    cwist_webrtc_ctx_set_message_handler(w->ctx, tsfn ? webrtc_on_message_trampoline : NULL, tsfn);
    if (w->on_message) napi_release_threadsafe_function(w->on_message, napi_tsfn_release);
    w->on_message = tsfn;
    return NULL;
}

/* webrtcCtxSetChannelHandler(ctx, cbOrNull) */
static napi_value webrtc_ctx_set_channel_handler(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_webrtc_ctx *w = require_webrtc_ctx(env, argv[0]);
    if (!w) return NULL;
    if (w->offer_started) {
        return throw_error(env, "cwist: WebRTC handlers must be set before handleOffer");
    }
    napi_threadsafe_function tsfn = NULL;
    if (!create_webrtc_tsfn(env, argv[1], "cwist_webrtc_channel", call_js_webrtc_channel, &tsfn)) {
        return NULL;
    }
    cwist_webrtc_ctx_set_channel_handler(w->ctx, tsfn ? webrtc_on_channel_trampoline : NULL, tsfn);
    if (w->on_channel) napi_release_threadsafe_function(w->on_channel, napi_tsfn_release);
    w->on_channel = tsfn;
    return NULL;
}

/* webrtcCtxSetCloseHandler(ctx, cbOrNull) */
static napi_value webrtc_ctx_set_close_handler(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_webrtc_ctx *w = require_webrtc_ctx(env, argv[0]);
    if (!w) return NULL;
    if (w->offer_started) {
        return throw_error(env, "cwist: WebRTC handlers must be set before handleOffer");
    }
    napi_threadsafe_function tsfn = NULL;
    if (!create_webrtc_tsfn(env, argv[1], "cwist_webrtc_close", call_js_webrtc_close, &tsfn)) {
        return NULL;
    }
    cwist_webrtc_ctx_set_close_handler(w->ctx, tsfn ? webrtc_on_close_trampoline : NULL, tsfn);
    if (w->on_close) napi_release_threadsafe_function(w->on_close, napi_tsfn_release);
    w->on_close = tsfn;
    return NULL;
}

/* webrtcHandleOffer(ctx, sdpOffer) -> string */
static napi_value webrtc_handle_offer(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_webrtc_ctx *w = require_webrtc_ctx(env, argv[0]);
    char *offer = w ? get_text(env, argv[1]) : NULL;
    if (!offer) return NULL;
    const size_t answer_cap = 65536;
    char *answer = malloc(answer_cap);
    if (!answer) {
        free(offer);
        return throw_error(env, "cwist: out of memory");
    }
    answer[0] = '\0';
    w->offer_started = true;
    int rc = cwist_webrtc_handle_offer(w->ctx, offer, answer, answer_cap);
    free(offer);
    if (rc != 0) {
        free(answer);
        return throw_error(env, "cwist_webrtc_handle_offer failed");
    }
    napi_status st = napi_create_string_utf8(env, answer, NAPI_AUTO_LENGTH, &out);
    free(answer);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create SDP answer string");
    return out;
}

/* webrtcConnSend(conn, channelId, data, type) -> number */
static napi_value webrtc_conn_send(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    uint32_t channel_id = 0;
    int32_t type = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_webrtc_conn *jc = require_webrtc_conn(env, argv[0]);
    if (!jc) return NULL;
    if (napi_get_value_uint32(env, argv[1], &channel_id) != napi_ok || channel_id > UINT16_MAX) {
        napi_throw_range_error(env, NULL, "channelId must be between 0 and 65535");
        return NULL;
    }
    NAPI_OK(env, napi_get_value_int32(env, argv[3], &type));
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[2], &owned, &ptr, &len)) return NULL;
    int rc = cwist_webrtc_conn_send(jc->conn, (uint16_t)channel_id, (const uint8_t *)ptr, len,
                                    (cwist_webrtc_data_type)type);
    free(owned);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

/* webrtcConnBufferedAmount(conn) -> number */
static napi_value webrtc_conn_buffered_amount(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_webrtc_conn *jc = require_webrtc_conn(env, argv[0]);
    if (!jc) return NULL;
    NAPI_OK(env, napi_create_double(env, (double)cwist_webrtc_conn_buffered_amount(jc->conn), &out));
    return out;
}

/* webrtcConnRetain(conn) */
static napi_value webrtc_conn_retain(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_webrtc_conn *jc = require_webrtc_conn(env, argv[0]);
    if (!jc) return NULL;
    cwist_webrtc_conn_retain(jc->conn);
    jc->js_refs++;
    return NULL;
}

/* webrtcConnRelease(conn) */
static napi_value webrtc_conn_release(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_webrtc_conn *jc = get_handle(env, argv[0], &TAG_WEBRTC_CONN);
    if (!jc) return NULL;
    if (jc->conn && jc->js_refs > 0) {
        jc->js_refs--;
        cwist_webrtc_conn_release(jc->conn);
        if (jc->js_refs == 0) jc->conn = NULL;
    }
    return NULL;
}

/* webrtcConnClose(conn) */
static napi_value webrtc_conn_close(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_webrtc_conn *jc = require_webrtc_conn(env, argv[0]);
    if (!jc) return NULL;
    cwist_webrtc_conn_close(jc->conn);
    return NULL;
}

/* --- livemsg runtime (built-in echo handlers) ----------------------------- */

typedef struct livemsg_raw_copy {
    size_t len;
} livemsg_raw_copy;

typedef struct js_livemsg {
    cwist_livemsg_ctx *ctx;
    cwist_livemsg_codec_t codec;
} js_livemsg;

static int livemsg_echo_process(cwist_livemsg_peer *peer, const void *msg, size_t len,
                                void **result, void *user_data) {
    js_livemsg *lm = (js_livemsg *)user_data;
    if (!lm || !result) return CWIST_LIVEMSG_NO_REPLY;
    if (lm->codec == CWIST_LIVEMSG_CODEC_JSON) {
        *result = (void *)msg;
        return msg ? CWIST_LIVEMSG_OK : CWIST_LIVEMSG_NO_REPLY;
    }
    livemsg_raw_copy *copy = (livemsg_raw_copy *)cwist_livemsg_alloc(peer, sizeof(*copy) + len);
    if (!copy) return CWIST_LIVEMSG_NO_REPLY;
    copy->len = len;
    if (len > 0 && msg) memcpy((unsigned char *)(copy + 1), msg, len);
    *result = copy;
    return CWIST_LIVEMSG_OK;
}

static int livemsg_echo_respond(cwist_livemsg_peer *peer, void *result, cwist_livemsg_reply *reply,
                                void *user_data) {
    (void)peer;
    js_livemsg *lm = (js_livemsg *)user_data;
    if (!lm || !result || !reply) return CWIST_LIVEMSG_NO_REPLY;
    if (lm->codec == CWIST_LIVEMSG_CODEC_JSON) {
        return cwist_livemsg_reply_set_json(reply, (cJSON *)result) == 0 ? CWIST_LIVEMSG_OK
                                                                         : CWIST_LIVEMSG_NO_REPLY;
    }
    livemsg_raw_copy *copy = (livemsg_raw_copy *)result;
    return cwist_livemsg_reply_write(reply, (const unsigned char *)(copy + 1), copy->len) == 0
               ? CWIST_LIVEMSG_OK
               : CWIST_LIVEMSG_NO_REPLY;
}

static void livemsg_release(js_livemsg *lm) {
    if (!lm || !lm->ctx) return;
    cwist_livemsg_destroy(lm->ctx);
    lm->ctx = NULL;
}

static void livemsg_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_livemsg *lm = (js_livemsg *)data;
    livemsg_release(lm);
    free(lm);
}

static js_livemsg *require_livemsg(napi_env env, napi_value value) {
    js_livemsg *lm = get_handle(env, value, &TAG_LIVEMSG);
    if (!lm) return NULL;
    if (!lm->ctx) {
        throw_error(env, "cwist: livemsg runtime is destroyed");
        return NULL;
    }
    return lm;
}

/* livemsgCreate(options) -> handle */
static napi_value livemsg_create(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle;
    if (!get_args(env, info, 1, argv)) return NULL;
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, argv[0], &type) != napi_ok || type != napi_object) {
        napi_throw_type_error(env, NULL, "options must be an object");
        return NULL;
    }
    int32_t transport = (int32_t)CWIST_LIVEMSG_TRANSPORT_WEBRTC;
    int32_t codec = (int32_t)CWIST_LIVEMSG_CODEC_RAW;
    int32_t port = 0;
    int32_t udp_port = 0;
    char *ws_path = NULL;
    char *signaling_path = NULL;
    if (!get_named_int32(env, argv[0], "transport", (int32_t)CWIST_LIVEMSG_TRANSPORT_WEBRTC,
                         &transport) ||
        !get_named_int32(env, argv[0], "codec", (int32_t)CWIST_LIVEMSG_CODEC_RAW, &codec) ||
        !get_named_int32(env, argv[0], "port", 0, &port) ||
        !get_named_int32(env, argv[0], "udpPort", 0, &udp_port) ||
        !get_named_optional_text(env, argv[0], "wsPath", &ws_path) ||
        !get_named_optional_text(env, argv[0], "signalingPath", &signaling_path)) {
        free(ws_path);
        free(signaling_path);
        return NULL;
    }
    if (port < 0 || port > UINT16_MAX || udp_port < 0 || udp_port > UINT16_MAX) {
        free(ws_path);
        free(signaling_path);
        napi_throw_range_error(env, NULL, "ports must be between 0 and 65535");
        return NULL;
    }
    js_livemsg *lm = calloc(1, sizeof(*lm));
    if (!lm) {
        free(ws_path);
        free(signaling_path);
        return throw_error(env, "cwist: out of memory");
    }
    lm->codec = (cwist_livemsg_codec_t)codec;
    cwist_livemsg_config cfg;
    cwist_livemsg_config_init(&cfg, (uint32_t)transport);
    cfg.codec = lm->codec;
    if (port > 0) cfg.port = (uint16_t)port;
    cfg.udp_port = (uint16_t)udp_port;
    if (ws_path) cfg.ws_path = ws_path;
    cfg.signaling_path = signaling_path;
    cfg.process = livemsg_echo_process;
    cfg.respond = livemsg_echo_respond;
    cfg.user_data = lm;
    lm->ctx = cwist_livemsg_create(&cfg);
    free(ws_path);
    free(signaling_path);
    if (!lm->ctx) {
        free(lm);
        return throw_error(env, "cwist_livemsg_create failed");
    }
    if (make_handle(env, lm, livemsg_finalize, &TAG_LIVEMSG, &handle) != napi_ok) {
        livemsg_release(lm);
        free(lm);
        return throw_error(env, "cwist: cannot create livemsg handle");
    }
    return handle;
}

/* livemsgWebrtcOffer(handle, offerSdp) -> string */
static napi_value livemsg_webrtc_offer(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_livemsg *lm = require_livemsg(env, argv[0]);
    char *offer = lm ? get_text(env, argv[1]) : NULL;
    if (!offer) return NULL;
    char *answer = NULL;
    int rc = cwist_livemsg_webrtc_offer(lm->ctx, offer, &answer);
    free(offer);
    if (rc < 0 || !answer) {
        cwist_free(answer);
        return throw_error(env, "cwist_livemsg_webrtc_offer failed");
    }
    napi_status st = napi_create_string_utf8(env, answer, NAPI_AUTO_LENGTH, &out);
    cwist_free(answer);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create SDP answer string");
    return out;
}

/* livemsgDestroy(handle) */
static napi_value livemsg_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_livemsg *lm = get_handle(env, argv[0], &TAG_LIVEMSG);
    if (!lm) return NULL;
    livemsg_release(lm);
    return NULL;
}

/* --- Registration --------------------------------------------------------- */

bool register_realtime(napi_env env, napi_value exports) {
    const napi_property_descriptor functions[] = {
        /* WebSocket */
        {"websocketUpgradeResponse", NULL, websocket_upgrade_response, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"websocketUpgrade", NULL, websocket_upgrade, NULL, NULL, NULL, napi_enumerable, NULL},
        {"websocketRequest", NULL, websocket_request, NULL, NULL, NULL, napi_enumerable, NULL},
        {"websocketSend", NULL, websocket_send, NULL, NULL, NULL, napi_enumerable, NULL},
        {"websocketSendFragments", NULL, websocket_send_fragments, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"websocketSendSequenced", NULL, websocket_send_sequenced, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"websocketReceive", NULL, websocket_receive, NULL, NULL, NULL, napi_enumerable, NULL},
        {"websocketReceiveSequenced", NULL, websocket_receive_sequenced, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"websocketClose", NULL, websocket_close, NULL, NULL, NULL, napi_enumerable, NULL},
        {"websocketDestroy", NULL, websocket_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        /* SSE response builder */
        {"sseResponseCreate", NULL, sse_response_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sseResponseEvent", NULL, sse_response_event, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sseResponseComment", NULL, sse_response_comment, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sseResponseWrite", NULL, sse_response_write, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sseResponseToObject", NULL, sse_response_to_object, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"sseResponseDestroy", NULL, sse_response_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        /* GraphQL */
        {"graphqlEventSourceCreate", NULL, graphql_event_source_create, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"graphqlEventSourceAddTopic", NULL, graphql_event_source_add_topic, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"graphqlEventSourceDestroy", NULL, graphql_event_source_destroy, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"graphqlParseSubscription", NULL, graphql_parse_subscription, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"graphqlPublish", NULL, graphql_publish, NULL, NULL, NULL, napi_enumerable, NULL},
        {"graphqlServe", NULL, graphql_serve, NULL, NULL, NULL, napi_enumerable, NULL},
        {"graphqlWsCreate", NULL, graphql_ws_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"graphqlWsDestroy", NULL, graphql_ws_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"graphqlWsSetMaxOperations", NULL, graphql_ws_set_max_operations, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"graphqlWsAddSubscription", NULL, graphql_ws_add_subscription, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"graphqlWsUpgradeResponse", NULL, graphql_ws_upgrade_response, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"graphqlWsUpgrade", NULL, graphql_ws_upgrade, NULL, NULL, NULL, napi_enumerable, NULL},
        /* gRPC framing, decoder, metadata, responses */
        {"grpcEncodeMessage", NULL, grpc_encode_message, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcDecodeMessage", NULL, grpc_decode_message, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcDecodeNextMessage", NULL, grpc_decode_next_message, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"grpcDecoderCreate", NULL, grpc_decoder_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcDecoderFeed", NULL, grpc_decoder_feed, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcDecoderDestroy", NULL, grpc_decoder_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcParseTimeout", NULL, grpc_parse_timeout, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcMetadataGet", NULL, grpc_metadata_get, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcMetadataGetBinary", NULL, grpc_metadata_get_binary, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"grpcBuildResponse", NULL, grpc_build_response, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcBuildError", NULL, grpc_build_error, NULL, NULL, NULL, napi_enumerable, NULL},
        /* gRPC client & call */
        {"grpcClientConnect", NULL, grpc_client_connect, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcClientClose", NULL, grpc_client_close, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcClientDead", NULL, grpc_client_dead, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcCallStart", NULL, grpc_call_start, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcCallAwaitHeaders", NULL, grpc_call_await_headers, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"grpcCallCommitted", NULL, grpc_call_committed, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcCallRefused", NULL, grpc_call_refused, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcCallRetryPushbackMs", NULL, grpc_call_retry_pushback_ms, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"grpcCallStatus", NULL, grpc_call_status, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcCallRecv", NULL, grpc_call_recv, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcCallFinish", NULL, grpc_call_finish, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcCallCancel", NULL, grpc_call_cancel, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcCallDestroy", NULL, grpc_call_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        /* gRPC channel & channel call */
        {"grpcChannelConnect", NULL, grpc_channel_connect, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcChannelClose", NULL, grpc_channel_close, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcChannelGetState", NULL, grpc_channel_get_state, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"grpcChannelApplyServiceConfigJson", NULL, grpc_channel_apply_service_config_json, NULL,
         NULL, NULL, napi_enumerable, NULL},
        {"grpcChannelCallStart", NULL, grpc_channel_call_start, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"grpcChannelCallRecv", NULL, grpc_channel_call_recv, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"grpcChannelCallFinish", NULL, grpc_channel_call_finish, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"grpcChannelCallCancel", NULL, grpc_channel_call_cancel, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"grpcChannelCallAttempts", NULL, grpc_channel_call_attempts, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"grpcChannelCallDestroy", NULL, grpc_channel_call_destroy, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"grpcChannelUnary", NULL, grpc_channel_unary, NULL, NULL, NULL, napi_enumerable, NULL},
        /* Protobuf wire writer & reader */
        {"pbWriterCreate", NULL, pb_writer_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbWriterFree", NULL, pb_writer_free, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbWriterReserve", NULL, pb_writer_reserve, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbWriterToBuffer", NULL, pb_writer_to_buffer, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbWriteVarint", NULL, pb_write_varint, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbWriteKey", NULL, pb_write_key, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbWriteRaw32", NULL, pb_write_raw32, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbWriteRaw64", NULL, pb_write_raw64, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbWriteUint64Field", NULL, pb_write_uint64_field, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"pbWriteInt64Field", NULL, pb_write_int64_field, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbWriteBoolField", NULL, pb_write_bool_field, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbWriteFixed32Field", NULL, pb_write_fixed32_field, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"pbWriteFixed64Field", NULL, pb_write_fixed64_field, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"pbWriteFloatField", NULL, pb_write_float_field, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbWriteDoubleField", NULL, pb_write_double_field, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"pbWriteBytesField", NULL, pb_write_bytes_field, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbWriteStringField", NULL, pb_write_string_field, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"pbReaderCreate", NULL, pb_reader_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbReaderClose", NULL, pb_reader_close, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbReaderReadVarint", NULL, pb_reader_read_varint, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"pbReaderReadField", NULL, pb_reader_read_field, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbReaderSkipField", NULL, pb_reader_skip_field, NULL, NULL, NULL, napi_enumerable, NULL},
        /* WebRTC DataChannel */
        {"webrtcCtxCreate", NULL, webrtc_ctx_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"webrtcCtxFree", NULL, webrtc_ctx_free, NULL, NULL, NULL, napi_enumerable, NULL},
        {"webrtcCtxPort", NULL, webrtc_ctx_port, NULL, NULL, NULL, napi_enumerable, NULL},
        {"webrtcCtxFingerprint", NULL, webrtc_ctx_fingerprint, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"webrtcCtxConnectionCount", NULL, webrtc_ctx_connection_count, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"webrtcCtxSetMessageHandler", NULL, webrtc_ctx_set_message_handler, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"webrtcCtxSetChannelHandler", NULL, webrtc_ctx_set_channel_handler, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"webrtcCtxSetCloseHandler", NULL, webrtc_ctx_set_close_handler, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"webrtcHandleOffer", NULL, webrtc_handle_offer, NULL, NULL, NULL, napi_enumerable, NULL},
        {"webrtcConnSend", NULL, webrtc_conn_send, NULL, NULL, NULL, napi_enumerable, NULL},
        {"webrtcConnBufferedAmount", NULL, webrtc_conn_buffered_amount, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"webrtcConnRetain", NULL, webrtc_conn_retain, NULL, NULL, NULL, napi_enumerable, NULL},
        {"webrtcConnRelease", NULL, webrtc_conn_release, NULL, NULL, NULL, napi_enumerable, NULL},
        {"webrtcConnClose", NULL, webrtc_conn_close, NULL, NULL, NULL, napi_enumerable, NULL},
        /* livemsg runtime */
        {"livemsgCreate", NULL, livemsg_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"livemsgWebrtcOffer", NULL, livemsg_webrtc_offer, NULL, NULL, NULL, napi_enumerable, NULL},
        {"livemsgDestroy", NULL, livemsg_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
    };
    return define_functions(env, exports, functions, sizeof(functions) / sizeof(functions[0]));
}
