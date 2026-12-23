/**
 * @file test_async_defer.c
 * @brief Deferred-response (async handler) API tests.
 *
 * Forks a child running the server (mode selected by CWIST_C1M_MODE, exactly
 * like the production default) and drives it with raw socket clients.
 * Covers: basic defer via a 1-thread scheduler, reactor non-blocking during
 * a defer, keep-alive after a deferred response, timeout -> 504, one-shot
 * respond race, and pipelined ordering across a deferred first request.
 */

#include <cwist/sys/app/app.h>
#include <cwist/sys/app/shutdown.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/net/http/async.h>
#include "../src/net/http/async_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#ifdef CWIST_TEST_WRAP
static _Atomic int fail_body;
cwist_error_t __real_cwist_sstring_assign(cwist_sstring *str, const char *data);
cwist_error_t __wrap_cwist_sstring_assign(cwist_sstring *str, const char *data) {
    if (atomic_load(&fail_body))
        return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_sstring_assign(str, data);
}
cwist_error_t __real_cwist_sstring_assign_len(cwist_sstring *str, const char *data, size_t len);
cwist_error_t __wrap_cwist_sstring_assign_len(cwist_sstring *str, const char *data, size_t len) {
    if (atomic_load(&fail_body))
        return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_sstring_assign_len(str, data, len);
}
#endif

#define TEST_PORT 19997
#define TEST_HOST "127.0.0.1"

/* --- Server side --------------------------------------------------------- */

static _Atomic int g_response_jobs = 0;
static _Atomic int g_response_done = 0;
static _Atomic int g_response_wins = 0;

static void respond_later_job(void *arg) {
    cwist_async *a = (cwist_async *)arg;
    if (cwist_async_respond(a, CWIST_HTTP_OK, "text/plain", "deferred-body", 13)) {
        atomic_fetch_add(&g_response_wins, 1);
    }
    cwist_async_release(a);
    atomic_fetch_add(&g_response_done, 1);
}

static void schedule_respond(cwist_http_request *req, cwist_async *a, uint64_t delay_ms) {
    cwist_scheduler_t *s = cwist_app_get_scheduler(req->app);
    cwist_async_retain(a);
    if (!s || !cwist_scheduler_schedule(s, respond_later_job, a, delay_ms)) {
        cwist_async_release(a);
        cwist_async_abort(a, CWIST_HTTP_INTERNAL_ERROR);
    } else {
        atomic_fetch_add(&g_response_jobs, 1);
    }
}

static void defer200_handler(cwist_http_request *req, cwist_http_response *res) {
    cwist_async *a = cwist_async_defer(req, res);
    if (!a) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    schedule_respond(req, a, 150);
}

static void slow250_handler(cwist_http_request *req, cwist_http_response *res) {
    cwist_async *a = cwist_async_defer(req, res);
    if (!a) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    schedule_respond(req, a, 250);
}

static void timeout_handler(cwist_http_request *req, cwist_http_response *res) {
    cwist_async *a = cwist_async_defer(req, res);
    if (!a) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_async_set_timeout(a, 50);
    /* Never respond: the timeout must route a 504. */
}

static void response_before_timeout_handler(cwist_http_request *req, cwist_http_response *res) {
    cwist_async *a = cwist_async_defer(req, res);
    if (!a) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_async_set_timeout(a, 250);
    schedule_respond(req, a, 25);
}

static void timeout_before_response_handler(cwist_http_request *req, cwist_http_response *res) {
    cwist_async *a = cwist_async_defer(req, res);
    if (!a) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_async_set_timeout(a, 25);
    schedule_respond(req, a, 250);
}

static _Atomic int g_race_wins = 0;
static _Atomic int g_race_done = 0;

static void *race_thread(void *arg) {
    cwist_async *a = (cwist_async *)arg;
    if (cwist_async_respond(a, CWIST_HTTP_OK, "text/plain", "race-winner", 11)) {
        atomic_fetch_add(&g_race_wins, 1);
    }
    cwist_async_release(a);
    atomic_fetch_add(&g_race_done, 1);
    return NULL;
}

static void race_handler(cwist_http_request *req, cwist_http_response *res) {
    cwist_async *a = cwist_async_defer(req, res);
    if (!a) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    pthread_t t1, t2;
    /* Acquire both producer references before either thread can complete. */
    cwist_async_retain(a);
    cwist_async_retain(a);
    if (pthread_create(&t1, NULL, race_thread, a) != 0 ||
        pthread_create(&t2, NULL, race_thread, a) != 0) {
        _exit(1);
    }
    pthread_detach(t1);
    pthread_detach(t2);
}

/* A producer that clears res->deferred before dispatch looks (the fly.board
 * #344 pattern, made deterministic): dispatch must still hand off instead of
 * sending and destroying the response under the producer. */
static void cleared_flag_handler(cwist_http_request *req, cwist_http_response *res) {
    cwist_async *a = cwist_async_defer(req, res);
    if (!a) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    res->deferred = false;
    schedule_respond(req, a, 50);
}

static void hello_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring_assign(res->body, "second-ok");
    cwist_http_header_add(&res->headers, "Content-Type", "text/plain");
    res->status_code = CWIST_HTTP_OK;
}

/* Large deferred body: big enough that a client which never reads forces the
 * completion into the parked POLLOUT-resumable writer on the reactor path. */
#define BIG_BODY_LEN (4 * 1024 * 1024)
static char *g_big_body;

static char big_body_byte(size_t i) {
    return (char)('a' + (i % 26));
}

static void respond_big_job(void *arg) {
    cwist_async *a = (cwist_async *)arg;
    cwist_async_respond(a, CWIST_HTTP_OK, "application/octet-stream", g_big_body, BIG_BODY_LEN);
}

static void bigdefer_handler(cwist_http_request *req, cwist_http_response *res) {
    /* Force backpressure at the sender, not with a tiny client receive
     * window: draining queued TCP bytes must not outlast keep-alive. */
    int sndbuf = 4096;
    if (setsockopt(req->client_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) < 0) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_async *a = cwist_async_defer(req, res);
    if (!a) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_scheduler_t *s = cwist_app_get_scheduler(req->app);
    if (!s || !cwist_scheduler_schedule(s, respond_big_job, a, 50)) {
        cwist_async_abort(a, CWIST_HTTP_INTERNAL_ERROR);
    }
}

/* --- Client side --------------------------------------------------------- */

static int connect_to_server(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(TEST_PORT),
    };
    inet_pton(AF_INET, TEST_HOST, &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int send_all(int fd, const char *req) {
    size_t len = strlen(req), sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, req + sent, len - sent, 0);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

/* Read exactly one HTTP/1.x response (headers + Content-Length body) into
 * buf; extra pipelined bytes are preserved in *pending for the next call. */
struct client_conn {
    int fd;
    char pending[8192];
    size_t pending_len;
};

static int read_one_response(struct client_conn *c, char *buf, size_t buf_size) {
    size_t total = 0;
    size_t header_end = 0, content_length = 0;
    bool parsed = false;
    buf[0] = '\0';
    for (;;) {
        if (!parsed && c->pending_len > 0) {
            size_t copy =
                c->pending_len < buf_size - 1 - total ? c->pending_len : buf_size - 1 - total;
            memcpy(buf + total, c->pending, copy);
            total += copy;
            memmove(c->pending, c->pending + copy, c->pending_len - copy);
            c->pending_len -= copy;
            buf[total] = '\0';
        }
        if (!parsed) {
            char *he = strstr(buf, "\r\n\r\n");
            if (he) {
                header_end = (size_t)(he - buf) + 4;
                char *cl = strcasestr(buf, "Content-Length:");
                if (!cl || (size_t)(cl - buf) > header_end) return -1;
                content_length = (size_t)atoi(cl + 15);
                parsed = true;
            }
        }
        if (parsed && total >= header_end + content_length) break;
        if (total >= buf_size - 1) return -1;
        ssize_t n = recv(c->fd, buf + total, buf_size - 1 - total, 0);
        if (n <= 0) return -1;
        total += (size_t)n;
        buf[total] = '\0';
    }
    /* Stash any bytes past this response for the next read. */
    size_t used = header_end + content_length;
    if (total > used) {
        memcpy(c->pending, buf + used, total - used);
        c->pending_len = total - used;
        buf[used] = '\0';
    }
    return (int)used;
}

static bool has_code(const char *buf, const char *code) {
    char prefix[24];
    snprintf(prefix, sizeof(prefix), "HTTP/1.1 %s", code);
    return strstr(buf, prefix) != NULL;
}

#define CHECK(cond, msg)                        \
    do {                                        \
        if (!(cond)) {                          \
            fprintf(stderr, "FAIL: %s\n", msg); \
            failures++;                         \
        }                                       \
    } while (0)

static int test_apply_allocation_failure(void) {
    int failures = 0;
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) < 0) return 1;
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    cwist_async *a = req && res ? (req->client_fd = sockets[0], cwist_async_defer(req, res)) : NULL;
    if (!a) {
        cwist_http_request_destroy(req);
        cwist_http_response_destroy(res);
        close(sockets[0]);
        close(sockets[1]);
        return 1;
    }
    req->keep_alive = false;
    cwist_async_dispatch_ack(a);
#ifdef CWIST_TEST_WRAP
    atomic_store(&fail_body, 1);
    CHECK(cwist_async_respond(a, CWIST_HTTP_OK, "text/plain", "ok", 2), "complete with allocation failure");
    atomic_store(&fail_body, 0);
    char response[256];
    ssize_t n = recv(sockets[1], response, sizeof(response) - 1, 0);
    CHECK(n > 0, "read failed allocation response");
    if (n > 0) {
        response[n] = '\0';
        CHECK(strstr(response, " 500 ") != NULL, "partial result becomes HTTP 500");
    }
#endif
    close(sockets[1]);
    return failures;
}

/* cwist_async_wait_dispatched(): a producer on another thread blocks until
 * the dispatch ack, while the dispatch thread itself never waits. */
static atomic_int g_wait_stage;

static void *wait_dispatched_producer(void *arg) {
    cwist_async *a = (cwist_async *)arg;
    atomic_store(&g_wait_stage, 1);
    cwist_async_wait_dispatched(a);
    atomic_store(&g_wait_stage, 2);
    return NULL;
}

static int test_wait_dispatched(void) {
    int failures = 0;
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) < 0) return 1;
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    cwist_async *a = req && res ? (req->client_fd = sockets[0], cwist_async_defer(req, res)) : NULL;
    if (!a) {
        cwist_http_request_destroy(req);
        cwist_http_response_destroy(res);
        close(sockets[0]);
        close(sockets[1]);
        return 1;
    }
    req->keep_alive = false;
    cwist_async_wait_dispatched(NULL);
    cwist_async_wait_dispatched(a); /* dispatch thread: returns at once */

    atomic_store(&g_wait_stage, 0);
    pthread_t producer;
    CHECK(pthread_create(&producer, NULL, wait_dispatched_producer, a) == 0,
          "start waiting producer");
    while (atomic_load(&g_wait_stage) < 1) {
    }
    usleep(50 * 1000);
    CHECK(atomic_load(&g_wait_stage) == 1, "producer waits for the dispatch ack");
    cwist_async_dispatch_ack(a);
    pthread_join(producer, NULL);
    CHECK(atomic_load(&g_wait_stage) == 2, "producer resumes after the dispatch ack");

    CHECK(cwist_async_respond(a, CWIST_HTTP_OK, "text/plain", "ok", 2), "complete after wait");
    close(sockets[1]);
    return failures;
}

/* cwist_async_dispatch_take() answers from what cwist_async_defer() recorded
 * on this thread, whatever the public fields say. */
static int test_dispatch_take(void) {
    int failures = 0;
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) < 0) return 1;
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    cwist_http_response *plain = cwist_http_response_create();
    cwist_async *a = req && res ? (req->client_fd = sockets[0], cwist_async_defer(req, res)) : NULL;
    if (!a || !plain) {
        cwist_http_request_destroy(req);
        cwist_http_response_destroy(res);
        cwist_http_response_destroy(plain);
        close(sockets[0]);
        close(sockets[1]);
        return 1;
    }
    req->keep_alive = false;
    CHECK(cwist_async_res_deferred(res), "deferred response reads as deferred");
    CHECK(!cwist_async_res_deferred(plain), "other response reads as not deferred");
    CHECK(cwist_async_dispatch_take(plain) == NULL, "take ignores a response it did not defer");

    plain->deferred = true;
    CHECK(cwist_async_dispatch_take(plain) == NULL,
          "a hand-set res->deferred without defer is not a handoff");
    plain->deferred = false;
    cwist_http_response_destroy(plain);
    /* Acknowledge and abort so the handle releases req/res. */
    cwist_async_dispatch_ack(a);
    cwist_async_abort(a, CWIST_HTTP_INTERNAL_ERROR);
    close(sockets[1]);
    return failures;
}

/* A cleared flag before take still yields the recorded handle. */
static int test_dispatch_take_cleared(void) {
    int failures = 0;
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) < 0) return 1;
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    cwist_async *a = req && res ? (req->client_fd = sockets[0], cwist_async_defer(req, res)) : NULL;
    if (!a) {
        cwist_http_request_destroy(req);
        cwist_http_response_destroy(res);
        close(sockets[0]);
        close(sockets[1]);
        return 1;
    }
    req->keep_alive = false;
    res->deferred = false;
    CHECK(cwist_async_res_deferred(res), "pending handoff reads as deferred on dispatch");
    CHECK(cwist_async_dispatch_take(res) == a, "take returns the handle despite the cleared flag");
    CHECK(cwist_async_dispatch_take(res) == NULL, "take forgets the handoff");
    res->deferred = true;
    cwist_async_dispatch_ack(a);
    CHECK(cwist_async_respond(a, CWIST_HTTP_OK, "text/plain", "ok", 2), "complete after take");
    close(sockets[1]);
    return failures;
}

/* Synchronous completion destroys req/res before the losing calls run. */
static int test_retained_completion(void) {
    int failures = 0;
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) < 0) return 1;
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    if (!req || !res) {
        cwist_http_request_destroy(req);
        cwist_http_response_destroy(res);
        close(sockets[0]);
        close(sockets[1]);
        return 1;
    }
    req->client_fd = sockets[0];
    req->keep_alive = false;
    cwist_async *a = cwist_async_defer(req, res);
    if (!a) {
        cwist_http_request_destroy(req);
        cwist_http_response_destroy(res);
        close(sockets[0]);
        close(sockets[1]);
        return 1;
    }
    CHECK(cwist_async_retain(a) == a, "retain returns the live handle");
    cwist_async_dispatch_ack(a);
    CHECK(cwist_async_respond(a, CWIST_HTTP_OK, "text/plain", "ok", 2),
          "first synchronous completion wins");
    CHECK(!cwist_async_respond(a, CWIST_HTTP_OK, NULL, NULL, 0),
          "late respond safely loses after completion");
    CHECK(!cwist_async_abort(a, CWIST_HTTP_INTERNAL_ERROR),
          "late abort safely loses after completion");
    cwist_http_response *loser = cwist_http_response_create();
    CHECK(loser != NULL, "allocate losing caller-owned response");
    if (loser) {
        CHECK(!cwist_async_respond_with(a, loser), "late respond_with safely loses");
        cwist_http_response_destroy(loser);
    }
    cwist_async_release(a);
    close(sockets[1]);
    return failures;
}

/* #1911 Finding 4: coalesced flush failure followed by dispatch_ack() then
 * cwist_async_abort() must never UAF the handle, even when a producer already
 * published before dispatch_ack(). */
static int test_coalesce_broken_post_ack_abort(void) {
    int failures = 0;
    for (int scenario = 0; scenario < 3; scenario++) {
        int sockets[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) < 0) return 1;
        close(sockets[1]); /* peer closed -> coalesce flush fails */

        cwist_http_async_conn_t aconn;
        memset(&aconn, 0, sizeof(aconn));
        aconn.fd = sockets[0];
        CHECK(cwist_http_coalesce_append(&aconn, "HTTP/1.1 200 OK\r\n\r\n", 19) == 0,
              "stage coalesced bytes");

        cwist_http_request *req = cwist_http_request_create();
        cwist_http_response *res = cwist_http_response_create();
        if (!req || !res) {
            cwist_http_request_destroy(req);
            cwist_http_response_destroy(res);
            cwist_free(aconn.obuf);
            close(sockets[0]);
            return 1;
        }
        req->client_fd = sockets[0];
        req->keep_alive = true;
        req->async_conn = &aconn;
        cwist_async *a = cwist_async_defer(req, res);
        CHECK(a != NULL, "defer handle created");
        if (a) {
            if (scenario == 0) {
                /* Producer completes before dispatch_ack(); broken flush happens
                 * before dispatch_ack(), then post-ack abort runs. */
                CHECK(cwist_async_respond(a, CWIST_HTTP_OK, "text/plain", "early", 5),
                      "early producer publish succeeds");
                bool broken = cwist_http_coalesce_flush_blocking(sockets[0], &aconn) != 0;
                CHECK(broken, "coalesce flush fails on closed peer");
                cwist_async_dispatch_ack(a);
                CHECK(!cwist_async_abort(a, CWIST_HTTP_INTERNAL_ERROR),
                      "post-ack abort safely loses without UAF");
            } else if (scenario == 1) {
                /* No producer yet; broken flush -> dispatch_ack -> post-ack abort. */
                bool broken = cwist_http_coalesce_flush_blocking(sockets[0], &aconn) != 0;
                CHECK(broken, "coalesce flush fails on closed peer (unclaimed)");
                cwist_async_dispatch_ack(a);
                CHECK(!cwist_async_abort(a, CWIST_HTTP_INTERNAL_ERROR),
                      "post-ack abort after pre-acked broken flush is safe");
            } else {
                /* Abort called before dispatch_ack (fixed caller order). */
                bool broken = cwist_http_coalesce_flush_blocking(sockets[0], &aconn) != 0;
                CHECK(broken, "coalesce flush fails on closed peer (pre-ack abort)");
                CHECK(cwist_async_abort(a, CWIST_HTTP_INTERNAL_ERROR),
                      "pre-ack abort succeeds");
                cwist_async_dispatch_ack(a);
            }
        }
        cwist_free(aconn.obuf);
    }
    return failures;
}

int main(void) {
    printf("Testing deferred responses (async handlers)...\n");

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }

    if (pid == 0) {
        /* The app scheduler's threads do not survive the per-worker fork, so
         * keep the server single-process for the deferred-response tests. */
        setenv("CWIST_WORKERS", "1", 1);
        cwist_app *app = cwist_app_create();
        if (!app) _exit(1);
        cwist_app_use_scheduler(app, 1, 16);
        cwist_app_get(app, "/defer200", defer200_handler);
        cwist_app_get(app, "/slow250", slow250_handler);
        cwist_app_get(app, "/timeout", timeout_handler);
        cwist_app_get(app, "/response-before-timeout", response_before_timeout_handler);
        cwist_app_get(app, "/timeout-before-response", timeout_before_response_handler);
        cwist_app_get(app, "/race", race_handler);
        cwist_app_get(app, "/hello", hello_handler);
        cwist_app_get(app, "/cleared-flag", cleared_flag_handler);
        cwist_app_get(app, "/bigdefer", bigdefer_handler);
        g_big_body = malloc(BIG_BODY_LEN);
        if (!g_big_body) _exit(1);
        for (size_t i = 0; i < BIG_BODY_LEN; i++) g_big_body[i] = big_body_byte(i);
        g_cwist_drain_timeout_sec = 1;
        int rc = cwist_app_listen(app, TEST_PORT);
        int wins = atomic_load(&g_race_wins);
        int done = atomic_load(&g_race_done);
        int jobs = atomic_load(&g_response_jobs);
        int responses_done = atomic_load(&g_response_done);
        int responses_won = atomic_load(&g_response_wins);
        cwist_app_destroy(app);
        /* Every producer must have finished, and exactly the response queued
         * after its timeout must have lost the completion race. */
        _exit(rc == 0 && wins == 1 && done == 2 && jobs == responses_done &&
                      responses_won == jobs - 1
                  ? 0
                  : 1);
    }

    usleep(400000);
    int failures = 0;
    char buf[8192];

    /* 1. Basic deferred response. */
    {
        struct client_conn c = {.fd = connect_to_server(), .pending_len = 0};
        CHECK(c.fd >= 0, "connect for basic defer");
        if (c.fd >= 0) {
            send_all(c.fd, "GET /defer200 HTTP/1.1\r\nHost: localhost\r\n\r\n");
            int n = read_one_response(&c, buf, sizeof(buf));
            CHECK(n > 0 && has_code(buf, "200"), "basic defer returns 200");
            CHECK(strstr(buf, "deferred-body") != NULL, "basic defer body");
            close(c.fd);
        }
    }

    /* 2. Reactor/pool not blocked while a request is deferred. */
    {
        struct client_conn slow = {.fd = connect_to_server(), .pending_len = 0};
        CHECK(slow.fd >= 0, "connect for concurrency (slow)");
        struct client_conn fast = {.fd = connect_to_server(), .pending_len = 0};
        CHECK(fast.fd >= 0, "connect for concurrency (fast)");
        if (slow.fd >= 0 && fast.fd >= 0) {
            send_all(slow.fd, "GET /slow250 HTTP/1.1\r\nHost: localhost\r\n\r\n");
            send_all(fast.fd, "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
            int n = read_one_response(&fast, buf, sizeof(buf));
            CHECK(n > 0 && has_code(buf, "200") && strstr(buf, "second-ok"),
                  "second connection served during defer");
            n = read_one_response(&slow, buf, sizeof(buf));
            CHECK(n > 0 && has_code(buf, "200") && strstr(buf, "deferred-body"),
                  "slow deferred response completes");
        }
        if (slow.fd >= 0) close(slow.fd);
        if (fast.fd >= 0) close(fast.fd);
    }

    /* 3. Keep-alive: second request on the same connection after a defer. */
    {
        struct client_conn c = {.fd = connect_to_server(), .pending_len = 0};
        CHECK(c.fd >= 0, "connect for keep-alive");
        if (c.fd >= 0) {
            send_all(c.fd, "GET /defer200 HTTP/1.1\r\nHost: localhost\r\n\r\n");
            int n = read_one_response(&c, buf, sizeof(buf));
            CHECK(n > 0 && has_code(buf, "200"), "keep-alive deferred response");
            send_all(c.fd, "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
            n = read_one_response(&c, buf, sizeof(buf));
            CHECK(n > 0 && has_code(buf, "200") && strstr(buf, "second-ok"),
                  "second request on kept-alive connection");
            close(c.fd);
        }
    }

    /* 4. Timeout: never-responded defer answers 504. */
    {
        struct client_conn c = {.fd = connect_to_server(), .pending_len = 0};
        CHECK(c.fd >= 0, "connect for timeout");
        if (c.fd >= 0) {
            send_all(c.fd, "GET /timeout HTTP/1.1\r\nHost: localhost\r\n\r\n");
            int n = read_one_response(&c, buf, sizeof(buf));
            CHECK(n > 0 && has_code(buf, "504"), "timeout returns 504");
            close(c.fd);
        }
    }

    /* Check both timeout/response orderings, including each late callback. */
    {
        const char *paths[] = {"/response-before-timeout", "/timeout-before-response"};
        const char *codes[] = {"200", "504"};
        for (size_t i = 0; i < 2; i++) {
            struct client_conn c = {.fd = connect_to_server(), .pending_len = 0};
            CHECK(c.fd >= 0, "connect for response/timeout competition");
            if (c.fd < 0) continue;
            char request[256];
            snprintf(request, sizeof(request), "GET %s HTTP/1.1\r\nHost: localhost\r\n\r\n",
                     paths[i]);
            send_all(c.fd, request);
            int n = read_one_response(&c, buf, sizeof(buf));
            CHECK(n > 0 && has_code(buf, codes[i]), "expected response/timeout winner");
            usleep(350000);
            send_all(c.fd, "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
            n = read_one_response(&c, buf, sizeof(buf));
            CHECK(n > 0 && strstr(buf, "second-ok"), "late callback leaves connection reusable");
            close(c.fd);
        }
    }

    /* 5. One-shot race: two threads respond; exactly one response arrives. */
    {
        struct client_conn c = {.fd = connect_to_server(), .pending_len = 0};
        CHECK(c.fd >= 0, "connect for race");
        if (c.fd >= 0) {
            send_all(c.fd, "GET /race HTTP/1.1\r\nHost: localhost\r\n\r\n");
            int n = read_one_response(&c, buf, sizeof(buf));
            CHECK(n > 0 && has_code(buf, "200") && strstr(buf, "race-winner"),
                  "race produces exactly one response");
            close(c.fd);
        }
    }

    /* 6. Pipeline ordering: first request defers, second must not jump ahead.
     * Both modes: C1M keeps the bytes in its receive stash; the classic pool
     * copies them onto the async handle before the ack and resumes with them
     * after the deferred response, instead of losing them with its stack
     * buffer (the second request used to hang until the client gave up). */
    {
        struct client_conn c = {.fd = connect_to_server(), .pending_len = 0};
        CHECK(c.fd >= 0, "connect for pipelining");
        if (c.fd >= 0) {
            send_all(c.fd, "GET /defer200 HTTP/1.1\r\nHost: localhost\r\n\r\n"
                           "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
            int n = read_one_response(&c, buf, sizeof(buf));
            CHECK(n > 0 && strstr(buf, "deferred-body") != NULL,
                  "pipelined first response is the deferred one");
            n = read_one_response(&c, buf, sizeof(buf));
            CHECK(n > 0 && strstr(buf, "second-ok") != NULL, "pipelined second response in order");
            close(c.fd);
        }
    }

    /* 7. Slow client: a large deferred response cannot drain immediately, so
     * the completion parks the remainder on POLLOUT; once the client starts
     * reading, the full body must arrive and keep-alive must still work. */
    {
        int fd = connect_to_server();
        CHECK(fd >= 0, "connect for slow-client park");
        if (fd >= 0) {
            send_all(fd, "GET /bigdefer HTTP/1.1\r\nHost: localhost\r\n\r\n");
            /* Do not read: the server's send buffer fills and the deferred
             * completion must park instead of blocking a worker/reactor. */
            usleep(500000);

            char hdr[4096];
            size_t hlen = 0;
            size_t header_end = 0;
            while (!header_end && hlen < sizeof(hdr) - 1) {
                ssize_t n = recv(fd, hdr + hlen, sizeof(hdr) - 1 - hlen, 0);
                if (n <= 0) break;
                hlen += (size_t)n;
                hdr[hlen] = '\0';
                char *he = strstr(hdr, "\r\n\r\n");
                if (he) header_end = (size_t)(he - hdr) + 4;
            }
            CHECK(header_end > 0 && has_code(hdr, "200"), "parked response headers arrive");
            size_t content_length = 0;
            if (header_end > 0) {
                char *cl = strcasestr(hdr, "Content-Length:");
                if (cl && (size_t)(cl - hdr) < header_end) content_length = (size_t)atoi(cl + 15);
            }
            CHECK(content_length == BIG_BODY_LEN, "parked response Content-Length");

            /* Bytes past the header end are already body. */
            uint64_t sum = 0;
            size_t got = 0;
            for (size_t i = header_end; i < hlen; i++) sum += (unsigned char)hdr[i];
            got = hlen - header_end;
            char chunk[16384];
            while (got < content_length) {
                ssize_t n = recv(fd, chunk, sizeof(chunk), 0);
                if (n <= 0) break;
                for (ssize_t i = 0; i < n; i++) sum += (unsigned char)chunk[i];
                got += (size_t)n;
            }
            uint64_t expected = 0;
            for (size_t i = 0; i < BIG_BODY_LEN; i++) expected += (unsigned char)big_body_byte(i);
            CHECK(got == (size_t)BIG_BODY_LEN && sum == expected,
                  "parked writer delivers the full body intact");

            /* Keep-alive rearm after the parked writer drains. */
            struct client_conn c = {.fd = fd, .pending_len = 0};
            send_all(fd, "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
            int n = read_one_response(&c, buf, sizeof(buf));
            CHECK(n > 0 && has_code(buf, "200") && strstr(buf, "second-ok"),
                  "connection reusable after parked write drains");
            close(fd);
        }
    }

    /* Dispatch decides the handoff, not res->deferred. */
    {
        struct client_conn c = {.fd = connect_to_server(), .pending_len = 0};
        CHECK(c.fd >= 0, "connect for cleared deferred flag");
        if (c.fd >= 0) {
            send_all(c.fd, "GET /cleared-flag HTTP/1.1\r\nHost: localhost\r\n\r\n");
            int n = read_one_response(&c, buf, sizeof(buf));
            CHECK(n > 0 && has_code(buf, "200") && strstr(buf, "deferred-body"),
                  "cleared res->deferred still hands the exchange to the producer");
            send_all(c.fd, "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
            n = read_one_response(&c, buf, sizeof(buf));
            CHECK(n > 0 && has_code(buf, "200") && strstr(buf, "second-ok"),
                  "keep-alive after a cleared deferred flag");
            close(c.fd);
        }
    }

    kill(pid, SIGTERM);
    int status;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "FAIL: server child exited abnormally (status=%d)\n", status);
        failures++;
    }

    failures += test_retained_completion();
    failures += test_apply_allocation_failure();
    failures += test_wait_dispatched();
    failures += test_dispatch_take();
    failures += test_dispatch_take_cleared();
    failures += test_coalesce_broken_post_ack_abort();
    if (failures == 0) {
        printf("All async defer tests passed.\n");
        return 0;
    }
    fprintf(stderr, "%d async defer test(s) failed.\n", failures);
    return 1;
}
