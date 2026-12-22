/**
 * Regression tests for Wave 5 HTTP/1.1, async, and pool fixes
 * (#1714, #1715, #1716, #1717, #1729).
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/core/mem/alloc.h>
#include <cwist/net/http/async.h>
#include <cwist/net/http/http.h>
#include <cwist/net/http/writer_fast.h>
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/shutdown.h>
#include <cwist/sys/io/reactor.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

extern cwist_async_action_t cwist_app_http_handler_async(int, cwist_http_async_conn_t *);

static char g_file_path[] = "/tmp/cwist_wave5_file_XXXXXX";
static _Atomic int g_ptr_cleanup_calls = 0;

static void ptr_cleanup(const void *ptr, size_t len, void *ctx) {
    (void)len;
    (void)ctx;
    free((void *)ptr);
    atomic_fetch_add(&g_ptr_cleanup_calls, 1);
}

static void noop_conn_handler(int fd, void *ctx) {
    (void)ctx;
    if (fd >= 0) close(fd);
}

static void test_coalesce_append_overflow(void) {
    cwist_http_async_conn_t conn;
    memset(&conn, 0, sizeof(conn));
    assert(cwist_http_coalesce_append(&conn, "hi", 2) == 0);
    assert(conn.olen == 2);
    assert(cwist_http_coalesce_append(&conn, "x", SIZE_MAX) == -1);
    assert(cwist_http_coalesce_append(&conn, "x", SIZE_MAX - 1) == -1);
    assert(conn.olen == 2);
    free(conn.obuf);
    printf("PASS: test_coalesce_append_overflow\n");
}

static int failing_sink(void *ctx, const char *buf, size_t len) {
    (void)ctx;
    (void)buf;
    (void)len;
    return -1;
}

static void test_stream_write_end_errors(void) {
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    res->stream_sink = failing_sink;
    assert(cwist_http_response_stream_begin(res) == 0);
    assert(cwist_http_response_stream_write(res, "hello", 5) == -1);
    assert(res->stream_failed);
    cwist_http_response_destroy(res);

    res = cwist_http_response_create();
    assert(res != NULL);
    res->status_code = CWIST_HTTP_NO_CONTENT;
    res->stream_sink = failing_sink;
    assert(cwist_http_response_stream_begin(res) == 0);
    assert(cwist_http_response_stream_write(res, "x", 1) == -1);
    assert(res->stream_failed);
    assert(cwist_http_response_stream_end(res) == -1);
    assert(res->stream_failed);
    cwist_http_response_destroy(res);
    printf("PASS: test_stream_write_end_errors\n");
}

static void test_send_file_cloexec(void) {
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    res->endpoint_opts = CWIST_ENDPOINT_FILE;
    size_t sz = 0;
    cwist_error_t err = cwist_http_response_send_file(res, g_file_path, "text/plain", &sz);
    assert(err.error.err_i16 == 0);
    assert(res->use_file_stream);
    assert(res->file_stream_fd >= 0);
    int fd_flags = fcntl(res->file_stream_fd, F_GETFD);
    assert(fd_flags >= 0 && (fd_flags & FD_CLOEXEC) != 0);
    cwist_http_response_destroy(res);
    printf("PASS: test_send_file_cloexec\n");
}

static void test_submit_async_stopped_closes_fd(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(!cwist_http_pool_submit_async(sv[0], cwist_app_http_handler_async, NULL));
    assert(fcntl(sv[0], F_GETFD) == -1 && errno == EBADF);
    close(sv[1]);
    printf("PASS: test_submit_async_stopped_closes_fd\n");
}

static void test_server_loop_no_fallthrough(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    atomic_store(&g_cwist_running, false);

    cwist_server_config cfg = {0};
    cfg.use_forking = true;
    cwist_error_t err = cwist_http_server_loop(listener, &cfg, noop_conn_handler, NULL);
    assert(err.error.err_i16 == 0);

    cfg = (cwist_server_config){0};
    cfg.use_epoll = true;
    err = cwist_http_server_loop(listener, &cfg, noop_conn_handler, NULL);
    assert(err.error.err_i16 == 0);

    cfg = (cwist_server_config){0};
    err = cwist_http_server_loop(listener, &cfg, noop_conn_handler, NULL);
    assert(err.error.err_i16 == 0);

    close(listener);
    atomic_store(&g_cwist_running, true);
    printf("PASS: test_server_loop_no_fallthrough\n");
}

static void test_header_overflow_clears_keep_alive(void) {
    /* Part 1 (#1927): >8 KiB headers (16 KiB) now serialize on the heap in the
     * async path instead of silently stripping security headers with a bare 500. */
    {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        int fl = fcntl(sv[0], F_GETFL, 0);
        fcntl(sv[0], F_SETFL, fl | O_NONBLOCK);
        int bufsize = 65536;
        setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &bufsize, sizeof(bufsize));
        setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &bufsize, sizeof(bufsize));

        cwist_http_async_conn_t conn;
        memset(&conn, 0, sizeof(conn));
        conn.fd = sv[0];

        cwist_http_response *res = cwist_http_response_create();
        assert(res != NULL);
        res->keep_alive = true;
        char big[4096];
        memset(big, 'a', sizeof(big) - 1);
        big[sizeof(big) - 1] = '\0';
        for (int i = 0; i < 4; i++) {
            char name[32];
            snprintf(name, sizeof(name), "X-Big-%d", i);
            cwist_error_t herr = cwist_http_header_add(&res->headers, name, big);
            cwist_error_dispose(&herr);
        }
        cwist_error_t csp = cwist_http_header_add(&res->headers, "Content-Security-Policy",
                                                  "default-src 'self'");
        cwist_error_dispose(&csp);
        cwist_sstring_assign(res->body, "ok");

        cwist_async_send_status_t st =
            cwist_http_send_response_async(sv[0], res, &conn, true, false);
        assert(st == CWIST_ASYNC_SEND_KEEPALIVE);
        assert(res->keep_alive);
        close(sv[0]);

        char *wire = cwist_alloc(32768);
        assert(wire != NULL);
        size_t used = 0;
        ssize_t n;
        while ((n = read(sv[1], wire + used, 32767 - used)) > 0) used += (size_t)n;
        wire[used] = '\0';
        assert(strncmp(wire, "HTTP/1.1 200 ", 13) == 0);
        assert(strstr(wire, "Content-Security-Policy: default-src 'self'\r\n") != NULL);
        assert(used >= 6 && memcmp(wire + used - 6, "\r\n\r\nok", 6) == 0);

        cwist_free(wire);
        cwist_http_response_destroy(res);
        cwist_free(conn.obuf);
        cwist_free(conn.rbuf);
        close(sv[1]);
    }

    /* Part 2 (#1927): >256 KiB header overflow forces 500, clears keep_alive,
     * and strips the original body so it is never sent without its headers. */
    {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        int fl = fcntl(sv[0], F_GETFL, 0);
        fcntl(sv[0], F_SETFL, fl | O_NONBLOCK);

        cwist_http_async_conn_t conn;
        memset(&conn, 0, sizeof(conn));
        conn.fd = sv[0];

        cwist_http_response *res = cwist_http_response_create();
        assert(res != NULL);
        res->keep_alive = true;
        char big[4096];
        memset(big, 'b', sizeof(big) - 1);
        big[sizeof(big) - 1] = '\0';
        for (int i = 0; i < 70; i++) {
            char name[32];
            snprintf(name, sizeof(name), "X-Huge-%d", i);
            cwist_error_t herr = cwist_http_header_add(&res->headers, name, big);
            cwist_error_dispose(&herr);
        }
        cwist_sstring_assign(res->body, "secret-body-must-not-leak");

        cwist_async_send_status_t st =
            cwist_http_send_response_async(sv[0], res, &conn, true, false);
        assert(st == CWIST_ASYNC_SEND_CLOSE);
        assert(!res->keep_alive);
        close(sv[0]);

        char wire[1024];
        size_t used = 0;
        ssize_t n;
        while ((n = read(sv[1], wire + used, sizeof(wire) - 1 - used)) > 0) used += (size_t)n;
        wire[used] = '\0';
        assert(strncmp(wire, "HTTP/1.1 500 Internal Server Error\r\n", 36) == 0);
        assert(strstr(wire, "Content-Length: 0\r\n") != NULL);
        assert(strstr(wire, "secret-body") == NULL);

        cwist_http_response_destroy(res);
        cwist_free(conn.obuf);
        cwist_free(conn.rbuf);
        close(sv[1]);
    }
    printf("PASS: test_header_overflow_clears_keep_alive\n");
}

static void coalesced_file_handler(cwist_http_request *req, cwist_http_response *res) {
    if (req->path && req->path->data && strcmp(req->path->data, "/first") == 0) {
        size_t big_len = 256 * 1024;
        char *big = malloc(big_len);
        assert(big != NULL);
        memset(big, 'F', big_len);
        cwist_sstring_assign_len(res->body, big, big_len);
        free(big);
        return;
    }
    res->endpoint_opts = CWIST_ENDPOINT_FILE;
    cwist_error_t err = cwist_http_response_send_file(res, g_file_path, "text/plain", NULL);
    assert(err.error.err_i16 == 0);
}

static void test_coalesced_file_stream_e2e(void) {
    setenv("CWIST_WORKERS", "1", 1);
    setenv("CWIST_WORKER_THREADS", "1", 1);
    setenv("CWIST_C1M_MODE", "1", 1);
    atomic_store(&g_cwist_running, true);

    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    cwist_app_get(app, "/first", coalesced_file_handler);
    cwist_app_get(app, "/file", coalesced_file_handler);
    assert(cwist_http_pool_init() == 0);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    int bufopt = 4096;
    setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &bufopt, sizeof(bufopt));
    setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &bufopt, sizeof(bufopt));

    const char reqs[] =
        "GET /first HTTP/1.1\r\nHost: h\r\n\r\n"
        "GET /file HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n";
    assert(write(sv[1], reqs, sizeof(reqs) - 1) == (ssize_t)(sizeof(reqs) - 1));
    assert(cwist_http_pool_submit_async(sv[0], cwist_app_http_handler_async, app));

    size_t cap = 512 * 1024;
    char *buf = malloc(cap);
    assert(buf != NULL);
    size_t used = 0;
    for (;;) {
        struct pollfd pfd = {.fd = sv[1], .events = POLLIN};
        int pr = poll(&pfd, 1, 10000);
        assert(pr > 0);
        ssize_t n = recv(sv[1], buf + used, cap - 1 - used, 0);
        if (n <= 0) break;
        used += (size_t)n;
        if (used >= cap - 1) break;
    }
    buf[used] = '\0';

    /* Must contain TWO complete HTTP/1.1 responses, with /file headers before body. */
    char *r1 = strstr(buf, "HTTP/1.1 200 ");
    assert(r1 != NULL);
    char *r2 = strstr(r1 + 13, "HTTP/1.1 200 ");
    assert(r2 != NULL);
    char *r2_hdr_end = strstr(r2, "\r\n\r\n");
    assert(r2_hdr_end != NULL);
    assert(strstr(r2, "Content-Type: text/plain") != NULL &&
           strstr(r2, "Content-Type: text/plain") < r2_hdr_end);
    assert(strcmp(r2_hdr_end + 4, "WAVE5-FILE-PAYLOAD") == 0);

    free(buf);
    close(sv[1]);
    atomic_store(&g_cwist_running, false);
    cwist_http_pool_destroy();
    cwist_app_destroy(app);
    atomic_store(&g_cwist_running, true);
    printf("PASS: test_coalesced_file_stream_e2e\n");
}

static void defer_stale_handler(cwist_http_request *req, cwist_http_response *res) {
    int fd = open(g_file_path, O_RDONLY);
    assert(fd >= 0);
    res->use_file_stream = true;
    res->file_stream_fd = fd;
    res->file_stream_len = 18;
    res->file_stream_auto_close = true;

    char *p = malloc(16);
    assert(p != NULL);
    memcpy(p, "stale-ptr-body!!", 16);
    res->is_ptr_body = true;
    res->ptr_body = p;
    res->ptr_body_len = 16;
    res->ptr_body_cleanup = ptr_cleanup;
    res->ptr_body_cleanup_ctx = NULL;

    cwist_error_t e1 = cwist_http_header_add(&res->headers, "Content-Type", "application/octet-stream");
    cwist_error_dispose(&e1);
    cwist_error_t e2 = cwist_http_header_add(&res->headers, "Content-Length", "9999");
    cwist_error_dispose(&e2);

    cwist_async *a = cwist_async_defer(req, res);
    assert(a != NULL);
    assert(cwist_async_respond(a, CWIST_HTTP_GATEWAY_TIMEOUT, "text/plain", "timed out", 9));
}

static void test_async_apply_result_clears_stale(void) {
    atomic_store(&g_ptr_cleanup_calls, 0);
    atomic_store(&g_cwist_running, true);

    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    cwist_app_get(app, "/defer", defer_stale_handler);
    assert(cwist_http_pool_init_mode(false) == 0);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    const char req[] = "GET /defer HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n";
    assert(write(sv[1], req, sizeof(req) - 1) == (ssize_t)(sizeof(req) - 1));
    cwist_http_pool_submit(sv[0], cwist_app_http_handler, app);

    char buf[4096];
    size_t used = 0;
    while (used < sizeof(buf) - 1) {
        struct pollfd pfd = {.fd = sv[1], .events = POLLIN};
        int pr = poll(&pfd, 1, 5000);
        assert(pr > 0);
        ssize_t n = recv(sv[1], buf + used, sizeof(buf) - 1 - used, 0);
        if (n <= 0) break;
        used += (size_t)n;
    }
    buf[used] = '\0';
    close(sv[1]);

    assert(strncmp(buf, "HTTP/1.1 504 ", 13) == 0);
    assert(strstr(buf, "Content-Type: text/plain\r\n") != NULL);
    assert(strstr(buf, "application/octet-stream") == NULL);
    assert(strstr(buf, "Content-Length: 9\r\n") != NULL);
    assert(strstr(buf, "Content-Length: 9999") == NULL);
    char *body = strstr(buf, "\r\n\r\n");
    assert(body != NULL && strcmp(body + 4, "timed out") == 0);
    assert(atomic_load(&g_ptr_cleanup_calls) == 1);

    cwist_http_pool_destroy();
    cwist_app_destroy(app);
    printf("PASS: test_async_apply_result_clears_stale\n");
}

/* #1911 Finding 1: cwist_http_file_begin() with defer==true must never close
 * client_fd or free conn on error (dup failure / write error); the caller owns
 * teardown after CWIST_ASYNC_SEND_CLOSE. */
static void test_file_begin_defer_error_no_uaf(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    int fl = fcntl(sv[0], F_GETFL, 0);
    fcntl(sv[0], F_SETFL, fl | O_NONBLOCK);

    cwist_http_async_conn_t *conn = cwist_alloc(sizeof(*conn));
    assert(conn != NULL);
    memset(conn, 0, sizeof(*conn));
    conn->fd = sv[0];
    conn->obuf = cwist_alloc(64);
    assert(conn->obuf != NULL);
    conn->ocap = 64;

    /* Case A: bad file_stream_fd triggers dup() failure after headers write. */
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    res->use_file_stream = true;
    res->file_stream_fd = 999999; /* invalid fd -> dup() returns EBADF */
    res->file_stream_len = 128;
    res->file_stream_offset = 0;
    res->file_stream_auto_close = true;

    cwist_async_send_status_t st =
        cwist_http_send_response_coalesced(sv[0], res, conn, true, false);
    assert(st == CWIST_ASYNC_SEND_CLOSE);
    /* Caller still owns sv[0] and conn: fd must still be open and conn readable. */
    assert(fcntl(sv[0], F_GETFD) != -1);
    assert(conn->olen == 0);
    cwist_http_response_destroy(res);

    /* Case B: closed peer triggers CWIST_WRITE_ERR on header write. */
    close(sv[1]);
    res = cwist_http_response_create();
    assert(res != NULL);
    int bfd = open(g_file_path, O_RDONLY);
    assert(bfd >= 0);
    res->use_file_stream = true;
    res->file_stream_fd = bfd;
    res->file_stream_len = 18;
    res->file_stream_offset = 0;
    res->file_stream_auto_close = true;
    st = cwist_http_send_response_coalesced(sv[0], res, conn, true, false);
    assert(st == CWIST_ASYNC_SEND_CLOSE);
    assert(fcntl(sv[0], F_GETFD) != -1);
    assert(conn->olen == 0);
    cwist_http_response_destroy(res);

    cwist_free(conn->obuf);
    cwist_free(conn->rbuf);
    cwist_free(conn);
    close(sv[0]);
    printf("PASS: test_file_begin_defer_error_no_uaf\n");
}

/* #1927 Finding 1: when http_park_streamed_body() fails (e.g. rearm fails),
 * ptr_body_cleanup must NOT run before the fallback deep-copy memcpy(); the
 * caller's release runs cleanup exactly once. */
static atomic_int g_r10_ptr_cleanup_calls = 0;
static void r10_poison_ptr_cleanup(const void *ptr, size_t len, void *ctx) {
    (void)ctx;
    atomic_fetch_add(&g_r10_ptr_cleanup_calls, 1);
    memset((void *)ptr, 0xFE, len);
    cwist_free((void *)ptr);
}

static void test_ptr_body_park_failure_no_uaf(void) {
    atomic_store(&g_r10_ptr_cleanup_calls, 0);
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    int fl = fcntl(sv[0], F_GETFL, 0);
    fcntl(sv[0], F_SETFL, fl | O_NONBLOCK);
    int small = 4096;
    setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
    setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));

    /* Fill socket send buffer so speculative write returns CWIST_WRITE_PENDING. */
    char fill[4096];
    memset(fill, 'z', sizeof(fill));
    while (send(sv[0], fill, sizeof(fill), MSG_DONTWAIT | MSG_NOSIGNAL) > 0) {}

    cwist_http_async_conn_t conn;
    memset(&conn, 0, sizeof(conn));
    conn.fd = sv[0];
    conn.reactor = NULL; /* forces http_parked_rearm() to fail inside http_park_streamed_body() */

    size_t body_len = 32768;
    char *body = cwist_alloc(body_len);
    assert(body != NULL);
    memset(body, 'A', body_len);

    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    res->is_ptr_body = true;
    res->ptr_body = body;
    res->ptr_body_len = body_len;
    res->ptr_body_cleanup = r10_poison_ptr_cleanup;
    res->ptr_body_cleanup_ctx = NULL;

    cwist_async_send_status_t st =
        cwist_http_send_response_async(sv[0], res, &conn, true, false);
    assert(st == CWIST_ASYNC_SEND_CLOSE);
    assert(atomic_load(&g_r10_ptr_cleanup_calls) == 1);
    cwist_http_response_destroy(res);
    assert(atomic_load(&g_r10_ptr_cleanup_calls) == 1);
    close(sv[0]);
    close(sv[1]);
    printf("PASS: test_ptr_body_park_failure_no_uaf\n");
}

/* #1927 Finding 2: a single stalled peer sending Expect: 100-continue or
 * >256 KiB of pipelined responses must not block a 1-worker C1M reactor. */
static void stalled_dos_handler(cwist_http_request *req, cwist_http_response *res) {
    if (req->path && req->path->data && strcmp(req->path->data, "/big") == 0) {
        size_t sz = 64 * 1024;
        char *buf = cwist_alloc(sz + 1);
        assert(buf != NULL);
        memset(buf, 'X', sz);
        buf[sz] = '\0';
        cwist_sstring_adopt_len(res->body, buf, sz);
        return;
    }
    cwist_sstring_assign(res->body, "pong");
}

static void test_c1m_stalled_peer_no_reactor_stall(void) {
    atomic_store(&g_cwist_running, true);
    setenv("CWIST_WORKER_THREADS", "1", 1);

    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    cwist_app_get(app, "/big", stalled_dos_handler);
    cwist_app_get(app, "/ping", stalled_dos_handler);
    cwist_app_post(app, "/ping", stalled_dos_handler);
    assert(cwist_http_pool_init_mode(true) == 0);

    int stall_sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, stall_sv) == 0);
    int small = 4096;
    setsockopt(stall_sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
    setsockopt(stall_sv[1], SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    assert(cwist_http_pool_submit_async(stall_sv[0], cwist_app_http_handler_async, app));

    /* Pipeline 8x /big (512 KiB > 256 KiB coalesce cap) + Expect: 100-continue,
     * and never read from stall_sv[1]. */
    char burst[4096];
    size_t blen = 0;
    for (int i = 0; i < 8; i++) {
        int n = snprintf(burst + blen, sizeof(burst) - blen,
                         "GET /big HTTP/1.1\r\nHost: h\r\n\r\n");
        assert(n > 0);
        blen += (size_t)n;
    }
    int cn = snprintf(burst + blen, sizeof(burst) - blen,
                      "POST /ping HTTP/1.1\r\nHost: h\r\nExpect: 100-continue\r\n"
                      "Content-Length: 10\r\n\r\n");
    assert(cn > 0);
    blen += (size_t)cn;
    assert(write(stall_sv[1], burst, blen) == (ssize_t)blen);

    /* Give the reactor a moment to hit the stalled client's zero window. */
    usleep(50000);

    /* Healthy client on the exact same 1-worker reactor must answer quickly. */
    int ok_sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, ok_sv) == 0);
    assert(cwist_http_pool_submit_async(ok_sv[0], cwist_app_http_handler_async, app));
    const char ping[] = "GET /ping HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n";
    assert(write(ok_sv[1], ping, sizeof(ping) - 1) == (ssize_t)(sizeof(ping) - 1));

    struct pollfd pfd = {.fd = ok_sv[1], .events = POLLIN};
    int pr = poll(&pfd, 1, 2000);
    assert(pr > 0 && (pfd.revents & POLLIN));
    char resp[512];
    ssize_t rn = recv(ok_sv[1], resp, sizeof(resp) - 1, 0);
    assert(rn > 0);
    resp[rn] = '\0';
    assert(strncmp(resp, "HTTP/1.1 200 ", 13) == 0);
    assert(strstr(resp, "\r\n\r\npong") != NULL);

    close(ok_sv[1]);
    close(stall_sv[1]);
    for (int i = 0; i < 200 && cwist_http_inflight_count() > 0; i++) {
        usleep(10000);
    }
    assert(cwist_http_inflight_count() == 0);
    atomic_store(&g_cwist_running, false);
    cwist_http_pool_destroy();
    cwist_app_destroy(app);
    atomic_store(&g_cwist_running, true);
    printf("PASS: test_c1m_stalled_peer_no_reactor_stall\n");
}

int main(void) {
    alarm(30);
    signal(SIGPIPE, SIG_IGN);

    int tfd = mkstemp(g_file_path);
    assert(tfd >= 0);
    const char payload[] = "WAVE5-FILE-PAYLOAD";
    assert(write(tfd, payload, sizeof(payload) - 1) == (ssize_t)(sizeof(payload) - 1));
    close(tfd);

    test_coalesce_append_overflow();
    test_stream_write_end_errors();
    test_send_file_cloexec();
    test_submit_async_stopped_closes_fd();
    test_server_loop_no_fallthrough();
    test_header_overflow_clears_keep_alive();
    test_coalesced_file_stream_e2e();
    test_async_apply_result_clears_stale();
    test_file_begin_defer_error_no_uaf();
    test_ptr_body_park_failure_no_uaf();
    test_c1m_stalled_peer_no_reactor_stall();

    unlink(g_file_path);
    printf("All Wave 5 HTTP regression tests passed!\n");
    return 0;
}
