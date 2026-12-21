#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cjson/cJSON.h>

#include <cwist/core/log.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/arena.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/mem/intercept.h>
#include <cwist/core/seq/seq_auth.h>
#include <cwist/core/utils/zod.h>
#include <cwist/net/grpc/grpc.h>
#include <cwist/net/grpc/grpc_channel.h>
#include <cwist/net/grpc/grpc_client.h>
#include <cwist/net/http/http.h>
#include <cwist/net/http/http2.h>
#include <cwist/net/http/https.h>
#include <cwist/net/redis/cwist_redis.h>
#include <cwist/sys/app/app.h>
#include <cwist/sys/io/reactor.h>
#include <cwist/sys/sys_info.h>

#ifdef CWIST_DB
#include <cwist/core/db/nuke_db.h>
#endif

#ifdef CWIST_WS
#include <cwist/net/websocket/websocket.h>
#include <cwist/net/websocket/websocket_async.h>
#endif

#ifdef CWIST_NATS
#include <cwist/net/nats/cwist_nats.h>
#endif

#ifdef CWIST_HTTP3
#include <cwist/net/http/http3.h>
#include <cwist/net/http/http3_client.h>
#endif

#ifdef CWIST_WEBRTC
#include <cwist/net/webrtc.h>
#endif

#if defined(__linux__)
#include <cwist/sys/io/uring_sqpoll.h>
#endif

static void *gc_scope_track_worker(void *arg) {
    (void)arg;
    cwist_gc_scope_track(NULL);

    void *p = cwist_alloc(64);
    assert(p != NULL);
    cwist_gc_scope_track(p);
    assert(cwist_gc_scope_pending_count() >= 1);
    assert(cwist_gc_scope_untrack(p) == true);
    assert(cwist_gc_scope_untrack(p) == false);
    cwist_free(p);
    return NULL;
}

static void test_allocator_and_gc_shims(void) {
    /* Shims: malloc, calloc, realloc, free */
    char *m = (char *)cwist_malloc_shim(32);
    assert(m != NULL);
    memcpy(m, "cwist-shim", 11);

    char *r = (char *)cwist_realloc_shim(m, 128);
    assert(r != NULL);
    assert(strcmp(r, "cwist-shim") == 0);
    cwist_free_shim(r);

    char *r_null = (char *)cwist_realloc_shim(NULL, 24);
    assert(r_null != NULL);
    cwist_free_shim(r_null);

    uint8_t *c = (uint8_t *)cwist_calloc_shim(8, sizeof(uint32_t));
    assert(c != NULL);
    for (size_t i = 0; i < 8 * sizeof(uint32_t); i++) {
        assert(c[i] == 0);
    }
    cwist_free_shim(c);
    cwist_free_shim(NULL);

    /* Shared libttak owner singleton */
    ttak_owner_t *owner1 = cwist_create_owner();
    ttak_owner_t *owner2 = cwist_create_owner();
    assert(owner1 != NULL);
    assert(owner1 == owner2);

    /* Epoch GC helpers */
    assert(cwist_gc_raw(NULL) == NULL);
    assert(cwist_gc_auto_rotated(NULL) == false);
    cwist_gc_rotate(NULL);
    cwist_gc_auto_rotate(NULL, true);
    cwist_reg_ptr(NULL, NULL);

    cwist_gc_t gc;
    memset(&gc, 0, sizeof(gc));
    cwist_gc(&gc, true);
    assert(cwist_gc_raw(&gc) != NULL);

    assert(cwist_gc_auto_rotated(&gc) == false);
    cwist_gc_auto_rotate(&gc, true);
    assert(cwist_gc_auto_rotated(&gc) == true);
    cwist_gc_auto_rotate(&gc, false);
    assert(cwist_gc_auto_rotated(&gc) == false);

    void *tracked = cwist_alloc(48);
    assert(tracked != NULL);
    cwist_reg_ptr(&gc, tracked);
    cwist_gc_rotate(&gc);
    cwist_gc_shutdown(&gc);

    /* Scope tracking on a short-lived pthread so pthread key destructor frees TLS */
    pthread_t th;
    assert(pthread_create(&th, NULL, gc_scope_track_worker, NULL) == 0);
    assert(pthread_join(th, NULL) == 0);
}

static void test_core_utils_and_sys(void) {
    /* cwist_zod_validate */
    static const cwist_schema_field_t fields[] = {
        {"id", {NULL}, CWIST_FIELD_INT, true},
        {"name", {NULL}, CWIST_FIELD_STRING, true},
    };
    static const cwist_schema_t schema = {fields, 2};

    cwist_zod_result_t r_null = cwist_zod_validate(NULL, &schema);
    assert(!r_null.valid);

    cJSON *ok_obj = cJSON_Parse("{\"id\":42,\"name\":\"cwist\"}");
    assert(ok_obj != NULL);
    cwist_zod_result_t r_ok = cwist_zod_validate(ok_obj, &schema);
    assert(r_ok.valid);
    assert(r_ok.error_count == 0);
    cJSON_Delete(ok_obj);

    cJSON *bad_obj = cJSON_Parse("{\"id\":\"not-an-int\"}");
    assert(bad_obj != NULL);
    cwist_zod_result_t r_bad = cwist_zod_validate(bad_obj, &schema);
    assert(!r_bad.valid);
    assert(r_bad.error_count > 0);
    cJSON_Delete(bad_obj);

    /* cwist_seq_auth_random */
    uint8_t rnd[16];
    memset(rnd, 0, sizeof(rnd));
    assert(!cwist_seq_auth_random(NULL, sizeof(rnd)));
    assert(!cwist_seq_auth_random(rnd, 0));
    assert(cwist_seq_auth_random(rnd, sizeof(rnd)));

    /* cwist_is_ram_critical */
    assert(cwist_is_ram_critical(0) == false);
    (void)cwist_is_ram_critical(UINT64_MAX);

    /* cwist_log_write */
    cwist_log_write(CWIST_LOG_LEVEL_DEBUG, "api coverage smoke test: %d", 1);

    /* cwist_tcp_cork_enabled */
    (void)cwist_tcp_cork_enabled();
}

static void dummy_reactor_cb(int fd, void *ctx) {
    (void)fd;
    (void)ctx;
}

static void test_http_https_and_reactor(void) {
    /* cwist_http_response_create_in_arena */
    cwist_http_response *heap_res = cwist_http_response_create_in_arena(NULL);
    assert(heap_res != NULL);
    cwist_http_response_destroy(heap_res);

    cwist_arena_t *arena = cwist_arena_create(0);
    assert(arena != NULL);
    cwist_http_response *arena_res = cwist_http_response_create_in_arena(arena);
    assert(arena_res != NULL);
    cwist_http_response_destroy(arena_res);
    cwist_arena_destroy(arena);

    /* cwist_http_coalesce_error_response & cwist_http_coalesce_flush */
    assert(cwist_http_coalesce_flush(-1, NULL, false) == CWIST_COALESCE_FLUSH_DONE);

    int sv[2] = {-1, -1};
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    cwist_http_async_conn_t conn;
    memset(&conn, 0, sizeof(conn));
    conn.fd = sv[0];

    assert(cwist_http_coalesce_error_response(&conn, 400) == 0);
    assert(conn.olen > 0 && conn.obuf != NULL);
    assert(cwist_http_coalesce_flush(sv[0], &conn, false) == CWIST_COALESCE_FLUSH_DONE);
    assert(conn.olen == 0);

    char wire[256];
    ssize_t nread = recv(sv[1], wire, sizeof(wire) - 1, 0);
    assert(nread > 0);
    wire[nread] = '\0';
    assert(strncmp(wire, "HTTP/1.1 400 ", 13) == 0);

    cwist_free(conn.obuf);

    /* cwist_http_async_rearm / send_response / pool_rearm_current guards */
    assert(cwist_http_async_rearm(-1, NULL, NULL) == false);
    cwist_http_async_send_response(-1, NULL, NULL, NULL, false, false);
    assert(cwist_http_pool_rearm_current(-1, NULL, NULL) == false);

    /* cwist_reactor_add_out */
    assert(cwist_reactor_add_out(NULL, -1, dummy_reactor_cb, NULL, 0) == false);
    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor != NULL);
    assert(cwist_reactor_add_out(reactor, sv[0], dummy_reactor_cb, NULL, 0) == true);
    assert(cwist_reactor_del(reactor, sv[0]) == true);
    cwist_reactor_destroy(reactor);

    /* HTTP/2 async queue & trailers guards */
    assert(cwist_h2_async_queue_acquire(NULL) == NULL);
    assert(cwist_h2_async_queue_enqueue(NULL, 1, NULL, NULL, NULL, false) == -1);
    cwist_h2_async_queue_release(NULL);
    assert(cwist_http2_stream_send_trailers(NULL, NULL, 0) == -1);

    /* HTTPS helpers */
    assert(cwist_https_conn_idle(NULL) == false);
    cwist_https_connection hconn;
    memset(&hconn, 0, sizeof(hconn));
    hconn.fd = -1;
    assert(cwist_https_conn_idle(&hconn) == false);
    hconn.fd = sv[0];
    assert(cwist_https_conn_idle(&hconn) == true);

    assert(cwist_https_connection_uses_http2(NULL) == false);
    hconn.negotiated_protocol = CWIST_HTTPS_PROTOCOL_HTTP11;
    assert(cwist_https_connection_uses_http2(&hconn) == false);
    hconn.negotiated_protocol = CWIST_HTTPS_PROTOCOL_HTTP2;
    assert(cwist_https_connection_uses_http2(&hconn) == true);

    assert(cwist_https_idle_timeout_ms() > 0);
    assert(cwist_https_park(NULL, 1000, CWIST_HTTPS_PARK_HTTP1) == false);
    assert(cwist_https_pending_handshakes() >= 0);

    cwist_error_t head_err = cwist_https_send_response_head(NULL, NULL);
    assert(!cwist_error_is_ok(&head_err));
    cwist_error_dispose(&head_err);

    cwist_error_t loop_err = cwist_https_server_loop(-1, NULL, NULL, NULL);
    assert(!cwist_error_is_ok(&loop_err));
    cwist_error_dispose(&loop_err);

    close(sv[0]);
    close(sv[1]);
}

static void test_grpc_and_app_helpers(void) {
    /* gRPC guards */
    cwist_grpc_routes_destroy(NULL);
    cwist_grpc_stream_set_retry_pushback(NULL, 250);
    cwist_grpc_stream_set_writer(NULL, NULL, NULL);
    assert(cwist_grpc_call_start_ex(NULL, "/svc/Method", NULL, 0, 1000, 0) == NULL);
    assert(cwist_grpc_call_await_headers(NULL) == -1);
    assert(cwist_grpc_call_committed(NULL) == 0);
    assert(cwist_grpc_call_refused(NULL) == 0);
    int32_t pushback = 0;
    assert(cwist_grpc_call_retry_pushback_ms(NULL, &pushback) == 0);
    cwist_grpc_channel_call_cancel(NULL);

    /* App helpers */
    assert(cwist_app_get_redis_pool(NULL) == NULL);

    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_get_redis_pool(app) == NULL);

    cwist_error_t e_redis = cwist_app_use_redis(app, NULL, 0, 0);
    assert(!cwist_error_is_ok(&e_redis));
    cwist_error_dispose(&e_redis);

    cwist_error_t e_nuke = cwist_app_use_nuke_db(app, NULL, 1000);
    assert(!cwist_error_is_ok(&e_nuke));
    cwist_error_dispose(&e_nuke);

    cwist_error_t e_static_bad = cwist_app_static_with_cache(app, NULL, NULL, NULL);
    assert(!cwist_error_is_ok(&e_static_bad));
    cwist_error_dispose(&e_static_bad);

    cwist_error_t e_static_ok =
        cwist_app_static_with_cache(app, "/assets", "/tmp", "public, max-age=60");
    assert(cwist_error_is_ok(&e_static_ok));
    cwist_error_dispose(&e_static_ok);

    cwist_app_ws_opt(NULL, "/ws", NULL, CWIST_ENDPOINT_DEFAULT);
    cwist_app_ws_opt(app, "/ws", NULL, CWIST_ENDPOINT_DEFAULT);

    cwist_grpc_routes_destroy(app);
    cwist_app_destroy(app);
}

static void test_messaging_db_and_transports(void) {
    /* Redis publish guards */
    cwist_error_t e_rpub = cwist_redis_publish(NULL, "ch", "msg");
    assert(!cwist_error_is_ok(&e_rpub));
    cwist_error_dispose(&e_rpub);

    cwist_error_t e_rppub = cwist_redis_pool_publish(NULL, "ch", "msg");
    assert(!cwist_error_is_ok(&e_rppub));
    cwist_error_dispose(&e_rppub);

#ifdef CWIST_NATS
    assert(cwist_nats_native(NULL) == NULL);
    cwist_nats_dispatch(NULL);
    cwist_error_t e_npub = cwist_nats_publish_string(NULL, "subj", "payload");
    assert(!cwist_error_is_ok(&e_npub));
    cwist_error_dispose(&e_npub);
    cwist_error_t e_nsub = cwist_nats_subscribe(NULL, "subj", NULL, NULL);
    assert(!cwist_error_is_ok(&e_nsub));
    cwist_error_dispose(&e_nsub);
#endif

#ifdef CWIST_DB
    cwist_nuke_signal_handler(0);
    assert(cwist_nuke_sync() == -1);
#endif

#ifdef CWIST_WS
    cwist_websocket_close(NULL);
    cwist_websocket_async_close(NULL);
#endif

#ifdef CWIST_WEBRTC
    cwist_webrtc_conn_retain(NULL);
#endif

#ifdef CWIST_HTTP3
    cwist_http3_client_enable_0rtt(NULL, 1);
    cwist_http3_client_set_retry_delay_ms(NULL, 50);
    cwist_http3_set_handshake_timeout(NULL, 1000);
    assert(cwist_http3_set_stream_priority(NULL, 1) == -1);
#endif

#if defined(__linux__)
    assert(cwist_io_uring_sqpoll_send(NULL, -1, NULL, 0, 0) == false);
    cwist_sqpoll_ring_t inactive;
    memset(&inactive, 0, sizeof(inactive));
    assert(cwist_io_uring_sqpoll_send(&inactive, -1, "x", 1, 7) == false);
#endif
}

int main(void) {
    test_allocator_and_gc_shims();
    test_core_utils_and_sys();
    test_http_https_and_reactor();
    test_grpc_and_app_helpers();
    test_messaging_db_and_transports();
    printf("test_api_coverage_burn: ok\n");
    return 0;
}
