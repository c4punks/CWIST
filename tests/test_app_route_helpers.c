/**
 * @file test_app_route_helpers.c
 * @brief Smoke tests for the cwist_app_* named/opt route helpers and
 *        cwist_app_set_session_max_age (issue #390). Registration and lookup
 *        paths only; no live server is started.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/endpoint_opts.h>
#include <cwist/sys/app/middleware.h>
#include <cwist/sys/metrics/metrics.h>
#include <cwist/core/mem/gc.h>
#include <cwist/net/http/session.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void noop_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    (void)res;
}

static void test_get_named(void) {
    printf("test_app_get_named...\n");

    cwist_app *app = cwist_app_create();
    assert(app != NULL);

    cwist_app_get_named(app, "/articles", "articles_list", noop_handler);

    char *url = cwist_url_for(app, "articles_list", NULL);
    assert(url != NULL);
    assert(strcmp(url, "/articles") == 0);
    free(url);

    cwist_app_get_named(NULL, "/x", "x", noop_handler);
    cwist_app_get_named(app, NULL, "x", noop_handler);

    cwist_app_destroy(app);
    printf("  OK\n");
}

static void test_put_named(void) {
    printf("test_app_put_named...\n");

    cwist_app *app = cwist_app_create();
    assert(app != NULL);

    cwist_app_put_named(app, "/articles/:id", "articles_replace", noop_handler);

    char *url = cwist_url_for(app, "articles_replace", NULL);
    assert(url != NULL);
    assert(strstr(url, "/articles") != NULL);
    free(url);

    cwist_app_put_named(NULL, "/x", "x", noop_handler);
    cwist_app_put_named(app, NULL, "x", noop_handler);

    cwist_app_destroy(app);
    printf("  OK\n");
}

static void test_patch_named(void) {
    printf("test_app_patch_named...\n");

    cwist_app *app = cwist_app_create();
    assert(app != NULL);

    cwist_app_patch_named(app, "/articles/:id", "articles_update", noop_handler);

    char *url = cwist_url_for(app, "articles_update", NULL);
    assert(url != NULL);
    assert(strstr(url, "/articles") != NULL);
    free(url);

    cwist_app_patch_named(NULL, "/x", "x", noop_handler);
    cwist_app_patch_named(app, NULL, "x", noop_handler);

    cwist_app_destroy(app);
    printf("  OK\n");
}

static void test_get_opt(void) {
    printf("test_app_get_opt...\n");

    cwist_app *app = cwist_app_create();
    assert(app != NULL);

    cwist_endpoint_opt_t opts = 0;
    cwist_app_get_opt(app, "/data", noop_handler, opts);

    cwist_app_get_opt(NULL, "/data", noop_handler, opts);
    cwist_app_get_opt(app, NULL, noop_handler, opts);

    cwist_app_destroy(app);
    printf("  OK\n");
}

static void test_post_opt(void) {
    printf("test_app_post_opt...\n");

    cwist_app *app = cwist_app_create();
    assert(app != NULL);

    cwist_endpoint_opt_t opts = 0;
    cwist_app_post_opt(app, "/data", noop_handler, opts);

    cwist_app_post_opt(NULL, "/data", noop_handler, opts);

    cwist_app_destroy(app);
    printf("  OK\n");
}

static void test_put_opt(void) {
    printf("test_app_put_opt...\n");

    cwist_app *app = cwist_app_create();
    assert(app != NULL);

    cwist_endpoint_opt_t opts = 0;
    cwist_app_put_opt(app, "/data/:id", noop_handler, opts);

    cwist_app_put_opt(NULL, "/data/:id", noop_handler, opts);

    cwist_app_destroy(app);
    printf("  OK\n");
}

static void test_patch_opt(void) {
    printf("test_app_patch_opt...\n");

    cwist_app *app = cwist_app_create();
    assert(app != NULL);

    cwist_endpoint_opt_t opts = 0;
    cwist_app_patch_opt(app, "/data/:id", noop_handler, opts);

    cwist_app_patch_opt(NULL, "/data/:id", noop_handler, opts);

    cwist_app_destroy(app);
    printf("  OK\n");
}

static void test_delete_opt(void) {
    printf("test_app_delete_opt...\n");

    cwist_app *app = cwist_app_create();
    assert(app != NULL);

    cwist_endpoint_opt_t opts = 0;
    cwist_app_delete_opt(app, "/data/:id", noop_handler, opts);

    cwist_app_delete_opt(NULL, "/data/:id", noop_handler, opts);

    cwist_app_destroy(app);
    printf("  OK\n");
}

static void test_set_session_max_age(void) {
    printf("test_app_set_session_max_age...\n");

    cwist_app *app = cwist_app_create();
    assert(app != NULL);

    cwist_app_set_session_max_age(app, 3600);
    cwist_app_set_session_max_age(app, 0);

    /* NULL must not crash. */
    cwist_app_set_session_max_age(NULL, 3600);

    cwist_app_destroy(app);
    printf("  OK\n");
}

static void test_bdr_disable_and_reenable(void) {
    printf("test_bdr_disable_and_reenable...\n");
    cwist_app *app = cwist_app_create();
    assert(app != NULL && app->bdr_ctx != NULL);

    cwist_app_configure_bdr(app, 0, 0, 0);
    assert(app->bdr_ctx == NULL);

    cwist_app_configure_bdr(app, 65536, 60, 100);
    assert(app->bdr_ctx != NULL);
    cwist_app_destroy(app);
    printf("  OK\n");
}

static void test_invalid_protocol_listen_returns_error(void) {
    printf("test_invalid_protocol_listen_returns_error...\n");
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    /* HTTPS/2 without SSL must return -1 instead of calling abort() (#1866). */
    app->use_https2 = true;
    assert(cwist_app_listen(app, 0) == -1);
    app->use_https2 = false;

    /* Both ephemeral HTTP/3 and TLS HTTP/3 on one port must return -1. */
    app->use_http3 = true;
    app->use_https3 = true;
    assert(cwist_app_listen(app, 0) == -1);
    cwist_app_destroy(app);
    printf("  OK\n");
}

static void test_full_gc_app_and_middleware_disowns(void) {
    printf("test_full_gc_app_and_middleware_disowns...\n");
    cwist_full_gc(true);
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    cwist_app_set_tls_groups(app, "X25519:P-256");

    const char head[] = "POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 10\r\n\r\n";
    cwist_stream_req_t *sr = cwist_stream_req_begin(head, sizeof(head) - 1);
    assert(sr != NULL);
    assert(cwist_stream_req_feed(sr, "01234", 5) == 0);
    assert(cwist_stream_req_feed(sr, "56789", 5) == 0);

    cwist_middleware_func cors = cwist_mw_cors_allow_origin("https://example.test");
    assert(cors != NULL);
#ifdef CWIST_JWT
    cwist_middleware_func jwt =
        cwist_mw_jwt_auth("0123456789abcdef0123456789abcdef-full-gc-test");
    assert(jwt != NULL);
#endif

    cwist_gc_scope_flush();
    assert(app->tls_groups != NULL && strcmp(app->tls_groups, "X25519:P-256") == 0);
    assert(cwist_stream_req_end(sr) == 0);
    cwist_stream_req_destroy(sr);
    cwist_app_destroy(app);
    cwist_gc_scope_flush();
    cwist_full_gc(false);
    printf("  OK\n");
}

static void test_prometheus_histogram_exposition(void) {
    printf("test_prometheus_histogram_exposition...\n");
    /* Exercise CWIST_METRIC_HISTOGRAM formatting by temporarily configuring
     * a histogram entry in a local registry copy via cwist_metrics_registry(). */
    struct local_reg {
        cwist_metric_t metrics[CWIST_METRIC_COUNT];
    };
    cwist_metrics_registry_t *singleton = cwist_metrics_registry();
    struct local_reg copy;
    memcpy(&copy, singleton, sizeof(copy));
    copy.metrics[CWIST_METRIC_REQUEST_DURATION_NS].type = CWIST_METRIC_HISTOGRAM;
    cwist_metrics_reset((cwist_metrics_registry_t *)&copy);
    cwist_metric_observe((cwist_metrics_registry_t *)&copy, CWIST_METRIC_REQUEST_DURATION_NS, 1.5L);
    cwist_metric_observe((cwist_metrics_registry_t *)&copy, CWIST_METRIC_REQUEST_DURATION_NS, 2.5L);

    char *text = cwist_metrics_render_prometheus((const cwist_metrics_registry_t *)&copy);
    assert(text != NULL);
    assert(strstr(text, "# TYPE cwist_request_duration_ns histogram\n") != NULL);
    assert(strstr(text, "cwist_request_duration_ns_bucket{le=\"+Inf\"} 2\n") != NULL);
    assert(strstr(text, "cwist_request_duration_ns_sum 4.000\n") != NULL);
    assert(strstr(text, "cwist_request_duration_ns_count 2\n") != NULL);
    assert(strstr(text, "\ncwist_request_duration_ns 4.000\n") == NULL);
    free(text);
    printf("  OK\n");
}

int main(void) {
    test_get_named();
    test_put_named();
    test_patch_named();
    test_get_opt();
    test_post_opt();
    test_put_opt();
    test_patch_opt();
    test_delete_opt();
    test_set_session_max_age();
    test_bdr_disable_and_reenable();
    test_invalid_protocol_listen_returns_error();
    test_full_gc_app_and_middleware_disowns();
    test_prometheus_histogram_exposition();
    printf("All test_app_route_helpers tests passed.\n");
    return 0;
}
