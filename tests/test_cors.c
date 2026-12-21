#include <cwist/net/http/http.h>
#include <cwist/sys/app/middleware.h>
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/test_client.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <stdbool.h>

static bool next_called = false;

#ifdef CWIST_TEST_WRAP
static int fail_header = 0;
static int fail_header_preflight = 0;

cwist_error_t __real_cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                           const char *value);
cwist_error_t __wrap_cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                           const char *value) {
    if (fail_header) return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    if (fail_header_preflight && strcmp(key, "Access-Control-Allow-Methods") == 0)
        return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_http_header_add(head, key, value);
}
#endif

static void dummy_next(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    (void)res;
    next_called = true;
}

static cwist_http_request *preflight_request(const char *origin) {
    cwist_http_request *req = cwist_http_request_create();
    req->method = CWIST_HTTP_OPTIONS;
    cwist_http_header_add(&req->headers, "Origin", origin);
    cwist_http_header_add(&req->headers, "Access-Control-Request-Method", "GET");
    return req;
}

static void test_cors_options(void) {
    cwist_middleware_func cors = cwist_mw_cors_allow_origin("https://example.com");
    assert(cors != NULL);
    cwist_http_request *req = preflight_request("https://example.com");
    cwist_http_response *res = cwist_http_response_create();
    next_called = false;
    cors(req, res, dummy_next);
    assert(!next_called);
    assert(res->status_code == CWIST_HTTP_NO_CONTENT);
    assert(strcmp(cwist_http_header_get(res->headers, "Access-Control-Allow-Origin"),
                  "https://example.com") == 0);
    assert(cwist_http_header_get(res->headers, "Access-Control-Allow-Methods") != NULL);
    assert(cwist_http_header_get(res->headers, "Access-Control-Allow-Headers") != NULL);
    assert(cwist_http_header_get(res->headers, "Access-Control-Max-Age") != NULL);
    assert(strcmp(cwist_http_header_get(res->headers, "Vary"), "Origin") == 0);
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
}

static void test_cors_simple(void) {
    cwist_middleware_func cors = cwist_mw_cors_allow_origin("https://example.com");
    cwist_http_request *req = cwist_http_request_create();
    req->method = CWIST_HTTP_GET;
    cwist_http_header_add(&req->headers, "Origin", "https://example.com");
    cwist_http_response *res = cwist_http_response_create();
    next_called = false;
    cors(req, res, dummy_next);
    assert(next_called);
    assert(strcmp(cwist_http_header_get(res->headers, "Access-Control-Allow-Origin"),
                  "https://example.com") == 0);
    assert(cwist_http_header_get(res->headers, "Access-Control-Allow-Methods") == NULL);
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
}

static void test_default_and_wrong_origin_are_not_allowed(void) {
    cwist_http_request *req = preflight_request("https://attacker.example");
    cwist_http_response *res = cwist_http_response_create();
    next_called = false;
    cwist_mw_cors()(req, res, dummy_next);
    assert(next_called);
    assert(res->status_code != CWIST_HTTP_NO_CONTENT);
    assert(cwist_http_header_get(res->headers, "Access-Control-Allow-Origin") == NULL);
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);

    req = preflight_request("https://attacker.example");
    res = cwist_http_response_create();
    next_called = false;
    cwist_mw_cors_allow_origin("https://example.com")(req, res, dummy_next);
    assert(next_called);
    assert(res->status_code != CWIST_HTTP_NO_CONTENT);
    assert(cwist_http_header_get(res->headers, "Access-Control-Allow-Origin") == NULL);
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
}

static void test_explicit_wildcard(void) {
    cwist_middleware_func cors = cwist_mw_cors_allow_origin("*");
    assert(cors != NULL);
    cwist_http_request *req = preflight_request("https://any.example");
    cwist_http_response *res = cwist_http_response_create();
    next_called = false;
    cors(req, res, dummy_next);
    assert(!next_called && res->status_code == CWIST_HTTP_NO_CONTENT);
    assert(strcmp(cwist_http_header_get(res->headers, "Access-Control-Allow-Origin"), "*") == 0);
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
    assert(cwist_mw_cors_allow_origin(NULL) == NULL);
    assert(cwist_mw_cors_allow_origin("") == NULL);
    assert(cwist_mw_cors_allow_origin("https://example.com\r\nX-Evil: yes") == NULL);
}

static void test_plain_options_reaches_application(void) {
    cwist_http_request *req = cwist_http_request_create();
    req->method = CWIST_HTTP_OPTIONS;
    cwist_http_response *res = cwist_http_response_create();
    next_called = false;
    cwist_mw_cors()(req, res, dummy_next);
    assert(next_called);
    assert(res->status_code != CWIST_HTTP_NO_CONTENT);
    assert(cwist_http_header_get(res->headers, "Access-Control-Allow-Methods") == NULL);
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
}

#ifdef CWIST_TEST_WRAP
static void test_cors_header_failure(void) {
    cwist_middleware_func cors = cwist_mw_cors_allow_origin("https://example.com");
    cwist_http_request *req = preflight_request("https://example.com");
    cwist_http_response *res = cwist_http_response_create();
    next_called = false;
    fail_header = 1;
    cors(req, res, dummy_next);
    fail_header = 0;
    assert(!next_called && res->status_code == CWIST_HTTP_INTERNAL_ERROR);
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);

    req = preflight_request("https://example.com");
    res = cwist_http_response_create();
    next_called = false;
    fail_header_preflight = 1;
    cors(req, res, dummy_next);
    fail_header_preflight = 0;
    assert(!next_called && res->status_code == CWIST_HTTP_INTERNAL_ERROR);
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
}
#endif

static void post_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, "posted");
}

/* #1667: a preflight to a path with no OPTIONS route reaches the
 * middleware and gets 204, as middleware.h documents. */
static void test_app_preflight_without_options_route(void) {
    cwist_app *app = cwist_app_create();
    assert(app);
    cwist_app_use(app, cwist_mw_cors_allow_origin("https://app.example"));
    cwist_app_post(app, "/api", post_handler);
    cwist_test_client *client = cwist_test_client_create(app);
    assert(client);

    cwist_test_client_kv ok_headers[] = {{"Origin", "https://app.example"},
                                         {"Access-Control-Request-Method", "POST"}};
    cwist_test_client_request_options opts = {.headers = ok_headers, .header_count = 2};
    cwist_http_response *res =
        cwist_test_client_request_ex(client, CWIST_HTTP_OPTIONS, "/api", &opts);
    assert(res && res->status_code == CWIST_HTTP_NO_CONTENT);
    const char *acao = cwist_http_header_get(res->headers, "Access-Control-Allow-Origin");
    assert(acao && strcmp(acao, "https://app.example") == 0);
    assert(cwist_http_header_get(res->headers, "Access-Control-Allow-Methods"));
    cwist_http_response_destroy(res);

    /* Another origin gets the router's 405 and no CORS headers. */
    cwist_test_client_kv bad_headers[] = {{"Origin", "https://evil.example"},
                                          {"Access-Control-Request-Method", "POST"}};
    opts.headers = bad_headers;
    res = cwist_test_client_request_ex(client, CWIST_HTTP_OPTIONS, "/api", &opts);
    assert(res && res->status_code == CWIST_HTTP_METHOD_NOT_ALLOWED);
    assert(!cwist_http_header_get(res->headers, "Access-Control-Allow-Origin"));
    assert(cwist_http_header_get(res->headers, "Allow"));
    cwist_http_response_destroy(res);

    cwist_test_client_destroy(client);
    cwist_app_destroy(app);
}

static void test_cors_vary_origin_on_unmatched_and_absent(void) {
    const char *origins[] = {"https://allowed.example"};
    cwist_middleware_func cors = cwist_mw_cors_config(origins, 1, false, NULL, NULL, 600);
    assert(cors != NULL);

    /* Absent Origin still emits Vary: Origin for explicit allowlists. */
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->method = CWIST_HTTP_GET;
    next_called = false;
    cors(req, res, dummy_next);
    assert(next_called);
    assert(!cwist_http_header_get(res->headers, "Access-Control-Allow-Origin"));
    const char *vary = cwist_http_header_get(res->headers, "Vary");
    assert(vary && strcmp(vary, "Origin") == 0);
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);

    /* Unmatched Origin also emits Vary: Origin. */
    req = cwist_http_request_create();
    res = cwist_http_response_create();
    req->method = CWIST_HTTP_GET;
    cwist_http_header_add(&req->headers, "Origin", "https://other.example");
    next_called = false;
    cors(req, res, dummy_next);
    assert(next_called);
    assert(!cwist_http_header_get(res->headers, "Access-Control-Allow-Origin"));
    vary = cwist_http_header_get(res->headers, "Vary");
    assert(vary && strcmp(vary, "Origin") == 0);
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
}

int main(void) {
    test_app_preflight_without_options_route();
    test_cors_options();
    test_cors_simple();
    test_default_and_wrong_origin_are_not_allowed();
    test_explicit_wildcard();
    test_plain_options_reaches_application();
    test_cors_vary_origin_on_unmatched_and_absent();
#ifdef CWIST_TEST_WRAP
    test_cors_header_failure();
#endif
    printf("All CORS tests passed!\n");
    return 0;
}
