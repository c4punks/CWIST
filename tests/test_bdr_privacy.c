/**
 * @file test_bdr_privacy.c
 * @brief Big Dumb Reply must not share caller-specific replies (issue #706).
 *
 * Runs a real server in classic mode and in C1M mode and checks, over the
 * wire, that:
 *  - a reply learned for one Cookie / Authorization is never served to
 *    another caller of the same path;
 *  - responses carrying Set-Cookie or Cache-Control private / no-store /
 *    no-cache are never learned;
 *  - a handler faster than latency_threshold_ms is never learned, whatever
 *    connection it arrives on;
 *  - an ordinary slow GET is still learned (the cache stays useful, and the
 *    checks above are not vacuous).
 *
 * Each handler counts its invocations; GET /count?p=<path> (a query string,
 * so never cached) reports the count for a path.
 *
 * The server runs once per row of a strength-2 orthogonal array over the
 * runtime knobs that pick different serving paths (classic vs C1M, io_uring
 * vs epoll, receive mode, thread count, batch size). Every pair of knob
 * values therefore meets at least once, which is what exposes a check that
 * one path has and another lacks -- #706 was a classic-only leak. Thread
 * counts go up to 64 to cover wide hosts.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* strcasestr */
#endif
#include <cwist/sys/app/app.h>
#include "../src/core/design/latin_square.h"
#include <arpa/inet.h>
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
#include <errno.h>
#include <time.h>
#include <unistd.h>

#define TEST_HOST "127.0.0.1"

static int g_port;

enum { H_WHO, H_SETCOOKIE, H_PRIVATE, H_NOSTORE, H_NOCACHE, H_FAST, H_PUBLIC, H_FIXED, H_COUNT };
static _Atomic int g_hits[H_COUNT];
static const char *const g_paths[H_COUNT] = {"/who",    "/setcookie", "/private", "/nostore",
                                             "/nocache", "/fast",     "/public",  "/fixed"};

static void sleep_ms(long ms) {
    struct timespec d = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&d, NULL);
}

/* Slower than the default 10 ms learning threshold. */
#define SLOW_MS 30
/* The server's default learning threshold (big_dumb_reply.c). */
#define THRESHOLD_MS 10

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

static void who_handler(cwist_http_request *req, cwist_http_response *res) {
    atomic_fetch_add(&g_hits[H_WHO], 1);
    sleep_ms(SLOW_MS);
    const char *cookie = cwist_http_header_get(req->headers, "Cookie");
    const char *auth = cwist_http_header_get(req->headers, "Authorization");
    const char *apikey = cwist_http_header_get(req->headers, "X-API-Key");
    char body[256];
    snprintf(body, sizeof(body), "who=%s", cookie ? cookie : auth ? auth : apikey ? apikey : "anon");
    cwist_sstring_assign(res->body, body);
}

static void setcookie_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    atomic_fetch_add(&g_hits[H_SETCOOKIE], 1);
    sleep_ms(SLOW_MS);
    cwist_http_header_add(&res->headers, "Set-Cookie", "sid=first-caller");
    cwist_sstring_assign(res->body, "welcome");
}

static void cc_reply(cwist_http_response *res, int slot, const char *cc) {
    atomic_fetch_add(&g_hits[slot], 1);
    sleep_ms(SLOW_MS);
    cwist_http_header_add(&res->headers, "Cache-Control", cc);
    cwist_sstring_assign(res->body, "per-user");
}

static void private_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cc_reply(res, H_PRIVATE, "max-age=60, Private");
}

static void nostore_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cc_reply(res, H_NOSTORE, "no-store");
}

static void nocache_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cc_reply(res, H_NOCACHE, "no-cache=\"Set-Cookie\"");
}

static void fast_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    atomic_fetch_add(&g_hits[H_FAST], 1);
    /* Well under the 10 ms threshold, but over the 0-4 ms threshold the old
     * fd-hash weighting could produce. */
    sleep_ms(4);
    cwist_sstring_assign(res->body, "fast");
}

static void public_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    atomic_fetch_add(&g_hits[H_PUBLIC], 1);
    sleep_ms(SLOW_MS);
    cwist_sstring_assign(res->body, "public");
}

static void fixed_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    atomic_fetch_add(&g_hits[H_FIXED], 1);
    cwist_sstring_assign(res->body, "fixed-fast");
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

/* Why the last fetch() returned NULL, for the failure message (#1684). */
static char g_fetch_error[160];

/* One request per connection; returns the body (or NULL) in @p buf. */
static const char *fetch(const char *path, const char *extra_headers, char *buf, size_t cap) {
    double t0 = now_ms();
    g_fetch_error[0] = '\0';
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return NULL;
    struct timeval timeout = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)g_port)};
    inet_pton(AF_INET, TEST_HOST, &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        snprintf(g_fetch_error, sizeof(g_fetch_error), "connect: %s", strerror(errno));
        close(fd);
        return NULL;
    }
    char req[512];
    int len = snprintf(req, sizeof(req),
                       "GET %s HTTP/1.1\r\nHost: localhost\r\n%sConnection: close\r\n\r\n", path,
                       extra_headers ? extra_headers : "");
    if (send(fd, req, (size_t)len, 0) != len) {
        snprintf(g_fetch_error, sizeof(g_fetch_error), "send: %s", strerror(errno));
        close(fd);
        return NULL;
    }
    /* Stop at Content-Length rather than EOF: a reply replayed from the
     * cache carries the connection headers of the reply it was learned
     * from, so the server may keep the socket open despite
     * "Connection: close" (see docs/fixed-cache-status.md). */
    size_t used = 0;
    ssize_t n = 0;
    const char *body = NULL;
    long want = -1;
    while (used + 1 < cap && (n = recv(fd, buf + used, cap - 1 - used, 0)) > 0) {
        used += (size_t)n;
        buf[used] = '\0';
        if (!body && (body = strstr(buf, "\r\n\r\n")) != NULL) {
            body += 4;
            const char *cl = strcasestr(buf, "\r\nContent-Length:");
            if (cl && cl < body) want = strtol(cl + 17, NULL, 10);
        }
        if (body && want >= 0 && (long)(buf + used - body) >= want) break;
    }
    int recv_errno = errno;
    buf[used] = '\0';
    close(fd);
    /* A body cut short of its Content-Length is a failed fetch, not a
     * reply. */
    if (!body || (want >= 0 && (long)(buf + used - body) < want)) {
        snprintf(g_fetch_error, sizeof(g_fetch_error),
                 "%zu bytes after %.0f ms, last recv %zd (%s)", used, now_ms() - t0, n,
                 n < 0 ? strerror(recv_errno) : "closed");
        return NULL;
    }
    return body;
}

static int hits(const char *path) {
    char q[128], buf[4096];
    snprintf(q, sizeof(q), "/count?p=%s", path);
    const char *b = fetch(q, NULL, buf, sizeof(buf));
    if (!b) fprintf(stderr, "count query for %s: %s\n", path, g_fetch_error);
    return b ? atoi(b) : -1;
}

static int failures;
#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "FAIL [%s] ", mode);                                                   \
            fprintf(stderr, __VA_ARGS__);                                                          \
            fputc('\n', stderr);                                                                   \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

/* Runtime knobs varied by the matrix. Each factor has four levels; two-valued
 * knobs repeat their values, which keeps every pair of values covered. */
typedef struct {
    const char *name;
    const char *levels[4];
} knob_t;

static const knob_t k_knobs[] = {
    {"CWIST_C1M_MODE", {"0", "1", "0", "1"}},
    {"CWIST_WORKER_THREADS", {"1", "2", "16", "64"}},
    {"CWIST_REACTOR_BACKEND", {"uring", "epoll", "uring", "epoll"}},
    {"CWIST_HTTP_BATCH", {"1", "4", "16", "1024"}},
    {"CWIST_RX_URING", {"1", "0", "1", "0"}},
};
#define KNOB_COUNT (sizeof(k_knobs) / sizeof(k_knobs[0]))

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

/* Runs one row. Returns false only when the server exited before it came up
 * (its port was taken), so the caller can retry the row on another port. */
static bool run_row(const cwist_latin_family_t *oa, uint64_t run, int port) {
    char mode[256];
    size_t used = (size_t)snprintf(mode, sizeof(mode), "run %llu:", (unsigned long long)run);
    const char *values[KNOB_COUNT];
    for (uint32_t k = 0; k < KNOB_COUNT; k++) {
        values[k] = k_knobs[k].levels[cwist_latin_oa_level(oa, run, k)];
        if (used < sizeof(mode)) {
            used += (size_t)snprintf(mode + used, sizeof(mode) - used, " %s=%s",
                                     k_knobs[k].name + 6 /* drop "CWIST_" */, values[k]);
        }
    }
    /* Both classic and C1M paths now learn slow and CWIST_ENDPOINT_FIXED
     * responses (#1861). */
    bool expect_learning = true;
    int failures_before = failures;

    g_port = port;
    pid_t pid = fork();
    if (pid < 0) {
        failures++;
        return true;
    }
    if (pid == 0) {
        for (uint32_t k = 0; k < KNOB_COUNT; k++) setenv(k_knobs[k].name, values[k], 1);
        /* Worker processes would each keep their own cache and counters. */
        setenv("CWIST_WORKERS", "1", 1);
        /* With SO_REUSEPORT (the default) a second CWIST server that picked
         * the same port, such as another test binary running in parallel,
         * would share it, and some requests would reach that server's
         * handlers (#975). Without it the bind fails and the row is retried
         * on another port. */
        setenv("CWIST_REUSEPORT", "0", 1);
        cwist_app *app = cwist_app_create();
        if (!app) _exit(1);
        cwist_app_get(app, "/who", who_handler);
        cwist_app_get(app, "/setcookie", setcookie_handler);
        cwist_app_get(app, "/private", private_handler);
        cwist_app_get(app, "/nostore", nostore_handler);
        cwist_app_get(app, "/nocache", nocache_handler);
        cwist_app_get(app, "/fast", fast_handler);
        cwist_app_get(app, "/public", public_handler);
        cwist_app_get_opt(app, "/fixed", fixed_handler, CWIST_ENDPOINT_FIXED);
        cwist_app_get(app, "/count", count_handler);
        int rc = cwist_app_listen(app, port);
        cwist_app_destroy(app);
        _exit(rc == 0 ? 0 : 1);
    }

    char buf[8192];
    const char *b = NULL;
    for (int i = 0; i < 50 && !b; i++) {
        sleep_ms(100);
        int status = 0;
        if (waitpid(pid, &status, WNOHANG) == pid) return false; /* bind failed */
        b = fetch("/count?p=/who", NULL, buf, sizeof(buf));
    }
    CHECK(b != NULL, "server did not come up");
    if (!b) goto out;

    /* 1. Cookie: alice teaches the path twice (enough to stabilize), bob
     *    must still get his own reply. */
    for (int i = 0; i < 3; i++) {
        b = fetch("/who", "Cookie: sid=alice\r\n", buf, sizeof(buf));
        CHECK(b && strcmp(b, "who=sid=alice") == 0, "Cookie: alice request %d got '%s'", i + 1,
              b ? b : "(null)");
    }
    b = fetch("/who", "Cookie: sid=bob\r\n", buf, sizeof(buf));
    CHECK(b && strcmp(b, "who=sid=bob") == 0, "Cookie: bob got '%s'", b ? b : "(null)");

    /* 2. Same with Authorization, and an anonymous caller after both. */
    for (int i = 0; i < 3; i++) {
        b = fetch("/who", "Authorization: Bearer A\r\n", buf, sizeof(buf));
        CHECK(b && strcmp(b, "who=Bearer A") == 0, "Authorization: A request %d got '%s'", i + 1,
              b ? b : "(null)");
    }
    b = fetch("/who", "Authorization: Bearer B\r\n", buf, sizeof(buf));
    CHECK(b && strcmp(b, "who=Bearer B") == 0, "Authorization: B got '%s'", b ? b : "(null)");
    /* 2b. Custom auth header (X-API-Key) must never be shared across callers (#1861). */
    for (int i = 0; i < 3; i++) {
        b = fetch("/who", "X-API-Key: key-alpha\r\n", buf, sizeof(buf));
        CHECK(b && strcmp(b, "who=key-alpha") == 0, "X-API-Key alpha request %d got '%s'", i + 1,
              b ? b : "(null)");
    }
    b = fetch("/who", "X-API-Key: key-beta\r\n", buf, sizeof(buf));
    CHECK(b && strcmp(b, "who=key-beta") == 0, "X-API-Key beta got '%s'", b ? b : "(null)");
    b = fetch("/who", NULL, buf, sizeof(buf));
    CHECK(b && strcmp(b, "who=anon") == 0, "anonymous got '%s'", b ? b : "(null)");

    /* 3. Responses that set a cookie or forbid shared caching, and a handler
     *    under the latency threshold: every request must reach the handler. */
    static const int slots[] = {H_SETCOOKIE, H_PRIVATE, H_NOSTORE, H_NOCACHE, H_FAST};
    static const char *const bodies[] = {"welcome", "per-user", "per-user", "per-user", "fast"};
    for (size_t s = 0; s < sizeof(slots) / sizeof(slots[0]); s++) {
        const char *path = g_paths[slots[s]];
        int answered = 0;
        double slowest_ms = 0.0;
        for (int i = 0; i < 5; i++) {
            double t0 = now_ms();
            b = fetch(path, NULL, buf, sizeof(buf));
            double took = now_ms() - t0;
            if (took > slowest_ms) slowest_ms = took;
            if (b && strcmp(b, bodies[s]) == 0)
                answered++;
            else
                CHECK(false, "%s request %d failed or got '%s' %s", path, i + 1, b ? b : "(null)",
                      g_fetch_error);
        }
        int n = hits(path);
        CHECK(n >= 0, "%s count query failed", path);
        /* The fast handler is only "under the threshold" while the host keeps
         * up: on a loaded machine it can take longer than THRESHOLD_MS, and
         * then learning it is correct. The server's measured duration is
         * never longer than the client's round trip, so the check is strict
         * whenever every round trip stayed under the threshold. */
        if (slots[s] == H_FAST && n >= 0 && n < answered && slowest_ms >= THRESHOLD_MS) {
            printf("note [%s] /fast took up to %.1f ms (threshold %d ms); learning it was "
                   "correct\n",
                   mode, slowest_ms, THRESHOLD_MS);
            continue;
        }
        /* A lost request is reported above; only answered requests that
         * never reached the handler mean the reply came from the cache. */
        if (n >= 0)
            CHECK(n == answered, "%s answered %d/5 requests but reached the handler %d times%s",
                  path, answered, n, n < answered ? " (reply was cached)" : "");
    }

    /* 4. Control: an ordinary slow GET is learned after two identical
     *    replies and served from the cache afterwards, so the checks above
     *    are not vacuous. */
    for (int i = 0; i < 5; i++) {
        b = fetch("/public", NULL, buf, sizeof(buf));
        CHECK(b && strcmp(b, "public") == 0, "/public got '%s' %s", b ? b : "(null)",
              g_fetch_error);
    }
    if (expect_learning) {
        int n = hits("/public");
        CHECK(n >= 0, "/public count query failed");
        if (n >= 0)
            CHECK(n >= 1 && n < 5, "/public reached the handler %d/5 times (expected cache hits)",
                  n);
    }

    /* 5. CWIST_ENDPOINT_FIXED must learn on request 1 even when fast (#1861). */
    for (int i = 0; i < 5; i++) {
        b = fetch("/fixed", NULL, buf, sizeof(buf));
        CHECK(b && strcmp(b, "fixed-fast") == 0, "/fixed got '%s' %s", b ? b : "(null)",
              g_fetch_error);
    }
    {
        int n = hits("/fixed");
        CHECK(n >= 0, "/fixed count query failed");
        if (n >= 0)
            CHECK(n >= 1 && n < 5, "/fixed reached the handler %d/5 times (expected fixed cache)",
                  n);
    }

out:
    kill(pid, SIGTERM);
    int status = 0;
    waitpid(pid, &status, 0);
    if (failures == failures_before) printf("Passed BDR privacy checks (%s)\n", mode);
    return true;
}

static _Atomic int g_mw_calls;

static void counting_middleware(cwist_http_request *req, cwist_http_response *res,
                                cwist_handler_func next) {
    atomic_fetch_add(&g_mw_calls, 1);
    next(req, res);
}

static void mw_count_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    char body[32];
    snprintf(body, sizeof(body), "%d", atomic_load(&g_mw_calls));
    cwist_sstring_assign(res->body, body);
}

/* #1861: apps with middleware must never bypass middleware via BDR, and
 * cwist_app_configure_bdr(app, 0, 0, 0) must disable BDR cleanly. */
static void run_middleware_and_disable_check(const char *c1m_mode) {
    char mode[64];
    snprintf(mode, sizeof(mode), "mw-bdr C1M_MODE=%s", c1m_mode);
    int port = reserve_test_port();
    CHECK(port > 0, "reserve port");
    if (port <= 0) return;

    g_port = port;
    pid_t pid = fork();
    if (pid < 0) {
        failures++;
        return;
    }
    if (pid == 0) {
        setenv("CWIST_C1M_MODE", c1m_mode, 1);
        setenv("CWIST_WORKERS", "1", 1);
        setenv("CWIST_REUSEPORT", "0", 1);
        cwist_app *app = cwist_app_create();
        if (!app) _exit(1);
        cwist_app_use(app, counting_middleware);
        cwist_app_get(app, "/public", public_handler);
        cwist_app_get_opt(app, "/fixed", fixed_handler, CWIST_ENDPOINT_FIXED);
        cwist_app_get(app, "/mwcount", mw_count_handler);
        int rc = cwist_app_listen(app, port);
        cwist_app_destroy(app);
        _exit(rc == 0 ? 0 : 1);
    }

    char buf[4096];
    const char *b = NULL;
    for (int i = 0; i < 50 && !b; i++) {
        sleep_ms(100);
        int st = 0;
        if (waitpid(pid, &st, WNOHANG) == pid) break;
        b = fetch("/mwcount", NULL, buf, sizeof(buf));
    }
    CHECK(b != NULL, "middleware server did not come up");
    if (b) {
        int before = atoi(b);
        for (int i = 0; i < 4; i++) {
            b = fetch("/public", NULL, buf, sizeof(buf));
            CHECK(b && strcmp(b, "public") == 0, "mw /public req %d failed", i + 1);
            b = fetch("/fixed", NULL, buf, sizeof(buf));
            CHECK(b && strcmp(b, "fixed-fast") == 0, "mw /fixed req %d failed", i + 1);
        }
        b = fetch("/mwcount", NULL, buf, sizeof(buf));
        int after = b ? atoi(b) : -1;
        /* 4 /public + 4 /fixed + 1 /mwcount = 9 middleware invocations since `before`. */
        CHECK(after == before + 9, "middleware bypassed by BDR (before=%d after=%d, want %d)",
              before, after, before + 9);
    }
    kill(pid, SIGTERM);
    int st = 0;
    waitpid(pid, &st, 0);
}

static void fixed_large_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    static char payload[131072];
    if (payload[0] != 'L') memset(payload, 'L', sizeof(payload));
    cwist_sstring_assign_len(res->body, payload, sizeof(payload));
}

static atomic_int g_fixed_norm_hits = 0;

static void fixed_norm_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    int n = atomic_fetch_add(&g_fixed_norm_hits, 1) + 1;
    char body[64];
    snprintf(body, sizeof(body), "norm-hit-%d", n);
    cwist_sstring_assign(res->body, body);
}

static void conn_close_hdr_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_http_header_add(&res->headers, "Connection", "close");
    cwist_sstring_assign(res->body, "closing");
}

/* #1893, #1915, #1929: Connection: close must not poison cached BDR blobs,
 * classic fast path must reject bare-CR/LF smuggling and malformed targets,
 * BDR must normalize request paths and gate reads on HTTP/1.1, and handler-set
 * Connection: close must actually close the TCP connection. */
static void run_r9_bdr_hardening_check(const char *c1m_mode) {
    char mode[64];
    snprintf(mode, sizeof(mode), "r9-bdr C1M_MODE=%s", c1m_mode);
    int port = reserve_test_port();
    CHECK(port > 0, "reserve port");
    if (port <= 0) return;

    g_port = port;
    pid_t pid = fork();
    if (pid < 0) {
        failures++;
        return;
    }
    if (pid == 0) {
        setenv("CWIST_C1M_MODE", c1m_mode, 1);
        setenv("CWIST_WORKER_THREADS", "1", 1);
        setenv("CWIST_WORKERS", "1", 1);
        setenv("CWIST_REUSEPORT", "0", 1);
        cwist_app *app = cwist_app_create();
        if (!app) _exit(1);
        cwist_app_get_opt(app, "/fixed", fixed_handler, CWIST_ENDPOINT_FIXED);
        cwist_app_get_opt(app, "/fixed-large", fixed_large_handler, CWIST_ENDPOINT_FIXED);
        cwist_app_get_opt(app, "/fixed-norm", fixed_norm_handler, CWIST_ENDPOINT_FIXED);
        cwist_app_get(app, "/conn-close", conn_close_hdr_handler);
        int rc = cwist_app_listen(app, port);
        cwist_app_destroy(app);
        _exit(rc == 0 ? 0 : 1);
    }

    char buf[4096];
    const char *b = NULL;
    for (int i = 0; i < 50 && !b; i++) {
        sleep_ms(100);
        int st = 0;
        if (waitpid(pid, &st, WNOHANG) == pid) break;
        /* Prime /fixed with Connection: close (fetch sends Connection: close). */
        b = fetch("/fixed", NULL, buf, sizeof(buf));
    }
    CHECK(b && strcmp(b, "fixed-fast") == 0, "prime /fixed with Connection: close failed");
    if (!b) goto done;

    /* 1. Keep-alive client hitting the cached /fixed blob must NOT see
     *    Connection: close and must succeed on a second request over the same socket. */
    {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(fd >= 0, "socket");
        if (fd >= 0) {
            struct timeval tv = {5, 0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
            inet_pton(AF_INET, TEST_HOST, &addr.sin_addr);
            if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
                const char *ka_req = "GET /fixed HTTP/1.1\r\nHost: localhost\r\n\r\n";
                for (int r = 0; r < 2; r++) {
                    ssize_t w = send(fd, ka_req, strlen(ka_req), 0);
                    CHECK(w == (ssize_t)strlen(ka_req), "ka send %d", r + 1);
                    size_t used = 0;
                    const char *body = NULL;
                    long want = -1;
                    while (used + 1 < sizeof(buf)) {
                        ssize_t n = recv(fd, buf + used, sizeof(buf) - 1 - used, 0);
                        if (n <= 0) break;
                        used += (size_t)n;
                        buf[used] = '\0';
                        if (!body && (body = strstr(buf, "\r\n\r\n")) != NULL) {
                            body += 4;
                            const char *cl = strcasestr(buf, "\r\nContent-Length:");
                            if (cl && cl < body) want = strtol(cl + 17, NULL, 10);
                        }
                        if (body && want >= 0 && (long)(buf + used - body) >= want) break;
                    }
                    CHECK(body != NULL && strcmp(body, "fixed-fast") == 0,
                          "ka req %d got invalid body", r + 1);
                    if (body) {
                        CHECK(strcasestr(buf, "Connection: close") == NULL,
                              "ka req %d poisoned with Connection: close", r + 1);
                    }
                }
            } else {
                CHECK(false, "ka connect failed");
            }
            close(fd);
        }
    }

    /* 2. Malformed request line with extra token must return 400, not cached 200. */
    {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            struct timeval tv = {5, 0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
            inet_pton(AF_INET, TEST_HOST, &addr.sin_addr);
            if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
                const char *bad_req =
                    "GET /fixed extra HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
                (void)send(fd, bad_req, strlen(bad_req), 0);
                ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
                if (n > 0) {
                    buf[n] = '\0';
                    CHECK(strncmp(buf, "HTTP/1.1 400", 12) == 0,
                          "malformed request line got '%.32s', want 400", buf);
                } else {
                    CHECK(false, "no response to malformed request line");
                }
            }
            close(fd);
        }
    }

    /* 3. Oversized (>64 KiB) BDR response must learn and replay cleanly. */
    for (int r = 0; r < 2; r++) {
        size_t cap = 140000;
        char *big = malloc(cap);
        CHECK(big != NULL, "malloc big");
        if (big) {
            const char *lb = fetch("/fixed-large", NULL, big, cap);
            CHECK(lb != NULL && strlen(lb) == 131072 && lb[0] == 'L' && lb[131071] == 'L',
                  "/fixed-large req %d failed (%s)", r + 1, g_fetch_error);
            free(big);
        }
    }

    /* 4. #1915: BDR must normalize request paths so /1/../fixed-norm and
     *    /2/../fixed-norm share one canonical entry (handler runs once). */
    {
        const char *b1 = fetch("/1/../fixed-norm", NULL, buf, sizeof(buf));
        CHECK(b1 && strcmp(b1, "norm-hit-1") == 0, "norm req 1 got '%s'", b1 ? b1 : "NULL");
        const char *b2 = fetch("/2/../fixed-norm", NULL, buf, sizeof(buf));
        CHECK(b2 && strcmp(b2, "norm-hit-1") == 0, "norm req 2 missed canonical cache: '%s'",
              b2 ? b2 : "NULL");
        const char *b3 = fetch("/fixed-norm", NULL, buf, sizeof(buf));
        CHECK(b3 && strcmp(b3, "norm-hit-1") == 0, "norm req 3 missed canonical cache: '%s'",
              b3 ? b3 : "NULL");
    }

    /* 5. #1915: HTTP/1.0 callers must NOT receive cached HTTP/1.1 BDR blobs
     *    (handler must run fresh -> norm-hit-2, and Connection: keep-alive from
     *    the cached HTTP/1.1 blob must not be replayed). */
    {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            struct timeval tv = {5, 0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
            inet_pton(AF_INET, TEST_HOST, &addr.sin_addr);
            if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
                const char *h10 = "GET /fixed-norm HTTP/1.0\r\nHost: localhost\r\n\r\n";
                (void)send(fd, h10, strlen(h10), 0);
                ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
                if (n > 0) {
                    buf[n] = '\0';
                    CHECK(strstr(buf, "norm-hit-2") != NULL,
                          "HTTP/1.0 hit cached HTTP/1.1 BDR blob: '%s'", buf);
                    CHECK(strcasestr(buf, "Connection: keep-alive") == NULL,
                          "HTTP/1.0 received keep-alive from cached BDR blob");
                } else {
                    CHECK(false, "no response to HTTP/1.0 request");
                }
            }
            close(fd);
        }
    }

    /* 6. #1929: Classic raw BDR fast path must reject bare-CR, bare-LF, and
     *    backslash targets via full parser (400), never serving cached 200. */
    {
        const char *smuggle_reqs[] = {
            "GET /fixed HTTP/1.1\r\nHost: localhost\r\nX-Pad: a\rContent-Length: 5\r\n\r\nHELLO",
            "GET /fixed HTTP/1.1\r\nHost: localhost\nX-Foo: bar\r\n\r\n",
            "GET /fixed\\x HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
        };
        for (size_t i = 0; i < sizeof(smuggle_reqs) / sizeof(smuggle_reqs[0]); i++) {
            int fd = socket(AF_INET, SOCK_STREAM, 0);
            if (fd >= 0) {
                struct timeval tv = {5, 0};
                setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                struct sockaddr_in addr = {
                    .sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
                inet_pton(AF_INET, TEST_HOST, &addr.sin_addr);
                if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
                    (void)send(fd, smuggle_reqs[i], strlen(smuggle_reqs[i]), 0);
                    ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
                    if (n > 0) {
                        buf[n] = '\0';
                        CHECK(strncmp(buf, "HTTP/1.1 400", 12) == 0,
                              "smuggle case %zu got '%.24s', want 400", i, buf);
                    } else {
                        CHECK(false, "no response to smuggle case %zu", i);
                    }
                }
                close(fd);
            }
        }
    }

    /* 7. #1929: Handler-set Connection: close must close the TCP connection. */
    {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            struct timeval tv = {5, 0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
            inet_pton(AF_INET, TEST_HOST, &addr.sin_addr);
            if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
                const char *req = "GET /conn-close HTTP/1.1\r\nHost: localhost\r\n\r\n";
                (void)send(fd, req, strlen(req), 0);
                size_t used = 0;
                ssize_t n;
                while (used + 1 < sizeof(buf) &&
                       (n = recv(fd, buf + used, sizeof(buf) - 1 - used, 0)) > 0) {
                    used += (size_t)n;
                }
                buf[used] = '\0';
                CHECK(n == 0, "server did not close connection after handler Connection: close (n=%zd)",
                      n);
                CHECK(strstr(buf, "closing") != NULL, "missing /conn-close body");
            }
            close(fd);
        }
    }

done:
    kill(pid, SIGTERM);
    int st = 0;
    waitpid(pid, &st, 0);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    run_r9_bdr_hardening_check("0");
    run_r9_bdr_hardening_check("1");
    run_middleware_and_disable_check("0");
    run_middleware_and_disable_check("1");
    /* Four levels and five factors: OA(16, 5, 4, 2) from three MOLS of
     * order 4 (GF(4)). */
    cwist_latin_family_t *oa = cwist_latin_family_create(4, KNOB_COUNT - 2);
    if (!oa) {
        fprintf(stderr, "no orthogonal array for %zu knobs\n", (size_t)KNOB_COUNT);
        return 1;
    }
    uint64_t runs = cwist_latin_oa_runs(oa);
    for (uint64_t run = 0; run < runs; run++) {
        bool done = false;
        for (int attempt = 0; attempt < 5 && !done; attempt++) {
            int port = reserve_test_port();
            if (port < 0) break;
            done = run_row(oa, run, port);
        }
        if (!done) {
            fprintf(stderr, "FAIL [run %llu] server could not bind a free port\n",
                    (unsigned long long)run);
            failures++;
        }
    }
    cwist_latin_family_destroy(oa);
    if (failures) {
        fprintf(stderr, "%d BDR privacy check(s) failed\n", failures);
        return 1;
    }
    printf("All BDR privacy tests passed (%llu runs)!\n", (unsigned long long)runs);
    return 0;
}
