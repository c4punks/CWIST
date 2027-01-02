/**
 * @file client.c
 * @brief HTTP client, multipart parser, query parser, and reverse proxy rules.
 */
#include "util.h"

static const napi_type_tag TAG_HTTP_CLIENT = {0x2e90adeaa90ce40eULL, 0xa018dbcbfabb9347ULL};

static bool get_buffer(napi_env env, napi_value value, const uint8_t **data, size_t *len) {
    bool is_buf = false;
    if (napi_is_buffer(env, value, &is_buf) != napi_ok || !is_buf) {
        napi_throw_type_error(env, NULL, "expected a Buffer");
        return false;
    }
    void *ptr = NULL;
    size_t n = 0;
    if (napi_get_buffer_info(env, value, &ptr, &n) != napi_ok) {
        throw_error(env, "cwist: cannot read a Buffer argument");
        return false;
    }
    static const uint8_t empty = 0;
    *data = (ptr && n > 0) ? (const uint8_t *)ptr : &empty;
    *len = n;
    return true;
}

typedef struct js_http_client {
    cwist_http_client *client;
} js_http_client;

static void client_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_http_client *c = (js_http_client *)data;
    if (c->client) {
        cwist_http_client_destroy(c->client);
        c->client = NULL;
    }
    free(c);
}

static cwist_http_client *require_client(napi_env env, napi_value value) {
    js_http_client *c = get_handle(env, value, &TAG_HTTP_CLIENT);
    if (!c) return NULL;
    if (!c->client) {
        throw_error(env, "cwist: HttpClient is closed");
        return NULL;
    }
    return c->client;
}

cwist_http_client *unwrap_http_client(napi_env env, napi_value value) {
    return require_client(env, value);
}

/* --- HTTP Client ---------------------------------------------------------- */

/* httpClientCreate() -> handle */
static napi_value http_client_create(napi_env env, napi_callback_info info) {
    (void)info;
    js_http_client *c = malloc(sizeof(*c));
    cwist_http_client *raw = c ? cwist_http_client_create() : NULL;
    if (!c || !raw) {
        free(c);
        return throw_error(env, "cwist_http_client_create failed");
    }
    c->client = raw;
    napi_value handle;
    if (make_handle(env, c, client_finalize, &TAG_HTTP_CLIENT, &handle) != napi_ok) {
        cwist_http_client_destroy(raw);
        free(c);
        return throw_error(env, "cwist: cannot create HttpClient handle");
    }
    return handle;
}

/* httpClientDestroy(handle) -> undefined */
static napi_value http_client_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_client *c = get_handle(env, argv[0], &TAG_HTTP_CLIENT);
    if (!c) return NULL;
    if (c->client) {
        cwist_http_client_destroy(c->client);
        c->client = NULL;
    }
    return NULL;
}

/* httpClientSetTimeout(handle, timeoutMs) -> undefined */
static napi_value http_client_set_timeout(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t timeout_ms = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_http_client *client = require_client(env, argv[0]);
    if (!client) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &timeout_ms));
    cwist_http_client_set_timeout_ms(client, timeout_ms);
    return NULL;
}

/* httpClientSetConnectTimeout(handle, timeoutMs) -> undefined */
static napi_value http_client_set_connect_timeout(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int64_t timeout_ms = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_http_client *client = require_client(env, argv[0]);
    if (!client) return NULL;
    NAPI_OK(env, napi_get_value_int64(env, argv[1], &timeout_ms));
    cwist_http_client_set_connect_timeout_ms(client, (long)timeout_ms);
    return NULL;
}

/* httpClientSetFollowRedirects(handle, follow) -> undefined */
static napi_value http_client_set_follow_redirects(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    bool follow = true;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_http_client *client = require_client(env, argv[0]);
    if (!client) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &follow));
    cwist_http_client_set_follow_redirects(client, follow ? 1 : 0);
    return NULL;
}

/* httpClientEnableAltsvc(handle, enabled) -> undefined */
static napi_value http_client_enable_altsvc(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    bool enabled = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_http_client *client = require_client(env, argv[0]);
    if (!client) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &enabled));
    cwist_http_client_enable_altsvc(client, enabled ? 1 : 0);
    return NULL;
}

/* httpClientSetAltsvcDb(handle, pathOrEmpty) -> undefined */
static napi_value http_client_set_altsvc_db(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_http_client *client = require_client(env, argv[0]);
    if (!client) return NULL;
    char *path = get_text(env, argv[1]);
    if (!path) return NULL;
    cwist_http_client_set_altsvc_db(client, path[0] ? path : NULL);
    free(path);
    return NULL;
}

/* httpClientSetPoolSize(handle, maxConns) -> boolean */
static napi_value http_client_set_pool_size(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    uint32_t max_conns = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_http_client *client = require_client(env, argv[0]);
    if (!client) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &max_conns));
    int rc = cwist_http_client_set_pool_size(client, max_conns);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

/* httpClientGetPoolSize(handle) -> number */
static napi_value http_client_get_pool_size(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_http_client *client = require_client(env, argv[0]);
    if (!client) return NULL;
    NAPI_OK(env, napi_create_uint32(env, (uint32_t)cwist_http_client_get_pool_size(client), &out));
    return out;
}

/* httpClientSetProxy(handle, proxyUrlOrEmpty) -> boolean */
static napi_value http_client_set_proxy(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_http_client *client = require_client(env, argv[0]);
    if (!client) return NULL;
    char *proxy = get_text(env, argv[1]);
    if (!proxy) return NULL;
    bool failed = take_error(cwist_http_client_set_proxy(client, proxy[0] ? proxy : NULL));
    free(proxy);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

/* httpClientSetCaBundle(handle, pathOrEmpty) -> undefined */
static napi_value http_client_set_ca_bundle(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_http_client *client = require_client(env, argv[0]);
    if (!client) return NULL;
    char *path = get_text(env, argv[1]);
    if (!path) return NULL;
    cwist_http_client_set_ca_bundle(client, path[0] ? path : NULL);
    free(path);
    return NULL;
}

/* httpClientSetClientCert(handle, certPathOrNull, keyPathOrNull) -> boolean */
static napi_value http_client_set_client_cert(napi_env env, napi_callback_info info) {
    napi_value argv[3], out = NULL;
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_http_client *client = require_client(env, argv[0]);
    if (!client) return NULL;
    napi_valuetype ct = napi_undefined, kt = napi_undefined;
    if (napi_typeof(env, argv[1], &ct) != napi_ok || napi_typeof(env, argv[2], &kt) != napi_ok) {
        return throw_error(env, "cwist: cannot inspect client certificate arguments");
    }
    char *cert_path = NULL;
    char *key_path = NULL;
    if (ct != napi_null && ct != napi_undefined) {
        cert_path = get_text(env, argv[1]);
        if (!cert_path) return NULL;
    }
    if (kt != napi_null && kt != napi_undefined) {
        key_path = get_text(env, argv[2]);
        if (!key_path) {
            free(cert_path);
            return NULL;
        }
    }
    bool failed = take_error(cwist_http_client_set_client_cert(
        client, (cert_path && cert_path[0]) ? cert_path : NULL,
        (key_path && key_path[0]) ? key_path : NULL));
    free(key_path);
    free(cert_path);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

/* httpClientSetFileRoot(handle, rootDirOrEmpty) -> boolean */
static napi_value http_client_set_file_root(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_http_client *client = require_client(env, argv[0]);
    if (!client) return NULL;
    char *root = get_text(env, argv[1]);
    if (!root) return NULL;
    int rc = cwist_http_client_set_file_root(client, root[0] ? root : NULL);
    free(root);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

/* httpClientRequest(handle, url, method, headerPairs, bodyBufOrNull)
 *   -> { status, headers: [name, value, ...], body: Buffer } */
static napi_value http_client_request(napi_env env, napi_callback_info info) {
    napi_value argv[5], out = NULL;
    if (!get_args(env, info, 5, argv)) return NULL;
    cwist_http_client *client = require_client(env, argv[0]);
    if (!client) return NULL;
    char *url = get_text(env, argv[1]);
    char *method_str = url ? get_string(env, argv[2], true) : NULL;
    if (!method_str) {
        free(url);
        return NULL;
    }

    cwist_http_header_node *req_headers = NULL;
    uint32_t pair_len = 0;
    if (napi_get_array_length(env, argv[3], &pair_len) != napi_ok || (pair_len % 2) != 0) {
        free(method_str);
        free(url);
        return throw_error(env, "cwist: headers must be an even-length [name, value, ...] array");
    }
    for (uint32_t i = 0; i < pair_len; i += 2) {
        napi_value vk, vv;
        if (napi_get_element(env, argv[3], i, &vk) != napi_ok ||
            napi_get_element(env, argv[3], i + 1, &vv) != napi_ok) {
            cwist_http_header_free_all(req_headers);
            free(method_str);
            free(url);
            return throw_error(env, "cwist: cannot read request headers");
        }
        char *k = get_text(env, vk);
        char *v = k ? get_text(env, vv) : NULL;
        if (!v) {
            free(k);
            cwist_http_header_free_all(req_headers);
            free(method_str);
            free(url);
            return NULL;
        }
        bool bad = take_error(cwist_http_header_add(&req_headers, k, v));
        free(v);
        free(k);
        if (bad) {
            cwist_http_header_free_all(req_headers);
            free(method_str);
            free(url);
            return throw_error(env, "cwist_http_header_add rejected header");
        }
    }

    napi_valuetype body_type = napi_undefined;
    const uint8_t *body_data = NULL;
    size_t body_len = 0;
    if (napi_typeof(env, argv[4], &body_type) != napi_ok) {
        cwist_http_header_free_all(req_headers);
        free(method_str);
        free(url);
        return throw_error(env, "cwist: cannot inspect body argument");
    }
    if (body_type != napi_null && body_type != napi_undefined) {
        if (!get_buffer(env, argv[4], &body_data, &body_len)) {
            cwist_http_header_free_all(req_headers);
            free(method_str);
            free(url);
            return NULL;
        }
    }

    cwist_http_response *res = NULL;
    cwist_http_method_t method = cwist_http_string_to_method(method_str);
    bool failed = take_error(cwist_http_client_request(
        client, url, method, req_headers,
        body_len > 0 ? (const char *)body_data : NULL, body_len, &res));
    cwist_http_header_free_all(req_headers);
    free(method_str);
    free(url);

    if (failed || !res) {
        cwist_http_response_destroy(res);
        return throw_error(env, "cwist_http_client_request failed");
    }

    napi_value v_status, v_headers, v_body;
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
    cwist_http_response_destroy(res);
    if (!ok) return throw_error(env, "cwist: cannot build HTTP response object");
    return out;
}

/* --- Multipart ------------------------------------------------------------ */

/* multipartExtractBoundary(contentType) -> string | null */
static napi_value multipart_extract_boundary(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *ct = get_text(env, argv[0]);
    if (!ct) return NULL;
    char *boundary = cwist_multipart_extract_boundary(ct);
    free(ct);
    if (boundary) {
        napi_status st = napi_create_string_utf8(env, boundary, NAPI_AUTO_LENGTH, &out);
        cwist_free(boundary);
        if (st != napi_ok) return throw_error(env, "cwist: cannot create boundary string");
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

/* multipartParse(bodyBuf, boundary) -> [{ name, filename, contentType, data }] | null */
static napi_value multipart_parse(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    const uint8_t *body = NULL;
    size_t body_len = 0;
    if (!get_args(env, info, 2, argv) || !get_buffer(env, argv[0], &body, &body_len)) return NULL;
    char *boundary = get_text(env, argv[1]);
    if (!boundary) return NULL;
    cwist_multipart_result *res = cwist_multipart_parse((const char *)body, body_len, boundary);
    free(boundary);
    if (!res) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    bool ok = napi_create_array(env, &out) == napi_ok;
    uint32_t idx = 0;
    for (cwist_multipart_field *f = res->fields; ok && f; f = f->next) {
        napi_value obj, v_name, v_file, v_ct, v_data;
        ok = napi_create_object(env, &obj) == napi_ok &&
             napi_create_string_utf8(env, f->name ? f->name : "", NAPI_AUTO_LENGTH, &v_name) ==
                 napi_ok &&
             (f->filename
                  ? napi_create_string_utf8(env, f->filename, NAPI_AUTO_LENGTH, &v_file)
                  : napi_get_null(env, &v_file)) == napi_ok &&
             (f->content_type
                  ? napi_create_string_utf8(env, f->content_type, NAPI_AUTO_LENGTH, &v_ct)
                  : napi_get_null(env, &v_ct)) == napi_ok &&
             napi_create_buffer_copy(env, f->data_len, f->data_len > 0 ? f->data : "", NULL,
                                     &v_data) == napi_ok &&
             napi_set_named_property(env, obj, "name", v_name) == napi_ok &&
             napi_set_named_property(env, obj, "filename", v_file) == napi_ok &&
             napi_set_named_property(env, obj, "contentType", v_ct) == napi_ok &&
             napi_set_named_property(env, obj, "data", v_data) == napi_ok &&
             napi_set_element(env, out, idx++, obj) == napi_ok;
    }
    cwist_multipart_result_destroy(res);
    if (!ok) return throw_error(env, "cwist: cannot build multipart result");
    return out;
}

/* --- Query ---------------------------------------------------------------- */

typedef struct query_pair_list {
    napi_env env;
    napi_value array;
    uint32_t count;
    bool failed;
} query_pair_list;

static void add_query_pair(const char *key, const char *value, void *ctx) {
    query_pair_list *list = (query_pair_list *)ctx;
    const char *text[] = {key ? key : "", value ? value : ""};
    for (size_t i = 0; i < 2 && !list->failed; i++) {
        napi_value item;
        list->failed =
            napi_create_string_utf8(list->env, text[i], NAPI_AUTO_LENGTH, &item) != napi_ok ||
            napi_set_element(list->env, list->array, list->count++, item) != napi_ok;
    }
}

/* queryParse(rawQuery) -> [key, value, ...] */
static napi_value query_parse(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    query_pair_list list = {.env = env};
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_create_array(env, &list.array));
    char *raw = get_text(env, argv[0]);
    if (!raw) return NULL;
    cwist_query_map *map = cwist_query_map_create();
    int rc = map ? cwist_query_map_parse_checked(map, raw) : -1;
    free(raw);
    if (map && rc == 0) cwist_query_map_foreach(map, add_query_pair, &list);
    cwist_query_map_destroy(map);
    if (!map || rc != 0 || list.failed) return throw_error(env, "cwist: cannot parse query string");
    return list.array;
}

/* --- Proxy ---------------------------------------------------------------- */

/* proxyRoute(origin, originRoute, target, targetRoute) -> boolean */
static napi_value proxy_route(napi_env env, napi_callback_info info) {
    enum { ORIGIN, ORIGIN_ROUTE, TARGET, TARGET_ROUTE, TEXTS };
    napi_value argv[TEXTS], out = NULL;
    char *text[TEXTS] = {0};
    if (!get_args(env, info, TEXTS, argv)) return NULL;
    bool ok = true;
    for (int i = 0; ok && i < TEXTS; i++) {
        text[i] = get_text(env, argv[i]);
        ok = text[i] != NULL;
    }
    if (ok) {
        bool failed = take_error(cwist_proxy_route(text[ORIGIN], text[ORIGIN_ROUTE], text[TARGET],
                                                   text[TARGET_ROUTE]));
        napi_get_boolean(env, !failed, &out);
    }
    for (int i = 0; i < TEXTS; i++) free(text[i]);
    return out;
}

/* proxyRouteAddUpstream(origin, originRoute, target, targetRoute, weight) -> boolean */
static napi_value proxy_route_add_upstream(napi_env env, napi_callback_info info) {
    enum { ORIGIN, ORIGIN_ROUTE, TARGET, TARGET_ROUTE, TEXTS };
    napi_value argv[5], out = NULL;
    char *text[TEXTS] = {0};
    uint32_t weight = 0;
    if (!get_args(env, info, 5, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[4], &weight));
    bool ok = true;
    for (int i = 0; ok && i < TEXTS; i++) {
        text[i] = get_text(env, argv[i]);
        ok = text[i] != NULL;
    }
    if (ok) {
        bool failed = take_error(cwist_proxy_route_add_upstream(
            text[ORIGIN], text[ORIGIN_ROUTE], text[TARGET], text[TARGET_ROUTE], weight));
        napi_get_boolean(env, !failed, &out);
    }
    for (int i = 0; i < TEXTS; i++) free(text[i]);
    return out;
}

/* proxyPortForward(originPort, targetPort) -> boolean */
static napi_value proxy_port_forward(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    uint32_t origin_port = 0, target_port = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[0], &origin_port));
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &target_port));
    if (origin_port > 65535u || target_port > 65535u) {
        napi_throw_range_error(env, NULL, "port must be between 0 and 65535");
        return NULL;
    }
    bool failed = take_error(
        cwist_proxy_port_forward((unsigned short)origin_port, (unsigned short)target_port));
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

/* proxyTcpForward(originPort, targetHost, targetPort) -> boolean */
static napi_value proxy_tcp_forward(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    uint32_t origin_port = 0, target_port = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[0], &origin_port));
    NAPI_OK(env, napi_get_value_uint32(env, argv[2], &target_port));
    if (origin_port > 65535u || target_port > 65535u) {
        napi_throw_range_error(env, NULL, "port must be between 0 and 65535");
        return NULL;
    }
    char *host = get_text(env, argv[1]);
    if (!host) return NULL;
    bool failed = take_error(
        cwist_proxy_tcp_forward((unsigned short)origin_port, host, (unsigned short)target_port));
    free(host);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

/* proxyUdpForward(originPort, targetHost, targetPort) -> boolean */
static napi_value proxy_udp_forward(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    uint32_t origin_port = 0, target_port = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[0], &origin_port));
    NAPI_OK(env, napi_get_value_uint32(env, argv[2], &target_port));
    if (origin_port > 65535u || target_port > 65535u) {
        napi_throw_range_error(env, NULL, "port must be between 0 and 65535");
        return NULL;
    }
    char *host = get_text(env, argv[1]);
    if (!host) return NULL;
    bool failed = take_error(
        cwist_proxy_udp_forward((unsigned short)origin_port, host, (unsigned short)target_port));
    free(host);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

/* proxyReset() -> undefined */
static napi_value proxy_reset(napi_env env, napi_callback_info info) {
    (void)env;
    (void)info;
    cwist_proxy_reset();
    return NULL;
}

bool register_client(napi_env env, napi_value exports) {
    const napi_property_descriptor functions[] = {
        {"httpClientCreate", NULL, http_client_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"httpClientDestroy", NULL, http_client_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"httpClientSetTimeout", NULL, http_client_set_timeout, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpClientSetConnectTimeout", NULL, http_client_set_connect_timeout, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpClientSetFollowRedirects", NULL, http_client_set_follow_redirects, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpClientEnableAltsvc", NULL, http_client_enable_altsvc, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpClientSetAltsvcDb", NULL, http_client_set_altsvc_db, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpClientSetPoolSize", NULL, http_client_set_pool_size, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpClientGetPoolSize", NULL, http_client_get_pool_size, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpClientSetProxy", NULL, http_client_set_proxy, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpClientSetCaBundle", NULL, http_client_set_ca_bundle, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpClientSetClientCert", NULL, http_client_set_client_cert, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpClientSetFileRoot", NULL, http_client_set_file_root, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpClientRequest", NULL, http_client_request, NULL, NULL, NULL, napi_enumerable, NULL},
        {"multipartExtractBoundary", NULL, multipart_extract_boundary, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"multipartParse", NULL, multipart_parse, NULL, NULL, NULL, napi_enumerable, NULL},
        {"queryParse", NULL, query_parse, NULL, NULL, NULL, napi_enumerable, NULL},
        {"proxyRoute", NULL, proxy_route, NULL, NULL, NULL, napi_enumerable, NULL},
        {"proxyRouteAddUpstream", NULL, proxy_route_add_upstream, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"proxyPortForward", NULL, proxy_port_forward, NULL, NULL, NULL, napi_enumerable, NULL},
        {"proxyTcpForward", NULL, proxy_tcp_forward, NULL, NULL, NULL, napi_enumerable, NULL},
        {"proxyUdpForward", NULL, proxy_udp_forward, NULL, NULL, NULL, napi_enumerable, NULL},
        {"proxyReset", NULL, proxy_reset, NULL, NULL, NULL, napi_enumerable, NULL},
    };
    return define_functions(env, exports, functions, sizeof(functions) / sizeof(functions[0]));
}
