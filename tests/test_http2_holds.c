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

/* Every header that http2.c includes, before the replacements below. */
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/eventfd.h>
#endif
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <cwist/net/http/https.h>
#include "../src/net/http/async_internal.h"

/* Descriptor of the connection under test. It names no open file: every call
 * on it ends in the functions below, and other descriptors go to the system. */
#define FAKE_FD 1000003

static int fake_clock_gettime(clockid_t clock, struct timespec *ts);
static int fake_poll(struct pollfd *fds, nfds_t n, int timeout_ms);
static ssize_t fake_read(int fd, void *buf, size_t len);
static ssize_t fake_recv(int fd, void *buf, size_t len, int flags);
static ssize_t fake_write(int fd, const void *buf, size_t len);
static ssize_t fake_send(int fd, const void *buf, size_t len, int flags);
static int fake_fcntl(int fd, int cmd, int arg);
static int fake_shutdown(int fd, int how);
static int fake_setsockopt(int fd, int level, int name, const void *val, socklen_t len);
static bool fake_conn_idle(cwist_https_connection *conn);
static bool fake_park_session(cwist_https_connection *conn, uint64_t wait_ms, int wake_fd);
static bool fake_yield(cwist_https_connection *conn);

#define clock_gettime(clock, ts) fake_clock_gettime(clock, ts)
#define poll(fds, n, timeout) fake_poll(fds, n, timeout)
#define read(fd, buf, len) fake_read(fd, buf, len)
#define recv(fd, buf, len, flags) fake_recv(fd, buf, len, flags)
#define write(fd, buf, len) fake_write(fd, buf, len)
#define send(fd, buf, len, flags) fake_send(fd, buf, len, flags)
#define fcntl(fd, cmd, arg) fake_fcntl(fd, cmd, arg)
#define shutdown(fd, how) fake_shutdown(fd, how)
#define setsockopt(fd, level, name, val, len) fake_setsockopt(fd, level, name, val, len)
#define cwist_https_conn_idle(conn) fake_conn_idle(conn)
#define cwist_https_park_session(conn, wait, wake) fake_park_session(conn, wait, wake)
#define cwist_https_yield(conn) fake_yield(conn)

#include "../src/net/http/http2.c"

#undef clock_gettime
#undef poll
#undef read
#undef recv
#undef write
#undef send
#undef fcntl
#undef shutdown
#undef setsockopt
#undef cwist_https_conn_idle
#undef cwist_https_park_session
#undef cwist_https_yield

/* No assert(): the checks must stay active under -DNDEBUG. */
#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            exit(1);                                                                 \
        }                                                                            \
    } while (0)

/* --- One connection on a fake clock --- */

/* Client bytes that arrive at one point in time. */
typedef struct segment {
    struct segment *next;
    uint64_t at_ms;
    size_t len;
    size_t off;
    unsigned char data[];
} segment;

/* A frame that the server sent. */
typedef struct sent_frame {
    uint64_t at_ms;
    uint32_t stream_id;
    uint32_t len;
    uint8_t type;
    uint8_t flags;
} sent_frame;

static struct {
    _Atomic uint64_t now_ms;
    cwist_https_connection conn;
    segment *in;      /* by arrival time */
    uint64_t eof_ms;  /* the client closes; 0 = it does not */
    uint64_t rtt_ms;  /* PINGs are answered this much later; 0 = never */
    bool pool_waits;  /* other connections wait for a pool thread */
    unsigned char out[1 << 20]; /* server bytes */
    size_t out_len;
    size_t out_parsed;
    sent_frame sent[1 << 15];
    size_t sent_count;
    /* What the session did with its pool thread. */
    uint64_t held_ms; /* time that a thread waited in poll() */
    unsigned parks;
    unsigned yields;
    bool parked;
    bool requeued;
    uint64_t park_end_ms;
    uint32_t srtt_us; /* the estimate of the session, last seen in poll() */
} net;

static uint64_t now_ms(void) {
    return atomic_load(&net.now_ms);
}

static void net_reset(void) {
    while (net.in) {
        segment *next = net.in->next;
        free(net.in);
        net.in = next;
    }
    uint64_t now = now_ms();
    memset(&net, 0, sizeof(net));
    /* The clock goes on: http2.c treats 0 as "no deadline". */
    atomic_store(&net.now_ms, now + 1000000);
    net.conn.fd = FAKE_FD;
    /* Not NULL marks a connection that the HTTPS pool serves. */
    net.conn.pool_handler = (void (*)(cwist_https_connection *, void *))net_reset;
}

static void client_sends(uint64_t at_ms, const void *data, size_t len) {
    segment *seg = (segment *)malloc(sizeof(*seg) + len);
    CHECK(seg != NULL);
    seg->at_ms = at_ms;
    seg->len = len;
    seg->off = 0;
    memcpy(seg->data, data, len);
    segment **pp = &net.in;
    while (*pp && (*pp)->at_ms <= at_ms) pp = &(*pp)->next;
    seg->next = *pp;
    *pp = seg;
}

static size_t frame_put(unsigned char *out, uint8_t type, uint8_t flags, uint32_t stream_id,
                        const void *payload, size_t len) {
    h2_make_frame_header(out, (uint32_t)len, type, flags, stream_id);
    if (len > 0) memcpy(out + CWIST_HTTP2_FRAME_HEADER_SIZE, payload, len);
    return CWIST_HTTP2_FRAME_HEADER_SIZE + len;
}

static void client_frame(uint64_t at_ms, uint8_t type, uint8_t flags, uint32_t stream_id,
                         const void *payload, size_t len) {
    static unsigned char buf[CWIST_HTTP2_FRAME_HEADER_SIZE + CWIST_HTTP2_MAX_FRAME_SIZE];
    CHECK(len <= CWIST_HTTP2_MAX_FRAME_SIZE);
    client_sends(at_ms, buf, frame_put(buf, type, flags, stream_id, payload, len));
}

/* Preface and an empty SETTINGS frame. */
static void client_starts(uint64_t at_ms) {
    client_sends(at_ms, CWIST_HTTP2_CONNECTION_PREFACE, CWIST_HTTP2_CONNECTION_PREFACE_LEN);
    client_frame(at_ms, CWIST_HTTP2_FRAME_SETTINGS, 0, 0, NULL, 0);
}

/* :method GET or POST, :scheme http, :path /, :authority h */
static const unsigned char get_block[] = {0x82, 0x86, 0x84, 0x01, 0x01, 'h'};

/* Bytes that arrived until now, or the end of the input. */
static bool input_ready(void) {
    return (net.in && net.in->at_ms <= now_ms()) || (net.eof_ms && net.eof_ms <= now_ms());
}

static uint64_t input_next_ms(void) {
    uint64_t next = net.in ? net.in->at_ms : UINT64_MAX;
    if (net.eof_ms && net.eof_ms < next) next = net.eof_ms;
    return next;
}

static int fake_clock_gettime(clockid_t clock, struct timespec *ts) {
    if (clock != CLOCK_MONOTONIC) return clock_gettime(clock, ts);
    uint64_t now = now_ms();
    ts->tv_sec = (time_t)(now / 1000);
    ts->tv_nsec = (long)(now % 1000) * 1000000L;
    return 0;
}

static ssize_t fake_read(int fd, void *buf, size_t len) {
    if (fd != FAKE_FD) return read(fd, buf, len);
    if (net.in && net.in->at_ms <= now_ms()) {
        segment *seg = net.in;
        size_t n = seg->len - seg->off;
        if (n > len) n = len;
        memcpy(buf, seg->data + seg->off, n);
        seg->off += n;
        if (seg->off == seg->len) {
            net.in = seg->next;
            free(seg);
        }
        return (ssize_t)n;
    }
    if (net.eof_ms && net.eof_ms <= now_ms()) return 0;
    errno = EAGAIN;
    return -1;
}

static ssize_t fake_recv(int fd, void *buf, size_t len, int flags) {
    CHECK(fd == FAKE_FD);
    (void)flags;
    return fake_read(fd, buf, len);
}

static ssize_t fake_write(int fd, const void *buf, size_t len) {
    if (fd != FAKE_FD) return write(fd, buf, len);
    CHECK(len <= sizeof(net.out) - net.out_len);
    memcpy(net.out + net.out_len, buf, len);
    net.out_len += len;
    while (net.out_len - net.out_parsed >= CWIST_HTTP2_FRAME_HEADER_SIZE) {
        const unsigned char *f = net.out + net.out_parsed;
        uint32_t flen = h2_get_u24(f);
        if (net.out_len - net.out_parsed < CWIST_HTTP2_FRAME_HEADER_SIZE + flen) break;
        CHECK(net.sent_count < sizeof(net.sent) / sizeof(net.sent[0]));
        net.sent[net.sent_count++] = (sent_frame){.at_ms = now_ms(),
                                                  .stream_id = h2_get_u31(f + 5),
                                                  .len = flen,
                                                  .type = f[3],
                                                  .flags = f[4]};
        if (f[3] == CWIST_HTTP2_FRAME_PING && !(f[4] & CWIST_HTTP2_FLAG_ACK) && net.rtt_ms)
            client_frame(now_ms() + net.rtt_ms, CWIST_HTTP2_FRAME_PING, CWIST_HTTP2_FLAG_ACK, 0,
                         f + CWIST_HTTP2_FRAME_HEADER_SIZE, flen);
        net.out_parsed += CWIST_HTTP2_FRAME_HEADER_SIZE + flen;
    }
    if (net.out_parsed == net.out_len) net.out_parsed = net.out_len = 0;
    return (ssize_t)len;
}

static ssize_t fake_send(int fd, const void *buf, size_t len, int flags) {
    CHECK(fd == FAKE_FD);
    (void)flags;
    return fake_write(fd, buf, len);
}

static int fake_fcntl(int fd, int cmd, int arg) {
    if (fd != FAKE_FD) return fcntl(fd, cmd, arg);
    return cmd == F_GETFL ? O_NONBLOCK : 0;
}

static int fake_shutdown(int fd, int how) {
    CHECK(fd == FAKE_FD);
    (void)how;
    return 0;
}

static int fake_setsockopt(int fd, int level, int name, const void *val, socklen_t len) {
    CHECK(fd == FAKE_FD);
    (void)level;
    (void)name;
    (void)val;
    (void)len;
    return 0;
}

/* Handlers of the connection that still run on their (real) thread. */
static bool handlers_run(void) {
    h2_session *st = (h2_session *)net.conn.proto_state;
    if (!st) return false;
    cwist_h2_async_queue *q = st->hc.async_q;
    pthread_mutex_lock(&q->mu);
    bool run = q->jobs_active > 0;
    pthread_mutex_unlock(&q->mu);
    return run;
}

/* The clock moves only here and while the connection is parked. A handler
 * takes no time on it. */
static int fake_poll(struct pollfd *fds, nfds_t n, int timeout_ms) {
    uint64_t end = now_ms() + (uint64_t)timeout_ms;
    CHECK(timeout_ms >= 0);
    if (net.conn.proto_state) net.srtt_us = ((h2_session *)net.conn.proto_state)->hc.fc.srtt_us;
    for (;;) {
        int ready = 0;
        for (nfds_t i = 0; i < n; i++) {
            fds[i].revents = 0;
            if (fds[i].fd == FAKE_FD) {
                if (input_ready()) fds[i].revents |= fds[i].events & POLLIN;
                fds[i].revents |= fds[i].events & POLLOUT;
            } else {
                int wait = i > 0 && now_ms() < end && !input_ready() && handlers_run() ? 10 : 0;
                CHECK(poll(&fds[i], 1, wait) >= 0);
            }
            if (fds[i].revents) ready++;
        }
        if (ready || now_ms() >= end) return ready;
        if (n > 1 && handlers_run()) continue;
        uint64_t next = input_next_ms() < end ? input_next_ms() : end;
        net.held_ms += next - now_ms();
        atomic_store(&net.now_ms, next);
    }
}

static bool fake_conn_idle(cwist_https_connection *conn) {
    return conn->buf_len == 0 && !input_ready();
}

static bool fake_park_session(cwist_https_connection *conn, uint64_t wait_ms, int wake_fd) {
    CHECK(conn == &net.conn && conn->proto_state != NULL);
    (void)wake_fd;
    if (!conn->pool_handler) return false;
    net.parked = true;
    net.parks++;
    net.park_end_ms = now_ms() + wait_ms;
    return true;
}

static bool fake_yield(cwist_https_connection *conn) {
    CHECK(conn == &net.conn && conn->proto_state != NULL);
    if (!conn->pool_handler || !net.pool_waits) return false;
    net.requeued = true;
    net.yields++;
    return true;
}

static char g_body[200000];
static size_t g_response_len;
static size_t g_requests;
static size_t g_request_body;

static void net_handler(void *ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)ctx;
    g_requests++;
    g_request_body = req->body->size;
    res->status_code = CWIST_HTTP_OK;
    if (g_response_len > 0) cwist_http_response_set_body_ptr(res, g_body, g_response_len);
}

/* Serve the connection until it ends, as the pool threads and the park thread
 * do together. Returns the result of the last turn. */
static int net_serve(void) {
    for (;;) {
        net.parked = net.requeued = false;
        cwist_error_t err = cwist_http2_serve_connection(&net.conn, NULL, net_handler);
        if (net.requeued) continue;
        if (!net.parked) {
            CHECK(net.conn.proto_state == NULL);
            return err.error.err_i16;
        }
        bool expired = false;
        while (!input_ready() && handlers_run()) usleep(1000);
        if (!input_ready()) {
            uint64_t next = input_next_ms();
            expired = next > net.park_end_ms;
            atomic_store(&net.now_ms, expired ? net.park_end_ms : next);
        }
        net.conn.park_expired = expired;
    }
}

static size_t count_sent(uint8_t type, uint8_t flags, uint64_t from_ms, uint64_t to_ms) {
    size_t n = 0;
    for (size_t i = 0; i < net.sent_count; i++)
        if (net.sent[i].type == type && net.sent[i].flags == flags &&
            net.sent[i].at_ms >= from_ms && net.sent[i].at_ms < to_ms)
            n++;
    return n;
}

/* --- RTT samples --- */

/* A response that waits for the client's window keeps its session on the
 * thread. The PINGs that measure the RTT must not follow every round trip of
 * a fast network, but the estimate must still follow the network. */
static void test_rtt_pings_are_paced(void) {
    net_reset();
    g_response_len = sizeof(g_body); /* more than the default window */
    uint64_t start = now_ms();
    net.rtt_ms = 1;
    client_starts(start);
    client_frame(start, CWIST_HTTP2_FRAME_HEADERS,
                 CWIST_HTTP2_FLAG_END_HEADERS | CWIST_HTTP2_FLAG_END_STREAM, 1, get_block,
                 sizeof(get_block));
    net.eof_ms = start + 10000;
    CHECK(net_serve() == 0);

    size_t first = count_sent(CWIST_HTTP2_FRAME_PING, 0, start, start + 1000);
    size_t later = count_sent(CWIST_HTTP2_FRAME_PING, 0, start + 1000, start + 10000);
    printf("  rtt 1 ms: %zu PINGs in the first second, %zu in the next nine\n", first, later);
    CHECK(first >= 10 && first <= 30);
    CHECK(later >= 45 && later <= 95);
    CHECK(net.srtt_us >= 500 && net.srtt_us <= 2000);

    /* With a round trip above the interval, every round trip gives a sample. */
    net_reset();
    start = now_ms();
    net.rtt_ms = 200;
    client_starts(start);
    client_frame(start, CWIST_HTTP2_FRAME_HEADERS,
                 CWIST_HTTP2_FLAG_END_HEADERS | CWIST_HTTP2_FLAG_END_STREAM, 1, get_block,
                 sizeof(get_block));
    net.eof_ms = start + 10000;
    CHECK(net_serve() == 0);
    size_t slow = count_sent(CWIST_HTTP2_FRAME_PING, 0, start, start + 10000);
    printf("  rtt 200 ms: %zu PINGs in ten seconds\n", slow);
    CHECK(slow >= 40 && slow <= 52);
    CHECK(net.srtt_us >= 190000 && net.srtt_us <= 210000);
    g_response_len = 0;
}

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

    printf("test_rtt_pings_are_paced\n");
    test_rtt_pings_are_paced();

    printf("All HTTP/2 hold tests passed.\n");
    return 0;
}
