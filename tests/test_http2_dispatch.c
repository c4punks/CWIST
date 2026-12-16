/* #1583: route handlers run on the HTTP/2 handler pool, not in the frame
 * loop. A handler that blocks on stream 1 must not hold back the response
 * of stream 3 or the PING ACK on the same connection, a stream reset while
 * its handler runs must not disturb the connection, and a server push from
 * a handler thread still goes out before the handler's response.
 * h2c over a socketpair, served by cwist_http2_serve_connection. */
#include <cwist/net/http/http2.h>
#include <cwist/net/http/https.h>
#include <cwist/core/sstring/sstring.h>

#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
/* GET /slow, GET /fast, GET /push (https, authority h). */
static const unsigned char get_slow[] = {0x82, 0x87, 0x04, 0x05, '/', 's', 'l', 'o',
                                         'w',  0x01, 0x01, 'h'};
static const unsigned char get_fast[] = {0x82, 0x87, 0x04, 0x05, '/', 'f', 'a', 's',
                                         't',  0x01, 0x01, 'h'};
static const unsigned char get_push[] = {0x82, 0x87, 0x04, 0x05, '/', 'p', 'u', 's',
                                         'h',  0x01, 0x01, 'h'};

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static bool g_release;
static atomic_int g_slow_entered;
static atomic_int g_slow_finished;
static atomic_int g_push_rc = -2;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void handler(void *ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)ctx;
    const char *path = req->path->data;
    if (strcmp(path, "/slow") == 0) {
        atomic_fetch_add(&g_slow_entered, 1);
        /* Blocks until the client releases it; bounded so the old inline
         * code (which stalls the whole connection here) still ends. */
        uint64_t end = now_ms() + 5000;
        pthread_mutex_lock(&g_mu);
        while (!g_release && now_ms() < end) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 50 * 1000000;
            if (ts.tv_nsec >= 1000000000) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&g_cond, &g_mu, &ts);
        }
        pthread_mutex_unlock(&g_mu);
        cwist_sstring_assign(res->body, "slow");
        atomic_fetch_add(&g_slow_finished, 1);
        return;
    }
    if (strcmp(path, "/push") == 0) {
        atomic_store(&g_push_rc, cwist_http2_push_resource(req, "/pushed", "text/plain",
                                                           (const unsigned char *)"p", 1));
        cwist_sstring_assign(res->body, "main");
        return;
    }
    cwist_sstring_assign(res->body, "fast");
}

static void release_slow(void) {
    pthread_mutex_lock(&g_mu);
    g_release = true;
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_mu);
}

typedef struct {
    int fd;
    pthread_t tid;
} server_t;

static void *server_main(void *arg) {
    server_t *srv = arg;
    cwist_https_connection conn = {.fd = srv->fd,
                                   .ssl = NULL,
                                   .negotiated_http2 = true,
                                   .negotiated_protocol = CWIST_HTTPS_PROTOCOL_HTTP2};
    cwist_http2_serve_connection(&conn, NULL, handler);
    close(srv->fd);
    return NULL;
}

static void send_frame(int fd, uint8_t type, uint8_t flags, uint32_t sid, const void *p,
                       size_t len) {
    unsigned char hdr[9] = {(unsigned char)(len >> 16), (unsigned char)(len >> 8),
                            (unsigned char)len,         type,
                            flags,                      (unsigned char)((sid >> 24) & 0x7f),
                            (unsigned char)(sid >> 16), (unsigned char)(sid >> 8),
                            (unsigned char)sid};
    assert(write(fd, hdr, 9) == 9);
    if (len) assert(write(fd, p, len) == (ssize_t)len);
}

static int start(server_t *srv) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    srv->fd = sv[0];
    assert(pthread_create(&srv->tid, NULL, server_main, srv) == 0);
    assert(write(sv[1], preface, sizeof(preface) - 1) == (ssize_t)(sizeof(preface) - 1));
    send_frame(sv[1], 0x4, 0, 0, NULL, 0);
    return sv[1];
}

static void stop(server_t *srv, int fd) {
    close(fd);
    pthread_join(srv->tid, NULL);
}

/* Read exactly len bytes before the deadline; -1 on timeout or EOF. */
static int read_full(int fd, unsigned char *buf, size_t len, uint64_t deadline) {
    size_t got = 0;
    while (got < len) {
        uint64_t now = now_ms();
        if (now >= deadline) return -1;
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int rc = poll(&p, 1, (int)(deadline - now));
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) return -1;
        ssize_t n = read(fd, buf + got, len - got);
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

typedef struct {
    uint8_t type;
    uint8_t flags;
    uint32_t sid;
    uint32_t len;
    unsigned char payload[16384];
} frame_t;

static int read_frame(int fd, frame_t *f, uint64_t deadline) {
    unsigned char h[9];
    if (read_full(fd, h, 9, deadline) != 0) return -1;
    f->len = ((uint32_t)h[0] << 16) | ((uint32_t)h[1] << 8) | h[2];
    f->type = h[3];
    f->flags = h[4];
    f->sid = (((uint32_t)h[5] & 0x7f) << 24) | ((uint32_t)h[6] << 16) | ((uint32_t)h[7] << 8) | h[8];
    if (f->len > sizeof(f->payload)) return -1;
    return f->len ? read_full(fd, f->payload, f->len, deadline) : 0;
}

/* Stream 1 blocks in its handler; stream 3 and a PING must still be answered. */
static void test_slow_handler_does_not_block(void) {
    printf("Testing slow handler does not hold back other streams...\n");
    server_t srv;
    int fd = start(&srv);
    send_frame(fd, 0x1, 0x5, 1, get_slow, sizeof(get_slow));
    /* Let stream 1's handler start before stream 3 arrives. */
    for (int i = 0; i < 200 && atomic_load(&g_slow_entered) == 0; i++) usleep(5000);
    assert(atomic_load(&g_slow_entered) == 1);
    send_frame(fd, 0x1, 0x5, 3, get_fast, sizeof(get_fast));
    static const unsigned char ping[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    send_frame(fd, 0x6, 0, 0, ping, sizeof(ping));

    bool got_fast = false, got_ack = false, got_slow = false;
    frame_t f;
    uint64_t deadline = now_ms() + 1500;
    while (!(got_fast && got_ack)) {
        if (read_frame(fd, &f, deadline) != 0) break;
        if (f.type == 0x1 && f.sid == 3) got_fast = true;
        if (f.type == 0x1 && f.sid == 1) got_slow = true;
        if (f.type == 0x6 && (f.flags & 0x1) && memcmp(f.payload, ping, 8) == 0) got_ack = true;
    }
    if (!got_fast || !got_ack)
        fprintf(stderr, "FAIL: fast response %d, PING ACK %d while stream 1's handler ran\n",
                got_fast, got_ack);
    assert(got_fast);
    assert(got_ack);
    assert(!got_slow);
    assert(atomic_load(&g_slow_finished) == 0);

    release_slow();
    deadline = now_ms() + 3000;
    while (!got_slow) {
        assert(read_frame(fd, &f, deadline) == 0);
        if (f.type == 0x1 && f.sid == 1) got_slow = true;
    }
    stop(&srv, fd);
    printf("Passed slow handler does not hold back other streams.\n");
}

/* A stream reset while its handler runs: the late response is dropped and
 * the connection keeps working. */
static void test_reset_while_handler_runs(void) {
    printf("Testing stream reset while its handler runs...\n");
    pthread_mutex_lock(&g_mu);
    g_release = false;
    pthread_mutex_unlock(&g_mu);
    atomic_store(&g_slow_entered, 0);
    atomic_store(&g_slow_finished, 0);
    server_t srv;
    int fd = start(&srv);
    send_frame(fd, 0x1, 0x5, 1, get_slow, sizeof(get_slow));
    for (int i = 0; i < 200 && atomic_load(&g_slow_entered) == 0; i++) usleep(5000);
    assert(atomic_load(&g_slow_entered) == 1);
    static const unsigned char cancel[4] = {0, 0, 0, 0x8};
    send_frame(fd, 0x3, 0, 1, cancel, sizeof(cancel));
    /* Frames are handled in order: the PING ACK shows the reset was seen
     * before the handler returns. */
    static const unsigned char ping[8] = {9, 9, 9, 9, 9, 9, 9, 9};
    send_frame(fd, 0x6, 0, 0, ping, sizeof(ping));
    frame_t f;
    uint64_t deadline = now_ms() + 2000;
    for (;;) {
        assert(read_frame(fd, &f, deadline) == 0);
        assert(!(f.type == 0x1 && f.sid == 1));
        if (f.type == 0x6 && (f.flags & 0x1) && memcmp(f.payload, ping, 8) == 0) break;
    }
    release_slow();
    for (int i = 0; i < 200 && atomic_load(&g_slow_finished) == 0; i++) usleep(5000);
    assert(atomic_load(&g_slow_finished) == 1);
    send_frame(fd, 0x1, 0x5, 3, get_fast, sizeof(get_fast));
    deadline = now_ms() + 2000;
    bool got_fast = false;
    while (!got_fast) {
        assert(read_frame(fd, &f, deadline) == 0);
        assert(!(f.type == 0x1 && f.sid == 1)); /* reset stream stays silent */
        assert(f.type != 0x7);                  /* no GOAWAY */
        if (f.type == 0x1 && f.sid == 3) got_fast = true;
    }
    stop(&srv, fd);
    printf("Passed stream reset while its handler runs.\n");
}

/* HEADERS on a stream whose handler still runs: the stream is half-closed
 * (remote), so it is a STREAM_CLOSED stream error (RFC 9113 section 5.1),
 * whatever the block holds. */
static void test_headers_while_handler_runs(void) {
    printf("Testing HEADERS on a stream whose handler runs...\n");
    pthread_mutex_lock(&g_mu);
    g_release = false;
    pthread_mutex_unlock(&g_mu);
    atomic_store(&g_slow_entered, 0);
    atomic_store(&g_slow_finished, 0);
    server_t srv;
    int fd = start(&srv);
    send_frame(fd, 0x1, 0x5, 1, get_slow, sizeof(get_slow));
    for (int i = 0; i < 200 && atomic_load(&g_slow_entered) == 0; i++) usleep(5000);
    assert(atomic_load(&g_slow_entered) == 1);
    send_frame(fd, 0x1, 0x5, 1, get_fast, sizeof(get_fast));
    frame_t f;
    uint64_t deadline = now_ms() + 2000;
    for (;;) {
        assert(read_frame(fd, &f, deadline) == 0);
        assert(f.type != 0x7);
        if (f.type == 0x3 && f.sid == 1) break;
    }
    uint32_t err = ((uint32_t)f.payload[0] << 24) | ((uint32_t)f.payload[1] << 16) |
                   ((uint32_t)f.payload[2] << 8) | f.payload[3];
    assert(err == 0x5); /* STREAM_CLOSED */
    release_slow();
    for (int i = 0; i < 200 && atomic_load(&g_slow_finished) == 0; i++) usleep(5000);
    assert(atomic_load(&g_slow_finished) == 1);
    stop(&srv, fd);
    printf("Passed HEADERS on a stream whose handler runs.\n");
}

/* A push from a handler thread: PUSH_PROMISE on the request stream before
 * the handler's response HEADERS. */
static void test_push_from_handler_thread(void) {
    printf("Testing server push from a handler thread...\n");
    server_t srv;
    int fd = start(&srv);
    send_frame(fd, 0x1, 0x5, 1, get_push, sizeof(get_push));
    frame_t f;
    uint64_t deadline = now_ms() + 2000;
    bool promised = false, answered = false;
    while (!answered) {
        assert(read_frame(fd, &f, deadline) == 0);
        if (f.type == 0x5 && f.sid == 1) promised = true;
        if (f.type == 0x1 && f.sid == 1) {
            assert(promised);
            answered = true;
        }
    }
    assert(atomic_load(&g_push_rc) == 0);
    stop(&srv, fd);
    printf("Passed server push from a handler thread.\n");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    test_slow_handler_does_not_block();
    test_reset_while_handler_runs();
    test_headers_while_handler_runs();
    test_push_from_handler_thread();
    printf("All HTTP/2 dispatch tests passed!\n");
    return 0;
}
