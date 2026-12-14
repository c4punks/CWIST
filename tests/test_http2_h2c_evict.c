/* #1584: h2c slot eviction. Each cleartext h2c connection holds one of a
 * fixed number of handoff threads; when a new connection is refused because
 * all are taken, an idle h2c connection (no open stream, no progress for a
 * second) gives its slot up with GOAWAY instead of holding it for the whole
 * idle timeout. A connection with a stream in flight keeps its slot, and so
 * does an idle one when nobody was refused. Default idle timeout (300 s), so
 * this runs in its own binary. Connections are h2c over a socketpair, served
 * the way the h2c handoff thread serves them. */
#include <cwist/net/http/http2.h>
#include <cwist/net/http/https.h>
#include <cwist/core/sstring/sstring.h>
#include "../src/sys/app/h2c_slots_internal.h"

#include <assert.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
/* POST / (https, authority h) */
static const unsigned char post_root[] = {0x83, 0x87, 0x84, 0x01, 0x01, 'h'};

typedef struct {
    int fd;
    pthread_t tid;
} server_t;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void handler(void *ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)ctx;
    (void)req;
    cwist_sstring_assign(res->body, "ok");
}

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

/* Read and drop frames for @p ms. Returns the type of the first GOAWAY seen
 * (7), or -1 if the server closed without one, or 0 if neither happened. */
static int watch(int fd, int ms, bool *closed) {
    uint64_t end = now_ms() + (uint64_t)ms;
    int seen = 0;
    *closed = false;
    while (now_ms() < end) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        if (poll(&pfd, 1, (int)(end - now_ms())) <= 0) continue;
        unsigned char hdr[9];
        ssize_t n = read(fd, hdr, 9);
        if (n <= 0) {
            *closed = true;
            return seen ? seen : -1;
        }
        assert(n == 9);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        unsigned char payload[256];
        assert(len <= sizeof(payload));
        size_t got = 0;
        while (got < len) {
            n = read(fd, payload + got, len - got);
            assert(n > 0);
            got += (size_t)n;
        }
        if (hdr[3] == 0x4 && !(hdr[4] & 1)) send_frame(fd, 0x4, 1, 0, NULL, 0);
        if (hdr[3] == 0x7) seen = 7;
    }
    return seen;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    bool closed;

    /* Idle, but nobody was refused: the slot is kept. */
    server_t a;
    int fa = start(&a);
    assert(watch(fa, 1500, &closed) == 0 && !closed);

    /* A refusal while the only connection has a stream in flight: kept. */
    server_t b;
    int fb = start(&b);
    send_frame(fb, 0x1, 0x4, 1, post_root, sizeof(post_root));
    send_frame(fb, 0x0, 0, 1, "x", 1);
    usleep(1200 * 1000);
    stop(&a, fa); /* only b is left to answer the request */
    cwist_h2c_slots_note_refused();
    assert(watch(fb, 1500, &closed) == 0 && !closed);
    stop(&b, fb);
    usleep(1000 * 1000); /* let that request expire */

    /* A refusal with an idle connection: it gives its slot up. */
    server_t c;
    int fc = start(&c);
    cwist_h2c_slots_note_refused();
    uint64_t t0 = now_ms();
    assert(watch(fc, 2500, &closed) == 7 && closed);
    uint64_t took = now_ms() - t0;
    assert(took >= 900 && took < 2000);
    stop(&c, fc);

    printf("Passed idle h2c connection gives its slot to a refused one.\n");
    return 0;
}
