/**
 * @file test_healthz.c
 * @brief Unit tests for health probe registry, slot reuse, and NULL safety.
 */

#include <cwist/sys/health/healthz.h>
#include <cwist/net/http/http.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/core/mem/gc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#ifdef CWIST_TEST_WRAP
static int fail_alloc;
static int fail_body;
void *__real_cwist_alloc(size_t size);
void *__wrap_cwist_alloc(size_t size) {
    if (fail_alloc) return NULL;
    return __real_cwist_alloc(size);
}
cwist_error_t __real_cwist_sstring_assign(cwist_sstring *str, const char *data);
cwist_error_t __wrap_cwist_sstring_assign(cwist_sstring *str, const char *data) {
    if (fail_body && data && strncmp(data, "{\"status\"", 9) == 0)
        return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_sstring_assign(str, data);
}
#endif

/* Stub for cwist_http_header_add to avoid linking full net/http subsystem */
cwist_error_t cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                    const char *value) {
    (void)head;
    (void)key;
    (void)value;
    cwist_error_t err;
    memset(&err, 0, sizeof(err));
    err.errtype = CWIST_ERR_INT16;
    return err;
}

static cwist_health_probe_t probe_ok(void *ctx) {
    (void)ctx;
    return (cwist_health_probe_t){
        .name = "probe_ok", .status = CWIST_HEALTH_OK, .message = "All good"};
}

static cwist_health_probe_t probe_fail(void *ctx) {
    (void)ctx;
    return (cwist_health_probe_t){
        .name = "probe_fail", .status = CWIST_HEALTH_FAIL, .message = "Disk full"};
}

static void test_healthz_basic_and_slot_reuse(void) {
    printf("test_healthz_basic_and_slot_reuse...\n");

    // Register 16 probes to fill all slots
    char names[16][16];
    for (int i = 0; i < 16; ++i) {
        snprintf(names[i], sizeof(names[i]), "p_%d", i);
        assert(cwist_healthz_register(names[i], probe_ok, NULL));
    }

    // 17th probe should fail because table is full
    assert(!cwist_healthz_register("p_extra", probe_ok, NULL));

    // Unregister one probe
    cwist_healthz_unregister("p_5");

    // Now registering a new probe should succeed by reusing the inactive slot
    assert(cwist_healthz_register("p_reused", probe_ok, NULL));

    // Clean up probes for subsequent tests
    for (int i = 0; i < 16; ++i) {
        cwist_healthz_unregister(names[i]);
    }
    cwist_healthz_unregister("p_reused");
}

static void test_healthz_null_buffer_and_status(void) {
    printf("test_healthz_null_buffer_and_status...\n");

    assert(cwist_healthz_register("db", probe_ok, NULL));
    assert(cwist_healthz_register("storage", probe_fail, NULL));

    // Run with NULL out_probes: should not crash and should return overall status & count
    size_t count = 0;
    cwist_health_status_t overall = CWIST_HEALTH_OK;
    cwist_healthz_run(NULL, 0, &count, &overall);
    assert(count == 2);
    assert(overall == CWIST_HEALTH_FAIL);

    // Run with valid out_probes buffer
    cwist_health_probe_t probes[4];
    count = 0;
    overall = CWIST_HEALTH_OK;
    cwist_healthz_run(probes, 4, &count, &overall);
    assert(count == 2);
    assert(overall == CWIST_HEALTH_FAIL);

    count = 0;
    cwist_healthz_run(probes, 1, &count, &overall);
    assert(count == 2);
    count = 0;
    cwist_healthz_run(probes, 0, &count, &overall);
    assert(count == 2);

    // Test cwist_app_healthz response handling
    cwist_http_response res;
    memset(&res, 0, sizeof(res));
    res.body = cwist_sstring_create();
    cwist_app_healthz(&res);
    assert(res.status_code == CWIST_HTTP_SERVICE_UNAVAILABLE);
    assert(res.body != NULL);
    assert(strstr(res.body->data, "\"status\":\"fail\"") != NULL);
    cwist_sstring_destroy(res.body);

    cwist_healthz_unregister("db");
    cwist_healthz_unregister("storage");
}

#ifdef CWIST_TEST_WRAP
static void test_healthz_allocation_failure(void) {
    cwist_http_response res;
    memset(&res, 0, sizeof(res));
    res.body = cwist_sstring_create();
    fail_alloc = 1;
    cwist_app_healthz(&res);
    fail_alloc = 0;
    assert(res.status_code == CWIST_HTTP_INTERNAL_ERROR);
    assert(res.body && strcmp(res.body->data, "health render failed") == 0);
    cwist_sstring_destroy(res.body);

    memset(&res, 0, sizeof(res));
    res.body = cwist_sstring_create();
    fail_body = 1;
    cwist_app_healthz(&res);
    fail_body = 0;
    assert(res.status_code == CWIST_HTTP_INTERNAL_ERROR);
    cwist_sstring_destroy(res.body);
}
#endif

#include <pthread.h>
#include <stdatomic.h>

static atomic_bool concurrent_done;

static void *probe_writer(void *arg) {
    (void)arg;
    for (int i = 0; i < 5000; i++) {
        assert(cwist_healthz_register("concurrent", probe_ok, NULL));
        cwist_healthz_unregister("concurrent");
    }
    atomic_store(&concurrent_done, true);
    return NULL;
}

static void *probe_reader(void *arg) {
    (void)arg;
    while (!atomic_load(&concurrent_done)) {
        size_t count = 1;
        cwist_health_status_t overall = CWIST_HEALTH_FAIL;
        cwist_healthz_run(NULL, 0, &count, &overall);
        assert(count <= 1);
        assert(overall == CWIST_HEALTH_OK);
    }
    return NULL;
}

static void test_healthz_concurrent_registry(void) {
    enum { READERS = 4 };
    pthread_t writer;
    pthread_t readers[READERS];
    atomic_store(&concurrent_done, false);
    assert(pthread_create(&writer, NULL, probe_writer, NULL) == 0);
    for (int i = 0; i < READERS; i++)
        assert(pthread_create(&readers[i], NULL, probe_reader, NULL) == 0);
    for (int i = 0; i < READERS; i++) assert(pthread_join(readers[i], NULL) == 0);
    assert(pthread_join(writer, NULL) == 0);
    cwist_healthz_unregister("concurrent");
}

static cwist_health_probe_t probe_live_ok(void *ctx) {
    (void)ctx;
    return (cwist_health_probe_t){
        .name = "loop_alive", .status = CWIST_HEALTH_OK, .message = "running"};
}

static cwist_health_probe_t probe_ready_fail(void *ctx) {
    (void)ctx;
    return (cwist_health_probe_t){
        .name = "db_ready", .status = CWIST_HEALTH_FAIL, .message = "reconnecting"};
}

static cwist_health_probe_t probe_both_ok(void *ctx) {
    (void)ctx;
    return (cwist_health_probe_t){
        .name = "mem_ok", .status = CWIST_HEALTH_OK, .message = NULL};
}

static void test_healthz_kind_filtering(void) {
    printf("test_healthz_kind_filtering...\n");

    /* Invalid arguments */
    cwist_error_t err = cwist_healthz_add_probe_ex(NULL, NULL, probe_live_ok, NULL,
                                                   CWIST_HEALTHZ_LIVENESS);
    assert(!cwist_error_is_ok(&err) && err.error.err_i16 == CWIST_ERROR_INVALID_PARAM);
    err = cwist_healthz_add_probe_ex(NULL, "", probe_live_ok, NULL, CWIST_HEALTHZ_LIVENESS);
    assert(!cwist_error_is_ok(&err));
    err = cwist_healthz_add_probe_ex(NULL, "bad_fn", NULL, NULL, CWIST_HEALTHZ_LIVENESS);
    assert(!cwist_error_is_ok(&err));
    err = cwist_healthz_add_probe_ex(NULL, "bad_flag0", probe_live_ok, NULL, 0);
    assert(!cwist_error_is_ok(&err));
    err = cwist_healthz_add_probe_ex(NULL, "bad_flag8", probe_live_ok, NULL, 8);
    assert(!cwist_error_is_ok(&err));

    /* Register probes with distinct kinds (under full-GC to verify disown). */
    cwist_full_gc(true);
    err = cwist_healthz_add_probe_ex(NULL, "live_only", probe_live_ok, NULL,
                                     CWIST_HEALTHZ_LIVENESS);
    assert(cwist_error_is_ok(&err));
    err = cwist_healthz_add_probe_ex(NULL, "ready_only", probe_ready_fail, NULL,
                                     CWIST_HEALTHZ_READINESS);
    assert(cwist_error_is_ok(&err));
    err = cwist_healthz_add_probe_ex(NULL, "both_probe", probe_both_ok, NULL, CWIST_HEALTHZ_ALL);
    assert(cwist_error_is_ok(&err));
    cwist_gc_scope_flush();
    cwist_full_gc(false);

    /* Liveness check must pass (ignores failing readiness-only probe). */
    char json[512];
    bool ok = cwist_healthz_check_kind(NULL, CWIST_HEALTHZ_LIVENESS, json, sizeof(json));
    assert(ok);
    assert(strstr(json, "\"status\":\"ok\"") != NULL);
    assert(strstr(json, "\"loop_alive\"") != NULL);
    assert(strstr(json, "\"mem_ok\"") != NULL);
    assert(strstr(json, "\"db_ready\"") == NULL);

    /* Readiness check must fail and omit liveness-only probe. */
    ok = cwist_healthz_check_kind(NULL, CWIST_HEALTHZ_READINESS, json, sizeof(json));
    assert(!ok);
    assert(strstr(json, "\"status\":\"fail\"") != NULL);
    assert(strstr(json, "\"db_ready\"") != NULL);
    assert(strstr(json, "\"mem_ok\"") != NULL);
    assert(strstr(json, "\"loop_alive\"") == NULL);

    /* ALL check includes every probe and reports fail. */
    ok = cwist_healthz_check_kind(NULL, CWIST_HEALTHZ_ALL, json, sizeof(json));
    assert(!ok);
    assert(strstr(json, "\"loop_alive\"") != NULL);
    assert(strstr(json, "\"db_ready\"") != NULL);
    assert(strstr(json, "\"mem_ok\"") != NULL);

    /* NULL out_json still returns health status cleanly. */
    assert(cwist_healthz_check_kind(NULL, CWIST_HEALTHZ_LIVENESS, NULL, 0));
    assert(!cwist_healthz_check_kind(NULL, CWIST_HEALTHZ_READINESS, NULL, 0));

    /* Too-small output buffer and invalid kind fail cleanly. */
    char tiny[8];
    assert(!cwist_healthz_check_kind(NULL, CWIST_HEALTHZ_LIVENESS, tiny, sizeof(tiny)));
    assert(tiny[0] == '\0');
    assert(!cwist_healthz_check_kind(NULL, 0, json, sizeof(json)));
    assert(!cwist_healthz_check_kind(NULL, 99, json, sizeof(json)));

    cwist_healthz_unregister("live_only");
    cwist_healthz_unregister("ready_only");
    cwist_healthz_unregister("both_probe");
}

static cwist_health_probe_t probe_unnamed(void *ctx) {
    (void)ctx;
    return (cwist_health_probe_t){.status = CWIST_HEALTH_OK};
}

/* Removes its own registration, so that only the evaluation still uses it. */
static cwist_health_probe_t probe_unregisters_itself(void *ctx) {
    cwist_healthz_unregister((const char *)ctx);
    return (cwist_health_probe_t){.status = CWIST_HEALTH_OK};
}

/* Removes its own registration and the name cwist_healthz_register() borrowed. */
static cwist_health_probe_t probe_frees_its_name(void *ctx) {
    char *name = (char *)ctx;
    cwist_healthz_unregister(name);
    memset(name, '#', strlen(name));
    free(name);
    return (cwist_health_probe_t){.status = CWIST_HEALTH_OK};
}

static void test_healthz_borrowed_name(void) {
    printf("test_healthz_borrowed_name...\n");

    char *name = strdup("borrowed");
    assert(name);
    assert(cwist_healthz_register(name, probe_frees_its_name, name));

    char json[128];
    assert(cwist_healthz_check_kind(NULL, CWIST_HEALTHZ_ALL, json, sizeof(json)));
    printf("  %s\n", json);
    assert(strcmp(json, "{\"status\":\"ok\",\"probes\":["
                        "{\"name\":\"borrowed\",\"status\":\"ok\"}]}") == 0);
}

static void test_healthz_registered_name(void) {
    printf("test_healthz_registered_name...\n");

    assert(cwist_healthz_register("plain", probe_unnamed, NULL));
    assert(cwist_healthz_register_ex("copied", probe_unnamed, NULL, NULL));
    cwist_error_t err =
        cwist_healthz_add_probe_ex(NULL, "ready", probe_unnamed, NULL, CWIST_HEALTHZ_READINESS);
    assert(cwist_error_is_ok(&err));
    /* A name in the result is still the one that is shown. */
    assert(cwist_healthz_register("registered", probe_ok, NULL));
    assert(cwist_healthz_register_ex("once", probe_unregisters_itself, (void *)"once", NULL));

    const char *expected = "{\"status\":\"ok\",\"probes\":["
                           "{\"name\":\"plain\",\"status\":\"ok\"},"
                           "{\"name\":\"copied\",\"status\":\"ok\"},"
                           "{\"name\":\"ready\",\"status\":\"ok\"},"
                           "{\"name\":\"probe_ok\",\"status\":\"ok\",\"message\":\"All good\"},"
                           "{\"name\":\"once\",\"status\":\"ok\"}]}";
    char json[512];
    assert(cwist_healthz_check_kind(NULL, CWIST_HEALTHZ_ALL, json, sizeof(json)));
    printf("  %s\n", json);
    assert(strcmp(json, expected) == 0);

    assert(cwist_healthz_register_ex("once", probe_unregisters_itself, (void *)"once", NULL));
    cwist_http_response res;
    memset(&res, 0, sizeof(res));
    res.body = cwist_sstring_create();
    cwist_app_healthz(&res);
    assert(res.status_code == CWIST_HTTP_OK);
    printf("  %s\n", res.body->data);
    assert(strcmp(res.body->data, expected) == 0);
    cwist_sstring_destroy(res.body);

    cwist_healthz_unregister("plain");
    cwist_healthz_unregister("copied");
    cwist_healthz_unregister("ready");
    cwist_healthz_unregister("registered");
}

int main(void) {
    test_healthz_basic_and_slot_reuse();
    test_healthz_null_buffer_and_status();
    test_healthz_concurrent_registry();
    test_healthz_kind_filtering();
    test_healthz_registered_name();
    test_healthz_borrowed_name();
#ifdef CWIST_TEST_WRAP
    test_healthz_allocation_failure();
#endif
    printf("All test_healthz tests passed!\n");
    return 0;
}
