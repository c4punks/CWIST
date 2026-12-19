/**
 * @file test_metrics.c
 * @brief Unit tests for metrics and healthz subsystems.
 */

#include <cwist/sys/metrics/metrics.h>
#include <cwist/sys/health/healthz.h>
#include <cwist/net/http/http.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>

#ifdef CWIST_TEST_WRAP
static int fail_body;
cwist_error_t __real_cwist_sstring_assign(cwist_sstring *str, const char *data);
cwist_error_t __wrap_cwist_sstring_assign(cwist_sstring *str, const char *data) {
    if (fail_body && data && strncmp(data, "# HELP", 6) == 0)
        return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_sstring_assign(str, data);
}
#endif

void test_metrics_counter(void) {
    printf("test_metrics_counter...\n");
    cwist_metrics_registry_t *reg = cwist_metrics_registry();
    cwist_metrics_reset(reg);

    cwist_metric_inc(reg, CWIST_METRIC_REQUESTS_TOTAL);
    cwist_metric_inc(reg, CWIST_METRIC_REQUESTS_TOTAL);
    cwist_metric_add(reg, CWIST_METRIC_REQUESTS_TOTAL, 3);

    uintmax_t v = cwist_metric_load(reg, CWIST_METRIC_REQUESTS_TOTAL);
    assert(v == 5000);
    printf("  OK\n");
}

void test_metrics_gauge(void) {
    printf("test_metrics_gauge...\n");
    cwist_metrics_registry_t *reg = cwist_metrics_registry();
    cwist_metrics_reset(reg);

    cwist_metric_set(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH, 87.5);
    uintmax_t v = cwist_metric_load(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH);
    assert(v == 87500);
    cwist_metric_set(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH, -12.5);
    assert((intmax_t)cwist_metric_load(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH) == -12500);
    cwist_metric_set(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH, strtold("nan", NULL));
    assert((intmax_t)cwist_metric_load(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH) == -12500);
    long double over_max = (-(long double)INTMAX_MIN) / 1000.0L;
    cwist_metric_set(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH, over_max);
    assert((intmax_t)cwist_metric_load(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH) == -12500);
    cwist_metric_set(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH, over_max * 1.001L);
    assert((intmax_t)cwist_metric_load(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH) == -12500);
    cwist_metric_set(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH, ((long double)INTMAX_MIN) / 1000.0L * 1.001L);
    assert((intmax_t)cwist_metric_load(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH) == -12500);
    printf("  OK\n");
}

/* The double variants store exactly what the long double ones do. */
void test_metrics_f64(void) {
    printf("test_metrics_f64...\n");
    cwist_metrics_registry_t *reg = cwist_metrics_registry();
    cwist_metrics_reset(reg);

    cwist_metric_set_f64(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH, 87.5);
    assert(cwist_metric_load(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH) == 87500);
    cwist_metric_set_f64(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH, -12.5);
    assert((intmax_t)cwist_metric_load(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH) == -12500);
    /* Not finite, or out of range: ignored, the old value stays. */
    cwist_metric_set_f64(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH, strtod("nan", NULL));
    cwist_metric_set_f64(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH, strtod("inf", NULL));
    cwist_metric_set_f64(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH, 1e300);
    assert((intmax_t)cwist_metric_load(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH) == -12500);
    long double as_ld = 0.1L;
    cwist_metric_set(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH, as_ld);
    uintmax_t from_ld = cwist_metric_load(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH);
    cwist_metric_set_f64(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH, 0.1);
    assert(cwist_metric_load(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH) == from_ld && from_ld == 100);

    cwist_metric_observe_f64(reg, CWIST_METRIC_REQUEST_DURATION_NS, 1.5);
    cwist_metric_observe_f64(reg, CWIST_METRIC_REQUEST_DURATION_NS, 2.25);
    cwist_metric_observe_f64(reg, CWIST_METRIC_REQUEST_DURATION_NS, strtod("nan", NULL));
    assert(cwist_metric_load(reg, CWIST_METRIC_REQUEST_DURATION_NS) == 3750);
    /* Count and sum too: the rendered registry is the same as after the
     * long double calls with the same samples. */
    cwist_metric_set_f64(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH, 42.125);
    char *from_f64 = cwist_metrics_render_prometheus(reg);
    cwist_metrics_reset(reg);
    cwist_metric_observe(reg, CWIST_METRIC_REQUEST_DURATION_NS, 1.5L);
    cwist_metric_observe(reg, CWIST_METRIC_REQUEST_DURATION_NS, 2.25L);
    cwist_metric_set(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH, 42.125L);
    char *text_ld = cwist_metrics_render_prometheus(reg);
    assert(from_f64 && text_ld && strcmp(from_f64, text_ld) == 0);
    assert(strstr(from_f64, "cwist_flow_window_health 42.125") != NULL);
    free(from_f64);
    free(text_ld);

    /* NULL registry and out-of-range ids are no-ops. */
    cwist_metric_set_f64(NULL, CWIST_METRIC_FLOW_WINDOW_HEALTH, 1.0);
    cwist_metric_observe_f64(NULL, CWIST_METRIC_REQUEST_DURATION_NS, 1.0);
    cwist_metric_set_f64(reg, CWIST_METRIC_COUNT, 1.0);
    cwist_metric_observe_f64(reg, (cwist_metric_id_t)-1, 1.0);
    cwist_metrics_reset(reg);
    printf("  OK\n");
}

void test_metrics_prometheus_render(void) {
    printf("test_metrics_prometheus_render...\n");
    cwist_metrics_registry_t *reg = cwist_metrics_registry();
    cwist_metrics_reset(reg);

    cwist_metric_inc(reg, CWIST_METRIC_REQUESTS_TOTAL);
    cwist_metric_set(reg, CWIST_METRIC_FLOW_WINDOW_HEALTH, -12.5);

    char *text = cwist_metrics_render_prometheus(reg);
    assert(text != NULL);
    assert(strstr(text, "cwist_requests_total 1.000") != NULL);
    assert(strstr(text, "cwist_flow_window_health -12.500") != NULL);
    assert(strstr(text, "# HELP") != NULL);
    assert(strstr(text, "# TYPE") != NULL);
    free(text);
    printf("  OK\n");
}

void test_metrics_http_response(void) {
    printf("test_metrics_http_response...\n");
    cwist_metrics_registry_t *reg = cwist_metrics_registry();
    cwist_metrics_reset(reg);

    cwist_http_response *res = cwist_http_response_create();
    cwist_metrics_serve_http(res);
    assert(res->status_code == CWIST_HTTP_OK);
    assert(strstr(res->body->data, "cwist_") != NULL);
    cwist_http_response_destroy(res);

    res = cwist_http_response_create();
#ifdef CWIST_TEST_WRAP
    fail_body = 1;
    cwist_metrics_serve_http(res);
    fail_body = 0;
    assert(res->status_code == CWIST_HTTP_INTERNAL_ERROR);
#endif
    cwist_http_response_destroy(res);
    printf("  OK\n");
}

static cwist_health_probe_t dummy_probe_ok(void *ctx) {
    (void)ctx;
    return (cwist_health_probe_t){"dummy", CWIST_HEALTH_OK, "all good"};
}

static cwist_health_probe_t dummy_probe_fail(void *ctx) {
    (void)ctx;
    return (cwist_health_probe_t){"dummy", CWIST_HEALTH_FAIL, "down"};
}

static cwist_health_probe_t dummy_probe_degraded(void *ctx) {
    (void)ctx;
    return (cwist_health_probe_t){"dummy", CWIST_HEALTH_DEGRADED, "slow"};
}

void test_healthz_ok(void) {
    printf("test_healthz_ok...\n");
    cwist_healthz_register("dummy_ok", dummy_probe_ok, NULL);

    cwist_http_response *res = cwist_http_response_create();
    cwist_app_healthz(res);
    assert(res->status_code == CWIST_HTTP_OK);
    assert(strstr(res->body->data, "ok") != NULL);
    cwist_http_response_destroy(res);

    cwist_healthz_unregister("dummy_ok");
    printf("  OK\n");
}

void test_healthz_fail(void) {
    printf("test_healthz_fail...\n");
    cwist_healthz_register("dummy_fail", dummy_probe_fail, NULL);

    cwist_http_response *res = cwist_http_response_create();
    cwist_app_healthz(res);
    assert(res->status_code == CWIST_HTTP_SERVICE_UNAVAILABLE);
    assert(strstr(res->body->data, "fail") != NULL);
    cwist_http_response_destroy(res);

    cwist_healthz_unregister("dummy_fail");
    printf("  OK\n");
}

void test_healthz_degraded(void) {
    printf("test_healthz_degraded...\n");
    cwist_healthz_register("dummy_degraded", dummy_probe_degraded, NULL);

    cwist_http_response *res = cwist_http_response_create();
    cwist_app_healthz(res);
    assert(res->status_code == CWIST_HTTP_SERVICE_UNAVAILABLE);
    assert(strstr(res->body->data, "degraded") != NULL);
    cwist_http_response_destroy(res);

    cwist_healthz_unregister("dummy_degraded");
    printf("  OK\n");
}

#include <cwist/sys/app/middleware.h>

static void dummy_next_metrics(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
}

void test_metrics_middleware_wiring(void) {
    printf("test_metrics_middleware_wiring...\n");
    cwist_metrics_registry_t *reg = cwist_metrics_registry();
    cwist_metrics_reset(reg);

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();

    cwist_middleware_func mw = cwist_mw_metrics();
    mw(req, res, dummy_next_metrics);

    uintmax_t total = cwist_metric_load(reg, CWIST_METRIC_REQUESTS_TOTAL);
    assert(total == 1000);

    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
    printf("  OK\n");
}

void test_metrics_continuation_shed(void) {
    printf("test_metrics_continuation_shed...\n");
    cwist_metrics_registry_t *reg = cwist_metrics_registry();
    assert(reg != NULL);

    long initial_shed = cwist_http_continuation_shed_count();
    assert(initial_shed >= 0);

    uintmax_t metric_val = cwist_metric_load(reg, CWIST_METRIC_HTTP_CONTINUATION_SHED);
    assert(metric_val == (uintmax_t)initial_shed * 1000);

    char *text = cwist_metrics_render_prometheus(reg);
    assert(text != NULL);
    assert(strstr(text, "cwist_http_continuation_shed_total") != NULL);
    assert(strstr(text, "# HELP cwist_http_continuation_shed_total") != NULL);
    assert(strstr(text, "# TYPE cwist_http_continuation_shed_total counter") != NULL);
    free(text);
    printf("  OK\n");
}

static void *registry_thread(void *arg) {
    (void)arg;
    return cwist_metrics_registry();
}

static void test_metrics_concurrent_registry(void) {
    enum { THREADS = 16 };
    pthread_t threads[THREADS];
    cwist_metrics_registry_t *reg = cwist_metrics_registry();
    assert(reg != NULL);
    for (size_t i = 0; i < THREADS; i++) {
        assert(pthread_create(&threads[i], NULL, registry_thread, NULL) == 0);
    }
    for (size_t i = 0; i < THREADS; i++) {
        void *result = NULL;
        assert(pthread_join(threads[i], &result) == 0);
        assert(result == reg);
    }
}

int main(void) {
    test_metrics_concurrent_registry();
    test_metrics_counter();
    test_metrics_gauge();
    test_metrics_f64();
    test_metrics_continuation_shed();
    test_metrics_prometheus_render();
    test_metrics_http_response();
    test_healthz_ok();
    test_healthz_fail();
    test_healthz_degraded();
    test_metrics_middleware_wiring();
    printf("All metrics/healthz tests passed.\n");
    return 0;
}
