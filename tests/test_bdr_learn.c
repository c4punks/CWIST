/**
 * @file test_bdr_learn.c
 * @brief What the Big Dumb Reply cache may learn and replay (#1550, #1551).
 *
 * Runs a real classic-mode server (the mode that learns) and checks over the
 * wire that:
 *  - a pointer body (set_body_ptr) is learned with its bytes, so a replayed
 *    reply carries the body and a Content-Length that matches it (#1550);
 *  - only 200 replies are learned: a slow 404, a 206 for a Range request
 *    and a 304 for a conditional request never become the reply that a
 *    plain GET receives (#1551);
 *  - Range / If-* requests are neither served from nor learned into the
 *    cache;
 *  - the Host header is part of the cache key;
 *  - a cache hit on the classic raw fast path honours the request's
 *    "Connection: close" and closes the connection.
 *
 * Every handler sleeps past the default 10 ms learning threshold and counts
 * its invocations; GET /count?p=<path> (a query string, so never cached)
 * reports the count.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* strcasestr */
#endif
#include <cwist/sys/app/app.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TEST_HOST "127.0.0.1"
#define SLOW_MS 30

static int g_port;

enum { H_PTR, H_PTRCL, H_RANGE, H_NOTFOUND, H_ETAG, H_HOST, H_PUBLIC, H_COUNT };
static _Atomic int g_hits[H_COUNT];
static const char *const g_paths[H_COUNT] = {"/ptr",  "/ptrcl", "/range",  "/notfound",
                                             "/etag", "/host",  "/public"};

static void sleep_ms(long ms) {
    struct timespec d = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&d, NULL);
}

static const char k_hello[] = "hello world";

static void ptr_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    atomic_fetch_add(&g_hits[H_PTR], 1);
    sleep_ms(SLOW_MS);
    cwist_http_response_set_body_ptr(res, k_hello, sizeof(k_hello) - 1);
}

static void ptrcl_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    atomic_fetch_add(&g_hits[H_PTRCL], 1);
    sleep_ms(SLOW_MS);
    cwist_http_header_add(&res->headers, "Content-Length", "11");
    cwist_http_response_set_body_ptr(res, k_hello, sizeof(k_hello) - 1);
}

static void range_handler(cwist_http_request *req, cwist_http_response *res) {
    atomic_fetch_add(&g_hits[H_RANGE], 1);
    sleep_ms(SLOW_MS);
    if (cwist_http_header_get(req->headers, "Range")) {
        res->status_code = CWIST_HTTP_PARTIAL_CONTENT;
        cwist_http_header_add(&res->headers, "Content-Range", "bytes 0-0/10");
        cwist_sstring_assign(res->body, "0");
    } else {
        cwist_sstring_assign(res->body, "0123456789");
    }
}

static void notfound_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    atomic_fetch_add(&g_hits[H_NOTFOUND], 1);
    sleep_ms(SLOW_MS);
    res->status_code = CWIST_HTTP_NOT_FOUND;
    cwist_sstring_assign(res->body, "missing");
}

static void etag_handler(cwist_http_request *req, cwist_http_response *res) {
    atomic_fetch_add(&g_hits[H_ETAG], 1);
    sleep_ms(SLOW_MS);
    cwist_http_header_add(&res->headers, "ETag", "\"v1\"");
    if (cwist_http_header_get(req->headers, "If-None-Match")) {
        res->status_code = CWIST_HTTP_NOT_MODIFIED;
    } else {
        cwist_sstring_assign(res->body, "tagged");
    }
}

static void host_handler(cwist_http_request *req, cwist_http_response *res) {
    atomic_fetch_add(&g_hits[H_HOST], 1);
    sleep_ms(SLOW_MS);
    const char *host = cwist_http_header_get(req->headers, "Host");
    char body[128];
    snprintf(body, sizeof(body), "host=%s", host ? host : "");
    cwist_sstring_assign(res->body, body);
}

static void public_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    atomic_fetch_add(&g_hits[H_PUBLIC], 1);
    sleep_ms(SLOW_MS);
    cwist_sstring_assign(res->body, "public");
}

static void count_handler(cwist_http_request *req, cwist_http_response *res) {
    const char *p = cwist_query_map_get(req->query_params, "p");
    int n = -1;
    for (int i = 0; p && i < H_COUNT; i++) {
        if (strcmp(p, g_paths[i]) == 0) n = atomic_load(&g_hits[i]);
    }
    char body[32];
    snprintf(body, sizeof(body), "%d", n);
    cwist_sstring_assign(res->body, body);
}

static int connect_server(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval timeout = {3, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)g_port)};
    inet_pton(AF_INET, TEST_HOST, &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* A parsed reply: status code, Content-Length and body. */
typedef struct {
    int status;
    long content_length;
    char body[256];
    size_t body_len;
} reply_t;

/* Reads one reply framed by Content-Length.  Returns false on a short or
 * malformed reply.  Bytes past the reply stay in @p buf / @p *used. */
static bool read_reply(int fd, char *buf, size_t cap, size_t *used, reply_t *out) {
    memset(out, 0, sizeof(*out));
    out->content_length = -1;
    for (;;) {
        char *hdr_end = memmem(buf, *used, "\r\n\r\n", 4);
        if (hdr_end) {
            size_t head = (size_t)(hdr_end + 4 - buf);
            if (sscanf(buf, "HTTP/1.%*d %d", &out->status) != 1) return false;
            char saved = *hdr_end;
            *hdr_end = '\0';
            const char *cl = strcasestr(buf, "\r\nContent-Length:");
            if (cl) out->content_length = strtol(cl + 17, NULL, 10);
            *hdr_end = saved;
            size_t want = out->content_length > 0 ? (size_t)out->content_length : 0;
            if (*used >= head + want) {
                size_t n = want < sizeof(out->body) - 1 ? want : sizeof(out->body) - 1;
                memcpy(out->body, buf + head, n);
                out->body[n] = '\0';
                out->body_len = want;
                memmove(buf, buf + head + want, *used - head - want);
                *used -= head + want;
                return true;
            }
        }
        if (*used + 1 >= cap) return false;
        ssize_t n = recv(fd, buf + *used, cap - 1 - *used, 0);
        if (n <= 0) return false;
        *used += (size_t)n;
        buf[*used] = '\0';
    }
}

/* One request per connection. */
static bool fetch(const char *path, const char *extra_headers, reply_t *out) {
    int fd = connect_server();
    if (fd < 0) return false;
    char req[512];
    int len = snprintf(req, sizeof(req),
                       "GET %s HTTP/1.1\r\nHost: localhost\r\n%sConnection: close\r\n\r\n", path,
                       extra_headers ? extra_headers : "");
    bool ok = send(fd, req, (size_t)len, 0) == len;
    char buf[4096];
    size_t used = 0;
    if (ok) ok = read_reply(fd, buf, sizeof(buf), &used, out);
    close(fd);
    return ok;
}

/* Keep-alive request with an explicit Host and no Connection header. */
static bool fetch_host(const char *path, const char *host, reply_t *out) {
    int fd = connect_server();
    if (fd < 0) return false;
    char req[512];
    int len = snprintf(req, sizeof(req), "GET %s HTTP/1.1\r\nHost: %s\r\n\r\n", path, host);
    bool ok = send(fd, req, (size_t)len, 0) == len;
    char buf[4096];
    size_t used = 0;
    if (ok) ok = read_reply(fd, buf, sizeof(buf), &used, out);
    close(fd);
    return ok;
}

static int hits(const char *path) {
    char q[128];
    snprintf(q, sizeof(q), "/count?p=%s", path);
    reply_t r;
    return fetch(q, NULL, &r) && r.status == 200 ? atoi(r.body) : -1;
}

static int failures;
#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL: ");                                                             \
            fprintf(stderr, __VA_ARGS__);                                                          \
            fputc('\n', stderr);                                                                   \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

static int reserve_test_port(void) {
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in6 addr = {.sin6_family = AF_INET6, .sin6_addr = IN6ADDR_ANY_INIT};
    socklen_t len = sizeof(addr);
    int rc = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc == 0) rc = getsockname(fd, (struct sockaddr *)&addr, &len);
    close(fd);
    return rc == 0 ? ntohs(addr.sin6_port) : -1;
}

/* #1550: a pointer body survives learning, with and without an explicit
 * Content-Length, including when pipelined behind another request. */
static void check_ptr_bodies(void) {
    for (int i = 0; i < 4; i++) {
        reply_t r;
        bool ok = fetch("/ptr", NULL, &r);
        CHECK(ok && r.status == 200 && r.content_length == 11 &&
                  strcmp(r.body, "hello world") == 0,
              "/ptr request %d: ok=%d status=%d len=%ld body='%s'", i + 1, ok, r.status,
              r.content_length, r.body);
    }
    int n = hits("/ptr");
    CHECK(n >= 1 && n < 4, "/ptr reached the handler %d/4 times (expected cache hits)", n);

    for (int i = 0; i < 3; i++) {
        reply_t r;
        bool ok = fetch("/ptrcl", NULL, &r);
        CHECK(ok && r.status == 200 && strcmp(r.body, "hello world") == 0,
              "/ptrcl request %d: ok=%d status=%d body='%s'", i + 1, ok, r.status, r.body);
    }
    /* Pipelined: the reply after the (cached) /ptrcl one must start with
     * its own status line, not be swallowed as /ptrcl's body. */
    int fd = connect_server();
    CHECK(fd >= 0, "connect for pipelined /ptrcl");
    if (fd < 0) return;
    static const char pipe_req[] = "GET /ptrcl HTTP/1.1\r\nHost: localhost\r\n\r\n"
                                   "GET /public HTTP/1.1\r\nHost: localhost\r\n"
                                   "Connection: close\r\n\r\n";
    CHECK(send(fd, pipe_req, sizeof(pipe_req) - 1, 0) == (ssize_t)(sizeof(pipe_req) - 1),
          "send pipelined");
    char buf[4096];
    size_t used = 0;
    reply_t a, b;
    bool ok_a = read_reply(fd, buf, sizeof(buf), &used, &a);
    bool ok_b = ok_a && read_reply(fd, buf, sizeof(buf), &used, &b);
    CHECK(ok_a && a.status == 200 && strcmp(a.body, "hello world") == 0,
          "pipelined /ptrcl: ok=%d status=%d body='%s'", ok_a, a.status, a.body);
    CHECK(ok_b && b.status == 200 && strcmp(b.body, "public") == 0,
          "pipelined /public after /ptrcl: ok=%d status=%d body='%s'", ok_b, b.status, b.body);
    close(fd);
}

/* #1551: 206 / 304 / 404 replies are never replayed to a plain GET. */
static void check_status_poisoning(void) {
    for (int i = 0; i < 3; i++) {
        reply_t r;
        bool ok = fetch("/range", "Range: bytes=0-0\r\n", &r);
        CHECK(ok && r.status == 206 && strcmp(r.body, "0") == 0,
              "Range request %d: ok=%d status=%d body='%s'", i + 1, ok, r.status, r.body);
    }
    reply_t r;
    bool ok = fetch("/range", NULL, &r);
    CHECK(ok && r.status == 200 && strcmp(r.body, "0123456789") == 0,
          "plain GET after Range requests: ok=%d status=%d body='%s'", ok, r.status, r.body);
    CHECK(hits("/range") == 4, "/range reached the handler %d/4 times", hits("/range"));

    /* A learned 200 is not served to a Range request either. */
    for (int i = 0; i < 3; i++) fetch("/range", NULL, &r);
    ok = fetch("/range", "Range: bytes=0-0\r\n", &r);
    CHECK(ok && r.status == 206, "Range request after a learned 200: ok=%d status=%d", ok,
          r.status);

    for (int i = 0; i < 3; i++) {
        ok = fetch("/etag", "If-None-Match: \"v1\"\r\n", &r);
        CHECK(ok && r.status == 304, "If-None-Match request %d: ok=%d status=%d", i + 1, ok,
              r.status);
    }
    ok = fetch("/etag", NULL, &r);
    CHECK(ok && r.status == 200 && strcmp(r.body, "tagged") == 0,
          "plain GET after conditional requests: ok=%d status=%d body='%s'", ok, r.status, r.body);

    for (int i = 0; i < 4; i++) {
        ok = fetch("/notfound", NULL, &r);
        CHECK(ok && r.status == 404, "/notfound request %d: ok=%d status=%d", i + 1, ok,
              r.status);
    }
    CHECK(hits("/notfound") == 4, "/notfound reached the handler %d/4 times (404 was cached)",
          hits("/notfound"));
}

/* #1551: the Host header is part of the key. */
static void check_host_key(void) {
    reply_t r;
    for (int i = 0; i < 3; i++) {
        bool ok = fetch_host("/host", "a.example", &r);
        CHECK(ok && strcmp(r.body, "host=a.example") == 0, "a.example request %d got '%s'",
              i + 1, r.body);
    }
    bool ok = fetch_host("/host", "b.example", &r);
    CHECK(ok && strcmp(r.body, "host=b.example") == 0, "b.example got '%s' (shared entry)",
          r.body);
}

/* #1551: a raw fast-path hit honours "Connection: close". */
static void check_connection_close(void) {
    reply_t r;
    for (int i = 0; i < 4; i++) fetch("/public", NULL, &r);
    int before = hits("/public");
    int fd = connect_server();
    CHECK(fd >= 0, "connect for Connection: close");
    if (fd < 0) return;
    static const char req[] = "GET /public HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    CHECK(send(fd, req, sizeof(req) - 1, 0) == (ssize_t)(sizeof(req) - 1), "send close");
    char buf[4096];
    size_t used = 0;
    bool ok = read_reply(fd, buf, sizeof(buf), &used, &r);
    CHECK(ok && r.status == 200 && strcmp(r.body, "public") == 0,
          "Connection: close reply: ok=%d status=%d", ok, r.status);
    CHECK(hits("/public") == before, "/public was not served from the cache");
    struct timeval t = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
    char c;
    ssize_t n = recv(fd, &c, 1, 0);
    CHECK(n == 0, "server kept the connection open after Connection: close (recv=%zd errno=%d)",
          n, n < 0 ? errno : 0);
    close(fd);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    pid_t pid = -1;
    bool up = false;
    for (int attempt = 0; attempt < 5 && !up; attempt++) {
        g_port = reserve_test_port();
        if (g_port < 0) break;
        pid = fork();
        if (pid < 0) return 1;
        if (pid == 0) {
            setenv("CWIST_C1M_MODE", "0", 1); /* the classic path learns */
            setenv("CWIST_WORKERS", "1", 1);
            setenv("CWIST_REUSEPORT", "0", 1);
            cwist_app *app = cwist_app_create();
            if (!app) _exit(1);
            cwist_app_get(app, "/ptr", ptr_handler);
            cwist_app_get(app, "/ptrcl", ptrcl_handler);
            cwist_app_get(app, "/range", range_handler);
            cwist_app_get(app, "/notfound", notfound_handler);
            cwist_app_get(app, "/etag", etag_handler);
            cwist_app_get(app, "/host", host_handler);
            cwist_app_get(app, "/public", public_handler);
            cwist_app_get(app, "/count", count_handler);
            int rc = cwist_app_listen(app, g_port);
            cwist_app_destroy(app);
            _exit(rc == 0 ? 0 : 1);
        }
        for (int i = 0; i < 50 && !up; i++) {
            sleep_ms(100);
            int status = 0;
            if (waitpid(pid, &status, WNOHANG) == pid) break; /* bind failed */
            up = hits("/ptr") >= 0;
        }
        if (!up) {
            kill(pid, SIGTERM);
            waitpid(pid, NULL, 0);
        }
    }
    if (!up) {
        fprintf(stderr, "FAIL: server did not come up\n");
        return 1;
    }

    check_ptr_bodies();
    check_status_poisoning();
    check_host_key();
    check_connection_close();

    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    if (failures) {
        fprintf(stderr, "%d BDR learn check(s) failed\n", failures);
        return 1;
    }
    printf("All BDR learn tests passed!\n");
    return 0;
}
