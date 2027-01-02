/**
 * @file app_realtime.c
 * @brief Server-side realtime, gRPC, WebTransport, live SSE, RDBMS mount, and
 *        in-memory app dispatch bindings.
 *
 * Threading model:
 *   CWIST invokes route, WebSocket, gRPC, SSE, error, and WebTransport
 *   callbacks on reactor or worker threads. JavaScript runs on one thread.
 *   Every callback crossing into JS uses napi_threadsafe_function with
 *   napi_tsfn_nonblocking. No CWIST thread ever touches napi_env or napi_value.
 *
 *   For synchronous C callbacks that must fill a response or keep a C handle
 *   alive until the handler completes (error handler, sync WebSocket, gRPC
 *   unary, gRPC streaming, WebTransport session negotiation), the C thread
 *   waits on a pthread_cond_t. Both env cleanup and TSFN teardown (env == NULL)
 *   mark the bridge dead and broadcast the condvar so no worker thread can hang
 *   during shutdown or GC.
 *
 *   Every handle exposed to JS carries a distinct magic tag and a mutex-guarded
 *   validity flag so operations after close fail cleanly instead of UAF.
 */
#include "util.h"

#include <limits.h>
#include <stdint.h>

/* --- Magic tags for handle validation ------------------------------------- */

#define MAGIC_WS_SYNC_CONN   0x41525753u
#define MAGIC_WS_ASYNC_CONN  0x41525741u
#define MAGIC_SSE_STREAM     0x41525353u
#define MAGIC_GRPC_STREAM    0x41524753u
#define MAGIC_WT_SESSION     0x41525453u
#define MAGIC_WT_STREAM      0x41525444u
#define MAGIC_ERR_REPLY      0x41524552u
#define MAGIC_GRPC_REPLY     0x41524752u
#define MAGIC_WT_REPLY       0x41525452u

/* --- Shared helpers ------------------------------------------------------- */

static bool is_null_or_undef(napi_env env, napi_value value) {
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, value, &type) != napi_ok) return false;
    return type == napi_null || type == napi_undefined;
}

static const napi_type_tag TAG_WS_SYNC_CONN = {0x60f950aa580ace05ULL, 0xbdb2e8143e4a238eULL};
static const napi_type_tag TAG_WS_ASYNC_CONN = {0x5377c270190a3b33ULL, 0x1b769986190fb9b6ULL};
static const napi_type_tag TAG_SSE_STREAM = {0xf0c6af6d5adc6b7fULL, 0x0989e88950451271ULL};
static const napi_type_tag TAG_GRPC_STREAM = {0x033cad570a6ec95bULL, 0x53847b6cc1a93c68ULL};
static const napi_type_tag TAG_WT_SESSION = {0xe0a97075c3c5b44fULL, 0x6d6ff62a4a15406fULL};
static const napi_type_tag TAG_WT_STREAM = {0x49fa70c0eb9022a1ULL, 0x4cce1daf39881316ULL};
static const napi_type_tag TAG_ERR_REPLY = {0xfb58e26a2f794895ULL, 0xeb1857d878a93982ULL};
static const napi_type_tag TAG_GRPC_REPLY = {0xbf2b6372bd69e15bULL, 0xe96ed35c264ba733ULL};
static const napi_type_tag TAG_WT_REPLY = {0x1ff053016c661ee5ULL, 0x674e357f4cd99ed6ULL};

static const napi_type_tag *tag_for_magic(uint32_t magic) {
    switch (magic) {
        case MAGIC_WS_SYNC_CONN: return &TAG_WS_SYNC_CONN;
        case MAGIC_WS_ASYNC_CONN: return &TAG_WS_ASYNC_CONN;
        case MAGIC_SSE_STREAM: return &TAG_SSE_STREAM;
        case MAGIC_GRPC_STREAM: return &TAG_GRPC_STREAM;
        case MAGIC_WT_SESSION: return &TAG_WT_SESSION;
        case MAGIC_WT_STREAM: return &TAG_WT_STREAM;
        case MAGIC_ERR_REPLY: return &TAG_ERR_REPLY;
        case MAGIC_GRPC_REPLY: return &TAG_GRPC_REPLY;
        case MAGIC_WT_REPLY: return &TAG_WT_REPLY;
        default: return NULL;
    }
}

static bool get_tagged(napi_env env, napi_value value, uint32_t magic, void **out,
                       const char *what) {
    const napi_type_tag *tag = tag_for_magic(magic);
    void *ptr = tag ? get_handle_ex(env, value, tag, what, false) : NULL;
    if (!ptr) {
        if (!tag) throw_error(env, what);
        return false;
    }
    *out = ptr;
    return true;
}

static bool read_optional_text(napi_env env, napi_value value, char **out) {
    *out = NULL;
    if (is_null_or_undef(env, value)) return true;
    char *s = get_text(env, value);
    if (!s) return false;
    *out = s;
    return true;
}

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

static bool get_named_optional_text(napi_env env, napi_value obj, const char *name, char **out) {
    *out = NULL;
    bool has = false;
    if (napi_has_named_property(env, obj, name, &has) != napi_ok) return false;
    if (!has) return true;
    napi_value val;
    if (napi_get_named_property(env, obj, name, &val) != napi_ok) return false;
    return read_optional_text(env, val, out);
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

static bool require_function(napi_env env, napi_value value, const char *what) {
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, value, &type) != napi_ok || type != napi_function) {
        napi_throw_type_error(env, NULL, what);
        return false;
    }
    return true;
}

static bool get_optional_function(napi_env env, napi_value obj, const char *name,
                                  napi_value *out, bool *has_fn) {
    *has_fn = false;
    bool has = false;
    if (napi_has_named_property(env, obj, name, &has) != napi_ok) return false;
    if (!has) return true;
    napi_value val;
    if (napi_get_named_property(env, obj, name, &val) != napi_ok) return false;
    if (is_null_or_undef(env, val)) return true;
    if (!require_function(env, val, "callback property must be a function")) return false;
    *out = val;
    *has_fn = true;
    return true;
}

static char *dup_mem_cstr(const char *src, size_t len) {
    char *out = malloc(len + 1);
    if (!out) return NULL;
    if (len > 0 && src) memcpy(out, src, len);
    out[len] = '\0';
    return out;
}

/* --- Request snapshot (safe to pass across threads) ----------------------- */

typedef struct rt_kv {
    char *key;
    size_t key_len;
    char *val;
    size_t val_len;
} rt_kv;

typedef struct rt_req_snapshot {
    char *method;
    char *path;
    size_t path_len;
    char *query;
    size_t query_len;
    char *version;
    size_t version_len;
    rt_kv *headers;
    size_t header_count;
    size_t header_cap;
    rt_kv *params;
    size_t param_count;
} rt_req_snapshot;

static void rt_snapshot_free(rt_req_snapshot *s) {
    if (!s) return;
    free(s->method);
    free(s->path);
    free(s->query);
    free(s->version);
    for (size_t i = 0; i < s->header_count; i++) {
        free(s->headers[i].key);
        free(s->headers[i].val);
    }
    free(s->headers);
    for (size_t i = 0; i < s->param_count; i++) {
        free(s->params[i].key);
        free(s->params[i].val);
    }
    free(s->params);
    memset(s, 0, sizeof(*s));
}

static int rt_collect_header(void *ctx, const char *name, size_t name_len, const char *value,
                             size_t value_len) {
    rt_req_snapshot *s = (rt_req_snapshot *)ctx;
    if (s->header_count == s->header_cap) {
        size_t new_cap = s->header_cap ? s->header_cap * 2 : 8;
        rt_kv *next = realloc(s->headers, new_cap * sizeof(*next));
        if (!next) return 1;
        s->headers = next;
        s->header_cap = new_cap;
    }
    char *k = dup_mem_cstr(name, name_len);
    char *v = k ? dup_mem_cstr(value, value_len) : NULL;
    if (!v) {
        free(k);
        return 1;
    }
    s->headers[s->header_count++] = (rt_kv){k, name_len, v, value_len};
    return 0;
}

static bool rt_snapshot_fill(rt_req_snapshot *s, const cwist_http_request *req) {
    memset(s, 0, sizeof(*s));
    if (!req) return true;
    const char *m = cwist_http_method_to_string(cwist_http_request_method(req));
    size_t plen = 0, qlen = 0, vlen = 0;
    const char *p = cwist_http_request_path(req, &plen);
    const char *q = cwist_http_request_query(req, &qlen);
    const char *v = cwist_http_request_version(req, &vlen);
    s->method = dup_mem_cstr(m ? m : "", m ? strlen(m) : 0);
    s->path = dup_mem_cstr(p ? p : "", p ? plen : 0);
    s->path_len = p ? plen : 0;
    s->query = dup_mem_cstr(q ? q : "", q ? qlen : 0);
    s->query_len = q ? qlen : 0;
    s->version = dup_mem_cstr(v ? v : "", v ? vlen : 0);
    s->version_len = v ? vlen : 0;
    if (!s->method || !s->path || !s->query || !s->version) {
        rt_snapshot_free(s);
        return false;
    }
    cwist_http_request_foreach_header(req, rt_collect_header, s);
    const cwist_query_map *map = req->path_params;
    size_t params = 0;
    for (size_t i = 0; map && i < map->size; i++) {
        for (const cwist_query_bucket *b = map->buckets[i]; b; b = b->next) params++;
    }
    if (params > 0) {
        s->params = calloc(params, sizeof(*s->params));
        if (!s->params) {
            rt_snapshot_free(s);
            return false;
        }
        for (size_t i = 0; map && i < map->size; i++) {
            for (const cwist_query_bucket *b = map->buckets[i]; b; b = b->next) {
                size_t kl = b->key ? strlen(b->key) : 0;
                size_t vl = b->value ? strlen(b->value) : 0;
                char *k = dup_mem_cstr(b->key ? b->key : "", kl);
                char *val = k ? dup_mem_cstr(b->value ? b->value : "", vl) : NULL;
                if (!val) {
                    free(k);
                    rt_snapshot_free(s);
                    return false;
                }
                s->params[s->param_count++] = (rt_kv){k, kl, val, vl};
            }
        }
    }
    return true;
}

static napi_value rt_snapshot_to_js(napi_env env, const rt_req_snapshot *s) {
    napi_value out, v_method, v_path, v_query, v_version, v_headers, v_params;
    if (napi_create_object(env, &out) != napi_ok ||
        napi_create_string_latin1(env, s->method ? s->method : "", NAPI_AUTO_LENGTH, &v_method) !=
            napi_ok ||
        napi_create_string_utf8(env, s->path ? s->path : "", s->path_len, &v_path) != napi_ok ||
        napi_create_string_latin1(env, s->query ? s->query : "", s->query_len, &v_query) !=
            napi_ok ||
        napi_create_string_latin1(env, s->version ? s->version : "", s->version_len, &v_version) !=
            napi_ok ||
        napi_create_object(env, &v_headers) != napi_ok ||
        napi_create_object(env, &v_params) != napi_ok) {
        return NULL;
    }
    for (size_t i = 0; i < s->header_count; i++) {
        napi_value k, v;
        if (napi_create_string_latin1(env, s->headers[i].key, s->headers[i].key_len, &k) !=
                napi_ok ||
            napi_create_string_latin1(env, s->headers[i].val, s->headers[i].val_len, &v) !=
                napi_ok ||
            napi_set_property(env, v_headers, k, v) != napi_ok) {
            return NULL;
        }
    }
    for (size_t i = 0; i < s->param_count; i++) {
        napi_value k, v;
        if (napi_create_string_utf8(env, s->params[i].key, s->params[i].key_len, &k) != napi_ok ||
            napi_create_string_utf8(env, s->params[i].val, s->params[i].val_len, &v) != napi_ok ||
            napi_set_property(env, v_params, k, v) != napi_ok) {
            return NULL;
        }
    }
    if (napi_set_named_property(env, out, "method", v_method) != napi_ok ||
        napi_set_named_property(env, out, "path", v_path) != napi_ok ||
        napi_set_named_property(env, out, "query", v_query) != napi_ok ||
        napi_set_named_property(env, out, "version", v_version) != napi_ok ||
        napi_set_named_property(env, out, "headers", v_headers) != napi_ok ||
        napi_set_named_property(env, out, "params", v_params) != napi_ok) {
        return NULL;
    }
    return out;
}

/* --- Safe thread-safe function bridge base -------------------------------- */

typedef struct rt_waiter {
    struct rt_waiter *prev;
    struct rt_waiter *next;
    void (*abort_fn)(struct rt_waiter *w);
} rt_waiter;

typedef struct rt_bridge {
    atomic_size_t refs;
    pthread_mutex_t lock;
    atomic_bool dead;
    napi_threadsafe_function tsfn;
    napi_env owner_env;
    bool has_cleanup_hook;
    rt_waiter *waiters;
} rt_bridge;

static void rt_bridge_ref(rt_bridge *b) {
    atomic_fetch_add(&b->refs, 1);
}

static void rt_bridge_unref(rt_bridge *b) {
    if (atomic_fetch_sub(&b->refs, 1) != 1) return;
    pthread_mutex_destroy(&b->lock);
    free(b);
}

static void rt_bridge_add_waiter(rt_bridge *b, rt_waiter *w) {
    pthread_mutex_lock(&b->lock);
    w->prev = NULL;
    w->next = b->waiters;
    if (b->waiters) b->waiters->prev = w;
    b->waiters = w;
    pthread_mutex_unlock(&b->lock);
}

static void rt_bridge_remove_waiter(rt_bridge *b, rt_waiter *w) {
    pthread_mutex_lock(&b->lock);
    if (w->prev) w->prev->next = w->next;
    else if (b->waiters == w) b->waiters = w->next;
    if (w->next) w->next->prev = w->prev;
    w->prev = NULL;
    w->next = NULL;
    pthread_mutex_unlock(&b->lock);
}

/* Mark bridge dead, wake all blocked worker waiters, and abort TSFN. */
static void rt_bridge_shutdown(rt_bridge *b) {
    if (!b) return;
    pthread_mutex_lock(&b->lock);
    atomic_store(&b->dead, true);
    napi_threadsafe_function tsfn = b->tsfn;
    b->tsfn = NULL;
    for (rt_waiter *w = b->waiters; w; w = w->next) {
        if (w->abort_fn) w->abort_fn(w);
    }
    pthread_mutex_unlock(&b->lock);
    if (tsfn) napi_release_threadsafe_function(tsfn, napi_tsfn_abort);
}

static bool rt_bridge_post(rt_bridge *b, void *data) {
    if (!b) return false;
    pthread_mutex_lock(&b->lock);
    if (atomic_load(&b->dead) || !b->tsfn) {
        pthread_mutex_unlock(&b->lock);
        return false;
    }
    napi_status st = napi_call_threadsafe_function(b->tsfn, data, napi_tsfn_nonblocking);
    pthread_mutex_unlock(&b->lock);
    return st == napi_ok;
}

static void rt_bridge_tsfn_finalize(napi_env env, void *finalize_data, void *finalize_hint) {
    (void)env;
    (void)finalize_hint;
    rt_bridge_unref((rt_bridge *)finalize_data);
}

static void rt_bridge_env_cleanup(void *arg) {
    rt_bridge *b = (rt_bridge *)arg;
    rt_bridge_shutdown(b);
    rt_bridge_unref(b);
}

static void rt_bridge_destroy_from_c(void *ptr) {
    rt_bridge *b = (rt_bridge *)ptr;
    if (!b) return;
    rt_bridge_shutdown(b);
    rt_bridge_unref(b);
}

static rt_bridge *rt_bridge_create(napi_env env, napi_value js_cb, const char *resource_name,
                                   napi_threadsafe_function_call_js call_js) {
    rt_bridge *b = calloc(1, sizeof(*b));
    if (!b) {
        throw_error(env, "cwist: out of memory");
        return NULL;
    }
    atomic_init(&b->refs, 1); /* Caller's ref (CWIST route or slot). */
    pthread_mutex_init(&b->lock, NULL);
    atomic_init(&b->dead, false);
    b->owner_env = env;

    napi_value name;
    if (napi_create_string_latin1(env, resource_name, NAPI_AUTO_LENGTH, &name) != napi_ok) {
        rt_bridge_unref(b);
        throw_error(env, "cwist: cannot create resource name");
        return NULL;
    }
    rt_bridge_ref(b); /* TSFN finalize ref. */
    if (napi_create_threadsafe_function(env, js_cb, NULL, name, 0, 1, b,
                                        rt_bridge_tsfn_finalize, b, call_js,
                                        &b->tsfn) != napi_ok) {
        rt_bridge_unref(b); /* Undo TSFN finalize ref. */
        rt_bridge_unref(b); /* Undo caller ref. */
        throw_error(env, "cwist: cannot create thread-safe function");
        return NULL;
    }
    /* Do not pin the event loop by idle route registrations. */
    napi_unref_threadsafe_function(env, b->tsfn);
    rt_bridge_ref(b); /* Env cleanup hook ref. */
    if (napi_add_env_cleanup_hook(env, rt_bridge_env_cleanup, b) == napi_ok) {
        b->has_cleanup_hook = true;
    } else {
        rt_bridge_unref(b);
    }
    return b;
}

/* Remove env cleanup hook when replacing a single-slot bridge on the JS thread. */
static void rt_bridge_release_on_js(napi_env env, rt_bridge *b) {
    if (!b) return;
    if (b->has_cleanup_hook && b->owner_env == env) {
        if (napi_remove_env_cleanup_hook(env, rt_bridge_env_cleanup, b) == napi_ok) {
            b->has_cleanup_hook = false;
            rt_bridge_unref(b);
        }
    }
    rt_bridge_shutdown(b);
    rt_bridge_unref(b);
}

/* --- 1. RDBMS mount & App helpers ----------------------------------------- */

/* appRdbmsMountRuntime(app, provider, port) -> boolean */
static napi_value app_rdbms_mount_runtime(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    int32_t provider = 0, port = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_app *app = unwrap_app(env, argv[0]);
    if (!app) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &provider));
    NAPI_OK(env, napi_get_value_int32(env, argv[2], &port));
    if (port < 1 || port > 65535) {
        napi_throw_range_error(env, NULL, "port must be between 1 and 65535");
        return NULL;
    }
    bool ok = cwist_rdbms_mount_runtime(app, (cwist_rdbms_provider_t)provider, (int)port);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static _Thread_local bool g_in_memory_dispatch = false;

bool in_memory_dispatch(void) {
    return g_in_memory_dispatch;
}

/* appDispatchMemory(app, rawRequestBufOrStr) -> Buffer */
static napi_value app_dispatch_memory(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_app *app = unwrap_app(env, argv[0]);
    if (!app) return NULL;
    unsigned char *owned = NULL;
    const void *req_ptr = NULL;
    size_t req_len = 0;
    if (!read_bytes_or_string(env, argv[1], &owned, &req_ptr, &req_len)) return NULL;
    char *res_buf = NULL;
    size_t res_len = 0;
    bool prev_dispatch = g_in_memory_dispatch;
    g_in_memory_dispatch = true;
    int rc = cwist_app_dispatch_memory(app, (const char *)req_ptr, req_len, &res_buf, &res_len);
    g_in_memory_dispatch = prev_dispatch;
    free(owned);
    if (rc != 0 || !res_buf) {
        cwist_free(res_buf);
        return throw_error(env, "cwist_app_dispatch_memory failed");
    }
    napi_status st = napi_create_buffer_copy(env, res_len, res_buf, NULL, &out);
    cwist_free(res_buf);
    if (st != napi_ok) return throw_error(env, "cwist: cannot allocate response Buffer");
    return out;
}

/* appGrpcRoutesClone(dstApp, srcApp) -> boolean */
static napi_value app_grpc_routes_clone(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_app *dst = unwrap_app(env, argv[0]);
    cwist_app *src = dst ? unwrap_app(env, argv[1]) : NULL;
    if (!src) return NULL;
    int rc = cwist_grpc_routes_clone(dst, src);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

/* appGrpcRoutesDestroy(app) -> undefined */
static napi_value app_grpc_routes_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    cwist_app *app = unwrap_app(env, argv[0]);
    if (!app) return NULL;
    cwist_grpc_routes_destroy(app);
    return NULL;
}

/* --- 2. Global error handler (cwist_app_set_error_handler_ex) ------------- */

typedef struct js_err_call {
    uint32_t magic;
    rt_waiter waiter;
    atomic_size_t refs;
    pthread_mutex_t lock;
    pthread_cond_t cv;
    bool done;
    bool valid;
    cwist_http_status_t status;
    cwist_http_response *res;
    rt_req_snapshot req_snap;
    char *body_override;
    size_t body_len;
    bool has_body;
    int32_t status_override;
    char *content_type;
} js_err_call;

static void err_call_unref(js_err_call *c) {
    if (atomic_fetch_sub(&c->refs, 1) != 1) return;
    rt_snapshot_free(&c->req_snap);
    free(c->body_override);
    free(c->content_type);
    pthread_cond_destroy(&c->cv);
    pthread_mutex_destroy(&c->lock);
    free(c);
}

static void err_call_abort(rt_waiter *w) {
    js_err_call *c = (js_err_call *)((char *)w - offsetof(js_err_call, waiter));
    pthread_mutex_lock(&c->lock);
    c->valid = false;
    c->done = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->lock);
}

static void err_call_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_err_call *c = (js_err_call *)data;
    pthread_mutex_lock(&c->lock);
    c->valid = false;
    c->done = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->lock);
    err_call_unref(c);
}

/* errReplyFinish(replyHandle, status, body, contentTypeOrNull) */
static napi_value err_reply_finish(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    js_err_call *c = NULL;
    if (!get_args(env, info, 4, argv) ||
        !get_tagged(env, argv[0], MAGIC_ERR_REPLY, (void **)&c, "expected error reply handle")) {
        return NULL;
    }
    int32_t status = 500;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &status));
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[2], &owned, &ptr, &len)) return NULL;
    char *ct = NULL;
    if (!read_optional_text(env, argv[3], &ct)) {
        free(owned);
        return NULL;
    }
    pthread_mutex_lock(&c->lock);
    if (c->valid && !c->done && c->res) {
        c->status_override = status;
        c->body_override = dup_mem_cstr((const char *)ptr, len);
        c->body_len = len;
        c->has_body = (c->body_override != NULL);
        c->content_type = ct;
        ct = NULL;
        c->valid = false;
        c->done = true;
        pthread_cond_broadcast(&c->cv);
    }
    pthread_mutex_unlock(&c->lock);
    free(ct);
    free(owned);
    return NULL;
}

static void err_call_js(napi_env env, napi_value js_cb, void *context, void *data) {
    (void)context;
    js_err_call *c = (js_err_call *)data;
    if (!env) {
        err_call_abort(&c->waiter);
        err_call_unref(c);
        return;
    }
    napi_value req_obj = rt_snapshot_to_js(env, &c->req_snap);
    napi_value v_status, v_reply, undef;
    if (!req_obj || napi_create_int32(env, (int32_t)c->status, &v_status) != napi_ok ||
        make_handle(env, c, err_call_finalize, &TAG_ERR_REPLY, &v_reply) != napi_ok ||
        napi_get_undefined(env, &undef) != napi_ok) {
        err_call_abort(&c->waiter);
        err_call_unref(c);
        return;
    }
    /* Ownership of TSFN ref transferred to v_reply finalizer. */
    napi_value argv[3] = {req_obj, v_status, v_reply};
    napi_call_function(env, undef, js_cb, 3, argv, NULL);
}

static void err_handler_trampoline(void *user_ctx, cwist_http_request *req,
                                   cwist_http_response *res, cwist_http_status_t status) {
    rt_bridge *b = (rt_bridge *)user_ctx;
    if (!b || atomic_load(&b->dead) || !res || g_in_memory_dispatch) return;

    js_err_call *c = calloc(1, sizeof(*c));
    if (!c) return;
    c->magic = MAGIC_ERR_REPLY;
    c->waiter.abort_fn = err_call_abort;
    atomic_init(&c->refs, 2); /* This thread + TSFN/JS handle. */
    pthread_mutex_init(&c->lock, NULL);
    pthread_cond_init(&c->cv, NULL);
    c->valid = true;
    c->status = status;
    c->status_override = (int32_t)status;
    c->res = res;
    if (!rt_snapshot_fill(&c->req_snap, req)) {
        err_call_unref(c);
        err_call_unref(c);
        return;
    }
    rt_bridge_add_waiter(b, &c->waiter);
    if (!rt_bridge_post(b, c)) {
        rt_bridge_remove_waiter(b, &c->waiter);
        err_call_unref(c);
        err_call_unref(c);
        return;
    }
    pthread_mutex_lock(&c->lock);
    while (!c->done) pthread_cond_wait(&c->cv, &c->lock);
    if (c->has_body && c->body_override) {
        cwist_http_response_set_status(res, (cwist_http_status_t)c->status_override);
        if (c->content_type && c->content_type[0]) {
            (void)take_error(cwist_http_response_header_add(res, "Content-Type", c->content_type));
        }
        (void)cwist_http_response_set_body(res, c->body_override, c->body_len);
    }
    c->res = NULL;
    pthread_mutex_unlock(&c->lock);
    rt_bridge_remove_waiter(b, &c->waiter);
    err_call_unref(c);
}

/* appSetErrorHandler(app, callbackOrNull) */
static napi_value app_set_error_handler(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_app *app = unwrap_app(env, argv[0]);
    if (!app) return NULL;
    if (is_null_or_undef(env, argv[1])) {
        (void)take_error(cwist_app_set_error_handler_ex(app, NULL, NULL, NULL));
        return NULL;
    }
    if (!require_function(env, argv[1], "error handler must be a function or null")) return NULL;
    rt_bridge *b = rt_bridge_create(env, argv[1], "cwist_err_handler", err_call_js);
    if (!b) return NULL;
    if (take_error(cwist_app_set_error_handler_ex(app, err_handler_trampoline, b,
                                                  rt_bridge_destroy_from_c))) {
        return throw_error(env, "cwist_app_set_error_handler_ex failed");
    }
    return NULL;
}

/* --- 3. Server-side GraphQL WS (cwist_app_graphql_ws) --------------------- */

/* appGraphqlWs(app, path, graphqlWsHandle) */
static napi_value app_graphql_ws(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_app *app = unwrap_app(env, argv[0]);
    if (!app) return NULL;
    cwist_graphql_ws_t *gws = unwrap_graphql_ws(env, argv[2]);
    if (!gws) return NULL;
    char *path = get_text(env, argv[1]);
    if (!path) return NULL;
    bool failed = take_error(cwist_app_graphql_ws(app, path, gws));
    free(path);
    if (failed) return throw_error(env, "cwist_app_graphql_ws failed");
    return NULL;
}

/* --- 4. Server-side Sync WebSocket (cwist_app_ws_ex / _opt_ex) ------------ */

typedef struct js_ws_sync_conn {
    uint32_t magic;
    rt_waiter waiter;
    atomic_size_t refs;
    pthread_mutex_t lock;
    pthread_cond_t cv;
    bool valid;
    bool done;
    int in_flight;
    cwist_websocket *ws;
    rt_req_snapshot req_snap;
} js_ws_sync_conn;

static void ws_sync_unref(js_ws_sync_conn *c) {
    if (atomic_fetch_sub(&c->refs, 1) != 1) return;
    rt_snapshot_free(&c->req_snap);
    pthread_cond_destroy(&c->cv);
    pthread_mutex_destroy(&c->lock);
    free(c);
}

static void ws_sync_finish_locked(js_ws_sync_conn *c) {
    c->valid = false;
    c->done = true;
    pthread_cond_broadcast(&c->cv);
}

static void ws_sync_abort(rt_waiter *w) {
    js_ws_sync_conn *c = (js_ws_sync_conn *)((char *)w - offsetof(js_ws_sync_conn, waiter));
    pthread_mutex_lock(&c->lock);
    ws_sync_finish_locked(c);
    pthread_mutex_unlock(&c->lock);
}

static void ws_sync_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_ws_sync_conn *c = (js_ws_sync_conn *)data;
    pthread_mutex_lock(&c->lock);
    ws_sync_finish_locked(c);
    pthread_mutex_unlock(&c->lock);
    ws_sync_unref(c);
}

static void ws_sync_call_js(napi_env env, napi_value js_cb, void *context, void *data) {
    (void)context;
    js_ws_sync_conn *c = (js_ws_sync_conn *)data;
    if (!env) {
        ws_sync_abort(&c->waiter);
        ws_sync_unref(c);
        return;
    }
    napi_value v_conn, v_req, undef;
    if (make_handle(env, c, ws_sync_finalize, &TAG_WS_SYNC_CONN, &v_conn) != napi_ok ||
        !(v_req = rt_snapshot_to_js(env, &c->req_snap)) ||
        napi_get_undefined(env, &undef) != napi_ok) {
        ws_sync_abort(&c->waiter);
        ws_sync_unref(c);
        return;
    }
    napi_value argv[2] = {v_conn, v_req};
    napi_call_function(env, undef, js_cb, 2, argv, NULL);
}

static void ws_sync_trampoline(void *user_ctx, cwist_websocket *ws) {
    rt_bridge *b = (rt_bridge *)user_ctx;
    if (!b || !ws || atomic_load(&b->dead) || g_in_memory_dispatch) return;

    js_ws_sync_conn *c = calloc(1, sizeof(*c));
    if (!c) return;
    c->magic = MAGIC_WS_SYNC_CONN;
    c->waiter.abort_fn = ws_sync_abort;
    atomic_init(&c->refs, 2); /* Worker thread + TSFN/JS handle. */
    pthread_mutex_init(&c->lock, NULL);
    pthread_cond_init(&c->cv, NULL);
    c->valid = true;
    c->ws = ws;
    (void)rt_snapshot_fill(&c->req_snap, cwist_websocket_request(ws));

    rt_bridge_add_waiter(b, &c->waiter);
    if (!rt_bridge_post(b, c)) {
        rt_bridge_remove_waiter(b, &c->waiter);
        ws_sync_unref(c);
        ws_sync_unref(c);
        return;
    }
    pthread_mutex_lock(&c->lock);
    while (!c->done || c->in_flight > 0) pthread_cond_wait(&c->cv, &c->lock);
    c->valid = false;
    c->ws = NULL;
    pthread_mutex_unlock(&c->lock);
    rt_bridge_remove_waiter(b, &c->waiter);
    ws_sync_unref(c);
}

/* appWs(app, path, callback, opts) */
static napi_value app_ws(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    uint32_t opts = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_app *app = unwrap_app(env, argv[0]);
    if (!app) return NULL;
    if (!require_function(env, argv[2], "WebSocket handler must be a function")) return NULL;
    if (!is_null_or_undef(env, argv[3])) {
        NAPI_OK(env, napi_get_value_uint32(env, argv[3], &opts));
    }
    char *path = get_text(env, argv[1]);
    if (!path) return NULL;
    rt_bridge *b = rt_bridge_create(env, argv[2], "cwist_ws_sync", ws_sync_call_js);
    if (!b) {
        free(path);
        return NULL;
    }
    cwist_error_t err = opts ? cwist_app_ws_opt_ex(app, path, ws_sync_trampoline,
                                                   (cwist_endpoint_opt_t)opts, b,
                                                   rt_bridge_destroy_from_c)
                             : cwist_app_ws_ex(app, path, ws_sync_trampoline, b,
                                               rt_bridge_destroy_from_c);
    free(path);
    if (take_error(err)) return throw_error(env, "cwist_app_ws_ex failed");
    return NULL;
}

/* wsSyncSend(conn, opcode, data) -> number */
static napi_value ws_sync_send(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    js_ws_sync_conn *c = NULL;
    int32_t opcode = 0;
    if (!get_args(env, info, 3, argv) ||
        !get_tagged(env, argv[0], MAGIC_WS_SYNC_CONN, (void **)&c, "expected sync WS handle")) {
        return NULL;
    }
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &opcode));
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[2], &owned, &ptr, &len)) return NULL;
    pthread_mutex_lock(&c->lock);
    if (!c->valid || !c->ws) {
        pthread_mutex_unlock(&c->lock);
        free(owned);
        return throw_error(env, "cwist: sync WebSocket connection is closed");
    }
    c->in_flight++;
    cwist_websocket *ws = c->ws;
    pthread_mutex_unlock(&c->lock);
    int rc = cwist_websocket_send(ws, (cwist_ws_opcode_t)opcode, (const uint8_t *)ptr, len);
    free(owned);
    pthread_mutex_lock(&c->lock);
    c->in_flight--;
    if (c->done && c->in_flight == 0) pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->lock);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

/* wsSyncReceive(conn) -> { fin, opcode, payload } | null */
static napi_value ws_sync_receive(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    js_ws_sync_conn *c = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged(env, argv[0], MAGIC_WS_SYNC_CONN, (void **)&c, "expected sync WS handle")) {
        return NULL;
    }
    pthread_mutex_lock(&c->lock);
    if (!c->valid || !c->ws) {
        pthread_mutex_unlock(&c->lock);
        return throw_error(env, "cwist: sync WebSocket connection is closed");
    }
    c->in_flight++;
    cwist_websocket *ws = c->ws;
    pthread_mutex_unlock(&c->lock);
    cwist_ws_frame *frame = cwist_websocket_receive(ws);
    pthread_mutex_lock(&c->lock);
    c->in_flight--;
    if (c->done && c->in_flight == 0) pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->lock);
    if (!frame) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_value v_fin, v_opcode, v_payload;
    if (napi_create_object(env, &out) != napi_ok ||
        napi_get_boolean(env, frame->fin, &v_fin) != napi_ok ||
        napi_create_int32(env, (int32_t)frame->opcode, &v_opcode) != napi_ok ||
        napi_create_buffer_copy(env, frame->payload_len,
                                frame->payload ? frame->payload : (const uint8_t *)"", NULL,
                                &v_payload) != napi_ok ||
        napi_set_named_property(env, out, "fin", v_fin) != napi_ok ||
        napi_set_named_property(env, out, "opcode", v_opcode) != napi_ok ||
        napi_set_named_property(env, out, "payload", v_payload) != napi_ok) {
        cwist_websocket_frame_destroy(frame);
        return throw_error(env, "cwist: cannot build WebSocket frame object");
    }
    cwist_websocket_frame_destroy(frame);
    return out;
}

/* wsSyncClose(conn) */
static napi_value ws_sync_close(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    js_ws_sync_conn *c = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged(env, argv[0], MAGIC_WS_SYNC_CONN, (void **)&c, "expected sync WS handle")) {
        return NULL;
    }
    pthread_mutex_lock(&c->lock);
    if (c->valid && c->ws) {
        c->in_flight++;
        cwist_websocket *ws = c->ws;
        pthread_mutex_unlock(&c->lock);
        cwist_websocket_close(ws);
        pthread_mutex_lock(&c->lock);
        c->in_flight--;
        if (c->done && c->in_flight == 0) pthread_cond_broadcast(&c->cv);
    }
    pthread_mutex_unlock(&c->lock);
    return NULL;
}

/* wsSyncRequest(conn) -> object | null */
static napi_value ws_sync_request(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    js_ws_sync_conn *c = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged(env, argv[0], MAGIC_WS_SYNC_CONN, (void **)&c, "expected sync WS handle")) {
        return NULL;
    }
    napi_value out = rt_snapshot_to_js(env, &c->req_snap);
    if (!out) return throw_error(env, "cwist: cannot build request object");
    return out;
}

/* wsSyncDone(conn) */
static napi_value ws_sync_done(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    js_ws_sync_conn *c = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged(env, argv[0], MAGIC_WS_SYNC_CONN, (void **)&c, "expected sync WS handle")) {
        return NULL;
    }
    pthread_mutex_lock(&c->lock);
    ws_sync_finish_locked(c);
    pthread_mutex_unlock(&c->lock);
    return NULL;
}

/* --- 5. Server-side Async WebSocket (cwist_app_ws_async_ex) --------------- */

typedef struct js_ws_async_conn {
    uint32_t magic;
    atomic_size_t refs;
    pthread_mutex_t lock;
    bool valid;
    cwist_websocket_async *ws;
    rt_req_snapshot req_snap;
    struct js_ws_async_conn *map_next;
} js_ws_async_conn;

typedef enum { WS_EVT_OPEN = 0, WS_EVT_MESSAGE = 1, WS_EVT_CLOSE = 2 } ws_evt_kind;

typedef struct ws_async_event {
    ws_evt_kind kind;
    js_ws_async_conn *conn;
    bool fin;
    int32_t opcode;
    uint8_t *payload;
    size_t payload_len;
} ws_async_event;

typedef struct ws_async_route {
    atomic_size_t refs;
    pthread_mutex_t lock;
    atomic_bool dead;
    napi_threadsafe_function tsfn;
    js_ws_async_conn *conns;
} ws_async_route;

static void ws_async_conn_ref(js_ws_async_conn *c) {
    atomic_fetch_add(&c->refs, 1);
}

static void ws_async_conn_unref(js_ws_async_conn *c) {
    if (atomic_fetch_sub(&c->refs, 1) != 1) return;
    rt_snapshot_free(&c->req_snap);
    pthread_mutex_destroy(&c->lock);
    free(c);
}

static void ws_async_route_ref(ws_async_route *r) {
    atomic_fetch_add(&r->refs, 1);
}

static void ws_async_route_unref(ws_async_route *r) {
    if (atomic_fetch_sub(&r->refs, 1) != 1) return;
    pthread_mutex_destroy(&r->lock);
    free(r);
}

static void ws_async_conn_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    ws_async_conn_unref((js_ws_async_conn *)data);
}

static js_ws_async_conn *ws_async_lookup_or_create(ws_async_route *r, cwist_websocket_async *ws,
                                                   bool create_if_missing) {
    pthread_mutex_lock(&r->lock);
    for (js_ws_async_conn *it = r->conns; it; it = it->map_next) {
        if (it->ws == ws) {
            ws_async_conn_ref(it);
            pthread_mutex_unlock(&r->lock);
            return it;
        }
    }
    if (!create_if_missing) {
        pthread_mutex_unlock(&r->lock);
        return NULL;
    }
    js_ws_async_conn *c = calloc(1, sizeof(*c));
    if (!c) {
        pthread_mutex_unlock(&r->lock);
        return NULL;
    }
    c->magic = MAGIC_WS_ASYNC_CONN;
    atomic_init(&c->refs, 2); /* Route map ref + caller ref. */
    pthread_mutex_init(&c->lock, NULL);
    c->valid = true;
    c->ws = ws;
    (void)rt_snapshot_fill(&c->req_snap, cwist_websocket_async_request(ws));
    c->map_next = r->conns;
    r->conns = c;
    pthread_mutex_unlock(&r->lock);
    return c;
}

static js_ws_async_conn *ws_async_remove(ws_async_route *r, cwist_websocket_async *ws) {
    pthread_mutex_lock(&r->lock);
    js_ws_async_conn **pp = &r->conns;
    while (*pp) {
        if ((*pp)->ws == ws) {
            js_ws_async_conn *c = *pp;
            *pp = c->map_next;
            c->map_next = NULL;
            pthread_mutex_unlock(&r->lock);
            return c; /* Transfers map ref to caller. */
        }
        pp = &(*pp)->map_next;
    }
    pthread_mutex_unlock(&r->lock);
    return NULL;
}

static void ws_async_post(ws_async_route *r, ws_async_event *ev) {
    pthread_mutex_lock(&r->lock);
    if (atomic_load(&r->dead) || !r->tsfn) {
        pthread_mutex_unlock(&r->lock);
        free(ev->payload);
        if (ev->conn) ws_async_conn_unref(ev->conn);
        free(ev);
        return;
    }
    napi_status st = napi_call_threadsafe_function(r->tsfn, ev, napi_tsfn_nonblocking);
    pthread_mutex_unlock(&r->lock);
    if (st != napi_ok) {
        free(ev->payload);
        if (ev->conn) ws_async_conn_unref(ev->conn);
        free(ev);
    }
}

static void ws_async_on_open(cwist_websocket_async *ws, void *user_data) {
    ws_async_route *r = (ws_async_route *)user_data;
    if (!r || !ws || atomic_load(&r->dead)) return;
    js_ws_async_conn *c = ws_async_lookup_or_create(r, ws, true);
    if (!c) return;
    ws_async_event *ev = calloc(1, sizeof(*ev));
    if (!ev) {
        ws_async_conn_unref(c);
        return;
    }
    ev->kind = WS_EVT_OPEN;
    ev->conn = c;
    ws_async_post(r, ev);
}

static void ws_async_on_message(cwist_websocket_async *ws, cwist_ws_frame *frame, void *user_data) {
    ws_async_route *r = (ws_async_route *)user_data;
    if (!r || !ws || !frame) {
        if (frame) cwist_websocket_frame_destroy(frame);
        return;
    }
    if (atomic_load(&r->dead)) {
        cwist_websocket_frame_destroy(frame);
        return;
    }
    js_ws_async_conn *c = ws_async_lookup_or_create(r, ws, true);
    ws_async_event *ev = c ? calloc(1, sizeof(*ev)) : NULL;
    uint8_t *copy = NULL;
    if (ev && frame->payload_len > 0 && frame->payload) {
        copy = malloc(frame->payload_len);
        if (copy) memcpy(copy, frame->payload, frame->payload_len);
    }
    bool ok = ev && (frame->payload_len == 0 || !frame->payload || copy);
    if (ok) {
        ev->kind = WS_EVT_MESSAGE;
        ev->conn = c;
        ev->fin = frame->fin;
        ev->opcode = (int32_t)frame->opcode;
        ev->payload = copy;
        ev->payload_len = frame->payload_len;
    }
    cwist_websocket_frame_destroy(frame);
    if (!ok) {
        free(copy);
        free(ev);
        if (c) ws_async_conn_unref(c);
        return;
    }
    ws_async_post(r, ev);
}

static void ws_async_on_close(cwist_websocket_async *ws, void *user_data) {
    ws_async_route *r = (ws_async_route *)user_data;
    if (!r || !ws) return;
    js_ws_async_conn *c = ws_async_remove(r, ws);
    if (!c) return;
    /* Invalidate handle immediately before returning from on_close. */
    pthread_mutex_lock(&c->lock);
    c->valid = false;
    c->ws = NULL;
    pthread_mutex_unlock(&c->lock);
    ws_async_event *ev = calloc(1, sizeof(*ev));
    if (!ev) {
        ws_async_conn_unref(c);
        return;
    }
    ev->kind = WS_EVT_CLOSE;
    ev->conn = c;
    ws_async_post(r, ev);
}

static void ws_async_call_js(napi_env env, napi_value js_cb, void *context, void *data) {
    (void)context;
    ws_async_event *ev = (ws_async_event *)data;
    if (!env) {
        free(ev->payload);
        if (ev->conn) ws_async_conn_unref(ev->conn);
        free(ev);
        return;
    }
    napi_value v_kind, v_conn, v_arg2, v_arg3, v_arg4, undef;
    const char *kind_str = ev->kind == WS_EVT_OPEN      ? "open"
                           : ev->kind == WS_EVT_MESSAGE ? "message"
                                                        : "close";
    bool ok = napi_create_string_latin1(env, kind_str, NAPI_AUTO_LENGTH, &v_kind) == napi_ok &&
              make_handle(env, ev->conn, ws_async_conn_finalize, &TAG_WS_ASYNC_CONN, &v_conn) ==
                  napi_ok &&
              napi_get_undefined(env, &undef) == napi_ok;
    if (!ok) {
        free(ev->payload);
        if (ev->conn) ws_async_conn_unref(ev->conn);
        free(ev);
        return;
    }
    /* ev->conn ref is now owned by v_conn finalizer. */
    if (ev->kind == WS_EVT_MESSAGE) {
        if (napi_get_boolean(env, ev->fin, &v_arg2) == napi_ok &&
            napi_create_int32(env, ev->opcode, &v_arg3) == napi_ok &&
            napi_create_buffer_copy(env, ev->payload_len,
                                    ev->payload ? ev->payload : (const uint8_t *)"", NULL,
                                    &v_arg4) == napi_ok) {
            napi_value argv[5] = {v_kind, v_conn, v_arg2, v_arg3, v_arg4};
            napi_call_function(env, undef, js_cb, 5, argv, NULL);
        }
    } else if (ev->kind == WS_EVT_OPEN) {
        v_arg2 = rt_snapshot_to_js(env, &ev->conn->req_snap);
        if (v_arg2) {
            napi_value argv[3] = {v_kind, v_conn, v_arg2};
            napi_call_function(env, undef, js_cb, 3, argv, NULL);
        }
    } else {
        napi_value argv[2] = {v_kind, v_conn};
        napi_call_function(env, undef, js_cb, 2, argv, NULL);
    }
    free(ev->payload);
    free(ev);
}

static void ws_async_route_shutdown(ws_async_route *r) {
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    atomic_store(&r->dead, true);
    napi_threadsafe_function tsfn = r->tsfn;
    r->tsfn = NULL;
    js_ws_async_conn *list = r->conns;
    r->conns = NULL;
    pthread_mutex_unlock(&r->lock);
    while (list) {
        js_ws_async_conn *next = list->map_next;
        pthread_mutex_lock(&list->lock);
        list->valid = false;
        list->ws = NULL;
        pthread_mutex_unlock(&list->lock);
        ws_async_conn_unref(list);
        list = next;
    }
    if (tsfn) napi_release_threadsafe_function(tsfn, napi_tsfn_abort);
}

static void ws_async_tsfn_finalize(napi_env env, void *finalize_data, void *finalize_hint) {
    (void)env;
    (void)finalize_hint;
    ws_async_route_unref((ws_async_route *)finalize_data);
}

static void ws_async_env_cleanup(void *arg) {
    ws_async_route *r = (ws_async_route *)arg;
    ws_async_route_shutdown(r);
    ws_async_route_unref(r);
}

static void ws_async_route_destroy(void *ptr) {
    ws_async_route *r = (ws_async_route *)ptr;
    ws_async_route_shutdown(r);
    ws_async_route_unref(r);
}

/* appWsAsync(app, path, dispatchFn) */
static napi_value app_ws_async(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_app *app = unwrap_app(env, argv[0]);
    if (!app) return NULL;
    if (!require_function(env, argv[2], "async WebSocket callback must be a function")) return NULL;
    char *path = get_text(env, argv[1]);
    if (!path) return NULL;

    ws_async_route *r = calloc(1, sizeof(*r));
    if (!r) {
        free(path);
        return throw_error(env, "cwist: out of memory");
    }
    atomic_init(&r->refs, 2); /* Route ref + TSFN finalize ref. */
    pthread_mutex_init(&r->lock, NULL);
    atomic_init(&r->dead, false);

    napi_value name;
    if (napi_create_string_latin1(env, "cwist_ws_async", NAPI_AUTO_LENGTH, &name) != napi_ok ||
        napi_create_threadsafe_function(env, argv[2], NULL, name, 0, 1, r,
                                        ws_async_tsfn_finalize, r, ws_async_call_js,
                                        &r->tsfn) != napi_ok) {
        free(path);
        ws_async_route_unref(r);
        ws_async_route_unref(r);
        return throw_error(env, "cwist: cannot create async WebSocket TSFN");
    }
    napi_unref_threadsafe_function(env, r->tsfn);
    ws_async_route_ref(r); /* Env cleanup ref. */
    if (napi_add_env_cleanup_hook(env, ws_async_env_cleanup, r) != napi_ok) {
        ws_async_route_unref(r);
    }
    cwist_error_t err = cwist_app_ws_async_ex(app, path, ws_async_on_open, ws_async_on_message,
                                              ws_async_on_close, r, ws_async_route_destroy);
    free(path);
    if (take_error(err)) return throw_error(env, "cwist_app_ws_async_ex failed");
    return NULL;
}

/* wsAsyncSend(conn, opcode, data) -> number */
static napi_value ws_async_send(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    js_ws_async_conn *c = NULL;
    int32_t opcode = 0;
    if (!get_args(env, info, 3, argv) ||
        !get_tagged(env, argv[0], MAGIC_WS_ASYNC_CONN, (void **)&c, "expected async WS handle")) {
        return NULL;
    }
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &opcode));
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[2], &owned, &ptr, &len)) return NULL;
    pthread_mutex_lock(&c->lock);
    int rc = (c->valid && c->ws)
                 ? cwist_websocket_async_send(c->ws, (cwist_ws_opcode_t)opcode,
                                              (const uint8_t *)ptr, len)
                 : -1;
    pthread_mutex_unlock(&c->lock);
    free(owned);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

/* wsAsyncClose(conn) -> boolean */
static napi_value ws_async_close(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    js_ws_async_conn *c = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged(env, argv[0], MAGIC_WS_ASYNC_CONN, (void **)&c, "expected async WS handle")) {
        return NULL;
    }
    bool ok = false;
    pthread_mutex_lock(&c->lock);
    if (c->valid && c->ws) {
        cwist_websocket_async_close(c->ws);
        c->valid = false;
        c->ws = NULL;
        ok = true;
    }
    pthread_mutex_unlock(&c->lock);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

/* wsAsyncRequest(conn) -> object */
static napi_value ws_async_request(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    js_ws_async_conn *c = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged(env, argv[0], MAGIC_WS_ASYNC_CONN, (void **)&c, "expected async WS handle")) {
        return NULL;
    }
    napi_value out = rt_snapshot_to_js(env, &c->req_snap);
    if (!out) return throw_error(env, "cwist: cannot build request object");
    return out;
}

/* --- 6. Live Server SSE Streaming (cwist_app_route_ex + cwist_sse_stream_*) */

typedef struct js_sse_stream {
    uint32_t magic;
    atomic_size_t refs;
    pthread_mutex_t lock;
    bool closed;
    cwist_sse_stream_t *stream;
    rt_req_snapshot req_snap;
} js_sse_stream;

static void sse_stream_unref(js_sse_stream *s) {
    if (atomic_fetch_sub(&s->refs, 1) != 1) return;
    cwist_sse_stream_t *raw = s->stream;
    s->stream = NULL;
    if (raw) cwist_sse_stream_close(raw);
    rt_snapshot_free(&s->req_snap);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

static void sse_stream_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    sse_stream_unref((js_sse_stream *)data);
}

static void sse_route_call_js(napi_env env, napi_value js_cb, void *context, void *data) {
    (void)context;
    js_sse_stream *s = (js_sse_stream *)data;
    if (!env) {
        sse_stream_unref(s);
        return;
    }
    napi_value v_req = rt_snapshot_to_js(env, &s->req_snap);
    napi_value v_stream, undef;
    if (!v_req || make_handle(env, s, sse_stream_finalize, &TAG_SSE_STREAM, &v_stream) != napi_ok ||
        napi_get_undefined(env, &undef) != napi_ok) {
        sse_stream_unref(s);
        return;
    }
    napi_value argv[2] = {v_req, v_stream};
    napi_call_function(env, undef, js_cb, 2, argv, NULL);
}

static void sse_route_trampoline(void *user_ctx, cwist_http_request *req,
                                 cwist_http_response *res) {
    rt_bridge *b = (rt_bridge *)user_ctx;
    if (!b || atomic_load(&b->dead)) {
        if (res) cwist_http_response_set_status(res, CWIST_HTTP_SERVICE_UNAVAILABLE);
        return;
    }
    cwist_sse_stream_t *raw = cwist_sse_stream_open(req);
    if (!raw) {
        if (res) cwist_http_response_set_status(res, CWIST_HTTP_INTERNAL_ERROR);
        return;
    }
    js_sse_stream *s = calloc(1, sizeof(*s));
    if (!s) {
        cwist_sse_stream_close(raw);
        return;
    }
    s->magic = MAGIC_SSE_STREAM;
    atomic_init(&s->refs, 1);
    pthread_mutex_init(&s->lock, NULL);
    s->closed = false;
    s->stream = raw;
    if (!rt_snapshot_fill(&s->req_snap, req) || !rt_bridge_post(b, s)) {
        sse_stream_unref(s);
    }
}

/* appSseRoute(app, path, callback) */
static napi_value app_sse_route(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_app *app = unwrap_app(env, argv[0]);
    if (!app) return NULL;
    if (!require_function(env, argv[2], "SSE route handler must be a function")) return NULL;
    char *path = get_text(env, argv[1]);
    if (!path) return NULL;
    rt_bridge *b = rt_bridge_create(env, argv[2], "cwist_sse_route", sse_route_call_js);
    if (!b) {
        free(path);
        return NULL;
    }
    cwist_error_t err = cwist_app_route_ex(app, CWIST_HTTP_GET, path, NULL, CWIST_ENDPOINT_DEFAULT,
                                           sse_route_trampoline, b, rt_bridge_destroy_from_c);
    free(path);
    if (take_error(err)) return throw_error(env, "cwist_app_route_ex failed for SSE route");
    return NULL;
}

/* sseStreamSend(stream, eventOrNull, idOrNull, retryMs, dataOrNull) -> boolean */
static napi_value sse_stream_send(napi_env env, napi_callback_info info) {
    napi_value argv[5], out;
    js_sse_stream *s = NULL;
    int32_t retry_ms = -1;
    if (!get_args(env, info, 5, argv) ||
        !get_tagged(env, argv[0], MAGIC_SSE_STREAM, (void **)&s, "expected SSE stream handle")) {
        return NULL;
    }
    NAPI_OK(env, napi_get_value_int32(env, argv[3], &retry_ms));
    char *event = NULL, *id = NULL, *data = NULL;
    if (!read_optional_text(env, argv[1], &event) ||
        !read_optional_text(env, argv[2], &id) ||
        !read_optional_text(env, argv[4], &data)) {
        free(event);
        free(id);
        free(data);
        return NULL;
    }
    bool ok = false;
    pthread_mutex_lock(&s->lock);
    if (!s->closed && s->stream) {
        ok = !take_error(cwist_sse_stream_send(s->stream, event, id, (int)retry_ms, data));
    }
    pthread_mutex_unlock(&s->lock);
    free(event);
    free(id);
    free(data);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

/* sseStreamComment(stream, comment) -> boolean */
static napi_value sse_stream_comment(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    js_sse_stream *s = NULL;
    if (!get_args(env, info, 2, argv) ||
        !get_tagged(env, argv[0], MAGIC_SSE_STREAM, (void **)&s, "expected SSE stream handle")) {
        return NULL;
    }
    char *comment = get_text(env, argv[1]);
    if (!comment) return NULL;
    bool ok = false;
    pthread_mutex_lock(&s->lock);
    if (!s->closed && s->stream) {
        ok = !take_error(cwist_sse_stream_comment(s->stream, comment));
    }
    pthread_mutex_unlock(&s->lock);
    free(comment);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

/* sseStreamWrite(stream, { event?, id?, retryMs?, data? }) -> boolean */
static napi_value sse_stream_write(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    js_sse_stream *s = NULL;
    if (!get_args(env, info, 2, argv) ||
        !get_tagged(env, argv[0], MAGIC_SSE_STREAM, (void **)&s, "expected SSE stream handle")) {
        return NULL;
    }
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, argv[1], &type) != napi_ok || type != napi_object) {
        napi_throw_type_error(env, NULL, "event must be an object");
        return NULL;
    }
    char *event = NULL, *id = NULL, *data = NULL;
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
    bool ok = false;
    pthread_mutex_lock(&s->lock);
    if (!s->closed && s->stream) {
        ok = !take_error(cwist_sse_stream_write(s->stream, &ev));
    }
    pthread_mutex_unlock(&s->lock);
    free(event);
    free(id);
    free(data);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

/* sseStreamClose(stream) */
static napi_value sse_stream_close(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    js_sse_stream *s = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged(env, argv[0], MAGIC_SSE_STREAM, (void **)&s, "expected SSE stream handle")) {
        return NULL;
    }
    cwist_sse_stream_t *raw = NULL;
    pthread_mutex_lock(&s->lock);
    if (!s->closed && s->stream) {
        s->closed = true;
        raw = s->stream;
        s->stream = NULL;
    }
    pthread_mutex_unlock(&s->lock);
    if (raw) cwist_sse_stream_close(raw);
    return NULL;
}

/* --- 7. Server-side gRPC Unary (cwist_app_grpc_unary_ex) ------------------ */

typedef struct js_grpc_unary_call {
    uint32_t magic;
    rt_waiter waiter;
    atomic_size_t refs;
    pthread_mutex_t lock;
    pthread_cond_t cv;
    bool valid;
    bool done;
    bool replied;
    int32_t status;
    char *message;
    uint8_t *resp_payload;
    size_t resp_len;
    bool req_compressed;
    uint8_t *req_payload;
    size_t req_len;
    rt_req_snapshot req_snap;
} js_grpc_unary_call;

static void grpc_unary_unref(js_grpc_unary_call *c) {
    if (atomic_fetch_sub(&c->refs, 1) != 1) return;
    rt_snapshot_free(&c->req_snap);
    free(c->req_payload);
    free(c->resp_payload);
    free(c->message);
    pthread_cond_destroy(&c->cv);
    pthread_mutex_destroy(&c->lock);
    free(c);
}

static void grpc_unary_abort(rt_waiter *w) {
    js_grpc_unary_call *c =
        (js_grpc_unary_call *)((char *)w - offsetof(js_grpc_unary_call, waiter));
    pthread_mutex_lock(&c->lock);
    c->valid = false;
    c->done = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->lock);
}

static void grpc_unary_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_grpc_unary_call *c = (js_grpc_unary_call *)data;
    pthread_mutex_lock(&c->lock);
    c->valid = false;
    c->done = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->lock);
    grpc_unary_unref(c);
}

/* grpcUnaryReply(replyHandle, status, messageOrNull, payloadOrNull) */
static napi_value grpc_unary_reply(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    js_grpc_unary_call *c = NULL;
    if (!get_args(env, info, 4, argv) ||
        !get_tagged(env, argv[0], MAGIC_GRPC_REPLY, (void **)&c, "expected gRPC reply handle")) {
        return NULL;
    }
    int32_t status = (int32_t)CWIST_GRPC_OK;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &status));
    char *msg = NULL;
    if (!read_optional_text(env, argv[2], &msg)) return NULL;
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!is_null_or_undef(env, argv[3])) {
        if (!read_bytes_or_string(env, argv[3], &owned, &ptr, &len)) {
            free(msg);
            return NULL;
        }
    }
    pthread_mutex_lock(&c->lock);
    if (c->valid && !c->done) {
        if (len > 0 && ptr) {
            uint8_t *copy = malloc(len);
            if (!copy) {
                pthread_mutex_unlock(&c->lock);
                free(msg);
                free(owned);
                return throw_error(env, "cwist: out of memory");
            }
            memcpy(copy, ptr, len);
            c->resp_payload = copy;
            c->resp_len = len;
        }
        c->status = status;
        c->message = msg;
        msg = NULL;
        c->replied = true;
        c->valid = false;
        c->done = true;
        pthread_cond_broadcast(&c->cv);
    }
    pthread_mutex_unlock(&c->lock);
    free(msg);
    free(owned);
    return NULL;
}

static void grpc_unary_call_js(napi_env env, napi_value js_cb, void *context, void *data) {
    (void)context;
    js_grpc_unary_call *c = (js_grpc_unary_call *)data;
    if (!env) {
        grpc_unary_abort(&c->waiter);
        grpc_unary_unref(c);
        return;
    }
    napi_value v_req = rt_snapshot_to_js(env, &c->req_snap);
    napi_value v_msg, v_comp, v_data, v_reply, undef;
    if (!v_req || napi_create_object(env, &v_msg) != napi_ok ||
        napi_get_boolean(env, c->req_compressed, &v_comp) != napi_ok ||
        napi_create_buffer_copy(env, c->req_len,
                                c->req_payload ? c->req_payload : (const uint8_t *)"", NULL,
                                &v_data) != napi_ok ||
        napi_set_named_property(env, v_msg, "compressed", v_comp) != napi_ok ||
        napi_set_named_property(env, v_msg, "data", v_data) != napi_ok ||
        make_handle(env, c, grpc_unary_finalize, &TAG_GRPC_REPLY, &v_reply) != napi_ok ||
        napi_get_undefined(env, &undef) != napi_ok) {
        grpc_unary_abort(&c->waiter);
        grpc_unary_unref(c);
        return;
    }
    napi_value argv[3] = {v_req, v_msg, v_reply};
    napi_call_function(env, undef, js_cb, 3, argv, NULL);
}

static void grpc_unary_trampoline(cwist_http_request *req, cwist_http_response *res,
                                  const cwist_grpc_message *message, void *user_ctx) {
    rt_bridge *b = (rt_bridge *)user_ctx;
    if (!b || !res || atomic_load(&b->dead) || g_in_memory_dispatch) {
        if (res) {
            cwist_grpc_set_error(res, CWIST_GRPC_UNAVAILABLE,
                                 g_in_memory_dispatch
                                     ? "dispatchMemory cannot invoke JS gRPC handler"
                                     : "server shutting down");
        }
        return;
    }
    js_grpc_unary_call *c = calloc(1, sizeof(*c));
    if (!c) {
        cwist_grpc_set_error(res, CWIST_GRPC_INTERNAL, "out of memory");
        return;
    }
    c->magic = MAGIC_GRPC_REPLY;
    c->waiter.abort_fn = grpc_unary_abort;
    atomic_init(&c->refs, 2);
    pthread_mutex_init(&c->lock, NULL);
    pthread_cond_init(&c->cv, NULL);
    c->valid = true;
    c->status = (int32_t)CWIST_GRPC_INTERNAL;
    if (message) {
        c->req_compressed = message->compressed != 0;
        if (message->len > 0 && message->data) {
            c->req_payload = malloc(message->len);
            if (!c->req_payload) {
                grpc_unary_unref(c);
                grpc_unary_unref(c);
                cwist_grpc_set_error(res, CWIST_GRPC_INTERNAL, "out of memory");
                return;
            }
            memcpy(c->req_payload, message->data, message->len);
            c->req_len = message->len;
        }
    }
    if (!rt_snapshot_fill(&c->req_snap, req)) {
        grpc_unary_unref(c);
        grpc_unary_unref(c);
        cwist_grpc_set_error(res, CWIST_GRPC_INTERNAL, "out of memory");
        return;
    }
    rt_bridge_add_waiter(b, &c->waiter);
    if (!rt_bridge_post(b, c)) {
        rt_bridge_remove_waiter(b, &c->waiter);
        grpc_unary_unref(c);
        grpc_unary_unref(c);
        cwist_grpc_set_error(res, CWIST_GRPC_UNAVAILABLE, "server shutting down");
        return;
    }
    pthread_mutex_lock(&c->lock);
    while (!c->done) pthread_cond_wait(&c->cv, &c->lock);
    if (c->replied) {
        if (c->status == CWIST_GRPC_OK) {
            cwist_grpc_set_response(res, CWIST_GRPC_OK, c->message, c->resp_payload, c->resp_len);
        } else {
            cwist_grpc_set_error(res, (cwist_grpc_status_t)c->status, c->message);
        }
    } else {
        cwist_grpc_set_error(res, CWIST_GRPC_UNAVAILABLE, "gRPC handler aborted");
    }
    pthread_mutex_unlock(&c->lock);
    rt_bridge_remove_waiter(b, &c->waiter);
    grpc_unary_unref(c);
}

/* appGrpcUnary(app, service, method, handler) -> boolean */
static napi_value app_grpc_unary(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_app *app = unwrap_app(env, argv[0]);
    if (!app) return NULL;
    if (!require_function(env, argv[3], "gRPC unary handler must be a function")) return NULL;
    char *service = get_text(env, argv[1]);
    char *method = service ? get_text(env, argv[2]) : NULL;
    if (!method) {
        free(service);
        return NULL;
    }
    rt_bridge *b = rt_bridge_create(env, argv[3], "cwist_grpc_unary", grpc_unary_call_js);
    if (!b) {
        free(method);
        free(service);
        return NULL;
    }
    int rc = cwist_app_grpc_unary_ex(app, service, method, grpc_unary_trampoline, b,
                                     rt_bridge_destroy_from_c);
    free(method);
    free(service);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

/* --- 8. Server-side gRPC Streaming (cwist_app_grpc_stream_ex) ------------- */

typedef struct js_grpc_stream {
    uint32_t magic;
    rt_waiter waiter;
    atomic_size_t refs;
    pthread_mutex_t lock;
    pthread_cond_t cv;
    bool valid;
    bool finished;
    int in_flight;
    cwist_grpc_stream *stream;
    rt_req_snapshot req_snap;
} js_grpc_stream;

static void grpc_stream_unref(js_grpc_stream *s) {
    if (atomic_fetch_sub(&s->refs, 1) != 1) return;
    rt_snapshot_free(&s->req_snap);
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

static void grpc_stream_abort(rt_waiter *w) {
    js_grpc_stream *s = (js_grpc_stream *)((char *)w - offsetof(js_grpc_stream, waiter));
    pthread_mutex_lock(&s->lock);
    s->valid = false;
    s->finished = true;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->lock);
}

static void grpc_stream_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_grpc_stream *s = (js_grpc_stream *)data;
    pthread_mutex_lock(&s->lock);
    s->valid = false;
    s->finished = true;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->lock);
    grpc_stream_unref(s);
}

static void grpc_stream_call_js(napi_env env, napi_value js_cb, void *context, void *data) {
    (void)context;
    js_grpc_stream *s = (js_grpc_stream *)data;
    if (!env) {
        grpc_stream_abort(&s->waiter);
        grpc_stream_unref(s);
        return;
    }
    napi_value v_req = rt_snapshot_to_js(env, &s->req_snap);
    napi_value v_stream, undef;
    if (!v_req ||
        make_handle(env, s, grpc_stream_finalize, &TAG_GRPC_STREAM, &v_stream) != napi_ok ||
        napi_get_undefined(env, &undef) != napi_ok) {
        grpc_stream_abort(&s->waiter);
        grpc_stream_unref(s);
        return;
    }
    napi_value argv[2] = {v_req, v_stream};
    napi_call_function(env, undef, js_cb, 2, argv, NULL);
}

static void grpc_stream_trampoline(cwist_grpc_stream *stream, void *user_ctx) {
    rt_bridge *b = (rt_bridge *)user_ctx;
    if (!stream) return;
    if (!b || atomic_load(&b->dead) || g_in_memory_dispatch) {
        cwist_grpc_stream_close(stream, CWIST_GRPC_UNAVAILABLE,
                                g_in_memory_dispatch
                                    ? "dispatchMemory cannot invoke JS gRPC stream handler"
                                    : "server shutting down");
        return;
    }
    js_grpc_stream *s = calloc(1, sizeof(*s));
    if (!s) {
        cwist_grpc_stream_close(stream, CWIST_GRPC_INTERNAL, "out of memory");
        return;
    }
    s->magic = MAGIC_GRPC_STREAM;
    s->waiter.abort_fn = grpc_stream_abort;
    atomic_init(&s->refs, 2);
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->cv, NULL);
    s->valid = true;
    s->stream = stream;
    (void)rt_snapshot_fill(&s->req_snap, stream->req);

    rt_bridge_add_waiter(b, &s->waiter);
    if (!rt_bridge_post(b, s)) {
        rt_bridge_remove_waiter(b, &s->waiter);
        cwist_grpc_stream_close(stream, CWIST_GRPC_UNAVAILABLE, "server shutting down");
        grpc_stream_unref(s);
        grpc_stream_unref(s);
        return;
    }
    pthread_mutex_lock(&s->lock);
    while (!s->finished || s->in_flight > 0) pthread_cond_wait(&s->cv, &s->lock);
    bool need_close = s->stream && !s->stream->closed;
    cwist_grpc_stream *raw = s->stream;
    s->valid = false;
    s->stream = NULL;
    pthread_mutex_unlock(&s->lock);
    rt_bridge_remove_waiter(b, &s->waiter);
    if (need_close) cwist_grpc_stream_close(raw, CWIST_GRPC_OK, NULL);
    grpc_stream_unref(s);
}

/* appGrpcStream(app, service, method, handler) -> boolean */
static napi_value app_grpc_stream(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    if (!get_args(env, info, 4, argv)) return NULL;
    cwist_app *app = unwrap_app(env, argv[0]);
    if (!app) return NULL;
    if (!require_function(env, argv[3], "gRPC stream handler must be a function")) return NULL;
    char *service = get_text(env, argv[1]);
    char *method = service ? get_text(env, argv[2]) : NULL;
    if (!method) {
        free(service);
        return NULL;
    }
    rt_bridge *b = rt_bridge_create(env, argv[3], "cwist_grpc_stream", grpc_stream_call_js);
    if (!b) {
        free(method);
        free(service);
        return NULL;
    }
    int rc = cwist_app_grpc_stream_ex(app, service, method, grpc_stream_trampoline, b,
                                      rt_bridge_destroy_from_c);
    free(method);
    free(service);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

/* grpcStreamRecv(stream) -> { status, message?: { compressed, data } } */
static napi_value grpc_stream_recv(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    js_grpc_stream *s = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged(env, argv[0], MAGIC_GRPC_STREAM, (void **)&s, "expected gRPC stream handle")) {
        return NULL;
    }
    pthread_mutex_lock(&s->lock);
    if (!s->valid || !s->stream) {
        pthread_mutex_unlock(&s->lock);
        return throw_error(env, "cwist: gRPC stream is closed");
    }
    s->in_flight++;
    cwist_grpc_stream *raw = s->stream;
    pthread_mutex_unlock(&s->lock);

    cwist_grpc_message msg = {0};
    int rc = cwist_grpc_stream_recv(raw, &msg);
    napi_value v_rc, v_msg = NULL;
    bool ok = napi_create_object(env, &out) == napi_ok &&
              napi_create_int32(env, rc, &v_rc) == napi_ok &&
              napi_set_named_property(env, out, "rc", v_rc) == napi_ok;
    if (ok && rc == 1) {
        napi_value v_comp, v_data;
        ok = napi_create_object(env, &v_msg) == napi_ok &&
             napi_get_boolean(env, msg.compressed != 0, &v_comp) == napi_ok &&
             napi_create_buffer_copy(env, msg.len, msg.data ? msg.data : (const uint8_t *)"",
                                     NULL, &v_data) == napi_ok &&
             napi_set_named_property(env, v_msg, "compressed", v_comp) == napi_ok &&
             napi_set_named_property(env, v_msg, "data", v_data) == napi_ok &&
             napi_set_named_property(env, out, "message", v_msg) == napi_ok;
    }
    pthread_mutex_lock(&s->lock);
    s->in_flight--;
    if (s->finished && s->in_flight == 0) pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->lock);
    if (!ok) return throw_error(env, "cwist: cannot build gRPC stream message");
    return out;
}

/* grpcStreamSend(stream, payload) -> number */
static napi_value grpc_stream_send(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    js_grpc_stream *s = NULL;
    if (!get_args(env, info, 2, argv) ||
        !get_tagged(env, argv[0], MAGIC_GRPC_STREAM, (void **)&s, "expected gRPC stream handle")) {
        return NULL;
    }
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[1], &owned, &ptr, &len)) return NULL;
    pthread_mutex_lock(&s->lock);
    if (!s->valid || !s->stream) {
        pthread_mutex_unlock(&s->lock);
        free(owned);
        return throw_error(env, "cwist: gRPC stream is closed");
    }
    s->in_flight++;
    cwist_grpc_stream *raw = s->stream;
    pthread_mutex_unlock(&s->lock);
    int rc = cwist_grpc_stream_send(raw, ptr, len);
    free(owned);
    pthread_mutex_lock(&s->lock);
    s->in_flight--;
    if (s->finished && s->in_flight == 0) pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->lock);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

/* grpcStreamClose(stream, status, messageOrNull) */
static napi_value grpc_stream_close(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    js_grpc_stream *s = NULL;
    int32_t status = (int32_t)CWIST_GRPC_OK;
    if (!get_args(env, info, 3, argv) ||
        !get_tagged(env, argv[0], MAGIC_GRPC_STREAM, (void **)&s, "expected gRPC stream handle")) {
        return NULL;
    }
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &status));
    char *msg = NULL;
    if (!read_optional_text(env, argv[2], &msg)) return NULL;
    cwist_grpc_stream *raw = NULL;
    pthread_mutex_lock(&s->lock);
    if (s->valid && s->stream) {
        s->valid = false;
        s->finished = true;
        raw = s->stream;
        s->in_flight++;
        pthread_mutex_unlock(&s->lock);
        cwist_grpc_stream_close(raw, (cwist_grpc_status_t)status, msg);
        pthread_mutex_lock(&s->lock);
        s->in_flight--;
        pthread_cond_broadcast(&s->cv);
    } else {
        s->finished = true;
        pthread_cond_broadcast(&s->cv);
    }
    pthread_mutex_unlock(&s->lock);
    free(msg);
    return NULL;
}

/* grpcStreamCancelled(stream) -> boolean */
static napi_value grpc_stream_cancelled(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    js_grpc_stream *s = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged(env, argv[0], MAGIC_GRPC_STREAM, (void **)&s, "expected gRPC stream handle")) {
        return NULL;
    }
    bool cancelled = true;
    pthread_mutex_lock(&s->lock);
    if (s->valid && s->stream) {
        cancelled = cwist_grpc_stream_cancelled(s->stream) != 0;
    }
    pthread_mutex_unlock(&s->lock);
    NAPI_OK(env, napi_get_boolean(env, cancelled, &out));
    return out;
}

/* grpcStreamDeadlineRemainingMs(stream) -> BigInt */
static napi_value grpc_stream_deadline_remaining_ms(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    js_grpc_stream *s = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged(env, argv[0], MAGIC_GRPC_STREAM, (void **)&s, "expected gRPC stream handle")) {
        return NULL;
    }
    uint64_t rem = 0;
    pthread_mutex_lock(&s->lock);
    if (s->valid && s->stream) {
        rem = cwist_grpc_stream_deadline_remaining_ms(s->stream);
    }
    pthread_mutex_unlock(&s->lock);
    NAPI_OK(env, napi_create_bigint_uint64(env, rem, &out));
    return out;
}

/* grpcStreamSetRetryPushback(stream, ms) */
static napi_value grpc_stream_set_retry_pushback(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    js_grpc_stream *s = NULL;
    int32_t ms = 0;
    if (!get_args(env, info, 2, argv) ||
        !get_tagged(env, argv[0], MAGIC_GRPC_STREAM, (void **)&s, "expected gRPC stream handle")) {
        return NULL;
    }
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &ms));
    pthread_mutex_lock(&s->lock);
    if (!s->valid || !s->stream) {
        pthread_mutex_unlock(&s->lock);
        return throw_error(env, "cwist: gRPC stream is closed");
    }
    cwist_grpc_stream_set_retry_pushback(s->stream, ms);
    pthread_mutex_unlock(&s->lock);
    return NULL;
}

/* --- 9. Server-side WebTransport (single process-wide slot) --------------- */

typedef struct js_wt_session {
    uint32_t magic;
    atomic_size_t refs;
    pthread_mutex_t lock;
    bool valid;
    void *session;
} js_wt_session;

typedef struct js_wt_stream {
    uint32_t magic;
    atomic_size_t refs;
    pthread_mutex_t lock;
    bool valid;
    void *stream;
} js_wt_stream;

typedef struct js_wt_session_call {
    uint32_t magic;
    rt_waiter waiter;
    atomic_size_t refs;
    pthread_mutex_t lock;
    pthread_cond_t cv;
    bool valid;
    bool done;
    int32_t status;
    rt_req_snapshot req_snap;
    js_wt_session *session;
} js_wt_session_call;

static pthread_mutex_t g_wt_slot_lock = PTHREAD_MUTEX_INITIALIZER;
static rt_bridge *g_wt_session_bridge = NULL;
static rt_bridge *g_wt_new_stream_bridge = NULL;

static void wt_session_unref(js_wt_session *s) {
    if (atomic_fetch_sub(&s->refs, 1) != 1) return;
    pthread_mutex_destroy(&s->lock);
    free(s);
}

static void wt_stream_unref(js_wt_stream *s) {
    if (atomic_fetch_sub(&s->refs, 1) != 1) return;
    pthread_mutex_destroy(&s->lock);
    free(s);
}

static void wt_session_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    wt_session_unref((js_wt_session *)data);
}

static void wt_stream_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    wt_stream_unref((js_wt_stream *)data);
}

static void wt_call_unref(js_wt_session_call *c) {
    if (atomic_fetch_sub(&c->refs, 1) != 1) return;
    rt_snapshot_free(&c->req_snap);
    if (c->session) wt_session_unref(c->session);
    pthread_cond_destroy(&c->cv);
    pthread_mutex_destroy(&c->lock);
    free(c);
}

static void wt_call_abort(rt_waiter *w) {
    js_wt_session_call *c =
        (js_wt_session_call *)((char *)w - offsetof(js_wt_session_call, waiter));
    pthread_mutex_lock(&c->lock);
    c->valid = false;
    c->done = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->lock);
}

static void wt_reply_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_wt_session_call *c = (js_wt_session_call *)data;
    pthread_mutex_lock(&c->lock);
    c->valid = false;
    c->done = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->lock);
    wt_call_unref(c);
}

/* wtSessionReply(replyHandle, statusCode) */
static napi_value wt_session_reply(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    js_wt_session_call *c = NULL;
    int32_t status = 200;
    if (!get_args(env, info, 2, argv) ||
        !get_tagged(env, argv[0], MAGIC_WT_REPLY, (void **)&c, "expected WT reply handle")) {
        return NULL;
    }
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &status));
    pthread_mutex_lock(&c->lock);
    if (c->valid && !c->done) {
        c->status = status;
        c->valid = false;
        c->done = true;
        pthread_cond_broadcast(&c->cv);
    }
    pthread_mutex_unlock(&c->lock);
    return NULL;
}

static void wt_session_call_js(napi_env env, napi_value js_cb, void *context, void *data) {
    (void)context;
    js_wt_session_call *c = (js_wt_session_call *)data;
    if (!env) {
        wt_call_abort(&c->waiter);
        wt_call_unref(c);
        return;
    }
    napi_value v_req = rt_snapshot_to_js(env, &c->req_snap);
    napi_value v_session, v_reply, undef;
    if (!v_req ||
        make_handle(env, c->session, wt_session_finalize, &TAG_WT_SESSION, &v_session) != napi_ok) {
        wt_call_abort(&c->waiter);
        wt_call_unref(c);
        return;
    }
    atomic_fetch_add(&c->session->refs, 1); /* v_session owns a ref. */
    if (make_handle(env, c, wt_reply_finalize, &TAG_WT_REPLY, &v_reply) != napi_ok ||
        napi_get_undefined(env, &undef) != napi_ok) {
        wt_call_abort(&c->waiter);
        wt_call_unref(c);
        return;
    }
    napi_value argv[3] = {v_req, v_session, v_reply};
    napi_call_function(env, undef, js_cb, 3, argv, NULL);
}

static void wt_session_trampoline(cwist_http_request *req, cwist_http_response *res,
                                  void *session) {
    if (g_in_memory_dispatch) {
        if (res) cwist_http_response_set_status(res, CWIST_HTTP_SERVICE_UNAVAILABLE);
        return;
    }
    pthread_mutex_lock(&g_wt_slot_lock);
    rt_bridge *b = g_wt_session_bridge;
    if (b) rt_bridge_ref(b);
    pthread_mutex_unlock(&g_wt_slot_lock);
    if (!b || atomic_load(&b->dead)) {
        if (b) rt_bridge_unref(b);
        if (res) cwist_http_response_set_status(res, CWIST_HTTP_SERVICE_UNAVAILABLE);
        return;
    }
    js_wt_session *ws = calloc(1, sizeof(*ws));
    js_wt_session_call *c = ws ? calloc(1, sizeof(*c)) : NULL;
    if (!ws || !c) {
        free(ws);
        free(c);
        rt_bridge_unref(b);
        if (res) cwist_http_response_set_status(res, CWIST_HTTP_INTERNAL_ERROR);
        return;
    }
    ws->magic = MAGIC_WT_SESSION;
    atomic_init(&ws->refs, 1);
    pthread_mutex_init(&ws->lock, NULL);
    ws->valid = true;
    ws->session = session;

    c->magic = MAGIC_WT_REPLY;
    c->waiter.abort_fn = wt_call_abort;
    atomic_init(&c->refs, 2);
    pthread_mutex_init(&c->lock, NULL);
    pthread_cond_init(&c->cv, NULL);
    c->valid = true;
    c->status = 200;
    c->session = ws;
    if (!rt_snapshot_fill(&c->req_snap, req)) {
        wt_call_unref(c);
        wt_call_unref(c);
        rt_bridge_unref(b);
        if (res) cwist_http_response_set_status(res, CWIST_HTTP_INTERNAL_ERROR);
        return;
    }
    rt_bridge_add_waiter(b, &c->waiter);
    if (!rt_bridge_post(b, c)) {
        rt_bridge_remove_waiter(b, &c->waiter);
        wt_call_unref(c);
        wt_call_unref(c);
        rt_bridge_unref(b);
        if (res) cwist_http_response_set_status(res, CWIST_HTTP_SERVICE_UNAVAILABLE);
        return;
    }
    pthread_mutex_lock(&c->lock);
    while (!c->done) pthread_cond_wait(&c->cv, &c->lock);
    if (res) cwist_http_response_set_status(res, (cwist_http_status_t)c->status);
    pthread_mutex_unlock(&c->lock);
    rt_bridge_remove_waiter(b, &c->waiter);
    wt_call_unref(c);
    rt_bridge_unref(b);
}

static void wt_new_stream_call_js(napi_env env, napi_value js_cb, void *context, void *data) {
    (void)context;
    js_wt_stream *s = (js_wt_stream *)data;
    if (!env) {
        wt_stream_unref(s);
        return;
    }
    napi_value v_stream, undef;
    if (make_handle(env, s, wt_stream_finalize, &TAG_WT_STREAM, &v_stream) != napi_ok ||
        napi_get_undefined(env, &undef) != napi_ok) {
        wt_stream_unref(s);
        return;
    }
    napi_value argv[1] = {v_stream};
    napi_call_function(env, undef, js_cb, 1, argv, NULL);
}

static void wt_new_stream_trampoline(void *stream, void *user_ctx) {
    rt_bridge *b = (rt_bridge *)user_ctx;
    if (!b || !stream || atomic_load(&b->dead)) return;
    js_wt_stream *s = calloc(1, sizeof(*s));
    if (!s) return;
    s->magic = MAGIC_WT_STREAM;
    atomic_init(&s->refs, 1);
    pthread_mutex_init(&s->lock, NULL);
    s->valid = true;
    s->stream = stream;
    if (!rt_bridge_post(b, s)) {
        wt_stream_unref(s);
    }
}

/* appUseWebTransport(app, handlerOrNull) */
static napi_value app_use_webtransport(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_app *app = unwrap_app(env, argv[0]);
    if (!app) return NULL;
    if (is_null_or_undef(env, argv[1])) {
        cwist_app_use_webtransport(app, NULL);
        pthread_mutex_lock(&g_wt_slot_lock);
        rt_bridge *old = g_wt_session_bridge;
        g_wt_session_bridge = NULL;
        pthread_mutex_unlock(&g_wt_slot_lock);
        if (old) rt_bridge_release_on_js(env, old);
        return NULL;
    }
    if (!require_function(env, argv[1], "WebTransport handler must be a function or null")) {
        return NULL;
    }
    rt_bridge *b = rt_bridge_create(env, argv[1], "cwist_wt_session", wt_session_call_js);
    if (!b) return NULL;
    pthread_mutex_lock(&g_wt_slot_lock);
    rt_bridge *old = g_wt_session_bridge;
    g_wt_session_bridge = b;
    pthread_mutex_unlock(&g_wt_slot_lock);
    cwist_app_use_webtransport(app, wt_session_trampoline);
    if (old) rt_bridge_release_on_js(env, old);
    return NULL;
}

/* appWebTransportSetNewStreamHandler(app, handlerOrNull) */
static napi_value app_wt_set_new_stream_handler(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_app *app = unwrap_app(env, argv[0]);
    if (!app) return NULL;
    cwist_http3_context *ctx = cwist_app_http3_context(app);
    if (!ctx) {
        return throw_error(env, "cwist: HTTP/3 must be enabled before setting WebTransport stream handler");
    }
    if (is_null_or_undef(env, argv[1])) {
        cwist_webtransport_set_new_stream_handler(ctx, NULL, NULL);
        pthread_mutex_lock(&g_wt_slot_lock);
        rt_bridge *old = g_wt_new_stream_bridge;
        g_wt_new_stream_bridge = NULL;
        pthread_mutex_unlock(&g_wt_slot_lock);
        if (old) rt_bridge_release_on_js(env, old);
        return NULL;
    }
    if (!require_function(env, argv[1], "WebTransport stream handler must be a function or null")) {
        return NULL;
    }
    rt_bridge *b = rt_bridge_create(env, argv[1], "cwist_wt_stream", wt_new_stream_call_js);
    if (!b) return NULL;
    pthread_mutex_lock(&g_wt_slot_lock);
    rt_bridge *old = g_wt_new_stream_bridge;
    g_wt_new_stream_bridge = b;
    pthread_mutex_unlock(&g_wt_slot_lock);
    cwist_webtransport_set_new_stream_handler(ctx, wt_new_stream_trampoline, b);
    if (old) rt_bridge_release_on_js(env, old);
    return NULL;
}

/* wtOpenBidiStream(session) -> number */
static napi_value wt_open_bidi_stream(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    js_wt_session *s = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged(env, argv[0], MAGIC_WT_SESSION, (void **)&s, "expected WT session handle")) {
        return NULL;
    }
    pthread_mutex_lock(&s->lock);
    int rc = (s->valid && s->session) ? cwist_webtransport_open_bidi_stream(s->session) : -1;
    pthread_mutex_unlock(&s->lock);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

/* wtOpenUniStream(session) -> number */
static napi_value wt_open_uni_stream(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    js_wt_session *s = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged(env, argv[0], MAGIC_WT_SESSION, (void **)&s, "expected WT session handle")) {
        return NULL;
    }
    pthread_mutex_lock(&s->lock);
    int rc = (s->valid && s->session) ? cwist_webtransport_open_uni_stream(s->session) : -1;
    pthread_mutex_unlock(&s->lock);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

/* wtSendDatagram(session, data) -> number */
static napi_value wt_send_datagram(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    js_wt_session *s = NULL;
    if (!get_args(env, info, 2, argv) ||
        !get_tagged(env, argv[0], MAGIC_WT_SESSION, (void **)&s, "expected WT session handle")) {
        return NULL;
    }
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[1], &owned, &ptr, &len)) return NULL;
    pthread_mutex_lock(&s->lock);
    ssize_t rc = (s->valid && s->session) ? cwist_webtransport_send_datagram(s->session, ptr, len) : -1;
    pthread_mutex_unlock(&s->lock);
    free(owned);
    NAPI_OK(env, napi_create_double(env, (double)rc, &out));
    return out;
}

/* wtMaxDatagramSize(session) -> number */
static napi_value wt_max_datagram_size(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    js_wt_session *s = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged(env, argv[0], MAGIC_WT_SESSION, (void **)&s, "expected WT session handle")) {
        return NULL;
    }
    pthread_mutex_lock(&s->lock);
    size_t sz = (s->valid && s->session) ? cwist_webtransport_max_datagram_size(s->session) : 0;
    pthread_mutex_unlock(&s->lock);
    NAPI_OK(env, napi_create_double(env, (double)sz, &out));
    return out;
}

/* wtCloseSession(session, code, reasonOrNull) -> number */
static napi_value wt_close_session(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    js_wt_session *s = NULL;
    if (!get_args(env, info, 3, argv) ||
        !get_tagged(env, argv[0], MAGIC_WT_SESSION, (void **)&s, "expected WT session handle")) {
        return NULL;
    }
    uint64_t code = 0;
    napi_valuetype ct = napi_undefined;
    if (napi_typeof(env, argv[1], &ct) != napi_ok) {
        return throw_error(env, "cwist: cannot inspect close code");
    }
    if (ct == napi_bigint) {
        bool lossless = false;
        if (napi_get_value_bigint_uint64(env, argv[1], &code, &lossless) != napi_ok || !lossless) {
            napi_throw_range_error(env, NULL, "code must fit in uint64");
            return NULL;
        }
    } else {
        int64_t num = 0;
        if (napi_get_value_int64(env, argv[1], &num) != napi_ok || num < 0) {
            napi_throw_range_error(env, NULL, "code must be a non-negative integer or BigInt");
            return NULL;
        }
        code = (uint64_t)num;
    }
    char *reason = NULL;
    if (!read_optional_text(env, argv[2], &reason)) return NULL;
    pthread_mutex_lock(&s->lock);
    int rc = -1;
    if (s->valid && s->session) {
        void *raw = s->session;
        s->valid = false;
        s->session = NULL;
        rc = cwist_webtransport_close_session(raw, code, reason);
    }
    pthread_mutex_unlock(&s->lock);
    free(reason);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

/* wtStreamRead(stream, maxBytes) -> Buffer | null */
static napi_value wt_stream_read(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    js_wt_stream *s = NULL;
    uint32_t max_bytes = 0;
    if (!get_args(env, info, 2, argv) ||
        !get_tagged(env, argv[0], MAGIC_WT_STREAM, (void **)&s, "expected WT stream handle")) {
        return NULL;
    }
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &max_bytes));
    if (max_bytes == 0 || max_bytes > 16u * 1024u * 1024u) {
        napi_throw_range_error(env, NULL, "maxBytes must be between 1 and 16777216");
        return NULL;
    }
    uint8_t *buf = malloc(max_bytes);
    if (!buf) return throw_error(env, "cwist: out of memory");
    pthread_mutex_lock(&s->lock);
    ssize_t n = (s->valid && s->stream) ? cwist_webtransport_read(s->stream, buf, max_bytes) : -1;
    pthread_mutex_unlock(&s->lock);
    if (n <= 0) {
        free(buf);
        if (n == 0) {
            NAPI_OK(env, napi_get_null(env, &out));
            return out;
        }
        return throw_error(env, "cwist_webtransport_read failed");
    }
    napi_status st = napi_create_buffer_copy(env, (size_t)n, buf, NULL, &out);
    free(buf);
    if (st != napi_ok) return throw_error(env, "cwist: cannot allocate read Buffer");
    return out;
}

/* wtStreamWrite(stream, data) -> number */
static napi_value wt_stream_write(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    js_wt_stream *s = NULL;
    if (!get_args(env, info, 2, argv) ||
        !get_tagged(env, argv[0], MAGIC_WT_STREAM, (void **)&s, "expected WT stream handle")) {
        return NULL;
    }
    unsigned char *owned = NULL;
    const void *ptr = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[1], &owned, &ptr, &len)) return NULL;
    pthread_mutex_lock(&s->lock);
    ssize_t n = (s->valid && s->stream) ? cwist_webtransport_write(s->stream, ptr, len) : -1;
    pthread_mutex_unlock(&s->lock);
    free(owned);
    NAPI_OK(env, napi_create_double(env, (double)n, &out));
    return out;
}

/* wtStreamFlush(stream) -> number */
static napi_value wt_stream_flush(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    js_wt_stream *s = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged(env, argv[0], MAGIC_WT_STREAM, (void **)&s, "expected WT stream handle")) {
        return NULL;
    }
    pthread_mutex_lock(&s->lock);
    int rc = (s->valid && s->stream) ? cwist_webtransport_flush(s->stream) : -1;
    pthread_mutex_unlock(&s->lock);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

/* wtStreamClose(stream) -> number */
static napi_value wt_stream_close(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    js_wt_stream *s = NULL;
    if (!get_args(env, info, 1, argv) ||
        !get_tagged(env, argv[0], MAGIC_WT_STREAM, (void **)&s, "expected WT stream handle")) {
        return NULL;
    }
    pthread_mutex_lock(&s->lock);
    int rc = -1;
    if (s->valid && s->stream) {
        void *raw = s->stream;
        s->valid = false;
        s->stream = NULL;
        rc = cwist_webtransport_close_stream(raw);
    }
    pthread_mutex_unlock(&s->lock);
    NAPI_OK(env, napi_create_int32(env, rc, &out));
    return out;
}

/* --- Module registration -------------------------------------------------- */

bool register_app_realtime(napi_env env, napi_value exports) {
    const napi_property_descriptor functions[] = {
        /* RDBMS mount & App helpers */
        {"appRdbmsMountRuntime", NULL, app_rdbms_mount_runtime, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"appDispatchMemory", NULL, app_dispatch_memory, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appSetErrorHandler", NULL, app_set_error_handler, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"errReplyFinish", NULL, err_reply_finish, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appGrpcRoutesClone", NULL, app_grpc_routes_clone, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"appGrpcRoutesDestroy", NULL, app_grpc_routes_destroy, NULL, NULL, NULL, napi_enumerable,
         NULL},
        /* GraphQL WS on App */
        {"appGraphqlWs", NULL, app_graphql_ws, NULL, NULL, NULL, napi_enumerable, NULL},
        /* Server-side sync WebSocket */
        {"appWs", NULL, app_ws, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wsSyncSend", NULL, ws_sync_send, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wsSyncReceive", NULL, ws_sync_receive, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wsSyncClose", NULL, ws_sync_close, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wsSyncRequest", NULL, ws_sync_request, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wsSyncDone", NULL, ws_sync_done, NULL, NULL, NULL, napi_enumerable, NULL},
        /* Server-side async WebSocket */
        {"appWsAsync", NULL, app_ws_async, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wsAsyncSend", NULL, ws_async_send, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wsAsyncClose", NULL, ws_async_close, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wsAsyncRequest", NULL, ws_async_request, NULL, NULL, NULL, napi_enumerable, NULL},
        /* Live server SSE streaming */
        {"appSseRoute", NULL, app_sse_route, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sseStreamSend", NULL, sse_stream_send, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sseStreamComment", NULL, sse_stream_comment, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sseStreamWrite", NULL, sse_stream_write, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sseStreamClose", NULL, sse_stream_close, NULL, NULL, NULL, napi_enumerable, NULL},
        /* Server-side gRPC */
        {"appGrpcUnary", NULL, app_grpc_unary, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcUnaryReply", NULL, grpc_unary_reply, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appGrpcStream", NULL, app_grpc_stream, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcStreamRecv", NULL, grpc_stream_recv, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcStreamSend", NULL, grpc_stream_send, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcStreamClose", NULL, grpc_stream_close, NULL, NULL, NULL, napi_enumerable, NULL},
        {"grpcStreamCancelled", NULL, grpc_stream_cancelled, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"grpcStreamDeadlineRemainingMs", NULL, grpc_stream_deadline_remaining_ms, NULL, NULL,
         NULL, napi_enumerable, NULL},
        {"grpcStreamSetRetryPushback", NULL, grpc_stream_set_retry_pushback, NULL, NULL, NULL,
         napi_enumerable, NULL},
        /* Server-side WebTransport */
        {"appUseWebTransport", NULL, app_use_webtransport, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"appWebTransportSetNewStreamHandler", NULL, app_wt_set_new_stream_handler, NULL, NULL,
         NULL, napi_enumerable, NULL},
        {"wtSessionReply", NULL, wt_session_reply, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wtOpenBidiStream", NULL, wt_open_bidi_stream, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wtOpenUniStream", NULL, wt_open_uni_stream, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wtSendDatagram", NULL, wt_send_datagram, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wtMaxDatagramSize", NULL, wt_max_datagram_size, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wtCloseSession", NULL, wt_close_session, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wtStreamRead", NULL, wt_stream_read, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wtStreamWrite", NULL, wt_stream_write, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wtStreamFlush", NULL, wt_stream_flush, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wtStreamClose", NULL, wt_stream_close, NULL, NULL, NULL, napi_enumerable, NULL},
    };
    return define_functions(env, exports, functions, sizeof(functions) / sizeof(functions[0]));
}
