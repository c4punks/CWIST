/* HTTP/2 connection lifecycle: idle GOAWAY grace window, peer GOAWAY,
 * per-stream progress deadlines, graceful shutdown, the per-connection
 * request body budget and request field checks. The timeouts are
 * env knobs read once per process, so these run in their own binary with
 * short values set before the first connection. Connections are cleartext
 * (h2c) over a socketpair so frames can be read after the server closed. */
#include <cwist/net/http/http2.h>
#include <cwist/net/http/https.h>
#include <cwist/net/http/async.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/sys/app/shutdown.h>

#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define IDLE_MS 1000
#define GRACE_MS 1500
#define STREAM_MS 700
#define BODY_BUDGET 100000

static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
/* GET / (https, authority h) */
static const unsigned char get_root[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
/* POST / */
static const unsigned char post_root[] = {0x83, 0x87, 0x84, 0x01, 0x01, 'h'};

typedef struct {
    int fd;
    pthread_t tid;
    _Atomic bool done;
} server_t;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void *slow_respond(void *arg) {
    usleep(300 * 1000);
    cwist_async_respond((cwist_async *)arg, CWIST_HTTP_OK, "text/plain", "late", 4);
    return NULL;
}

static void handler(void *ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)ctx;
    if (strcmp(req->path->data, "/slow") == 0) {
        cwist_async *a = cwist_async_defer(req, res);
        assert(a != NULL);
        pthread_t t;
        assert(pthread_create(&t, NULL, slow_respond, a) == 0);
        pthread_detach(t);
        return;
    }
    if (strcmp(req->path->data, "/push") == 0) {
        assert(cwist_http2_push_resource(req, "/pushed", "text/plain",
                                         (const unsigned char *)"pp", 2) == 0);
    }
    if (strcmp(req->path->data, "/big") == 0) {
        static char big[100000];
        memset(big, 'b', sizeof(big));
        cwist_sstring_assign_len(res->body, big, sizeof(big));
        return;
    }
    cwist_sstring_assign(res->body, "ok");
}

static void *server_main(void *arg) {
    server_t *srv = arg;
    cwist_https_connection conn = {.fd = srv->fd,
                                   .ssl = NULL,
                                   .negotiated_http2 = true,
                                   .negotiated_protocol = CWIST_HTTPS_PROTOCOL_HTTP2};
    cwist_http2_serve_connection(&conn, NULL, handler);
    /* Like the h2c handoff: close once the session returns. */
    close(srv->fd);
    atomic_store(&srv->done, true);
    return NULL;
}

/* Start a server on one end of a socketpair; returns the client end with the
 * preface and an empty SETTINGS already sent. */
static int start(server_t *srv) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    srv->fd = sv[0];
    atomic_store(&srv->done, false);
    assert(pthread_create(&srv->tid, NULL, server_main, srv) == 0);
    assert(write(sv[1], preface, sizeof(preface) - 1) == (ssize_t)(sizeof(preface) - 1));
    static const unsigned char settings[9] = {0, 0, 0, 4, 0, 0, 0, 0, 0};
    assert(write(sv[1], settings, sizeof(settings)) == (ssize_t)sizeof(settings));
    return sv[1];
}

static void stop(server_t *srv, int fd) {
    close(fd);
    pthread_join(srv->tid, NULL);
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

typedef struct {
    uint8_t type, flags;
    uint32_t sid, len;
    unsigned char payload[16384];
} frame_t;

/* Read one frame, waiting at most @p timeout_ms. 1 = frame, 0 = timeout,
 * -1 = EOF or error. */
static int read_frame(int fd, frame_t *f, int timeout_ms) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr == 0) return 0;
    if (pr < 0) return -1;
    unsigned char hdr[9];
    size_t got = 0;
    while (got < 9) {
        ssize_t n = read(fd, hdr + got, 9 - got);
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    f->len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
    f->type = hdr[3];
    f->flags = hdr[4];
    f->sid = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
             ((uint32_t)hdr[7] << 8) | hdr[8];
    assert(f->len <= sizeof(f->payload));
    got = 0;
    while (got < f->len) {
        ssize_t n = read(fd, f->payload + got, f->len - got);
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    return 1;
}

static uint32_t u32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* Read frames until one of @p type arrives (optionally on @p sid), within
 * @p timeout_ms. Returns 1 when found, 0 on timeout, -1 on EOF. */
static int wait_for(int fd, uint8_t type, int64_t sid, frame_t *f, int timeout_ms) {
    uint64_t end = now_ms() + (uint64_t)timeout_ms;
    for (;;) {
        uint64_t now = now_ms();
        if (now >= end) return 0;
        int rc = read_frame(fd, f, (int)(end - now));
        if (rc <= 0) return rc;
        if (f->type == 0x4 && !(f->flags & 1)) {
            static const unsigned char ack[9] = {0, 0, 0, 4, 1, 0, 0, 0, 0};
            (void)!write(fd, ack, sizeof(ack));
        }
        if (f->type == type && (sid < 0 || f->sid == (uint32_t)sid)) return 1;
    }
}

/* #1530: after the idle GOAWAY the connection serves the grace window. A
 * PING sent after the GOAWAY is still answered; a new stream above the
 * announced last stream id is refused, not processed; the connection closes
 * once the grace window is over. */
static void test_idle_goaway_grace(void) {
    server_t srv;
    int fd = start(&srv);
    frame_t f;
    uint64_t t0 = now_ms();
    assert(wait_for(fd, 0x7, 0, &f, IDLE_MS + 1000) == 1);
    uint64_t goaway_at = now_ms();
    assert(goaway_at - t0 >= IDLE_MS - 50);
    assert(u32(f.payload) == 0 && u32(f.payload + 4) == 0); /* last 0, NO_ERROR */

    usleep(100 * 1000);
    static const unsigned char ping[8] = "graceful";
    send_frame(fd, 0x6, 0, 0, ping, 8);
    assert(wait_for(fd, 0x6, 0, &f, 500) == 1);
    assert((f.flags & 1) && memcmp(f.payload, ping, 8) == 0);

    send_frame(fd, 0x1, 0x5, 1, get_root, sizeof(get_root));
    assert(wait_for(fd, 0x3, 1, &f, 500) == 1);
    assert(u32(f.payload) == 0x7); /* REFUSED_STREAM: safe to retry */

    /* Closed at the end of the grace window, not before. */
    int rc;
    do rc = read_frame(fd, &f, GRACE_MS + 1000);
    while (rc == 1);
    uint64_t closed_at = now_ms();
    assert(rc == -1);
    assert(closed_at - goaway_at >= GRACE_MS - 100);
    assert(closed_at - goaway_at <= GRACE_MS + 1000);
    stop(&srv, fd);
    printf("Passed idle GOAWAY grace window.\n");
}

/* #1529: a client GOAWAY(NO_ERROR) stops new streams but the streams the
 * client opened are still answered: a deferred response that completes
 * later, and a body larger than the initial window that needs
 * WINDOW_UPDATE. The connection closes once they are done. */
static void test_peer_goaway_keeps_streams(void) {
    static const unsigned char goaway[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    /* GET /slow (deferred ~300 ms) */
    static const unsigned char get_slow[] = {0x82, 0x87, 0x04, 0x05, '/', 's', 'l',
                                             'o',  'w',  0x01, 0x01, 'h'};
    static const unsigned char get_big[] = {0x82, 0x87, 0x04, 0x04, '/', 'b',
                                            'i',  'g',  0x01, 0x01, 'h'};
    frame_t f;
    {
        server_t srv;
        int fd = start(&srv);
        send_frame(fd, 0x1, 0x5, 1, get_slow, sizeof(get_slow));
        send_frame(fd, 0x7, 0, 0, goaway, sizeof(goaway));
        assert(wait_for(fd, 0x1, 1, &f, 2000) == 1);
        assert(wait_for(fd, 0x0, 1, &f, 2000) == 1);
        assert(f.len == 4 && memcmp(f.payload, "late", 4) == 0 && (f.flags & 1));
        /* Nothing left in flight: the server closes. */
        int rc;
        do rc = read_frame(fd, &f, 2000);
        while (rc == 1);
        assert(rc == -1);
        stop(&srv, fd);
    }
    {
        server_t srv;
        int fd = start(&srv);
        send_frame(fd, 0x1, 0x5, 1, get_big, sizeof(get_big));
        send_frame(fd, 0x7, 0, 0, goaway, sizeof(goaway));
        size_t got = 0;
        bool end = false, credited = false;
        while (!end) {
            int rc = read_frame(fd, &f, 2000);
            assert(rc == 1);
            assert(f.type != 0x3 && f.type != 0x7);
            if (f.type == 0x0 && f.sid == 1) {
                got += f.len;
                end = (f.flags & 1) != 0;
            }
            if (!credited && got >= 65535) {
                static const unsigned char inc[4] = {0, 1, 0, 0};
                send_frame(fd, 0x8, 0, 0, inc, 4);
                send_frame(fd, 0x8, 0, 1, inc, 4);
                credited = true;
            }
        }
        assert(got == 100000);
        int rc;
        do rc = read_frame(fd, &f, 2000);
        while (rc == 1);
        assert(rc == -1);
        stop(&srv, fd);
    }
    {
        /* No stream in flight: GOAWAY closes the connection right away. */
        server_t srv;
        int fd = start(&srv);
        uint64_t t0 = now_ms();
        send_frame(fd, 0x7, 0, 0, goaway, sizeof(goaway));
        int rc;
        do rc = read_frame(fd, &f, 2000);
        while (rc == 1);
        assert(rc == -1 && now_ms() - t0 < 1000);
        stop(&srv, fd);
    }
    printf("Passed peer GOAWAY keeps in-flight streams.\n");
}

/* #1527: a request stream whose body stalls is reset with CANCEL after the
 * stream timeout while the connection stays usable; body progress pushes
 * the deadline out. */
static void test_stream_progress_deadline(void) {
    static const unsigned char ping[8] = "stalled!";
    frame_t f;
    {
        server_t srv;
        int fd = start(&srv);
        uint64_t t0 = now_ms();
        send_frame(fd, 0x1, 0x4, 1, post_root, sizeof(post_root));
        assert(wait_for(fd, 0x3, 1, &f, STREAM_MS + 1000) == 1);
        uint64_t reset_at = now_ms() - t0;
        assert(u32(f.payload) == 0x8); /* CANCEL */
        assert(reset_at >= STREAM_MS - 50 && reset_at < STREAM_MS + 700);
        send_frame(fd, 0x6, 0, 0, ping, 8);
        assert(wait_for(fd, 0x6, 0, &f, 500) == 1 && (f.flags & 1));
        stop(&srv, fd);
    }
    {
        /* DATA every STREAM_MS / 2 for about 2 * STREAM_MS keeps the stream. */
        server_t srv;
        int fd = start(&srv);
        send_frame(fd, 0x1, 0x4, 1, post_root, sizeof(post_root));
        for (int i = 0; i < 4; i++) {
            usleep(STREAM_MS / 2 * 1000);
            send_frame(fd, 0x0, 0, 1, "x", 1);
        }
        send_frame(fd, 0x0, 0x1, 1, "y", 1);
        bool body = false;
        for (;;) {
            int rc = read_frame(fd, &f, 2000);
            assert(rc == 1);
            assert(f.type != 0x3 && f.type != 0x7);
            if (f.type == 0x0 && f.sid == 1) {
                body = f.len == 2 && memcmp(f.payload, "ok", 2) == 0;
                break;
            }
        }
        assert(body);
        stop(&srv, fd);
    }
    printf("Passed per-stream progress deadline.\n");
}

/* #1527: PINGs alone do not reset the idle timer; the idle GOAWAY arrives on
 * time even while the client pings every 200 ms. */
static void test_ping_is_not_activity(void) {
    static const unsigned char ping[8] = "keepme!!";
    server_t srv;
    int fd = start(&srv);
    frame_t f;
    uint64_t t0 = now_ms();
    bool goaway = false;
    while (!goaway && now_ms() - t0 < IDLE_MS + 1500) {
        send_frame(fd, 0x6, 0, 0, ping, 8);
        int rc;
        while ((rc = read_frame(fd, &f, 200)) == 1) {
            if (f.type == 0x7) {
                goaway = true;
                break;
            }
        }
        assert(rc != -1 || goaway);
    }
    assert(goaway);
    assert(now_ms() - t0 < IDLE_MS + 500);
    stop(&srv, fd);
    printf("Passed PING does not hold an idle connection.\n");
}

/* #1531: a shutdown request wakes a session blocked waiting for frames: it
 * sends GOAWAY(last processed stream, NO_ERROR) at once, still finishes a
 * deferred response in flight during the grace window, then closes. */
static void test_shutdown_sends_goaway(void) {
    static const unsigned char get_slow[] = {0x82, 0x87, 0x04, 0x05, '/', 's', 'l',
                                             'o',  'w',  0x01, 0x01, 'h'};
    frame_t f;
    for (int inflight = 0; inflight < 2; inflight++) {
        server_t srv;
        int fd = start(&srv);
        if (inflight) {
            send_frame(fd, 0x1, 0x5, 1, get_slow, sizeof(get_slow));
            usleep(50 * 1000); /* the handler has deferred */
        } else {
            send_frame(fd, 0x1, 0x5, 1, get_root, sizeof(get_root));
            assert(wait_for(fd, 0x0, 1, &f, 1000) == 1);
            usleep(100 * 1000); /* back in the frame wait */
        }
        uint64_t t0 = now_ms();
        cwist_shutdown_request();
        assert(wait_for(fd, 0x7, 0, &f, 1000) == 1);
        assert(now_ms() - t0 < 300);
        assert(u32(f.payload) == 1 && u32(f.payload + 4) == 0);
        if (inflight) {
            assert(wait_for(fd, 0x0, 1, &f, 1000) == 1);
            assert(f.len == 4 && memcmp(f.payload, "late", 4) == 0);
        }
        int rc;
        do rc = read_frame(fd, &f, GRACE_MS + 1000);
        while (rc == 1);
        assert(rc == -1);
        stop(&srv, fd);
        cwist_shutdown_reset();
    }
    printf("Passed shutdown sends GOAWAY at once.\n");
}

/* Read frames until stream @p sid ends with DATA "ok" (1) or is reset (0);
 * the RST_STREAM error code goes to @p err. */
static int stream_outcome(int fd, uint32_t sid, uint32_t *err) {
    frame_t f;
    for (;;) {
        int rc = read_frame(fd, &f, 2000);
        assert(rc == 1);
        assert(f.type != 0x7);
        if (f.sid != sid) continue;
        if (f.type == 0x3) {
            *err = u32(f.payload);
            return 0;
        }
        if (f.type == 0x0) {
            assert(f.len == 2 && memcmp(f.payload, "ok", 2) == 0);
            return 1;
        }
    }
}

static void send_body(int fd, uint32_t sid, size_t len, bool end) {
    static unsigned char chunk[16384];
    while (len > 0) {
        size_t n = len < sizeof(chunk) ? len : sizeof(chunk);
        len -= n;
        send_frame(fd, 0x0, (end && len == 0) ? 0x1 : 0, sid, chunk, n);
    }
}

/* #1575: request bodies buffered on a connection are bounded by
 * CWIST_HTTP2_CONN_BODY_BUDGET (BODY_BUDGET here), not only per stream. The
 * stream whose DATA would go past it is refused; a finished stream returns
 * its share, so a later stream fits again. */
static void test_conn_body_budget(void) {
    server_t srv;
    int fd = start(&srv);
    uint32_t err = 0;
    send_frame(fd, 0x1, 0x4, 1, post_root, sizeof(post_root));
    send_frame(fd, 0x1, 0x4, 3, post_root, sizeof(post_root));
    send_body(fd, 1, BODY_BUDGET / 2 + 1000, false);
    send_body(fd, 3, BODY_BUDGET / 2 + 1000, false);
    assert(stream_outcome(fd, 3, &err) == 0 && err == 0x7); /* REFUSED_STREAM */
    send_frame(fd, 0x0, 0x1, 1, NULL, 0);
    assert(stream_outcome(fd, 1, &err) == 1);
    /* Stream 1 is done: its bytes no longer count. */
    send_frame(fd, 0x1, 0x4, 5, post_root, sizeof(post_root));
    send_body(fd, 5, BODY_BUDGET / 2 + 1000, true);
    assert(stream_outcome(fd, 5, &err) == 1);
    stop(&srv, fd);
    printf("Passed per-connection request body budget.\n");
}

/* #1588: a trailer field that may not appear in trailers is dropped, not a
 * reason to reset the stream (RFC 9110 section 6.5.1); a connection-specific
 * field in trailers still makes the request malformed. */
static void test_trailer_fields(void) {
    static const unsigned char ctype[] = {0x00, 12, 'c', 'o', 'n', 't', 'e', 'n', 't', '-', 't',
                                          'y',  'p', 'e', 4,   't', 'e', 'x', 't'};
    static const unsigned char conn_field[] = {0x00, 10,  'c', 'o', 'n', 'n', 'e', 'c',
                                               't',  'i', 'o', 'n', 5,   'c', 'l', 'o',
                                               's',  'e'};
    server_t srv;
    int fd = start(&srv);
    uint32_t err = 0;
    send_frame(fd, 0x1, 0x4, 1, post_root, sizeof(post_root));
    send_frame(fd, 0x0, 0, 1, "x", 1);
    send_frame(fd, 0x1, 0x5, 1, ctype, sizeof(ctype));
    assert(stream_outcome(fd, 1, &err) == 1);
    send_frame(fd, 0x1, 0x4, 3, post_root, sizeof(post_root));
    send_frame(fd, 0x0, 0, 3, "x", 1);
    send_frame(fd, 0x1, 0x5, 3, conn_field, sizeof(conn_field));
    assert(stream_outcome(fd, 3, &err) == 0 && err == 0x1); /* PROTOCOL_ERROR */
    stop(&srv, fd);
    printf("Passed prohibited trailer fields are dropped.\n");
}

/* #1588: Host is compared with :authority after normalization (RFC 9113
 * section 8.3.1): host names case-insensitively, an omitted port equal to
 * the scheme's default. A different host is still malformed. */
static void test_host_matches_authority(void) {
    static const struct {
        const char *authority, *host;
        int ok;
    } cases[] = {
        {"Example.com", "example.com", 1},
        {"example.com", "EXAMPLE.COM:443", 1},
        {"[::1]:443", "[::1]", 1},
        {"example.com:8443", "example.com", 0},
        {"example.com", "other.com", 0},
    };
    server_t srv;
    int fd = start(&srv);
    uint32_t sid = 1;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++, sid += 2) {
        unsigned char block[128];
        size_t n = 0, al = strlen(cases[i].authority), hl = strlen(cases[i].host);
        block[n++] = 0x82; /* GET */
        block[n++] = 0x87; /* https */
        block[n++] = 0x84; /* / */
        block[n++] = 0x01; /* :authority, literal value */
        block[n++] = (unsigned char)al;
        memcpy(block + n, cases[i].authority, al);
        n += al;
        block[n++] = 0x00;
        block[n++] = 4;
        memcpy(block + n, "host", 4);
        n += 4;
        block[n++] = (unsigned char)hl;
        memcpy(block + n, cases[i].host, hl);
        n += hl;
        send_frame(fd, 0x1, 0x5, sid, block, n);
        uint32_t err = 0;
        int ok = stream_outcome(fd, sid, &err);
        assert(ok == cases[i].ok);
        if (!ok) assert(err == 0x1);
    }
    stop(&srv, fd);
    printf("Passed Host compared with normalized :authority.\n");
}

/* #1588: a push on cleartext h2c promises an http request; :scheme https
 * would claim authority the server does not have there (RFC 9113 section
 * 8.4). */
static void test_push_scheme_h2c(void) {
    static const unsigned char get_push[] = {0x82, 0x87, 0x04, 0x05, '/', 'p', 'u',
                                             's',  'h',  0x01, 0x01, 'h'};
    server_t srv;
    int fd = start(&srv);
    frame_t f;
    send_frame(fd, 0x1, 0x5, 1, get_push, sizeof(get_push));
    assert(wait_for(fd, 0x5, 1, &f, 2000) == 1);
    assert(f.len > 6);
    assert(f.payload[4] == 0x82);
    assert(f.payload[5] == 0x86); /* :scheme http (static index 6) */
    stop(&srv, fd);
    printf("Passed h2c push uses :scheme http.\n");
}

/* #1588: after a shutdown GOAWAY, a stream the GOAWAY announced is finished
 * even when it is still sending once the grace window is over (here it
 * waits for client credit). The connection closes once it is done. */
static void test_goaway_finishes_streams(void) {
    static const unsigned char get_big[] = {0x82, 0x87, 0x04, 0x04, '/', 'b',
                                            'i',  'g',  0x01, 0x01, 'h'};
    static const unsigned char one[4] = {0, 0, 0, 1};
    static const unsigned char inc[4] = {0, 1, 0, 0};
    server_t srv;
    int fd = start(&srv);
    frame_t f;
    send_frame(fd, 0x1, 0x5, 1, get_big, sizeof(get_big));
    assert(wait_for(fd, 0x0, 1, &f, 1000) == 1);
    size_t got = f.len;
    cwist_shutdown_request();
    uint64_t t0 = now_ms();
    bool goaway = false;
    /* Hold credit back past the grace window, making progress meanwhile. */
    while (now_ms() - t0 < GRACE_MS + 400) {
        send_frame(fd, 0x8, 0, 0, one, 4);
        int rc;
        while ((rc = read_frame(fd, &f, 200)) == 1) {
            if (f.type == 0x7) goaway = true;
            if (f.type == 0x0 && f.sid == 1) got += f.len;
        }
        assert(rc == 0); /* still open */
    }
    assert(goaway && got < 100000);
    send_frame(fd, 0x8, 0, 0, inc, 4);
    send_frame(fd, 0x8, 0, 1, inc, 4);
    bool end = false;
    int rc;
    while (!end && (rc = read_frame(fd, &f, 2000)) == 1) {
        if (f.type == 0x0 && f.sid == 1) {
            got += f.len;
            end = (f.flags & 1) != 0;
        }
    }
    assert(end && got == 100000);
    /* Nothing left in flight: closed. */
    do rc = read_frame(fd, &f, 2000);
    while (rc == 1);
    assert(rc == -1);
    stop(&srv, fd);
    cwist_shutdown_reset();
    printf("Passed GOAWAY lets announced streams finish.\n");
}

/* #1921: a 0-byte HEADERS(END_HEADERS=0) frame must not bypass the
 * CONTINUATION stall deadline (h2_can_park/h2_can_yield must check
 * expecting_continuation, not cont_len > 0). */
static void test_zero_byte_headers_continuation_deadline(void) {
    server_t srv;
    int fd = start(&srv);
    frame_t f;
    /* Complete initial SETTINGS exchange so wait_for() does not inject a
     * SETTINGS ACK while the server is waiting for CONTINUATION. */
    assert(wait_for(fd, 0x4, 0, &f, 2000) == 1);
    uint64_t t0 = now_ms();
    /* 0-byte HEADERS without END_HEADERS on an otherwise idle connection. */
    send_frame(fd, 0x1, 0x0, 1, NULL, 0);
    assert(wait_for(fd, 0x7, 0, &f, STREAM_MS + 1000) == 1);
    uint64_t elapsed = now_ms() - t0;
    assert(f.len == 8);
    assert(u32(f.payload + 4) == 0x1); /* PROTOCOL_ERROR, not idle NO_ERROR */
    assert(elapsed >= STREAM_MS - 50 && elapsed < IDLE_MS + 300);
    stop(&srv, fd);
    printf("Passed 0-byte HEADERS enforces CONTINUATION stall deadline.\n");
}

/* #1921: when a CONTINUATION-deferred new stream is refused at END_HEADERS
 * (e.g., GOAWAY sent mid-CONTINUATION on shutdown), its header block must
 * still be HPACK-decoded so dynamic table state stays synchronized for
 * already-open streams. */
static void test_continuation_deferred_refusal_hpack_sync(void) {
    server_t srv;
    int fd = start(&srv);
    frame_t f;

    /* Open stream 1 (POST / without END_STREAM) so it stays open after GOAWAY. */
    send_frame(fd, 0x1, 0x4, 1, post_root, sizeof(post_root));
    /* Ping round-trip ensures initial SETTINGS are acked and stream 1 is registered. */
    static const unsigned char ping[8] = "sync1921";
    send_frame(fd, 0x6, 0, 0, ping, 8);
    do {
        assert(wait_for(fd, 0x6, 0, &f, 2000) == 1);
    } while (!(f.flags & 1));

    /* Start stream 3 with HEADERS(END_HEADERS=0): accepted initially. */
    static const unsigned char s3_p1[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    /* CONTINUATION inserts x-ref: 1 into HPACK dynamic table at index 62. */
    static const unsigned char s3_p2[] = {0x40, 5, 'x', '-', 'r', 'e', 'f', 1, '1'};
    send_frame(fd, 0x1, 0x1, 3, s3_p1, sizeof(s3_p1));
    usleep(50 * 1000);

    /* Request shutdown so server sends GOAWAY(last_stream_id=1) before stream 3's
     * CONTINUATION arrives; stream 3 is then refused inside h2_handle_continuation(). */
    cwist_shutdown_request();
    assert(wait_for(fd, 0x7, 0, &f, 2000) == 1);
    assert(f.len == 8 && u32(f.payload) == 1 && u32(f.payload + 4) == 0); /* NO_ERROR */

    /* Complete stream 3's CONTINUATION (refused with REFUSED_STREAM), then send
     * trailing HEADERS on stream 1 referencing dynamic index 62 (0xbe). */
    send_frame(fd, 0x9, 0x4, 3, s3_p2, sizeof(s3_p2));
    static const unsigned char tr1_indexed[] = {0xbe};
    send_frame(fd, 0x1, 0x5, 1, tr1_indexed, sizeof(tr1_indexed));

    bool saw_rst3 = false, saw_ok1 = false;
    uint64_t end = now_ms() + 2500;
    while (!(saw_rst3 && saw_ok1)) {
        uint64_t now = now_ms();
        assert(now < end);
        int rc = read_frame(fd, &f, (int)(end - now));
        assert(rc == 1);
        /* Must not send GOAWAY(COMPRESSION_ERROR). */
        assert(!(f.type == 0x7 && f.len == 8 && u32(f.payload + 4) == 0x9));
        if (f.type == 0x3 && f.sid == 3) {
            assert(f.len == 4 && u32(f.payload) == 0x7); /* REFUSED_STREAM */
            saw_rst3 = true;
        }
        if (f.type == 0x0 && f.sid == 1) {
            assert(f.len == 2 && memcmp(f.payload, "ok", 2) == 0);
            saw_ok1 = true;
        }
    }
    assert(saw_rst3 && saw_ok1);
    stop(&srv, fd);
    cwist_shutdown_reset();
    printf("Passed CONTINUATION-deferred refusal preserves HPACK dynamic table.\n");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", IDLE_MS);
    setenv("CWIST_HTTP2_IDLE_TIMEOUT_MS", buf, 1);
    snprintf(buf, sizeof(buf), "%d", GRACE_MS);
    setenv("CWIST_HTTP2_GOAWAY_GRACE_MS", buf, 1);
    snprintf(buf, sizeof(buf), "%d", STREAM_MS);
    setenv("CWIST_HTTP2_STREAM_TIMEOUT_MS", buf, 1);
    snprintf(buf, sizeof(buf), "%d", BODY_BUDGET);
    setenv("CWIST_HTTP2_CONN_BODY_BUDGET", buf, 1);

    test_idle_goaway_grace();
    test_peer_goaway_keeps_streams();
    test_stream_progress_deadline();
    test_zero_byte_headers_continuation_deadline();
    test_continuation_deferred_refusal_hpack_sync();
    test_ping_is_not_activity();
    test_conn_body_budget();
    test_trailer_fields();
    test_host_matches_authority();
    test_push_scheme_h2c();
    test_goaway_finishes_streams();
    test_shutdown_sends_goaway();
    printf("All HTTP/2 lifecycle tests passed!\n");
    return 0;
}
