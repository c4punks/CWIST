#include <cwist/net/http/mux.h>
#include <cwist/net/http/http.h>
#include <cwist/net/http/query.h>
#include <cwist/core/sstring/sstring.h>
#include <stdio.h>
#include <assert.h>
#include <string.h>

#ifdef CWIST_TEST_WRAP
static int fail_header;
cwist_error_t __real_cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                           const char *value);
cwist_error_t __wrap_cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                           const char *value) {
    if (fail_header && strcmp(key, "Allow") == 0)
        return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_http_header_add(head, key, value);
}
#endif

void test_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, "Handled!");
}

static const char *g_hit;
static void h_static(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    (void)res;
    g_hit = "static";
}
static void h_all(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    (void)res;
    g_hit = "all";
}
static void h_first(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    (void)res;
    g_hit = "first";
}
static void h_second(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    (void)res;
    g_hit = "second";
}
static void h_users(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    (void)res;
    g_hit = "users";
}

/* Serve @p path on @p router and return the handler that ran, or NULL. */
static const char *serve(cwist_mux_router *router, cwist_http_method_t method, const char *path,
                         int *status) {
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->method = method;
    cwist_sstring_assign(req->path, path);
    g_hit = NULL;
    bool handled = cwist_mux_serve(router, req, res);
    if (status) *status = handled ? (int)res->status_code : 0;
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
    return g_hit;
}

/* #959: wildcards are tried longest prefix first; parametric routes in
 * registration order. #960: one trailing slash is ignored by every kind. */
static void test_route_order_and_trailing_slash(void) {
    cwist_mux_router *router = cwist_mux_router_create();
    cwist_mux_handle(router, CWIST_HTTP_GET, "/static/*", h_static);
    cwist_mux_handle(router, CWIST_HTTP_GET, "/*", h_all);
    cwist_mux_handle(router, CWIST_HTTP_GET, "/a/:x", h_first);
    cwist_mux_handle(router, CWIST_HTTP_GET, "/:y/b", h_second);
    cwist_mux_handle(router, CWIST_HTTP_GET, "/users", h_users);
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/static/app.js", NULL), "static") == 0);
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/index.html", NULL), "all") == 0);
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/a/b", NULL), "first") == 0);
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/users", NULL), "users") == 0);
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/users/", NULL), "users") == 0);
    cwist_mux_router_destroy(router);

    /* Registering the catch-all first gives the same result. */
    router = cwist_mux_router_create();
    cwist_mux_handle(router, CWIST_HTTP_GET, "/*", h_all);
    cwist_mux_handle(router, CWIST_HTTP_GET, "/static/*", h_static);
    cwist_mux_handle(router, CWIST_HTTP_GET, "/users", h_users);
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/static/app.js", NULL), "static") == 0);
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/x", NULL), "all") == 0);
    cwist_mux_router_destroy(router);

    router = cwist_mux_router_create();
    cwist_mux_handle(router, CWIST_HTTP_GET, "/users", h_users);
    int status = 0;
    assert(serve(router, CWIST_HTTP_POST, "/users/", &status) == NULL);
    assert(status == CWIST_HTTP_METHOD_NOT_ALLOWED);
    assert(serve(router, CWIST_HTTP_GET, "/users/x", &status) == NULL && status == 0);
    assert(cwist_mux_find_route(router, CWIST_HTTP_GET, "/users/") != NULL);
    cwist_mux_router_destroy(router);
    printf("4. Route order and trailing slash... PASSED\n");
}

/* #983: a group joins prefix and path with exactly one '/'. */
static void test_literal_colon_route(void) {
    cwist_mux_router *router = cwist_mux_router_create();
    cwist_mux_handle(router, CWIST_HTTP_GET, "/time:zone", h_users);
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/time:zone", NULL), "users") == 0);
    assert(cwist_mux_find_route(router, CWIST_HTTP_GET, "/time:zone") != NULL);
    cwist_mux_router_destroy(router);
}

static void test_group_join(void) {
    static const char *const prefixes[] = {"/api", "/api/", "api", "/api//"};
    static const char *const paths[] = {"/users", "users", "//users"};
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        for (size_t j = 0; j < sizeof(paths) / sizeof(paths[0]); j++) {
            cwist_mux_router *router = cwist_mux_router_create();
            cwist_mux_group *g = cwist_mux_group_create(router, prefixes[i]);
            cwist_mux_group_handle(g, CWIST_HTTP_GET, paths[j], h_users);
            const char *hit = serve(router, CWIST_HTTP_GET, "/api/users", NULL);
            if (!hit) fprintf(stderr, "group '%s' + '%s' missed\n", prefixes[i], paths[j]);
            assert(hit && strcmp(hit, "users") == 0);
            cwist_mux_group_destroy(g);
            cwist_mux_router_destroy(router);
        }
    }
    cwist_mux_router *router = cwist_mux_router_create();
    cwist_mux_group *g = cwist_mux_group_create(router, "/api/");
    cwist_mux_group_handle(g, CWIST_HTTP_GET, "/", h_users);
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/api", NULL), "users") == 0);
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/api/", NULL), "users") == 0);
    cwist_mux_group_destroy(g);
    cwist_mux_router_destroy(router);
    printf("5. Group prefix join... PASSED\n");
}

static void mw_auth(cwist_http_request *req, cwist_http_response *res, cwist_handler_func next) {
    (void)req;
    (void)next;
    g_hit = "auth";
    res->status_code = CWIST_HTTP_UNAUTHORIZED;
}

static void h_param(cwist_http_request *req, cwist_http_response *res) {
    (void)res;
    const char *id = req->path_params ? cwist_query_map_get(req->path_params, "id") : NULL;
    g_hit = id && strcmp(id, "AB") == 0 ? "param" : "param-mismatch";
}

/* #1553: respelled targets reach the exact route and its middleware, not
 * the catch-all; climbing above the root is a 400. */
static void test_path_normalization(void) {
    cwist_mux_router *router = cwist_mux_router_create();
    cwist_mux_handle(router, CWIST_HTTP_GET, "/admin/config", h_users);
    cwist_mux_route *admin = cwist_mux_find_route(router, CWIST_HTTP_GET, "/admin/config");
    assert(admin != NULL);
    cwist_mux_route_use(admin, mw_auth);
    cwist_mux_handle(router, CWIST_HTTP_GET, "/u/:id", h_param);
    cwist_mux_handle(router, CWIST_HTTP_GET, "/*", h_all);

    static const char *const spellings[] = {
        "/admin/config",      "//admin/config",   "/admin//config", "/./admin/config",
        "/x/../admin/config", "/%61dmin/config",  "/admin/%63onfig", "/admin/config/.",
        "/admin/config/",     "/%2E/admin/config", "/x/%2e%2E/admin/config",
    };
    for (size_t i = 0; i < sizeof(spellings) / sizeof(spellings[0]); i++) {
        int status = 0;
        const char *hit = serve(router, CWIST_HTTP_GET, spellings[i], &status);
        if (!hit || strcmp(hit, "auth") != 0)
            fprintf(stderr, "%s reached %s\n", spellings[i], hit ? hit : "(none)");
        assert(hit && strcmp(hit, "auth") == 0 && status == CWIST_HTTP_UNAUTHORIZED);
        assert(cwist_mux_find_route(router, CWIST_HTTP_GET, spellings[i]) == admin);
    }

    /* An encoded "/" stays data, not a separator; it resolves to the wildcard
     * catch-all rather than the protected /admin/config route. */
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/admin%2Fconfig", NULL), "all") == 0);
    cwist_mux_route *enc_route = cwist_mux_find_route(router, CWIST_HTTP_GET, "/admin%2fconfig");
    assert(enc_route != NULL && enc_route != admin && enc_route->is_wildcard);
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/u/%41B", NULL), "param") == 0);
    assert(strcmp(serve(router, CWIST_HTTP_GET, "//u/./AB", NULL), "param") == 0);

    static const char *const escapes[] = {"/..", "/../admin/config", "/a/../../admin/config",
                                          "/%2e%2e/admin/config", "/admin/config/../../.."};
    for (size_t i = 0; i < sizeof(escapes) / sizeof(escapes[0]); i++) {
        int status = 0;
        assert(serve(router, CWIST_HTTP_GET, escapes[i], &status) == NULL);
        assert(status == CWIST_HTTP_BAD_REQUEST);
        assert(cwist_mux_find_route(router, CWIST_HTTP_GET, escapes[i]) == NULL);
    }

    /* The handler sees the canonical path. */
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->method = CWIST_HTTP_GET;
    cwist_sstring_assign(req->path, "/x/..//%7euser/./a%2fb/");
    assert(cwist_mux_serve(router, req, res));
    assert(strcmp(req->path->data, "/~user/a%2Fb/") == 0);
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
    cwist_mux_router_destroy(router);
    printf("6. Path normalization... PASSED\n");
}

static char g_param_wc_buf[128];
static void h_user_wild(cwist_http_request *req, cwist_http_response *res) {
    (void)res;
    const char *id = req->path_params ? cwist_query_map_get(req->path_params, "id") : NULL;
    snprintf(g_param_wc_buf, sizeof(g_param_wc_buf), "user:%s", id ? id : "(null)");
    g_hit = g_param_wc_buf;
}

static void h_org_wild(cwist_http_request *req, cwist_http_response *res) {
    (void)res;
    const char *org = req->path_params ? cwist_query_map_get(req->path_params, "org") : NULL;
    const char *kind = req->path_params ? cwist_query_map_get(req->path_params, "kind") : NULL;
    snprintf(g_param_wc_buf, sizeof(g_param_wc_buf), "org:%s:%s", org ? org : "(null)",
             kind ? kind : "(null)");
    g_hit = g_param_wc_buf;
}

/* #1868: combined :param + * routes extract parameters before the wildcard
 * suffix, and cwist_mux_find_route() locates wildcard routes for middleware. */
static void test_param_wildcard_and_find_route(void) {
    cwist_mux_router *router = cwist_mux_router_create();
    cwist_mux_handle(router, CWIST_HTTP_GET, "/*", h_all);
    cwist_mux_handle(router, CWIST_HTTP_GET, "/users/:id/*", h_user_wild);
    cwist_mux_handle(router, CWIST_HTTP_GET, "/users/me/*", h_static);
    cwist_mux_handle(router, CWIST_HTTP_GET, "/orgs/:org/files/:kind/*", h_org_wild);

    assert(strcmp(serve(router, CWIST_HTTP_GET, "/users/42/settings/profile", NULL),
                  "user:42") == 0);
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/users/%41B/docs", NULL), "user:AB") == 0);
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/users/me/settings", NULL), "static") == 0);
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/orgs/acme/files/pdf/report.pdf", NULL),
                  "org:acme:pdf") == 0);
    /* Missing slash after :id does not match /users/:id/<star>, falls through to /<star>. */
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/users/42", NULL), "all") == 0);

    int status = 0;
    assert(serve(router, CWIST_HTTP_POST, "/users/42/settings", &status) == NULL);
    assert(status == CWIST_HTTP_METHOD_NOT_ALLOWED);

    cwist_mux_route *uw = cwist_mux_find_route(router, CWIST_HTTP_GET, "/users/:id/*");
    assert(uw != NULL && uw->is_wildcard && uw->is_parametric);
    assert(cwist_mux_find_route(router, CWIST_HTTP_GET, "/users/99/keys") == uw);
    cwist_mux_route_use(uw, mw_auth);
    status = 0;
    assert(strcmp(serve(router, CWIST_HTTP_GET, "/users/99/keys", &status), "auth") == 0);
    assert(status == CWIST_HTTP_UNAUTHORIZED);

    cwist_mux_router_destroy(router);
    printf("7. Combined :param + wildcard & find_route... PASSED\n");
}

int main() {
    printf("Running Mux & Query Tests...\n");

    /* --- Test Query Parsing --- */
    printf("1. Testing Query Parsing... ");
    cwist_query_map *map = cwist_query_map_create();
    cwist_query_map_parse(map, "name=yjlee&role=admin&active");

    const char *val_name = cwist_query_map_get(map, "name");
    const char *val_role = cwist_query_map_get(map, "role");
    const char *val_active = cwist_query_map_get(map, "active");
    const char *val_missing = cwist_query_map_get(map, "missing");

    assert(val_name && strcmp(val_name, "yjlee") == 0);
    assert(val_role && strcmp(val_role, "admin") == 0);
    assert(val_active && strcmp(val_active, "") == 0);
    assert(val_missing == NULL);

    cwist_query_map_destroy(map);
    printf("PASSED\n");

    /* --- Test Mux Router --- */
    printf("2. Testing Mux Router... ");
    cwist_mux_router *router = cwist_mux_router_create();
    cwist_mux_handle(router, CWIST_HTTP_GET, "/test", test_handler);

    // Mock Request 1: Match
    cwist_http_request *req1 = cwist_http_request_create();
    req1->method = CWIST_HTTP_GET;
    cwist_sstring_assign(req1->path, "/test");

    cwist_http_response *res1 = cwist_http_response_create();

    bool handled1 = cwist_mux_serve(router, req1, res1);
    assert(handled1 == true);
    assert(res1->status_code == CWIST_HTTP_OK);
    assert(strcmp(res1->body->data, "Handled!") == 0);

    // Mock Request 2: No Match (Path)
    cwist_http_request *req2 = cwist_http_request_create();
    req2->method = CWIST_HTTP_GET;
    cwist_sstring_assign(req2->path, "/other");
    cwist_http_response *res2 = cwist_http_response_create();
    bool handled2 = cwist_mux_serve(router, req2, res2);
    assert(handled2 == false);

    // Mock Request 3: Method Not Allowed
    cwist_http_request *req3 = cwist_http_request_create();
    req3->method = CWIST_HTTP_POST;
    cwist_sstring_assign(req3->path, "/test");
    cwist_http_response *res3 = cwist_http_response_create();
    bool handled3 = cwist_mux_serve(router, req3, res3);
    assert(handled3 == true);
    assert(res3->status_code == CWIST_HTTP_METHOD_NOT_ALLOWED);
    const char *allow = cwist_http_header_get(res3->headers, "Allow");
    assert(allow && strcmp(allow, "GET, HEAD") == 0);
    /* RFC 9110 section 8.3: the generated 405 body comes with Content-Type
     * (Http11Probe COMP-CONTENT-TYPE, cispa content_type_header_required). */
    const char *ctype = cwist_http_header_get(res3->headers, "Content-Type");
    assert(ctype && strcmp(ctype, "text/plain") == 0);

#ifdef CWIST_TEST_WRAP
    cwist_http_response *failed = cwist_http_response_create();
    fail_header = 1;
    assert(cwist_mux_serve(router, req3, failed));
    fail_header = 0;
    assert(failed->status_code == CWIST_HTTP_INTERNAL_ERROR);
    cwist_http_response_destroy(failed);
#endif

    cwist_mux_router_destroy(router);
    cwist_http_request_destroy(req1);
    cwist_http_response_destroy(res1);
    cwist_http_request_destroy(req2);
    cwist_http_response_destroy(res2);
    cwist_http_request_destroy(req3);
    cwist_http_response_destroy(res3);

    printf("PASSED\n");

    /* --- Test Integration (Parse Request with Query) --- */
    printf("3. Testing Integration... ");
    const char *raw_req = "GET /api?foo=bar&baz=123 HTTP/1.1\r\nHost: localhost\r\n\r\n";
    cwist_http_request *parsed_req = cwist_http_parse_request(raw_req);

    assert(parsed_req != NULL);
    assert(strcmp(parsed_req->path->data, "/api") == 0);
    assert(strcmp(parsed_req->query->data, "foo=bar&baz=123") == 0);

    const char *q_foo = cwist_query_map_get(parsed_req->query_params, "foo");
    const char *q_baz = cwist_query_map_get(parsed_req->query_params, "baz");

    assert(q_foo && strcmp(q_foo, "bar") == 0);
    assert(q_baz && strcmp(q_baz, "123") == 0);

    cwist_http_request_destroy(parsed_req);
    printf("PASSED\n");

    test_route_order_and_trailing_slash();
    test_literal_colon_route();
    test_group_join();
    test_path_normalization();
    test_param_wildcard_and_find_route();
    return 0;
}
