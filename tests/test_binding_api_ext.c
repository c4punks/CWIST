/**
 * @file test_binding_api_ext.c
 * @brief The second set of C API added for language bindings (#36):
 * context-carrying registrations with a release hook outside cwist_app's
 * own routes, and accessors that let a binding keep structs opaque.
 *
 * Everything here runs in process. The socket behaviour of the WebSocket
 * additions is covered in test_websocket_app_modes.c and
 * test_graphql_subscriptions.c.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/test_client.h>
#include <cwist/net/http/http.h>
#include <cwist/net/http/mux.h>
#include <cwist/sys/health/healthz.h>
#include <cwist/net/grpc/grpc.h>
#include <cwist/security/jwt/jwt.h>
#include <cjson/cJSON.h>
#ifdef CWIST_HTTP3
#include <cwist/net/http/http3.h>
#endif
#include <cwist/core/mem/alloc.h>
#include <cwist/sys/io/reactor.h>
#include <cwist/sys/app/shutdown.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Always evaluated, unlike assert(): several checks register things. */
#define REQUIRE(cond)                                                       \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            abort();                                                        \
        }                                                                   \
    } while (0)

typedef struct {
    const char *tag;
    int calls;
    int destroyed;
} test_ctx;

static void ctx_destroy(void *user_ctx) {
    ((test_ctx *)user_ctx)->destroyed++;
}

/* --- Mux routes with a context --------------------------------------------- */

static void mux_ctx_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    test_ctx *c = (test_ctx *)user_ctx;
    c->calls++;
    res->status_code = CWIST_HTTP_OK;
    const char *id = cwist_http_request_path_param(req, "id");
    cwist_sstring_assign(res->body, (char *)(id ? id : c->tag));
}

static void mux_plain_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, "plain");
}

static int g_mux_mw_calls;
static void mux_count_mw(cwist_http_request *req, cwist_http_response *res,
                         cwist_handler_func next) {
    g_mux_mw_calls++;
    next(req, res);
}

static void mux_expect(cwist_mux_router *router, cwist_http_method_t method, const char *path,
                       bool served, const char *body) {
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    REQUIRE(req && res);
    req->method = method;
    cwist_sstring_assign(req->path, (char *)path);
    REQUIRE(cwist_mux_serve(router, req, res) == served);
    if (body) {
        if (!res->body->data || strcmp(res->body->data, body) != 0) {
            fprintf(stderr, "FAIL: %s answered \"%s\", want \"%s\"\n", path,
                    res->body->data ? res->body->data : "", body);
            REQUIRE(0);
        }
    }
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
}

static void test_mux_handle_ex(void) {
    test_ctx stat = {"static", 0, 0}, param = {"param", 0, 0}, wild = {"wild", 0, 0};
    test_ctx grouped = {"grouped", 0, 0}, borrowed = {"borrowed", 0, 0};
    cwist_mux_router *router = cwist_mux_router_create();
    REQUIRE(router);

    /* One of each dispatch kind, next to a plain route. */
    REQUIRE(cwist_mux_handle_ex(router, CWIST_HTTP_GET, "/s", mux_ctx_handler, &stat, ctx_destroy));
    REQUIRE(cwist_mux_handle_ex(router, CWIST_HTTP_GET, "/u/:id", mux_ctx_handler, &param,
                                ctx_destroy));
    REQUIRE(cwist_mux_handle_ex(router, CWIST_HTTP_GET, "/w/*", mux_ctx_handler, &wild,
                                ctx_destroy));
    REQUIRE(cwist_mux_handle_ex(router, CWIST_HTTP_POST, "/b", mux_ctx_handler, &borrowed, NULL));
    cwist_mux_handle(router, CWIST_HTTP_GET, "/plain", mux_plain_handler);

    cwist_mux_group *group = cwist_mux_group_create(router, "/api/");
    REQUIRE(group);
    REQUIRE(cwist_mux_group_handle_ex(group, CWIST_HTTP_GET, "/g", mux_ctx_handler, &grouped,
                                      ctx_destroy));
    /* The router owns the context, not the group. */
    cwist_mux_group_destroy(group);
    REQUIRE(grouped.destroyed == 0);

    mux_expect(router, CWIST_HTTP_GET, "/s", true, "static");
    mux_expect(router, CWIST_HTTP_HEAD, "/s", true, "static"); /* HEAD falls back to GET */
    mux_expect(router, CWIST_HTTP_GET, "/u/42", true, "42");
    mux_expect(router, CWIST_HTTP_GET, "/w/a/b", true, "wild");
    mux_expect(router, CWIST_HTTP_POST, "/b", true, "borrowed");
    mux_expect(router, CWIST_HTTP_GET, "/api/g", true, "grouped");
    mux_expect(router, CWIST_HTTP_GET, "/plain", true, "plain");
    mux_expect(router, CWIST_HTTP_GET, "/none", false, NULL);
    REQUIRE(stat.calls == 2 && param.calls == 1 && wild.calls == 1 && borrowed.calls == 1 &&
            grouped.calls == 1);

    /* Per-route middleware runs before a context-carrying handler too, for
     * the bucket, the parametric and the wildcard dispatch. */
    cwist_mux_route *route = cwist_mux_find_route(router, CWIST_HTTP_GET, "/s");
    REQUIRE(route && route->handler == NULL);
    cwist_mux_route_use(route, mux_count_mw);
    route = cwist_mux_find_route(router, CWIST_HTTP_GET, "/u/7");
    REQUIRE(route);
    cwist_mux_route_use(route, mux_count_mw);
    for (cwist_mux_route *r = router->wildcard_routes; r; r = r->param_next)
        cwist_mux_route_use(r, mux_count_mw);
    mux_expect(router, CWIST_HTTP_GET, "/s", true, "static");
    mux_expect(router, CWIST_HTTP_GET, "/u/7", true, "7");
    mux_expect(router, CWIST_HTTP_GET, "/w/x", true, "wild");
    REQUIRE(g_mux_mw_calls == 3 && stat.calls == 3 && param.calls == 2 && wild.calls == 2);

    /* A failed registration releases the context at once. */
    test_ctx bad = {"bad", 0, 0};
    REQUIRE(!cwist_mux_handle_ex(NULL, CWIST_HTTP_GET, "/x", mux_ctx_handler, &bad, ctx_destroy));
    REQUIRE(bad.destroyed == 1);
    REQUIRE(!cwist_mux_handle_ex(router, CWIST_HTTP_GET, NULL, mux_ctx_handler, &bad, ctx_destroy));
    REQUIRE(bad.destroyed == 2);
    REQUIRE(!cwist_mux_handle_ex(router, CWIST_HTTP_GET, "/x", NULL, &bad, ctx_destroy));
    REQUIRE(bad.destroyed == 3);
    REQUIRE(!cwist_mux_group_handle_ex(NULL, CWIST_HTTP_GET, "/x", mux_ctx_handler, &bad,
                                       ctx_destroy));
    REQUIRE(bad.destroyed == 4);
    REQUIRE(!cwist_mux_handle_ex(NULL, CWIST_HTTP_GET, "/x", mux_ctx_handler, &bad, NULL));
    REQUIRE(bad.destroyed == 4);

    REQUIRE(stat.destroyed == 0 && param.destroyed == 0 && wild.destroyed == 0);
    cwist_mux_router_destroy(router);
    REQUIRE(stat.destroyed == 1 && param.destroyed == 1 && wild.destroyed == 1 &&
            grouped.destroyed == 1 && borrowed.destroyed == 0);
    printf("Passed mux routes with a context\n");
}

/* --- Health probes with a release hook -------------------------------------- */

static cwist_health_probe_t health_probe(void *ctx) {
    test_ctx *c = (test_ctx *)ctx;
    c->calls++;
    return (cwist_health_probe_t){.name = c->tag, .status = CWIST_HEALTH_OK, .message = NULL};
}

/* Unregisters itself while it runs: the hook must wait for the evaluation. */
static int g_self_destroyed_in_probe;
static cwist_health_probe_t health_probe_self_remove(void *ctx) {
    test_ctx *c = (test_ctx *)ctx;
    c->calls++;
    cwist_healthz_unregister("ext_self");
    g_self_destroyed_in_probe = c->destroyed;
    return (cwist_health_probe_t){.name = "ext_self", .status = CWIST_HEALTH_OK, .message = NULL};
}

static size_t health_count(void) {
    size_t count = 0;
    cwist_health_status_t overall = CWIST_HEALTH_FAIL;
    cwist_healthz_run(NULL, 0, &count, &overall);
    REQUIRE(overall == CWIST_HEALTH_OK);
    return count;
}

static void test_healthz_register_ex(void) {
    test_ctx a = {"ext_a", 0, 0}, b = {"ext_a", 0, 0}, c = {"ext_c", 0, 0};
    size_t base = health_count();

    /* The name is copied: the caller's buffer can go away. */
    char name[16];
    snprintf(name, sizeof(name), "ext_a");
    REQUIRE(cwist_healthz_register_ex(name, health_probe, &a, ctx_destroy));
    memset(name, 'x', sizeof(name) - 1);
    REQUIRE(health_count() == base + 1 && a.calls == 1 && a.destroyed == 0);

    /* Replacing the same name releases the old context, also for the plain call. */
    REQUIRE(cwist_healthz_register_ex("ext_a", health_probe, &b, ctx_destroy));
    REQUIRE(a.destroyed == 1 && b.destroyed == 0);
    REQUIRE(health_count() == base + 1 && b.calls == 1 && a.calls == 1);
    REQUIRE(cwist_healthz_register("ext_a", health_probe, &c));
    REQUIRE(b.destroyed == 1);
    REQUIRE(health_count() == base + 1 && c.calls == 1);
    cwist_healthz_unregister("ext_a");
    REQUIRE(c.destroyed == 0 && health_count() == base);

    /* Unregister runs the hook once; a second unregister finds nothing. */
    test_ctx d = {"ext_d", 0, 0};
    REQUIRE(cwist_healthz_register_ex("ext_d", health_probe, &d, ctx_destroy));
    cwist_healthz_unregister("ext_d");
    cwist_healthz_unregister("ext_d");
    REQUIRE(d.destroyed == 1 && health_count() == base);

    /* No hook: the caller keeps the context. */
    test_ctx e = {"ext_e", 0, 0};
    REQUIRE(cwist_healthz_register_ex("ext_e", health_probe, &e, NULL));
    cwist_healthz_unregister("ext_e");
    REQUIRE(e.destroyed == 0);

    /* A probe removed while an evaluation is calling it is released when
     * that evaluation is done with its probes, not under the probe. */
    test_ctx self = {"ext_self", 0, 0};
    g_self_destroyed_in_probe = -1;
    REQUIRE(cwist_healthz_register_ex("ext_self", health_probe_self_remove, &self, ctx_destroy));
    REQUIRE(health_count() == base + 1);
    REQUIRE(self.calls == 1 && g_self_destroyed_in_probe == 0 && self.destroyed == 1);
    REQUIRE(health_count() == base);

    /* Failed registrations release the context at once. */
    test_ctx bad = {"bad", 0, 0};
    REQUIRE(!cwist_healthz_register_ex(NULL, health_probe, &bad, ctx_destroy));
    REQUIRE(bad.destroyed == 1);
    REQUIRE(!cwist_healthz_register_ex("ext_bad", NULL, &bad, ctx_destroy));
    REQUIRE(bad.destroyed == 2);
    /* A full registry (16 probes) refuses the next one. */
    test_ctx fill[16];
    char fill_names[16][16];
    size_t filled = 0;
    for (; base + filled < 16; filled++) {
        fill[filled] = (test_ctx){"fill", 0, 0};
        snprintf(fill_names[filled], sizeof(fill_names[filled]), "ext_fill_%zu", filled);
        REQUIRE(cwist_healthz_register_ex(fill_names[filled], health_probe, &fill[filled],
                                          ctx_destroy));
    }
    REQUIRE(!cwist_healthz_register_ex("ext_overflow", health_probe, &bad, ctx_destroy));
    REQUIRE(bad.destroyed == 3);
    for (size_t i = 0; i < filled; i++) {
        cwist_healthz_unregister(fill_names[i]);
        REQUIRE(fill[i].destroyed == 1);
    }
    REQUIRE(health_count() == base);
    printf("Passed health probes with a release hook\n");
}

/* --- Streaming request that is never dispatched ------------------------------ */

static void test_stream_req_destroy(void) {
    static const char head[] = "POST /upload HTTP/1.1\r\nHost: x\r\nContent-Length: 2097152\r\n\r\n";
    /* Begun only. */
    cwist_stream_req_t *sr = cwist_stream_req_begin(head, sizeof(head) - 1);
    REQUIRE(sr);
    cwist_stream_req_destroy(sr);

    /* Begun and fed past the eagerly reserved size, so the buffer grew;
     * the body is still short. Run under ASan/LSan this proves the release. */
    sr = cwist_stream_req_begin(head, sizeof(head) - 1);
    REQUIRE(sr);
    char chunk[4096];
    memset(chunk, 'a', sizeof(chunk));
    for (int i = 0; i < 64; i++) REQUIRE(cwist_stream_req_feed(sr, chunk, sizeof(chunk)) == 0);
    REQUIRE(cwist_stream_req_end(sr) == -1);
    cwist_stream_req_destroy(sr);

    /* Complete but not dispatched. */
    static const char small[] = "POST /upload HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n\r\n";
    sr = cwist_stream_req_begin(small, sizeof(small) - 1);
    REQUIRE(sr && cwist_stream_req_feed(sr, "abc", 3) == 0 && cwist_stream_req_end(sr) == 0);
    cwist_stream_req_destroy(sr);

    cwist_stream_req_destroy(NULL);
    printf("Passed streaming request release\n");
}

/* --- Async WebSocket route with an owned context ----------------------------- */

static bool ok(cwist_error_t err) {
    bool r = cwist_error_is_ok(&err) && err.error.err_i16 == 0;
    cwist_error_dispose(&err);
    return r;
}

#ifdef CWIST_WS
static void ws_noop_open(cwist_websocket_async *ws, void *user_data) {
    (void)ws;
    (void)user_data;
}
static void ws_noop_message(cwist_websocket_async *ws, cwist_ws_frame *frame, void *user_data) {
    (void)ws;
    (void)user_data;
    cwist_websocket_frame_destroy(frame);
}
static void plain_get(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring_assign(res->body, "plain");
}

/* Registration and ownership; the callbacks run over real sockets in
 * test_websocket_app_modes.c. */
static void test_ws_async_ex_registration(void) {
    test_ctx a = {"a", 0, 0}, b = {"b", 0, 0}, c = {"c", 0, 0}, p = {"p", 0, 0};
    cwist_app *app = cwist_app_create();
    REQUIRE(app);

    REQUIRE(ok(cwist_app_ws_async_ex(app, "/ws", ws_noop_open, ws_noop_message, ws_noop_open, &a,
                                     ctx_destroy)));
    /* It is a WebSocket route: the policy setters accept it. */
    REQUIRE(cwist_app_ws_set_deflate(app, "/ws", false));
    /* The same context again keeps it; a different one releases the old. */
    REQUIRE(ok(cwist_app_ws_async_ex(app, "/ws", NULL, ws_noop_message, NULL, &a, ctx_destroy)));
    REQUIRE(a.destroyed == 0);
    REQUIRE(ok(cwist_app_ws_async_ex(app, "/ws", NULL, ws_noop_message, ws_noop_open, &b,
                                     ctx_destroy)));
    REQUIRE(a.destroyed == 1 && b.destroyed == 0);
    /* Replaced by a plain GET route: released, and no longer a WebSocket route. */
    cwist_app_get(app, "/ws", plain_get);
    REQUIRE(b.destroyed == 1);
    REQUIRE(!cwist_app_ws_set_deflate(app, "/ws", false));

    /* A :param path works, and the hooks are optional. */
    REQUIRE(ok(cwist_app_ws_async_ex(app, "/rooms/:id", NULL, ws_noop_message, NULL, &p,
                                     ctx_destroy)));
    REQUIRE(cwist_app_ws_set_deflate(app, "/rooms/:id", false));
    REQUIRE(ok(cwist_app_ws_async_ex(app, "/c", NULL, ws_noop_message, NULL, &c, ctx_destroy)));

    /* Failed registrations release the context at once. */
    test_ctx bad = {"bad", 0, 0};
    REQUIRE(!ok(cwist_app_ws_async_ex(NULL, "/x", NULL, ws_noop_message, NULL, &bad, ctx_destroy)));
    REQUIRE(!ok(cwist_app_ws_async_ex(app, NULL, NULL, ws_noop_message, NULL, &bad, ctx_destroy)));
    REQUIRE(!ok(cwist_app_ws_async_ex(app, "/x", ws_noop_open, NULL, ws_noop_open, &bad,
                                      ctx_destroy)));
    REQUIRE(bad.destroyed == 3);
    REQUIRE(!ok(cwist_app_ws_async_ex(app, NULL, NULL, ws_noop_message, NULL, &bad, NULL)));
    REQUIRE(bad.destroyed == 3);

    REQUIRE(c.destroyed == 0 && p.destroyed == 0);
    cwist_app_destroy(app);
    REQUIRE(c.destroyed == 1 && p.destroyed == 1 && a.destroyed == 1 && b.destroyed == 1);
    printf("Passed async WebSocket route with an owned context\n");
}
#endif

/* --- gRPC registrations with a release hook ---------------------------------- */

typedef struct {
    test_ctx base;
    cwist_app *app;      /* when set, the handler ends its own registration */
    void *replace_with;  /* ...by registering this context, or by unregistering */
    int destroyed_in_call;
} grpc_ctx;

static void grpc_release(void *user_ctx) {
    ((grpc_ctx *)user_ctx)->base.destroyed++;
}
static void grpc_release_other(void *user_ctx) {
    ((grpc_ctx *)user_ctx)->base.destroyed += 100;
}

static void grpc_unary(cwist_http_request *req, cwist_http_response *res,
                       const cwist_grpc_message *message, void *user_ctx);

static void grpc_end_own_registration(grpc_ctx *c, const char *method, bool streaming);

static void grpc_unary(cwist_http_request *req, cwist_http_response *res,
                       const cwist_grpc_message *message, void *user_ctx) {
    (void)req;
    grpc_ctx *c = (grpc_ctx *)user_ctx;
    c->base.calls++;
    if (c->app) grpc_end_own_registration(c, "Unary", false);
    cwist_grpc_set_response(res, CWIST_GRPC_OK, NULL, message->data, message->len);
}

static void grpc_stream(cwist_grpc_stream *stream, void *user_ctx) {
    grpc_ctx *c = (grpc_ctx *)user_ctx;
    c->base.calls++;
    if (c->app) grpc_end_own_registration(c, "Stream", true);
    stream->status = CWIST_GRPC_OK;
}

/* Runs inside a call, which pins the registration: the hook must wait. */
static void grpc_end_own_registration(grpc_ctx *c, const char *method, bool streaming) {
    cwist_app *app = c->app;
    c->app = NULL;
    if (!c->replace_with)
        REQUIRE(cwist_app_grpc_unregister(app, "ext.Svc", method, NULL) == 0);
    else if (streaming)
        REQUIRE(cwist_app_grpc_stream_ex(app, "ext.Svc", method, grpc_stream, c->replace_with,
                                         grpc_release) == 0);
    else
        REQUIRE(cwist_app_grpc_unary_ex(app, "ext.Svc", method, grpc_unary, c->replace_with,
                                        grpc_release) == 0);
    c->destroyed_in_call = c->base.destroyed;
}

static int grpc_call(cwist_test_client *client, const char *path) {
    uint8_t *frame = NULL;
    size_t frame_len = 0;
    REQUIRE(cwist_grpc_encode_message("x", 1, 0, &frame, &frame_len) == 0);
    cwist_test_client_request_options opts = {
        .body = (const char *)frame, .body_len = frame_len, .content_type = "application/grpc"};
    cwist_http_response *res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, path, &opts);
    REQUIRE(res);
    const char *value = cwist_http_header_get(res->headers, "grpc-status");
    REQUIRE(value);
    int status = atoi(value);
    cwist_http_response_destroy(res);
    cwist_free(frame);
    return status;
}

static void test_grpc_release(void) {
    cwist_app *app = cwist_app_create();
    REQUIRE(app);
    cwist_test_client *client = cwist_test_client_create(app);
    REQUIRE(client);
    grpc_ctx u1 = {0}, u2 = {0}, u3 = {0}, s1 = {0}, s2 = {0};

    /* Unregister runs the registered hook once, with nothing in flight. */
    REQUIRE(cwist_app_grpc_unary_ex(app, "ext.Svc", "Unary", grpc_unary, &u1, grpc_release) == 0);
    REQUIRE(cwist_app_grpc_stream_ex(app, "ext.Svc", "Stream", grpc_stream, &s1, grpc_release) ==
            0);
    REQUIRE(grpc_call(client, "/ext.Svc/Unary") == 0 && grpc_call(client, "/ext.Svc/Stream") == 0);
    REQUIRE(u1.base.calls == 1 && s1.base.calls == 1);
    REQUIRE(cwist_app_grpc_unregister(app, "ext.Svc", "Unary", NULL) == 0);
    REQUIRE(u1.base.destroyed == 1 && s1.base.destroyed == 0);
    REQUIRE(grpc_call(client, "/ext.Svc/Unary") == 12); /* UNIMPLEMENTED */
    /* A release passed to unregister runs instead of the registered one. */
    REQUIRE(cwist_app_grpc_unregister(app, "ext.Svc", "Stream", grpc_release_other) == 0);
    REQUIRE(s1.base.destroyed == 100);

    /* Re-registration: a different context releases the old one, the same
     * context is kept, and the plain functions replace an owned one too. */
    u1 = (grpc_ctx){0};
    REQUIRE(cwist_app_grpc_unary_ex(app, "ext.Svc", "Unary", grpc_unary, &u1, grpc_release) == 0);
    REQUIRE(cwist_app_grpc_unary_ex(app, "ext.Svc", "Unary", grpc_unary, &u1, grpc_release) == 0);
    REQUIRE(u1.base.destroyed == 0);
    REQUIRE(cwist_app_grpc_unary_ex(app, "ext.Svc", "Unary", grpc_unary, &u2, grpc_release) == 0);
    REQUIRE(u1.base.destroyed == 1 && u2.base.destroyed == 0);
    REQUIRE(grpc_call(client, "/ext.Svc/Unary") == 0 && u2.base.calls == 1 && u1.base.calls == 0);
    REQUIRE(cwist_app_grpc_unary(app, "ext.Svc", "Unary", grpc_unary, &u3) == 0);
    REQUIRE(u2.base.destroyed == 1);
    REQUIRE(grpc_call(client, "/ext.Svc/Unary") == 0 && u3.base.calls == 1);
    /* The kind may change with the replacement. */
    REQUIRE(cwist_app_grpc_stream_ex(app, "ext.Svc", "Unary", grpc_stream, &s2, grpc_release) ==
            0);
    REQUIRE(grpc_call(client, "/ext.Svc/Unary") == 0 && s2.base.calls == 1);
    REQUIRE(cwist_app_grpc_unregister(app, "ext.Svc", "Unary", NULL) == 0);
    REQUIRE(s2.base.destroyed == 1 && u3.base.destroyed == 0);

    /* A call that ends its own registration, by unregistering or by
     * registering a replacement, defers the hook until the call returns. */
    grpc_ctx self_u = {.app = app}, self_s = {.app = app};
    grpc_ctx next_u = {0}, next_s = {0};
    grpc_ctx repl_u = {.app = app, .replace_with = &next_u};
    grpc_ctx repl_s = {.app = app, .replace_with = &next_s};
    REQUIRE(cwist_app_grpc_unary_ex(app, "ext.Svc", "Unary", grpc_unary, &self_u, grpc_release) ==
            0);
    REQUIRE(cwist_app_grpc_stream_ex(app, "ext.Svc", "Stream", grpc_stream, &self_s,
                                     grpc_release) == 0);
    REQUIRE(grpc_call(client, "/ext.Svc/Unary") == 0 && grpc_call(client, "/ext.Svc/Stream") == 0);
    REQUIRE(self_u.destroyed_in_call == 0 && self_u.base.destroyed == 1);
    REQUIRE(self_s.destroyed_in_call == 0 && self_s.base.destroyed == 1);
    REQUIRE(cwist_app_grpc_unary_ex(app, "ext.Svc", "Unary", grpc_unary, &repl_u, grpc_release) ==
            0);
    REQUIRE(cwist_app_grpc_stream_ex(app, "ext.Svc", "Stream", grpc_stream, &repl_s,
                                     grpc_release) == 0);
    REQUIRE(grpc_call(client, "/ext.Svc/Unary") == 0 && grpc_call(client, "/ext.Svc/Stream") == 0);
    REQUIRE(repl_u.destroyed_in_call == 0 && repl_u.base.destroyed == 1);
    REQUIRE(repl_s.destroyed_in_call == 0 && repl_s.base.destroyed == 1);
    REQUIRE(grpc_call(client, "/ext.Svc/Unary") == 0 && next_u.base.calls == 1);

    /* Failed registrations release the context at once. */
    grpc_ctx bad = {0};
    REQUIRE(cwist_app_grpc_unary_ex(NULL, "ext.Svc", "Bad", grpc_unary, &bad, grpc_release) == -1);
    REQUIRE(cwist_app_grpc_unary_ex(app, "", "Bad", grpc_unary, &bad, grpc_release) == -1);
    REQUIRE(cwist_app_grpc_unary_ex(app, "ext.Svc", "Bad", NULL, &bad, grpc_release) == -1);
    REQUIRE(cwist_app_grpc_stream_ex(app, "ext.Svc", NULL, grpc_stream, &bad, grpc_release) == -1);
    REQUIRE(cwist_app_grpc_stream_ex(app, "ext.Svc", "Bad", NULL, &bad, grpc_release) == -1);
    REQUIRE(bad.base.destroyed == 5);
    /* A built-in method cannot be taken over. */
    REQUIRE(cwist_app_grpc_health(app) == 0);
    REQUIRE(cwist_app_grpc_unary_ex(app, "grpc.health.v1.Health", "Check", grpc_unary, &bad,
                                    grpc_release) == -1);
    REQUIRE(bad.base.destroyed == 6);
    REQUIRE(cwist_app_grpc_unary_ex(app, "ext.Svc", "Bad", NULL, &bad, NULL) == -1);
    REQUIRE(bad.base.destroyed == 6);

    /* App destroy releases what is still registered. */
    REQUIRE(next_u.base.destroyed == 0 && next_s.base.destroyed == 0);
    cwist_test_client_destroy(client);
    cwist_app_destroy(app);
    REQUIRE(next_u.base.destroyed == 1 && next_s.base.destroyed == 1);
    printf("Passed gRPC registrations with a release hook\n");
}

/* --- JWT payload as JSON ------------------------------------------------------ */

#ifdef CWIST_JWT
static void test_jwt_claims_json(void) {
    static const char secret[] = "binding-api-test-secret-of-32-bytes!";
    char *token = cwist_jwt_sign(
        "{\"sub\":\"alice\",\"admin\":true,\"level\":7,\"roles\":[\"a\",\"b\"],"
        "\"org\":{\"id\":42}}",
        secret, 3600);
    REQUIRE(token);
    cwist_jwt_claims *claims = cwist_jwt_verify(token, secret);
    REQUIRE(claims);

    const cJSON *json = cwist_jwt_claims_json(claims);
    REQUIRE(json && cJSON_IsObject(json));
    /* The same object every time, and the same strings cwist_jwt_claims_get() returns. */
    REQUIRE(cwist_jwt_claims_json(claims) == json);
    const cJSON *sub = cJSON_GetObjectItemCaseSensitive(json, "sub");
    REQUIRE(cJSON_IsString(sub) && sub->valuestring == cwist_jwt_claims_get(claims, "sub"));
    /* What cwist_jwt_claims_get() cannot return: non-string claims. */
    REQUIRE(cwist_jwt_claims_get(claims, "level") == NULL);
    REQUIRE(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "admin")));
    const cJSON *level = cJSON_GetObjectItemCaseSensitive(json, "level");
    REQUIRE(cJSON_IsNumber(level) && level->valueint == 7);
    const cJSON *roles = cJSON_GetObjectItemCaseSensitive(json, "roles");
    REQUIRE(cJSON_IsArray(roles) && cJSON_GetArraySize(roles) == 2);
    const cJSON *org = cJSON_GetObjectItemCaseSensitive(json, "org");
    REQUIRE(cJSON_IsObject(org) &&
            cJSON_GetObjectItemCaseSensitive(org, "id")->valueint == 42);
    /* The automatic expiry claim is part of the payload. */
    REQUIRE(cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(json, "exp")));

    REQUIRE(cwist_jwt_claims_json(NULL) == NULL);
    cwist_jwt_claims_destroy(claims);
    cwist_free(token);
    printf("Passed JWT payload as JSON\n");
}
#endif

/* --- HTTP/3 calls on a request from another transport ------------------------ */

#ifdef CWIST_HTTP3
static int g_push_rc;
static int g_conn_seen;
static void push_handler(cwist_http_request *req, cwist_http_response *res) {
    /* Inside a route handler req->private_data is the app's middleware
     * executor. cwist_http3_push_resource() used to treat it as an lsquic
     * stream; this request did not even arrive over HTTP/3. */
    g_push_rc = cwist_http3_push_resource(req, "/style.css", "text/css");
    if (cwist_http3_request_conn(req)) g_conn_seen++;
    cwist_sstring_assign(res->body, "done");
}
static void pass_mw(cwist_http_request *req, cwist_http_response *res, cwist_handler_func next) {
    next(req, res);
}

static void test_http3_push_on_other_transport(void) {
    cwist_app *app = cwist_app_create();
    REQUIRE(app);
    cwist_app_get(app, "/push", push_handler);
    cwist_test_client *client = cwist_test_client_create(app);
    REQUIRE(client);
    for (int with_mw = 0; with_mw <= 1; with_mw++) {
        if (with_mw) cwist_app_use(app, pass_mw);
        g_push_rc = 99;
        cwist_http_response *res = cwist_test_client_get(client, "/push");
        REQUIRE(res && res->status_code == CWIST_HTTP_OK);
        REQUIRE(g_push_rc == -1);
        cwist_http_response_destroy(res);
    }
    /* Likewise there is no QUIC connection to hand out. */
    REQUIRE(g_conn_seen == 0);
    /* A request no handler is running for, with and without private_data. */
    cwist_http_request *req = cwist_http_request_create();
    REQUIRE(req);
    REQUIRE(cwist_http3_push_resource(req, "/x", NULL) == -1);
    int not_a_stream = 0;
    req->private_data = &not_a_stream;
    REQUIRE(cwist_http3_push_resource(req, "/x", NULL) == -1);
    req->private_data = NULL;
    REQUIRE(cwist_http3_request_conn(req) == NULL);
    req->private_data = NULL;
    REQUIRE(cwist_http3_request_conn(req) == NULL && cwist_http3_request_conn(NULL) == NULL);
    REQUIRE(cwist_http3_push_resource(NULL, "/x", NULL) == -1);
    REQUIRE(cwist_http3_push_resource(req, NULL, NULL) == -1);
    cwist_http_request_destroy(req);
    cwist_test_client_destroy(client);
    cwist_app_destroy(app);
    printf("Passed HTTP/3 push refused for a request from another transport\n");
}

/* The app's HTTP/3 context exists from the enabling call, follows the
 * public field, and goes away when HTTP/3 is turned off again. */
static void test_app_http3_context(void) {
    cwist_app *app = cwist_app_create();
    REQUIRE(app);
    REQUIRE(cwist_app_http3_context(app) == NULL);
    REQUIRE(cwist_app_http3_context(NULL) == NULL);
    REQUIRE(ok(cwist_app_use_http3(app, true)));
    cwist_http3_context *ctx = cwist_app_http3_context(app);
    REQUIRE(ctx != NULL && ctx == app->h3_ctx);
    /* Usable with the http3.h setters before the app listens. */
    REQUIRE(ctx->datagram_enabled == 0);
    cwist_http3_set_datagram_enabled(ctx, 1);
    REQUIRE(cwist_app_http3_context(app)->datagram_enabled == 1);
    REQUIRE(ok(cwist_app_use_http3(app, false)));
    REQUIRE(cwist_app_http3_context(app) == NULL);
    cwist_app_destroy(app);
    printf("Passed the app HTTP/3 context accessor\n");
}
#endif

/* --- cwist_reactor_ignore_global_shutdown ------------------------------------- */

static atomic_int g_reactor_returned;
static void *reactor_run_thread(void *arg) {
    cwist_reactor_run((cwist_reactor_t *)arg);
    atomic_fetch_add(&g_reactor_returned, 1);
    return NULL;
}

static bool wait_returned(int want, int max_ms) {
    for (int i = 0; i < max_ms / 10 && atomic_load(&g_reactor_returned) != want; i++)
        usleep(10000);
    return atomic_load(&g_reactor_returned) == want;
}

static void test_reactor_ignore_global_shutdown(void) {
    cwist_reactor_ignore_global_shutdown(NULL);
    cwist_reactor_t *plain = cwist_reactor_create();
    cwist_reactor_t *kept = cwist_reactor_create();
    REQUIRE(plain && kept);
    cwist_reactor_ignore_global_shutdown(kept);

    int was_running = atomic_load(&g_cwist_running);
    atomic_store(&g_cwist_running, 1);
    atomic_store(&g_reactor_returned, 0);
    pthread_t plain_thread, kept_thread;
    REQUIRE(pthread_create(&plain_thread, NULL, reactor_run_thread, plain) == 0);
    REQUIRE(pthread_create(&kept_thread, NULL, reactor_run_thread, kept) == 0);
    usleep(50000);
    REQUIRE(atomic_load(&g_reactor_returned) == 0);

    /* The process-wide shutdown flag ends the default reactor only. */
    atomic_store(&g_cwist_running, 0);
    REQUIRE(wait_returned(1, 3000));
    REQUIRE(pthread_join(plain_thread, NULL) == 0);
    usleep(400000);
    REQUIRE(atomic_load(&g_reactor_returned) == 1);

    /* The other one runs until it is stopped. */
    cwist_reactor_stop(kept);
    REQUIRE(wait_returned(2, 3000));
    REQUIRE(pthread_join(kept_thread, NULL) == 0);
    atomic_store(&g_cwist_running, was_running);

    cwist_reactor_destroy(plain);
    cwist_reactor_destroy(kept);
    printf("Passed reactor that ignores the global shutdown flag\n");
}

/* --- cwist_http_request_app / cwist_http_request_db --------------------------- */

static cwist_app *g_seen_app;
static cwist_db *g_seen_db;
static void owner_handler(cwist_http_request *req, cwist_http_response *res) {
    g_seen_app = cwist_http_request_app(req);
    g_seen_db = cwist_http_request_db(req);
    cwist_sstring_assign(res->body, "ok");
}

static void test_request_app_and_db(void) {
    REQUIRE(cwist_http_request_app(NULL) == NULL && cwist_http_request_db(NULL) == NULL);
    /* A request no app dispatched has neither. */
    cwist_http_request *bare = cwist_http_request_create();
    REQUIRE(bare);
    REQUIRE(cwist_http_request_app(bare) == NULL && cwist_http_request_db(bare) == NULL);
    cwist_http_request_destroy(bare);

    cwist_app *app = cwist_app_create();
    REQUIRE(app);
    cwist_app_get(app, "/owner", owner_handler);
    cwist_test_client *client = cwist_test_client_create(app);
    REQUIRE(client);

    /* Without a database the app is there and the handle is NULL. */
    g_seen_app = NULL;
    g_seen_db = (cwist_db *)&g_seen_app;
    cwist_http_response *res = cwist_test_client_get(client, "/owner");
    REQUIRE(res && res->status_code == CWIST_HTTP_OK);
    cwist_http_response_destroy(res);
    REQUIRE(g_seen_app == app && g_seen_db == NULL);

    /* With one, the request carries the app's shared handle. */
    REQUIRE(ok(cwist_app_use_db(app, ":memory:")));
    REQUIRE(cwist_app_get_db(app) != NULL);
    g_seen_app = NULL;
    res = cwist_test_client_get(client, "/owner");
    REQUIRE(res && res->status_code == CWIST_HTTP_OK);
    cwist_http_response_destroy(res);
    REQUIRE(g_seen_app == app && g_seen_db == cwist_app_get_db(app));

    cwist_test_client_destroy(client);
    cwist_app_destroy(app);
    printf("Passed request app and database accessors\n");
}

int main(void) {
    printf("Testing the binding C API, second set...\n");
    test_mux_handle_ex();
    test_healthz_register_ex();
    test_stream_req_destroy();
#ifdef CWIST_WS
    test_ws_async_ex_registration();
#endif
    test_grpc_release();
    test_request_app_and_db();
    test_reactor_ignore_global_shutdown();
#ifdef CWIST_JWT
    test_jwt_claims_json();
#endif
#ifdef CWIST_HTTP3
    test_http3_push_on_other_transport();
    test_app_http3_context();
#endif
    printf("All binding API (second set) tests passed!\n");
    return 0;
}
