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
#include <cwist/core/mem/alloc.h>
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

int main(void) {
    printf("Testing the binding C API, second set...\n");
    test_mux_handle_ex();
    printf("All binding API (second set) tests passed!\n");
    return 0;
}
