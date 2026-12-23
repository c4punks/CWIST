#include <cwist/net/http/sse.h>
#include <cwist/net/http/https.h>
#ifdef CWIST_HTTP3
#include <cwist/net/http/http3.h>
#include <cwist/net/http/http3_client.h>
#endif
#include <cwist/sys/app/app.h>
#include <cwist/core/sstring/sstring.h>
#include <openssl/ssl.h>
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>

typedef struct {
    cwist_sse_stream_t *stream;
    atomic_int done;
} sse_sender;

static void *blocked_sender(void *arg) {
    sse_sender *sender = arg;
    char *payload = malloc(1024 * 1024 + 1);
    assert(payload != NULL);
    memset(payload, 'x', 1024 * 1024);
    payload[1024 * 1024] = '\0';
    while (cwist_sse_stream_send(sender->stream, "message", NULL, -1, payload).error.err_i16 == 0) {
    }
    free(payload);
    atomic_store(&sender->done, 1);
    return NULL;
}


/* --- Live streams through the real server (#1574, #1585) ---------------- */

#define SSE_TEST_PORT 19433

static void *late_sender(void *arg) {
    cwist_sse_stream_t *stream = arg;
    struct timespec delay = {.tv_nsec = 300 * 1000000L};
    nanosleep(&delay, NULL);
    (void)cwist_sse_stream_send(stream, "late", NULL, -1, "after-handler");
    cwist_sse_stream_close(stream);
    return NULL;
}

/* Keeps the stream past the handler, as a broadcaster would. HEAD gets a
 * stream that is already closed: its send fails and nothing is written. */
static void events_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)res;
    cwist_sse_stream_t *stream = cwist_sse_stream_open(req);
    if (!stream) return;
    if (req->method == CWIST_HTTP_HEAD) {
        if (cwist_sse_stream_send(stream, "head", NULL, -1, "must-not-appear").error.err_i16 == 0)
            fprintf(stderr, "HEAD stream accepted a send\n");
        cwist_sse_stream_close(stream);
        return;
    }
    pthread_t t;
    if (pthread_create(&t, NULL, late_sender, stream) != 0) {
        cwist_sse_stream_close(stream);
        return;
    }
    pthread_detach(t);
}

static void plain_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring_assign(res->body, "A-BODY");
}

static int sse_connect(void) {
    for (int attempt = 0; attempt < 50; attempt++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(fd >= 0);
        struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(SSE_TEST_PORT)};
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            struct timeval tv = {.tv_sec = 5};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            return fd;
        }
        close(fd);
        struct timespec delay = {.tv_nsec = 100 * 1000000L};
        nanosleep(&delay, NULL);
    }
    return -1;
}

/* Read until EOF (or the 5 s receive timeout) into buf. */
static size_t sse_read_all(int fd, char *buf, size_t cap) {
    size_t used = 0;
    while (used < cap - 1) {
        ssize_t n = recv(fd, buf + used, cap - 1 - used, 0);
        if (n <= 0) break;
        used += (size_t)n;
    }
    buf[used] = '\0';
    return used;
}

static void test_live_stream_server(void) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        setenv("CWIST_WORKERS", "1", 1);
        cwist_app *app = cwist_app_create();
        if (!app) _exit(1);
        cwist_app_get(app, "/a", plain_handler);
        cwist_app_get(app, "/events", events_handler);
        int rc = cwist_app_listen(app, SSE_TEST_PORT);
        cwist_app_destroy(app);
        _exit(rc == 0 ? 0 : 1);
    }

    /* 1. A pipelined response ahead of the stream goes out first, and the
     * stream keeps working after its handler returned: the server must not
     * close (and so free for reuse) the socket the stream holds. */
    int fd = sse_connect();
    assert(fd >= 0);
    const char *reqs = "GET /a HTTP/1.1\r\nHost: h\r\n\r\nGET /events HTTP/1.1\r\nHost: h\r\n\r\n";
    assert(send(fd, reqs, strlen(reqs), 0) == (ssize_t)strlen(reqs));
    char buf[8192];
    sse_read_all(fd, buf, sizeof(buf));
    close(fd);
    char *first = strstr(buf, "A-BODY");
    char *head = strstr(buf, "text/event-stream");
    assert(first != NULL && head != NULL && first < head);
    assert(strstr(buf, "event: late\ndata: after-handler\n\n") != NULL);

    /* 2. HEAD: the head only, no event bytes, then the connection closes. */
    fd = sse_connect();
    assert(fd >= 0);
    const char *head_req = "HEAD /events HTTP/1.1\r\nHost: h\r\n\r\n";
    assert(send(fd, head_req, strlen(head_req), 0) == (ssize_t)strlen(head_req));
    size_t got = sse_read_all(fd, buf, sizeof(buf));
    close(fd);
    char *end = strstr(buf, "\r\n\r\n");
    assert(strncmp(buf, "HTTP/1.1 200 ", 13) == 0);
    assert(strstr(buf, "text/event-stream") != NULL);
    assert(end != NULL && (size_t)(end + 4 - buf) == got);
    assert(strstr(buf, "must-not-appear") == NULL);

    kill(pid, SIGTERM);
    int status = 0;
    for (int i = 0; i < 50; i++) {
        if (waitpid(pid, &status, WNOHANG) == pid) return;
        struct timespec delay = {.tv_nsec = 100 * 1000000L};
        nanosleep(&delay, NULL);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
}

typedef struct {
    cwist_https_context *ctx;
    int fd;
    cwist_https_connection *conn;
    int ok;
} sse_tls_accept_args;

static void *sse_tls_accept_thread(void *arg) {
    sse_tls_accept_args *a = (sse_tls_accept_args *)arg;
    cwist_error_t err = cwist_https_accept(a->ctx, a->fd, &a->conn);
    a->ok = cwist_error_is_ok(&err) ? 1 : 0;
    cwist_error_dispose(&err);
    return NULL;
}

static void test_live_sse_over_https(void) {
    char dir[] = "/tmp/cwist-sse-tls-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char cert[256], key[256], cmd[1024];
    snprintf(cert, sizeof(cert), "%s/cert.pem", dir);
    snprintf(key, sizeof(key), "%s/key.pem", dir);
    snprintf(cmd, sizeof(cmd),
             "openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 2 "
             "-keyout %s -out %s -subj /CN=localhost >/dev/null 2>&1",
             key, cert);
    assert(system(cmd) == 0);

    cwist_https_context *hctx = NULL;
    cwist_error_t herr = cwist_https_init_context(&hctx, cert, key);
    assert(cwist_error_is_ok(&herr) && hctx != NULL);

    /* 1. Direct TLS live SSE over a socketpair (open, send, comment, close). */
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    sse_tls_accept_args a = {.ctx = hctx, .fd = pair[0], .conn = NULL, .ok = 0};
    pthread_t accept_tid;
    assert(pthread_create(&accept_tid, NULL, sse_tls_accept_thread, &a) == 0);

    SSL_CTX *cctx = SSL_CTX_new(TLS_client_method());
    assert(cctx != NULL);
    SSL *cssl = SSL_new(cctx);
    assert(cssl != NULL);
    SSL_set_fd(cssl, pair[1]);
    assert(SSL_connect(cssl) == 1);
    assert(pthread_join(accept_tid, NULL) == 0);
    assert(a.ok == 1 && a.conn != NULL);

    cwist_http_request *req = cwist_http_request_create();
    assert(req != NULL);
    req->client_fd = a.conn->fd;
    req->https_conn = a.conn;
    cwist_sse_stream_t *stream = cwist_sse_stream_open(req);
    assert(stream != NULL && req->upgraded && req->ws_async_handoff);
    assert(cwist_sse_stream_send(stream, "tls-msg", "99", 250, "encrypted").error.err_i16 == 0);
    assert(cwist_sse_stream_comment(stream, "tls-ping").error.err_i16 == 0);
    cwist_sse_stream_close(stream);
    cwist_http_request_destroy(req);

    char buf[4096];
    size_t used = 0;
    while (used < sizeof(buf) - 1) {
        int n = SSL_read(cssl, buf + used, (int)(sizeof(buf) - 1 - used));
        if (n <= 0) break;
        used += (size_t)n;
    }
    buf[used] = '\0';
    assert(strstr(buf, "HTTP/1.1 200 OK\r\n") != NULL);
    assert(strstr(buf, "Content-Type: text/event-stream; charset=utf-8\r\n") != NULL);
    assert(strstr(buf, "Connection: close\r\n") != NULL);
    assert(strstr(buf, "id: 99\nevent: tls-msg\nretry: 250\ndata: encrypted\n\n") != NULL);
    assert(strstr(buf, ": tls-ping\n\n") != NULL);
    SSL_free(cssl);
    close(pair[1]);

    /* 2. End-to-end live SSE over an HTTPS CWIST server (async late sender). */
    const int tls_port = SSE_TEST_PORT + 1;
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        setenv("CWIST_WORKERS", "1", 1);
        cwist_app *app = cwist_app_create();
        if (!app) _exit(1);
        cwist_error_t uerr = cwist_app_use_https(app, cert, key);
        if (!cwist_error_is_ok(&uerr)) _exit(2);
        cwist_app_get(app, "/events", events_handler);
        int rc = cwist_app_listen(app, tls_port);
        cwist_app_destroy(app);
        _exit(rc == 0 ? 0 : 1);
    }

    int cfd = -1;
    for (int attempt = 0; attempt < 50; attempt++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(fd >= 0);
        struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)tls_port)};
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            struct timeval tv = {.tv_sec = 5};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            cfd = fd;
            break;
        }
        close(fd);
        struct timespec delay = {.tv_nsec = 100 * 1000000L};
        nanosleep(&delay, NULL);
    }
    assert(cfd >= 0);

    cssl = SSL_new(cctx);
    assert(cssl != NULL);
    SSL_set_fd(cssl, cfd);
    assert(SSL_connect(cssl) == 1);
    const char *get_req = "GET /events HTTP/1.1\r\nHost: localhost\r\n\r\n";
    assert(SSL_write(cssl, get_req, (int)strlen(get_req)) == (int)strlen(get_req));
    used = 0;
    while (used < sizeof(buf) - 1) {
        int n = SSL_read(cssl, buf + used, (int)(sizeof(buf) - 1 - used));
        if (n <= 0) break;
        used += (size_t)n;
    }
    buf[used] = '\0';
    assert(strstr(buf, "text/event-stream") != NULL);
    assert(strstr(buf, "event: late\ndata: after-handler\n\n") != NULL);
    SSL_free(cssl);
    close(cfd);

    kill(pid, SIGTERM);
    int status = 0;
    bool reaped = false;
    for (int i = 0; i < 50; i++) {
        if (waitpid(pid, &status, WNOHANG) == pid) {
            reaped = true;
            break;
        }
        struct timespec delay = {.tv_nsec = 100 * 1000000L};
        nanosleep(&delay, NULL);
    }
    if (!reaped) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }

    SSL_CTX_free(cctx);
    cwist_https_destroy_context(hctx);
    unlink(cert);
    unlink(key);
    rmdir(dir);
}

#ifdef CWIST_HTTP3
static void *h3_sse_sender(void *arg) {
    cwist_sse_stream_t *stream = (cwist_sse_stream_t *)arg;
    struct timespec delay = {.tv_nsec = 40 * 1000000L};
    nanosleep(&delay, NULL);
    assert(cwist_sse_stream_send(stream, "h3-ev", "11", 300, "hello-h3").error.err_i16 == 0);
    assert(cwist_sse_stream_comment(stream, "h3-ping").error.err_i16 == 0);
    cwist_sse_stream_close(stream);
    return NULL;
}

static void h3_sse_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)res;
    cwist_sse_stream_t *stream = cwist_sse_stream_open(req);
    assert(stream != NULL && req->upgraded);
    if (req->method == CWIST_HTTP_HEAD) {
        assert(cwist_sse_stream_send(stream, "head", NULL, -1, "nope").error.err_i16 != 0);
        cwist_sse_stream_close(stream);
        return;
    }
    pthread_t pt;
    assert(pthread_create(&pt, NULL, h3_sse_sender, stream) == 0);
    pthread_detach(pt);
}

static void test_live_sse_over_http3(void) {
    const int h3_port = SSE_TEST_PORT + 2;
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        setenv("CWIST_WORKERS", "1", 1);
        cwist_app *app = cwist_app_create();
        if (!app) _exit(1);
        cwist_app_use_http3(app, true);
        cwist_app_get(app, "/events", h3_sse_handler);
        int rc = cwist_app_listen(app, h3_port);
        cwist_app_destroy(app);
        _exit(rc == 0 ? 0 : 1);
    }

    cwist_http_response *res = NULL;
    for (int attempt = 0; attempt < 50; attempt++) {
        cwist_http3_client *client = cwist_http3_client_create();
        assert(client != NULL);
        cwist_http3_client_set_insecure(client, 1);
        cwist_http3_client_set_server(client, "127.0.0.1", (uint16_t)h3_port);
        cwist_http3_client_set_timeout_ms(client, 3000);
        cwist_http3_client_set_conn_timeout_ms(client, 3000);
        cwist_error_t err =
            cwist_http3_client_request(client, "/events", CWIST_HTTP_GET, NULL, NULL, 0, &res);
        cwist_http3_client_destroy(client);
        if (cwist_error_is_ok(&err) && res) break;
        cwist_error_dispose(&err);
        if (res) {
            cwist_http_response_destroy(res);
            res = NULL;
        }
        struct timespec delay = {.tv_nsec = 100 * 1000000L};
        nanosleep(&delay, NULL);
    }
    assert(res != NULL);
    assert(res->status_code == CWIST_HTTP_OK);
    const char *ct = cwist_http_header_get(res->headers, "content-type");
    const char *cc = cwist_http_header_get(res->headers, "cache-control");
    assert(ct != NULL && strstr(ct, "text/event-stream") != NULL);
    assert(cc != NULL && strcmp(cc, "no-cache") == 0);
    assert(cwist_http_header_get(res->headers, "connection") == NULL);
    assert(cwist_http_header_get(res->headers, "transfer-encoding") == NULL);
    assert(res->body && res->body->data &&
           strcmp(res->body->data,
                  "id: 11\nevent: h3-ev\nretry: 300\ndata: hello-h3\n\n: h3-ping\n\n") == 0);
    cwist_http_response_destroy(res);

    /* HEAD over HTTP/3 SSE: 200 text/event-stream headers, empty body. */
    cwist_http3_client *client = cwist_http3_client_create();
    assert(client != NULL);
    cwist_http3_client_set_insecure(client, 1);
    cwist_http3_client_set_server(client, "127.0.0.1", (uint16_t)h3_port);
    cwist_http3_client_set_timeout_ms(client, 3000);
    cwist_http3_client_set_conn_timeout_ms(client, 3000);
    res = NULL;
    cwist_error_t herr =
        cwist_http3_client_request(client, "/events", CWIST_HTTP_HEAD, NULL, NULL, 0, &res);
    cwist_http3_client_destroy(client);
    assert(cwist_error_is_ok(&herr) && res != NULL);
    assert(res->status_code == CWIST_HTTP_OK);
    assert(cwist_http_header_get(res->headers, "content-type") != NULL);
    assert(!res->body || res->body->size == 0);
    cwist_http_response_destroy(res);

    kill(pid, SIGTERM);
    int status = 0;
    bool reaped = false;
    for (int i = 0; i < 50; i++) {
        if (waitpid(pid, &status, WNOHANG) == pid) {
            reaped = true;
            break;
        }
        struct timespec delay = {.tv_nsec = 100 * 1000000L};
        nanosleep(&delay, NULL);
    }
    if (!reaped) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }
}
#endif

int main(void) {
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    assert(cwist_sse_response_init(res).error.err_i16 == 0);
    assert(cwist_sse_response_event(res, "update", "42", 1500, "first\nsecond").error.err_i16 == 0);
    assert(cwist_sse_response_comment(res, "heartbeat").error.err_i16 == 0);
    assert(cwist_sse_response_event(res, "safe", NULL, -1, " leading\rhidden: no\r\nlast").error.err_i16 == 0);
    cwist_sse_event_t typed = CWIST_SSE_NAMED("typed", "payload");
    assert(cwist_sse_response_write(res, &typed).error.err_i16 == 0);
    assert(strcmp(cwist_http_header_get(res->headers, "Content-Type"),
                  "text/event-stream; charset=utf-8") == 0);
    assert(
        strcmp(
            res->body->data,
            "id: 42\nevent: update\nretry: 1500\ndata: first\ndata: second\n\n: heartbeat\n\n"
            "event: safe\ndata:  leading\ndata: hidden: no\ndata: last\n\n"
            "event: typed\ndata: payload\n\n") ==
        0);
    cwist_http_response_destroy(res);

    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    cwist_http_request *req = cwist_http_request_create();
    req->client_fd = pair[0];
    cwist_sse_stream_t *stream = cwist_sse_stream_open(req);
    assert(stream != NULL && req->upgraded);
    assert(cwist_sse_stream_send(stream, "message", "7", -1, "ok").error.err_i16 == 0);
    char received[512] = {0};
    ssize_t n = read(pair[1], received, sizeof(received) - 1);
    assert(n > 0);
    assert(strstr(received, "Content-Type: text/event-stream") != NULL);
    assert(strstr(received, "Connection: close\r\n") != NULL);
    assert(strstr(received, "Connection: keep-alive") == NULL);
    assert(strstr(received, "id: 7\nevent: message\ndata: ok\n\n") != NULL);
    cwist_sse_event_t live_event = CWIST_SSE_EVENT("typed payload");
    assert(cwist_sse_stream_write(stream, &live_event).error.err_i16 == 0);
    assert(cwist_sse_stream_comment(stream, "keepalive").error.err_i16 == 0);
    /* The stream owns its socket (#1574): close() releases pair[0]. */
    cwist_sse_stream_close(stream);
    cwist_http_request_destroy(req);
    close(pair[1]);

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    req = cwist_http_request_create();
    req->client_fd = pair[0];
    stream = cwist_sse_stream_open(req);
    assert(stream != NULL);
    sse_sender sender = {.stream = stream};
    atomic_init(&sender.done, 0);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, blocked_sender, &sender) == 0);
    struct timespec delay = {.tv_nsec = 10000000};
    nanosleep(&delay, NULL);
    cwist_sse_stream_close(stream);
    assert(pthread_join(thread, NULL) == 0);
    assert(atomic_load(&sender.done));
    cwist_http_request_destroy(req);
    close(pair[1]);
    /* #956 / #1875: live streams still refuse unestablished TLS, HTTP/2 (including
     * ALPN h2 over TLS), and HTTP/3 requests without writing to their socket. */
    for (int kind = 0; kind < 4; kind++) {
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        req = cwist_http_request_create();
        req->client_fd = pair[0];
        cwist_https_connection dummy_https = {0};
        dummy_https.fd = pair[0];
        if (kind == 0) {
            /* Unestablished HTTPS wrapper (ssl == NULL) */
            req->https_conn = &dummy_https;
        } else if (kind == 1) {
            /* Negotiated HTTP/2 over TLS */
            dummy_https.negotiated_http2 = true;
            req->https_conn = &dummy_https;
        } else if (kind == 2) {
            req->stream_id = 1;
            cwist_sstring_assign(req->version, "HTTP/2");
        } else if (kind == 3) {
            cwist_sstring_assign(req->version, "HTTP/3");
        }
        assert(cwist_sse_stream_open(req) == NULL);
        assert(!req->upgraded);
        char byte;
        assert(recv(pair[1], &byte, 1, MSG_DONTWAIT) < 0);
        req->https_conn = NULL;
        cwist_http_request_destroy(req);
        close(pair[0]);
        close(pair[1]);
    }
    /* Concurrent send and close while sender holds a reference. */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    req = cwist_http_request_create();
    req->client_fd = pair[0];
    stream = cwist_sse_stream_open(req);
    assert(stream != NULL);
    sender = (sse_sender){.stream = stream};
    atomic_init(&sender.done, 0);
    assert(pthread_create(&thread, NULL, blocked_sender, &sender) == 0);
    nanosleep(&delay, NULL);
    cwist_sse_stream_close(stream);
    assert(pthread_join(thread, NULL) == 0);
    assert(atomic_load(&sender.done));
    cwist_http_request_destroy(req);
    close(pair[1]);

    /* Failed header send marks the connection non-reusable (and upgraded if any
     * bytes were written before failure) (#1867). */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    close(pair[1]);
    req = cwist_http_request_create();
    req->client_fd = pair[0];
    req->keep_alive = true;
    assert(cwist_sse_stream_open(req) == NULL);
    assert(!req->keep_alive);
    cwist_http_request_destroy(req);
    close(pair[0]);

    test_live_stream_server();
    test_live_sse_over_https();
#ifdef CWIST_HTTP3
    test_live_sse_over_http3();
#endif
    puts("All SSE tests passed.");
    return 0;
}
