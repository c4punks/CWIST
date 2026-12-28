/**
 * @file test_http2_holds.c
 * @brief In-process tests for the HTTP/2 session: which waits keep a pool
 *        thread, and what a closing connection waits for.
 *
 * The test includes http2.c, so it can call the session code directly and
 * replace the system calls that the code makes. No socket, no port and no TLS
 * peer is involved.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "../src/net/http/http2.c"

/* No assert(): the checks must stay active under -DNDEBUG. */
#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            exit(1);                                                                 \
        }                                                                            \
    } while (0)

/* --- Handler jobs of a connection that closes --- */

typedef struct gate {
    pthread_mutex_t mu;
    pthread_cond_t cond;
    bool entered;
    bool open;
} gate;

static gate g_gate = {.mu = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER};

/* Like an SSE handler, it runs until the test ends its connection. */
static void gate_handler(void *ctx, cwist_http_request *req, cwist_http_response *res) {
    gate *g = (gate *)ctx;
    (void)req;
    (void)res;
    pthread_mutex_lock(&g->mu);
    g->entered = true;
    pthread_cond_broadcast(&g->cond);
    while (!g->open) pthread_cond_wait(&g->cond, &g->mu);
    pthread_mutex_unlock(&g->mu);
}

static void gate_wait_entered(gate *g) {
    pthread_mutex_lock(&g->mu);
    while (!g->entered) pthread_cond_wait(&g->cond, &g->mu);
    pthread_mutex_unlock(&g->mu);
}

static void gate_open(gate *g) {
    pthread_mutex_lock(&g->mu);
    g->open = true;
    pthread_cond_broadcast(&g->cond);
    pthread_mutex_unlock(&g->mu);
}

static char g_ran[16];
static _Atomic size_t g_ran_len;

static void record_handler(void *ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    (void)res;
    size_t at = atomic_fetch_add(&g_ran_len, 1);
    if (at < sizeof(g_ran)) g_ran[at] = *(const char *)ctx;
}

static void conn_open(h2_conn *hc) {
    h2_conn_init(hc, NULL);
    hc->async_q = cwist_h2_async_queue_create();
    CHECK(hc->async_q != NULL);
}

/* Hand a complete request to the handler pool as the frame loop does. */
static void conn_request(h2_conn *hc, uint32_t stream_id, cwist_http2_request_handler_func handler,
                         void *ctx) {
    h2_stream *s = h2_stream_create(hc, stream_id);
    CHECK(s != NULL);
    s->req = cwist_http_request_create();
    CHECK(s->req != NULL);
    s->remote_closed = true;
    CHECK(h2_dispatch(hc, s, handler, ctx) == 0);
}

static uint32_t conn_jobs(h2_conn *hc) {
    pthread_mutex_lock(&hc->async_q->mu);
    uint32_t n = hc->async_q->jobs_active;
    pthread_mutex_unlock(&hc->async_q->mu);
    return n;
}

/* The only handler thread runs a handler that ends with its own connection.
 * Another connection with requests in the queue must be able to close first:
 * a shutdown closes them one after the other. */
static void test_close_does_not_wait_for_queued_handlers(void) {
    static h2_conn held, closing, other;
    conn_open(&held);
    conn_open(&closing);
    conn_open(&other);

    conn_request(&held, 1, gate_handler, &g_gate);
    gate_wait_entered(&g_gate);
    /* Two slots per connection (main): two jobs of the closing connection are
     * in the shared queue and the third is in its own backlog. */
    conn_request(&closing, 1, record_handler, "x");
    conn_request(&other, 1, record_handler, "a");
    conn_request(&closing, 3, record_handler, "x");
    conn_request(&other, 3, record_handler, "b");
    conn_request(&closing, 5, record_handler, "x");
    conn_request(&other, 5, record_handler, "c");
    CHECK(conn_jobs(&closing) == 2);

    h2_conn_destroy(&closing);

    /* The handler that was running is not affected, and the other connection
     * keeps its requests in order. */
    CHECK(conn_jobs(&held) == 1);
    CHECK(conn_jobs(&other) == 2);
    CHECK(atomic_load(&g_ran_len) == 0);
    gate_open(&g_gate);
    while (conn_jobs(&held) > 0 || conn_jobs(&other) > 0) usleep(1000);
    CHECK(atomic_load(&g_ran_len) == 3);
    CHECK(memcmp(g_ran, "abc", 3) == 0);

    /* The pool still takes work after the removal. */
    conn_request(&other, 7, record_handler, "d");
    while (conn_jobs(&other) > 0) usleep(1000);
    CHECK(atomic_load(&g_ran_len) == 4 && g_ran[3] == 'd');

    h2_conn_destroy(&held);
    h2_conn_destroy(&other);
}

int main(void) {
    /* A wait that never ends is the failure these tests look for. */
    alarm(60);
    setenv("CWIST_HTTP2_HANDLER_THREADS", "1", 1);
    setenv("CWIST_HTTP2_CONN_HANDLERS", "2", 1);

    printf("test_close_does_not_wait_for_queued_handlers\n");
    test_close_does_not_wait_for_queued_handlers();

    printf("All HTTP/2 hold tests passed.\n");
    return 0;
}
