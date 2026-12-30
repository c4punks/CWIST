/**
 * @file addon.c
 * @brief Node-API bridge between CWIST and JavaScript.
 *
 * Threads. CWIST calls route handlers on its own threads; JavaScript runs on
 * one thread. For each request the CWIST side copies what JavaScript may read
 * (struct exchange), takes over the response with cwist_async_defer(), and
 * queues the exchange on a thread-safe function. The JavaScript side answers
 * it with respond(), from the handler or any time later. No CWIST thread
 * waits for JavaScript, and JavaScript never touches the C request.
 *
 * The server runs on a thread of its own, because cwist_app_listen_ex()
 * blocks until shutdown. It is the C1M reactor server in one process: Node
 * must not be forked once it runs, and in that mode a cleartext response is
 * written by the reactor, so a slow client cannot block the JavaScript thread.
 *
 * Only the functions exported at the end of this file are visible to
 * index.js, which checks argument types and ranges before calling them.
 */
#include <node_api.h>

#include "cwist.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Requests waiting for the JavaScript thread. Past this many, new requests
 * get 503 instead of growing the queue without bound. */
#define MAX_QUEUED 65536u

typedef enum { MSG_REQUEST, MSG_LISTENING, MSG_CLOSED } msg_kind;

/* First member of everything sent through the thread-safe function. */
typedef struct msg {
    msg_kind kind;
} msg;

typedef struct js_app {
    cwist_app *app;
    atomic_size_t refs; /* The JavaScript object, a running server, each exchange. */
    /* Server run; set on the JavaScript thread before the threads start. */
    napi_threadsafe_function tsfn;
    pthread_t server;
    pthread_t watcher;
    bool serving; /* JavaScript thread only. */
    int port;     /* Requested port, then the bound one once MSG_LISTENING is sent. */
    int rc;       /* Result of cwist_app_listen_ex(), valid after MSG_CLOSED. */
    atomic_bool returned;
    atomic_uint queued;
    msg listening;
    msg closed;
} js_app;

/* Context of one route or error handler. The C app owns it. */
typedef struct route {
    js_app *app;
    uint32_t id;
} route;

typedef struct span {
    const char *data;
    size_t len;
} span;

typedef struct exchange {
    msg head;
    js_app *app;
    cwist_async *async;
    uint32_t route;
    /* Copy of the request in one block; freed once JavaScript has it. */
    char *block;
    const char *method; /* Static string. */
    span path, query, version, body;
    span *pairs; /* header name, value, ...; then parameter name, value, ... */
    size_t header_pairs, param_pairs;
} exchange;

/* CWIST keeps the running flag and the listening socket per process. */
static atomic_bool g_server_active;

/* --- Errors --------------------------------------------------------------- */

static napi_value throw_error(napi_env env, const char *message) {
    bool pending = false;
    napi_is_exception_pending(env, &pending);
    if (!pending) napi_throw_error(env, NULL, message);
    return NULL;
}

#define NAPI_OK(env, call) \
    do { \
        if ((call) != napi_ok) return throw_error((env), "cwist: Node-API call failed: " #call); \
    } while (0)

static bool take_error(cwist_error_t err) {
    bool failed = !cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    return failed;
}

/* --- App lifetime --------------------------------------------------------- */

static void app_ref(js_app *app) {
    atomic_fetch_add(&app->refs, 1);
}

static void app_unref(js_app *app) {
    if (atomic_fetch_sub(&app->refs, 1) != 1) return;
    cwist_app_destroy(app->app); /* Releases every route context. */
    free(app);
}

static void app_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    app_unref((js_app *)data);
}

/* --- Exchange ------------------------------------------------------------- */

typedef struct header_count {
    size_t pairs, bytes;
} header_count;

static int count_header(void *ctx, const char *name, size_t name_len, const char *value,
                        size_t value_len) {
    header_count *c = (header_count *)ctx;
    (void)name;
    (void)value;
    c->pairs++;
    c->bytes += name_len + value_len;
    return 0;
}

typedef struct packer {
    char *cursor;
    span *pair;
} packer;

static span pack(packer *p, span from) {
    span out = {p->cursor, from.len};
    if (from.len) memcpy(p->cursor, from.data, from.len);
    p->cursor += from.len;
    return out;
}

static int pack_header(void *ctx, const char *name, size_t name_len, const char *value,
                       size_t value_len) {
    packer *p = (packer *)ctx;
    *p->pair++ = pack(p, (span){name, name_len});
    *p->pair++ = pack(p, (span){value, value_len});
    return 0;
}

static span cstring(const char *s) {
    return (span){s, s ? strlen(s) : 0};
}

/* Copy @p req; NULL when out of memory. Runs on a CWIST thread. */
static exchange *exchange_create(route *r, const cwist_http_request *req) {
    span path, query, version, body;
    path.data = cwist_http_request_path(req, &path.len);
    query.data = cwist_http_request_query(req, &query.len);
    version.data = cwist_http_request_version(req, &version.len);
    body.data = cwist_http_request_body(req, &body.len);
    size_t bytes = path.len + query.len + version.len + body.len;

    header_count headers = {0, 0};
    cwist_http_request_foreach_header(req, count_header, &headers);
    bytes += headers.bytes;
    size_t params = 0;
    const cwist_query_map *map = req->path_params; /* There is no iterator for query maps. */
    for (size_t i = 0; map && i < map->size; i++) {
        for (const cwist_query_bucket *b = map->buckets[i]; b; b = b->next) {
            params++;
            bytes += cstring(b->key).len + cstring(b->value).len;
        }
    }

    exchange *ex = calloc(1, sizeof(*ex));
    if (!ex) return NULL;
    size_t table = (headers.pairs + params) * 2 * sizeof(span);
    ex->block = malloc(table + bytes + 1);
    if (!ex->block) {
        free(ex);
        return NULL;
    }
    ex->head.kind = MSG_REQUEST;
    ex->app = r->app;
    ex->route = r->id;
    ex->method = cwist_http_method_to_string(cwist_http_request_method(req));
    ex->pairs = (span *)(void *)ex->block;
    ex->header_pairs = headers.pairs;
    ex->param_pairs = params;

    packer p = {ex->block + table, ex->pairs};
    ex->path = pack(&p, path);
    ex->query = pack(&p, query);
    ex->version = pack(&p, version);
    ex->body = pack(&p, body);
    cwist_http_request_foreach_header(req, pack_header, &p);
    for (size_t i = 0; map && i < map->size; i++) {
        for (const cwist_query_bucket *b = map->buckets[i]; b; b = b->next) {
            *p.pair++ = pack(&p, cstring(b->key));
            *p.pair++ = pack(&p, cstring(b->value));
        }
    }
    app_ref(ex->app);
    return ex;
}

/* Drop the exchange. One that was never answered is answered here with
 * @p status, so its connection does not stay parked. */
static void exchange_destroy(exchange *ex, cwist_http_status_t status) {
    if (ex->async) {
        cwist_async_abort(ex->async, status); /* No-op when already completed. */
        cwist_async_release(ex->async);
    }
    app_unref(ex->app);
    free(ex->block);
    free(ex);
}

/* The JavaScript response object was collected without an answer. */
static void exchange_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    exchange_destroy((exchange *)data, CWIST_HTTP_INTERNAL_ERROR);
}

static void answer_now(cwist_http_response *res, cwist_http_status_t status) {
    const char *reason = cwist_http_status_reason(status);
    cwist_http_response_set_status(res, status);
    (void)cwist_http_response_set_body(res, reason, reason ? strlen(reason) : 0);
}

/* Hand a request to JavaScript handler @p r, on a CWIST thread. */
static void forward(route *r, cwist_http_request *req, cwist_http_response *res) {
    js_app *app = r->app;
    if (atomic_fetch_add(&app->queued, 1) >= MAX_QUEUED) {
        atomic_fetch_sub(&app->queued, 1);
        answer_now(res, CWIST_HTTP_SERVICE_UNAVAILABLE);
        return;
    }
    exchange *ex = exchange_create(r, req);
    cwist_async *async = ex ? cwist_async_defer(req, res) : NULL;
    if (!async) {
        atomic_fetch_sub(&app->queued, 1);
        if (ex) exchange_destroy(ex, CWIST_HTTP_INTERNAL_ERROR);
        answer_now(res, CWIST_HTTP_INTERNAL_ERROR);
        return;
    }
    /* Completion drops the first reference; this one is the exchange's. */
    ex->async = cwist_async_retain(async);
    if (napi_call_threadsafe_function(app->tsfn, ex, napi_tsfn_nonblocking) != napi_ok) {
        atomic_fetch_sub(&app->queued, 1);
        exchange_destroy(ex, CWIST_HTTP_SERVICE_UNAVAILABLE); /* Node is exiting. */
    }
}

static void on_request(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    forward((route *)user_ctx, req, res);
}

static void on_status(void *user_ctx, cwist_http_request *req, cwist_http_response *res,
                      cwist_http_status_t status) {
    (void)status; /* Each status has its own handler id. */
    forward((route *)user_ctx, req, res);
}

/* --- Server threads ------------------------------------------------------- */

static void *server_main(void *arg) {
    js_app *app = (js_app *)arg;
    app->rc = cwist_app_listen_ex(app->app, app->port, 1, 1);
    atomic_store(&app->returned, true);
    /* The watcher sends MSG_CLOSED, so it always follows MSG_LISTENING. */
    return NULL;
}

/* cwist_app_listen_ex() has no "now listening" callback. It publishes the
 * socket in g_cwist_listen_fd after bind and listen, and stores the port the
 * kernel picked before that, so watch for the socket. */
static void *watcher_main(void *arg) {
    js_app *app = (js_app *)arg;
    const struct timespec tick = {0, 1000000};
    bool announced = false;
    while (!atomic_load(&app->returned)) {
        if (!announced && __atomic_load_n(&g_cwist_listen_fd, __ATOMIC_SEQ_CST) >= 0) {
            announced = true;
            app->port = app->app->port;
            (void)napi_call_threadsafe_function(app->tsfn, &app->listening, napi_tsfn_nonblocking);
            break;
        }
        nanosleep(&tick, NULL);
    }
    pthread_join(app->server, NULL);
    (void)napi_call_threadsafe_function(app->tsfn, &app->closed, napi_tsfn_nonblocking);
    return NULL;
}

/* Both threads are done: forget the run. JavaScript thread. */
static void server_finish(js_app *app) {
    pthread_join(app->watcher, NULL);
    cwist_shutdown_reset();
    app->serving = false;
    atomic_store(&g_server_active, false);
}

/* Node exits (process.exit(), a worker being terminated) while the server
 * runs. Stop it without a drain: no JavaScript can answer any more. */
static void on_env_cleanup(void *arg) {
    js_app *app = (js_app *)arg;
    g_cwist_drain_timeout_sec = 0;
    /* New calls fail from here on, so handlers answer 503 by themselves. */
    napi_release_threadsafe_function(app->tsfn, napi_tsfn_abort);
    while (!atomic_load(&app->returned)) {
        const struct timespec tick = {0, 1000000};
        cwist_shutdown_request(); /* Repeated in case the socket is not bound yet. */
        nanosleep(&tick, NULL);
    }
    server_finish(app);
    app_unref(app);
}

/* --- JavaScript side of the queue ----------------------------------------- */

static napi_value latin1(napi_env env, span s) {
    napi_value out = NULL;
    napi_create_string_latin1(env, s.data, s.len, &out);
    return out;
}

static napi_value utf8(napi_env env, span s) {
    napi_value out = NULL;
    napi_create_string_utf8(env, s.data, s.len, &out);
    return out;
}

static napi_value pair_array(napi_env env, const span *pairs, size_t count,
                             napi_value (*make)(napi_env, span)) {
    napi_value out = NULL;
    napi_create_array_with_length(env, count * 2, &out);
    for (size_t i = 0; i < count * 2; i++) {
        napi_set_element(env, out, (uint32_t)i, make(env, pairs[i]));
    }
    return out;
}

static void deliver_request(napi_env env, napi_value callback, exchange *ex) {
    atomic_fetch_sub(&ex->app->queued, 1);
    napi_value argv[10];
    napi_create_string_latin1(env, "request", NAPI_AUTO_LENGTH, &argv[0]);
    if (napi_create_external(env, ex, exchange_finalize, NULL, &argv[1]) != napi_ok) {
        exchange_destroy(ex, CWIST_HTTP_INTERNAL_ERROR);
        return;
    }
    napi_create_uint32(env, ex->route, &argv[2]);
    napi_create_string_latin1(env, ex->method, NAPI_AUTO_LENGTH, &argv[3]);
    argv[4] = utf8(env, ex->path);
    argv[5] = latin1(env, ex->query);
    argv[6] = latin1(env, ex->version);
    argv[7] = pair_array(env, ex->pairs, ex->header_pairs, latin1);
    argv[8] = pair_array(env, ex->pairs + ex->header_pairs * 2, ex->param_pairs, utf8);
    napi_create_buffer_copy(env, ex->body.len, ex->body.data, NULL, &argv[9]);
    free(ex->block);
    ex->block = NULL;
    ex->pairs = NULL;
    napi_value undefined;
    napi_get_undefined(env, &undefined);
    napi_call_function(env, undefined, callback, 10, argv, NULL);
}

static void deliver_event(napi_env env, napi_value callback, const char *name, int value) {
    napi_value undefined, argv[2];
    napi_get_undefined(env, &undefined);
    napi_create_string_latin1(env, name, NAPI_AUTO_LENGTH, &argv[0]);
    napi_create_int32(env, value, &argv[1]);
    napi_call_function(env, undefined, callback, 2, argv, NULL);
}

/* Runs on the JavaScript thread for each queued message. @p env is NULL when
 * Node is tearing down and JavaScript can no longer run. */
static void on_message(napi_env env, napi_value callback, void *context, void *data) {
    js_app *app = (js_app *)context;
    msg *m = (msg *)data;
    if (m->kind == MSG_REQUEST) {
        if (env) {
            deliver_request(env, callback, (exchange *)data);
        } else {
            exchange_destroy((exchange *)data, CWIST_HTTP_SERVICE_UNAVAILABLE);
        }
    } else if (env && m->kind == MSG_LISTENING) {
        deliver_event(env, callback, "listening", app->port);
    } else if (env && m->kind == MSG_CLOSED) {
        int rc = app->rc;
        napi_remove_env_cleanup_hook(env, on_env_cleanup, app);
        server_finish(app);
        napi_release_threadsafe_function(app->tsfn, napi_tsfn_release);
        deliver_event(env, callback, "close", rc);
        app_unref(app);
    }
}

/* --- Exported functions --------------------------------------------------- */

static bool get_args(napi_env env, napi_callback_info info, size_t want, napi_value *argv) {
    size_t argc = want;
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < want) {
        throw_error(env, "cwist: wrong number of arguments");
        return false;
    }
    return true;
}

static void *get_external(napi_env env, napi_value value) {
    void *data = NULL;
    if (napi_get_value_external(env, value, &data) != napi_ok || !data) {
        throw_error(env, "cwist: not a native handle");
        return NULL;
    }
    return data;
}

/* Copy a string argument; the caller frees it. */
static char *get_string(napi_env env, napi_value value, bool is_latin1) {
    size_t len = 0;
    napi_status st = is_latin1 ? napi_get_value_string_latin1(env, value, NULL, 0, &len)
                               : napi_get_value_string_utf8(env, value, NULL, 0, &len);
    char *out = st == napi_ok ? malloc(len + 1) : NULL;
    if (out) {
        st = is_latin1 ? napi_get_value_string_latin1(env, value, out, len + 1, &len)
                       : napi_get_value_string_utf8(env, value, out, len + 1, &len);
        if (st != napi_ok) {
            free(out);
            out = NULL;
        }
    }
    if (!out) throw_error(env, "cwist: cannot read a string argument");
    return out;
}

/* createApp() -> handle */
static napi_value create_app(napi_env env, napi_callback_info info) {
    (void)info;
    js_app *app = calloc(1, sizeof(*app));
    if (app) app->app = cwist_app_create();
    if (!app || !app->app) {
        free(app);
        return throw_error(env, "cwist_app_create failed");
    }
    atomic_init(&app->refs, 1);
    app->listening.kind = MSG_LISTENING;
    app->closed.kind = MSG_CLOSED;
    napi_value handle;
    if (napi_create_external(env, app, app_finalize, NULL, &handle) != napi_ok) {
        app_unref(app);
        return throw_error(env, "cwist: cannot create a handle");
    }
    return handle;
}

/* route(app, method, path, id) */
static napi_value add_route(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    if (!get_args(env, info, 4, argv)) return NULL;
    js_app *app = get_external(env, argv[0]);
    uint32_t id = 0;
    if (!app) return NULL;
    if (app->serving) return throw_error(env, "routes cannot be added while the server runs");
    NAPI_OK(env, napi_get_value_uint32(env, argv[3], &id));
    char *method = get_string(env, argv[1], true);
    char *path = method ? get_string(env, argv[2], false) : NULL;
    route *r = path ? malloc(sizeof(*r)) : NULL;
    if (r) {
        *r = (route){app, id};
        /* The app owns r from here on, also when the call fails. */
        if (take_error(cwist_app_route_ex(app->app, cwist_http_string_to_method(method), path, NULL,
                                          CWIST_ENDPOINT_DEFAULT, on_request, r, free))) {
            throw_error(env, "cwist_app_route_ex rejected the route");
        }
    } else if (path) {
        throw_error(env, "cwist: out of memory");
    }
    free(path);
    free(method);
    return NULL;
}

/* onStatus(app, status, id): handler for an error CWIST itself answers. */
static napi_value add_status(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_app *app = get_external(env, argv[0]);
    int32_t status = 0;
    uint32_t id = 0;
    if (!app) return NULL;
    if (app->serving) return throw_error(env, "handlers cannot be added while the server runs");
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &status));
    NAPI_OK(env, napi_get_value_uint32(env, argv[2], &id));
    route *r = malloc(sizeof(*r));
    if (!r) return throw_error(env, "cwist: out of memory");
    *r = (route){app, id};
    if (take_error(cwist_app_register_error_handler_ex(app->app, (cwist_http_status_t)status,
                                                       on_status, r, free))) {
        return throw_error(env, "cwist_app_register_error_handler_ex failed");
    }
    return NULL;
}

/* static(app, prefix, directory, cacheControl): an empty cacheControl keeps
 * CWIST's default. */
static napi_value add_static(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    if (!get_args(env, info, 4, argv)) return NULL;
    js_app *app = get_external(env, argv[0]);
    if (!app) return NULL;
    if (app->serving) return throw_error(env, "directories cannot be added while the server runs");
    char *prefix = get_string(env, argv[1], false);
    char *directory = prefix ? get_string(env, argv[2], false) : NULL;
    char *cache = directory ? get_string(env, argv[3], true) : NULL;
    if (cache) {
        cwist_error_t err = cache[0]
                                ? cwist_app_static_with_cache(app->app, prefix, directory, cache)
                                : cwist_app_static(app->app, prefix, directory);
        if (take_error(err)) throw_error(env, "CWIST rejected the static directory");
    }
    free(cache);
    free(directory);
    free(prefix);
    return NULL;
}

/* listen(app, port, callback): callback(event, ...) gets "listening" with the
 * port, "request" for each request, and "close" with the result, last. */
static napi_value start_listening(napi_env env, napi_callback_info info) {
    napi_value argv[3], name;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_app *app = get_external(env, argv[0]);
    int32_t port = 0;
    if (!app) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &port));
    if (atomic_exchange(&g_server_active, true)) {
        return throw_error(env, "a CWIST server is already running in this process");
    }
    napi_create_string_latin1(env, "cwist", NAPI_AUTO_LENGTH, &name);
    if (napi_create_threadsafe_function(env, argv[2], NULL, name, 0, 1, NULL, NULL, app, on_message,
                                        &app->tsfn) != napi_ok) {
        atomic_store(&g_server_active, false);
        return throw_error(env, "cwist: cannot create a thread-safe function");
    }
    app->port = port;
    app->rc = -1;
    atomic_store(&app->returned, false);
    atomic_store(&app->queued, 0);
    cwist_shutdown_reset();
    __atomic_store_n(&g_cwist_listen_fd, -1, __ATOMIC_SEQ_CST);

    bool started = pthread_create(&app->server, NULL, server_main, app) == 0;
    if (started && pthread_create(&app->watcher, NULL, watcher_main, app) != 0) {
        while (!atomic_load(&app->returned)) {
            const struct timespec tick = {0, 1000000};
            cwist_shutdown_request();
            nanosleep(&tick, NULL);
        }
        pthread_join(app->server, NULL);
        cwist_shutdown_reset();
        started = false;
    }
    if (!started) {
        napi_release_threadsafe_function(app->tsfn, napi_tsfn_abort);
        atomic_store(&g_server_active, false);
        return throw_error(env, "cwist: cannot start the server thread");
    }
    app->serving = true;
    app_ref(app);
    /* Registered after the thread-safe function, so it runs before Node
     * frees that function. */
    napi_add_env_cleanup_hook(env, on_env_cleanup, app);
    return NULL;
}

/* shutdown(app): ask the running server to drain and stop. */
static napi_value request_shutdown(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_app *app = get_external(env, argv[0]);
    if (app && app->serving) cwist_shutdown_request();
    return NULL;
}

/* respond(exchange, status, headers, body) -> boolean. headers is a flat
 * [name, value, ...] array, body a Buffer. False when the exchange was already
 * completed. Throws, leaving the exchange open, when CWIST refuses a header. */
static napi_value respond(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    if (!get_args(env, info, 4, argv)) return NULL;
    exchange *ex = get_external(env, argv[0]);
    int32_t status = 0;
    uint32_t count = 0;
    void *body = NULL;
    size_t body_len = 0;
    if (!ex) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &status));
    NAPI_OK(env, napi_get_array_length(env, argv[2], &count));
    NAPI_OK(env, napi_get_buffer_info(env, argv[3], &body, &body_len));

    cwist_http_response *res = cwist_http_response_create();
    if (!res) return throw_error(env, "cwist_http_response_create failed");
    cwist_http_response_set_status(res, (cwist_http_status_t)status);
    bool ok = cwist_http_response_set_body(res, body, body_len) == 0;
    /* CWIST prepends, so add the headers last to first. */
    for (uint32_t i = count / 2; ok && i-- > 0;) {
        napi_value name, value;
        napi_get_element(env, argv[2], i * 2, &name);
        napi_get_element(env, argv[2], i * 2 + 1, &value);
        char *n = get_string(env, name, true);
        char *v = n ? get_string(env, value, true) : NULL;
        ok = v && !take_error(cwist_http_response_header_add(res, n, v));
        free(v);
        free(n);
    }
    if (!ok) {
        cwist_http_response_destroy(res);
        return throw_error(env, "cwist: cannot build the response");
    }
    bool sent = cwist_async_respond_with(ex->async, res);
    if (!sent) cwist_http_response_destroy(res);
    napi_value out;
    NAPI_OK(env, napi_get_boolean(env, sent, &out));
    return out;
}

static napi_value init(napi_env env, napi_value exports) {
    const napi_property_descriptor functions[] = {
        {"createApp", NULL, create_app, NULL, NULL, NULL, napi_enumerable, NULL},
        {"route", NULL, add_route, NULL, NULL, NULL, napi_enumerable, NULL},
        {"onStatus", NULL, add_status, NULL, NULL, NULL, napi_enumerable, NULL},
        {"static", NULL, add_static, NULL, NULL, NULL, napi_enumerable, NULL},
        {"listen", NULL, start_listening, NULL, NULL, NULL, napi_enumerable, NULL},
        {"shutdown", NULL, request_shutdown, NULL, NULL, NULL, napi_enumerable, NULL},
        {"respond", NULL, respond, NULL, NULL, NULL, napi_enumerable, NULL},
    };
    NAPI_OK(env, napi_define_properties(env, exports, sizeof(functions) / sizeof(functions[0]),
                                        functions));
    return exports;
}

NAPI_MODULE(NODE_GYP_MODULE_NAME, init)
