/**
 * @file server_extra.c
 * @brief Node-API wrappers for HTTP helpers, HTTPS/TLS context and metrics,
 *        HTTP/2 flow control, HTTP/3 server config, healthz, metrics, mux,
 *        middleware, reactor, io_queue, conn registry, stream requests,
 *        sockets, app helpers, and multiport descriptors.
 */
#include "util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* Type tags stored at the start of every native handle in this module. */
#define MAGIC_EXTRA_APP   0x43574150u
#define MAGIC_HTTP_REQ    0x43575251u
#define MAGIC_HTTP_RES    0x43575253u
#define MAGIC_HTTPS_CTX   0x43575458u
#define MAGIC_HTTP2_FC    0x43574632u
#define MAGIC_HTTP2_SFC   0x43575332u
#define MAGIC_HTTP3_CTX   0x43574833u
#define MAGIC_MUX_ROUTER  0x43574D52u
#define MAGIC_MUX_GROUP   0x43574D47u
#define MAGIC_MUX_ROUTE   0x43574D54u
#define MAGIC_MIDDLEWARE  0x43574D57u
#define MAGIC_REACTOR     0x43575243u
#define MAGIC_REACTOR_TMR 0x43575254u
#define MAGIC_IO_QUEUE    0x4357494Fu
#define MAGIC_CONN_TOKEN  0x43574354u
#define MAGIC_STREAM_REQ  0x43575352u
#define MAGIC_OPAQUE_PTR  0x43574F50u

#define OPAQUE_DB         1u
#define OPAQUE_DB_POOL    2u
#define OPAQUE_REDIS_POOL 3u
#define OPAQUE_SCHEDULER  4u

#define MAX_BIND_FIELDS   32u
#define MAX_BIND_RULES    16u
#define BIND_STR_CAP      256u
#define MAX_HTML_DEPTH    32
#define MAX_CORS_ORIGINS  64u
#define MAX_WS_ORIGINS    64u
#define MAX_HEALTH_PROBES 32u

/* --- Generic helpers ------------------------------------------------------ */

static const napi_type_tag TAG_EXTRA_APP = {0x9f3a074721c677f8ULL, 0x6d41009d11eaa73bULL};
static const napi_type_tag TAG_HTTP_REQ = {0xf89861f63ae264f1ULL, 0xc2c3d66477982585ULL};
static const napi_type_tag TAG_HTTP_RES = {0x8d1503a9cce35290ULL, 0x6ab75f1b9bcb6269ULL};
static const napi_type_tag TAG_HTTPS_CTX = {0xe7c35e3af576896aULL, 0xe288fd0d4aef7d2fULL};
static const napi_type_tag TAG_HTTP2_FC = {0xbb3a6a53b794bc19ULL, 0x44f40f96d965467bULL};
static const napi_type_tag TAG_HTTP2_SFC = {0x131be98a77b9b049ULL, 0xc9941869cb202a42ULL};
static const napi_type_tag TAG_HTTP3_CTX = {0xa15228f4fad71654ULL, 0xa63da43b7ed45619ULL};
static const napi_type_tag TAG_MUX_ROUTER = {0x99e6d017a30d5131ULL, 0x855bb270c103f934ULL};
static const napi_type_tag TAG_MUX_GROUP = {0x7c6bbcf9288f00f5ULL, 0x389765eed71193feULL};
static const napi_type_tag TAG_MUX_ROUTE = {0x5416c6f9d78080a2ULL, 0x42be7d7d2b07717fULL};
static const napi_type_tag TAG_MIDDLEWARE = {0xf29d27513a2e5389ULL, 0x29afbbeaaa017df3ULL};
static const napi_type_tag TAG_REACTOR = {0x42ea34bb137924c7ULL, 0xde5e65912a36d41bULL};
static const napi_type_tag TAG_REACTOR_TMR = {0xe6e7f725821060b7ULL, 0xc47fb50b81b1cbacULL};
static const napi_type_tag TAG_IO_QUEUE = {0xd08f7e2eefa29e92ULL, 0xfb0044880d6f68e2ULL};
static const napi_type_tag TAG_CONN_TOKEN = {0x1e7929f7bf72d21eULL, 0xd7be0f5830607918ULL};
static const napi_type_tag TAG_STREAM_REQ = {0xdf239df9586f45e1ULL, 0x97ec4391133f51f7ULL};
static const napi_type_tag TAG_OPAQUE_PTR = {0xe2587908856c5907ULL, 0xe1e34a55529b548dULL};

static const napi_type_tag *tag_for_magic(uint32_t magic) {
    switch (magic) {
        case MAGIC_EXTRA_APP: return &TAG_EXTRA_APP;
        case MAGIC_HTTP_REQ: return &TAG_HTTP_REQ;
        case MAGIC_HTTP_RES: return &TAG_HTTP_RES;
        case MAGIC_HTTPS_CTX: return &TAG_HTTPS_CTX;
        case MAGIC_HTTP2_FC: return &TAG_HTTP2_FC;
        case MAGIC_HTTP2_SFC: return &TAG_HTTP2_SFC;
        case MAGIC_HTTP3_CTX: return &TAG_HTTP3_CTX;
        case MAGIC_MUX_ROUTER: return &TAG_MUX_ROUTER;
        case MAGIC_MUX_GROUP: return &TAG_MUX_GROUP;
        case MAGIC_MUX_ROUTE: return &TAG_MUX_ROUTE;
        case MAGIC_MIDDLEWARE: return &TAG_MIDDLEWARE;
        case MAGIC_REACTOR: return &TAG_REACTOR;
        case MAGIC_REACTOR_TMR: return &TAG_REACTOR_TMR;
        case MAGIC_IO_QUEUE: return &TAG_IO_QUEUE;
        case MAGIC_CONN_TOKEN: return &TAG_CONN_TOKEN;
        case MAGIC_STREAM_REQ: return &TAG_STREAM_REQ;
        case MAGIC_OPAQUE_PTR: return &TAG_OPAQUE_PTR;
        default: return NULL;
    }
}

static void *get_tagged_external(napi_env env, napi_value value, uint32_t expected_magic,
                                 const char *label) {
    const napi_type_tag *tag = tag_for_magic(expected_magic);
    if (!tag) {
        napi_throw_type_error(env, NULL, label);
        return NULL;
    }
    return get_handle_ex(env, value, tag, label, true);
}

static bool get_buffer_arg(napi_env env, napi_value value, const uint8_t **data, size_t *len) {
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

static bool is_null_or_undef(napi_env env, napi_value value) {
    napi_valuetype t = napi_undefined;
    if (napi_typeof(env, value, &t) != napi_ok) return true;
    return t == napi_null || t == napi_undefined;
}

static char *get_optional_text(napi_env env, napi_value value, bool *ok) {
    if (is_null_or_undef(env, value)) {
        *ok = true;
        return NULL;
    }
    char *s = get_text(env, value);
    *ok = (s != NULL);
    return s;
}

static bool get_u64_arg(napi_env env, napi_value value, uint64_t *out) {
    napi_valuetype t = napi_undefined;
    if (napi_typeof(env, value, &t) != napi_ok) return false;
    if (t == napi_bigint) {
        bool lossless = false;
        if (napi_get_value_bigint_uint64(env, value, out, &lossless) != napi_ok) {
            napi_throw_type_error(env, NULL, "invalid BigInt argument");
            return false;
        }
        return true;
    }
    if (t == napi_number) {
        double d = 0.0;
        if (napi_get_value_double(env, value, &d) != napi_ok || d < 0.0 ||
            d > 9007199254740991.0) {
            napi_throw_range_error(env, NULL, "expected a non-negative safe integer");
            return false;
        }
        *out = (uint64_t)d;
        return true;
    }
    napi_throw_type_error(env, NULL, "expected a number or BigInt");
    return false;
}

static bool set_bool_prop(napi_env env, napi_value obj, const char *name, bool val) {
    napi_value v;
    return napi_get_boolean(env, val, &v) == napi_ok &&
           napi_set_named_property(env, obj, name, v) == napi_ok;
}

static bool set_i32_prop(napi_env env, napi_value obj, const char *name, int32_t val) {
    napi_value v;
    return napi_create_int32(env, val, &v) == napi_ok &&
           napi_set_named_property(env, obj, name, v) == napi_ok;
}

static bool set_u32_prop(napi_env env, napi_value obj, const char *name, uint32_t val) {
    napi_value v;
    return napi_create_uint32(env, val, &v) == napi_ok &&
           napi_set_named_property(env, obj, name, v) == napi_ok;
}

static bool set_double_prop(napi_env env, napi_value obj, const char *name, double val) {
    napi_value v;
    return napi_create_double(env, val, &v) == napi_ok &&
           napi_set_named_property(env, obj, name, v) == napi_ok;
}

static bool set_str_or_null_prop(napi_env env, napi_value obj, const char *name, const char *val) {
    napi_value v;
    napi_status st = val ? napi_create_string_utf8(env, val, NAPI_AUTO_LENGTH, &v)
                         : napi_get_null(env, &v);
    return st == napi_ok && napi_set_named_property(env, obj, name, v) == napi_ok;
}

static bool check_metric_id(napi_env env, int32_t id) {
    if (id < 0 || id >= (int32_t)CWIST_METRIC_COUNT) {
        napi_throw_range_error(env, NULL, "metric id out of range");
        return false;
    }
    return true;
}

static char **read_string_array(napi_env env, napi_value arr, size_t max_count, size_t *out_count) {
    bool is_arr = false;
    if (napi_is_array(env, arr, &is_arr) != napi_ok || !is_arr) {
        napi_throw_type_error(env, NULL, "expected an array of strings");
        return NULL;
    }
    uint32_t n = 0;
    if (napi_get_array_length(env, arr, &n) != napi_ok) {
        throw_error(env, "cwist: cannot read array length");
        return NULL;
    }
    if (n > max_count) {
        napi_throw_range_error(env, NULL, "array exceeds maximum allowed length");
        return NULL;
    }
    char **list = calloc(n > 0 ? n : 1, sizeof(char *));
    if (!list) {
        throw_error(env, "cwist: out of memory");
        return NULL;
    }
    for (uint32_t i = 0; i < n; i++) {
        napi_value item;
        if (napi_get_element(env, arr, i, &item) != napi_ok) {
            for (uint32_t j = 0; j < i; j++) free(list[j]);
            free(list);
            throw_error(env, "cwist: cannot read array element");
            return NULL;
        }
        list[i] = get_text(env, item);
        if (!list[i]) {
            for (uint32_t j = 0; j < i; j++) free(list[j]);
            free(list);
            return NULL;
        }
    }
    *out_count = n;
    return list;
}

static void free_string_array(char **list, size_t count) {
    if (!list) return;
    for (size_t i = 0; i < count; i++) free(list[i]);
    free(list);
}

static bool get_method_enum(napi_env env, napi_value val, cwist_http_method_t *out) {
    int32_t m = 0;
    if (napi_get_value_int32(env, val, &m) != napi_ok || m < (int32_t)CWIST_HTTP_GET ||
        m > (int32_t)CWIST_HTTP_UNKNOWN) {
        napi_throw_range_error(env, NULL, "invalid HTTP method");
        return false;
    }
    *out = (cwist_http_method_t)m;
    return true;
}

/* --- Handle structs ------------------------------------------------------- */

typedef struct js_extra_app {
    uint32_t magic;
    cwist_app *app;
    bool owned;
} js_extra_app;

typedef struct js_opaque_ptr {
    uint32_t magic;
    uint32_t kind;
    void *ptr;
} js_opaque_ptr;

typedef struct js_http_req {
    uint32_t magic;
    cwist_http_request *req;
    bool owned;
} js_http_req;

typedef struct js_http_res {
    uint32_t magic;
    cwist_http_response *res;
    cwist_arena_t *arena;
    void *pinned_body;
    bool owned;
} js_http_res;

typedef struct js_https_ctx {
    uint32_t magic;
    cwist_https_context *ctx;
} js_https_ctx;

typedef struct js_http2_fc {
    uint32_t magic;
    cwist_http2_flow_control fc;
} js_http2_fc;

typedef struct js_http2_sfc {
    uint32_t magic;
    cwist_http2_stream_flow_control sfc;
} js_http2_sfc;

typedef struct js_http3_ctx {
    uint32_t magic;
    cwist_http3_context *ctx;
    bool owned;
} js_http3_ctx;

typedef struct js_mux_router {
    uint32_t magic;
    cwist_mux_router *router;
    atomic_size_t refs;
    bool destroyed;
} js_mux_router;

typedef struct js_mux_group {
    uint32_t magic;
    js_mux_router *owner;
    cwist_mux_group *group;
} js_mux_group;

typedef struct js_mux_route {
    uint32_t magic;
    js_mux_router *owner;
    cwist_mux_route *route;
} js_mux_route;

typedef struct js_middleware {
    uint32_t magic;
    cwist_middleware_func fn;
    cwist_middleware_func_ex fn_ex;
    void *user_ctx;
    cwist_middleware_ctx_destroy_func destroy;
    bool is_ex;
    bool consumed;
} js_middleware;

typedef struct js_reactor_timer js_reactor_timer;

typedef struct js_reactor {
    uint32_t magic;
    cwist_reactor_t *reactor;
    atomic_size_t refs;
    pthread_t thread;
    atomic_bool running;
    bool join_needed;
    bool destroyed;
    atomic_uint_least64_t event_count;
    atomic_uint_least64_t post_count;
    atomic_int last_fd;
    js_reactor_timer *armed_timers;
    pthread_mutex_t lock;
} js_reactor;

struct js_reactor_timer {
    uint32_t magic;
    cwist_reactor_timer_t timer;
    atomic_size_t refs;
    atomic_uint_least64_t fired_count;
    _Atomic(js_reactor *) owner;
    bool armed_in_list;
    js_reactor_timer *prev;
    js_reactor_timer *next;
};

typedef struct js_io_queue {
    uint32_t magic;
    cwist_io_queue *queue;
    pthread_t thread;
    atomic_bool running;
    bool join_needed;
    atomic_uint_least64_t completed_count;
    pthread_mutex_t lock;
} js_io_queue;

typedef struct js_conn_token {
    uint32_t magic;
    atomic_bool closed;
    atomic_bool tracked;
} js_conn_token;

typedef struct js_stream_req {
    uint32_t magic;
    cwist_stream_req_t *req;
} js_stream_req;

/* --- Finalizers & ref helpers --------------------------------------------- */

static void opaque_ptr_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    free(data);
}

static napi_value wrap_opaque_ptr(napi_env env, uint32_t kind, void *ptr) {
    napi_value out = NULL;
    if (!ptr) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    js_opaque_ptr *p = malloc(sizeof(*p));
    if (!p) return throw_error(env, "cwist: out of memory");
    p->magic = MAGIC_OPAQUE_PTR;
    p->kind = kind;
    p->ptr = ptr;
    if (make_handle(env, p, opaque_ptr_finalize, &TAG_OPAQUE_PTR, &out) != napi_ok) {
        free(p);
        return throw_error(env, "cwist: cannot create opaque handle");
    }
    return out;
}

static void extra_app_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_extra_app *a = (js_extra_app *)data;
    if (a->owned && a->app) cwist_app_destroy(a->app);
    free(a);
}

static napi_value wrap_extra_app(napi_env env, cwist_app *app, bool owned) {
    napi_value out = NULL;
    if (!app) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    js_extra_app *a = calloc(1, sizeof(*a));
    if (!a) {
        if (owned) cwist_app_destroy(app);
        return throw_error(env, "cwist: out of memory");
    }
    a->magic = MAGIC_EXTRA_APP;
    a->app = app;
    a->owned = owned;
    if (make_handle(env, a, extra_app_finalize, &TAG_EXTRA_APP, &out) != napi_ok) {
        if (owned) cwist_app_destroy(app);
        free(a);
        return throw_error(env, "cwist: cannot create app handle");
    }
    return out;
}

static void http_req_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_http_req *r = (js_http_req *)data;
    if (r->owned && r->req) cwist_http_request_destroy(r->req);
    free(r);
}

static napi_value wrap_http_req(napi_env env, cwist_http_request *req, bool owned) {
    napi_value out = NULL;
    js_http_req *r = calloc(1, sizeof(*r));
    if (!r) {
        if (owned && req) cwist_http_request_destroy(req);
        return throw_error(env, "cwist: out of memory");
    }
    r->magic = MAGIC_HTTP_REQ;
    r->req = req;
    r->owned = owned;
    if (make_handle(env, r, http_req_finalize, &TAG_HTTP_REQ, &out) != napi_ok) {
        if (owned && req) cwist_http_request_destroy(req);
        free(r);
        return throw_error(env, "cwist: cannot create request handle");
    }
    return out;
}

static void http_res_release(js_http_res *r) {
    if (!r) return;
    if (r->owned && r->res) {
        cwist_http_response_destroy(r->res);
        r->res = NULL;
    }
    if (r->pinned_body) {
        free(r->pinned_body);
        r->pinned_body = NULL;
    }
    if (r->arena) {
        cwist_arena_destroy(r->arena);
        r->arena = NULL;
    }
}

static void http_res_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_http_res *r = (js_http_res *)data;
    http_res_release(r);
    free(r);
}

static napi_value wrap_http_res(napi_env env, cwist_http_response *res, cwist_arena_t *arena,
                                bool owned) {
    napi_value out = NULL;
    js_http_res *r = calloc(1, sizeof(*r));
    if (!r) {
        if (owned && res) cwist_http_response_destroy(res);
        if (arena) cwist_arena_destroy(arena);
        return throw_error(env, "cwist: out of memory");
    }
    r->magic = MAGIC_HTTP_RES;
    r->res = res;
    r->arena = arena;
    r->owned = owned;
    if (make_handle(env, r, http_res_finalize, &TAG_HTTP_RES, &out) != napi_ok) {
        http_res_release(r);
        free(r);
        return throw_error(env, "cwist: cannot create response handle");
    }
    return out;
}

static void https_ctx_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_https_ctx *c = (js_https_ctx *)data;
    if (c->ctx) cwist_https_destroy_context(c->ctx);
    free(c);
}

static void http3_ctx_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_http3_ctx *c = (js_http3_ctx *)data;
    if (c->owned && c->ctx) cwist_http3_destroy_context(c->ctx);
    free(c);
}

static void simple_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    free(data);
}

static void mux_router_ref(js_mux_router *r) {
    atomic_fetch_add(&r->refs, 1);
}

static void mux_router_unref(js_mux_router *r) {
    if (atomic_fetch_sub(&r->refs, 1) != 1) return;
    if (!r->destroyed && r->router) {
        cwist_mux_router_destroy(r->router);
        r->router = NULL;
    }
    free(r);
}

static void mux_router_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    mux_router_unref((js_mux_router *)data);
}

static void mux_group_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_mux_group *g = (js_mux_group *)data;
    if (g->group) cwist_mux_group_destroy(g->group);
    if (g->owner) mux_router_unref(g->owner);
    free(g);
}

static void mux_route_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_mux_route *rt = (js_mux_route *)data;
    if (rt->owner) mux_router_unref(rt->owner);
    free(rt);
}

static void middleware_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_middleware *m = (js_middleware *)data;
    if (!m->consumed && m->destroy && m->user_ctx) {
        m->destroy(m->user_ctx);
    }
    free(m);
}

static void reactor_ref(js_reactor *r) {
    atomic_fetch_add(&r->refs, 1);
}

static void reactor_stop_internal(js_reactor *r) {
    pthread_t thread;
    bool need_join = false;
    pthread_mutex_lock(&r->lock);
    if (r->reactor && (atomic_load(&r->running) || r->join_needed)) {
        cwist_reactor_stop(r->reactor);
    }
    if (r->join_needed) {
        thread = r->thread;
        r->join_needed = false;
        need_join = true;
    }
    pthread_mutex_unlock(&r->lock);
    if (need_join) pthread_join(thread, NULL);
    atomic_store(&r->running, false);
}

static void reactor_timer_ref(js_reactor_timer *t) {
    atomic_fetch_add(&t->refs, 1);
}

static void reactor_timer_unref(js_reactor_timer *t) {
    if (atomic_fetch_sub(&t->refs, 1) != 1) return;
    free(t);
}

static void reactor_timer_unlink_locked(js_reactor *r, js_reactor_timer *t) {
    if (!t->armed_in_list) return;
    if (t->prev) t->prev->next = t->next;
    else if (r->armed_timers == t) r->armed_timers = t->next;
    if (t->next) t->next->prev = t->prev;
    t->prev = NULL;
    t->next = NULL;
    t->armed_in_list = false;
}

static void reactor_release_armed_timers(js_reactor *r) {
    for (;;) {
        pthread_mutex_lock(&r->lock);
        js_reactor_timer *t = r->armed_timers;
        if (t) {
            reactor_timer_unlink_locked(r, t);
            atomic_store(&t->owner, NULL);
        }
        pthread_mutex_unlock(&r->lock);
        if (!t) break;
        reactor_timer_unref(t);
    }
}

static void reactor_unref(js_reactor *r) {
    if (atomic_fetch_sub(&r->refs, 1) != 1) return;
    reactor_stop_internal(r);
    if (!r->destroyed && r->reactor) {
        cwist_reactor_destroy(r->reactor);
        r->reactor = NULL;
    }
    reactor_release_armed_timers(r);
    pthread_mutex_destroy(&r->lock);
    free(r);
}

static void reactor_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    reactor_unref((js_reactor *)data);
}

static void reactor_timer_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    reactor_timer_unref((js_reactor_timer *)data);
}

static void io_queue_stop_internal(js_io_queue *q) {
    pthread_t thread;
    bool need_join = false;
    pthread_mutex_lock(&q->lock);
    if (q->queue && (atomic_load(&q->running) || q->join_needed)) {
        cwist_io_queue_stop(q->queue);
    }
    if (q->join_needed) {
        thread = q->thread;
        q->join_needed = false;
        need_join = true;
    }
    pthread_mutex_unlock(&q->lock);
    if (need_join) pthread_join(thread, NULL);
    atomic_store(&q->running, false);
}

static void io_queue_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_io_queue *q = (js_io_queue *)data;
    io_queue_stop_internal(q);
    if (q->queue) {
        cwist_io_queue_destroy(q->queue);
        q->queue = NULL;
    }
    pthread_mutex_destroy(&q->lock);
    free(q);
}

static void conn_token_close(void *handle) {
    js_conn_token *t = (js_conn_token *)handle;
    atomic_store(&t->closed, true);
    atomic_store(&t->tracked, false);
}

static void conn_token_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_conn_token *t = (js_conn_token *)data;
    if (atomic_load(&t->tracked)) {
        (void)cwist_conn_registry_untrack(t);
        atomic_store(&t->tracked, false);
    }
    free(t);
}

static void stream_req_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_stream_req *s = (js_stream_req *)data;
    if (s->req) {
        cwist_stream_req_destroy(s->req);
        s->req = NULL;
    }
    free(s);
}

/* --- HTML builder helper -------------------------------------------------- */

static cwist_html_element_t *build_html_element(napi_env env, napi_value val, int depth) {
    if (depth > MAX_HTML_DEPTH) {
        napi_throw_range_error(env, NULL, "HTML element nesting too deep");
        return NULL;
    }
    napi_value v_tag, v_prop;
    if (napi_get_named_property(env, val, "tag", &v_tag) != napi_ok) {
        napi_throw_type_error(env, NULL, "HTML element requires a tag string");
        return NULL;
    }
    char *tag = get_text(env, v_tag);
    if (!tag) return NULL;
    cwist_html_element_t *el = cwist_html_element_create(tag);
    free(tag);
    if (!el) {
        throw_error(env, "cwist_html_element_create failed");
        return NULL;
    }

    if (napi_get_named_property(env, val, "id", &v_prop) == napi_ok &&
        !is_null_or_undef(env, v_prop)) {
        char *id = get_text(env, v_prop);
        if (!id) {
            cwist_html_element_destroy(el);
            return NULL;
        }
        cwist_html_element_set_id(el, id);
        free(id);
    }

    if (napi_get_named_property(env, val, "className", &v_prop) == napi_ok &&
        !is_null_or_undef(env, v_prop)) {
        char *cls = get_text(env, v_prop);
        if (!cls) {
            cwist_html_element_destroy(el);
            return NULL;
        }
        cwist_html_element_add_class(el, cls);
        free(cls);
    }

    if (napi_get_named_property(env, val, "text", &v_prop) == napi_ok &&
        !is_null_or_undef(env, v_prop)) {
        char *text = get_text(env, v_prop);
        if (!text) {
            cwist_html_element_destroy(el);
            return NULL;
        }
        cwist_html_element_set_text(el, text);
        free(text);
    }

    if (napi_get_named_property(env, val, "attrs", &v_prop) == napi_ok &&
        !is_null_or_undef(env, v_prop)) {
        napi_value keys;
        uint32_t n = 0;
        if (napi_get_property_names(env, v_prop, &keys) != napi_ok ||
            napi_get_array_length(env, keys, &n) != napi_ok) {
            cwist_html_element_destroy(el);
            throw_error(env, "cwist: cannot read HTML attrs");
            return NULL;
        }
        for (uint32_t i = 0; i < n; i++) {
            napi_value k, av;
            if (napi_get_element(env, keys, i, &k) != napi_ok ||
                napi_get_property(env, v_prop, k, &av) != napi_ok) {
                cwist_html_element_destroy(el);
                throw_error(env, "cwist: cannot read HTML attr entry");
                return NULL;
            }
            char *key = get_text(env, k);
            char *aval = key ? get_text(env, av) : NULL;
            if (!aval) {
                free(key);
                cwist_html_element_destroy(el);
                return NULL;
            }
            cwist_html_element_add_attr(el, key, aval);
            free(aval);
            free(key);
        }
    }

    if (napi_get_named_property(env, val, "children", &v_prop) == napi_ok &&
        !is_null_or_undef(env, v_prop)) {
        bool is_arr = false;
        uint32_t n = 0;
        if (napi_is_array(env, v_prop, &is_arr) != napi_ok || !is_arr ||
            napi_get_array_length(env, v_prop, &n) != napi_ok) {
            cwist_html_element_destroy(el);
            napi_throw_type_error(env, NULL, "HTML children must be an array");
            return NULL;
        }
        for (uint32_t i = 0; i < n; i++) {
            napi_value cv;
            if (napi_get_element(env, v_prop, i, &cv) != napi_ok) {
                cwist_html_element_destroy(el);
                throw_error(env, "cwist: cannot read HTML child");
                return NULL;
            }
            cwist_html_element_t *child = build_html_element(env, cv, depth + 1);
            if (!child) {
                cwist_html_element_destroy(el);
                return NULL;
            }
            cwist_html_element_add_child(el, child);
        }
    }

    return el;
}

static cwist_html_element_t *layout_wrap_render(const void *props,
                                                cwist_html_element_t **children,
                                                size_t child_count) {
    const char *tag = props ? (const char *)props : "main";
    cwist_html_element_t *root = cwist_html_element_create(tag);
    if (!root) {
        for (size_t i = 0; i < child_count; i++) {
            if (children[i]) cwist_html_element_destroy(children[i]);
        }
        return NULL;
    }
    for (size_t i = 0; i < child_count; i++) {
        if (children[i]) cwist_html_element_add_child(root, children[i]);
    }
    return root;
}

/* --- HTTP helpers --------------------------------------------------------- */

static napi_value http_format_date(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    double epoch = 0.0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_double(env, argv[0], &epoch));
    char buf[64];
    buf[0] = '\0';
    cwist_http_format_date((time_t)epoch, buf, sizeof(buf));
    NAPI_OK(env, napi_create_string_utf8(env, buf, NAPI_AUTO_LENGTH, &out));
    return out;
}

static napi_value http_parse_date(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *s = get_text(env, argv[0]);
    if (!s) return NULL;
    time_t t = cwist_http_parse_date(s);
    free(s);
    NAPI_OK(env, napi_create_double(env, (double)t, &out));
    return out;
}

static napi_value http_string_to_method_len(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *s = get_text(env, argv[0]);
    if (!s) return NULL;
    cwist_http_method_t m = cwist_http_string_to_method_len(s, strlen(s));
    free(s);
    NAPI_OK(env, napi_create_int32(env, (int32_t)m, &out));
    return out;
}

static napi_value http_parse_request(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *raw = get_text(env, argv[0]);
    if (!raw) return NULL;
    cwist_http_request *req = cwist_http_parse_request(raw);
    free(raw);
    if (!req) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    return wrap_http_req(env, req, true);
}

static napi_value http_parse_request_len(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    const uint8_t *data = NULL;
    size_t len = 0;
    if (!get_args(env, info, 1, argv) || !get_buffer_arg(env, argv[0], &data, &len)) return NULL;
    cwist_http_request *req = cwist_http_parse_request_len((const char *)data, len);
    if (!req) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    return wrap_http_req(env, req, true);
}

static napi_value http_request_create_js(napi_env env, napi_callback_info info) {
    (void)info;
    cwist_http_request *req = cwist_http_request_create();
    if (!req) return throw_error(env, "cwist_http_request_create failed");
    return wrap_http_req(env, req, true);
}

static napi_value http_request_destroy_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r) return NULL;
    if (r->owned && r->req) {
        cwist_http_request_destroy(r->req);
        r->req = NULL;
    }
    return NULL;
}

static napi_value http_request_info(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    size_t path_len = 0, query_len = 0, ver_len = 0, body_len = 0;
    const char *path = cwist_http_request_path(r->req, &path_len);
    const char *query = cwist_http_request_query(r->req, &query_len);
    const char *ver = cwist_http_request_version(r->req, &ver_len);
    const char *body = cwist_http_request_body(r->req, &body_len);
    cwist_http_method_t method = cwist_http_request_method(r->req);

    napi_value v_path, v_query, v_ver, v_body;
    if (napi_create_object(env, &out) != napi_ok ||
        !set_i32_prop(env, out, "method", (int32_t)method) ||
        (path ? napi_create_string_utf8(env, path, path_len, &v_path)
              : napi_get_null(env, &v_path)) != napi_ok ||
        napi_set_named_property(env, out, "path", v_path) != napi_ok ||
        (query ? napi_create_string_utf8(env, query, query_len, &v_query)
               : napi_get_null(env, &v_query)) != napi_ok ||
        napi_set_named_property(env, out, "query", v_query) != napi_ok ||
        (ver ? napi_create_string_utf8(env, ver, ver_len, &v_ver)
             : napi_get_null(env, &v_ver)) != napi_ok ||
        napi_set_named_property(env, out, "version", v_ver) != napi_ok ||
        napi_create_buffer_copy(env, body_len, body ? body : "", NULL, &v_body) != napi_ok ||
        napi_set_named_property(env, out, "body", v_body) != napi_ok) {
        return throw_error(env, "cwist: cannot build request info");
    }
    return out;
}

static napi_value http_request_add_header(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    char *key = get_text(env, argv[1]);
    char *val = key ? get_text(env, argv[2]) : NULL;
    if (!val) {
        free(key);
        return NULL;
    }
    bool failed = take_error(cwist_http_header_add(&r->req->headers, key, val));
    free(val);
    free(key);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value http_request_remove_header(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    char *key = get_text(env, argv[1]);
    if (!key) return NULL;
    size_t removed = cwist_http_header_remove(&r->req->headers, key);
    free(key);
    NAPI_OK(env, napi_create_uint32(env, (uint32_t)removed, &out));
    return out;
}

static napi_value http_request_header_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    char *name = get_text(env, argv[1]);
    if (!name) return NULL;
    const char *val = cwist_http_request_header(r->req, name);
    free(name);
    if (val) {
        NAPI_OK(env, napi_create_string_utf8(env, val, NAPI_AUTO_LENGTH, &out));
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

static napi_value http_request_query_param_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    char *name = get_text(env, argv[1]);
    if (!name) return NULL;
    const char *val = cwist_http_request_query_param(r->req, name);
    free(name);
    if (val) {
        NAPI_OK(env, napi_create_string_utf8(env, val, NAPI_AUTO_LENGTH, &out));
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

static napi_value http_request_path_param_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    char *name = get_text(env, argv[1]);
    if (!name) return NULL;
    const char *val = cwist_http_request_path_param(r->req, name);
    free(name);
    if (val) {
        NAPI_OK(env, napi_create_string_utf8(env, val, NAPI_AUTO_LENGTH, &out));
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

static napi_value http_request_app_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    cwist_app *app = cwist_http_request_app(r->req);
    return wrap_extra_app(env, app, false);
}

static napi_value http_request_db_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    cwist_db *db = cwist_http_request_db(r->req);
    return wrap_opaque_ptr(env, OPAQUE_DB, db);
}

static napi_value http_request_client_ip_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    cwist_sstring *ip = cwist_http_request_client_ip(r->req);
    if (!ip || !ip->data) {
        if (ip) cwist_sstring_destroy(ip);
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_status st = napi_create_string_utf8(env, ip->data, ip->size, &out);
    cwist_sstring_destroy(ip);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create IP string");
    return out;
}

static napi_value http_request_wants_fragment_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    NAPI_OK(env, napi_get_boolean(env, cwist_http_request_wants_fragment(r->req), &out));
    return out;
}

static napi_value http_request_fragment_target_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    const char *target = cwist_http_request_fragment_target(r->req);
    if (target) {
        NAPI_OK(env, napi_create_string_utf8(env, target, NAPI_AUTO_LENGTH, &out));
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

static napi_value http_response_create_js(napi_env env, napi_callback_info info) {
    (void)info;
    cwist_http_response *res = cwist_http_response_create();
    if (!res) return throw_error(env, "cwist_http_response_create failed");
    return wrap_http_res(env, res, NULL, true);
}

static napi_value http_response_create_in_arena_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    uint32_t gen_bytes = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[0], &gen_bytes));
    cwist_arena_t *arena = cwist_arena_create((size_t)gen_bytes);
    if (!arena) return throw_error(env, "cwist_arena_create failed");
    cwist_http_response *res = cwist_http_response_create_in_arena(arena);
    if (!res) {
        cwist_arena_destroy(arena);
        return throw_error(env, "cwist_http_response_create_in_arena failed");
    }
    return wrap_http_res(env, res, arena, true);
}

static napi_value http_response_destroy_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r) return NULL;
    http_res_release(r);
    return NULL;
}

static napi_value http_response_set_status_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t status = 200;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &status));
    cwist_http_response_set_status(r->res, (cwist_http_status_t)status);
    return NULL;
}

static napi_value http_response_status_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    NAPI_OK(env, napi_create_int32(env, (int32_t)cwist_http_response_status(r->res), &out));
    return out;
}

static napi_value http_response_add_header_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    char *key = get_text(env, argv[1]);
    char *val = key ? get_text(env, argv[2]) : NULL;
    if (!val) {
        free(key);
        return NULL;
    }
    bool failed = take_error(cwist_http_response_header_add(r->res, key, val));
    free(val);
    free(key);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value http_response_remove_header(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    char *key = get_text(env, argv[1]);
    if (!key) return NULL;
    size_t removed = cwist_http_header_remove(&r->res->headers, key);
    free(key);
    NAPI_OK(env, napi_create_uint32(env, (uint32_t)removed, &out));
    return out;
}

static napi_value http_response_header_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    char *name = get_text(env, argv[1]);
    if (!name) return NULL;
    const char *val = cwist_http_response_header(r->res, name);
    free(name);
    if (val) {
        NAPI_OK(env, napi_create_string_utf8(env, val, NAPI_AUTO_LENGTH, &out));
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

static napi_value http_response_set_body_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    const uint8_t *data = NULL;
    size_t len = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    if (!get_buffer_arg(env, argv[1], &data, &len)) return NULL;
    int rc = cwist_http_response_set_body(r->res, data, len);
    if (rc == 0 && r->pinned_body) {
        free(r->pinned_body);
        r->pinned_body = NULL;
    }
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

static napi_value http_response_body_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    size_t len = 0;
    const void *body = cwist_http_response_body(r->res, &len);
    NAPI_OK(env, napi_create_buffer_copy(env, len, body ? body : "", NULL, &out));
    return out;
}

static napi_value http_response_set_body_ptr_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    const uint8_t *data = NULL;
    size_t len = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    if (!get_buffer_arg(env, argv[1], &data, &len)) return NULL;
    void *copy = NULL;
    if (len > 0) {
        copy = malloc(len);
        if (!copy) return throw_error(env, "cwist: out of memory");
        memcpy(copy, data, len);
    }
    (void)cwist_http_response_set_body(r->res, NULL, 0);
    free(r->pinned_body);
    r->pinned_body = copy;
    cwist_http_response_set_body_ptr(r->res, copy, len);
    return NULL;
}

static void js_body_cleanup(const void *ptr, size_t len, void *ctx) {
    (void)len;
    (void)ctx;
    free((void *)ptr);
}

static napi_value http_response_set_body_ptr_managed_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    const uint8_t *data = NULL;
    size_t len = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    if (!get_buffer_arg(env, argv[1], &data, &len)) return NULL;
    void *copy = NULL;
    if (len > 0) {
        copy = malloc(len);
        if (!copy) return throw_error(env, "cwist: out of memory");
        memcpy(copy, data, len);
    }
    (void)cwist_http_response_set_body(r->res, NULL, 0);
    free(r->pinned_body);
    r->pinned_body = NULL;
    cwist_http_response_set_body_ptr_managed(r->res, copy, len, js_body_cleanup, NULL);
    return NULL;
}

static napi_value http_response_set_alt_svc_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    bool ok = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    char *alt_svc = get_optional_text(env, argv[1], &ok);
    if (!ok) return NULL;
    cwist_http_response_set_alt_svc(r->res, alt_svc);
    free(alt_svc);
    return NULL;
}

static napi_value http_response_add_security_headers_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    cwist_http_response_add_security_headers(r->res);
    return NULL;
}

static napi_value http_response_add_hsts_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    cwist_http_response_add_hsts(r->res);
    return NULL;
}

static napi_value http_response_set_html_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    bool document = false;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    NAPI_OK(env, napi_get_value_bool(env, argv[2], &document));
    cwist_html_element_t *el = build_html_element(env, argv[1], 0);
    if (!el) return NULL;
    int rc = cwist_http_response_set_html(r->res, el, document);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

static napi_value http_response_set_view_js(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    bool ok = false;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_http_req *rq = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    js_http_res *rs = rq ? get_tagged_external(env, argv[1], MAGIC_HTTP_RES,
                                               "expected HttpResponse")
                         : NULL;
    if (!rq || !rs) return NULL;
    if (!rq->req || !rs->res) return throw_error(env, "cwist: request or response is destroyed");
    char *layout_tag = get_optional_text(env, argv[3], &ok);
    if (!ok) return NULL;
    cwist_html_element_t *el = build_html_element(env, argv[2], 0);
    if (!el) {
        free(layout_tag);
        return NULL;
    }
    cwist_html_component_t *layout = NULL;
    if (layout_tag && layout_tag[0]) {
        layout = cwist_html_component_create("js-layout", layout_wrap_render);
    }
    int rc = cwist_http_response_set_view(rq->req, rs->res, el, layout,
                                          layout ? layout_tag : NULL);
    if (layout) cwist_html_component_destroy(layout);
    free(layout_tag);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

static napi_value http_response_add_oob_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_http_req *rq = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    js_http_res *rs = rq ? get_tagged_external(env, argv[1], MAGIC_HTTP_RES,
                                               "expected HttpResponse")
                         : NULL;
    if (!rq || !rs) return NULL;
    if (!rq->req || !rs->res) return throw_error(env, "cwist: request or response is destroyed");
    cwist_html_element_t *el = build_html_element(env, argv[2], 0);
    if (!el) return NULL;
    int rc = cwist_http_response_add_oob(rq->req, rs->res, el);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

static napi_value http_response_html_redirect_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_http_req *rq = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    js_http_res *rs = rq ? get_tagged_external(env, argv[1], MAGIC_HTTP_RES,
                                               "expected HttpResponse")
                         : NULL;
    if (!rq || !rs) return NULL;
    if (!rq->req || !rs->res) return throw_error(env, "cwist: request or response is destroyed");
    char *location = get_text(env, argv[2]);
    if (!location) return NULL;
    int rc = cwist_http_response_html_redirect(rq->req, rs->res, location);
    free(location);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

static napi_value http_response_send_file_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    bool ok = false;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    char *path = get_text(env, argv[1]);
    if (!path) return NULL;
    char *hint = get_optional_text(env, argv[2], &ok);
    if (!ok) {
        free(path);
        return NULL;
    }
    size_t sz = 0;
    bool failed = take_error(cwist_http_response_send_file(r->res, path, hint, &sz));
    free(hint);
    free(path);
    if (failed) return throw_error(env, "cwist_http_response_send_file failed");
    NAPI_OK(env, napi_create_double(env, (double)sz, &out));
    return out;
}

static napi_value http_response_serialize_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    char *buf = NULL;
    size_t len = 0;
    if (cwist_http_response_serialize(r->res, &buf, &len) != 0 || !buf) {
        return throw_error(env, "cwist_http_response_serialize failed");
    }
    napi_status st = napi_create_buffer_copy(env, len, buf, NULL, &out);
    cwist_free(buf);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create Buffer");
    return out;
}

static napi_value http_response_serialize_headers_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    const size_t cap = 65536u;
    char *buf = malloc(cap);
    if (!buf) return throw_error(env, "cwist: out of memory");
    size_t written = cwist_http_serialize_headers(r->res, buf, cap);
    if (written == 0) {
        free(buf);
        return throw_error(env, "cwist_http_serialize_headers failed");
    }
    napi_status st = napi_create_string_latin1(env, buf, written, &out);
    free(buf);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create headers string");
    return out;
}

static napi_value http_response_stringify_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    cwist_sstring *s = cwist_http_stringify_response(r->res);
    if (!s || !s->data) {
        if (s) cwist_sstring_destroy(s);
        return throw_error(env, "cwist_http_stringify_response failed");
    }
    napi_status st = napi_create_string_utf8(env, s->data, s->size, &out);
    cwist_sstring_destroy(s);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create response string");
    return out;
}

static napi_value http_response_stream_begin_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    NAPI_OK(env, napi_get_boolean(env, cwist_http_response_stream_begin(r->res) == 0, &out));
    return out;
}

static napi_value http_response_stream_write_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    const uint8_t *data = NULL;
    size_t len = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    if (!get_buffer_arg(env, argv[1], &data, &len)) return NULL;
    int rc = cwist_http_response_stream_write(r->res, (const char *)data, len);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

static napi_value http_response_stream_end_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    NAPI_OK(env, napi_get_boolean(env, cwist_http_response_stream_end(r->res) == 0, &out));
    return out;
}

static napi_value http_continuation_shed_count_js(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value out;
    NAPI_OK(env, napi_create_double(env, (double)cwist_http_continuation_shed_count(), &out));
    return out;
}

static napi_value http_inflight_count_js(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value out;
    NAPI_OK(env, napi_create_double(env, (double)cwist_http_inflight_count(), &out));
    return out;
}

/* --- HTTPS context & metrics ---------------------------------------------- */

static napi_value https_init_context_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], handle = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    char *cert = get_text(env, argv[0]);
    char *key = cert ? get_text(env, argv[1]) : NULL;
    if (!key) {
        free(cert);
        return NULL;
    }
    cwist_https_context *ctx = NULL;
    bool failed = take_error(cwist_https_init_context(&ctx, cert, key));
    free(key);
    free(cert);
    if (failed || !ctx) {
        if (ctx) cwist_https_destroy_context(ctx);
        return throw_error(env, "cwist_https_init_context failed");
    }
    js_https_ctx *c = calloc(1, sizeof(*c));
    if (!c) {
        cwist_https_destroy_context(ctx);
        return throw_error(env, "cwist: out of memory");
    }
    c->magic = MAGIC_HTTPS_CTX;
    c->ctx = ctx;
    if (make_handle(env, c, https_ctx_finalize, &TAG_HTTPS_CTX, &handle) != napi_ok) {
        cwist_https_destroy_context(ctx);
        free(c);
        return throw_error(env, "cwist: cannot create HTTPS context handle");
    }
    return handle;
}

static napi_value https_init_context_with_options_js(napi_env env, napi_callback_info info) {
    napi_value argv[5], handle = NULL;
    bool enable_http2 = false, enable_http3 = false;
    if (!get_args(env, info, 5, argv)) return NULL;
    char *cert = get_text(env, argv[0]);
    char *key = cert ? get_text(env, argv[1]) : NULL;
    if (!key) {
        free(cert);
        return NULL;
    }
    if (napi_get_value_bool(env, argv[2], &enable_http2) != napi_ok ||
        napi_get_value_bool(env, argv[3], &enable_http3) != napi_ok) {
        free(key);
        free(cert);
        return throw_error(env, "cwist: expected boolean HTTP/2 and HTTP/3 flags");
    }
    cwist_app *app = NULL;
    if (!is_null_or_undef(env, argv[4])) {
        js_extra_app *a = get_tagged_external(env, argv[4], MAGIC_EXTRA_APP, "expected ExtraApp");
        if (!a) {
            free(key);
            free(cert);
            return NULL;
        }
        app = a->app;
    }
    cwist_https_options opts = {
        .enable_http2 = enable_http2,
        .enable_http3 = enable_http3,
    };
    cwist_https_context *ctx = NULL;
    bool failed = take_error(cwist_https_init_context_with_options(&ctx, cert, key, &opts, app));
    free(key);
    free(cert);
    if (failed || !ctx) {
        if (ctx) cwist_https_destroy_context(ctx);
        return throw_error(env, "cwist_https_init_context_with_options failed");
    }
    js_https_ctx *c = calloc(1, sizeof(*c));
    if (!c) {
        cwist_https_destroy_context(ctx);
        return throw_error(env, "cwist: out of memory");
    }
    c->magic = MAGIC_HTTPS_CTX;
    c->ctx = ctx;
    if (make_handle(env, c, https_ctx_finalize, &TAG_HTTPS_CTX, &handle) != napi_ok) {
        cwist_https_destroy_context(ctx);
        free(c);
        return throw_error(env, "cwist: cannot create HTTPS context handle");
    }
    return handle;
}

static napi_value https_destroy_context_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_https_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTPS_CTX, "expected HttpsContext");
    if (!c) return NULL;
    if (c->ctx) {
        cwist_https_destroy_context(c->ctx);
        c->ctx = NULL;
    }
    return NULL;
}

static napi_value https_reload_context_js(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_https_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTPS_CTX, "expected HttpsContext");
    if (!c || !c->ctx) return throw_error(env, "cwist: HTTPS context is destroyed");
    char *cert = get_text(env, argv[1]);
    char *key = cert ? get_text(env, argv[2]) : NULL;
    if (!key) {
        free(cert);
        return NULL;
    }
    cwist_app *app = NULL;
    if (!is_null_or_undef(env, argv[3])) {
        js_extra_app *a = get_tagged_external(env, argv[3], MAGIC_EXTRA_APP, "expected ExtraApp");
        if (!a) {
            free(key);
            free(cert);
            return NULL;
        }
        app = a->app;
    }
    bool failed = take_error(cwist_https_reload_context(c->ctx, cert, key, app));
    free(key);
    free(cert);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value https_add_sni_cert_js(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_https_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTPS_CTX, "expected HttpsContext");
    if (!c || !c->ctx) return throw_error(env, "cwist: HTTPS context is destroyed");
    char *host = get_text(env, argv[1]);
    char *cert = host ? get_text(env, argv[2]) : NULL;
    char *key = cert ? get_text(env, argv[3]) : NULL;
    if (!key) {
        free(cert);
        free(host);
        return NULL;
    }
    bool failed = take_error(cwist_https_add_sni_cert(c->ctx, host, cert, key));
    free(key);
    free(cert);
    free(host);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value https_set_client_ca_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    bool require_cert = false;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_https_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTPS_CTX, "expected HttpsContext");
    if (!c || !c->ctx) return throw_error(env, "cwist: HTTPS context is destroyed");
    char *ca_file = get_text(env, argv[1]);
    if (!ca_file) return NULL;
    if (napi_get_value_bool(env, argv[2], &require_cert) != napi_ok) {
        free(ca_file);
        return throw_error(env, "cwist: expected boolean requireClientCert");
    }
    bool failed = take_error(cwist_https_set_client_ca(c->ctx, ca_file, require_cert));
    free(ca_file);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value https_set_ocsp_response_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_https_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTPS_CTX, "expected HttpsContext");
    if (!c || !c->ctx) return throw_error(env, "cwist: HTTPS context is destroyed");
    const uint8_t *der = NULL;
    size_t len = 0;
    if (!is_null_or_undef(env, argv[1])) {
        if (!get_buffer_arg(env, argv[1], &der, &len)) return NULL;
        if (len == 0) der = NULL;
    }
    bool failed = take_error(cwist_https_set_ocsp_response(c->ctx, der, len));
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value https_set_ticket_rotation_sec_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    uint64_t interval = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_https_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTPS_CTX, "expected HttpsContext");
    if (!c || !c->ctx) return throw_error(env, "cwist: HTTPS context is destroyed");
    if (!get_u64_arg(env, argv[1], &interval)) return NULL;
    bool failed = take_error(cwist_https_set_ticket_rotation_sec(c->ctx, interval));
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value https_rotate_ticket_key_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_https_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTPS_CTX, "expected HttpsContext");
    if (!c || !c->ctx) return throw_error(env, "cwist: HTTPS context is destroyed");
    bool failed = take_error(cwist_https_rotate_ticket_key(c->ctx));
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value https_idle_timeout_ms_js(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value out;
    NAPI_OK(env, napi_create_double(env, (double)cwist_https_idle_timeout_ms(), &out));
    return out;
}

static napi_value https_pending_handshakes_js(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value out;
    NAPI_OK(env, napi_create_double(env, (double)cwist_https_pending_handshakes(), &out));
    return out;
}

static napi_value https_tls_metrics_js(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value out;
    if (napi_create_object(env, &out) != napi_ok ||
        !set_double_prop(env, out, "handshakesTotal", (double)cwist_https_tls_handshakes_total()) ||
        !set_double_prop(env, out, "handshakesResumedTotal",
                         (double)cwist_https_tls_handshakes_resumed_total()) ||
        !set_double_prop(env, out, "handshakesTls12Total",
                         (double)cwist_https_tls_handshakes_tls12_total()) ||
        !set_double_prop(env, out, "handshakesTls13Total",
                         (double)cwist_https_tls_handshakes_tls13_total()) ||
        !set_double_prop(env, out, "ciphersAes128GcmTotal",
                         (double)cwist_https_tls_ciphers_aes128_gcm_total()) ||
        !set_double_prop(env, out, "ciphersAes256GcmTotal",
                         (double)cwist_https_tls_ciphers_aes256_gcm_total()) ||
        !set_double_prop(env, out, "ciphersChacha20Total",
                         (double)cwist_https_tls_ciphers_chacha20_total()) ||
        !set_double_prop(env, out, "ciphersOtherTotal",
                         (double)cwist_https_tls_ciphers_other_total()) ||
        !set_double_prop(env, out, "connectionsActive",
                         (double)cwist_https_tls_connections_active())) {
        return throw_error(env, "cwist: cannot build TLS metrics object");
    }
    return out;
}

/* --- HTTP/2 flow control -------------------------------------------------- */

static napi_value h2_fc_create(napi_env env, napi_callback_info info) {
    napi_value argv[2], handle = NULL;
    uint32_t initial = 0, max_win = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[0], &initial));
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &max_win));
    js_http2_fc *fc = calloc(1, sizeof(*fc));
    if (!fc) return throw_error(env, "cwist: out of memory");
    fc->magic = MAGIC_HTTP2_FC;
    cwist_http2_flow_control_init(&fc->fc, initial, max_win);
    if (make_handle(env, fc, simple_finalize, &TAG_HTTP2_FC, &handle) != napi_ok) {
        free(fc);
        return throw_error(env, "cwist: cannot create HTTP/2 flow control handle");
    }
    return handle;
}

static napi_value h2_fc_state(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http2_fc *fc = get_tagged_external(env, argv[0], MAGIC_HTTP2_FC, "expected Http2FlowControl");
    if (!fc) return NULL;
    if (napi_create_object(env, &out) != napi_ok ||
        !set_u32_prop(env, out, "receiveWindow", fc->fc.receive_window) ||
        !set_u32_prop(env, out, "targetWindow", fc->fc.target_window) ||
        !set_u32_prop(env, out, "minWindow", fc->fc.min_window) ||
        !set_u32_prop(env, out, "maxWindow", fc->fc.max_window) ||
        !set_u32_prop(env, out, "pendingUpdate", fc->fc.pending_update) ||
        !set_u32_prop(env, out, "sendWindow", fc->fc.send_window) ||
        !set_double_prop(env, out, "srttUs", (double)fc->fc.srtt_us) ||
        !set_double_prop(env, out, "rttvarUs", (double)fc->fc.rttvar_us) ||
        !set_i32_prop(env, out, "networkQuality", (int32_t)fc->fc.network_quality)) {
        return throw_error(env, "cwist: cannot build flow control state");
    }
    return out;
}

static napi_value h2_fc_update_rtt(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    uint64_t sample = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http2_fc *fc = get_tagged_external(env, argv[0], MAGIC_HTTP2_FC, "expected Http2FlowControl");
    if (!fc || !get_u64_arg(env, argv[1], &sample)) return NULL;
    cwist_http2_flow_control_update_rtt(&fc->fc, sample);
    return NULL;
}

static napi_value h2_fc_receive(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    uint32_t bytes = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http2_fc *fc = get_tagged_external(env, argv[0], MAGIC_HTTP2_FC, "expected Http2FlowControl");
    if (!fc) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &bytes));
    NAPI_OK(env, napi_get_boolean(env, cwist_http2_flow_control_receive(&fc->fc, bytes), &out));
    return out;
}

static napi_value h2_fc_consume(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    uint32_t bytes = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http2_fc *fc = get_tagged_external(env, argv[0], MAGIC_HTTP2_FC, "expected Http2FlowControl");
    if (!fc) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &bytes));
    cwist_http2_flow_control_consume(&fc->fc, bytes);
    return NULL;
}

static napi_value h2_fc_maybe_window_update(napi_env env, napi_callback_info info) {
    napi_value argv[3], out = NULL;
    uint64_t now_us = 0;
    bool force = false;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_http2_fc *fc = get_tagged_external(env, argv[0], MAGIC_HTTP2_FC, "expected Http2FlowControl");
    if (!fc || !get_u64_arg(env, argv[1], &now_us)) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[2], &force));
    uint8_t buf[64];
    size_t written = 0;
    int rc = cwist_http2_flow_control_maybe_window_update(&fc->fc, buf, sizeof(buf), &written,
                                                          now_us, force);
    if (rc < 0) return throw_error(env, "cwist_http2_flow_control_maybe_window_update failed");
    NAPI_OK(env, napi_create_buffer_copy(env, written, buf, NULL, &out));
    return out;
}

static napi_value h2_fc_add_send_window(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    uint32_t inc = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http2_fc *fc = get_tagged_external(env, argv[0], MAGIC_HTTP2_FC, "expected Http2FlowControl");
    if (!fc) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &inc));
    cwist_http2_flow_control_add_send_window(&fc->fc, inc);
    return NULL;
}

static napi_value h2_fc_add_send_window_checked(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    uint32_t inc = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http2_fc *fc = get_tagged_external(env, argv[0], MAGIC_HTTP2_FC, "expected Http2FlowControl");
    if (!fc) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &inc));
    bool ok = cwist_http2_flow_control_add_send_window_checked(&fc->fc, inc);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value h2_sfc_create(napi_env env, napi_callback_info info) {
    napi_value argv[3], handle = NULL;
    uint32_t stream_id = 0, initial = 0, max_win = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[0], &stream_id));
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &initial));
    NAPI_OK(env, napi_get_value_uint32(env, argv[2], &max_win));
    js_http2_sfc *sfc = calloc(1, sizeof(*sfc));
    if (!sfc) return throw_error(env, "cwist: out of memory");
    sfc->magic = MAGIC_HTTP2_SFC;
    cwist_http2_stream_flow_control_init(&sfc->sfc, stream_id, initial, max_win);
    if (make_handle(env, sfc, simple_finalize, &TAG_HTTP2_SFC, &handle) != napi_ok) {
        free(sfc);
        return throw_error(env, "cwist: cannot create HTTP/2 stream flow control handle");
    }
    return handle;
}

static napi_value h2_sfc_state(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http2_sfc *sfc =
        get_tagged_external(env, argv[0], MAGIC_HTTP2_SFC, "expected Http2StreamFlowControl");
    if (!sfc) return NULL;
    if (napi_create_object(env, &out) != napi_ok ||
        !set_u32_prop(env, out, "streamId", sfc->sfc.stream_id) ||
        !set_u32_prop(env, out, "receiveWindow", sfc->sfc.receive_window) ||
        !set_u32_prop(env, out, "targetWindow", sfc->sfc.target_window) ||
        !set_u32_prop(env, out, "minWindow", sfc->sfc.min_window) ||
        !set_u32_prop(env, out, "maxWindow", sfc->sfc.max_window) ||
        !set_u32_prop(env, out, "pendingUpdate", sfc->sfc.pending_update) ||
        !set_i32_prop(env, out, "sendWindow", sfc->sfc.send_window)) {
        return throw_error(env, "cwist: cannot build stream flow control state");
    }
    return out;
}

static napi_value h2_sfc_receive(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    uint32_t bytes = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http2_sfc *sfc =
        get_tagged_external(env, argv[0], MAGIC_HTTP2_SFC, "expected Http2StreamFlowControl");
    if (!sfc) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &bytes));
    NAPI_OK(env,
            napi_get_boolean(env, cwist_http2_stream_flow_control_receive(&sfc->sfc, bytes), &out));
    return out;
}

static napi_value h2_sfc_consume(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    uint32_t bytes = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http2_sfc *sfc =
        get_tagged_external(env, argv[0], MAGIC_HTTP2_SFC, "expected Http2StreamFlowControl");
    if (!sfc) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &bytes));
    cwist_http2_stream_flow_control_consume(&sfc->sfc, bytes);
    return NULL;
}

static napi_value h2_sfc_maybe_window_update(napi_env env, napi_callback_info info) {
    napi_value argv[4], out = NULL;
    uint64_t now_us = 0;
    bool force = false;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_http2_fc *fc = get_tagged_external(env, argv[0], MAGIC_HTTP2_FC, "expected Http2FlowControl");
    js_http2_sfc *sfc =
        fc ? get_tagged_external(env, argv[1], MAGIC_HTTP2_SFC, "expected Http2StreamFlowControl")
           : NULL;
    if (!fc || !sfc || !get_u64_arg(env, argv[2], &now_us)) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[3], &force));
    uint8_t buf[64];
    size_t written = 0;
    int rc = cwist_http2_stream_flow_control_maybe_window_update(
        &fc->fc, &sfc->sfc, buf, sizeof(buf), &written, now_us, force);
    if (rc < 0) return throw_error(env, "cwist_http2_stream_flow_control_maybe_window_update failed");
    NAPI_OK(env, napi_create_buffer_copy(env, written, buf, NULL, &out));
    return out;
}

static napi_value h2_sfc_add_send_window(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    uint32_t inc = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http2_sfc *sfc =
        get_tagged_external(env, argv[0], MAGIC_HTTP2_SFC, "expected Http2StreamFlowControl");
    if (!sfc) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &inc));
    cwist_http2_stream_flow_control_add_send_window(&sfc->sfc, inc);
    return NULL;
}

static napi_value h2_sfc_add_send_window_checked(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    uint32_t inc = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http2_sfc *sfc =
        get_tagged_external(env, argv[0], MAGIC_HTTP2_SFC, "expected Http2StreamFlowControl");
    if (!sfc) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &inc));
    bool ok = cwist_http2_stream_flow_control_add_send_window_checked(&sfc->sfc, inc);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value h2_sfc_adjust_send_window(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t delta = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http2_sfc *sfc =
        get_tagged_external(env, argv[0], MAGIC_HTTP2_SFC, "expected Http2StreamFlowControl");
    if (!sfc) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &delta));
    cwist_http2_stream_flow_control_adjust_send_window(&sfc->sfc, delta);
    return NULL;
}

static napi_value h2_fc_pacing_allowance(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    uint64_t requested = 0, now_us = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_http2_fc *fc = get_tagged_external(env, argv[0], MAGIC_HTTP2_FC, "expected Http2FlowControl");
    if (!fc) return NULL;
    cwist_http2_stream_flow_control *sfc_ptr = NULL;
    if (!is_null_or_undef(env, argv[1])) {
        js_http2_sfc *sfc =
            get_tagged_external(env, argv[1], MAGIC_HTTP2_SFC, "expected Http2StreamFlowControl");
        if (!sfc) return NULL;
        sfc_ptr = &sfc->sfc;
    }
    if (!get_u64_arg(env, argv[2], &requested) || !get_u64_arg(env, argv[3], &now_us)) return NULL;
    size_t allow =
        cwist_http2_flow_control_pacing_allowance(&fc->fc, sfc_ptr, (size_t)requested, now_us);
    NAPI_OK(env, napi_create_double(env, (double)allow, &out));
    return out;
}

static napi_value h2_fc_reserve_send(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    uint32_t bytes = 0;
    uint64_t now_us = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_http2_fc *fc = get_tagged_external(env, argv[0], MAGIC_HTTP2_FC, "expected Http2FlowControl");
    js_http2_sfc *sfc =
        fc ? get_tagged_external(env, argv[1], MAGIC_HTTP2_SFC, "expected Http2StreamFlowControl")
           : NULL;
    if (!fc || !sfc) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[2], &bytes));
    if (!get_u64_arg(env, argv[3], &now_us)) return NULL;
    bool ok = cwist_http2_flow_control_reserve_send(&fc->fc, &sfc->sfc, bytes, now_us);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

/* --- HTTP/3 server context & config --------------------------------------- */

static napi_value wrap_http3_ctx(napi_env env, cwist_http3_context *ctx, bool owned) {
    napi_value out = NULL;
    if (!ctx) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    js_http3_ctx *c = calloc(1, sizeof(*c));
    if (!c) {
        if (owned) cwist_http3_destroy_context(ctx);
        return throw_error(env, "cwist: out of memory");
    }
    c->magic = MAGIC_HTTP3_CTX;
    c->ctx = ctx;
    c->owned = owned;
    if (make_handle(env, c, http3_ctx_finalize, &TAG_HTTP3_CTX, &out) != napi_ok) {
        if (owned) cwist_http3_destroy_context(ctx);
        free(c);
        return throw_error(env, "cwist: cannot create HTTP/3 context handle");
    }
    return out;
}

static napi_value http3_init_context_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    char *cert = get_text(env, argv[0]);
    char *key = cert ? get_text(env, argv[1]) : NULL;
    if (!key) {
        free(cert);
        return NULL;
    }
    cwist_http3_context *ctx = NULL;
    bool failed = take_error(cwist_http3_init_context(&ctx, cert, key));
    free(key);
    free(cert);
    if (failed || !ctx) {
        if (ctx) cwist_http3_destroy_context(ctx);
        return throw_error(env, "cwist_http3_init_context failed");
    }
    return wrap_http3_ctx(env, ctx, true);
}

static napi_value http3_init_context_ephemeral_js(napi_env env, napi_callback_info info) {
    (void)info;
    cwist_http3_context *ctx = NULL;
    bool failed = take_error(cwist_http3_init_context_ephemeral(&ctx));
    if (failed || !ctx) {
        if (ctx) cwist_http3_destroy_context(ctx);
        return throw_error(env, "cwist_http3_init_context_ephemeral failed");
    }
    return wrap_http3_ctx(env, ctx, true);
}

static napi_value http3_destroy_context_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http3_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTP3_CTX, "expected Http3Context");
    if (!c) return NULL;
    if (c->owned && c->ctx) {
        cwist_http3_destroy_context(c->ctx);
        c->ctx = NULL;
    }
    return NULL;
}

static napi_value http3_reload_context_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_http3_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTP3_CTX, "expected Http3Context");
    if (!c || !c->ctx) return throw_error(env, "cwist: HTTP/3 context is destroyed");
    char *cert = get_text(env, argv[1]);
    char *key = cert ? get_text(env, argv[2]) : NULL;
    if (!key) {
        free(cert);
        return NULL;
    }
    bool failed = take_error(cwist_http3_reload_context(c->ctx, cert, key));
    free(key);
    free(cert);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value http3_last_close_error_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http3_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTP3_CTX, "expected Http3Context");
    if (!c || !c->ctx) return throw_error(env, "cwist: HTTP/3 context is destroyed");
    bool app_error = false;
    uint64_t code = 0;
    char reason[256];
    reason[0] = '\0';
    if (cwist_http3_last_close_error(c->ctx, &app_error, &code, reason, sizeof(reason)) != 0) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_value v_code;
    if (napi_create_object(env, &out) != napi_ok ||
        !set_bool_prop(env, out, "appError", app_error) ||
        napi_create_bigint_uint64(env, code, &v_code) != napi_ok ||
        napi_set_named_property(env, out, "code", v_code) != napi_ok ||
        !set_str_or_null_prop(env, out, "reason", reason)) {
        return throw_error(env, "cwist: cannot build close error object");
    }
    return out;
}

static napi_value http3_set_datagram_enabled_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    bool enabled = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTP3_CTX, "expected Http3Context");
    if (!c || !c->ctx) return throw_error(env, "cwist: HTTP/3 context is destroyed");
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &enabled));
    cwist_http3_set_datagram_enabled(c->ctx, enabled ? 1 : 0);
    return NULL;
}

static napi_value http3_set_early_data_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    bool enabled = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTP3_CTX, "expected Http3Context");
    if (!c || !c->ctx) return throw_error(env, "cwist: HTTP/3 context is destroyed");
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &enabled));
    cwist_http3_set_early_data(c->ctx, enabled);
    return NULL;
}

static napi_value http3_set_push_enabled_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    bool enabled = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTP3_CTX, "expected Http3Context");
    if (!c || !c->ctx) return throw_error(env, "cwist: HTTP/3 context is destroyed");
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &enabled));
    cwist_http3_set_push_enabled(c->ctx, enabled ? 1 : 0);
    return NULL;
}

static napi_value http3_set_handshake_timeout_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t ms = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTP3_CTX, "expected Http3Context");
    if (!c || !c->ctx) return throw_error(env, "cwist: HTTP/3 context is destroyed");
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &ms));
    cwist_http3_set_handshake_timeout(c->ctx, ms);
    return NULL;
}

static napi_value http3_set_idle_timeout_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t ms = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTP3_CTX, "expected Http3Context");
    if (!c || !c->ctx) return throw_error(env, "cwist: HTTP/3 context is destroyed");
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &ms));
    cwist_http3_set_idle_timeout(c->ctx, ms);
    return NULL;
}

static napi_value http3_set_noprogress_timeout_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t ms = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTP3_CTX, "expected Http3Context");
    if (!c || !c->ctx) return throw_error(env, "cwist: HTTP/3 context is destroyed");
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &ms));
    cwist_http3_set_noprogress_timeout(c->ctx, ms);
    return NULL;
}

static napi_value http3_set_ping_period_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t ms = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http3_ctx *c = get_tagged_external(env, argv[0], MAGIC_HTTP3_CTX, "expected Http3Context");
    if (!c || !c->ctx) return throw_error(env, "cwist: HTTP/3 context is destroyed");
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &ms));
    cwist_http3_set_ping_period(c->ctx, ms);
    return NULL;
}

static napi_value http3_set_stream_priority_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    uint32_t priority = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &priority));
    int rc = cwist_http3_set_stream_priority(r->req, (unsigned)priority);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

/* --- Healthz -------------------------------------------------------------- */

typedef struct js_health_probe_ex {
    pthread_mutex_t lock;
    atomic_int status;
    char message[256];
} js_health_probe_ex;

static _Thread_local char g_tls_health_msg[256];

static cwist_health_probe_t run_health_probe_ex(void *ctx) {
    js_health_probe_ex *p = (js_health_probe_ex *)ctx;
    cwist_health_status_t status = (cwist_health_status_t)atomic_load(&p->status);
    const char *msg = NULL;
    pthread_mutex_lock(&p->lock);
    if (p->message[0] != '\0') {
        size_t n = strnlen(p->message, sizeof(g_tls_health_msg) - 1);
        memcpy(g_tls_health_msg, p->message, n);
        g_tls_health_msg[n] = '\0';
        msg = g_tls_health_msg;
    }
    pthread_mutex_unlock(&p->lock);
    return (cwist_health_probe_t){NULL, status, msg};
}

static void destroy_health_probe_ex(void *ctx) {
    js_health_probe_ex *p = (js_health_probe_ex *)ctx;
    if (!p) return;
    pthread_mutex_destroy(&p->lock);
    free(p);
}

static napi_value healthz_register_ex_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    int32_t status = 0;
    bool ok = false;
    if (!get_args(env, info, 3, argv)) return NULL;
    char *name = get_text(env, argv[0]);
    if (!name) return NULL;
    if (napi_get_value_int32(env, argv[1], &status) != napi_ok || status < (int32_t)CWIST_HEALTH_OK ||
        status > (int32_t)CWIST_HEALTH_FAIL) {
        free(name);
        napi_throw_range_error(env, NULL, "invalid health status");
        return NULL;
    }
    char *msg = get_optional_text(env, argv[2], &ok);
    if (!ok) {
        free(name);
        return NULL;
    }
    js_health_probe_ex *p = calloc(1, sizeof(*p));
    if (!p) {
        free(msg);
        free(name);
        return throw_error(env, "cwist: out of memory");
    }
    pthread_mutex_init(&p->lock, NULL);
    atomic_init(&p->status, status);
    if (msg) {
        snprintf(p->message, sizeof(p->message), "%s", msg);
    }
    bool added = cwist_healthz_register_ex(name, run_health_probe_ex, p, destroy_health_probe_ex);
    free(msg);
    free(name);
    NAPI_OK(env, napi_get_boolean(env, added, &out));
    return out;
}

typedef struct js_health_probe_kind {
    struct js_health_probe_kind *next;
    atomic_int status;
    char name[];
} js_health_probe_kind;

static js_health_probe_kind *g_kind_probes = NULL;
static pthread_mutex_t g_kind_probes_lock = PTHREAD_MUTEX_INITIALIZER;

static cwist_health_probe_t run_health_probe_kind(void *ctx) {
    js_health_probe_kind *p = (js_health_probe_kind *)ctx;
    return (cwist_health_probe_t){p->name, (cwist_health_status_t)atomic_load(&p->status), NULL};
}

static js_health_probe_kind *find_or_create_kind_probe(const char *name) {
    js_health_probe_kind *p = g_kind_probes;
    while (p && strcmp(p->name, name) != 0) p = p->next;
    if (!p) {
        size_t len = strlen(name) + 1;
        p = calloc(1, sizeof(*p) + len);
        if (!p) return NULL;
        memcpy(p->name, name, len);
        p->next = g_kind_probes;
        g_kind_probes = p;
    }
    return p;
}

static napi_value healthz_add_probe_ex_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    int32_t status = 0, flags = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    char *name = get_text(env, argv[0]);
    if (!name) return NULL;
    if (napi_get_value_int32(env, argv[1], &status) != napi_ok || status < (int32_t)CWIST_HEALTH_OK ||
        status > (int32_t)CWIST_HEALTH_FAIL) {
        free(name);
        napi_throw_range_error(env, NULL, "invalid health status");
        return NULL;
    }
    if (napi_get_value_int32(env, argv[2], &flags) != napi_ok || flags <= 0) {
        free(name);
        napi_throw_range_error(env, NULL, "flags must be a positive bitmask");
        return NULL;
    }
    pthread_mutex_lock(&g_kind_probes_lock);
    js_health_probe_kind *p = find_or_create_kind_probe(name);
    if (p) atomic_store(&p->status, status);
    bool failed = true;
    if (p) {
        failed = take_error(cwist_healthz_add_probe_ex(NULL, p->name, run_health_probe_kind, p,
                                                       flags));
    }
    pthread_mutex_unlock(&g_kind_probes_lock);
    free(name);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value healthz_run_js(napi_env env, napi_callback_info info) {
    (void)info;
    cwist_health_probe_t probes[MAX_HEALTH_PROBES];
    size_t count = 0;
    cwist_health_status_t overall = CWIST_HEALTH_OK;
    cwist_healthz_run(probes, MAX_HEALTH_PROBES, &count, &overall);
    napi_value out, arr;
    if (napi_create_object(env, &out) != napi_ok ||
        !set_i32_prop(env, out, "overall", (int32_t)overall) ||
        napi_create_array_with_length(env, count, &arr) != napi_ok) {
        return throw_error(env, "cwist: cannot build healthz result");
    }
    for (size_t i = 0; i < count; i++) {
        napi_value item;
        if (napi_create_object(env, &item) != napi_ok ||
            !set_str_or_null_prop(env, item, "name", probes[i].name) ||
            !set_i32_prop(env, item, "status", (int32_t)probes[i].status) ||
            !set_str_or_null_prop(env, item, "message", probes[i].message) ||
            napi_set_element(env, arr, (uint32_t)i, item) != napi_ok) {
            return throw_error(env, "cwist: cannot build healthz probe entry");
        }
    }
    NAPI_OK(env, napi_set_named_property(env, out, "probes", arr));
    return out;
}

static napi_value healthz_check_kind_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    int32_t kind = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &kind));
    char json[4096];
    json[0] = '\0';
    bool ok = cwist_healthz_check_kind(NULL, kind, json, sizeof(json));
    if (napi_create_object(env, &out) != napi_ok ||
        !set_bool_prop(env, out, "ok", ok) ||
        !set_str_or_null_prop(env, out, "json", json)) {
        return throw_error(env, "cwist: cannot build healthz checkKind result");
    }
    return out;
}

/* --- Metrics extras ------------------------------------------------------- */

static napi_value metric_observe_ld_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t id = 0;
    double value = 0.0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &id));
    NAPI_OK(env, napi_get_value_double(env, argv[1], &value));
    if (!check_metric_id(env, id)) return NULL;
    cwist_metric_observe(cwist_metrics_registry(), (cwist_metric_id_t)id, (long double)value);
    return NULL;
}

static napi_value metric_set_ld_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t id = 0;
    double value = 0.0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &id));
    NAPI_OK(env, napi_get_value_double(env, argv[1], &value));
    if (!check_metric_id(env, id)) return NULL;
    cwist_metric_set(cwist_metrics_registry(), (cwist_metric_id_t)id, (long double)value);
    return NULL;
}

static napi_value metrics_serve_http_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    cwist_metrics_serve_http(r->res);
    return NULL;
}

/* --- Mux router ----------------------------------------------------------- */

static void mux_builtin_ok(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_http_response_set_status(res, CWIST_HTTP_OK);
    (void)cwist_http_response_header_add(res, "Content-Type", "text/plain; charset=utf-8");
    (void)cwist_http_response_set_body(res, "ok", 2);
}

static void mux_builtin_no_content(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_http_response_set_status(res, CWIST_HTTP_NO_CONTENT);
}

static void mux_builtin_echo(cwist_http_request *req, cwist_http_response *res) {
    size_t body_len = 0;
    const char *body = cwist_http_request_body(req, &body_len);
    cwist_http_response_set_status(res, CWIST_HTTP_OK);
    (void)cwist_http_response_set_body(res, body ? body : "", body_len);
}

static void mux_builtin_healthz(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_app_healthz(res);
}

static void mux_builtin_metrics(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_metrics_serve_http(res);
}

static cwist_http_handler_func pick_mux_builtin(const char *name) {
    if (!name || strcmp(name, "ok") == 0) return mux_builtin_ok;
    if (strcmp(name, "noContent") == 0) return mux_builtin_no_content;
    if (strcmp(name, "echo") == 0) return mux_builtin_echo;
    if (strcmp(name, "healthz") == 0) return mux_builtin_healthz;
    if (strcmp(name, "metrics") == 0) return mux_builtin_metrics;
    return NULL;
}

typedef struct mux_static_ctx {
    int status;
    char *content_type;
    uint8_t *body;
    size_t body_len;
} mux_static_ctx;

static void mux_static_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    mux_static_ctx *c = (mux_static_ctx *)user_ctx;
    cwist_http_response_set_status(res, (cwist_http_status_t)c->status);
    if (c->content_type && c->content_type[0]) {
        (void)cwist_http_response_header_add(res, "Content-Type", c->content_type);
    }
    if (c->body_len > 0 && c->body) {
        (void)cwist_http_response_set_body(res, c->body, c->body_len);
    }
}

static void mux_static_destroy(void *user_ctx) {
    mux_static_ctx *c = (mux_static_ctx *)user_ctx;
    if (!c) return;
    free(c->content_type);
    free(c->body);
    free(c);
}

static mux_static_ctx *build_mux_static_ctx(napi_env env, int32_t status, napi_value v_ct,
                                            napi_value v_body) {
    bool ok = false;
    char *ct = get_optional_text(env, v_ct, &ok);
    if (!ok) return NULL;
    const uint8_t *body = NULL;
    size_t body_len = 0;
    if (!get_buffer_arg(env, v_body, &body, &body_len)) {
        free(ct);
        return NULL;
    }
    mux_static_ctx *c = calloc(1, sizeof(*c));
    if (!c) {
        free(ct);
        throw_error(env, "cwist: out of memory");
        return NULL;
    }
    c->status = status;
    c->content_type = ct;
    if (body_len > 0) {
        c->body = malloc(body_len);
        if (!c->body) {
            mux_static_destroy(c);
            throw_error(env, "cwist: out of memory");
            return NULL;
        }
        memcpy(c->body, body, body_len);
        c->body_len = body_len;
    }
    return c;
}

static napi_value mux_router_create_js(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value handle = NULL;
    cwist_mux_router *router = cwist_mux_router_create();
    if (!router) return throw_error(env, "cwist_mux_router_create failed");
    js_mux_router *r = calloc(1, sizeof(*r));
    if (!r) {
        cwist_mux_router_destroy(router);
        return throw_error(env, "cwist: out of memory");
    }
    r->magic = MAGIC_MUX_ROUTER;
    r->router = router;
    atomic_init(&r->refs, 1);
    if (make_handle(env, r, mux_router_finalize, &TAG_MUX_ROUTER, &handle) != napi_ok) {
        cwist_mux_router_destroy(router);
        free(r);
        return throw_error(env, "cwist: cannot create router handle");
    }
    return handle;
}

static napi_value mux_router_destroy_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_mux_router *r = get_tagged_external(env, argv[0], MAGIC_MUX_ROUTER, "expected MuxRouter");
    if (!r) return NULL;
    if (!r->destroyed && r->router) {
        cwist_mux_router_destroy(r->router);
        r->router = NULL;
        r->destroyed = true;
    }
    return NULL;
}

static napi_value mux_handle_js(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    cwist_http_method_t method = CWIST_HTTP_GET;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_mux_router *r = get_tagged_external(env, argv[0], MAGIC_MUX_ROUTER, "expected MuxRouter");
    if (!r || r->destroyed || !r->router) return throw_error(env, "cwist: router is destroyed");
    if (!get_method_enum(env, argv[1], &method)) return NULL;
    char *path = get_text(env, argv[2]);
    char *handler_name = path ? get_text(env, argv[3]) : NULL;
    if (!handler_name) {
        free(path);
        return NULL;
    }
    cwist_http_handler_func fn = pick_mux_builtin(handler_name);
    free(handler_name);
    if (!fn) {
        free(path);
        napi_throw_type_error(env, NULL, "unknown built-in mux handler");
        return NULL;
    }
    cwist_mux_handle(r->router, method, path, fn);
    free(path);
    return NULL;
}

static napi_value mux_handle_ex_js(napi_env env, napi_callback_info info) {
    napi_value argv[6], out;
    cwist_http_method_t method = CWIST_HTTP_GET;
    int32_t status = 200;
    if (!get_args(env, info, 6, argv)) return NULL;
    js_mux_router *r = get_tagged_external(env, argv[0], MAGIC_MUX_ROUTER, "expected MuxRouter");
    if (!r || r->destroyed || !r->router) return throw_error(env, "cwist: router is destroyed");
    if (!get_method_enum(env, argv[1], &method)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[3], &status));
    char *path = get_text(env, argv[2]);
    if (!path) return NULL;
    mux_static_ctx *ctx = build_mux_static_ctx(env, status, argv[4], argv[5]);
    if (!ctx) {
        free(path);
        return NULL;
    }
    bool ok = cwist_mux_handle_ex(r->router, method, path, mux_static_handler, ctx,
                                  mux_static_destroy);
    free(path);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value mux_find_route_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    cwist_http_method_t method = CWIST_HTTP_GET;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_mux_router *r = get_tagged_external(env, argv[0], MAGIC_MUX_ROUTER, "expected MuxRouter");
    if (!r || r->destroyed || !r->router) return throw_error(env, "cwist: router is destroyed");
    if (!get_method_enum(env, argv[1], &method)) return NULL;
    char *path = get_text(env, argv[2]);
    if (!path) return NULL;
    cwist_mux_route *route = cwist_mux_find_route(r->router, method, path);
    free(path);
    if (!route) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    js_mux_route *rt = calloc(1, sizeof(*rt));
    if (!rt) return throw_error(env, "cwist: out of memory");
    rt->magic = MAGIC_MUX_ROUTE;
    rt->owner = r;
    rt->route = route;
    mux_router_ref(r);
    if (make_handle(env, rt, mux_route_finalize, &TAG_MUX_ROUTE, &out) != napi_ok) {
        mux_router_unref(r);
        free(rt);
        return throw_error(env, "cwist: cannot create route handle");
    }
    return out;
}

static napi_value mux_route_info_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_mux_route *rt = get_tagged_external(env, argv[0], MAGIC_MUX_ROUTE, "expected MuxRoute");
    if (!rt || !rt->owner || rt->owner->destroyed || !rt->route) {
        return throw_error(env, "cwist: router is destroyed");
    }
    const char *path = (rt->route->path && rt->route->path->data) ? rt->route->path->data : NULL;
    if (napi_create_object(env, &out) != napi_ok ||
        !set_i32_prop(env, out, "method", (int32_t)rt->route->method) ||
        !set_str_or_null_prop(env, out, "path", path) ||
        !set_bool_prop(env, out, "isParametric", rt->route->is_parametric) ||
        !set_bool_prop(env, out, "isWildcard", rt->route->is_wildcard)) {
        return throw_error(env, "cwist: cannot build route info");
    }
    return out;
}

static napi_value mux_route_use_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_mux_route *rt = get_tagged_external(env, argv[0], MAGIC_MUX_ROUTE, "expected MuxRoute");
    js_middleware *mw =
        rt ? get_tagged_external(env, argv[1], MAGIC_MIDDLEWARE, "expected Middleware") : NULL;
    if (!rt || !mw) return NULL;
    if (!rt->owner || rt->owner->destroyed || !rt->route) {
        return throw_error(env, "cwist: router is destroyed");
    }
    if (mw->is_ex || !mw->fn) {
        napi_throw_type_error(env, NULL, "route middleware must be a standard middleware");
        return NULL;
    }
    cwist_mux_route_use(rt->route, mw->fn);
    return NULL;
}

static napi_value mux_group_create_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_mux_router *r = get_tagged_external(env, argv[0], MAGIC_MUX_ROUTER, "expected MuxRouter");
    if (!r || r->destroyed || !r->router) return throw_error(env, "cwist: router is destroyed");
    char *prefix = get_text(env, argv[1]);
    if (!prefix) return NULL;
    cwist_mux_group *group = cwist_mux_group_create(r->router, prefix);
    free(prefix);
    if (!group) return throw_error(env, "cwist_mux_group_create failed");
    js_mux_group *g = calloc(1, sizeof(*g));
    if (!g) {
        cwist_mux_group_destroy(group);
        return throw_error(env, "cwist: out of memory");
    }
    g->magic = MAGIC_MUX_GROUP;
    g->owner = r;
    g->group = group;
    mux_router_ref(r);
    if (make_handle(env, g, mux_group_finalize, &TAG_MUX_GROUP, &out) != napi_ok) {
        cwist_mux_group_destroy(group);
        mux_router_unref(r);
        free(g);
        return throw_error(env, "cwist: cannot create group handle");
    }
    return out;
}

static napi_value mux_group_destroy_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_mux_group *g = get_tagged_external(env, argv[0], MAGIC_MUX_GROUP, "expected MuxGroup");
    if (!g) return NULL;
    if (g->group) {
        cwist_mux_group_destroy(g->group);
        g->group = NULL;
    }
    return NULL;
}

static napi_value mux_group_handle_js(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    cwist_http_method_t method = CWIST_HTTP_GET;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_mux_group *g = get_tagged_external(env, argv[0], MAGIC_MUX_GROUP, "expected MuxGroup");
    if (!g || !g->group || !g->owner || g->owner->destroyed) {
        return throw_error(env, "cwist: group or router is destroyed");
    }
    if (!get_method_enum(env, argv[1], &method)) return NULL;
    char *path = get_text(env, argv[2]);
    char *handler_name = path ? get_text(env, argv[3]) : NULL;
    if (!handler_name) {
        free(path);
        return NULL;
    }
    cwist_http_handler_func fn = pick_mux_builtin(handler_name);
    free(handler_name);
    if (!fn) {
        free(path);
        napi_throw_type_error(env, NULL, "unknown built-in mux handler");
        return NULL;
    }
    cwist_mux_group_handle(g->group, method, path, fn);
    free(path);
    return NULL;
}

static napi_value mux_group_handle_ex_js(napi_env env, napi_callback_info info) {
    napi_value argv[6], out;
    cwist_http_method_t method = CWIST_HTTP_GET;
    int32_t status = 200;
    if (!get_args(env, info, 6, argv)) return NULL;
    js_mux_group *g = get_tagged_external(env, argv[0], MAGIC_MUX_GROUP, "expected MuxGroup");
    if (!g || !g->group || !g->owner || g->owner->destroyed) {
        return throw_error(env, "cwist: group or router is destroyed");
    }
    if (!get_method_enum(env, argv[1], &method)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[3], &status));
    char *path = get_text(env, argv[2]);
    if (!path) return NULL;
    mux_static_ctx *ctx = build_mux_static_ctx(env, status, argv[4], argv[5]);
    if (!ctx) {
        free(path);
        return NULL;
    }
    bool ok = cwist_mux_group_handle_ex(g->group, method, path, mux_static_handler, ctx,
                                        mux_static_destroy);
    free(path);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value mux_serve_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_mux_router *r = get_tagged_external(env, argv[0], MAGIC_MUX_ROUTER, "expected MuxRouter");
    js_http_req *rq =
        r ? get_tagged_external(env, argv[1], MAGIC_HTTP_REQ, "expected HttpRequest") : NULL;
    js_http_res *rs =
        rq ? get_tagged_external(env, argv[2], MAGIC_HTTP_RES, "expected HttpResponse") : NULL;
    if (!r || !rq || !rs) return NULL;
    if (r->destroyed || !r->router || !rq->req || !rs->res) {
        return throw_error(env, "cwist: router, request, or response is destroyed");
    }
    NAPI_OK(env, napi_get_boolean(env, cwist_mux_serve(r->router, rq->req, rs->res), &out));
    return out;
}

/* --- Middleware factories ------------------------------------------------- */

static napi_value wrap_middleware(napi_env env, cwist_middleware_func fn) {
    napi_value out = NULL;
    if (!fn) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    js_middleware *m = calloc(1, sizeof(*m));
    if (!m) return throw_error(env, "cwist: out of memory");
    m->magic = MAGIC_MIDDLEWARE;
    m->fn = fn;
    if (make_handle(env, m, middleware_finalize, &TAG_MIDDLEWARE, &out) != napi_ok) {
        free(m);
        return throw_error(env, "cwist: cannot create middleware handle");
    }
    return out;
}

static napi_value mw_access_log_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    int32_t fmt = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &fmt));
    if (fmt < (int32_t)CWIST_LOG_COMMON || fmt > (int32_t)CWIST_LOG_JSON) {
        napi_throw_range_error(env, NULL, "invalid access log format");
        return NULL;
    }
    return wrap_middleware(env, cwist_mw_access_log((cwist_log_format_t)fmt));
}

static napi_value mw_compress_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    uint64_t min_size = 0;
    if (!get_args(env, info, 1, argv) || !get_u64_arg(env, argv[0], &min_size)) return NULL;
    return wrap_middleware(env, cwist_mw_compress((size_t)min_size));
}

static napi_value mw_compress_ex_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    uint64_t min_size = 0;
    if (!get_args(env, info, 1, argv) || !get_u64_arg(env, argv[0], &min_size)) return NULL;
    void *user_ctx = NULL;
    cwist_middleware_ctx_destroy_func destroy = NULL;
    cwist_middleware_func_ex fn_ex = cwist_mw_compress_ex((size_t)min_size, &user_ctx, &destroy);
    if (!fn_ex) {
        if (destroy && user_ctx) destroy(user_ctx);
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    js_middleware *m = calloc(1, sizeof(*m));
    if (!m) {
        if (destroy && user_ctx) destroy(user_ctx);
        return throw_error(env, "cwist: out of memory");
    }
    m->magic = MAGIC_MIDDLEWARE;
    m->fn_ex = fn_ex;
    m->user_ctx = user_ctx;
    m->destroy = destroy;
    m->is_ex = true;
    if (make_handle(env, m, middleware_finalize, &TAG_MIDDLEWARE, &out) != napi_ok) {
        if (destroy && user_ctx) destroy(user_ctx);
        free(m);
        return throw_error(env, "cwist: cannot create middleware handle");
    }
    return out;
}

static napi_value mw_cors_js(napi_env env, napi_callback_info info) {
    (void)info;
    return wrap_middleware(env, cwist_mw_cors());
}

static napi_value mw_cors_allow_origin_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    char *origin = get_text(env, argv[0]);
    if (!origin) return NULL;
    cwist_middleware_func fn = cwist_mw_cors_allow_origin(origin);
    free(origin);
    return wrap_middleware(env, fn);
}

static napi_value mw_cors_config_js(napi_env env, napi_callback_info info) {
    napi_value argv[5];
    bool allow_creds = false, ok = false;
    int32_t max_age = -1;
    if (!get_args(env, info, 5, argv)) return NULL;
    size_t count = 0;
    char **origins = read_string_array(env, argv[0], MAX_CORS_ORIGINS, &count);
    if (!origins) return NULL;
    if (napi_get_value_bool(env, argv[1], &allow_creds) != napi_ok ||
        napi_get_value_int32(env, argv[4], &max_age) != napi_ok) {
        free_string_array(origins, count);
        return throw_error(env, "cwist: invalid CORS config arguments");
    }
    char *methods = get_optional_text(env, argv[2], &ok);
    if (!ok) {
        free_string_array(origins, count);
        return NULL;
    }
    char *headers = get_optional_text(env, argv[3], &ok);
    if (!ok) {
        free(methods);
        free_string_array(origins, count);
        return NULL;
    }
    cwist_middleware_func fn = cwist_mw_cors_config(
        (const char *const *)origins, count, allow_creds, methods, headers, max_age);
    free(headers);
    free(methods);
    free_string_array(origins, count);
    return wrap_middleware(env, fn);
}

static napi_value mw_csrf_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    return wrap_middleware(env, cwist_mw_csrf(a->app));
}

static napi_value mw_jwt_auth_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    char *secret = get_text(env, argv[0]);
    if (!secret) return NULL;
    cwist_middleware_func fn = cwist_mw_jwt_auth(secret);
    free(secret);
    return wrap_middleware(env, fn);
}

static napi_value mw_jwt_get_claims_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    const cwist_jwt_claims *claims = cwist_mw_jwt_get_claims(r->req);
    if (!claims) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    const cJSON *json = cwist_jwt_claims_json(claims);
    if (!json) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    char *text = cJSON_PrintUnformatted(json);
    if (!text) return throw_error(env, "cwist: cannot serialize JWT claims");
    napi_status st = napi_create_string_utf8(env, text, NAPI_AUTO_LENGTH, &out);
    free(text);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create claims string");
    return out;
}

static napi_value mw_metrics_js(napi_env env, napi_callback_info info) {
    (void)info;
    return wrap_middleware(env, cwist_mw_metrics());
}

static napi_value mw_otel_get_trace_id_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    const char *tid = cwist_mw_otel_get_trace_id(r->req);
    if (tid) {
        NAPI_OK(env, napi_create_string_utf8(env, tid, NAPI_AUTO_LENGTH, &out));
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

static napi_value mw_otel_trace_js(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    bool ok = false;
    uint64_t queue_cap = 0, batch_size = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    char *endpoint = get_optional_text(env, argv[0], &ok);
    if (!ok) return NULL;
    char *service_name = get_optional_text(env, argv[1], &ok);
    if (!ok) {
        free(endpoint);
        return NULL;
    }
    if (!get_u64_arg(env, argv[2], &queue_cap) || !get_u64_arg(env, argv[3], &batch_size)) {
        free(service_name);
        free(endpoint);
        return NULL;
    }
    cwist_otel_cfg_t cfg = {
        .endpoint = endpoint,
        .service_name = service_name,
        .queue_cap = (size_t)queue_cap,
        .batch_size = (size_t)batch_size,
    };
    cwist_middleware_func fn = cwist_mw_otel_trace(&cfg);
    free(service_name);
    free(endpoint);
    return wrap_middleware(env, fn);
}

static napi_value mw_rate_limit_ip_redis_js(napi_env env, napi_callback_info info) {
    napi_value argv[5];
    int32_t rpm = 0;
    uint32_t timeout_ms = 0;
    bool fail_closed = false, ok = false;
    if (!get_args(env, info, 5, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    cwist_redis_pool_t *pool = cwist_app_get_redis_pool(a->app);
    if (!pool) return throw_error(env, "cwist: app has no Redis pool configured");
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &rpm));
    char *prefix = get_optional_text(env, argv[2], &ok);
    if (!ok) return NULL;
    if (napi_get_value_uint32(env, argv[3], &timeout_ms) != napi_ok ||
        napi_get_value_bool(env, argv[4], &fail_closed) != napi_ok) {
        free(prefix);
        return throw_error(env, "cwist: invalid rate limit config");
    }
    cwist_rate_limit_redis_cfg_t cfg = {
        .pool = pool,
        .requests_per_minute = rpm,
        .key_prefix = prefix,
        .timeout_ms = (unsigned)timeout_ms,
        .fail_closed = fail_closed,
    };
    cwist_middleware_func fn = cwist_mw_rate_limit_ip_redis(&cfg);
    free(prefix);
    return wrap_middleware(env, fn);
}

static napi_value mw_rate_limit_reset_js(napi_env env, napi_callback_info info) {
    (void)env;
    (void)info;
    cwist_mw_rate_limit_reset();
    return NULL;
}

static napi_value mw_request_id_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    bool ok = false;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *header = get_optional_text(env, argv[0], &ok);
    if (!ok) return NULL;
    cwist_middleware_func fn = cwist_mw_request_id(header);
    free(header);
    return wrap_middleware(env, fn);
}

static napi_value mw_session_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    return wrap_middleware(env, cwist_mw_session(a->app));
}

static napi_value mw_waf_lite_js(napi_env env, napi_callback_info info) {
    (void)info;
    return wrap_middleware(env, cwist_mw_waf_lite());
}

/* --- Reactor -------------------------------------------------------------- */

typedef struct reactor_event_payload {
    js_reactor *owner;
} reactor_event_payload;

static void reactor_event_cb(int fd, void *ctx) {
    reactor_event_payload *p = (reactor_event_payload *)ctx;
    if (!p || !p->owner) return;
    atomic_store(&p->owner->last_fd, fd);
    atomic_fetch_add(&p->owner->event_count, 1);
}

typedef struct reactor_post_node {
    cwist_reactor_post_t node;
    js_reactor *owner;
} reactor_post_node;

static void reactor_post_cb(void *ctx) {
    reactor_post_node *n = (reactor_post_node *)ctx;
    atomic_fetch_add(&n->owner->post_count, 1);
    reactor_unref(n->owner);
    free(n);
}

static bool reactor_timer_do_arm(js_reactor *r, js_reactor_timer *t, uint64_t delay_us) {
    js_reactor *cur = atomic_load(&t->owner);
    if (cur && cur != r) return false;
    bool ok = cwist_reactor_timer_arm(r->reactor, &t->timer, delay_us);
    if (!ok) return false;
    pthread_mutex_lock(&r->lock);
    if (!t->armed_in_list) {
        t->prev = NULL;
        t->next = r->armed_timers;
        if (r->armed_timers) r->armed_timers->prev = t;
        r->armed_timers = t;
        t->armed_in_list = true;
        atomic_store(&t->owner, r);
        reactor_timer_ref(t);
    }
    pthread_mutex_unlock(&r->lock);
    return true;
}

static void reactor_timer_do_cancel(js_reactor *r, js_reactor_timer *t) {
    if (atomic_load(&t->owner) != r) return;
    cwist_reactor_timer_cancel(r->reactor, &t->timer);
    bool release = false;
    pthread_mutex_lock(&r->lock);
    if (t->armed_in_list) {
        reactor_timer_unlink_locked(r, t);
        atomic_store(&t->owner, NULL);
        release = true;
    }
    pthread_mutex_unlock(&r->lock);
    if (release) reactor_timer_unref(t);
}

static void reactor_timer_cb(void *ctx) {
    js_reactor_timer *t = (js_reactor_timer *)ctx;
    atomic_fetch_add(&t->fired_count, 1);
    js_reactor *owner = atomic_load(&t->owner);
    if (owner) {
        bool release = false;
        pthread_mutex_lock(&owner->lock);
        if (t->armed_in_list) {
            reactor_timer_unlink_locked(owner, t);
            atomic_store(&t->owner, NULL);
            release = true;
        }
        pthread_mutex_unlock(&owner->lock);
        if (release) reactor_timer_unref(t);
    }
}

typedef struct reactor_timer_op_node {
    cwist_reactor_post_t node;
    js_reactor *reactor;
    js_reactor_timer *timer;
    uint64_t delay_us;
    bool is_arm;
} reactor_timer_op_node;

static void reactor_timer_op_cb(void *ctx) {
    reactor_timer_op_node *op = (reactor_timer_op_node *)ctx;
    if (op->reactor->reactor) {
        if (op->is_arm) {
            (void)reactor_timer_do_arm(op->reactor, op->timer, op->delay_us);
        } else {
            reactor_timer_do_cancel(op->reactor, op->timer);
        }
    }
    reactor_timer_unref(op->timer);
    reactor_unref(op->reactor);
    free(op);
}

static void *reactor_thread_main(void *arg) {
    js_reactor *r = (js_reactor *)arg;
    cwist_reactor_run(r->reactor);
    atomic_store(&r->running, false);
    return NULL;
}

static napi_value reactor_create_js(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value handle = NULL;
    cwist_reactor_t *reactor = cwist_reactor_create();
    if (!reactor) return throw_error(env, "cwist_reactor_create failed");
    js_reactor *r = calloc(1, sizeof(*r));
    if (!r) {
        cwist_reactor_destroy(reactor);
        return throw_error(env, "cwist: out of memory");
    }
    r->magic = MAGIC_REACTOR;
    r->reactor = reactor;
    atomic_init(&r->refs, 1);
    atomic_init(&r->running, false);
    atomic_init(&r->event_count, 0);
    atomic_init(&r->post_count, 0);
    atomic_init(&r->last_fd, -1);
    pthread_mutex_init(&r->lock, NULL);
    if (make_handle(env, r, reactor_finalize, &TAG_REACTOR, &handle) != napi_ok) {
        pthread_mutex_destroy(&r->lock);
        cwist_reactor_destroy(reactor);
        free(r);
        return throw_error(env, "cwist: cannot create reactor handle");
    }
    return handle;
}

static napi_value reactor_destroy_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_reactor *r = get_tagged_external(env, argv[0], MAGIC_REACTOR, "expected Reactor");
    if (!r) return NULL;
    reactor_stop_internal(r);
    if (!r->destroyed && r->reactor) {
        cwist_reactor_destroy(r->reactor);
        r->reactor = NULL;
        r->destroyed = true;
    }
    reactor_release_armed_timers(r);
    return NULL;
}

static napi_value reactor_ignore_global_shutdown_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_reactor *r = get_tagged_external(env, argv[0], MAGIC_REACTOR, "expected Reactor");
    if (!r || r->destroyed || !r->reactor) return throw_error(env, "cwist: reactor is destroyed");
    cwist_reactor_ignore_global_shutdown(r->reactor);
    return NULL;
}

static napi_value reactor_start_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_reactor *r = get_tagged_external(env, argv[0], MAGIC_REACTOR, "expected Reactor");
    if (!r || r->destroyed || !r->reactor) return throw_error(env, "cwist: reactor is destroyed");
    pthread_mutex_lock(&r->lock);
    if (r->join_needed || atomic_load(&r->running)) {
        pthread_mutex_unlock(&r->lock);
        NAPI_OK(env, napi_get_boolean(env, false, &out));
        return out;
    }
    atomic_store(&r->running, true);
    if (pthread_create(&r->thread, NULL, reactor_thread_main, r) != 0) {
        atomic_store(&r->running, false);
        pthread_mutex_unlock(&r->lock);
        return throw_error(env, "cwist: cannot start reactor thread");
    }
    r->join_needed = true;
    pthread_mutex_unlock(&r->lock);
    NAPI_OK(env, napi_get_boolean(env, true, &out));
    return out;
}

static napi_value reactor_stop_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_reactor *r = get_tagged_external(env, argv[0], MAGIC_REACTOR, "expected Reactor");
    if (!r) return NULL;
    reactor_stop_internal(r);
    return NULL;
}

static napi_value reactor_add_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    int32_t fd = -1;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_reactor *r = get_tagged_external(env, argv[0], MAGIC_REACTOR, "expected Reactor");
    if (!r || r->destroyed || !r->reactor) return throw_error(env, "cwist: reactor is destroyed");
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &fd));
    reactor_event_payload p = {.owner = r};
    bool ok = cwist_reactor_add(r->reactor, fd, reactor_event_cb, &p, sizeof(p));
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value reactor_add_out_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    int32_t fd = -1;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_reactor *r = get_tagged_external(env, argv[0], MAGIC_REACTOR, "expected Reactor");
    if (!r || r->destroyed || !r->reactor) return throw_error(env, "cwist: reactor is destroyed");
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &fd));
    reactor_event_payload p = {.owner = r};
    bool ok = cwist_reactor_add_out(r->reactor, fd, reactor_event_cb, &p, sizeof(p));
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value reactor_mod_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    int32_t fd = -1;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_reactor *r = get_tagged_external(env, argv[0], MAGIC_REACTOR, "expected Reactor");
    if (!r || r->destroyed || !r->reactor) return throw_error(env, "cwist: reactor is destroyed");
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &fd));
    reactor_event_payload p = {.owner = r};
    bool ok = cwist_reactor_mod(r->reactor, fd, reactor_event_cb, &p, sizeof(p));
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value reactor_del_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    int32_t fd = -1;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_reactor *r = get_tagged_external(env, argv[0], MAGIC_REACTOR, "expected Reactor");
    if (!r || r->destroyed || !r->reactor) return throw_error(env, "cwist: reactor is destroyed");
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &fd));
    NAPI_OK(env, napi_get_boolean(env, cwist_reactor_del(r->reactor, fd), &out));
    return out;
}

static napi_value reactor_post_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_reactor *r = get_tagged_external(env, argv[0], MAGIC_REACTOR, "expected Reactor");
    if (!r || r->destroyed || !r->reactor) return throw_error(env, "cwist: reactor is destroyed");
    reactor_post_node *n = calloc(1, sizeof(*n));
    if (!n) return throw_error(env, "cwist: out of memory");
    n->owner = r;
    n->node.cb = reactor_post_cb;
    n->node.ctx = n;
    reactor_ref(r);
    bool ok = cwist_reactor_post(r->reactor, &n->node);
    if (!ok) {
        reactor_unref(r);
        free(n);
    }
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value reactor_stats_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_reactor *r = get_tagged_external(env, argv[0], MAGIC_REACTOR, "expected Reactor");
    if (!r) return NULL;
    if (napi_create_object(env, &out) != napi_ok ||
        !set_bool_prop(env, out, "running", atomic_load(&r->running)) ||
        !set_double_prop(env, out, "eventCount", (double)atomic_load(&r->event_count)) ||
        !set_double_prop(env, out, "postCount", (double)atomic_load(&r->post_count)) ||
        !set_i32_prop(env, out, "lastFd", atomic_load(&r->last_fd))) {
        return throw_error(env, "cwist: cannot build reactor stats");
    }
    return out;
}

static napi_value reactor_timer_create_js(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value handle = NULL;
    js_reactor_timer *t = calloc(1, sizeof(*t));
    if (!t) return throw_error(env, "cwist: out of memory");
    t->magic = MAGIC_REACTOR_TMR;
    atomic_init(&t->refs, 1);
    atomic_init(&t->fired_count, 0);
    cwist_reactor_timer_init(&t->timer, reactor_timer_cb, t);
    if (make_handle(env, t, reactor_timer_finalize, &TAG_REACTOR_TMR, &handle) != napi_ok) {
        free(t);
        return throw_error(env, "cwist: cannot create reactor timer handle");
    }
    return handle;
}

static napi_value reactor_timer_arm_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    uint64_t delay_us = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_reactor *r = get_tagged_external(env, argv[0], MAGIC_REACTOR, "expected Reactor");
    js_reactor_timer *t =
        r ? get_tagged_external(env, argv[1], MAGIC_REACTOR_TMR, "expected ReactorTimer") : NULL;
    if (!r || !t || !get_u64_arg(env, argv[2], &delay_us)) return NULL;
    if (r->destroyed || !r->reactor) return throw_error(env, "cwist: reactor is destroyed");
    js_reactor *cur_owner = atomic_load(&t->owner);
    if (cur_owner && cur_owner != r) {
        return throw_error(env, "cwist: timer is already armed on another reactor");
    }

    bool ok = false;
    if (atomic_load(&r->running)) {
        reactor_timer_op_node *op = calloc(1, sizeof(*op));
        if (!op) return throw_error(env, "cwist: out of memory");
        op->reactor = r;
        op->timer = t;
        op->delay_us = delay_us;
        op->is_arm = true;
        op->node.cb = reactor_timer_op_cb;
        op->node.ctx = op;
        reactor_ref(r);
        reactor_timer_ref(t);
        ok = cwist_reactor_post(r->reactor, &op->node);
        if (!ok) {
            reactor_timer_unref(t);
            reactor_unref(r);
            free(op);
        }
    } else {
        ok = reactor_timer_do_arm(r, t, delay_us);
    }
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value reactor_timer_cancel_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_reactor *r = get_tagged_external(env, argv[0], MAGIC_REACTOR, "expected Reactor");
    js_reactor_timer *t =
        r ? get_tagged_external(env, argv[1], MAGIC_REACTOR_TMR, "expected ReactorTimer") : NULL;
    if (!r || !t) return NULL;
    if (r->destroyed || !r->reactor) return throw_error(env, "cwist: reactor is destroyed");
    if (atomic_load(&t->owner) != r) return NULL;
    if (atomic_load(&r->running)) {
        reactor_timer_op_node *op = calloc(1, sizeof(*op));
        if (!op) return throw_error(env, "cwist: out of memory");
        op->reactor = r;
        op->timer = t;
        op->is_arm = false;
        op->node.cb = reactor_timer_op_cb;
        op->node.ctx = op;
        reactor_ref(r);
        reactor_timer_ref(t);
        if (!cwist_reactor_post(r->reactor, &op->node)) {
            reactor_timer_unref(t);
            reactor_unref(r);
            free(op);
        }
    } else {
        reactor_timer_do_cancel(r, t);
    }
    return NULL;
}

static napi_value reactor_timer_armed_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_reactor_timer *t =
        get_tagged_external(env, argv[0], MAGIC_REACTOR_TMR, "expected ReactorTimer");
    if (!t) return NULL;
    NAPI_OK(env, napi_get_boolean(env, cwist_reactor_timer_armed(&t->timer), &out));
    return out;
}

static napi_value reactor_timer_fired_count_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_reactor_timer *t =
        get_tagged_external(env, argv[0], MAGIC_REACTOR_TMR, "expected ReactorTimer");
    if (!t) return NULL;
    NAPI_OK(env, napi_create_double(env, (double)atomic_load(&t->fired_count), &out));
    return out;
}

/* --- IO queue ------------------------------------------------------------- */

static void io_queue_job_cb(void *arg) {
    js_io_queue *q = (js_io_queue *)arg;
    atomic_fetch_add(&q->completed_count, 1);
}

static void *io_queue_thread_main(void *arg) {
    js_io_queue *q = (js_io_queue *)arg;
    cwist_io_queue_run(q->queue);
    atomic_store(&q->running, false);
    return NULL;
}

static napi_value io_queue_create_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle = NULL;
    uint64_t capacity = 0;
    if (!get_args(env, info, 1, argv) || !get_u64_arg(env, argv[0], &capacity)) return NULL;
    cwist_io_queue *queue = cwist_io_queue_create((size_t)capacity);
    if (!queue) return throw_error(env, "cwist_io_queue_create failed");
    js_io_queue *q = calloc(1, sizeof(*q));
    if (!q) {
        cwist_io_queue_destroy(queue);
        return throw_error(env, "cwist: out of memory");
    }
    q->magic = MAGIC_IO_QUEUE;
    q->queue = queue;
    atomic_init(&q->running, false);
    atomic_init(&q->completed_count, 0);
    pthread_mutex_init(&q->lock, NULL);
    if (make_handle(env, q, io_queue_finalize, &TAG_IO_QUEUE, &handle) != napi_ok) {
        pthread_mutex_destroy(&q->lock);
        cwist_io_queue_destroy(queue);
        free(q);
        return throw_error(env, "cwist: cannot create IO queue handle");
    }
    return handle;
}

static napi_value io_queue_start_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_io_queue *q = get_tagged_external(env, argv[0], MAGIC_IO_QUEUE, "expected IoQueue");
    if (!q || !q->queue) return throw_error(env, "cwist: IO queue is destroyed");
    pthread_mutex_lock(&q->lock);
    if (q->join_needed || atomic_load(&q->running)) {
        pthread_mutex_unlock(&q->lock);
        NAPI_OK(env, napi_get_boolean(env, false, &out));
        return out;
    }
    atomic_store(&q->running, true);
    if (pthread_create(&q->thread, NULL, io_queue_thread_main, q) != 0) {
        atomic_store(&q->running, false);
        pthread_mutex_unlock(&q->lock);
        return throw_error(env, "cwist: cannot start IO queue thread");
    }
    q->join_needed = true;
    pthread_mutex_unlock(&q->lock);
    NAPI_OK(env, napi_get_boolean(env, true, &out));
    return out;
}

static napi_value io_queue_stop_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_io_queue *q = get_tagged_external(env, argv[0], MAGIC_IO_QUEUE, "expected IoQueue");
    if (!q) return NULL;
    io_queue_stop_internal(q);
    return NULL;
}

static napi_value io_queue_submit_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_io_queue *q = get_tagged_external(env, argv[0], MAGIC_IO_QUEUE, "expected IoQueue");
    if (!q || !q->queue) return throw_error(env, "cwist: IO queue is destroyed");
    NAPI_OK(env, napi_get_boolean(env, cwist_io_queue_submit(q->queue, io_queue_job_cb, q), &out));
    return out;
}

static napi_value io_queue_completed_count_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_io_queue *q = get_tagged_external(env, argv[0], MAGIC_IO_QUEUE, "expected IoQueue");
    if (!q) return NULL;
    NAPI_OK(env, napi_create_double(env, (double)atomic_load(&q->completed_count), &out));
    return out;
}

static napi_value io_queue_destroy_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_io_queue *q = get_tagged_external(env, argv[0], MAGIC_IO_QUEUE, "expected IoQueue");
    if (!q) return NULL;
    io_queue_stop_internal(q);
    if (q->queue) {
        cwist_io_queue_destroy(q->queue);
        q->queue = NULL;
    }
    return NULL;
}

/* --- Connection registry -------------------------------------------------- */

static napi_value conn_registry_track_js(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value handle = NULL;
    js_conn_token *t = calloc(1, sizeof(*t));
    if (!t) return throw_error(env, "cwist: out of memory");
    t->magic = MAGIC_CONN_TOKEN;
    atomic_init(&t->closed, false);
    atomic_init(&t->tracked, true);
    cwist_conn_registry_track(t, conn_token_close);
    if (make_handle(env, t, conn_token_finalize, &TAG_CONN_TOKEN, &handle) != napi_ok) {
        (void)cwist_conn_registry_untrack(t);
        free(t);
        return throw_error(env, "cwist: cannot create conn token handle");
    }
    return handle;
}

static napi_value conn_registry_adopt_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_conn_token *t = get_tagged_external(env, argv[0], MAGIC_CONN_TOKEN, "expected ConnToken");
    if (!t) return NULL;
    NAPI_OK(env, napi_get_boolean(env, cwist_conn_registry_adopt(t), &out));
    return out;
}

static napi_value conn_registry_untrack_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_conn_token *t = get_tagged_external(env, argv[0], MAGIC_CONN_TOKEN, "expected ConnToken");
    if (!t) return NULL;
    bool removed = cwist_conn_registry_untrack(t);
    atomic_store(&t->tracked, false);
    NAPI_OK(env, napi_get_boolean(env, removed, &out));
    return out;
}

static napi_value conn_registry_closed_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_conn_token *t = get_tagged_external(env, argv[0], MAGIC_CONN_TOKEN, "expected ConnToken");
    if (!t) return NULL;
    NAPI_OK(env, napi_get_boolean(env, atomic_load(&t->closed), &out));
    return out;
}

static napi_value conn_registry_flush_js(napi_env env, napi_callback_info info) {
    (void)info;
    (void)env;
    /* cwist-ack: cwist_conn_registry_flush */
    cwist_conn_registry_flush();
    return NULL;
}

static napi_value conn_registry_sweep_all_js(napi_env env, napi_callback_info info) {
    (void)info;
    (void)env;
    cwist_conn_registry_sweep_all();
    return NULL;
}

static napi_value conn_registry_pending_count_js(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value out;
    NAPI_OK(env, napi_create_double(env, (double)cwist_conn_registry_pending_count(), &out));
    return out;
}

/* --- Streaming request assembly ------------------------------------------- */

typedef struct stream_collect {
    uint8_t *buf;
    size_t len;
    size_t cap;
    bool failed;
} stream_collect;

static int stream_collect_write(void *ctx, const char *data, size_t len) {
    stream_collect *c = (stream_collect *)ctx;
    if (c->failed) return -1;
    if (len == 0) return 0;
    if (len > SIZE_MAX - c->len) {
        c->failed = true;
        return -1;
    }
    size_t need = c->len + len;
    if (need > c->cap) {
        size_t next = c->cap ? c->cap : 4096u;
        while (next < need) {
            if (next > SIZE_MAX / 2) {
                next = need;
                break;
            }
            next *= 2;
        }
        uint8_t *nbuf = realloc(c->buf, next);
        if (!nbuf) {
            c->failed = true;
            return -1;
        }
        c->buf = nbuf;
        c->cap = next;
    }
    memcpy(c->buf + c->len, data, len);
    c->len += len;
    return 0;
}

static napi_value stream_req_begin_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle = NULL;
    const uint8_t *head = NULL;
    size_t head_len = 0;
    if (!get_args(env, info, 1, argv) || !get_buffer_arg(env, argv[0], &head, &head_len)) {
        return NULL;
    }
    cwist_stream_req_t *req = cwist_stream_req_begin((const char *)head, head_len);
    if (!req) return throw_error(env, "cwist_stream_req_begin failed");
    js_stream_req *s = calloc(1, sizeof(*s));
    if (!s) {
        cwist_stream_req_destroy(req);
        return throw_error(env, "cwist: out of memory");
    }
    s->magic = MAGIC_STREAM_REQ;
    s->req = req;
    if (make_handle(env, s, stream_req_finalize, &TAG_STREAM_REQ, &handle) != napi_ok) {
        cwist_stream_req_destroy(req);
        free(s);
        return throw_error(env, "cwist: cannot create stream request handle");
    }
    return handle;
}

static napi_value stream_req_feed_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    const uint8_t *chunk = NULL;
    size_t len = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_stream_req *s = get_tagged_external(env, argv[0], MAGIC_STREAM_REQ, "expected StreamRequest");
    if (!s || !s->req) return throw_error(env, "cwist: stream request is consumed or destroyed");
    if (!get_buffer_arg(env, argv[1], &chunk, &len)) return NULL;
    int rc = cwist_stream_req_feed(s->req, (const char *)chunk, len);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

static napi_value stream_req_end_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_stream_req *s = get_tagged_external(env, argv[0], MAGIC_STREAM_REQ, "expected StreamRequest");
    if (!s || !s->req) return throw_error(env, "cwist: stream request is consumed or destroyed");
    NAPI_OK(env, napi_get_boolean(env, cwist_stream_req_end(s->req) == 0, &out));
    return out;
}

static napi_value stream_req_dispatch_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out, v_buf;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_stream_req *s = get_tagged_external(env, argv[0], MAGIC_STREAM_REQ, "expected StreamRequest");
    js_extra_app *a =
        s ? get_tagged_external(env, argv[1], MAGIC_EXTRA_APP, "expected ExtraApp") : NULL;
    if (!s || !a) return NULL;
    if (!s->req) return throw_error(env, "cwist: stream request is consumed or destroyed");
    if (!a->app) return throw_error(env, "cwist: app is destroyed");
    stream_collect col = {0};
    cwist_stream_req_t *req = s->req;
    s->req = NULL; /* Always consumed by cwist_stream_req_dispatch. */
    int rc = cwist_stream_req_dispatch(req, a->app, stream_collect_write, &col);
    if (napi_create_object(env, &out) != napi_ok ||
        !set_i32_prop(env, out, "status", (int32_t)rc) ||
        napi_create_buffer_copy(env, col.len, col.buf ? (const void *)col.buf : "", NULL, &v_buf) !=
            napi_ok ||
        napi_set_named_property(env, out, "data", v_buf) != napi_ok) {
        free(col.buf);
        return throw_error(env, "cwist: cannot build stream dispatch result");
    }
    free(col.buf);
    return out;
}

static napi_value stream_req_destroy_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_stream_req *s = get_tagged_external(env, argv[0], MAGIC_STREAM_REQ, "expected StreamRequest");
    if (!s) return NULL;
    if (s->req) {
        cwist_stream_req_destroy(s->req);
        s->req = NULL;
    }
    return NULL;
}

/* --- Sockets -------------------------------------------------------------- */

static napi_value make_socket_ipv4_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    uint32_t port = 0, backlog = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    char *address = get_text(env, argv[0]);
    if (!address) return NULL;
    if (napi_get_value_uint32(env, argv[1], &port) != napi_ok || port > 65535u ||
        napi_get_value_uint32(env, argv[2], &backlog) != napi_ok || backlog > 65535u) {
        free(address);
        napi_throw_range_error(env, NULL, "port and backlog must be 0..65535");
        return NULL;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    int fd = cwist_make_socket_ipv4(&addr, address, (uint16_t)port, (uint16_t)backlog);
    free(address);
    if (fd < 0) return throw_error(env, "cwist_make_socket_ipv4 failed");
    uint16_t bound_port = (uint16_t)port;
    socklen_t alen = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &alen) == 0) {
        bound_port = ntohs(addr.sin_port);
    }
    if (napi_create_object(env, &out) != napi_ok ||
        !set_i32_prop(env, out, "fd", fd) ||
        !set_u32_prop(env, out, "port", bound_port)) {
        close(fd);
        return throw_error(env, "cwist: cannot build socket result");
    }
    return out;
}

static napi_value make_socket_dual_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    uint32_t port = 0, backlog = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    char *address = get_text(env, argv[0]);
    if (!address) return NULL;
    if (napi_get_value_uint32(env, argv[1], &port) != napi_ok || port > 65535u ||
        napi_get_value_uint32(env, argv[2], &backlog) != napi_ok || backlog > 65535u) {
        free(address);
        napi_throw_range_error(env, NULL, "port and backlog must be 0..65535");
        return NULL;
    }
    struct sockaddr_in6 addr;
    memset(&addr, 0, sizeof(addr));
    int fd = cwist_make_socket_dual(&addr, address, (uint16_t)port, (uint16_t)backlog);
    free(address);
    if (fd < 0) return throw_error(env, "cwist_make_socket_dual failed");
    uint16_t bound_port = (uint16_t)port;
    socklen_t alen = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &alen) == 0) {
        bound_port = ntohs(addr.sin6_port);
    }
    if (napi_create_object(env, &out) != napi_ok ||
        !set_i32_prop(env, out, "fd", fd) ||
        !set_u32_prop(env, out, "port", bound_port)) {
        close(fd);
        return throw_error(env, "cwist: cannot build socket result");
    }
    return out;
}

/* --- App extra helpers & multiport ---------------------------------------- */

static napi_value app_create_js(napi_env env, napi_callback_info info) {
    (void)info;
    cwist_app *app = cwist_app_create();
    if (!app) return throw_error(env, "cwist_app_create failed");
    return wrap_extra_app(env, app, true);
}

static napi_value app_destroy_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a) return NULL;
    if (a->owned && a->app) {
        cwist_app_destroy(a->app);
        a->app = NULL;
    }
    return NULL;
}

static napi_value app_use_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    js_middleware *m =
        a ? get_tagged_external(env, argv[1], MAGIC_MIDDLEWARE, "expected Middleware") : NULL;
    if (!a || !m) return NULL;
    if (!a->app) return throw_error(env, "cwist: app is destroyed");
    if (m->is_ex) {
        if (m->consumed) return throw_error(env, "cwist: extended middleware already attached");
        bool failed = take_error(
            cwist_app_use_ex(a->app, NULL, m->fn_ex, m->user_ctx, m->destroy));
        m->consumed = true;
        m->user_ctx = NULL;
        m->destroy = NULL;
        NAPI_OK(env, napi_get_boolean(env, !failed, &out));
        return out;
    }
    cwist_app_use(a->app, m->fn);
    NAPI_OK(env, napi_get_boolean(env, true, &out));
    return out;
}

static napi_value app_asset_prefix_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    char *prefix = get_text(env, argv[1]);
    if (!prefix) return NULL;
    bool failed = take_error(cwist_app_asset_prefix(a->app, prefix));
    free(prefix);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value app_asset_add_js(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    const uint8_t *data = NULL;
    size_t len = 0;
    bool ok = false;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    char *name = get_text(env, argv[1]);
    if (!name) return NULL;
    if (!get_buffer_arg(env, argv[2], &data, &len)) {
        free(name);
        return NULL;
    }
    char *ct = get_optional_text(env, argv[3], &ok);
    if (!ok) {
        free(name);
        return NULL;
    }
    bool failed = take_error(cwist_app_asset_add(a->app, name, data, len, ct));
    free(ct);
    free(name);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value app_asset_add_file_js(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    bool ok = false;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    char *name = get_text(env, argv[1]);
    char *path = name ? get_text(env, argv[2]) : NULL;
    if (!path) {
        free(name);
        return NULL;
    }
    char *ct = get_optional_text(env, argv[3], &ok);
    if (!ok) {
        free(path);
        free(name);
        return NULL;
    }
    bool failed = take_error(cwist_app_asset_add_file(a->app, name, path, ct));
    free(ct);
    free(path);
    free(name);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value app_asset_url_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    char *name = get_text(env, argv[1]);
    if (!name) return NULL;
    const char *url = cwist_app_asset_url(a->app, name);
    free(name);
    if (url) {
        NAPI_OK(env, napi_create_string_utf8(env, url, NAPI_AUTO_LENGTH, &out));
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

static napi_value app_auto_rdbms_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    int32_t port = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &port));
    NAPI_OK(env, napi_get_boolean(env, cwist_app_auto_rdbms(a->app, port), &out));
    return out;
}

static napi_value app_configure_bdr_js(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    uint64_t max_bytes = 0, revalidate_hits = 0;
    double max_age = 0.0;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    if (!get_u64_arg(env, argv[1], &max_bytes)) return NULL;
    NAPI_OK(env, napi_get_value_double(env, argv[2], &max_age));
    if (!get_u64_arg(env, argv[3], &revalidate_hits)) return NULL;
    cwist_app_configure_bdr(a->app, (size_t)max_bytes, (time_t)max_age, revalidate_hits);
    return NULL;
}

static napi_value app_enable_metrics_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    cwist_app_enable_metrics(a->app);
    return NULL;
}

static napi_value app_enable_openapi_js(napi_env env, napi_callback_info info) {
    napi_value argv[6];
    bool ok = false;
    if (!get_args(env, info, 6, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    char *json_path = get_optional_text(env, argv[1], &ok);
    if (!ok) return NULL;
    char *title = get_optional_text(env, argv[2], &ok);
    char *version = ok ? get_optional_text(env, argv[3], &ok) : NULL;
    char *desc = ok ? get_optional_text(env, argv[4], &ok) : NULL;
    char *server_url = ok ? get_optional_text(env, argv[5], &ok) : NULL;
    if (!ok) {
        free(server_url);
        free(desc);
        free(version);
        free(title);
        free(json_path);
        return NULL;
    }
    cwist_openapi_meta_t meta = {
        .title = title,
        .version = version,
        .description = desc,
        .server_url = server_url,
    };
    cwist_app_enable_openapi(a->app, json_path, &meta);
    free(server_url);
    free(desc);
    free(version);
    free(title);
    free(json_path);
    return NULL;
}

static napi_value app_enable_swagger_js(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    char *mount_path = get_text(env, argv[1]);
    char *openapi_path = mount_path ? get_text(env, argv[2]) : NULL;
    if (!openapi_path) {
        free(mount_path);
        return NULL;
    }
    cwist_app_enable_swagger(a->app, mount_path, openapi_path);
    free(openapi_path);
    free(mount_path);
    return NULL;
}

static napi_value app_get_db_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    return wrap_opaque_ptr(env, OPAQUE_DB, cwist_app_get_db(a->app));
}

static napi_value app_get_db_pool_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    return wrap_opaque_ptr(env, OPAQUE_DB_POOL, cwist_app_get_db_pool(a->app));
}

static napi_value app_get_redis_pool_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    return wrap_opaque_ptr(env, OPAQUE_REDIS_POOL, cwist_app_get_redis_pool(a->app));
}

static napi_value app_get_scheduler_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    return wrap_opaque_ptr(env, OPAQUE_SCHEDULER, cwist_app_get_scheduler(a->app));
}

static napi_value app_grpc_health_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    NAPI_OK(env, napi_get_boolean(env, cwist_app_grpc_health(a->app) == 0, &out));
    return out;
}

static napi_value app_grpc_health_set_status_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    bool serving = false;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    char *service = get_text(env, argv[1]);
    if (!service) return NULL;
    if (napi_get_value_bool(env, argv[2], &serving) != napi_ok) {
        free(service);
        return throw_error(env, "cwist: expected boolean serving flag");
    }
    int rc = cwist_app_grpc_health_set_status(a->app, service, serving ? 1 : 0);
    free(service);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

static napi_value app_grpc_health_watchers_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    NAPI_OK(env, napi_create_int32(env, cwist_app_grpc_health_watchers(a->app), &out));
    return out;
}

static napi_value app_grpc_reflection_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    NAPI_OK(env, napi_get_boolean(env, cwist_app_grpc_reflection(a->app) == 0, &out));
    return out;
}

static napi_value app_grpc_unregister_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    char *service = get_text(env, argv[1]);
    char *method = service ? get_text(env, argv[2]) : NULL;
    if (!method) {
        free(service);
        return NULL;
    }
    int rc = cwist_app_grpc_unregister(a->app, service, method, NULL);
    free(method);
    free(service);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

static napi_value app_healthz_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_http_res *r = get_tagged_external(env, argv[0], MAGIC_HTTP_RES, "expected HttpResponse");
    if (!r || !r->res) return throw_error(env, "cwist: response is destroyed");
    cwist_app_healthz(r->res);
    return NULL;
}

static napi_value app_http3_context_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    return wrap_http3_ctx(env, cwist_app_http3_context(a->app), false);
}

static napi_value app_set_max_memspace_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    uint64_t size = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app || !get_u64_arg(env, argv[1], &size)) return NULL;
    cwist_app_set_max_memspace(a->app, (size_t)size);
    return NULL;
}

static napi_value app_set_tls_groups_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    bool ok = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    char *groups = get_optional_text(env, argv[1], &ok);
    if (!ok) return NULL;
    cwist_app_set_tls_groups(a->app, groups);
    free(groups);
    return NULL;
}

static napi_value app_use_db_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    char *path = get_text(env, argv[1]);
    if (!path) return NULL;
    bool failed = take_error(cwist_app_use_db(a->app, path));
    free(path);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value app_use_db_pool_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    uint64_t max_conns = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app || !get_u64_arg(env, argv[2], &max_conns)) return NULL;
    char *path = get_text(env, argv[1]);
    if (!path) return NULL;
    bool failed = take_error(cwist_app_use_db_pool(a->app, path, (size_t)max_conns));
    free(path);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value app_use_ech_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    char *ech_key = get_text(env, argv[1]);
    char *ech_dir = ech_key ? get_text(env, argv[2]) : NULL;
    if (!ech_dir) {
        free(ech_key);
        return NULL;
    }
    bool failed = take_error(cwist_app_use_ech(a->app, ech_key, ech_dir));
    free(ech_dir);
    free(ech_key);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value app_use_http3_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    bool enabled = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &enabled));
    bool failed = take_error(cwist_app_use_http3(a->app, enabled));
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value app_use_https3_js(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    bool enabled = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &enabled));
    bool failed = take_error(cwist_app_use_https3(a->app, enabled));
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value app_use_nuke_db_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    int32_t sync_ms = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    char *path = get_text(env, argv[1]);
    if (!path) return NULL;
    if (napi_get_value_int32(env, argv[2], &sync_ms) != napi_ok) {
        free(path);
        return throw_error(env, "cwist: expected integer syncIntervalMs");
    }
    bool failed = take_error(cwist_app_use_nuke_db(a->app, path, sync_ms));
    free(path);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value app_use_pqc_layer_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    bool enabled = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &enabled));
    cwist_app_use_pqc_layer(a->app, enabled);
    return NULL;
}

static napi_value app_use_redis_js(napi_env env, napi_callback_info info) {
    napi_value argv[4], out;
    int32_t port = 0;
    uint64_t max_conns = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    char *host = get_text(env, argv[1]);
    if (!host) return NULL;
    if (napi_get_value_int32(env, argv[2], &port) != napi_ok ||
        !get_u64_arg(env, argv[3], &max_conns)) {
        free(host);
        return NULL;
    }
    bool failed = take_error(cwist_app_use_redis(a->app, host, port, (size_t)max_conns));
    free(host);
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value app_use_scheduler_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    uint64_t workers = 0, cap = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app || !get_u64_arg(env, argv[1], &workers) ||
        !get_u64_arg(env, argv[2], &cap)) {
        return NULL;
    }
    bool failed = take_error(cwist_app_use_scheduler(a->app, (size_t)workers, (size_t)cap));
    NAPI_OK(env, napi_get_boolean(env, !failed, &out));
    return out;
}

static napi_value app_ws_allow_origins_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    char *path = get_text(env, argv[1]);
    if (!path) return NULL;
    char **origins = NULL;
    size_t count = 0;
    if (!is_null_or_undef(env, argv[2])) {
        origins = read_string_array(env, argv[2], MAX_WS_ORIGINS, &count);
        if (!origins) {
            free(path);
            return NULL;
        }
    }
    bool ok = cwist_app_ws_allow_origins(a->app, path, (const char *const *)origins, count);
    free_string_array(origins, count);
    free(path);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value app_ws_set_deflate_js(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    bool enabled = false;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    char *path = get_text(env, argv[1]);
    if (!path) return NULL;
    if (napi_get_value_bool(env, argv[2], &enabled) != napi_ok) {
        free(path);
        return throw_error(env, "cwist: expected boolean enabled");
    }
    bool ok = cwist_app_ws_set_deflate(a->app, path, enabled);
    free(path);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

static napi_value multiport_get_app_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    uint32_t port = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_extra_app *a = get_tagged_external(env, argv[0], MAGIC_EXTRA_APP, "expected ExtraApp");
    if (!a || !a->app) return throw_error(env, "cwist: app is destroyed");
    if (napi_get_value_uint32(env, argv[1], &port) != napi_ok || port > 65535u) {
        napi_throw_range_error(env, NULL, "port must be 0..65535");
        return NULL;
    }
    cwist_app *sub = cwist_multiport_get_app(&a->app, (unsigned short)port);
    return wrap_extra_app(env, sub, false);
}

static napi_value create_multiport_from_array_js(napi_env env, napi_callback_info info) {
    napi_value argv[1], out, arr;
    bool is_arr = false;
    uint32_t n = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    if (napi_is_array(env, argv[0], &is_arr) != napi_ok || !is_arr ||
        napi_get_array_length(env, argv[0], &n) != napi_ok) {
        napi_throw_type_error(env, NULL, "expected an array of port numbers");
        return NULL;
    }
    unsigned short stack_ports[CWIST_MULTIPORT_MAX_PORTS + 1];
    size_t copy_n = n <= (CWIST_MULTIPORT_MAX_PORTS + 1) ? n : (CWIST_MULTIPORT_MAX_PORTS + 1);
    for (size_t i = 0; i < copy_n; i++) {
        napi_value item;
        uint32_t p = 0;
        if (napi_get_element(env, argv[0], (uint32_t)i, &item) != napi_ok ||
            napi_get_value_uint32(env, item, &p) != napi_ok || p > 65535u) {
            napi_throw_range_error(env, NULL, "each port must be 0..65535");
            return NULL;
        }
        stack_ports[i] = (unsigned short)p;
    }
    cwist_multiport_t mp = cwist_create_multiport_from_array(stack_ports, copy_n);
    if (napi_create_object(env, &out) != napi_ok ||
        !set_bool_prop(env, out, "valid", mp.valid) ||
        !set_u32_prop(env, out, "count", (uint32_t)mp.count) ||
        napi_create_array_with_length(env, mp.count, &arr) != napi_ok) {
        return throw_error(env, "cwist: cannot build multiport descriptor");
    }
    for (size_t i = 0; i < mp.count; i++) {
        napi_value pv;
        NAPI_OK(env, napi_create_uint32(env, mp.ports[i], &pv));
        NAPI_OK(env, napi_set_element(env, arr, (uint32_t)i, pv));
    }
    NAPI_OK(env, napi_set_named_property(env, out, "ports", arr));
    return out;
}

/* --- Declarative request binding helpers ---------------------------------- */

typedef struct bind_plan {
    cwist_bind_field_t fields[MAX_BIND_FIELDS];
    cwist_bind_rule_t rules[MAX_BIND_FIELDS][MAX_BIND_RULES + 1];
    char *keys[MAX_BIND_FIELDS];
    char *patterns[MAX_BIND_FIELDS][MAX_BIND_RULES];
    cwist_bind_schema_t schema;
    uint8_t *out_buf;
    size_t field_count;
} bind_plan;

static size_t align8(size_t n) {
    return (n + 7u) & ~7u;
}

static void bind_plan_free(bind_plan *p) {
    for (size_t i = 0; i < p->field_count; i++) {
        free(p->keys[i]);
        for (size_t j = 0; j < MAX_BIND_RULES; j++) free(p->patterns[i][j]);
    }
    free(p->out_buf);
}

static bool parse_bind_type(const char *s, cwist_bind_field_type_t *type_out, size_t *size_out) {
    if (strcmp(s, "bool") == 0) {
        *type_out = CWIST_BIND_BOOL;
        *size_out = sizeof(bool);
        return true;
    }
    if (strcmp(s, "int") == 0) {
        *type_out = CWIST_BIND_INT;
        *size_out = sizeof(int);
        return true;
    }
    if (strcmp(s, "uint") == 0) {
        *type_out = CWIST_BIND_UINT;
        *size_out = sizeof(unsigned int);
        return true;
    }
    if (strcmp(s, "float") == 0) {
        *type_out = CWIST_BIND_FLOAT;
        *size_out = sizeof(float);
        return true;
    }
    if (strcmp(s, "double") == 0) {
        *type_out = CWIST_BIND_DOUBLE;
        *size_out = sizeof(double);
        return true;
    }
    if (strcmp(s, "string") == 0) {
        *type_out = CWIST_BIND_STRING;
        *size_out = BIND_STR_CAP;
        return true;
    }
    return false;
}

static bool build_bind_plan(napi_env env, napi_value schema_arr, bind_plan *p) {
    memset(p, 0, sizeof(*p));
    bool is_arr = false;
    uint32_t count = 0;
    if (napi_is_array(env, schema_arr, &is_arr) != napi_ok || !is_arr ||
        napi_get_array_length(env, schema_arr, &count) != napi_ok) {
        napi_throw_type_error(env, NULL, "schema must be an array of field descriptors");
        return false;
    }
    if (count > MAX_BIND_FIELDS) {
        napi_throw_range_error(env, NULL, "schema exceeds maximum field count (32)");
        return false;
    }
    size_t offset = 0;
    for (uint32_t i = 0; i < count; i++) {
        napi_value fd_obj, v_key, v_type, v_prop;
        if (napi_get_element(env, schema_arr, i, &fd_obj) != napi_ok ||
            napi_get_named_property(env, fd_obj, "key", &v_key) != napi_ok ||
            napi_get_named_property(env, fd_obj, "type", &v_type) != napi_ok) {
            bind_plan_free(p);
            napi_throw_type_error(env, NULL, "each schema field requires key and type");
            return false;
        }
        char *key = get_text(env, v_key);
        char *type_s = key ? get_text(env, v_type) : NULL;
        if (!type_s) {
            free(key);
            bind_plan_free(p);
            return false;
        }
        cwist_bind_field_type_t ftype = CWIST_BIND_STRING;
        size_t fsize = 0;
        if (!parse_bind_type(type_s, &ftype, &fsize)) {
            free(type_s);
            free(key);
            bind_plan_free(p);
            napi_throw_type_error(env, NULL, "unknown bind field type");
            return false;
        }
        free(type_s);

        p->keys[i] = key;
        p->field_count = i + 1;

        size_t ridx = 0;
        bool flag = false;
        double dval = 0.0;
        if (napi_get_named_property(env, fd_obj, "required", &v_prop) == napi_ok &&
            !is_null_or_undef(env, v_prop) && napi_get_value_bool(env, v_prop, &flag) == napi_ok &&
            flag && ridx < MAX_BIND_RULES) {
            p->rules[i][ridx++].type = CWIST_BIND_RULE_REQUIRED;
        }
        if (napi_get_named_property(env, fd_obj, "email", &v_prop) == napi_ok &&
            !is_null_or_undef(env, v_prop) && napi_get_value_bool(env, v_prop, &flag) == napi_ok &&
            flag && ridx < MAX_BIND_RULES) {
            p->rules[i][ridx++].type = CWIST_BIND_RULE_EMAIL;
        }
        if (napi_get_named_property(env, fd_obj, "minLen", &v_prop) == napi_ok &&
            !is_null_or_undef(env, v_prop) && napi_get_value_double(env, v_prop, &dval) == napi_ok &&
            ridx < MAX_BIND_RULES) {
            if (!isfinite(dval) || dval < 0.0 || dval > (double)SIZE_MAX) {
                bind_plan_free(p);
                napi_throw_range_error(env, NULL, "minLen must be a finite non-negative size");
                return false;
            }
            p->rules[i][ridx].type = CWIST_BIND_RULE_MIN_LEN;
            p->rules[i][ridx++].u.min_len = (size_t)dval;
        }
        if (napi_get_named_property(env, fd_obj, "maxLen", &v_prop) == napi_ok &&
            !is_null_or_undef(env, v_prop) && napi_get_value_double(env, v_prop, &dval) == napi_ok &&
            ridx < MAX_BIND_RULES) {
            if (!isfinite(dval) || dval < 0.0 || dval > (double)SIZE_MAX) {
                bind_plan_free(p);
                napi_throw_range_error(env, NULL, "maxLen must be a finite non-negative size");
                return false;
            }
            p->rules[i][ridx].type = CWIST_BIND_RULE_MAX_LEN;
            p->rules[i][ridx++].u.max_len = (size_t)dval;
        }
        if (napi_get_named_property(env, fd_obj, "minVal", &v_prop) == napi_ok &&
            !is_null_or_undef(env, v_prop) && napi_get_value_double(env, v_prop, &dval) == napi_ok &&
            ridx < MAX_BIND_RULES) {
            p->rules[i][ridx].type = CWIST_BIND_RULE_MIN_VAL;
            p->rules[i][ridx++].u.min_val = (long double)dval;
        }
        if (napi_get_named_property(env, fd_obj, "maxVal", &v_prop) == napi_ok &&
            !is_null_or_undef(env, v_prop) && napi_get_value_double(env, v_prop, &dval) == napi_ok &&
            ridx < MAX_BIND_RULES) {
            p->rules[i][ridx].type = CWIST_BIND_RULE_MAX_VAL;
            p->rules[i][ridx++].u.max_val = (long double)dval;
        }
        if (napi_get_named_property(env, fd_obj, "regex", &v_prop) == napi_ok &&
            !is_null_or_undef(env, v_prop) && ridx < MAX_BIND_RULES) {
            char *pat = get_text(env, v_prop);
            if (!pat) {
                bind_plan_free(p);
                return false;
            }
            p->patterns[i][ridx] = pat;
            p->rules[i][ridx].type = CWIST_BIND_RULE_REGEX;
            p->rules[i][ridx++].u.pattern = pat;
        }
        p->rules[i][ridx].type = (cwist_bind_rule_type_t)-1;

        p->fields[i].json_key = p->keys[i];
        p->fields[i].target_type = ftype;
        p->fields[i].target_offset = offset;
        p->fields[i].target_size = fsize;
        p->fields[i].rules = p->rules[i];
        p->fields[i].rule_count = ridx + 1;
        offset = align8(offset + fsize);
    }

    size_t buf_size = offset > 0 ? offset : 8u;
    p->out_buf = calloc(1, buf_size);
    if (!p->out_buf) {
        bind_plan_free(p);
        throw_error(env, "cwist: out of memory");
        return false;
    }
    p->schema.fields = p->fields;
    p->schema.field_count = count;
    p->schema.struct_size = buf_size;
    return true;
}

static napi_value build_bind_data_obj(napi_env env, const bind_plan *p) {
    napi_value obj;
    if (napi_create_object(env, &obj) != napi_ok) return throw_error(env, "cwist: OOM");
    for (size_t i = 0; i < p->field_count; i++) {
        const cwist_bind_field_t *f = &p->fields[i];
        const uint8_t *ptr = p->out_buf + f->target_offset;
        bool ok = false;
        switch (f->target_type) {
            case CWIST_BIND_BOOL: {
                bool v = false;
                memcpy(&v, ptr, sizeof(v));
                ok = set_bool_prop(env, obj, f->json_key, v);
                break;
            }
            case CWIST_BIND_INT: {
                int v = 0;
                memcpy(&v, ptr, sizeof(v));
                ok = set_i32_prop(env, obj, f->json_key, (int32_t)v);
                break;
            }
            case CWIST_BIND_UINT: {
                unsigned int v = 0;
                memcpy(&v, ptr, sizeof(v));
                ok = set_u32_prop(env, obj, f->json_key, (uint32_t)v);
                break;
            }
            case CWIST_BIND_FLOAT: {
                float v = 0.0f;
                memcpy(&v, ptr, sizeof(v));
                ok = set_double_prop(env, obj, f->json_key, (double)v);
                break;
            }
            case CWIST_BIND_DOUBLE: {
                double v = 0.0;
                memcpy(&v, ptr, sizeof(v));
                ok = set_double_prop(env, obj, f->json_key, v);
                break;
            }
            case CWIST_BIND_STRING: {
                ok = set_str_or_null_prop(env, obj, f->json_key, (const char *)ptr);
                break;
            }
            default:
                ok = true;
                break;
        }
        if (!ok) return throw_error(env, "cwist: cannot build bound object");
    }
    return obj;
}

static napi_value build_bind_result_obj(napi_env env, bool ok, const bind_plan *p,
                                        const cwist_bind_result_t *res) {
    napi_value out, data, errs;
    if (napi_create_object(env, &out) != napi_ok || !set_bool_prop(env, out, "ok", ok)) {
        return throw_error(env, "cwist: cannot build bind result");
    }
    if (ok) {
        data = build_bind_data_obj(env, p);
        if (!data) return NULL;
    } else {
        NAPI_OK(env, napi_get_null(env, &data));
    }
    NAPI_OK(env, napi_set_named_property(env, out, "data", data));

    size_t err_n = (res && !ok) ? res->error_count : 0;
    NAPI_OK(env, napi_create_array_with_length(env, err_n, &errs));
    for (size_t i = 0; i < err_n; i++) {
        napi_value e;
        if (napi_create_object(env, &e) != napi_ok ||
            !set_str_or_null_prop(env, e, "field", res->errors[i].key) ||
            !set_str_or_null_prop(env, e, "message", res->errors[i].message) ||
            napi_set_element(env, errs, (uint32_t)i, e) != napi_ok) {
            return throw_error(env, "cwist: cannot build bind error entry");
        }
    }
    NAPI_OK(env, napi_set_named_property(env, out, "errors", errs));
    return out;
}

static napi_value app_req_bind_json_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    bind_plan p;
    if (!build_bind_plan(env, argv[1], &p)) return NULL;
    cwist_bind_result_t res;
    memset(&res, 0, sizeof(res));
    bool ok = cwist_app_req_bind_json(r->req, &p.schema, p.out_buf, &res);
    napi_value out = build_bind_result_obj(env, ok, &p, &res);
    bind_plan_free(&p);
    return out;
}

static napi_value app_req_bind_form_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    bind_plan p;
    if (!build_bind_plan(env, argv[1], &p)) return NULL;
    cwist_bind_result_t res;
    memset(&res, 0, sizeof(res));
    bool ok = cwist_app_req_bind_form(r->req, &p.schema, p.out_buf, &res);
    napi_value out = build_bind_result_obj(env, ok, &p, &res);
    bind_plan_free(&p);
    return out;
}

static napi_value app_req_bind_query_js(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_http_req *r = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    if (!r || !r->req) return throw_error(env, "cwist: request is destroyed");
    bind_plan p;
    if (!build_bind_plan(env, argv[1], &p)) return NULL;
    cwist_bind_result_t res;
    memset(&res, 0, sizeof(res));
    bool ok = cwist_app_req_bind_query(r->req, &p.schema, p.out_buf, &res);
    napi_value out = build_bind_result_obj(env, ok, &p, &res);
    bind_plan_free(&p);
    return out;
}

static napi_value app_req_bind_json_or_400_js(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_http_req *rq = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    js_http_res *rs =
        rq ? get_tagged_external(env, argv[1], MAGIC_HTTP_RES, "expected HttpResponse") : NULL;
    if (!rq || !rs) return NULL;
    if (!rq->req || !rs->res) return throw_error(env, "cwist: request or response is destroyed");
    bind_plan p;
    if (!build_bind_plan(env, argv[2], &p)) return NULL;
    bool ok = cwist_app_req_bind_json_or_400(rq->req, rs->res, &p.schema, p.out_buf);
    napi_value out = build_bind_result_obj(env, ok, &p, NULL);
    bind_plan_free(&p);
    return out;
}

static napi_value app_req_bind_query_or_400_js(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_http_req *rq = get_tagged_external(env, argv[0], MAGIC_HTTP_REQ, "expected HttpRequest");
    js_http_res *rs =
        rq ? get_tagged_external(env, argv[1], MAGIC_HTTP_RES, "expected HttpResponse") : NULL;
    if (!rq || !rs) return NULL;
    if (!rq->req || !rs->res) return throw_error(env, "cwist: request or response is destroyed");
    bind_plan p;
    if (!build_bind_plan(env, argv[2], &p)) return NULL;
    bool ok = cwist_app_req_bind_query_or_400(rq->req, rs->res, &p.schema, p.out_buf);
    napi_value out = build_bind_result_obj(env, ok, &p, NULL);
    bind_plan_free(&p);
    return out;
}

/* --- Module registration -------------------------------------------------- */

bool register_server_extra(napi_env env, napi_value exports) {
    const napi_property_descriptor functions[] = {
        /* HTTP helpers */
        {"httpFormatDate", NULL, http_format_date, NULL, NULL, NULL, napi_enumerable, NULL},
        {"httpParseDate", NULL, http_parse_date, NULL, NULL, NULL, napi_enumerable, NULL},
        {"httpStringToMethodLen", NULL, http_string_to_method_len, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpParseRequest", NULL, http_parse_request, NULL, NULL, NULL, napi_enumerable, NULL},
        {"httpParseRequestLen", NULL, http_parse_request_len, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpRequestCreate", NULL, http_request_create_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpRequestDestroy", NULL, http_request_destroy_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpRequestInfo", NULL, http_request_info, NULL, NULL, NULL, napi_enumerable, NULL},
        {"httpRequestAddHeader", NULL, http_request_add_header, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpRequestRemoveHeader", NULL, http_request_remove_header, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpRequestHeader", NULL, http_request_header_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpRequestQueryParam", NULL, http_request_query_param_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpRequestPathParam", NULL, http_request_path_param_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpRequestApp", NULL, http_request_app_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"httpRequestDb", NULL, http_request_db_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"httpRequestClientIp", NULL, http_request_client_ip_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpRequestWantsFragment", NULL, http_request_wants_fragment_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpRequestFragmentTarget", NULL, http_request_fragment_target_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpResponseCreate", NULL, http_response_create_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpResponseCreateInArena", NULL, http_response_create_in_arena_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpResponseDestroy", NULL, http_response_destroy_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpResponseSetStatus", NULL, http_response_set_status_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpResponseStatus", NULL, http_response_status_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpResponseAddHeader", NULL, http_response_add_header_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpResponseRemoveHeader", NULL, http_response_remove_header, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpResponseHeader", NULL, http_response_header_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpResponseSetBody", NULL, http_response_set_body_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpResponseBody", NULL, http_response_body_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"httpResponseSetBodyPtr", NULL, http_response_set_body_ptr_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpResponseSetBodyPtrManaged", NULL, http_response_set_body_ptr_managed_js, NULL, NULL,
         NULL, napi_enumerable, NULL},
        {"httpResponseSetAltSvc", NULL, http_response_set_alt_svc_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpResponseAddSecurityHeaders", NULL, http_response_add_security_headers_js, NULL, NULL,
         NULL, napi_enumerable, NULL},
        {"httpResponseAddHsts", NULL, http_response_add_hsts_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpResponseSetHtml", NULL, http_response_set_html_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpResponseSetView", NULL, http_response_set_view_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpResponseAddOob", NULL, http_response_add_oob_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpResponseHtmlRedirect", NULL, http_response_html_redirect_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpResponseSendFile", NULL, http_response_send_file_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpResponseSerialize", NULL, http_response_serialize_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpResponseSerializeHeaders", NULL, http_response_serialize_headers_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpResponseStringify", NULL, http_response_stringify_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpResponseStreamBegin", NULL, http_response_stream_begin_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpResponseStreamWrite", NULL, http_response_stream_write_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpResponseStreamEnd", NULL, http_response_stream_end_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpContinuationShedCount", NULL, http_continuation_shed_count_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpInflightCount", NULL, http_inflight_count_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        /* HTTPS context & metrics */
        {"httpsInitContext", NULL, https_init_context_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"httpsInitContextWithOptions", NULL, https_init_context_with_options_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpsDestroyContext", NULL, https_destroy_context_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpsReloadContext", NULL, https_reload_context_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpsAddSniCert", NULL, https_add_sni_cert_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"httpsSetClientCa", NULL, https_set_client_ca_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"httpsSetOcspResponse", NULL, https_set_ocsp_response_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpsSetTicketRotationSec", NULL, https_set_ticket_rotation_sec_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpsRotateTicketKey", NULL, https_rotate_ticket_key_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpsIdleTimeoutMs", NULL, https_idle_timeout_ms_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"httpsPendingHandshakes", NULL, https_pending_handshakes_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"httpsTlsMetrics", NULL, https_tls_metrics_js, NULL, NULL, NULL, napi_enumerable, NULL},
        /* HTTP/2 flow control */
        {"h2FlowControlCreate", NULL, h2_fc_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"h2FlowControlState", NULL, h2_fc_state, NULL, NULL, NULL, napi_enumerable, NULL},
        {"h2FlowControlUpdateRtt", NULL, h2_fc_update_rtt, NULL, NULL, NULL, napi_enumerable, NULL},
        {"h2FlowControlReceive", NULL, h2_fc_receive, NULL, NULL, NULL, napi_enumerable, NULL},
        {"h2FlowControlConsume", NULL, h2_fc_consume, NULL, NULL, NULL, napi_enumerable, NULL},
        {"h2FlowControlMaybeWindowUpdate", NULL, h2_fc_maybe_window_update, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"h2FlowControlAddSendWindow", NULL, h2_fc_add_send_window, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"h2FlowControlAddSendWindowChecked", NULL, h2_fc_add_send_window_checked, NULL, NULL,
         NULL, napi_enumerable, NULL},
        {"h2StreamFlowControlCreate", NULL, h2_sfc_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"h2StreamFlowControlState", NULL, h2_sfc_state, NULL, NULL, NULL, napi_enumerable, NULL},
        {"h2StreamFlowControlReceive", NULL, h2_sfc_receive, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"h2StreamFlowControlConsume", NULL, h2_sfc_consume, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"h2StreamFlowControlMaybeWindowUpdate", NULL, h2_sfc_maybe_window_update, NULL, NULL,
         NULL, napi_enumerable, NULL},
        {"h2StreamFlowControlAddSendWindow", NULL, h2_sfc_add_send_window, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"h2StreamFlowControlAddSendWindowChecked", NULL, h2_sfc_add_send_window_checked, NULL,
         NULL, NULL, napi_enumerable, NULL},
        {"h2StreamFlowControlAdjustSendWindow", NULL, h2_sfc_adjust_send_window, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"h2FlowControlPacingAllowance", NULL, h2_fc_pacing_allowance, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"h2FlowControlReserveSend", NULL, h2_fc_reserve_send, NULL, NULL, NULL, napi_enumerable,
         NULL},
        /* HTTP/3 server context & config */
        {"http3InitContext", NULL, http3_init_context_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"http3InitContextEphemeral", NULL, http3_init_context_ephemeral_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"http3DestroyContext", NULL, http3_destroy_context_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"http3ReloadContext", NULL, http3_reload_context_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"http3LastCloseError", NULL, http3_last_close_error_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"http3SetDatagramEnabled", NULL, http3_set_datagram_enabled_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"http3SetEarlyData", NULL, http3_set_early_data_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"http3SetPushEnabled", NULL, http3_set_push_enabled_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"http3SetHandshakeTimeout", NULL, http3_set_handshake_timeout_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"http3SetIdleTimeout", NULL, http3_set_idle_timeout_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"http3SetNoprogressTimeout", NULL, http3_set_noprogress_timeout_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"http3SetPingPeriod", NULL, http3_set_ping_period_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"http3SetStreamPriority", NULL, http3_set_stream_priority_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        /* Healthz */
        {"healthzRegisterEx", NULL, healthz_register_ex_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"healthzAddProbeEx", NULL, healthz_add_probe_ex_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"healthzRun", NULL, healthz_run_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"healthzCheckKind", NULL, healthz_check_kind_js, NULL, NULL, NULL, napi_enumerable, NULL},
        /* Metrics extras */
        {"metricObserveLd", NULL, metric_observe_ld_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"metricSetLd", NULL, metric_set_ld_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"metricsServeHttp", NULL, metrics_serve_http_js, NULL, NULL, NULL, napi_enumerable, NULL},
        /* Mux */
        {"muxRouterCreate", NULL, mux_router_create_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"muxRouterDestroy", NULL, mux_router_destroy_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"muxHandle", NULL, mux_handle_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"muxHandleEx", NULL, mux_handle_ex_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"muxFindRoute", NULL, mux_find_route_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"muxRouteInfo", NULL, mux_route_info_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"muxRouteUse", NULL, mux_route_use_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"muxGroupCreate", NULL, mux_group_create_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"muxGroupDestroy", NULL, mux_group_destroy_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"muxGroupHandle", NULL, mux_group_handle_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"muxGroupHandleEx", NULL, mux_group_handle_ex_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"muxServe", NULL, mux_serve_js, NULL, NULL, NULL, napi_enumerable, NULL},
        /* Middleware */
        {"mwAccessLog", NULL, mw_access_log_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mwCompress", NULL, mw_compress_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mwCompressEx", NULL, mw_compress_ex_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mwCors", NULL, mw_cors_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mwCorsAllowOrigin", NULL, mw_cors_allow_origin_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"mwCorsConfig", NULL, mw_cors_config_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mwCsrf", NULL, mw_csrf_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mwJwtAuth", NULL, mw_jwt_auth_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mwJwtGetClaims", NULL, mw_jwt_get_claims_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mwMetrics", NULL, mw_metrics_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mwOtelGetTraceId", NULL, mw_otel_get_trace_id_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"mwOtelTrace", NULL, mw_otel_trace_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mwRateLimitIpRedis", NULL, mw_rate_limit_ip_redis_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"mwRateLimitReset", NULL, mw_rate_limit_reset_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mwRequestId", NULL, mw_request_id_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mwSession", NULL, mw_session_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"mwWafLite", NULL, mw_waf_lite_js, NULL, NULL, NULL, napi_enumerable, NULL},
        /* Reactor */
        {"reactorCreate", NULL, reactor_create_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"reactorDestroy", NULL, reactor_destroy_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"reactorIgnoreGlobalShutdown", NULL, reactor_ignore_global_shutdown_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"reactorStart", NULL, reactor_start_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"reactorStop", NULL, reactor_stop_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"reactorAdd", NULL, reactor_add_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"reactorAddOut", NULL, reactor_add_out_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"reactorMod", NULL, reactor_mod_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"reactorDel", NULL, reactor_del_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"reactorPost", NULL, reactor_post_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"reactorStats", NULL, reactor_stats_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"reactorTimerCreate", NULL, reactor_timer_create_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"reactorTimerArm", NULL, reactor_timer_arm_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"reactorTimerCancel", NULL, reactor_timer_cancel_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"reactorTimerArmed", NULL, reactor_timer_armed_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"reactorTimerFiredCount", NULL, reactor_timer_fired_count_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        /* IO Queue */
        {"ioQueueCreate", NULL, io_queue_create_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ioQueueStart", NULL, io_queue_start_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ioQueueStop", NULL, io_queue_stop_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ioQueueSubmit", NULL, io_queue_submit_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"ioQueueCompletedCount", NULL, io_queue_completed_count_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"ioQueueDestroy", NULL, io_queue_destroy_js, NULL, NULL, NULL, napi_enumerable, NULL},
        /* Conn registry */
        {"connRegistryTrack", NULL, conn_registry_track_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"connRegistryAdopt", NULL, conn_registry_adopt_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"connRegistryUntrack", NULL, conn_registry_untrack_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"connRegistryClosed", NULL, conn_registry_closed_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"connRegistryFlush", NULL, conn_registry_flush_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"connRegistrySweepAll", NULL, conn_registry_sweep_all_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"connRegistryPendingCount", NULL, conn_registry_pending_count_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        /* Stream request */
        {"streamReqBegin", NULL, stream_req_begin_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"streamReqFeed", NULL, stream_req_feed_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"streamReqEnd", NULL, stream_req_end_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"streamReqDispatch", NULL, stream_req_dispatch_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"streamReqDestroy", NULL, stream_req_destroy_js, NULL, NULL, NULL, napi_enumerable, NULL},
        /* Sockets */
        {"makeSocketIpv4", NULL, make_socket_ipv4_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"makeSocketDual", NULL, make_socket_dual_js, NULL, NULL, NULL, napi_enumerable, NULL},
        /* App extra helpers & multiport */
        {"extraAppCreate", NULL, app_create_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"extraAppDestroy", NULL, app_destroy_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"extraAppUse", NULL, app_use_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appAssetPrefix", NULL, app_asset_prefix_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appAssetAdd", NULL, app_asset_add_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appAssetAddFile", NULL, app_asset_add_file_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appAssetUrl", NULL, app_asset_url_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appAutoRdbms", NULL, app_auto_rdbms_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appConfigureBdr", NULL, app_configure_bdr_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appEnableMetrics", NULL, app_enable_metrics_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appEnableOpenapi", NULL, app_enable_openapi_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appEnableSwagger", NULL, app_enable_swagger_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appGetDb", NULL, app_get_db_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appGetDbPool", NULL, app_get_db_pool_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appGetRedisPool", NULL, app_get_redis_pool_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appGetScheduler", NULL, app_get_scheduler_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appGrpcHealth", NULL, app_grpc_health_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appGrpcHealthSetStatus", NULL, app_grpc_health_set_status_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"appGrpcHealthWatchers", NULL, app_grpc_health_watchers_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"appGrpcReflection", NULL, app_grpc_reflection_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"appGrpcUnregister", NULL, app_grpc_unregister_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"appHealthz", NULL, app_healthz_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appHttp3Context", NULL, app_http3_context_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appSetMaxMemspace", NULL, app_set_max_memspace_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"appSetTlsGroups", NULL, app_set_tls_groups_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appUseDb", NULL, app_use_db_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appUseDbPool", NULL, app_use_db_pool_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appUseEch", NULL, app_use_ech_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appUseHttp3", NULL, app_use_http3_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appUseHttps3", NULL, app_use_https3_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appUseNukeDb", NULL, app_use_nuke_db_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appUsePqcLayer", NULL, app_use_pqc_layer_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appUseRedis", NULL, app_use_redis_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appUseScheduler", NULL, app_use_scheduler_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appWsAllowOrigins", NULL, app_ws_allow_origins_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"appWsSetDeflate", NULL, app_ws_set_deflate_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"multiportGetApp", NULL, multiport_get_app_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"createMultiportFromArray", NULL, create_multiport_from_array_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        /* Declarative request binding */
        {"appReqBindJson", NULL, app_req_bind_json_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appReqBindForm", NULL, app_req_bind_form_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appReqBindQuery", NULL, app_req_bind_query_js, NULL, NULL, NULL, napi_enumerable, NULL},
        {"appReqBindJsonOr400", NULL, app_req_bind_json_or_400_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"appReqBindQueryOr400", NULL, app_req_bind_query_or_400_js, NULL, NULL, NULL,
         napi_enumerable, NULL},
    };
    return define_functions(env, exports, functions, sizeof(functions) / sizeof(functions[0]));
}
