/**
 * @file test_binding_api.c
 * @brief The C API added for language bindings: request/response field
 * accessors and the context-carrying registrations (cwist_app_route_ex(),
 * cwist_app_ws_ex(), cwist_app_ws_opt_ex(), cwist_app_set_error_handler_ex(),
 * cwist_app_register_error_handler_ex()).
 *
 * HTTP requests go through the in-process test client. The WebSocket
 * handlers themselves are exercised over real sockets in
 * test_websocket_app_modes.c; this file covers their registration and
 * context ownership.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/test_client.h>
#include <cwist/net/http/http.h>
#include <cwist/core/mem/alloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Always evaluated, unlike assert(): several checks register routes. */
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

static bool ok(cwist_error_t err) {
    bool r = cwist_error_is_ok(&err) && err.error.err_i16 == 0;
    cwist_error_dispose(&err);
    return r;
}

static void expect_body(cwist_http_response *res, int status, const char *body) {
    REQUIRE(res != NULL);
    size_t len = 0;
    const char *got = (const char *)cwist_http_response_body(res, &len);
    if ((int)cwist_http_response_status(res) != status || !got || len != strlen(body) ||
        memcmp(got, body, len) != 0) {
        fprintf(stderr, "FAIL: %d \"%.*s\", want %d \"%s\"\n", (int)cwist_http_response_status(res),
                (int)len, got ? got : "", status, body);
        REQUIRE(0);
    }
    cwist_http_response_destroy(res);
}

/* --- Accessors ------------------------------------------------------------ */

typedef struct {
    int seen;
    int stop_after;
    char names[256];
} header_walk;

static int visit_header(void *ctx, const char *name, size_t name_len, const char *value,
                        size_t value_len) {
    header_walk *w = (header_walk *)ctx;
    REQUIRE(strlen(name) == name_len && strlen(value) == value_len);
    strncat(w->names, name, sizeof(w->names) - strlen(w->names) - 2);
    strcat(w->names, ",");
    w->seen++;
    return w->stop_after && w->seen >= w->stop_after;
}

static void test_request_accessors(void) {
    static const char raw[] = "POST /items/9?a=1&b=two%20words HTTP/1.1\r\n"
                              "Host: example\r\n"
                              "X-Token: abc\r\n"
                              "Content-Length: 5\r\n"
                              "\r\n"
                              "he\0lo";
    cwist_http_request *req = cwist_http_parse_request_len(raw, sizeof(raw) - 1);
    REQUIRE(req);

    REQUIRE(cwist_http_request_method(req) == CWIST_HTTP_POST);
    size_t len = 99;
    REQUIRE(strcmp(cwist_http_request_path(req, &len), "/items/9") == 0 && len == 8);
    const char *q = cwist_http_request_query(req, &len);
    REQUIRE(q && strncmp(q, "a=1&b=two%20words", len) == 0 && len == 17);
    REQUIRE(strcmp(cwist_http_request_version(req, NULL), "HTTP/1.1") == 0);
    const char *body = cwist_http_request_body(req, &len);
    REQUIRE(body && len == 5 && memcmp(body, "he\0lo", 5) == 0);

    REQUIRE(strcmp(cwist_http_request_header(req, "x-token"), "abc") == 0);
    REQUIRE(cwist_http_request_header(req, "X-Missing") == NULL);
    REQUIRE(cwist_http_request_header(req, NULL) == NULL);

    header_walk all = {0, 0, ""};
    REQUIRE(cwist_http_request_foreach_header(req, visit_header, &all) == 3);
    REQUIRE(strstr(all.names, "Host,") && strstr(all.names, "X-Token,") &&
            strstr(all.names, "Content-Length,"));
    header_walk first = {0, 1, ""};
    REQUIRE(cwist_http_request_foreach_header(req, visit_header, &first) == 1);
    REQUIRE(cwist_http_request_foreach_header(req, NULL, NULL) == 0);

    REQUIRE(strcmp(cwist_http_request_query_param(req, "a"), "1") == 0);
    REQUIRE(strcmp(cwist_http_request_query_param(req, "b"), "two words") == 0);
    REQUIRE(cwist_http_request_query_param(req, "c") == NULL);
    /* Path parameters exist only once a :param route matched. */
    REQUIRE(cwist_http_request_path_param(req, "id") == NULL);
    cwist_http_request_destroy(req);

    /* No query string, no body. */
    static const char bare[] = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
    req = cwist_http_parse_request_len(bare, sizeof(bare) - 1);
    REQUIRE(req);
    len = 7;
    REQUIRE(cwist_http_request_query(req, &len) == NULL && len == 0);
    body = cwist_http_request_body(req, &len);
    REQUIRE(body && len == 0);
    cwist_http_request_destroy(req);

    /* NULL request. */
    len = 7;
    REQUIRE(cwist_http_request_method(NULL) == CWIST_HTTP_UNKNOWN);
    REQUIRE(cwist_http_request_path(NULL, &len) == NULL && len == 0);
    REQUIRE(cwist_http_request_query(NULL, NULL) == NULL);
    REQUIRE(cwist_http_request_version(NULL, NULL) == NULL);
    REQUIRE(cwist_http_request_body(NULL, NULL) == NULL);
    REQUIRE(cwist_http_request_header(NULL, "Host") == NULL);
    REQUIRE(cwist_http_request_foreach_header(NULL, visit_header, &all) == 0);
    REQUIRE(cwist_http_request_query_param(NULL, "a") == NULL);
    REQUIRE(cwist_http_request_path_param(NULL, "a") == NULL);
    printf("Passed request accessors\n");
}

static int g_cleanup_calls = 0;
static void count_cleanup(const void *ptr, size_t len, void *ctx) {
    (void)ptr;
    (void)len;
    (void)ctx;
    g_cleanup_calls++;
}

static void test_response_accessors(void) {
    cwist_http_response *res = cwist_http_response_create();
    REQUIRE(res);
    cwist_http_response_set_status(res, CWIST_HTTP_CREATED);
    REQUIRE(cwist_http_response_status(res) == CWIST_HTTP_CREATED);

    size_t len = 99;
    REQUIRE(cwist_http_response_set_body(res, "a\0b", 3) == 0);
    const char *b = (const char *)cwist_http_response_body(res, &len);
    REQUIRE(len == 3 && memcmp(b, "a\0b", 3) == 0);

    /* A zero-copy body is what the body accessor reports... */
    static const char zc[] = "zero-copy";
    cwist_http_response_set_body_ptr_managed(res, zc, sizeof(zc) - 1, count_cleanup, NULL);
    b = (const char *)cwist_http_response_body(res, &len);
    REQUIRE(b == zc && len == sizeof(zc) - 1);
    /* ...and set_body replaces it, running its cleanup hook once. It may copy
     * from the body being replaced. */
    REQUIRE(cwist_http_response_set_body(res, b, 4) == 0);
    REQUIRE(g_cleanup_calls == 1);
    REQUIRE(!res->is_ptr_body);
    b = (const char *)cwist_http_response_body(res, &len);
    REQUIRE(len == 4 && memcmp(b, "zero", 4) == 0);

    REQUIRE(cwist_http_response_set_body(res, NULL, 0) == 0);
    b = (const char *)cwist_http_response_body(res, &len);
    REQUIRE(b && len == 0);
    REQUIRE(cwist_http_response_set_body(res, NULL, 3) == -1);
    REQUIRE(cwist_http_response_set_body(NULL, "x", 1) == -1);

    REQUIRE(ok(cwist_http_response_header_add(res, "X-Out", "1")));
    REQUIRE(strcmp(cwist_http_response_header(res, "x-out"), "1") == 0);
    REQUIRE(cwist_http_response_header(res, "X-None") == NULL);
    cwist_http_response_destroy(res);

    len = 7;
    REQUIRE(cwist_http_response_status(NULL) == 0);
    cwist_http_response_set_status(NULL, CWIST_HTTP_OK);
    REQUIRE(cwist_http_response_body(NULL, &len) == NULL && len == 0);
    REQUIRE(cwist_http_response_header(NULL, "X") == NULL);
    printf("Passed response accessors\n");
}

/* --- cwist_app_route_ex() ------------------------------------------------- */

/* Uses only accessors: replies "<tag>:<id>:<method>". */
static void tag_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    test_ctx *ctx = (test_ctx *)user_ctx;
    ctx->calls++;
    char out[128];
    const char *id = cwist_http_request_path_param(req, "id");
    snprintf(out, sizeof(out), "%s:%s:%d", ctx->tag, id ? id : "-",
             (int)cwist_http_request_method(req));
    cwist_http_response_set_status(res, CWIST_HTTP_OK);
    REQUIRE(cwist_http_response_set_body(res, out, strlen(out)) == 0);
}

static void test_route_ex(void) {
    test_ctx get = {"get", 0, 0}, post = {"post", 0, 0}, named = {"named", 0, 0};
    test_ctx fail = {"fail", 0, 0};
    cwist_app *app = cwist_app_create();
    REQUIRE(app);
    REQUIRE(ok(cwist_app_route_ex(app, CWIST_HTTP_GET, "/r", NULL, 0, tag_handler, &get,
                                  ctx_destroy)));
    REQUIRE(ok(cwist_app_route_ex(app, CWIST_HTTP_POST, "/r", NULL, CWIST_ENDPOINT_FIXED,
                                  tag_handler, &post, ctx_destroy)));
    REQUIRE(ok(cwist_app_route_ex(app, CWIST_HTTP_GET, "/users/:id", "user", 0, tag_handler,
                                  &named, ctx_destroy)));

    cwist_test_client *client = cwist_test_client_create(app);
    REQUIRE(client);
    char want[64];
    snprintf(want, sizeof(want), "get:-:%d", (int)CWIST_HTTP_GET);
    expect_body(cwist_test_client_get(client, "/r"), 200, want);
    snprintf(want, sizeof(want), "post:-:%d", (int)CWIST_HTTP_POST);
    expect_body(cwist_test_client_post(client, "/r", "x"), 200, want);
    snprintf(want, sizeof(want), "named:42:%d", (int)CWIST_HTTP_GET);
    expect_body(cwist_test_client_get(client, "/users/42"), 200, want);
    cwist_test_client_destroy(client);

    /* The name reaches cwist_url_for(). */
    cwist_query_map *params = cwist_query_map_create();
    cwist_query_map_set(params, "id", "7");
    char *url = cwist_url_for(app, "user", params);
    REQUIRE(url && strcmp(url, "/users/7") == 0);
    cwist_free(url);
    cwist_query_map_destroy(params);

    /* Failures release the context right away. */
    REQUIRE(!ok(cwist_app_route_ex(app, CWIST_HTTP_UNKNOWN, "/x", NULL, 0, tag_handler, &fail,
                                   ctx_destroy)));
    REQUIRE(!ok(cwist_app_route_ex(app, (cwist_http_method_t)-1, "/x", NULL, 0, tag_handler,
                                   &fail, ctx_destroy)));
    REQUIRE(!ok(cwist_app_route_ex(app, CWIST_HTTP_GET, NULL, NULL, 0, tag_handler, &fail,
                                   ctx_destroy)));
    REQUIRE(!ok(cwist_app_route_ex(app, CWIST_HTTP_GET, "/x", NULL, 0, NULL, &fail,
                                   ctx_destroy)));
    REQUIRE(!ok(cwist_app_route_ex(NULL, CWIST_HTTP_GET, "/x", NULL, 0, tag_handler, &fail,
                                   ctx_destroy)));
    REQUIRE(fail.destroyed == 5);

    /* Re-registering the path releases the replaced context. */
    test_ctx again = {"again", 0, 0};
    REQUIRE(ok(cwist_app_route_ex(app, CWIST_HTTP_GET, "/r", NULL, 0, tag_handler, &again,
                                  ctx_destroy)));
    REQUIRE(get.destroyed == 1);

    REQUIRE(post.destroyed == 0 && named.destroyed == 0 && again.destroyed == 0);
    cwist_app_destroy(app);
    REQUIRE(post.destroyed == 1 && named.destroyed == 1 && again.destroyed == 1);
    REQUIRE(get.calls == 1 && post.calls == 1 && named.calls == 1);
    printf("Passed cwist_app_route_ex\n");
}

/* --- WebSocket registrations ---------------------------------------------- */

static void ws_ctx_handler(void *user_ctx, cwist_websocket *ws) {
    (void)user_ctx;
    (void)ws;
}

static void test_ws_ex_registration(void) {
    test_ctx a = {"a", 0, 0}, b = {"b", 0, 0}, fail = {"fail", 0, 0};
    cwist_app *app = cwist_app_create();
    REQUIRE(app);
#ifdef CWIST_WS
    REQUIRE(ok(cwist_app_ws_ex(app, "/ws", ws_ctx_handler, &a, ctx_destroy)));
    REQUIRE(ok(cwist_app_ws_opt_ex(app, "/ws2", ws_ctx_handler, 0, &b, ctx_destroy)));
    /* Both are WebSocket routes: the per-route policy setters accept them. */
    REQUIRE(cwist_app_ws_set_deflate(app, "/ws", false));
    REQUIRE(cwist_app_ws_set_deflate(app, "/ws2", true));

    /* Replacing the route with a plain one releases the context. */
    cwist_app_get_ex(app, "/ws2", tag_handler, NULL, NULL);
    REQUIRE(b.destroyed == 1);
#else
    a.destroyed = b.destroyed = 1;
#endif
    REQUIRE(!ok(cwist_app_ws_ex(app, "/x", NULL, &fail, ctx_destroy)));
    REQUIRE(!ok(cwist_app_ws_ex(app, NULL, ws_ctx_handler, &fail, ctx_destroy)));
    REQUIRE(!ok(cwist_app_ws_opt_ex(NULL, "/x", ws_ctx_handler, 0, &fail, ctx_destroy)));
    REQUIRE(fail.destroyed == 3);
    cwist_app_destroy(app);
    REQUIRE(a.destroyed == 1 && b.destroyed == 1);
    printf("Passed cwist_app_ws_ex / cwist_app_ws_opt_ex registration\n");
}

/* --- Error handlers -------------------------------------------------------- */

static void err_ex_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res,
                           cwist_http_status_t status) {
    test_ctx *ctx = (test_ctx *)user_ctx;
    (void)req;
    ctx->calls++;
    char out[64];
    snprintf(out, sizeof(out), "%s:%d", ctx->tag, (int)status);
    cwist_http_response_set_status(res, status);
    cwist_http_response_set_body(res, out, strlen(out));
}

static void legacy_err_handler(cwist_http_request *req, cwist_http_response *res,
                               cwist_http_status_t status) {
    (void)req;
    char out[64];
    snprintf(out, sizeof(out), "legacy:%d", (int)status);
    cwist_http_response_set_status(res, status);
    cwist_http_response_set_body(res, out, strlen(out));
}

static void plain_ok(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)user_ctx;
    (void)req;
    cwist_http_response_set_status(res, CWIST_HTTP_OK);
    cwist_http_response_set_body(res, "ok", 2);
}

static void test_error_handlers_ex(void) {
    test_ctx global = {"global", 0, 0}, nf = {"nf", 0, 0}, global2 = {"global2", 0, 0};
    test_ctx fail = {"fail", 0, 0};
    cwist_app *app = cwist_app_create();
    REQUIRE(app);
    REQUIRE(ok(cwist_app_get_ex(app, "/only-get", plain_ok, NULL, NULL)));
    REQUIRE(ok(cwist_app_set_error_handler_ex(app, err_ex_handler, &global, ctx_destroy)));
    cwist_test_client *client = cwist_test_client_create(app);

    /* The global handler sees 404 and 405. */
    expect_body(cwist_test_client_get(client, "/nope"), 404, "global:404");
    expect_body(cwist_test_client_post(client, "/only-get", "x"), 405, "global:405");

    /* A per-status handler takes precedence over the global one. */
    REQUIRE(ok(cwist_app_register_error_handler_ex(app, CWIST_HTTP_NOT_FOUND, err_ex_handler, &nf,
                                                   ctx_destroy)));
    expect_body(cwist_test_client_get(client, "/nope"), 404, "nf:404");
    expect_body(cwist_test_client_post(client, "/only-get", "x"), 405, "global:405");

    /* A plain per-status handler replaces the context-carrying one for that
     * status, releasing its context; the reverse also holds. */
    cwist_app_register_error_handler(app, CWIST_HTTP_NOT_FOUND, legacy_err_handler);
    REQUIRE(nf.destroyed == 1);
    expect_body(cwist_test_client_get(client, "/nope"), 404, "legacy:404");
    test_ctx nf2 = {"nf2", 0, 0};
    REQUIRE(ok(cwist_app_register_error_handler_ex(app, CWIST_HTTP_NOT_FOUND, err_ex_handler,
                                                   &nf2, ctx_destroy)));
    expect_body(cwist_test_client_get(client, "/nope"), 404, "nf2:404");

    /* Replacing the global handler releases the old context. */
    REQUIRE(ok(cwist_app_set_error_handler_ex(app, err_ex_handler, &global2, ctx_destroy)));
    REQUIRE(global.destroyed == 1);
    expect_body(cwist_test_client_post(client, "/only-get", "x"), 405, "global2:405");
    /* Registering the same context again keeps it alive. */
    REQUIRE(ok(cwist_app_set_error_handler_ex(app, err_ex_handler, &global2, ctx_destroy)));
    REQUIRE(global2.destroyed == 0);

    /* The plain setter takes over the global slot and releases the context. */
    cwist_app_set_error_handler(app, legacy_err_handler);
    REQUIRE(global2.destroyed == 1);
    expect_body(cwist_test_client_post(client, "/only-get", "x"), 405, "legacy:405");

    /* NULL removes the context-carrying global handler; built-in reply. */
    cwist_app_set_error_handler(app, NULL);
    test_ctx g3 = {"g3", 0, 0};
    REQUIRE(ok(cwist_app_set_error_handler_ex(app, err_ex_handler, &g3, ctx_destroy)));
    REQUIRE(ok(cwist_app_set_error_handler_ex(app, NULL, NULL, NULL)));
    REQUIRE(g3.destroyed == 1);
    expect_body(cwist_test_client_post(client, "/only-get", "x"), 405, "405 Method Not Allowed");
    cwist_test_client_destroy(client);

    /* Failures release the context right away. */
    REQUIRE(!ok(cwist_app_set_error_handler_ex(NULL, err_ex_handler, &fail, ctx_destroy)));
    REQUIRE(!ok(cwist_app_register_error_handler_ex(app, CWIST_HTTP_NOT_FOUND, NULL, &fail,
                                                    ctx_destroy)));
    REQUIRE(!ok(cwist_app_register_error_handler_ex(NULL, CWIST_HTTP_NOT_FOUND, err_ex_handler,
                                                    &fail, ctx_destroy)));
    REQUIRE(fail.destroyed == 3);

    REQUIRE(nf2.destroyed == 0);
    cwist_app_destroy(app);
    REQUIRE(nf2.destroyed == 1);
    REQUIRE(global.calls == 3 && nf.calls == 1 && nf2.calls == 1 && global2.calls == 1);
    printf("Passed context-carrying error handlers\n");
}

static void test_error_handlers_multiport(void) {
    test_ctx shared = {"shared", 0, 0};
    cwist_app *root = cwist_app_create();
    root->port = 18090;
    REQUIRE(ok(cwist_app_set_error_handler_ex(root, err_ex_handler, &shared, ctx_destroy)));
    cwist_app *sub = cwist_multiport_get_app(&root, 18091);
    REQUIRE(sub && sub != root);
    cwist_test_client *client = cwist_test_client_create(sub);
    expect_body(cwist_test_client_get(client, "/nope"), 404, "shared:404");
    cwist_test_client_destroy(client);
    /* The sub-app shares the context without owning it. */
    cwist_app_set_error_handler(sub, NULL);
    REQUIRE(shared.destroyed == 0);
    cwist_app_destroy(root);
    REQUIRE(shared.destroyed == 1);
    printf("Passed multiport sub-apps share the error handler context\n");
}

int main(void) {
    printf("Testing the binding C API...\n");
    test_request_accessors();
    test_response_accessors();
    test_route_ex();
    test_ws_ex_registration();
    test_error_handlers_ex();
    test_error_handlers_multiport();
    printf("All binding API tests passed!\n");
    return 0;
}
