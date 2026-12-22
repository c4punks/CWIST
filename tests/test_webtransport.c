#include <cwist/sys/app/app.h>
#include <cwist/net/http/http3.h>
#include <cwist/net/http/http3_client.h>
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <pthread.h>

#define TEST_CERT "example/othello-web/server.crt"
#define TEST_KEY "example/othello-web/server.key"

static _Atomic int g_wt_handler_called = 0; /* set on the server thread */
static _Atomic int g_new_stream_called = 0;

static void wt_test_handler(cwist_http_request *req, cwist_http_response *res, void *stream) {
    (void)req;
    (void)stream;
    g_wt_handler_called = 1;
    /* Accept the session */
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, "");
}

static void wt_new_stream_handler(void *stream, void *user_ctx) {
    (void)stream;
    (void)user_ctx;
    g_new_stream_called = 1;
}

typedef struct {
    int udp_fd;
    cwist_http3_context *ctx;
} server_thread_args_t;

static void dummy_http3_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)user_ctx;
    (void)req;
    (void)res;
}

static void *wt_server_thread(void *arg) {
    server_thread_args_t *args = (server_thread_args_t *)arg;
    cwist_http3_server_loop(args->udp_fd, args->ctx, dummy_http3_handler, NULL);
    return NULL;
}

#if defined(CWIST_WEBTRANSPORT_SERVER) && defined(CWIST_WEBTRANSPORT_CLIENT) && \
    defined(CWIST_HAVE_LSQUIC_WT)
static _Atomic int g_srv_wt_ip_ok = 0;
static _Atomic int g_srv_wt_stream_notifies = 0;
static _Atomic int g_srv_wt_post_close_refused = 0;

static void wt_server_open_streams_handler(cwist_http_request *req, cwist_http_response *res,
                                           void *session) {
    cwist_sstring *ip = cwist_http_request_client_ip(req);
    if (ip && ip->data && strcmp(ip->data, "127.0.0.1") == 0) {
        atomic_store(&g_srv_wt_ip_ok, 1);
    }
    if (ip) cwist_sstring_destroy(ip);
    res->status_code = CWIST_HTTP_OK;
    assert(cwist_webtransport_open_bidi_stream(session) == 0);
    assert(cwist_webtransport_open_uni_stream(session) == 0);
}

static void wt_server_new_stream_check(void *stream, void *user_ctx) {
    (void)user_ctx;
    atomic_fetch_add(&g_srv_wt_stream_notifies, 1);
    assert(cwist_webtransport_flush(stream) == 0);
    assert(cwist_webtransport_close_stream(stream) == 0);
    /* After close_stream(), h->ptr must be cleared so subsequent operations
     * fail safely instead of dereferencing a closing/freed lsquic_stream_t (#1910). */
    char tmp[4];
    if (cwist_webtransport_read(stream, tmp, sizeof(tmp)) == -1 &&
        cwist_webtransport_write(stream, "x", 1) == -1 &&
        cwist_webtransport_flush(stream) == -1 &&
        cwist_webtransport_close_stream(stream) == -1) {
        atomic_fetch_add(&g_srv_wt_post_close_refused, 1);
    }
}
#endif

int main(void) {
    printf("Testing WebTransport infrastructure...\n");

    /* --- Test 1: App-level WebTransport registration --- */
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    cwist_app_use_webtransport(app, wt_test_handler);
    assert(app->wt_handler == wt_test_handler);
    printf("[PASS] App-level WebTransport handler registration.\n");
    cwist_app_destroy(app);

    /* --- Test 2: HTTP/3 context-level WebTransport registration --- */
    cwist_http3_context *ctx = NULL;
    cwist_error_t err = cwist_http3_init_context(&ctx, TEST_CERT, TEST_KEY);
    assert(err.error.err_i16 == 0);
    assert(ctx != NULL);

    cwist_http3_set_webtransport_handler(ctx, wt_test_handler);
    assert(ctx->wt_handler == wt_test_handler);

    cwist_webtransport_set_new_stream_handler(ctx, wt_new_stream_handler, (void *)0xdeadbeef);
    assert(ctx->wt_new_stream_handler == wt_new_stream_handler);
    assert(ctx->wt_new_stream_ctx == (void *)0xdeadbeef);
    printf("[PASS] HTTP/3 context-level WebTransport handler registration.\n");

    /* --- Test 3: Server loop with WebTransport enabled --- */
    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(udp_fd >= 0);

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(0);
    assert(bind(udp_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);

    server_thread_args_t args = {.udp_fd = udp_fd, .ctx = ctx};
    pthread_t tid;
    int rc = pthread_create(&tid, NULL, wt_server_thread, &args);
    assert(rc == 0);

    usleep(100000);
    assert(__atomic_load_n(&ctx->running, __ATOMIC_ACQUIRE) == 1);

    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    rc = pthread_join(tid, NULL);
    assert(rc == 0);
    printf("[PASS] WebTransport server loop starts and stops gracefully.\n");

    cwist_http3_destroy_context(ctx);
    close(udp_fd);

    /* --- Test 4: I/O API null-safety --- */
    assert(cwist_webtransport_read(NULL, NULL, 0) == -1);
    assert(cwist_webtransport_write(NULL, NULL, 0) == -1);
    assert(cwist_webtransport_flush(NULL) == -1);
    assert(cwist_webtransport_close_stream(NULL) == -1);
    assert(cwist_webtransport_open_bidi_stream(NULL) == -1);
    assert(cwist_webtransport_open_uni_stream(NULL) == -1);
    char buf[8];
    unsigned long long fake_handle = 0;
    assert(cwist_webtransport_read(&fake_handle, buf, sizeof(buf)) == -1);
    assert(cwist_webtransport_write(&fake_handle, "x", 1) == -1);
    assert(cwist_webtransport_flush(&fake_handle) == -1);
    assert(cwist_webtransport_close_stream(&fake_handle) == -1);
    assert(cwist_webtransport_open_bidi_stream(&fake_handle) == -1);
    assert(cwist_webtransport_open_uni_stream(&fake_handle) == -1);
    assert(cwist_webtransport_send_datagram(&fake_handle, "x", 1) == -1);
    assert(cwist_webtransport_max_datagram_size(&fake_handle) == 0);
    assert(cwist_webtransport_close_session(&fake_handle, 0, NULL) == -1);
    printf("[PASS] WebTransport I/O API null-safety and strict handle validation.\n");

    /* --- Test 5: App-level integration with HTTP/3 refresh --- */
    app = cwist_app_create();
    assert(app != NULL);
    cwist_app_use_webtransport(app, wt_test_handler);
    assert(app->wt_handler == wt_test_handler);

    err = cwist_app_use_http3(app, true);
    assert(err.error.err_i16 == 0);
    assert(app->h3_ctx != NULL);
    assert(app->h3_ctx->wt_handler == wt_test_handler);
    printf("[PASS] App-level WebTransport survives HTTP/3 context refresh.\n");

    cwist_app_destroy(app);

#if defined(CWIST_WEBTRANSPORT_SERVER) && defined(CWIST_WEBTRANSPORT_CLIENT) && \
    defined(CWIST_HAVE_LSQUIC_WT)
    /* --- Test 6 (issues #1910, #1928): server-opened bidi & uni streams
     * notify once, invalidate handle on close_stream, and allow client IP
     * lookup inside wt_handler. --- */
    ctx = NULL;
    err = cwist_http3_init_context_ephemeral(&ctx);
    assert(err.error.err_i16 == 0 && ctx != NULL);
    cwist_http3_set_datagram_enabled(ctx, 1);
    cwist_http3_set_webtransport_handler(ctx, wt_server_open_streams_handler);
    cwist_webtransport_set_new_stream_handler(ctx, wt_server_new_stream_check, NULL);

    udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(udp_fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(0);
    socklen_t alen = sizeof(addr);
    assert(bind(udp_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(getsockname(udp_fd, (struct sockaddr *)&addr, &alen) == 0);

    server_thread_args_t args6 = {.udp_fd = udp_fd, .ctx = ctx};
    assert(pthread_create(&tid, NULL, wt_server_thread, &args6) == 0);
    usleep(80000);

    cwist_http3_client *client = cwist_http3_client_create();
    assert(client != NULL);
    cwist_http3_client_set_insecure(client, 1);
    assert(cwist_http3_client_set_server(client, "127.0.0.1", ntohs(addr.sin_port)) == 0);
    cwist_http3_client_set_timeout_ms(client, 5000);
    cwist_http3_client_set_conn_timeout_ms(client, 5000);

    cwist_webtransport_client_session *wt_sess = NULL;
    err = cwist_http3_client_webtransport_connect(client, "/wt", NULL, &wt_sess);
    assert(err.error.err_i16 == 0 && wt_sess != NULL);
    for (int i = 0; i < 10; i++) cwist_webtransport_client_poll(client, 20);
    assert(atomic_load(&g_srv_wt_ip_ok) == 1);
    /* Exactly 2 notifications (1 bidi + 1 uni), not 4 (no duplicate handle). */
    assert(atomic_load(&g_srv_wt_stream_notifies) == 2);
    assert(atomic_load(&g_srv_wt_post_close_refused) == 2);

    cwist_webtransport_client_close(wt_sess, 0, NULL);
    for (int i = 0; i < 5; i++) cwist_webtransport_client_poll(client, 20);
    cwist_http3_client_destroy(client);

    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    assert(pthread_join(tid, NULL) == 0);
    cwist_http3_destroy_context(ctx);
    close(udp_fd);
    printf("[PASS] Server-opened WebTransport streams notify once and invalidate on close (#1910).\n");
#endif

    printf("All WebTransport infrastructure tests passed!\n");
    return 0;
}
