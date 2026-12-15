/**
 * @file test_stream_socket.c
 * @brief Producer streams on the socket servers (#1552).
 *
 * cwist_http_response_stream_begin/write/end used to work only through the
 * in-memory and streaming dispatchers. On the HTTP/1 socket servers (classic
 * pool and C1M reactor), plain and TLS, the head announced
 * Transfer-Encoding: chunked but the body came from res->body, which
 * stream_begin() had emptied: no chunk and no terminator went out, so the
 * next pipelined response was read as chunk data.
 *
 * For each of classic/C1M x plain/TLS this pipelines three requests on one
 * keep-alive connection: an explicitly ended stream, a stream the handler
 * leaves open (finalized by the server), and a plain response, and checks
 * the exact bytes of all three messages.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/shutdown.h>
#include <arpa/inet.h>
#include <assert.h>
#include <limits.h>
#include <netinet/in.h>
#include <openssl/ssl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static char g_dir[PATH_MAX];
static char g_cert[PATH_MAX];
static char g_key[PATH_MAX];

static void stream_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    assert(cwist_http_response_stream_begin(res) == 0);
    assert(cwist_http_response_stream_write(res, "hello", 5) == 0);
    assert(cwist_http_response_stream_write(res, " world", 6) == 0);
    assert(cwist_http_response_stream_end(res) == 0);
}

static void unended_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    assert(cwist_http_response_stream_begin(res) == 0);
    assert(cwist_http_response_stream_write(res, "open", 4) == 0);
}

/* #1590: chunks reach the client while the handler is still running. The
 * handler writes "first", then waits (up to 3 s) for the client to say it
 * has seen it before writing "second". */
static atomic_int g_live_seen;

static void live_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    assert(cwist_http_response_stream_begin(res) == 0);
    assert(cwist_http_response_stream_write(res, "first", 5) == 0);
    for (int i = 0; i < 300 && !atomic_load(&g_live_seen); i++) {
        struct timespec delay = {.tv_nsec = 10 * 1000000L};
        nanosleep(&delay, NULL);
    }
    assert(cwist_http_response_stream_write(res, "second", 6) == 0);
    assert(cwist_http_response_stream_end(res) == 0);
}

static void plain_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, "plain");
}

typedef struct {
    cwist_app *app;
    int port;
    int c1m;
    int result;
} server_args_t;

static void *server_thread(void *arg) {
    server_args_t *args = arg;
    g_cwist_drain_timeout_sec = 1;
    args->result = cwist_app_listen_ex(args->app, args->port, 1, args->c1m);
    return NULL;
}

static int pick_free_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = 0};
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    int port = -1;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
        getsockname(fd, (struct sockaddr *)&addr, &len) == 0)
        port = ntohs(addr.sin_port);
    close(fd);
    assert(port > 0);
    return port;
}

static int connect_port(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

static void wait_for_port(int port) {
    for (int i = 0; i < 300; i++) {
        int fd = connect_port(port);
        if (fd >= 0) {
            close(fd);
            return;
        }
        usleep(10000);
    }
    assert(!"server did not start listening");
}

static const char k_requests[] = "GET /stream HTTP/1.1\r\nHost: localhost\r\n\r\n"
                                 "GET /unended HTTP/1.1\r\nHost: localhost\r\n\r\n"
                                 "GET /plain HTTP/1.1\r\nHost: localhost\r\n\r\n";

/* Check one chunked message at *cursor and advance past it. */
static void expect_chunked(const char **cursor, const char *body, const char *label) {
    const char *msg = *cursor;
    if (strncmp(msg, "HTTP/1.1 200", 12) != 0) {
        fprintf(stderr, "%s: no status line at:\n%s\n", label, msg);
        assert(0);
    }
    const char *end = strstr(msg, "\r\n\r\n");
    assert(end != NULL);
    char head[2048];
    size_t head_len = (size_t)(end - msg);
    assert(head_len < sizeof(head));
    memcpy(head, msg, head_len);
    head[head_len] = '\0';
    assert(strstr(head, "Transfer-Encoding: chunked") != NULL);
    assert(strstr(head, "Content-Length") == NULL);
    const char *b = end + 4;
    if (strncmp(b, body, strlen(body)) != 0) {
        fprintf(stderr, "%s: body mismatch, got:\n%s\n", label, b);
        assert(0);
    }
    *cursor = b + strlen(body);
}

static void check_responses(const char *buf) {
    const char *cursor = buf;
    expect_chunked(&cursor, "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n", "/stream");
    expect_chunked(&cursor, "4\r\nopen\r\n0\r\n\r\n", "/unended");
    if (strncmp(cursor, "HTTP/1.1 200", 12) != 0) {
        fprintf(stderr, "/plain: desynchronized, got:\n%s\n", cursor);
        assert(0);
    }
    const char *end = strstr(cursor, "\r\n\r\n");
    assert(end != NULL);
    assert(strstr(cursor, "Content-Length: 5\r\n") != NULL);
    assert(strcmp(end + 4, "plain") == 0);
}

static bool all_received(const char *buf) {
    const char *plain = strstr(buf, "\r\n\r\nplain");
    return plain && plain[9] == '\0';
}

static void run_plain(int port) {
    int fd = connect_port(port);
    assert(fd >= 0);
    assert(send(fd, k_requests, sizeof(k_requests) - 1, 0) == (ssize_t)(sizeof(k_requests) - 1));
    char buf[8192];
    size_t total = 0;
    while (total < sizeof(buf) - 1) {
        ssize_t n = recv(fd, buf + total, sizeof(buf) - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
        buf[total] = '\0';
        if (all_received(buf)) break;
    }
    buf[total] = '\0';
    close(fd);
    check_responses(buf);
}

static void run_live(int port) {
    atomic_store(&g_live_seen, 0);
    int fd = connect_port(port);
    assert(fd >= 0);
    struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    static const char req[] = "GET /live HTTP/1.1\r\nHost: localhost\r\n\r\n";
    assert(send(fd, req, sizeof(req) - 1, 0) == (ssize_t)(sizeof(req) - 1));
    char buf[4096];
    size_t total = 0;
    buf[0] = '\0';
    while (total < sizeof(buf) - 1 && !strstr(buf, "5\r\nfirst\r\n")) {
        ssize_t n = recv(fd, buf + total, sizeof(buf) - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
        buf[total] = '\0';
    }
    buf[total] = '\0';
    /* Before the fix the head and "first" sat in stream_buf until the
     * handler returned, three seconds later. */
    assert(strstr(buf, "5\r\nfirst\r\n") != NULL);
    atomic_store(&g_live_seen, 1);
    while (total < sizeof(buf) - 1 && !strstr(buf, "0\r\n\r\n")) {
        ssize_t n = recv(fd, buf + total, sizeof(buf) - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
        buf[total] = '\0';
    }
    close(fd);
    const char *cursor = buf;
    expect_chunked(&cursor, "5\r\nfirst\r\n6\r\nsecond\r\n0\r\n\r\n", "/live");
}

static void run_tls(int port) {
    SSL_CTX *cctx = SSL_CTX_new(TLS_client_method());
    assert(cctx != NULL);
    SSL_CTX_set_verify(cctx, SSL_VERIFY_NONE, NULL);
    int fd = connect_port(port);
    assert(fd >= 0);
    SSL *ssl = SSL_new(cctx);
    assert(ssl != NULL);
    assert(SSL_set_fd(ssl, fd) == 1);
    assert(SSL_connect(ssl) == 1);
    assert(SSL_write(ssl, k_requests, (int)(sizeof(k_requests) - 1)) ==
           (int)(sizeof(k_requests) - 1));
    char buf[8192];
    size_t total = 0;
    while (total < sizeof(buf) - 1) {
        int n = SSL_read(ssl, buf + total, (int)(sizeof(buf) - 1 - total));
        if (n <= 0) break;
        total += (size_t)n;
        buf[total] = '\0';
        if (all_received(buf)) break;
    }
    buf[total] = '\0';
    SSL_shutdown(ssl);
    SSL_free(ssl);
    close(fd);
    SSL_CTX_free(cctx);
    check_responses(buf);
}

/* #1590 item 1 over TLS: the same live check through the SSL object. Before
 * the TLS sink the chunks sat in stream_buf until the handler returned. */
static void run_live_tls(int port) {
    atomic_store(&g_live_seen, 0);
    SSL_CTX *cctx = SSL_CTX_new(TLS_client_method());
    assert(cctx != NULL);
    SSL_CTX_set_verify(cctx, SSL_VERIFY_NONE, NULL);
    int fd = connect_port(port);
    assert(fd >= 0);
    struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    SSL *ssl = SSL_new(cctx);
    assert(ssl != NULL);
    assert(SSL_set_fd(ssl, fd) == 1);
    assert(SSL_connect(ssl) == 1);
    static const char req[] = "GET /live HTTP/1.1\r\nHost: localhost\r\n\r\n";
    assert(SSL_write(ssl, req, (int)(sizeof(req) - 1)) == (int)(sizeof(req) - 1));
    char buf[4096];
    size_t total = 0;
    buf[0] = '\0';
    while (total < sizeof(buf) - 1 && !strstr(buf, "5\r\nfirst\r\n")) {
        int n = SSL_read(ssl, buf + total, (int)(sizeof(buf) - 1 - total));
        if (n <= 0) break;
        total += (size_t)n;
        buf[total] = '\0';
    }
    assert(strstr(buf, "5\r\nfirst\r\n") != NULL);
    atomic_store(&g_live_seen, 1);
    while (total < sizeof(buf) - 1 && !strstr(buf, "0\r\n\r\n")) {
        int n = SSL_read(ssl, buf + total, (int)(sizeof(buf) - 1 - total));
        if (n <= 0) break;
        total += (size_t)n;
        buf[total] = '\0';
    }
    SSL_shutdown(ssl);
    SSL_free(ssl);
    close(fd);
    SSL_CTX_free(cctx);
    const char *cursor = buf;
    expect_chunked(&cursor, "5\r\nfirst\r\n6\r\nsecond\r\n0\r\n\r\n", "/live");
}

static void run_mode(int c1m, bool tls) {
    printf("Testing producer stream over %s %s...\n", c1m ? "C1M" : "classic",
           tls ? "HTTPS" : "HTTP");
    int port = pick_free_port();
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    if (tls) {
        cwist_error_t err = cwist_app_use_https(app, g_cert, g_key);
        assert(cwist_error_is_ok(&err));
    }
    cwist_app_get(app, "/stream", stream_handler);
    cwist_app_get(app, "/unended", unended_handler);
    cwist_app_get(app, "/plain", plain_handler);
    cwist_app_get(app, "/live", live_handler);

    server_args_t args = {.app = app, .port = port, .c1m = c1m, .result = -1};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, server_thread, &args) == 0);
    wait_for_port(port);
    if (tls) {
        run_tls(port);
        run_live_tls(port);
    } else {
        run_plain(port);
        run_live(port);
    }
    cwist_shutdown_request();
    pthread_join(tid, NULL);
    assert(args.result == 0);
    cwist_app_destroy(app);
    cwist_shutdown_reset();
    printf("[PASS] %s %s\n", c1m ? "C1M" : "classic", tls ? "HTTPS" : "HTTP");
}

static void make_cert(void) {
    char template[] = "/tmp/cwist_stream_socket_XXXXXX";
    char *tmp = mkdtemp(template);
    assert(tmp != NULL);
    int n = snprintf(g_dir, sizeof(g_dir), "%s", tmp);
    assert(n > 0 && (size_t)n < sizeof(g_dir));
    n = snprintf(g_cert, sizeof(g_cert), "%s/c.crt", g_dir);
    assert(n > 0 && (size_t)n < sizeof(g_cert));
    n = snprintf(g_key, sizeof(g_key), "%s/c.key", g_dir);
    assert(n > 0 && (size_t)n < sizeof(g_key));
    char cmd[3 * PATH_MAX];
    n = snprintf(cmd, sizeof(cmd),
             "openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes "
             "-keyout %s -out %s -days 1 -sha256 -subj /CN=localhost >/dev/null 2>&1",
             g_key, g_cert);
    assert(n > 0 && (size_t)n < sizeof(cmd));
    assert(system(cmd) == 0);
}

static void remove_cert(void) {
    char cmd[PATH_MAX + 32];
    int n = snprintf(cmd, sizeof(cmd), "rm -rf -- %s", g_dir);
    assert(n > 0 && (size_t)n < sizeof(cmd));
    assert(system(cmd) == 0);
}

int main(void) {
    make_cert();
    run_mode(0, false);
    run_mode(1, false);
    run_mode(0, true);
    run_mode(1, true);
    remove_cert();
    printf("All stream socket tests passed.\n");
    return 0;
}
