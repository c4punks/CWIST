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
#include <stdlib.h>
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

#define BLOB_SIZE ((size_t)64 * 1024 * 1024)

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static bool g_release;
static atomic_int g_slow_entered;
static atomic_int g_slow_finished;
static atomic_int g_fast_entered;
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
    if (strcmp(path, "/up") == 0) {
        char size[32];
        snprintf(size, sizeof(size), "%zu", req->body->size);
        cwist_sstring_assign(res->body, size);
        return;
    }
    if (strcmp(path, "/blob") == 0) {
        char *blob = malloc(BLOB_SIZE);
        assert(blob != NULL);
        memset(blob, 'b', BLOB_SIZE);
        cwist_sstring_assign_len(res->body, blob, BLOB_SIZE);
        free(blob);
        return;
    }
    atomic_fetch_add(&g_fast_entered, 1);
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

/* A write may accept only part of the buffer, even on a blocking socket. */
static void write_all(int fd, const void *buf, size_t len) {
    const unsigned char *p = buf;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        assert(n > 0);
        p += n;
        len -= (size_t)n;
    }
}

static void send_frame(int fd, uint8_t type, uint8_t flags, uint32_t sid, const void *p,
                       size_t len) {
    unsigned char hdr[9] = {(unsigned char)(len >> 16), (unsigned char)(len >> 8),
                            (unsigned char)len,         type,
                            flags,                      (unsigned char)((sid >> 24) & 0x7f),
                            (unsigned char)(sid >> 16), (unsigned char)(sid >> 8),
                            (unsigned char)sid};
    write_all(fd, hdr, sizeof(hdr));
    write_all(fd, p, len);
}

static int start(server_t *srv) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    srv->fd = sv[0];
    assert(pthread_create(&srv->tid, NULL, server_main, srv) == 0);
    write_all(sv[1], preface, sizeof(preface) - 1);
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

/* Open POST /up on @p sid; @p length < 0 leaves content-length out. */
static void open_upload(int fd, uint32_t sid, long length) {
    unsigned char block[64] = {0x83, 0x87, 0x04, 0x03, '/', 'u', 'p', 0x01, 0x01, 'h'};
    size_t n = 10;
    if (length >= 0) {
        int digits = snprintf((char *)block + n + 3, sizeof(block) - n - 3, "%ld", length);
        block[n] = 0x0f; /* literal without indexing, static name 28 */
        block[n + 1] = 0x0d;
        block[n + 2] = (unsigned char)digits;
        n += 3 + (size_t)digits;
    }
    send_frame(fd, 0x1, 0x4, sid, block, n);
}

static uint32_t get_u32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* #1629: bodies that together exceed the 32 MiB connection budget wait for
 * stream credit. A client that respects its windows gets every one of them
 * through, whether or not it declares the length; the server never refuses a
 * stream and the open windows never promise more than the budget. */
static void test_uploads_wait_for_budget(bool declared) {
    enum { UPLOADS = 12 };
    const size_t size = (size_t)9 * 1024 * 1024;
    const int64_t budget = 32 * 1024 * 1024;
    static unsigned char data[16384];
    int64_t window[UPLOADS], conn_window = 65535;
    size_t sent[UPLOADS] = {0};
    bool answered[UPLOADS] = {false};
    server_t srv;
    int fd = start(&srv);
    uint64_t deadline = now_ms() + 60000;
    frame_t f;

    assert(read_frame(fd, &f, deadline) == 0 && f.type == 0x4);
    int64_t initial = 65535;
    for (uint32_t i = 0; i + 6 <= f.len; i += 6)
        if (f.payload[i] == 0 && f.payload[i + 1] == 4) initial = get_u32(f.payload + i + 2);
    for (int i = 0; i < UPLOADS; i++) {
        window[i] = initial;
        open_upload(fd, (uint32_t)(2 * i + 1), declared ? (long)size : -1);
    }

    int done = 0;
    while (done < UPLOADS) {
        bool progress = false;
        for (int i = 0; i < UPLOADS; i++) {
            while (sent[i] < size && window[i] > 0 && conn_window > 0) {
                size_t n = size - sent[i] < sizeof(data) ? size - sent[i] : sizeof(data);
                if ((int64_t)n > window[i]) n = (size_t)window[i];
                if ((int64_t)n > conn_window) n = (size_t)conn_window;
                sent[i] += n;
                window[i] -= (int64_t)n;
                conn_window -= (int64_t)n;
                send_frame(fd, 0x0, sent[i] == size, (uint32_t)(2 * i + 1), data, n);
                progress = true;
                struct pollfd p = {.fd = fd, .events = POLLIN};
                if (poll(&p, 1, 0) > 0) break;
            }
        }
        struct pollfd p = {.fd = fd, .events = POLLIN};
        if (progress && poll(&p, 1, 0) == 0) continue;
        assert(read_frame(fd, &f, deadline) == 0);
        assert(f.type != 0x3 && f.type != 0x7); /* nothing refused */
        int i = (int)(f.sid / 2);
        if (f.type == 0x8 && f.sid == 0) {
            conn_window += get_u32(f.payload);
        } else if (f.type == 0x8) {
            assert(i < UPLOADS);
            window[i] += get_u32(f.payload);
            int64_t promised = 0;
            for (int k = 0; k < UPLOADS; k++)
                if (!answered[k]) {
                    int64_t share = (int64_t)sent[k] + window[k];
                    promised += declared && share > (int64_t)size ? (int64_t)size : share;
                }
            assert(promised <= budget);
        } else if (f.type == 0x0 && f.len > 0) {
            assert(i < UPLOADS && sent[i] == size);
            assert(f.len == 7 && memcmp(f.payload, "9437184", 7) == 0);
        }
        if (f.type == 0x0 && (f.flags & 0x1)) {
            assert(!answered[i]);
            answered[i] = true;
            done++;
        }
    }
    stop(&srv, fd);
    printf("Passed concurrent uploads wait for the body budget (%s length).\n",
           declared ? "declared" : "unknown");
}

/* #1629: a declared length over the body limit is refused at once, before
 * the client sends any of it. */
static void test_oversized_upload_refused_early(void) {
    server_t srv;
    int fd = start(&srv);
    frame_t f;
    open_upload(fd, 1, 20L * 1024 * 1024);
    uint64_t deadline = now_ms() + 5000;
    do assert(read_frame(fd, &f, deadline) == 0);
    while (f.type != 0x3);
    assert(f.sid == 1 && get_u32(f.payload) == 0x7); /* REFUSED_STREAM */
    stop(&srv, fd);
    printf("Passed oversized upload refused before its body.\n");
}

/* #1628: after a 1 s RTT sample a client with large windows is not held to
 * 1.5 MiB per round trip. At the old rate the 64 MiB took at least 2.7 s.
 * Best of three, so a busy machine does not fail it. */
static void test_pacing_follows_peer_window(void) {
    static const unsigned char big_window[6] = {0, 4, 0x7f, 0xff, 0xff, 0xff};
    static const unsigned char credit[4] = {0x7f, 0, 0, 0};
    static const unsigned char get_blob[] = {0x82, 0x87, 0x04, 0x05, '/', 'b', 'l', 'o',
                                             'b',  0x01, 0x01, 'h'};
    uint64_t best = UINT64_MAX;
    for (int attempt = 0; attempt < 3 && best >= 2500; attempt++) {
        server_t srv;
        int fd = start(&srv);
        frame_t f;
        uint64_t deadline = now_ms() + 30000;
        do assert(read_frame(fd, &f, deadline) == 0);
        while (f.type != 0x6);
        struct timespec rtt = {.tv_sec = 1};
        nanosleep(&rtt, NULL);
        send_frame(fd, 0x6, 0x1, 0, f.payload, 8);
        send_frame(fd, 0x4, 0, 0, big_window, sizeof(big_window));
        send_frame(fd, 0x8, 0, 0, credit, sizeof(credit));
        send_frame(fd, 0x1, 0x5, 1, get_blob, sizeof(get_blob));
        size_t got = 0;
        uint64_t t0 = 0;
        bool end = false;
        while (!end) {
            assert(read_frame(fd, &f, deadline) == 0);
            assert(f.type != 0x3 && f.type != 0x7);
            if (f.type != 0x0) continue;
            if (!t0) t0 = now_ms();
            got += f.len;
            end = (f.flags & 0x1) != 0;
        }
        assert(got == BLOB_SIZE);
        uint64_t took = now_ms() - t0;
        if (took < best) best = took;
        stop(&srv, fd);
    }
    if (best >= 2500) fprintf(stderr, "64 MiB took %llu ms\n", (unsigned long long)best);
    assert(best < 2500);
    printf("Passed pacing follows the peer's window.\n");
}

/* #1921: follow-up HEADERS(END_HEADERS=0) + CONTINUATION on a half-closed
 * (remote) stream whose handler finishes mid-sequence must never resurrect
 * the closed stream ID or re-dispatch a second request, while still keeping
 * the HPACK dynamic table synchronized. */
static void test_continuation_no_closed_stream_resurrection(void) {
    printf("Testing HEADERS+CONTINUATION does not resurrect closed stream...\n");
    pthread_mutex_lock(&g_mu);
    g_release = false;
    pthread_mutex_unlock(&g_mu);
    atomic_store(&g_slow_entered, 0);
    atomic_store(&g_slow_finished, 0);
    atomic_store(&g_fast_entered, 0);

    server_t srv;
    int fd = start(&srv);

    /* Open stream 1 (/slow, END_HEADERS | END_STREAM) and wait for handler. */
    send_frame(fd, 0x1, 0x5, 1, get_slow, sizeof(get_slow));
    for (int i = 0; i < 200 && atomic_load(&g_slow_entered) == 0; i++) usleep(5000);
    assert(atomic_load(&g_slow_entered) == 1);

    /* Send follow-up HEADERS(END_HEADERS=0, END_STREAM=1) on stream 1 with an
     * incremental-indexing literal header split across CONTINUATION. */
    static const unsigned char follow_p1[] = {0x82, 0x87, 0x04, 0x05, '/', 'f', 'a', 's', 't',
                                              0x01, 0x01, 'h'};
    /* Literal Header Field with Incremental Indexing (new name x-r10: ok) -> index 62 */
    static const unsigned char follow_p2[] = {0x40, 5, 'x', '-', 'r', '1', '0', 2, 'o', 'k'};
    send_frame(fd, 0x1, 0x1, 1, follow_p1, sizeof(follow_p1));

    /* Wait for RST_STREAM(STREAM_CLOSED) on stream 1 so we know the server
     * processed follow_p1 while stream 1 was still in hc->streams. */
    frame_t f;
    uint64_t deadline = now_ms() + 3000;
    for (;;) {
        assert(read_frame(fd, &f, deadline) == 0);
        assert(f.type != 0x7);
        assert(!(f.type == 0x1 && f.sid == 1));
        if (f.type == 0x3 && f.sid == 1) {
            assert(f.len == 4 && get_u32(f.payload) == 0x5); /* STREAM_CLOSED */
            break;
        }
    }

    /* Release stream 1's handler so it completes while CONTINUATION is pending. */
    release_slow();
    for (int i = 0; i < 200 && atomic_load(&g_slow_finished) == 0; i++) usleep(5000);
    assert(atomic_load(&g_slow_finished) == 1);

    /* Now finish the CONTINUATION on stream 1, then send stream 3 referencing
     * dynamic table index 62 (0xbe) to verify HPACK stayed in sync. */
    send_frame(fd, 0x9, 0x4, 1, follow_p2, sizeof(follow_p2));
    static const unsigned char req3_indexed[] = {0x82, 0x87, 0x04, 0x05, '/', 'f', 'a',
                                                 's',  't',  0x01, 0x01, 'h', 0xbe};
    send_frame(fd, 0x1, 0x5, 3, req3_indexed, sizeof(req3_indexed));

    bool saw_resp3 = false;
    deadline = now_ms() + 3000;
    while (!saw_resp3) {
        assert(read_frame(fd, &f, deadline) == 0);
        assert(f.type != 0x7); /* must not GOAWAY (HPACK must stay in sync) */
        assert(!(f.type == 0x1 && f.sid == 1)); /* stream 1 must NOT be resurrected */
        if (f.type == 0x1 && f.sid == 3) saw_resp3 = true;
    }
    assert(saw_resp3);
    /* Only stream 3 ran /fast; stream 1 was never re-dispatched. */
    assert(atomic_load(&g_fast_entered) == 1);
    stop(&srv, fd);
    printf("Passed HEADERS+CONTINUATION does not resurrect closed stream.\n");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    test_slow_handler_does_not_block();
    test_reset_while_handler_runs();
    test_headers_while_handler_runs();
    test_continuation_no_closed_stream_resurrection();
    test_push_from_handler_thread();
    test_uploads_wait_for_budget(true);
    test_uploads_wait_for_budget(false);
    test_oversized_upload_refused_early();
    test_pacing_follows_peer_window();
    printf("All HTTP/2 dispatch tests passed!\n");
    return 0;
}
