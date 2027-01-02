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
 * respond() does not wait for the client either. CWIST sends most responses
 * from a thread of its own; the rest go to the writer threads (see Writers).
 *
 * The server runs on a thread of its own, because cwist_app_listen_ex()
 * blocks until shutdown. It is the C1M reactor server in one process: Node
 * must not be forked once it runs, and in that mode a cleartext response is
 * written by the reactor, so a slow client cannot block the JavaScript thread.
 *
 * Only the functions exported at the end of this file, and by the register_*()
 * functions of the other files, are visible to JavaScript. index.js and lib/
 * check argument types and ranges before calling them.
 */
#include <node_api.h>

#include "util.h"

static const napi_type_tag TAG_APP = {0x0248e04992aa2c7aULL, 0x7f6db76f19298117ULL};
static const napi_type_tag TAG_EXCHANGE = {0x7e82491b3ada55dbULL, 0xb72d1eabf92fa2b9ULL};

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

/* Requests waiting for the JavaScript thread. Past this many, new requests
 * get 503 instead of growing the queue without bound. */
#define MAX_QUEUED 65536u
/* The same for the sum of their bodies. One alone may be larger. */
#define MAX_QUEUED_BYTES ((size_t)256 * 1024 * 1024)

/* Writer threads. CWIST has the same default limit for its TLS threads. */
#define MAX_WRITERS 256u

typedef enum { MSG_REQUEST, MSG_LISTENING, MSG_CLOSED } msg_kind;

/* First member of everything sent through the thread-safe function. */
typedef struct msg {
    msg_kind kind;
} msg;

typedef struct js_app {
    cwist_app *app;
    atomic_size_t refs; /* The JavaScript object, a running server, each exchange. */
    bool tls;           /* Serves HTTPS. */
    /* Server run; set on the JavaScript thread before the threads start. */
    napi_threadsafe_function tsfn;
    pthread_t server;
    pthread_t watcher;
    bool serving; /* JavaScript thread only. */
    int port;     /* Requested port, then the bound one once MSG_LISTENING is sent. */
    int rc;       /* Result of cwist_app_listen_ex(), valid after MSG_CLOSED. */
    int old_drain_timeout;  /* g_cwist_drain_timeout_sec before this run. */
    int old_handle_signals; /* g_cwist_handle_signals before this run. */
    atomic_bool returned;
    atomic_uint queued;
    atomic_size_t queued_bytes;
    atomic_size_t tls_open; /* Exchanges with by_writer that are not completed. */
    pthread_mutex_t lock;   /* Guards open and the links of its exchanges. */
    struct exchange *open;  /* Exchanges without an answer. */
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
    struct exchange *next, **link; /* In js_app.open; link is NULL once answered. */
    bool by_writer; /* HTTP/1.1 over TLS: completing it writes to the socket. */
    int fd;
    uint32_t route;
    /* Copy of the request in one block; freed once JavaScript has it. */
    char *block;
    const char *method; /* Static string. */
    span path, query, version, body;
    span allow; /* Value of the Allow header CWIST set for a 405, or empty. */
    span *pairs; /* header name, value, ...; then parameter name, value, ... */
    size_t header_pairs, param_pairs;
} exchange;

/* CWIST keeps the running flag and the listening socket per process. */
static atomic_bool g_server_active;

/* --- Errors --------------------------------------------------------------- */

/* Like take_error(), and throws @p what with the reason the TLS layer gives. */
static bool throw_tls_error(napi_env env, cwist_error_t err, const char *what) {
    if (cwist_error_is_ok(&err)) return take_error(err);
    char message[512];
    const cJSON *json = err.errtype == CWIST_ERR_JSON ? err.error.err_json : NULL;
    const char *reason = cJSON_GetStringValue(cJSON_GetObjectItem(json, "message"));
    const char *detail = cJSON_GetStringValue(cJSON_GetObjectItem(json, "openssl_error"));
    snprintf(message, sizeof(message), "%s%s%s%s%s", what, reason ? ": " : "", reason ? reason : "",
             detail ? ": " : "", detail ? detail : "");
    throw_error(env, message);
    return take_error(err);
}

/* --- App lifetime --------------------------------------------------------- */

static void app_ref(js_app *app) {
    atomic_fetch_add(&app->refs, 1);
}

static void app_unref(js_app *app) {
    if (atomic_fetch_sub(&app->refs, 1) != 1) return;
    cwist_app_destroy(app->app); /* Releases every route context. */
    pthread_mutex_destroy(&app->lock);
    free(app);
}

static void app_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    app_unref((js_app *)data);
}

cwist_app *unwrap_app(napi_env env, napi_value value) {
    js_app *app = get_handle(env, value, &TAG_APP);
    return app ? app->app : NULL;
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

/* Copy @p req and the Allow header of @p res; NULL when out of memory. Runs on
 * a CWIST thread. */
static exchange *exchange_create(route *r, const cwist_http_request *req,
                                 const cwist_http_response *res) {
    span path, query, version, body;
    span allow = cstring(cwist_http_header_get(res->headers, "Allow"));
    path.data = cwist_http_request_path(req, &path.len);
    query.data = cwist_http_request_query(req, &query.len);
    version.data = cwist_http_request_version(req, &version.len);
    body.data = cwist_http_request_body(req, &body.len);
    size_t bytes = path.len + query.len + version.len + body.len + allow.len;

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
    ex->allow = pack(&p, allow);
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

/* Complete the exchange behind @p async with @p res or, when that is NULL,
 * with @p status and a closed connection. */
static void complete(cwist_async *async, cwist_http_response *res, cwist_http_status_t status) {
    if (!res) {
        (void)cwist_async_abort(async, status);
    } else if (!cwist_async_respond_with(async, res)) {
        cwist_http_response_destroy(res);
    }
}

/* --- Writers -------------------------------------------------------------- */

/* CWIST sends a cleartext HTTP/1.1 response from a reactor and an HTTP/2 one
 * from the thread of its connection. HTTP/1.1 over TLS has neither: there,
 * cwist_async_respond_with() writes the response itself and waits while the
 * client does not read. The writer threads make that call, so that the
 * JavaScript thread never waits. A new one starts when all are busy. */

typedef struct answer {
    struct answer *next;
    js_app *app; /* Own reference: the server may be that of a later app. */
    cwist_async *async;
    cwist_http_response *res;
    cwist_http_status_t status;
} answer;

static struct {
    pthread_mutex_t lock;
    pthread_cond_t wake;
    atomic_bool open; /* Written with the lock held. */
    answer *head;
    answer **tail;
    size_t queued, idle, count;
    pthread_t threads[MAX_WRITERS];
} g_writers = {.lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER};

static void sleep_ms(void) {
    const struct timespec tick = {0, 1000000};
    nanosleep(&tick, NULL);
}

static void *writer_main(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_writers.lock);
    for (;;) {
        while (!g_writers.head && atomic_load(&g_writers.open)) {
            g_writers.idle++;
            pthread_cond_wait(&g_writers.wake, &g_writers.lock);
            g_writers.idle--;
        }
        answer *a = g_writers.head;
        if (!a) break;
        g_writers.head = a->next;
        if (!a->next) g_writers.tail = &g_writers.head;
        g_writers.queued--;
        pthread_mutex_unlock(&g_writers.lock);

        /* CWIST cancels TLS writes from a stop request until its server has
         * returned. writers_close() ends that state. */
        while (!atomic_load(&g_cwist_running) && atomic_load(&g_writers.open)) sleep_ms();
        complete(a->async, a->res, a->status);
        cwist_async_release(a->async);
        atomic_fetch_sub(&a->app->tls_open, 1);
        app_unref(a->app);
        free(a);
        pthread_mutex_lock(&g_writers.lock);
    }
    pthread_mutex_unlock(&g_writers.lock);
    return NULL;
}

/* With the lock held. */
static bool writers_grow(void) {
    if (g_writers.count == MAX_WRITERS) return false;
    if (pthread_create(&g_writers.threads[g_writers.count], NULL, writer_main, NULL) != 0) {
        return false;
    }
    g_writers.count++;
    return true;
}

static bool writers_open(void) {
    pthread_mutex_lock(&g_writers.lock);
    g_writers.tail = &g_writers.head;
    atomic_store(&g_writers.open, true);
    bool ok = writers_grow();
    if (!ok) atomic_store(&g_writers.open, false);
    pthread_mutex_unlock(&g_writers.lock);
    return ok;
}

/* Queue the answer of @p ex. False when the server has stopped. */
static bool writers_push(exchange *ex, cwist_http_response *res, cwist_http_status_t status) {
    answer *a = malloc(sizeof(*a));
    if (!a) return false;
    *a = (answer){NULL, ex->app, ex->async, res, status};
    pthread_mutex_lock(&g_writers.lock);
    bool open = atomic_load(&g_writers.open);
    if (open) {
        cwist_async_retain(a->async);
        app_ref(a->app);
        *g_writers.tail = a;
        g_writers.tail = &a->next;
        g_writers.queued++;
        /* Without a new thread the answer waits for one that is busy. */
        if (g_writers.queued > g_writers.idle) (void)writers_grow();
        pthread_cond_signal(&g_writers.wake);
    }
    pthread_mutex_unlock(&g_writers.lock);
    if (!open) free(a);
    return open;
}

/* The server has returned. CWIST does not count a deferred request on
 * HTTP/1.1 over TLS as open, so wait for those here, at most the drain
 * timeout, and stop the writers. */
static void writers_close(js_app *app) {
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (atomic_load(&app->tls_open) > 0) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        time_t passed = now.tv_sec - start.tv_sec - (now.tv_nsec < start.tv_nsec);
        if (passed >= __atomic_load_n(&g_cwist_drain_timeout_sec, __ATOMIC_SEQ_CST)) break;
        if (!atomic_load(&g_cwist_running)) cwist_shutdown_reset(); /* Allows writes again. */
        sleep_ms();
    }
    pthread_mutex_lock(&g_writers.lock);
    atomic_store(&g_writers.open, false);
    pthread_cond_broadcast(&g_writers.wake);
    pthread_mutex_unlock(&g_writers.lock);
    cwist_shutdown_request(); /* Cancels the writes that are left. */
    for (size_t i = 0; i < g_writers.count; i++) pthread_join(g_writers.threads[i], NULL);
    g_writers.count = 0;
}

/* --- Answers -------------------------------------------------------------- */

/* JavaScript, or the end of the server, answers an exchange: the first one that
 * takes it off the list of open ones. */

static void exchange_open(exchange *ex) {
    js_app *app = ex->app;
    pthread_mutex_lock(&app->lock);
    ex->next = app->open;
    ex->link = &app->open;
    if (ex->next) ex->next->link = &ex->next;
    app->open = ex;
    pthread_mutex_unlock(&app->lock);
}

/* With the lock of the app held. False when it was already answered. */
static bool exchange_take(exchange *ex) {
    if (!ex->link) return false;
    *ex->link = ex->next;
    if (ex->next) ex->next->link = ex->link;
    ex->link = NULL;
    return true;
}

/* Complete an exchange after the end of the server. */
static void complete_late(js_app *app, cwist_async *async, bool by_writer, int fd,
                          cwist_http_response *res, cwist_http_status_t status) {
    if (by_writer) shutdown(fd, SHUT_RDWR); /* Fail the write instead of waiting for it. */
    complete(async, res, status);
    if (by_writer) atomic_fetch_sub(&app->tls_open, 1);
}

/* Complete the exchange, see complete(). Takes @p res. False when it was
 * already answered. */
static bool exchange_answer(exchange *ex, cwist_http_response *res, cwist_http_status_t status) {
    pthread_mutex_lock(&ex->app->lock);
    bool first = exchange_take(ex);
    pthread_mutex_unlock(&ex->app->lock);
    if (!first) {
        if (res) cwist_http_response_destroy(res);
    } else if (!ex->by_writer) {
        complete(ex->async, res, status);
    } else if (!writers_push(ex, res, status)) {
        complete_late(ex->app, ex->async, true, ex->fd, res, status);
    }
    return first;
}

/* The server has returned: end the connections of the requests that JavaScript
 * has not answered. A later answer finds the exchange taken, so it cannot reach
 * the client through the next server. */
static void exchanges_abort(js_app *app) {
    for (;;) {
        pthread_mutex_lock(&app->lock);
        exchange *ex = app->open;
        if (!ex) break;
        exchange_take(ex);
        cwist_async *async = cwist_async_retain(ex->async);
        bool by_writer = ex->by_writer;
        int fd = ex->fd;
        pthread_mutex_unlock(&app->lock);
        /* From here on JavaScript may free ex. */
        complete_late(app, async, by_writer, fd, NULL, CWIST_HTTP_SERVICE_UNAVAILABLE);
        cwist_async_release(async);
    }
    pthread_mutex_unlock(&app->lock);
}

/* Drop the exchange. One that was never answered is answered here with
 * @p status, so its connection does not stay parked. */
static void exchange_destroy(exchange *ex, cwist_http_status_t status) {
    if (ex->async) {
        (void)exchange_answer(ex, NULL, status);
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

/* Count a request with a body of @p bytes as waiting for JavaScript. */
static bool queue_enter(js_app *app, size_t bytes) {
    unsigned requests = atomic_fetch_add(&app->queued, 1);
    size_t before = atomic_fetch_add(&app->queued_bytes, bytes);
    return requests < MAX_QUEUED &&
           (before == 0 || (before < MAX_QUEUED_BYTES && bytes <= MAX_QUEUED_BYTES - before));
}

static void queue_leave(js_app *app, size_t bytes) {
    atomic_fetch_sub(&app->queued, 1);
    atomic_fetch_sub(&app->queued_bytes, bytes);
}

/* Hand a request to JavaScript handler @p r, on a CWIST thread. */
static void forward(route *r, cwist_http_request *req, cwist_http_response *res) {
    if (in_memory_dispatch()) {
        answer_now(res, CWIST_HTTP_NOT_IMPLEMENTED);
        return;
    }
    js_app *app = r->app;
    size_t bytes = 0;
    (void)cwist_http_request_body(req, &bytes);
    if (!queue_enter(app, bytes)) {
        queue_leave(app, bytes);
        answer_now(res, CWIST_HTTP_SERVICE_UNAVAILABLE);
        return;
    }
    exchange *ex = exchange_create(r, req, res);
    /* Read before the defer: from then on the request belongs to CWIST. */
    bool by_writer = req->https_conn && !req->h2_queue;
    if (ex) {
        ex->by_writer = by_writer;
        ex->fd = req->client_fd;
    }
    cwist_async *async = ex ? cwist_async_defer(req, res) : NULL;
    if (!async) {
        queue_leave(app, bytes);
        if (ex) exchange_destroy(ex, CWIST_HTTP_INTERNAL_ERROR);
        answer_now(res, CWIST_HTTP_INTERNAL_ERROR);
        return;
    }
    /* Completion drops the first reference; this one is the exchange's. */
    ex->async = cwist_async_retain(async);
    if (by_writer) atomic_fetch_add(&app->tls_open, 1);
    exchange_open(ex);
    if (napi_call_threadsafe_function(app->tsfn, ex, napi_tsfn_nonblocking) != napi_ok) {
        queue_leave(app, bytes);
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

/* --- Stop requests -------------------------------------------------------- */

/* The server takes stop requests until it has returned. A later one would only
 * cancel the writes that writers_close() waits for. */
static atomic_bool g_stoppable;
static atomic_uint g_stop_calls; /* Requests being made at the moment. */

/* Any thread, also from a signal handler. */
static void stop_request(void) {
    atomic_fetch_add(&g_stop_calls, 1);
    if (atomic_load(&g_stoppable)) cwist_shutdown_request();
    atomic_fetch_sub(&g_stop_calls, 1);
}

/* No request has an effect any more once this returns. */
static void stop_requests_end(void) {
    atomic_store(&g_stoppable, false);
    while (atomic_load(&g_stop_calls) > 0) sleep_ms();
}

/* --- Signals -------------------------------------------------------------- */

/* The addon handles SIGTERM and SIGINT itself, not CWIST, so that the listeners
 * of the application run too. The handler asks the server to stop at once, also
 * while JavaScript is busy, and then calls the one it replaced. That is the one
 * Node installs with the first listener: index.js adds a listener before it calls
 * listen(), so a later one does not make Node replace this handler. */
static const int STOP_SIGNALS[] = {SIGTERM, SIGINT};
static struct sigaction g_replaced[2];

static void on_signal(int sig, siginfo_t *info, void *context) {
    int saved_errno = errno;
    stop_request();
    const struct sigaction *next = &g_replaced[sig == SIGINT];
    if (next->sa_flags & SA_SIGINFO) {
        next->sa_sigaction(sig, info, context);
    } else if (next->sa_handler != SIG_DFL && next->sa_handler != SIG_IGN) {
        next->sa_handler(sig);
    }
    errno = saved_errno;
}

static void signals_take(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigfillset(&sa.sa_mask); /* Like Node, whose handler holds a lock. */
    sa.sa_flags = SA_RESTART | SA_SIGINFO;
    sa.sa_sigaction = on_signal;
    for (size_t i = 0; i < 2; i++) {
        sigaction(STOP_SIGNALS[i], NULL, &g_replaced[i]); /* First: on_signal() reads it. */
        sigaction(STOP_SIGNALS[i], &sa, NULL);
    }
}

/* Leaves a signal alone that has another handler by now, or was never taken. */
static void signals_give_back(void) {
    for (size_t i = 0; i < 2; i++) {
        struct sigaction now;
        sigaction(STOP_SIGNALS[i], NULL, &now);
        if ((now.sa_flags & SA_SIGINFO) && now.sa_sigaction == on_signal) {
            sigaction(STOP_SIGNALS[i], &g_replaced[i], NULL);
        }
    }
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
    bool announced = false;
    while (!atomic_load(&app->returned)) {
        if (!announced && __atomic_load_n(&g_cwist_listen_fd, __ATOMIC_SEQ_CST) >= 0) {
            announced = true;
            app->port = app->app->port;
            (void)napi_call_threadsafe_function(app->tsfn, &app->listening, napi_tsfn_nonblocking);
            break;
        }
        sleep_ms();
    }
    pthread_join(app->server, NULL);
    stop_requests_end();
    if (app->tls) writers_close(app);
    exchanges_abort(app);
    (void)napi_call_threadsafe_function(app->tsfn, &app->closed, napi_tsfn_nonblocking);
    return NULL;
}

/* Both threads are done: forget the run. JavaScript thread. */
static void server_finish(js_app *app) {
    pthread_join(app->watcher, NULL);
    signals_give_back();
    cwist_shutdown_reset();
    g_cwist_drain_timeout_sec = app->old_drain_timeout;
    g_cwist_handle_signals = app->old_handle_signals;
    app->serving = false;
    atomic_store(&g_server_active, false);
}

/* Node exits (process.exit(), a worker being terminated) while the server
 * runs. Stop it without a drain: no JavaScript can answer any more. */
static void on_env_cleanup(void *arg) {
    js_app *app = (js_app *)arg;
    __atomic_store_n(&g_cwist_drain_timeout_sec, 0, __ATOMIC_SEQ_CST);
    /* New calls fail from here on, so handlers answer 503 by themselves. */
    napi_release_threadsafe_function(app->tsfn, napi_tsfn_abort);
    while (!atomic_load(&app->returned)) {
        cwist_shutdown_request(); /* Repeated in case the socket is not bound yet. */
        sleep_ms();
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
    queue_leave(ex->app, ex->body.len);
    napi_value argv[11];
    napi_create_string_latin1(env, "request", NAPI_AUTO_LENGTH, &argv[0]);
    if (make_handle(env, ex, exchange_finalize, &TAG_EXCHANGE, &argv[1]) != napi_ok) {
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
    argv[10] = latin1(env, ex->allow);
    free(ex->block);
    ex->block = NULL;
    ex->pairs = NULL;
    napi_value undefined;
    napi_get_undefined(env, &undefined);
    napi_call_function(env, undefined, callback, 11, argv, NULL);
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
    pthread_mutex_init(&app->lock, NULL);
    app->listening.kind = MSG_LISTENING;
    app->closed.kind = MSG_CLOSED;
    napi_value handle;
    if (make_handle(env, app, app_finalize, &TAG_APP, &handle) != napi_ok) {
        app_unref(app);
        return throw_error(env, "cwist: cannot create a handle");
    }
    return handle;
}

/* route(app, method, path, id) */
static napi_value add_route(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    if (!get_args(env, info, 4, argv)) return NULL;
    js_app *app = get_handle(env, argv[0], &TAG_APP);
    uint32_t id = 0;
    if (!app) return NULL;
    if (app->serving) return throw_error(env, "routes cannot be added while the server runs");
    NAPI_OK(env, napi_get_value_uint32(env, argv[3], &id));
    char *method = get_latin1_text(env, argv[1]);
    char *path = method ? get_text(env, argv[2]) : NULL;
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
    js_app *app = get_handle(env, argv[0], &TAG_APP);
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
    js_app *app = get_handle(env, argv[0], &TAG_APP);
    if (!app) return NULL;
    if (app->serving) return throw_error(env, "directories cannot be added while the server runs");
    char *prefix = get_text(env, argv[1]);
    char *directory = prefix ? get_text(env, argv[2]) : NULL;
    char *cache = directory ? get_latin1_text(env, argv[3]) : NULL;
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

/* useHttps(app, certificate, key, http2) */
static napi_value use_https(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    if (!get_args(env, info, 4, argv)) return NULL;
    js_app *app = get_handle(env, argv[0], &TAG_APP);
    bool http2 = false;
    if (!app) return NULL;
    if (app->serving) return throw_error(env, "HTTPS cannot be enabled while the server runs");
    NAPI_OK(env, napi_get_value_bool(env, argv[3], &http2));
    char *cert = get_text(env, argv[1]);
    char *key = cert ? get_text(env, argv[2]) : NULL;
    if (key) {
        /* First, so that the TLS context is built once, with the right ALPN. */
        (void)take_error(cwist_app_use_https2(app->app, http2));
        app->tls = !throw_tls_error(env, cwist_app_use_https(app->app, cert, key),
                                    "cannot use the certificate and key");
        if (!app->tls) (void)take_error(cwist_app_use_https2(app->app, false));
    }
    free(key);
    free(cert);
    return NULL;
}

/* reloadTls(app, certificate, key): also while the server runs. */
static napi_value reload_tls(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_app *app = get_handle(env, argv[0], &TAG_APP);
    if (!app) return NULL;
    char *cert = get_text(env, argv[1]);
    char *key = cert ? get_text(env, argv[2]) : NULL;
    if (key) {
        (void)throw_tls_error(env, cwist_app_reload_tls(app->app, cert, key),
                              "cannot use the certificate and key");
    }
    free(key);
    free(cert);
    return NULL;
}

/* useHttp2(app): cleartext HTTP/2 next to HTTP/1.1. */
static napi_value use_http2(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_app *app = get_handle(env, argv[0], &TAG_APP);
    if (!app) return NULL;
    if (app->serving) return throw_error(env, "HTTP/2 cannot be enabled while the server runs");
    if (take_error(cwist_app_use_http2(app->app, true))) {
        return throw_error(env, "cwist_app_use_http2 failed");
    }
    return NULL;
}

/* enableHealth(app): adds GET /healthz, /live and /ready. */
static napi_value enable_health(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_app *app = get_handle(env, argv[0], &TAG_APP);
    if (!app) return NULL;
    if (app->serving) return throw_error(env, "routes cannot be added while the server runs");
    cwist_app_enable_healthz(app->app);
    return NULL;
}

/* rateLimit(app, requestsPerMinute) */
static napi_value add_rate_limit(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t limit = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_app *app = get_handle(env, argv[0], &TAG_APP);
    if (!app) return NULL;
    if (app->serving) return throw_error(env, "a limit cannot be added while the server runs");
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &limit));
    cwist_middleware_func limiter = cwist_mw_rate_limit_ip(limit);
    if (!limiter) return throw_error(env, "CWIST allows 8 rate limits in a process");
    cwist_app_use(app->app, limiter);
    return NULL;
}

/* listen(app, port, signals, drainTimeout, callback): callback(event, ...)
 * gets "listening" with the port, "request" for each request, and "close" with
 * the result, last. With signals, SIGTERM and SIGINT stop the server. A negative
 * drainTimeout keeps CWIST's own. */
static napi_value start_listening(napi_env env, napi_callback_info info) {
    napi_value argv[5], name;
    if (!get_args(env, info, 5, argv)) return NULL;
    js_app *app = get_handle(env, argv[0], &TAG_APP);
    int32_t port = 0, drain_timeout = 0;
    bool signals = true;
    if (!app) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &port));
    NAPI_OK(env, napi_get_value_bool(env, argv[2], &signals));
    NAPI_OK(env, napi_get_value_int32(env, argv[3], &drain_timeout));
    if (atomic_exchange(&g_server_active, true)) {
        return throw_error(env, "a CWIST server is already running in this process");
    }
    napi_create_string_latin1(env, "cwist", NAPI_AUTO_LENGTH, &name);
    if (napi_create_threadsafe_function(env, argv[4], NULL, name, 0, 1, NULL, NULL, app, on_message,
                                        &app->tsfn) != napi_ok) {
        atomic_store(&g_server_active, false);
        return throw_error(env, "cwist: cannot create a thread-safe function");
    }
    app->port = port;
    app->rc = -1;
    atomic_store(&app->returned, false);
    atomic_store(&app->queued, 0);
    atomic_store(&app->queued_bytes, 0);
    cwist_shutdown_reset();
    __atomic_store_n(&g_cwist_listen_fd, -1, __ATOMIC_SEQ_CST);
    app->old_drain_timeout = g_cwist_drain_timeout_sec;
    if (drain_timeout >= 0) g_cwist_drain_timeout_sec = drain_timeout;

    app->old_handle_signals = g_cwist_handle_signals;
    g_cwist_handle_signals = 0; /* See on_signal(). */
    atomic_store(&g_stoppable, true);
    bool writers = app->tls && writers_open();
    bool started = writers == app->tls && pthread_create(&app->server, NULL, server_main, app) == 0;
    if (started && pthread_create(&app->watcher, NULL, watcher_main, app) != 0) {
        while (!atomic_load(&app->returned)) {
            cwist_shutdown_request();
            sleep_ms();
        }
        pthread_join(app->server, NULL);
        started = false;
    }
    if (!started) {
        if (writers) writers_close(app);
        cwist_shutdown_reset();
        g_cwist_drain_timeout_sec = app->old_drain_timeout;
        g_cwist_handle_signals = app->old_handle_signals;
        napi_release_threadsafe_function(app->tsfn, napi_tsfn_abort);
        atomic_store(&g_server_active, false);
        return throw_error(env, "cwist: cannot start the server thread");
    }
    app->serving = true;
    app_ref(app);
    /* Registered after the thread-safe function, so it runs before Node
     * frees that function. */
    napi_add_env_cleanup_hook(env, on_env_cleanup, app);
    if (signals) signals_take();
    return NULL;
}

/* shutdown(app): ask the running server to drain and stop. */
static napi_value request_shutdown(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_app *app = get_handle(env, argv[0], &TAG_APP);
    if (app && app->serving) stop_request();
    return NULL;
}

/* respond(exchange, status, headers, body) -> boolean. headers is a flat
 * [name, value, ...] array, body a Buffer. False when the exchange was already
 * completed. Throws, leaving the exchange open, when CWIST refuses a header. */
static napi_value respond(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    if (!get_args(env, info, 4, argv)) return NULL;
    exchange *ex = get_handle(env, argv[0], &TAG_EXCHANGE);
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
        char *n = get_latin1_text(env, name);
        char *v = n ? get_latin1_text(env, value) : NULL;
        ok = v && !take_error(cwist_http_response_header_add(res, n, v));
        free(v);
        free(n);
    }
    if (!ok) {
        cwist_http_response_destroy(res);
        return throw_error(env, "cwist: cannot build the response");
    }
    bool sent = exchange_answer(ex, res, (cwist_http_status_t)status);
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
        {"useHttps", NULL, use_https, NULL, NULL, NULL, napi_enumerable, NULL},
        {"reloadTls", NULL, reload_tls, NULL, NULL, NULL, napi_enumerable, NULL},
        {"useHttp2", NULL, use_http2, NULL, NULL, NULL, napi_enumerable, NULL},
        {"enableHealth", NULL, enable_health, NULL, NULL, NULL, napi_enumerable, NULL},
        {"rateLimit", NULL, add_rate_limit, NULL, NULL, NULL, napi_enumerable, NULL},
        {"listen", NULL, start_listening, NULL, NULL, NULL, napi_enumerable, NULL},
        {"shutdown", NULL, request_shutdown, NULL, NULL, NULL, napi_enumerable, NULL},
        {"respond", NULL, respond, NULL, NULL, NULL, napi_enumerable, NULL},
    };
    if (!define_functions(env, exports, functions, sizeof(functions) / sizeof(functions[0])) ||
        !register_app_realtime(env, exports) ||
        !register_client(env, exports) || !register_cookie(env, exports) ||
        !register_core_extra(env, exports) || !register_db(env, exports) ||
        !register_health(env, exports) || !register_http3(env, exports) ||
        !register_jwt(env, exports) || !register_messaging(env, exports) ||
        !register_platform(env, exports) || !register_realtime(env, exports) ||
        !register_schema(env, exports) || !register_security(env, exports) ||
        !register_server_extra(env, exports) || !register_template(env, exports)) {
        return throw_error(env, "cwist: cannot define the functions of the addon");
    }
    return exports;
}

NAPI_MODULE(NODE_GYP_MODULE_NAME, init)
