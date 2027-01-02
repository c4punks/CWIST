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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/eventfd.h>
#endif
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <cwist/core/mem/gc.h>
#include <cwist/net/http/https.h>
#include <cwist/net/http/sse.h>
#include <cwist/sys/app/shutdown.h>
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
#ifndef CWIST_TLS_MBEDTLS
static int fake_ssl_read(SSL *ssl, void *buf, int len);
#endif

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
#ifndef CWIST_TLS_MBEDTLS
#define SSL_read(ssl, buf, len) fake_ssl_read(ssl, buf, len)
#endif

#include "../src/net/http/http2.c"
#include "../src/net/http/http2_hpack.c"
#include "../src/net/http/http2_async.c"
#include "../src/net/http/http2_frames.c"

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
#undef SSL_read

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
    bool park_off;    /* as with CWIST_HTTPS_PARK=0 */
    uint64_t stop_ms;  /* the process begins to shut down; 0 = it does not */
    uint64_t queue_ms; /* a resumed session waits this long for a thread */
    uint64_t read_ms;  /* each read takes this long */
    uint64_t app_ms;   /* app_act() runs next at this time; 0 = never */
    void (*app_act)(void);
    bool open_sse;    /* a GET request opens g_sse */
    bool own_threads; /* serve every turn on a new thread, which then exits */
    _Atomic unsigned taken;     /* pieces of input that the session read */
    unsigned handler_after;     /* the handler ends once it read this many */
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
    int park_wake_fd;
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
    cwist_h2_priv_make_frame_header(out, (uint32_t)len, type, flags, stream_id);
    if (len > 0) memcpy(out + CWIST_HTTP2_FRAME_HEADER_SIZE, payload, len);
    return CWIST_HTTP2_FRAME_HEADER_SIZE + len;
}

static void client_frame(uint64_t at_ms, uint8_t type, uint8_t flags, uint32_t stream_id,
                         const void *payload, size_t len) {
    static unsigned char buf[CWIST_HTTP2_FRAME_HEADER_SIZE + CWIST_HTTP2_MAX_FRAME_SIZE];
    CHECK(len <= CWIST_HTTP2_MAX_FRAME_SIZE);
    client_sends(at_ms, buf, frame_put(buf, type, flags, stream_id, payload, len));
}

static const char client_preface[] = CWIST_HTTP2_CONNECTION_PREFACE;

/* Preface and an empty SETTINGS frame. */
static void client_starts(uint64_t at_ms) {
    client_sends(at_ms, client_preface, CWIST_HTTP2_CONNECTION_PREFACE_LEN);
    client_frame(at_ms, CWIST_HTTP2_FRAME_SETTINGS, 0, 0, NULL, 0);
}

/* :method GET or POST, :scheme http, :path /, :authority h */
static const unsigned char get_block[] = {0x82, 0x86, 0x84, 0x01, 0x01, 'h'};

/* Bytes that arrived until now, or the end of the input. */
static bool input_ready(void) {
    /* Records that the SSL object did not take yet are still on the socket. */
#ifndef CWIST_TLS_MBEDTLS
    if (net.conn.ssl && BIO_pending(SSL_get_rbio(net.conn.ssl)) > 0) return true;
#endif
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
            atomic_fetch_add(&net.taken, 1);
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
    if (net.read_ms) atomic_fetch_add(&net.now_ms, net.read_ms);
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

/* The shutdown begins. It makes a descriptor readable that the session polls. */
static void net_stop(void) {
    net.stop_ms = 0;
    cwist_shutdown_request();
}

/* The app does something on its own thread. It sets the time of the next one.
 * With a shutdown scheduled too, the earlier of the two comes first. */
static void net_app_act(void) {
    net.app_ms = 0;
    net.app_act();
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

/* The clock moves here, while the connection is parked, and with net.read_ms. A
 * handler takes no time on it, however long it really runs: the clock stands
 * still until its response is in the queue of the session. */
static int fake_poll(struct pollfd *fds, nfds_t n, int timeout_ms) {
    uint64_t end = now_ms() + (uint64_t)timeout_ms;
    CHECK(timeout_ms >= 0);
    if (net.conn.proto_state) net.srtt_us = ((h2_session *)net.conn.proto_state)->hc.fc.srtt_us;
    for (;;) {
        int ready = 0;
        /* Read before the descriptors. A handler queues its response before it
         * counts as done, so if none runs here, poll() below sees them all. */
        bool running = n > 1 && handlers_run();
        for (nfds_t i = 0; i < n; i++) {
            fds[i].revents = 0;
            if (fds[i].fd == FAKE_FD) {
                if (input_ready()) fds[i].revents |= fds[i].events & POLLIN;
                fds[i].revents |= fds[i].events & POLLOUT;
            } else {
                int wait = i > 0 && now_ms() < end && !input_ready() && running ? 10 : 0;
                CHECK(poll(&fds[i], 1, wait) >= 0);
            }
            if (fds[i].revents) ready++;
        }
        if (ready || now_ms() >= end) return ready;
        if (running) continue;
        uint64_t next = input_next_ms() < end ? input_next_ms() : end;
        bool act = net.app_ms && net.app_ms <= next;
        if (act) next = net.app_ms > now_ms() ? net.app_ms : now_ms();
        bool stop = net.stop_ms && net.stop_ms <= next;
        if (stop) next = net.stop_ms;
        net.held_ms += next - now_ms();
        atomic_store(&net.now_ms, next);
        if (stop)
            net_stop();
        else if (act)
            net_app_act();
    }
}

#ifndef CWIST_TLS_MBEDTLS
/* TLS bytes come from the same schedule; the SSL object reads them from a
 * memory BIO. */
static int fake_ssl_read(SSL *ssl, void *buf, int len) {
    unsigned char wire[2048];
    ssize_t n;
    while ((n = fake_read(FAKE_FD, wire, sizeof(wire))) > 0)
        CHECK(BIO_write(SSL_get_rbio(ssl), wire, (int)n) == (int)n);
    if (n == 0) BIO_set_mem_eof_return(SSL_get_rbio(ssl), 0); /* the client closed */
    return SSL_read(ssl, buf, len);
}
#endif

static bool fake_conn_idle(cwist_https_connection *conn) {
    if (conn->ssl && SSL_pending(conn->ssl) > 0) return false;
    return conn->buf_len == 0 && !input_ready();
}

static bool fake_park_session(cwist_https_connection *conn, uint64_t wait_ms, int wake_fd) {
    CHECK(conn == &net.conn && conn->proto_state != NULL);
    /* The park set takes nothing during a shutdown. */
    if (!conn->pool_handler || net.park_off || !atomic_load(&g_cwist_running)) return false;
    net.parked = true;
    net.park_wake_fd = wake_fd;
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
static cwist_sse_stream_t *g_sse;

static void net_handler(void *ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)ctx;
    if (net.open_sse && req->method == CWIST_HTTP_GET) {
        g_sse = cwist_sse_stream_open(req);
        CHECK(g_sse != NULL);
        return;
    }
    while (atomic_load(&net.taken) < net.handler_after) usleep(100);
    g_requests++;
    g_request_body = req->body->size;
    res->status_code = CWIST_HTTP_OK;
    if (g_response_len > 0) cwist_http_response_set_body_ptr(res, g_body, g_response_len);
}

static void *net_turn(void *result) {
    cwist_error_t err = cwist_http2_serve_connection(&net.conn, NULL, net_handler);
    *(int *)result = err.error.err_i16;
    return NULL;
}

/* An event for the parked session, also from a handler that still runs. */
static bool park_woken(void) {
    if (net.park_wake_fd < 0) return false;
    while (handlers_run()) usleep(100);
    struct pollfd pfd = {.fd = net.park_wake_fd, .events = POLLIN};
    return poll(&pfd, 1, 0) > 0;
}

/* Serve the connection until it ends, as the pool threads and the park thread
 * do together. Returns the result of the last turn. */
static int net_serve(void) {
    for (;;) {
        net.parked = net.requeued = false;
        int result = 0;
        pthread_t tid;
        if (net.own_threads) {
            CHECK(pthread_create(&tid, NULL, net_turn, &result) == 0);
            CHECK(pthread_join(tid, NULL) == 0);
        } else {
            net_turn(&result);
        }
        if (net.requeued) continue;
        if (!net.parked) {
            CHECK(net.conn.proto_state == NULL);
            return result;
        }
        bool expired = false;
        if (!input_ready() && !park_woken()) {
            uint64_t next = input_next_ms();
            expired = next > net.park_end_ms;
            if (expired) next = net.park_end_ms;
            bool act = net.app_ms && net.app_ms <= next;
            if (act) next = net.app_ms > now_ms() ? net.app_ms : now_ms();
            if (net.stop_ms && net.stop_ms <= next) {
                /* As https_park_stop(): only a session with a wake descriptor
                 * goes back to a thread. */
                atomic_store(&net.now_ms, net.stop_ms);
                net_stop();
                expired = false;
                if (net.park_wake_fd < 0) {
                    net.conn.proto_state_free(net.conn.proto_state);
                    net.conn.proto_state = NULL;
                    return 0;
                }
            } else {
                atomic_store(&net.now_ms, next);
                if (act) {
                    net_app_act();
                    CHECK(park_woken());
                    expired = false;
                }
            }
        }
        atomic_fetch_add(&net.now_ms, net.queue_ms);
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

/* --- Input that arrives in pieces --- */

#define SECOND 1000u
/* Defaults of CWIST_HTTP2_IDLE_TIMEOUT_MS, CWIST_HTTP2_STREAM_TIMEOUT_MS and
 * CWIST_HTTP2_GOAWAY_GRACE_MS. */
#define IDLE_MS (300u * SECOND)
#define STREAM_MS (60u * SECOND)
#define GRACE_MS (2u * SECOND)
/* Time that a session may wait on a thread around one piece of input. */
#define SHORT_HOLD_MS 10u

static const unsigned char post_block[] = {0x83, 0x86, 0x84, 0x01, 0x01, 'h'};

/* A client that speaks first and then does what the test adds. */
static uint64_t net_start(void) {
    net_reset();
    g_requests = 0;
    g_request_body = 0;
    client_starts(now_ms());
    return now_ms();
}

/* When the server sent the first frame of this type; 0 = never. */
static uint64_t sent_at(uint8_t type, uint32_t stream_id) {
    for (size_t i = 0; i < net.sent_count; i++)
        if (net.sent[i].type == type && net.sent[i].stream_id == stream_id)
            return net.sent[i].at_ms;
    return 0;
}

enum { UPLOAD_BODY = 3000 };

/* One POST request: a header block in two frames, then a body in two frames.
 * @p cb gets every piece in order. */
static void upload_pieces(void (*cb)(void *ctx, const unsigned char *data, size_t len), void *ctx) {
    static const unsigned char body[UPLOAD_BODY];
    static unsigned char f[4096];
    cb(ctx, (const unsigned char *)client_preface, CWIST_HTTP2_CONNECTION_PREFACE_LEN);
    cb(ctx, f, frame_put(f, CWIST_HTTP2_FRAME_SETTINGS, 0, 0, NULL, 0));
    cb(ctx, f, frame_put(f, CWIST_HTTP2_FRAME_HEADERS, 0, 1, post_block, 2));
    cb(ctx, f,
       frame_put(f, CWIST_HTTP2_FRAME_CONTINUATION, CWIST_HTTP2_FLAG_END_HEADERS, 1, post_block + 2,
                 sizeof(post_block) - 2));
    cb(ctx, f, frame_put(f, CWIST_HTTP2_FRAME_DATA, 0, 1, body, UPLOAD_BODY / 2));
    cb(ctx, f,
       frame_put(f, CWIST_HTTP2_FRAME_DATA, CWIST_HTTP2_FLAG_END_STREAM, 1, body,
                 UPLOAD_BODY - UPLOAD_BODY / 2));
}

typedef struct wire_buf {
    unsigned char data[8192];
    size_t len;
} wire_buf;

static void wire_add(void *ctx, const unsigned char *data, size_t len) {
    wire_buf *w = (wire_buf *)ctx;
    CHECK(len <= sizeof(w->data) - w->len);
    memcpy(w->data + w->len, data, len);
    w->len += len;
}

/* The client leaves out everything after @p cut for 20 s. */
static void serve_cut_upload(const wire_buf *w, size_t cut) {
    g_requests = g_request_body = 0;
    uint64_t start = now_ms();
    client_sends(start, w->data, cut);
    client_sends(start + 20 * SECOND, w->data + cut, w->len - cut);
    net.eof_ms = start + 21 * SECOND;
    CHECK(net_serve() == 0);
    CHECK(now_ms() == start + 21 * SECOND);
    CHECK(g_requests == 1 && g_request_body == UPLOAD_BODY);
    CHECK(net.parks > 0);
}

/* Whatever part of its input a client leaves out for 20 s, the session waits
 * for it without a thread, and the request is served when it is complete. */
static void serve_upload_cut_anywhere(bool own_threads) {
    static wire_buf w;
    uint64_t worst = 0;
    w.len = 0;
    upload_pieces(wire_add, &w);
    for (size_t cut = 1; cut < w.len; cut += cut < 120 ? 1 : 97) {
        net_reset();
        net.own_threads = own_threads;
        uint64_t start = now_ms();
        serve_cut_upload(&w, cut);
        CHECK(sent_at(CWIST_HTTP2_FRAME_HEADERS, 1) >= start + 20 * SECOND);
        CHECK(sent_at(CWIST_HTTP2_FRAME_GOAWAY, 0) == 0);
        if (net.held_ms > worst) worst = net.held_ms;
    }
    printf("  longest wait on a thread: %llu ms of 21000 ms\n", (unsigned long long)worst);
    CHECK(worst <= SHORT_HOLD_MS);
}

static void test_unfinished_input_holds_no_thread(void) {
    serve_upload_cut_anywhere(false);
}

/* Under full GC a thread frees what it allocated when it exits, so a session
 * must hand over all it owns when it leaves a thread, also a request that is
 * incomplete. The mode is set once per process, so main() runs this first, in
 * a process of its own. */
static void test_unfinished_input_changes_threads_under_full_gc(void) {
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        alarm(60);
        cwist_full_gc(true);
        CHECK(cwist_full_gc_enabled());
        serve_upload_cut_anywhere(true);
        fflush(NULL);
        _exit(0);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

#ifndef CWIST_TLS_MBEDTLS
#define TEST_CERT "example/othello-web/server.crt"
#define TEST_KEY "example/othello-web/server.key"

static void tls_move(SSL *from, SSL *to) {
    unsigned char buf[4096];
    int n;
    while ((n = BIO_read(SSL_get_wbio(from), buf, sizeof(buf))) > 0)
        CHECK(BIO_write(SSL_get_rbio(to), buf, n) == n);
}

static SSL *tls_new(SSL_CTX *ctx) {
    SSL *ssl = SSL_new(ctx);
    BIO *in = BIO_new(BIO_s_mem()), *out = BIO_new(BIO_s_mem());
    CHECK(ssl != NULL && in != NULL && out != NULL);
    /* An empty BIO means "not yet", as on a non-blocking socket. */
    BIO_set_mem_eof_return(in, -1);
    BIO_set_mem_eof_return(out, -1);
    SSL_set_bio(ssl, in, out);
    return ssl;
}

typedef struct tls_wire {
    SSL *client;
    wire_buf w;
} tls_wire;

/* Every piece is a TLS record of its own. */
static void tls_add(void *ctx, const unsigned char *data, size_t len) {
    tls_wire *t = (tls_wire *)ctx;
    CHECK(SSL_write(t->client, data, (int)len) == (int)len);
    int n = BIO_read(SSL_get_wbio(t->client), t->w.data + t->w.len,
                     (int)(sizeof(t->w.data) - t->w.len));
    CHECK(n > 0);
    t->w.len += (size_t)n;
}

/* The same over TLS, where the cut is mostly inside a record. The handshake
 * runs in memory before the session starts. */
static void test_unfinished_tls_record_holds_no_thread(void) {
    SSL_CTX *server_ctx = SSL_CTX_new(TLS_server_method());
    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    CHECK(server_ctx != NULL && client_ctx != NULL);
    CHECK(SSL_CTX_use_certificate_file(server_ctx, TEST_CERT, SSL_FILETYPE_PEM) == 1);
    CHECK(SSL_CTX_use_PrivateKey_file(server_ctx, TEST_KEY, SSL_FILETYPE_PEM) == 1);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);

    static tls_wire t;
    uint64_t worst = 0;
    size_t total = 2; /* until the first round knows it */
    size_t rounds = 0;
    for (size_t cut = 1; cut < total; cut += 41, rounds++) {
        SSL *server = tls_new(server_ctx);
        t.client = tls_new(client_ctx);
        SSL_set_accept_state(server);
        SSL_set_connect_state(t.client);
        for (int i = 0; i < 10 && !(SSL_is_init_finished(server) && i > 2); i++) {
            (void)SSL_do_handshake(t.client);
            tls_move(t.client, server);
            (void)SSL_do_handshake(server);
            tls_move(server, t.client);
        }
        CHECK(SSL_is_init_finished(server) && SSL_is_init_finished(t.client));
        t.w.len = 0;
        upload_pieces(tls_add, &t);
        total = t.w.len;

        net_reset();
        net.conn.ssl = server;
        serve_cut_upload(&t.w, cut);
        if (net.held_ms > worst) worst = net.held_ms;
        SSL_free(server);
        SSL_free(t.client);
    }
    printf("  longest wait on a thread: %llu ms of 21000 ms\n", (unsigned long long)worst);
    CHECK(rounds > 50);
    CHECK(worst <= SHORT_HOLD_MS);
    SSL_CTX_free(server_ctx);
    SSL_CTX_free(client_ctx);
}
#endif

/* A frame that stops, or that grows by single bytes only, ends the connection
 * after one idle timeout. */
static void test_unfinished_frame_has_a_deadline(void) {
    unsigned char head[CWIST_HTTP2_FRAME_HEADER_SIZE];
    cwist_h2_priv_make_frame_header(head, CWIST_HTTP2_MAX_FRAME_SIZE, CWIST_HTTP2_FRAME_DATA, 0, 1);
    for (int drip = 0; drip < 2; drip++) {
        uint64_t start = net_start();
        client_frame(start, CWIST_HTTP2_FRAME_HEADERS, CWIST_HTTP2_FLAG_END_HEADERS, 1, post_block,
                     sizeof(post_block));
        client_sends(start, head, sizeof(head));
        for (uint64_t at = 10; drip && at < 2000; at += 10)
            client_sends(start + at * SECOND, "x", 1);
        CHECK(net_serve() == 0);
        CHECK(now_ms() - start >= IDLE_MS && now_ms() - start <= IDLE_MS + 10 * SECOND);
        CHECK(net.held_ms <= SHORT_HOLD_MS);
        CHECK(g_requests == 0);
    }

    /* The same holds for the preface, which nothing may answer before it is
     * complete. */
    net_reset();
    uint64_t start = now_ms();
    for (uint64_t at = 0; at < 23; at++)
        client_sends(start + at * 100 * SECOND, client_preface + at, 1);
    CHECK(net_serve() == -1);
    CHECK(now_ms() - start == IDLE_MS);
    CHECK(net.held_ms == 0);
    CHECK(net.sent_count == 0);
}

/* Slow transfers that go on are not cut off: a large frame at a few bytes per
 * second, and a body in small frames, each far longer than the timeouts. */
static void test_slow_uploads_complete(void) {
    static unsigned char wire[CWIST_HTTP2_FRAME_HEADER_SIZE + CWIST_HTTP2_MAX_FRAME_SIZE];
    uint64_t start = net_start();
    client_frame(start, CWIST_HTTP2_FRAME_HEADERS, CWIST_HTTP2_FLAG_END_HEADERS, 1, post_block,
                 sizeof(post_block));
    cwist_h2_priv_make_frame_header(wire, CWIST_HTTP2_MAX_FRAME_SIZE, CWIST_HTTP2_FRAME_DATA,
                         CWIST_HTTP2_FLAG_END_STREAM, 1);
    uint64_t at = start;
    for (size_t off = 0; off < sizeof(wire); off += 128) {
        size_t n = sizeof(wire) - off < 128 ? sizeof(wire) - off : 128;
        client_sends(at, wire + off, n);
        at += 30 * SECOND;
    }
    net.eof_ms = at + SECOND;
    CHECK(net_serve() == 0);
    CHECK(now_ms() == net.eof_ms);
    CHECK(g_requests == 1 && g_request_body == CWIST_HTTP2_MAX_FRAME_SIZE);
    CHECK(net.held_ms <= 40 * SHORT_HOLD_MS);

    start = net_start();
    client_frame(start, CWIST_HTTP2_FRAME_HEADERS, CWIST_HTTP2_FLAG_END_HEADERS, 1, post_block,
                 sizeof(post_block));
    for (size_t i = 1; i <= 50; i++)
        client_frame(start + i * 50 * SECOND, CWIST_HTTP2_FRAME_DATA,
                     i == 50 ? CWIST_HTTP2_FLAG_END_STREAM : 0, 1, wire + 9, 100);
    net.eof_ms = start + 51 * 50 * SECOND;
    CHECK(net_serve() == 0);
    CHECK(g_requests == 1 && g_request_body == 5000);
    CHECK(net.held_ms <= SHORT_HOLD_MS);
}

/* The deadlines of a request still work while the session is parked. */
static void test_parked_requests_keep_their_deadlines(void) {
    /* A body that stops: the stream is reset, later the connection ends. */
    uint64_t start = net_start();
    client_frame(start, CWIST_HTTP2_FRAME_HEADERS, CWIST_HTTP2_FLAG_END_HEADERS, 1, post_block,
                 sizeof(post_block));
    client_frame(start + 10 * SECOND, CWIST_HTTP2_FRAME_DATA, 0, 1, "abc", 3);
    CHECK(net_serve() == 0);
    CHECK(sent_at(CWIST_HTTP2_FRAME_RST_STREAM, 1) == start + 10 * SECOND + STREAM_MS);
    CHECK(sent_at(CWIST_HTTP2_FRAME_GOAWAY, 0) == start + 10 * SECOND + IDLE_MS);
    CHECK(now_ms() == start + 10 * SECOND + IDLE_MS + GRACE_MS);
    CHECK(net.held_ms <= SHORT_HOLD_MS);

    /* A header block that stops ends the connection. */
    start = net_start();
    client_frame(start, CWIST_HTTP2_FRAME_HEADERS, 0, 1, post_block, 2);
    CHECK(net_serve() == 0);
    CHECK(sent_at(CWIST_HTTP2_FRAME_GOAWAY, 0) == start + STREAM_MS);
    CHECK(now_ms() == start + STREAM_MS);
    CHECK(net.held_ms <= SHORT_HOLD_MS);

    /* Input that came in time counts, also when the pool was busy until after
     * the deadline. The other request, which got nothing, is still reset. */
    start = net_start();
    net.queue_ms = 20 * SECOND;
    client_frame(start, CWIST_HTTP2_FRAME_HEADERS, CWIST_HTTP2_FLAG_END_HEADERS, 1, post_block,
                 sizeof(post_block));
    client_frame(start, CWIST_HTTP2_FRAME_HEADERS, CWIST_HTTP2_FLAG_END_HEADERS, 3, post_block,
                 sizeof(post_block));
    client_frame(start + 50 * SECOND, CWIST_HTTP2_FRAME_DATA, CWIST_HTTP2_FLAG_END_STREAM, 1, "abc",
                 3);
    net.eof_ms = start + 100 * SECOND;
    CHECK(net_serve() == 0);
    CHECK(g_requests == 1 && g_request_body == 3);
    CHECK(sent_at(CWIST_HTTP2_FRAME_RST_STREAM, 1) == 0);
    CHECK(sent_at(CWIST_HTTP2_FRAME_RST_STREAM, 3) == start + 70 * SECOND);
}

/* Input that is always there and a pool that is always busy: the session hands
 * its thread on after each frame. That must not move the deadline of a request
 * again and again, but what came for the request in time still counts. */
static void test_handoffs_do_not_move_a_deadline(void) {
    enum { FRAMES = 5000, FRAME_MS = 2 };
    static unsigned char wire[FRAMES * (CWIST_HTTP2_FRAME_HEADER_SIZE + 1)];
    for (int in_time = 0; in_time < 2; in_time++) {
        size_t len = 0;
        for (unsigned i = 0; i < FRAMES; i++) {
            /* The frame for the first request comes after 400 ms of others. */
            bool first = in_time && i == 200;
            len += frame_put(wire + len, CWIST_HTTP2_FRAME_DATA,
                             first ? CWIST_HTTP2_FLAG_END_STREAM : 0, first ? 1 : 3, "x", 1);
        }
        uint64_t start = net_start();
        for (uint32_t id = 1; id <= 3; id += 2)
            client_frame(start, CWIST_HTTP2_FRAME_HEADERS, CWIST_HTTP2_FLAG_END_HEADERS, id,
                         post_block, sizeof(post_block));
        uint64_t due = start + STREAM_MS;
        client_frame(start + 30 * SECOND, CWIST_HTTP2_FRAME_DATA, 0, 3, "x", 1);
        client_sends(due - 100, wire, len);
        net.eof_ms = due + 2 * FRAMES * FRAME_MS;
        net.pool_waits = true;
        net.read_ms = FRAME_MS / 2;
        CHECK(net_serve() == 0);
        CHECK(net.yields >= FRAMES / 4);
        uint64_t reset = sent_at(CWIST_HTTP2_FRAME_RST_STREAM, 1);
        if (in_time) {
            CHECK(reset == 0);
            CHECK(g_requests == 1 && g_request_body == 1);
        } else {
            printf("  reset %lld ms after the deadline\n", (long long)(reset - due));
            CHECK(reset >= due && reset <= due + H2_RESUME_GRACE_MS + 10 * FRAME_MS);
            CHECK(g_requests == 0);
        }
    }
}

/* The park set looks only at the head of each list. An entry can wait there
 * behind the others of its list, whose waits must therefore be similar. */
static void test_park_lists_hold_similar_waits(void) {
    int last = 0;
    uint64_t shortest = 0;
    for (uint64_t wait = 0; wait <= 2 * IDLE_MS; wait++) {
        int list = cwist_https_park_list(wait);
        CHECK(list == last || list == last + 1);
        if (list != last) shortest = wait;
        last = list;
        CHECK(wait - shortest <= shortest / 16);
    }
    CHECK(cwist_https_park_list(INT32_MAX) < CWIST_HTTPS_PARK_LISTS - 1);
    CHECK(cwist_https_park_list(UINT64_MAX) == CWIST_HTTPS_PARK_LISTS - 1);
}

/* The rest of the session goes on while a frame is incomplete: here the handler
 * of the first request ends when half of the next one was read. */
static void test_unfinished_frame_does_not_hold_back_responses(void) {
    unsigned char head[CWIST_HTTP2_FRAME_HEADER_SIZE];
    uint64_t start = net_start();
    client_frame(start, CWIST_HTTP2_FRAME_HEADERS,
                 CWIST_HTTP2_FLAG_END_HEADERS | CWIST_HTTP2_FLAG_END_STREAM, 1, get_block,
                 sizeof(get_block));
    cwist_h2_priv_make_frame_header(head, sizeof(get_block), CWIST_HTTP2_FRAME_HEADERS,
                         CWIST_HTTP2_FLAG_END_HEADERS | CWIST_HTTP2_FLAG_END_STREAM, 3);
    client_sends(start, head, sizeof(head));
    net.handler_after = 4;
    client_sends(start + 20 * SECOND, get_block, sizeof(get_block));
    net.eof_ms = start + 21 * SECOND;
    CHECK(net_serve() == 0);
    CHECK(g_requests == 2);
    CHECK(sent_at(CWIST_HTTP2_FRAME_HEADERS, 1) == start);
    CHECK(sent_at(CWIST_HTTP2_FRAME_HEADERS, 3) == start + 20 * SECOND);
    CHECK(net.held_ms <= SHORT_HOLD_MS);
}

/* An upload whose frames follow each other closely stays on its thread: a park
 * for every frame would cost more than the short wait. */
static void test_fast_upload_is_not_parked_per_frame(void) {
    enum { FRAMES = 60 };
    static const unsigned char data[1200];
    uint64_t start = net_start();
    client_frame(start, CWIST_HTTP2_FRAME_HEADERS, CWIST_HTTP2_FLAG_END_HEADERS, 1, post_block,
                 sizeof(post_block));
    for (unsigned i = 1; i <= FRAMES; i++)
        client_frame(start + i, CWIST_HTTP2_FRAME_DATA,
                     i == FRAMES ? CWIST_HTTP2_FLAG_END_STREAM : 0, 1, data, sizeof(data));
    net.eof_ms = start + SECOND;
    net.rtt_ms = 5;
    CHECK(net_serve() == 0);
    CHECK(g_requests == 1 && g_request_body == FRAMES * sizeof(data));
    CHECK(net.parks <= 5);
    /* The RTT is sampled while the body arrives. */
    CHECK(count_sent(CWIST_HTTP2_FRAME_PING, 0, start, start + FRAMES) >= 8);
}

/* An upload that stopped sending gets no PINGs, which would only resume it. */
static void test_quiet_upload_gets_no_pings(void) {
    uint64_t start = net_start();
    net.rtt_ms = 5;
    client_frame(start, CWIST_HTTP2_FRAME_HEADERS, CWIST_HTTP2_FLAG_END_HEADERS, 1, post_block,
                 sizeof(post_block));
    client_frame(start, CWIST_HTTP2_FRAME_DATA, 0, 1, "abc", 3);
    client_frame(start + 50 * SECOND, CWIST_HTTP2_FRAME_DATA, CWIST_HTTP2_FLAG_END_STREAM, 1, "abc",
                 3);
    net.eof_ms = start + 51 * SECOND;
    CHECK(net_serve() == 0);
    CHECK(g_requests == 1 && g_request_body == 6);
    CHECK(count_sent(CWIST_HTTP2_FRAME_PING, 0, start, net.eof_ms) <= 4);
    CHECK(net.parks <= 8);
}

/* With parking off, a session in the middle of a frame gives its thread to
 * connections that wait for one. */
static void test_unfinished_frame_yields_without_parking(void) {
    for (int part = 0; part < 2; part++) {
        net_reset();
        g_requests = 0;
        uint64_t start = now_ms();
        net.park_off = true;
        net.pool_waits = true;
        if (part == 0) {
            client_sends(start, client_preface, 10);
            client_sends(start + 5 * SECOND, client_preface + 10,
                         CWIST_HTTP2_CONNECTION_PREFACE_LEN - 10);
            client_frame(start + 5 * SECOND, CWIST_HTTP2_FRAME_SETTINGS, 0, 0, NULL, 0);
            client_frame(start + 5 * SECOND, CWIST_HTTP2_FRAME_HEADERS,
                         CWIST_HTTP2_FLAG_END_HEADERS | CWIST_HTTP2_FLAG_END_STREAM, 1, get_block,
                         sizeof(get_block));
        } else {
            unsigned char frame[64];
            size_t len = frame_put(frame, CWIST_HTTP2_FRAME_HEADERS,
                                   CWIST_HTTP2_FLAG_END_HEADERS | CWIST_HTTP2_FLAG_END_STREAM, 1,
                                   get_block, sizeof(get_block));
            client_starts(start);
            client_sends(start, frame, 4);
            client_sends(start + 5 * SECOND, frame + 4, len - 4);
        }
        net.eof_ms = start + 6 * SECOND;
        CHECK(net_serve() == 0);
        CHECK(g_requests == 1);
        CHECK(net.parks == 0);
        /* One turn lasts at most 80 ms. */
        CHECK(net.yields >= 5 * SECOND / 80);
    }
}

/* A shutdown while a large frame arrives slowly: its request was announced, so
 * it gets its answer as long as the drain timeout allows. */
static void test_shutdown_during_a_frame(void) {
    static const unsigned char body[CWIST_HTTP2_MAX_FRAME_SIZE];
    unsigned char head[CWIST_HTTP2_FRAME_HEADER_SIZE];
    int drain = g_cwist_drain_timeout_sec;
    cwist_h2_priv_make_frame_header(head, sizeof(body), CWIST_HTTP2_FRAME_DATA, CWIST_HTTP2_FLAG_END_STREAM,
                         1);
    for (int long_drain = 0; long_drain < 2; long_drain++) {
        g_cwist_drain_timeout_sec = long_drain ? 60 : 20;
        uint64_t start = net_start();
        net.park_off = true; /* as while the pool stops */
        uint64_t stop = net.stop_ms = start + 50 * SECOND;
        client_frame(start, CWIST_HTTP2_FRAME_HEADERS, CWIST_HTTP2_FLAG_END_HEADERS, 1, post_block,
                     sizeof(post_block));
        client_sends(start, head, sizeof(head));
        for (uint64_t i = 1; i <= 16; i++)
            client_sends(start + i * 5 * SECOND, body, sizeof(body) / 16);
        CHECK(net_serve() == 0);
        CHECK(sent_at(CWIST_HTTP2_FRAME_GOAWAY, 0) == stop);
        if (long_drain) {
            CHECK(g_requests == 1 && g_request_body == sizeof(body));
            CHECK(sent_at(CWIST_HTTP2_FRAME_HEADERS, 1) == start + 80 * SECOND);
        } else {
            CHECK(g_requests == 0);
            CHECK(now_ms() == stop + GRACE_MS + 20 * SECOND);
        }
        cwist_shutdown_reset();
    }
    g_cwist_drain_timeout_sec = drain;
}

/* A shutdown while the preface is incomplete: the client keeps the grace
 * window, and no frame goes out before the SETTINGS frame of the server. */
static void test_shutdown_before_the_preface(void) {
    net_reset();
    uint64_t start = now_ms();
    client_sends(start, client_preface, 10);
    cwist_shutdown_request();
    net.park_off = true; /* the park set is closed during a shutdown */
    CHECK(net_serve() == -1);
    CHECK(now_ms() == start + GRACE_MS);
    CHECK(net.sent_count == 0);

    /* The preface comes within the window: SETTINGS first, then GOAWAY. */
    net_reset();
    start = now_ms();
    net.park_off = true;
    client_sends(start, client_preface, 10);
    client_sends(start + SECOND, client_preface + 10, CWIST_HTTP2_CONNECTION_PREFACE_LEN - 10);
    CHECK(net_serve() == 0);
    CHECK(net.sent_count >= 2 && net.sent[0].type == CWIST_HTTP2_FRAME_SETTINGS);
    CHECK(sent_at(CWIST_HTTP2_FRAME_GOAWAY, 0) == start + SECOND);

    /* The pool ends a parked session. */
    cwist_shutdown_reset();
    net_reset();
    client_sends(now_ms(), client_preface, 10);
    CHECK(cwist_http2_serve_connection(&net.conn, NULL, net_handler).error.err_i16 == 0);
    CHECK(net.parked && net.conn.proto_state != NULL);
    cwist_shutdown_request();
    net.conn.proto_state_free(net.conn.proto_state);
    net.conn.proto_state = NULL;
    CHECK(net.sent_count == 0);
    cwist_shutdown_reset();
}

/* A shutdown treats a client in the middle of its input alike, whether its
 * session is parked or on a thread: it keeps the grace window. */
static void test_shutdown_of_a_parked_session(void) {
    enum { IDLE, HEADER_BLOCK, FRAME, PREFACE, CASES };
    unsigned char frame[64];
    size_t len = frame_put(frame, CWIST_HTTP2_FRAME_HEADERS,
                           CWIST_HTTP2_FLAG_END_HEADERS | CWIST_HTTP2_FLAG_END_STREAM, 1, get_block,
                           sizeof(get_block));
    for (int what = IDLE; what < CASES; what++) {
        for (int rest = 0; rest < 2; rest++) {
            static sent_frame parked[32];
            size_t parked_count = 0;
            uint64_t end[2];
            for (int on_thread = 0; on_thread < 2; on_thread++) {
                net_reset();
                g_requests = 0;
                uint64_t start = now_ms(), stop = start + 10 * SECOND, later = stop + SECOND;
                net.park_off = on_thread;
                net.stop_ms = stop;
                if (what != PREFACE) client_starts(start);
                if (what == HEADER_BLOCK) {
                    client_frame(start, CWIST_HTTP2_FRAME_HEADERS, CWIST_HTTP2_FLAG_END_STREAM, 1,
                                 get_block, 2);
                    if (rest)
                        client_frame(later, CWIST_HTTP2_FRAME_CONTINUATION,
                                     CWIST_HTTP2_FLAG_END_HEADERS, 1, get_block + 2,
                                     sizeof(get_block) - 2);
                } else if (what == FRAME) {
                    client_sends(start, frame, 12);
                    if (rest) client_sends(later, frame + 12, len - 12);
                } else if (what == PREFACE) {
                    client_sends(start, client_preface, 10);
                    if (rest)
                        client_sends(later, client_preface + 10,
                                     CWIST_HTTP2_CONNECTION_PREFACE_LEN - 10);
                }
                net_serve();
                cwist_shutdown_reset();
                end[on_thread] = now_ms() - stop;
                /* No request was announced, so none may be served. */
                CHECK(g_requests == 0);
                for (size_t i = 0; i < net.sent_count; i++) net.sent[i].at_ms -= start;
                CHECK(net.sent_count <= 32);
                if (!on_thread) {
                    parked_count = net.sent_count;
                    memcpy(parked, net.sent, parked_count * sizeof(parked[0]));
                } else {
                    CHECK(net.sent_count == parked_count);
                    for (size_t i = 0; i < parked_count; i++) {
                        const sent_frame *x = &parked[i], *y = &net.sent[i];
                        CHECK(x->at_ms == y->at_ms && x->type == y->type && x->flags == y->flags);
                        CHECK(x->stream_id == y->stream_id && x->len == y->len);
                    }
                }
            }
            /* An idle session is told and closed at once when it is parked. */
            CHECK(end[0] == (what == IDLE ? 0 : end[1]));
            CHECK(end[1] == GRACE_MS + (what == PREFACE && rest ? SECOND : 0));
        }
    }
}

/* --- Quiet SSE streams --- */

/* What sse.h and docs/api/sse.md give as an example for the default timeout. */
#define HEARTBEAT_MS (240u * SECOND)

static unsigned g_heartbeats; /* still to send */

/* Heartbeats, then the end of the stream one second after the last. */
static void sse_act(void) {
    if (g_heartbeats == 0) {
        cwist_sse_stream_close(g_sse);
        g_sse = NULL;
        return;
    }
    CHECK(cwist_sse_stream_comment(g_sse, "heartbeat").error.err_i16 == 0);
    net.app_ms = now_ms() + (--g_heartbeats > 0 ? HEARTBEAT_MS : SECOND);
}

/* A GET request whose handler opens an SSE stream and leaves it open. */
static uint64_t sse_start(void) {
    uint64_t start = net_start();
    net.open_sse = true;
    client_frame(start, CWIST_HTTP2_FRAME_HEADERS,
                 CWIST_HTTP2_FLAG_END_HEADERS | CWIST_HTTP2_FLAG_END_STREAM, 1, get_block,
                 sizeof(get_block));
    return start;
}

/* An open SSE stream does not keep its connection open by itself. Without an
 * event or a comment the idle timeout applies, and the client sees no end of
 * the stream. An unfinished request beside it has its own, shorter timeout,
 * which changes nothing for the SSE stream. */
static void test_quiet_sse_stream_reaches_the_idle_timeout(void) {
    for (int unfinished = 0; unfinished < 2; unfinished++) {
        for (int park_off = 0; park_off < 2; park_off++) {
            uint64_t start = sse_start();
            net.park_off = park_off;
            net.eof_ms = start + 2 * IDLE_MS; /* the server closes long before */
            if (unfinished) {
                client_frame(start, CWIST_HTTP2_FRAME_HEADERS, CWIST_HTTP2_FLAG_END_HEADERS, 3,
                             post_block, sizeof(post_block));
                client_frame(start, CWIST_HTTP2_FRAME_DATA, 0, 3, "abc", 3);
            }
            CHECK(net_serve() == 0);
            CHECK(sent_at(CWIST_HTTP2_FRAME_HEADERS, 1) == start);
            CHECK(sent_at(CWIST_HTTP2_FRAME_RST_STREAM, 3) == (unfinished ? start + STREAM_MS : 0));
            CHECK(sent_at(CWIST_HTTP2_FRAME_GOAWAY, 0) == start + IDLE_MS);
            CHECK(now_ms() == start + IDLE_MS + GRACE_MS);
            /* Neither END_STREAM nor RST_STREAM, and the app finds out. */
            CHECK(sent_at(CWIST_HTTP2_FRAME_DATA, 1) == 0);
            CHECK(sent_at(CWIST_HTTP2_FRAME_RST_STREAM, 1) == 0);
            CHECK(cwist_sse_stream_comment(g_sse, "late").error.err_i16 == -1);
            cwist_sse_stream_close(g_sse);
        }
    }
}

/* Comments that come more often than the idle timeout keep the connection open,
 * here for four times as long. They do not extend the timeout of an unfinished
 * request, although the first one comes while that request waits. */
static void test_sse_heartbeats_keep_the_connection(void) {
    enum { HEARTBEATS = 5 };
    for (int park_off = 0; park_off < 2; park_off++) {
        uint64_t start = sse_start(), last = start + HEARTBEATS * HEARTBEAT_MS;
        net.park_off = park_off;
        net.app_act = sse_act;
        net.app_ms = start + HEARTBEAT_MS;
        g_heartbeats = HEARTBEATS;
        net.eof_ms = last + 2 * SECOND;
        uint64_t post = start + HEARTBEAT_MS - 30 * SECOND;
        client_frame(post, CWIST_HTTP2_FRAME_HEADERS, CWIST_HTTP2_FLAG_END_HEADERS, 3, post_block,
                     sizeof(post_block));
        CHECK(net_serve() == 0);
        CHECK(now_ms() == net.eof_ms);
        CHECK(sent_at(CWIST_HTTP2_FRAME_GOAWAY, 0) == 0);
        CHECK(sent_at(CWIST_HTTP2_FRAME_RST_STREAM, 3) == post + STREAM_MS);
        CHECK(count_sent(CWIST_HTTP2_FRAME_DATA, 0, start, last + 1) == HEARTBEATS);
        /* The app ended the stream, and the client saw it. */
        CHECK(count_sent(CWIST_HTTP2_FRAME_DATA, CWIST_HTTP2_FLAG_END_STREAM, last + SECOND,
                         net.eof_ms) == 1);
        CHECK(g_sse == NULL);
    }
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
    hc->async_q = cwist_h2_priv_async_queue_create();
    CHECK(hc->async_q != NULL);
}

/* Hand a complete request to the handler pool as the frame loop does. */
static void conn_request(h2_conn *hc, uint32_t stream_id, cwist_http2_request_handler_func handler,
                         void *ctx) {
    h2_stream *s = cwist_h2_priv_stream_create(hc, stream_id);
    CHECK(s != NULL);
    s->req = cwist_http_request_create();
    CHECK(s->req != NULL);
    s->remote_closed = true;
    CHECK(cwist_h2_priv_dispatch(hc, s, handler, ctx) == 0);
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

static const struct {
    const char *name;
    void (*run)(void);
} tests[] = {
    /* First: it forks, and later tests start threads. */
    {"full_gc", test_unfinished_input_changes_threads_under_full_gc},
    {"close", test_close_does_not_wait_for_queued_handlers},
    {"rtt_pings", test_rtt_pings_are_paced},
    {"unfinished_input", test_unfinished_input_holds_no_thread},
#ifndef CWIST_TLS_MBEDTLS
    {"unfinished_tls_record", test_unfinished_tls_record_holds_no_thread},
#endif
    {"frame_deadline", test_unfinished_frame_has_a_deadline},
    {"slow_uploads", test_slow_uploads_complete},
    {"request_deadlines", test_parked_requests_keep_their_deadlines},
    {"handoffs", test_handoffs_do_not_move_a_deadline},
    {"park_lists", test_park_lists_hold_similar_waits},
    {"responses_go_on", test_unfinished_frame_does_not_hold_back_responses},
    {"fast_upload", test_fast_upload_is_not_parked_per_frame},
    {"quiet_upload", test_quiet_upload_gets_no_pings},
    {"yield", test_unfinished_frame_yields_without_parking},
    {"frame_shutdown", test_shutdown_during_a_frame},
    {"preface_shutdown", test_shutdown_before_the_preface},
    {"parked_shutdown", test_shutdown_of_a_parked_session},
    {"quiet_sse", test_quiet_sse_stream_reaches_the_idle_timeout},
    {"sse_heartbeats", test_sse_heartbeats_keep_the_connection},
};

/* With an argument, run only the test of that name. */
int main(int argc, char **argv) {
    /* A wait that never ends is the failure these tests look for. */
    alarm(60);
    setvbuf(stdout, NULL, _IOLBF, 0);
    setenv("CWIST_HTTP2_HANDLER_THREADS", "1", 1);
    setenv("CWIST_HTTP2_CONN_HANDLERS", "2", 1);

    size_t ran = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
        printf("%s\n", tests[i].name);
        tests[i].run();
        ran++;
    }
    CHECK(ran > 0);
    printf("All HTTP/2 hold tests passed.\n");
    return 0;
}
