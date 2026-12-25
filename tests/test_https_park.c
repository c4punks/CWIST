/**
 * @file test_https_park.c
 * @brief TLS connections served through the HTTPS pool: idle parking, idle
 * expiry, live SSE streams that wait for events, and HTTP/2 responses that
 * are deferred or rewritten by middleware.
 *
 * The pool runs a single thread (CWIST_WORKER_THREADS=1) and may not start
 * another (CWIST_HTTPS_MAX_THREADS=1). A connection that kept that thread
 * while idle would stall every other one, so each case that opens a second
 * connection while the first is idle times out unless the first was parked.
 * Idle budgets are shortened so expiry is observable.
 *
 * The case with CWIST_HTTPS_PARK=0 runs in a child process, because cwist reads
 * that variable once.
 */
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/compress.h>
#include <cwist/net/http/https.h>
#include <cwist/net/http/async.h>
#include <cwist/net/http/sse.h>
#include <cwist/core/mem/gc.h>
#include <cwist/sys/app/shutdown.h>
#include <assert.h>
#include <dlfcn.h>
#include <poll.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <sys/epoll.h>
#else
#include <sys/event.h>
#endif
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *TEST_CERT = "example/othello-web/server.crt";
static const char *TEST_KEY = "example/othello-web/server.key";

#define IDLE_MS 1500
#define GRACE_MS 200
#define STREAM_MS 1000
#define DEFER_BODY "deferred-h2-body"
#define BIG_LEN 4000
#define HANDLER_END_MS 500

typedef struct {
    SSL_CTX *ctx;
    SSL *ssl;
    int fd;
} client_t;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* --- failing registrations of the park set --------------------------------- */

static _Atomic bool g_park_fails;
static _Atomic int g_park_failures, g_park_adds;

/* Stands in for the poller call of the park set: fails to add a descriptor while
 * g_park_fails is set, as the kernel does at a limit. */
static bool park_add_fails(void) {
    if (!atomic_load(&g_park_fails)) {
        atomic_fetch_add(&g_park_adds, 1);
        return false;
    }
    atomic_fetch_add(&g_park_failures, 1);
    errno = ENOSPC;
    return true;
}

#ifdef __linux__
int epoll_ctl(int epfd, int op, int fd, struct epoll_event *ev) {
    static int (*_Atomic real)(int, int, int, struct epoll_event *);
    if (!atomic_load(&real)) {
        void *sym = dlsym(RTLD_NEXT, "epoll_ctl");
        int (*fn)(int, int, int, struct epoll_event *);
        memcpy(&fn, &sym, sizeof(fn));
        atomic_store(&real, fn);
    }
    if (op == EPOLL_CTL_ADD && park_add_fails()) return -1;
    return atomic_load(&real)(epfd, op, fd, ev);
}
#else
int kevent(int kq, const struct kevent *changes, int nchanges, struct kevent *events, int nevents,
           const struct timespec *timeout) {
    static int (*_Atomic real)(int, const struct kevent *, int, struct kevent *, int,
                               const struct timespec *);
    if (!atomic_load(&real)) {
        void *sym = dlsym(RTLD_NEXT, "kevent");
        int (*fn)(int, const struct kevent *, int, struct kevent *, int, const struct timespec *);
        memcpy(&fn, &sym, sizeof(fn));
        atomic_store(&real, fn);
    }
    if (nchanges > 0 && (changes[0].flags & EV_ADD) && park_add_fails()) return -1;
    return atomic_load(&real)(kq, changes, nchanges, events, nevents, timeout);
}
#endif

/* --- routes --------------------------------------------------------------- */

static void hello_route(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_http_header_add(&res->headers, "Content-Type", "text/plain");
    cwist_sstring_assign(res->body, "hello");
}

static void *defer_worker(void *arg) {
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 50 * 1000 * 1000};
    nanosleep(&ts, NULL);
    assert(cwist_async_respond((cwist_async *)arg, CWIST_HTTP_OK, "text/plain", DEFER_BODY,
                               strlen(DEFER_BODY)));
    return NULL;
}

/* Sets a Content-Length that does not match the body cwist_async_respond()
 * stores later: the HTTP/2 encoder must send the real length, once. */
static void defer_route(cwist_http_request *req, cwist_http_response *res) {
    cwist_http_header_add(&res->headers, "Content-Length", "999");
    cwist_async *a = cwist_async_defer(req, res);
    assert(a != NULL);
    pthread_t t;
    assert(pthread_create(&t, NULL, defer_worker, a) == 0);
    pthread_detach(t);
}

/* Sets the Content-Length of the uncompressed body; the compress middleware
 * then shrinks the body after the handler returns. */
static void big_route(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    char body[BIG_LEN + 1];
    memset(body, 'a', BIG_LEN);
    body[BIG_LEN] = '\0';
    cwist_http_header_add(&res->headers, "Content-Type", "text/plain");
    cwist_http_header_add(&res->headers, "Content-Length", "4000");
    cwist_sstring_assign_len(res->body, body, BIG_LEN);
}

/* Streams the SSE routes opened and the test has not taken yet. */
static pthread_mutex_t g_sse_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_sse_cv = PTHREAD_COND_INITIALIZER;
static cwist_sse_stream_t *g_sse_opened;
static bool g_sse_release;

static bool sse_send(cwist_sse_stream_t *s, const char *text) {
    return cwist_sse_stream_send(s, NULL, NULL, -1, text).error.err_i16 == 0;
}

static cwist_sse_stream_t *sse_open(cwist_http_request *req) {
    cwist_sse_stream_t *s = cwist_sse_stream_open(req);
    assert(s != NULL);
    assert(sse_send(s, "hi"));
    pthread_mutex_lock(&g_sse_mu);
    assert(g_sse_opened == NULL);
    g_sse_opened = s;
    pthread_cond_broadcast(&g_sse_cv);
    pthread_mutex_unlock(&g_sse_mu);
    return s;
}

/* The stream outlives the handler; the test sends on it and closes it. */
static void sse_route(cwist_http_request *req, cwist_http_response *res) {
    (void)res;
    (void)sse_open(req);
}

static void handler_wait(void) {
    pthread_mutex_lock(&g_sse_mu);
    while (!g_sse_release) pthread_cond_wait(&g_sse_cv, &g_sse_mu);
    g_sse_release = false;
    pthread_mutex_unlock(&g_sse_mu);
}

static void handler_release(void) {
    pthread_mutex_lock(&g_sse_mu);
    g_sse_release = true;
    pthread_cond_broadcast(&g_sse_cv);
    pthread_mutex_unlock(&g_sse_mu);
}

/* The handler itself waits for the next event and closes the stream. */
static void sse_in_handler_route(cwist_http_request *req, cwist_http_response *res) {
    (void)res;
    cwist_sse_stream_t *s = sse_open(req);
    handler_wait();
    (void)sse_send(s, "late");
    cwist_sse_stream_close(s);
}

/* An ordinary request whose handler takes long. */
static void wait_route(cwist_http_request *req, cwist_http_response *res) {
    handler_wait();
    hello_route(req, res);
}

/* The handler sees on a send that the stream is gone, and then needs a moment
 * before it returns. */
static void sse_until_dead_route(cwist_http_request *req, cwist_http_response *res) {
    (void)res;
    cwist_sse_stream_t *s = cwist_sse_stream_open(req);
    assert(s != NULL);
    while (sse_send(s, "tick")) usleep(10 * 1000);
    usleep(HANDLER_END_MS * 1000);
    cwist_sse_stream_close(s);
}

static cwist_sse_stream_t *sse_take(void) {
    pthread_mutex_lock(&g_sse_mu);
    while (!g_sse_opened) pthread_cond_wait(&g_sse_cv, &g_sse_mu);
    cwist_sse_stream_t *s = g_sse_opened;
    g_sse_opened = NULL;
    pthread_mutex_unlock(&g_sse_mu);
    return s;
}

static cwist_app *make_app(bool http2) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    if (http2) cwist_app_use_https2(app, true);
    cwist_error_t err = cwist_app_use_https(app, TEST_CERT, TEST_KEY);
    assert(cwist_error_is_ok(&err));
    cwist_app_use(app, cwist_mw_compress(64));
    cwist_app_get(app, "/hello", hello_route);
    cwist_app_get(app, "/defer", defer_route);
    cwist_app_get(app, "/big", big_route);
    cwist_app_get(app, "/sse", sse_route);
    cwist_app_get(app, "/sse-in-handler", sse_in_handler_route);
    cwist_app_get(app, "/sse-until-dead", sse_until_dead_route);
    cwist_app_get(app, "/wait", wait_route);
    return app;
}

/* --- client --------------------------------------------------------------- */

static client_t client_open(cwist_app *app, bool http2) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    https_pool_submit(sv[0], app->ssl_ctx, app->https_request_handler, app);

    client_t c = {.fd = sv[1]};
    /* Bound every read: a stalled server fails the test instead of hanging. */
    struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
    assert(setsockopt(c.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);
    c.ctx = SSL_CTX_new(TLS_client_method());
    assert(c.ctx != NULL);
    SSL_CTX_set_verify(c.ctx, SSL_VERIFY_NONE, NULL);
    c.ssl = SSL_new(c.ctx);
    assert(c.ssl != NULL);
    assert(SSL_set_fd(c.ssl, c.fd) == 1);
    if (http2) {
        static const unsigned char alpn[] = "\x02h2";
        assert(SSL_set_alpn_protos(c.ssl, alpn, sizeof(alpn) - 1) == 0);
    }
    assert(SSL_connect(c.ssl) == 1);
    return c;
}

static void client_close(client_t *c) {
    SSL_free(c->ssl);
    SSL_CTX_free(c->ctx);
    close(c->fd);
}

static int ssl_read_exact(SSL *ssl, void *buf, size_t len) {
    unsigned char *p = buf;
    size_t off = 0;
    while (off < len) {
        int n = SSL_read(ssl, p + off, (int)(len - off));
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static void ssl_write_all(SSL *ssl, const void *buf, size_t len) {
    const unsigned char *p = buf;
    size_t off = 0;
    while (off < len) {
        int n = SSL_write(ssl, p + off, (int)(len - off));
        assert(n > 0);
        off += (size_t)n;
    }
}

/* HTTP/1.1 GET; returns 0 and the body in @p body on a 200 response. */
static int h1_get(client_t *c, const char *path, char *body, size_t body_cap) {
    char req[256];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n", path);
    ssl_write_all(c->ssl, req, (size_t)n);

    char buf[8192];
    size_t total = 0;
    while (total < sizeof(buf) - 1) {
        int r = SSL_read(c->ssl, buf + total, (int)(sizeof(buf) - 1 - total));
        if (r <= 0) return -1;
        total += (size_t)r;
        buf[total] = '\0';
        char *end = strstr(buf, "\r\n\r\n");
        if (!end) continue;
        char *cl = strcasestr(buf, "\r\ncontent-length:");
        if (!cl) return -1;
        size_t want = (size_t)atol(cl + 17);
        size_t have = total - (size_t)(end + 4 - buf);
        if (have < want) continue;
        if (strncmp(buf, "HTTP/1.1 200", 12) != 0) return -1;
        snprintf(body, body_cap, "%.*s", (int)want, end + 4);
        return 0;
    }
    return -1;
}

/* True once the peer has closed the connection (EOF or reset). */
static bool wait_closed(client_t *c, int timeout_ms) {
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    while (now_ms() < deadline) {
        char b;
        errno = 0;
        int r = SSL_read(c->ssl, &b, 1);
        if (r > 0) continue;
        int e = SSL_get_error(c->ssl, r);
        /* SO_RCVTIMEO expiring is not a close. */
        if (e == SSL_ERROR_WANT_READ || errno == EAGAIN || errno == EWOULDBLOCK) continue;
        return true;
    }
    return false;
}

/* --- HTTP/2 client -------------------------------------------------------- */

typedef struct {
    unsigned char block[4096]; /* HEADERS block (no CONTINUATION expected) */
    size_t block_len;
    unsigned char data[8192];
    size_t data_len;
    bool ended;
    bool goaway;
} h2_resp_t;

static void h2_start(client_t *c) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings[] = {0, 0, 0, 0x04, 0, 0, 0, 0, 0};
    ssl_write_all(c->ssl, preface, sizeof(preface) - 1);
    ssl_write_all(c->ssl, settings, sizeof(settings));
}

/* GET @p path on @p stream_id; @p gzip adds accept-encoding: gzip. */
static void h2_get(client_t *c, uint32_t stream_id, const char *path, bool gzip) {
    unsigned char block[128];
    size_t n = 0, plen = strlen(path);
    block[n++] = 0x82; /* :method GET */
    block[n++] = 0x87; /* :scheme https */
    block[n++] = 0x04; /* :path, literal without indexing */
    block[n++] = (unsigned char)plen;
    memcpy(block + n, path, plen);
    n += plen;
    block[n++] = 0x01; /* :authority, literal without indexing */
    block[n++] = 0x01;
    block[n++] = 'h';
    if (gzip) {
        block[n++] = 0x0f; /* accept-encoding (static index 16) */
        block[n++] = 0x01;
        block[n++] = 0x04;
        memcpy(block + n, "gzip", 4);
        n += 4;
    }
    unsigned char hdr[9] = {0,
                            0,
                            (unsigned char)n,
                            0x01,
                            0x05, /* END_STREAM | END_HEADERS */
                            (unsigned char)(stream_id >> 24),
                            (unsigned char)(stream_id >> 16),
                            (unsigned char)(stream_id >> 8),
                            (unsigned char)stream_id};
    ssl_write_all(c->ssl, hdr, sizeof(hdr));
    ssl_write_all(c->ssl, block, n);
}

/* Reads frames until @p stream_id ends or a GOAWAY arrives. Other streams'
 * frames are skipped. Returns 0, or -1 on timeout or EOF. */
static int h2_read_response(client_t *c, uint32_t stream_id, h2_resp_t *r) {
    memset(r, 0, sizeof(*r));
    while (!r->ended) {
        unsigned char hdr[9];
        if (ssl_read_exact(c->ssl, hdr, sizeof(hdr)) != 0) return -1;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint8_t type = hdr[3], flags = hdr[4];
        uint32_t sid = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                       ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[16384];
        assert(len <= sizeof(payload));
        if (len > 0 && ssl_read_exact(c->ssl, payload, len) != 0) return -1;
        if (type == 0x7) {
            r->goaway = true;
            return 0;
        }
        if (sid != stream_id) continue;
        if (type == 0x1) {
            assert(flags & 0x4); /* END_HEADERS: the block fits one frame */
            assert(r->block_len + len <= sizeof(r->block));
            memcpy(r->block + r->block_len, payload, len);
            r->block_len += len;
        } else if (type == 0x0) {
            assert(r->data_len + len <= sizeof(r->data));
            memcpy(r->data + r->data_len, payload, len);
            r->data_len += len;
        }
        if ((type == 0x0 || type == 0x1) && (flags & 0x1)) r->ended = true;
    }
    return 0;
}

/* HPACK integer with an N-bit prefix (RFC 7541 section 5.1). */
static size_t hpack_int(const unsigned char *p, size_t len, int prefix, uint32_t *out) {
    uint32_t max = (1u << prefix) - 1;
    uint32_t v = p[0] & max;
    size_t i = 1;
    if (v == max) {
        int shift = 0;
        do {
            assert(i < len);
            v += (uint32_t)(p[i] & 0x7f) << shift;
            shift += 7;
        } while (p[i++] & 0x80);
    }
    *out = v;
    return i;
}

/* Non-Huffman string literal; cwist does not Huffman-encode. */
static size_t hpack_str(const unsigned char *p, size_t len, char *out, size_t cap) {
    assert((p[0] & 0x80) == 0);
    uint32_t n;
    size_t i = hpack_int(p, len, 7, &n);
    assert(i + n <= len && n < cap);
    memcpy(out, p + i, n);
    out[n] = '\0';
    return i + n;
}

typedef struct {
    int status;
    int content_length_count;
    long content_length;
    bool gzip;
} h2_headers_t;

/* Decodes the fields cwist emits: indexed :status, and literals without or
 * never indexed, with a static-table or literal name. */
static h2_headers_t h2_decode(const unsigned char *b, size_t len) {
    h2_headers_t h = {.content_length = -1};
    size_t i = 0;
    while (i < len) {
        unsigned char op = b[i];
        if (op & 0x80) {
            uint32_t idx;
            i += hpack_int(b + i, len - i, 7, &idx);
            if (idx >= 8 && idx <= 14) {
                static const int codes[] = {200, 204, 206, 304, 400, 404, 500};
                h.status = codes[idx - 8];
            }
            continue;
        }
        assert((op & 0xe0) != 0x20); /* no table size updates expected */
        int prefix = (op & 0x40) ? 6 : 4;
        uint32_t idx;
        i += hpack_int(b + i, len - i, prefix, &idx);
        char name[64], value[256];
        if (idx == 0) {
            i += hpack_str(b + i, len - i, name, sizeof(name));
        } else if (idx == 8) {
            snprintf(name, sizeof(name), ":status");
        } else if (idx == 26) {
            snprintf(name, sizeof(name), "content-encoding");
        } else if (idx == 28) {
            snprintf(name, sizeof(name), "content-length");
        } else {
            snprintf(name, sizeof(name), "#%u", idx);
        }
        i += hpack_str(b + i, len - i, value, sizeof(value));
        if (strcmp(name, ":status") == 0) h.status = atoi(value);
        if (strcasecmp(name, "content-length") == 0) {
            h.content_length_count++;
            h.content_length = atol(value);
        }
        if (strcasecmp(name, "content-encoding") == 0 && strcmp(value, "gzip") == 0) h.gzip = true;
    }
    return h;
}

typedef struct {
    bool ended;
    bool goaway;
} h2_seen_t;

/* Reads frames until the DATA of @p stream_id contains @p text or the stream
 * ends. With @p text NULL it also stops at a GOAWAY. Returns -1 on timeout or
 * EOF. */
static int h2_read_event(client_t *c, uint32_t stream_id, const char *text, h2_seen_t *seen) {
    char data[4096];
    size_t have = 0;
    data[0] = '\0';
    memset(seen, 0, sizeof(*seen));
    for (;;) {
        unsigned char hdr[9], payload[16384];
        if (ssl_read_exact(c->ssl, hdr, sizeof(hdr)) != 0) return -1;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t sid = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                       ((uint32_t)hdr[7] << 8) | hdr[8];
        assert(len <= sizeof(payload));
        if (len > 0 && ssl_read_exact(c->ssl, payload, len) != 0) return -1;
        if (hdr[3] == 0x7) {
            seen->goaway = true;
            if (!text) return 0;
        }
        if (sid != stream_id || hdr[3] != 0x0) continue;
        assert(have + len < sizeof(data));
        memcpy(data + have, payload, len);
        have += len;
        data[have] = '\0';
        if (hdr[4] & 0x1) seen->ended = true;
        if (seen->ended || (text && strstr(data, text))) return 0;
    }
}

/* Opens an SSE stream and waits for the event its route sends. */
static cwist_sse_stream_t *h2_open_sse(client_t *c, uint32_t stream_id) {
    h2_seen_t seen;
    h2_get(c, stream_id, "/sse", false);
    cwist_sse_stream_t *s = sse_take();
    assert(h2_read_event(c, stream_id, "data: hi", &seen) == 0 && !seen.ended && !seen.goaway);
    return s;
}

/* The app sees on its next sends that the stream is gone. */
static void sse_expect_dead(cwist_sse_stream_t *s) {
    uint64_t deadline = now_ms() + 3000;
    while (sse_send(s, "anyone?")) {
        assert(now_ms() < deadline);
        usleep(10 * 1000);
    }
    cwist_sse_stream_close(s);
}

/* A new connection gets an answer although the others are still open: a thread
 * that serves one of those is not free before the idle timeout. */
static void expect_new_connection_served(cwist_app *app) {
    h2_resp_t r;
    uint64_t t0 = now_ms();
    client_t c = client_open(app, true);
    h2_start(&c);
    h2_get(&c, 1, "/hello", false);
    assert(h2_read_response(&c, 1, &r) == 0 && !r.goaway && r.data_len == 5);
    assert(now_ms() - t0 < IDLE_MS);
    client_close(&c);
}

/* --- cases ---------------------------------------------------------------- */

/* An idle HTTP/1.1 keep-alive connection must release the only pool thread:
 * a second connection is served at once, and the first resumes later. */
static void test_http1_idle_connection_is_parked(void) {
    printf("Testing HTTP/1.1 idle TLS connection parking...\n");
    cwist_app *app = make_app(false);
    char body[64];

    client_t a = client_open(app, false);
    assert(h1_get(&a, "/hello", body, sizeof(body)) == 0 && strcmp(body, "hello") == 0);

    uint64_t t0 = now_ms();
    client_t b = client_open(app, false);
    assert(h1_get(&b, "/hello", body, sizeof(body)) == 0 && strcmp(body, "hello") == 0);
    assert(now_ms() - t0 < IDLE_MS / 2);

    assert(h1_get(&a, "/hello", body, sizeof(body)) == 0 && strcmp(body, "hello") == 0);

    client_close(&a);
    client_close(&b);
    cwist_app_destroy(app);
    printf("Passed HTTP/1.1 idle TLS connection parking.\n");
}

/* A parked HTTP/1.1 connection is closed after the idle budget. */
static void test_http1_parked_connection_expires(void) {
    printf("Testing HTTP/1.1 parked connection expiry...\n");
    cwist_app *app = make_app(false);
    char body[64];

    client_t a = client_open(app, false);
    assert(h1_get(&a, "/hello", body, sizeof(body)) == 0);
    uint64_t t0 = now_ms();
    assert(wait_closed(&a, IDLE_MS + 3000));
    assert(now_ms() - t0 >= IDLE_MS - 200);

    client_close(&a);
    cwist_app_destroy(app);
    printf("Passed HTTP/1.1 parked connection expiry.\n");
}

/* The same for HTTP/2: the session survives parking (HPACK state included,
 * since the second request on stream 3 reuses it), and a second connection
 * is served while the first is idle. */
static void test_http2_idle_session_is_parked(void) {
    printf("Testing HTTP/2 idle TLS session parking...\n");
    cwist_app *app = make_app(true);
    h2_resp_t r;

    client_t a = client_open(app, true);
    h2_start(&a);
    h2_get(&a, 1, "/hello", false);
    assert(h2_read_response(&a, 1, &r) == 0 && !r.goaway);
    assert(r.data_len == 5 && memcmp(r.data, "hello", 5) == 0);

    uint64_t t0 = now_ms();
    client_t b = client_open(app, true);
    h2_start(&b);
    h2_get(&b, 1, "/hello", false);
    assert(h2_read_response(&b, 1, &r) == 0 && !r.goaway && r.data_len == 5);
    assert(now_ms() - t0 < IDLE_MS / 2);

    h2_get(&a, 3, "/hello", false);
    assert(h2_read_response(&a, 3, &r) == 0 && !r.goaway);
    assert(r.data_len == 5 && memcmp(r.data, "hello", 5) == 0);

    client_close(&a);
    client_close(&b);
    cwist_app_destroy(app);
    printf("Passed HTTP/2 idle TLS session parking.\n");
}

/* A parked HTTP/2 session that reaches its idle timeout sends GOAWAY and
 * then closes, as the in-thread idle expiry does. */
static void test_http2_parked_session_expires_with_goaway(void) {
    printf("Testing HTTP/2 parked session expiry...\n");
    cwist_app *app = make_app(true);
    h2_resp_t r;

    client_t a = client_open(app, true);
    h2_start(&a);
    h2_get(&a, 1, "/hello", false);
    assert(h2_read_response(&a, 1, &r) == 0 && !r.goaway);

    /* Parked before the grace window of the first session starts, and for
     * longer: it must not hold up the end of that window. */
    uint64_t t0 = now_ms();
    usleep((IDLE_MS - 200) * 1000);
    client_t b = client_open(app, true);
    h2_start(&b);
    h2_get(&b, 1, "/hello", false);
    assert(h2_read_response(&b, 1, &r) == 0 && !r.goaway);

    assert(h2_read_response(&a, 99, &r) == 0 && r.goaway);
    assert(now_ms() - t0 >= IDLE_MS - 200);
    t0 = now_ms();
    assert(wait_closed(&a, 3000));
    assert(now_ms() - t0 < IDLE_MS / 2);

    client_close(&a);
    client_close(&b);
    cwist_app_destroy(app);
    printf("Passed HTTP/2 parked session expiry.\n");
}

/* Connections whose only streams wait for SSE events must release the only
 * pool thread. The next events still arrive, and so does the end of the
 * stream; after it the connection serves requests as before. */
static void test_http2_idle_sse_streams_are_parked(void) {
    printf("Testing HTTP/2 idle SSE stream parking...\n");
    enum { CONNS = 3 };
    cwist_app *app = make_app(true);
    client_t c[CONNS];
    cwist_sse_stream_t *s[CONNS];
    h2_seen_t seen;
    h2_resp_t r;

    for (int i = 0; i < CONNS; i++) {
        c[i] = client_open(app, true);
        h2_start(&c[i]);
        s[i] = h2_open_sse(&c[i], 1);
    }
    expect_new_connection_served(app);

    for (int round = 0; round < 3; round++) {
        char text[32], want[40];
        for (int i = 0; i < CONNS; i++) {
            snprintf(text, sizeof(text), "event %d on %d", round, i);
            snprintf(want, sizeof(want), "data: %s", text);
            assert(sse_send(s[i], text));
            assert(h2_read_event(&c[i], 1, want, &seen) == 0 && !seen.ended && !seen.goaway);
        }
        usleep(20 * 1000);
    }
    expect_new_connection_served(app);

    for (int i = 0; i < CONNS; i++) {
        cwist_sse_stream_close(s[i]);
        assert(h2_read_event(&c[i], 1, NULL, &seen) == 0 && seen.ended);
        h2_get(&c[i], 3, "/hello", false);
        assert(h2_read_response(&c[i], 3, &r) == 0 && !r.goaway && r.data_len == 5);
        client_close(&c[i]);
    }
    cwist_app_destroy(app);
    printf("Passed HTTP/2 idle SSE stream parking.\n");
}

/* The next answer to a PING waits this long, as on a slow network. */
static int g_ping_answer_delay_ms;

/* Reads one frame, header included, and answers a PING as every client does.
 * Returns the payload length, or -1 when nothing arrives for a moment. */
static int h2_next_frame(client_t *c, unsigned char f[9 + 16384]) {
    struct pollfd pfd = {.fd = c->fd, .events = POLLIN};
    if (SSL_pending(c->ssl) == 0 && poll(&pfd, 1, 20) <= 0) return -1;
    assert(ssl_read_exact(c->ssl, f, 9) == 0);
    int len = (f[0] << 16) | (f[1] << 8) | f[2];
    assert(len <= 16384);
    if (len > 0) assert(ssl_read_exact(c->ssl, f + 9, (size_t)len) == 0);
    if (f[3] == 0x6 && !(f[4] & 0x1)) {
        unsigned char ack[9 + 8];
        assert(len == 8);
        memcpy(ack, f, sizeof(ack));
        ack[4] = 0x1;
        if (g_ping_answer_delay_ms > 0) usleep((useconds_t)g_ping_answer_delay_ms * 1000);
        g_ping_answer_delay_ms = 0;
        ssl_write_all(c->ssl, ack, sizeof(ack));
    }
    return len;
}

/* The answer to a PING must not keep a session busy whose SSE streams are
 * idle: the next PING would resume it once per round trip. */
static void test_http2_idle_sse_streams_send_no_pings(void) {
    printf("Testing HTTP/2 idle SSE streams without PINGs...\n");
    cwist_app *app = make_app(true);
    unsigned char f[9 + 16384];
    client_t a = client_open(app, true);
    h2_start(&a);
    h2_get(&a, 1, "/sse", false);
    cwist_sse_stream_t *s = sse_take();

    uint64_t deadline = now_ms() + 3000;
    do {
        assert(now_ms() < deadline);
    } while (h2_next_frame(&a, f) < 0 || f[3] != 0x0); /* the first event */
    int pings = 0;
    uint64_t end = now_ms() + 300;
    while (now_ms() < end) {
        if (h2_next_frame(&a, f) >= 0 && f[3] == 0x6) pings++;
    }
    assert(pings <= 2);

    cwist_sse_stream_close(s);
    client_close(&a);
    cwist_app_destroy(app);
    printf("Passed HTTP/2 idle SSE streams without PINGs.\n");
}

/* A burst of events larger than the send pacing lets through at once, because
 * the first PING answer was slow: the session must come back for the rest
 * although the app sends nothing more, and it must measure the round trip
 * again.
 *
 * The pacing budget also grows while the server makes frames, so a slow build
 * may send a burst without a wait, and then it owes no PING. The client finds
 * out with a PING of its own, sent once the whole burst is queued: the server
 * reads it only when it cannot send, so an answer before the end of the burst
 * shows that it had to wait. */
static void test_http2_sse_burst_is_paced_to_the_end(void) {
    printf("Testing HTTP/2 SSE burst...\n");
    enum { BURSTS = 3, EVENTS = 4, TEXT_LEN = 900000 };
    const size_t burst_len = EVENTS * (6 + TEXT_LEN + 2); /* "data: ", text, "\n\n" */
    static const unsigned char stream_window[13] = {0, 0, 4, 8, 0, 0, 0, 0, 1, 0, 0x3f, 0, 0};
    static const unsigned char conn_window[13] = {0, 0, 4, 8, 0, 0, 0, 0, 0, 0, 0x3f, 0, 0};
    static const unsigned char client_ping[17] = {0, 0, 8, 6};
    cwist_app *app = make_app(true);
    unsigned char f[9 + 16384];
    client_t a = client_open(app, true);
    h2_start(&a);
    g_ping_answer_delay_ms = 500;
    h2_get(&a, 1, "/sse", false);
    cwist_sse_stream_t *s = sse_take();
    /* The first event must not count as a part of the burst, and the server
     * needs a moment to use the answer. */
    bool event = false;
    uint64_t end = now_ms() + 3000;
    while (now_ms() < end) {
        if (h2_next_frame(&a, f) < 0 || f[3] != 0x0) continue;
        event = true;
        end = now_ms() + 200;
    }
    assert(event && g_ping_answer_delay_ms == 0);

    char *text = malloc(TEXT_LEN + 1);
    assert(text != NULL);
    memset(text, 'x', TEXT_LEN);
    text[TEXT_LEN] = '\0';
    int pings = 0;
    for (int i = 0; i < BURSTS && pings == 0; i++) {
        size_t got = 0;
        bool asked = false, answered = false, waited = false;
        ssl_write_all(a.ssl, stream_window, sizeof(stream_window));
        ssl_write_all(a.ssl, conn_window, sizeof(conn_window));
        for (int e = 0; e < EVENTS; e++) assert(sse_send(s, text));
        uint64_t deadline = now_ms() + IDLE_MS - 300; /* the idle expiry resumes it too */
        while (got < burst_len || !answered) {
            assert(now_ms() < deadline);
            int len = h2_next_frame(&a, f);
            if (len > 0 && f[3] == 0x0) {
                got += (size_t)len;
                if (!asked) ssl_write_all(a.ssl, client_ping, sizeof(client_ping));
                asked = true;
            } else if (len > 0 && f[3] == 0x6 && (f[4] & 0x1)) {
                answered = true;
                waited = got < burst_len;
            } else if (len > 0 && f[3] == 0x6) {
                pings++;
            }
        }
        assert(got == burst_len);
        assert(pings > 0 || !waited);
    }
    free(text);

    cwist_sse_stream_close(s);
    client_close(&a);
    cwist_app_destroy(app);
    printf("Passed HTTP/2 SSE burst.\n");
}

/* The only thread is also free while the route handler that feeds the stream is
 * still running. */
static void test_http2_sse_handler_running_is_parked(void) {
    printf("Testing HTTP/2 SSE parking with a running handler...\n");
    cwist_app *app = make_app(true);
    h2_seen_t seen;

    client_t a = client_open(app, true);
    h2_start(&a);
    h2_get(&a, 1, "/sse-in-handler", false);
    (void)sse_take();
    assert(h2_read_event(&a, 1, "data: hi", &seen) == 0 && !seen.ended);
    expect_new_connection_served(app);

    handler_release();
    assert(h2_read_event(&a, 1, "data: late", &seen) == 0);
    if (!seen.ended) assert(h2_read_event(&a, 1, NULL, &seen) == 0 && seen.ended);

    client_close(&a);
    cwist_app_destroy(app);
    printf("Passed HTTP/2 SSE parking with a running handler.\n");
}

/* A request with a slow handler next to a quiet SSE stream: the session cannot
 * park, but it gives its thread to a new connection. */
static void test_http2_sse_beside_slow_request(void) {
    printf("Testing an HTTP/2 SSE stream beside a slow request...\n");
    cwist_app *app = make_app(true);
    h2_seen_t seen;
    h2_resp_t r;

    client_t a = client_open(app, true);
    h2_start(&a);
    cwist_sse_stream_t *s = h2_open_sse(&a, 1);
    usleep(50 * 1000); /* parked by now */
    h2_get(&a, 3, "/wait", false);
    usleep(50 * 1000);
    expect_new_connection_served(app);

    handler_release();
    assert(h2_read_response(&a, 3, &r) == 0 && !r.goaway && r.data_len == 5);
    assert(sse_send(s, "after"));
    assert(h2_read_event(&a, 1, "data: after", &seen) == 0 && !seen.ended);
    cwist_sse_stream_close(s);
    assert(h2_read_event(&a, 1, NULL, &seen) == 0 && seen.ended);

    client_close(&a);
    cwist_app_destroy(app);
    printf("Passed an HTTP/2 SSE stream beside a slow request.\n");
}

/* Quiet SSE sessions that cannot park keep a thread, but not from a new
 * connection. Neither the client nor the app sends anything that would wake
 * them. */
static void expect_unparked_sse_gives_way(void) {
    enum { CONNS = 3 };
    cwist_app *app = make_app(true);
    client_t c[CONNS];
    cwist_sse_stream_t *s[CONNS];
    h2_seen_t seen;

    for (int i = 0; i < CONNS; i++) {
        c[i] = client_open(app, true);
        h2_start(&c[i]);
        s[i] = h2_open_sse(&c[i], 1);
        expect_new_connection_served(app);
    }
    for (int i = 0; i < CONNS; i++) {
        assert(sse_send(s[i], "event"));
        assert(h2_read_event(&c[i], 1, "data: event", &seen) == 0 && !seen.ended && !seen.goaway);
        cwist_sse_stream_close(s[i]);
        assert(h2_read_event(&c[i], 1, NULL, &seen) == 0 && seen.ended);
        client_close(&c[i]);
    }
    cwist_app_destroy(app);
}

static void test_http2_sse_with_parking_off(void) {
    printf("Testing HTTP/2 SSE streams with CWIST_HTTPS_PARK=0...\n");
    fflush(stdout);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        setenv("CWIST_HTTPS_PARK", "0", 1);
        assert(https_pool_init() == 0);
        expect_unparked_sse_gives_way();
        assert(atomic_load(&g_park_adds) == 0);
        _exit(0);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    printf("Passed HTTP/2 SSE streams with CWIST_HTTPS_PARK=0.\n");
}

static void test_http2_sse_with_failing_park(void) {
    printf("Testing HTTP/2 SSE streams that fail to park...\n");
    atomic_store(&g_park_fails, true);
    expect_unparked_sse_gives_way();
    assert(atomic_load(&g_park_failures) > 0);
    atomic_store(&g_park_fails, false);
    printf("Passed HTTP/2 SSE streams that fail to park.\n");
}

/* Several SSE streams share one parked connection: each gets its own events,
 * an ordinary request on the same connection is answered in between, and a
 * stream the client resets does not disturb the others. */
static void test_http2_sse_streams_share_a_parked_connection(void) {
    printf("Testing several HTTP/2 SSE streams on one connection...\n");
    cwist_app *app = make_app(true);
    cwist_sse_stream_t *s[3];
    h2_seen_t seen;
    h2_resp_t r;

    client_t a = client_open(app, true);
    h2_start(&a);
    for (uint32_t i = 0; i < 3; i++) s[i] = h2_open_sse(&a, 1 + 2 * i);
    expect_new_connection_served(app);

    for (uint32_t i = 3; i-- > 0;) {
        assert(sse_send(s[i], "to one stream"));
        assert(h2_read_event(&a, 1 + 2 * i, "data: to one stream", &seen) == 0 && !seen.ended);
    }
    h2_get(&a, 7, "/hello", false);
    assert(h2_read_response(&a, 7, &r) == 0 && !r.goaway && r.data_len == 5);
    expect_new_connection_served(app);

    static const unsigned char rst[13] = {0, 0, 4, 3, 0, 0, 0, 0, 3, 0, 0, 0, 8};
    ssl_write_all(a.ssl, rst, sizeof(rst));
    sse_expect_dead(s[1]);
    assert(sse_send(s[0], "after reset"));
    assert(h2_read_event(&a, 1, "data: after reset", &seen) == 0 && !seen.ended);
    cwist_sse_stream_close(s[0]);
    assert(h2_read_event(&a, 1, NULL, &seen) == 0 && seen.ended);
    expect_new_connection_served(app);
    cwist_sse_stream_close(s[2]);
    assert(h2_read_event(&a, 5, NULL, &seen) == 0 && seen.ended);

    client_close(&a);
    cwist_app_destroy(app);
    printf("Passed several HTTP/2 SSE streams on one connection.\n");
}

/* A client that gives the stream no flow-control window must not hold the
 * thread either. The event waits and goes out when the window opens. */
static void test_http2_sse_blocked_by_window_is_parked(void) {
    printf("Testing HTTP/2 SSE parking without stream window...\n");
    cwist_app *app = make_app(true);
    h2_seen_t seen;

    client_t a = client_open(app, true);
    static const unsigned char no_window[15] = {0, 0, 6, 4, 0, 0, 0, 0, 0, 0, 4, 0, 0, 0, 0};
    h2_start(&a);
    ssl_write_all(a.ssl, no_window, sizeof(no_window));
    h2_get(&a, 1, "/sse", false);
    cwist_sse_stream_t *s = sse_take();
    usleep(50 * 1000);
    expect_new_connection_served(app);

    static const unsigned char credit[13] = {0, 0, 4, 8, 0, 0, 0, 0, 1, 0, 0, 0xff, 0xff};
    ssl_write_all(a.ssl, credit, sizeof(credit));
    assert(h2_read_event(&a, 1, "data: hi", &seen) == 0 && !seen.ended);
    cwist_sse_stream_close(s);
    assert(h2_read_event(&a, 1, NULL, &seen) == 0 && seen.ended);

    client_close(&a);
    cwist_app_destroy(app);
    printf("Passed HTTP/2 SSE parking without stream window.\n");
}

/* A client that disappears while its connection is parked ends the stream
 * for the app. */
static void test_http2_sse_client_disconnect(void) {
    printf("Testing HTTP/2 SSE client disconnect while parked...\n");
    cwist_app *app = make_app(true);

    client_t a = client_open(app, true);
    h2_start(&a);
    cwist_sse_stream_t *s = h2_open_sse(&a, 1);
    usleep(50 * 1000);
    client_close(&a);
    sse_expect_dead(s);
    expect_new_connection_served(app);

    cwist_app_destroy(app);
    printf("Passed HTTP/2 SSE client disconnect while parked.\n");
}

/* Quiet SSE connections reach the idle timeout and get GOAWAY. The grace
 * window that follows must not hold the thread for each of them in turn, and
 * neither may a stream that keeps the connection open with new events. */
static void test_http2_sse_after_goaway_is_parked(void) {
    printf("Testing HTTP/2 SSE parking after GOAWAY...\n");
    enum { CONNS = 8 };
    cwist_app *app = make_app(true);
    client_t c[CONNS];
    cwist_sse_stream_t *s[CONNS];
    h2_seen_t seen;

    for (int i = 0; i < CONNS; i++) {
        c[i] = client_open(app, true);
        h2_start(&c[i]);
        s[i] = h2_open_sse(&c[i], 1);
    }
    uint64_t t0 = now_ms();
    for (int i = 0; i < CONNS; i++) {
        assert(h2_read_event(&c[i], 1, NULL, &seen) == 0 && seen.goaway);
        /* Inside its grace window: an event keeps the first stream open. */
        if (i == 0) assert(sse_send(s[0], "still here"));
    }
    /* The last GOAWAY would wait for the grace window of the other seven. */
    assert(now_ms() - t0 < IDLE_MS + (CONNS - 1) * GRACE_MS / 2);
    for (int i = 0; i < 6; i++) {
        assert(sse_send(s[0], "still here"));
        assert(h2_read_event(&c[0], 1, "data: still here", &seen) == 0 && !seen.ended);
        usleep(GRACE_MS / 2 * 1000);
    }
    expect_new_connection_served(app);
    cwist_sse_stream_close(s[0]);
    assert(h2_read_event(&c[0], 1, NULL, &seen) == 0 && seen.ended);
    for (int i = 0; i < CONNS; i++) {
        assert(wait_closed(&c[i], 1000));
        client_close(&c[i]);
        if (i > 0) sse_expect_dead(s[i]);
    }
    cwist_app_destroy(app);
    printf("Passed HTTP/2 SSE parking after GOAWAY.\n");
}

/* A deferred HTTP/2 response is sent without further client traffic, with
 * the real content-length (not the stale one the handler set), and the
 * session keeps serving afterwards. */
static void test_http2_deferred_response(void) {
    printf("Testing HTTP/2 deferred response over TLS...\n");
    cwist_app *app = make_app(true);
    h2_resp_t r;

    client_t a = client_open(app, true);
    h2_start(&a);
    h2_get(&a, 1, "/defer", false);
    assert(h2_read_response(&a, 1, &r) == 0 && !r.goaway);
    h2_headers_t h = h2_decode(r.block, r.block_len);
    assert(h.status == 200);
    assert(h.content_length_count == 1);
    assert(h.content_length == (long)strlen(DEFER_BODY));
    assert(r.data_len == strlen(DEFER_BODY) && memcmp(r.data, DEFER_BODY, r.data_len) == 0);

    h2_get(&a, 3, "/hello", false);
    assert(h2_read_response(&a, 3, &r) == 0 && !r.goaway && r.data_len == 5);

    client_close(&a);
    cwist_app_destroy(app);
    printf("Passed HTTP/2 deferred response over TLS.\n");
}

/* A connection whose stream was deferred in the same pool-thread run that
 * ends the session (GOAWAY right behind the request) must still be closed:
 * the h2 loop owns the conn, the async completion only owns the stream. */
static void test_http2_conn_closed_after_deferred_stream(void) {
    printf("Testing HTTP/2 conn close after a deferred stream...\n");
    cwist_app *app = make_app(true);
    h2_resp_t r;

    client_t a = client_open(app, true);
    h2_start(&a);
    h2_get(&a, 1, "/defer", false);
    static const unsigned char goaway[17] = {0, 0, 8, 7, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0};
    ssl_write_all(a.ssl, goaway, sizeof(goaway));
    (void)h2_read_response(&a, 1, &r);
    assert(wait_closed(&a, 4000));

    client_close(&a);
    cwist_app_destroy(app);
    printf("Passed HTTP/2 conn close after a deferred stream.\n");
}

/* The compress middleware shrinks a body whose handler already set
 * Content-Length: the HTTP/2 content-length must match the DATA sent. */
static void test_http2_content_length_matches_compressed_body(void) {
    printf("Testing HTTP/2 content-length after compression...\n");
    cwist_app *app = make_app(true);
    h2_resp_t r;

    client_t a = client_open(app, true);
    h2_start(&a);
    h2_get(&a, 1, "/big", true);
    assert(h2_read_response(&a, 1, &r) == 0 && !r.goaway);
    h2_headers_t h = h2_decode(r.block, r.block_len);
    assert(h.status == 200);
    assert(h.gzip);
    assert(r.data_len < BIG_LEN);
    assert(h.content_length_count == 1);
    assert(h.content_length == (long)r.data_len);

    client_close(&a);
    cwist_app_destroy(app);
    printf("Passed HTTP/2 content-length after compression.\n");
}

/* Pool shutdown closes connections that are parked at that moment. */
static void test_pool_destroy_closes_parked_connections(void) {
    printf("Testing pool shutdown with parked connections...\n");
    cwist_app *app = make_app(true);
    char body[64];
    h2_resp_t r;

    client_t a = client_open(app, false);
    assert(h1_get(&a, "/hello", body, sizeof(body)) == 0);
    client_t b = client_open(app, true);
    h2_start(&b);
    h2_get(&b, 1, "/hello", false);
    assert(h2_read_response(&b, 1, &r) == 0 && !r.goaway);

    https_pool_destroy();
    assert(wait_closed(&a, 1000));
    assert(wait_closed(&b, 1000));

    client_close(&a);
    client_close(&b);
    cwist_app_destroy(app);
    printf("Passed pool shutdown with parked connections.\n");
}

/* A graceful shutdown tells a parked HTTP/2 session's client which streams
 * were processed: GOAWAY(last stream, NO_ERROR) before the close, instead
 * of a bare close when the pool tears the park set down (#1531). */
static void test_http2_parked_session_shutdown_goaway(void) {
    printf("Testing HTTP/2 parked session shutdown GOAWAY...\n");
    cwist_app *app = make_app(true);
    h2_resp_t r;

    client_t a = client_open(app, true);
    h2_start(&a);
    h2_get(&a, 1, "/hello", false);
    assert(h2_read_response(&a, 1, &r) == 0 && !r.goaway);
    usleep(100 * 1000); /* parked by now */

    cwist_shutdown_request();
    https_pool_destroy();
    assert(h2_read_response(&a, 99, &r) == 0 && r.goaway);
    assert(wait_closed(&a, 1000));
    cwist_shutdown_reset();

    client_close(&a);
    cwist_app_destroy(app);
    printf("Passed HTTP/2 parked session shutdown GOAWAY.\n");
}

static void *shutdown_pool(void *arg) {
    (void)arg;
    cwist_shutdown_request();
    https_pool_destroy();
    return NULL;
}

/* A graceful shutdown gives a parked SSE stream the grace window after GOAWAY
 * that one on a pool thread gets: the app can still send a last event and end
 * the stream. */
static void test_http2_parked_sse_shutdown_grace(void) {
    printf("Testing HTTP/2 parked SSE stream shutdown...\n");
    cwist_app *app = make_app(true);
    h2_seen_t seen;
    pthread_t t;

    client_t a = client_open(app, true);
    h2_start(&a);
    cwist_sse_stream_t *s = h2_open_sse(&a, 1);
    usleep(100 * 1000); /* parked by now */

    assert(pthread_create(&t, NULL, shutdown_pool, NULL) == 0);
    assert(h2_read_event(&a, 1, NULL, &seen) == 0 && seen.goaway && !seen.ended);
    assert(sse_send(s, "bye"));
    cwist_sse_stream_close(s);
    assert(h2_read_event(&a, 1, "data: bye", &seen) == 0);
    if (!seen.ended) assert(h2_read_event(&a, 1, NULL, &seen) == 0 && seen.ended);
    assert(wait_closed(&a, 1000));
    pthread_join(t, NULL);
    cwist_shutdown_reset();

    client_close(&a);
    cwist_app_destroy(app);
    printf("Passed HTTP/2 parked SSE stream shutdown.\n");
}

/* Streams the app never ends do not hold up the shutdown, also when there are
 * more of them than pool threads: the thread gives one of them the time after
 * GOAWAY, not each of them in turn. */
static void test_http2_parked_sse_shutdown_open_streams(void) {
    printf("Testing shutdown with open HTTP/2 SSE streams...\n");
    enum { CONNS = 10 };
    cwist_app *app = make_app(true);
    client_t c[CONNS];
    cwist_sse_stream_t *s[CONNS];
    h2_seen_t seen;

    for (int i = 0; i < CONNS; i++) {
        c[i] = client_open(app, true);
        h2_start(&c[i]);
        s[i] = h2_open_sse(&c[i], 1);
    }
    usleep(100 * 1000);
    uint64_t t0 = now_ms();
    shutdown_pool(NULL);
    assert(now_ms() - t0 < STREAM_MS + CONNS / 2 * GRACE_MS);
    for (int i = 0; i < CONNS; i++) {
        assert(h2_read_event(&c[i], 1, NULL, &seen) == 0 && seen.goaway && !seen.ended);
        assert(wait_closed(&c[i], 1000));
        assert(!sse_send(s[i], "gone"));
        cwist_sse_stream_close(s[i]);
        client_close(&c[i]);
    }
    cwist_shutdown_reset();
    cwist_app_destroy(app);
    printf("Passed shutdown with open HTTP/2 SSE streams.\n");
}

/* The handlers that feed the streams end at the same time, not one after the
 * other, also for the sessions that no thread takes. */
static void test_http2_parked_sse_shutdown_running_handlers(void) {
    printf("Testing shutdown with running HTTP/2 SSE handlers...\n");
    enum { CONNS = 6 };
    cwist_app *app = make_app(true);
    client_t c[CONNS];
    h2_seen_t seen;
    int drain_sec = g_cwist_drain_timeout_sec;
    g_cwist_drain_timeout_sec = 0; /* the events must not extend the grace window */

    for (int i = 0; i < CONNS; i++) {
        c[i] = client_open(app, true);
        h2_start(&c[i]);
        h2_get(&c[i], 1, "/sse-until-dead", false);
        assert(h2_read_event(&c[i], 1, "data: tick", &seen) == 0 && !seen.ended && !seen.goaway);
    }
    uint64_t t0 = now_ms();
    shutdown_pool(NULL);
    /* One handler on the pool thread, then all the others together. */
    assert(now_ms() - t0 < GRACE_MS + CONNS / 2 * HANDLER_END_MS + HANDLER_END_MS);
    for (int i = 0; i < CONNS; i++) {
        assert(wait_closed(&c[i], 1000));
        client_close(&c[i]);
    }
    g_cwist_drain_timeout_sec = drain_sec;
    cwist_shutdown_reset();
    cwist_app_destroy(app);
    printf("Passed shutdown with running HTTP/2 SSE handlers.\n");
}

#ifdef TEST_HTTPS_PARK_FULL_GC
/* Pool shutdown under full GC: the parked conn is untracked from the
 * connection registry before teardown, so the pool thread's exit sweep does
 * not close it a second time (ASan catches the double free). */
static void test_pool_destroy_closes_parked_http1_full_gc(void) {
    printf("Testing pool shutdown with a parked HTTP/1.1 connection under full GC...\n");
    cwist_app *app = make_app(false);
    char body[64];

    client_t a = client_open(app, false);
    assert(h1_get(&a, "/hello", body, sizeof(body)) == 0);
    https_pool_destroy();
    assert(wait_closed(&a, 1000));

    client_close(&a);
    cwist_app_destroy(app);
    printf("Passed pool shutdown with a parked HTTP/1.1 connection under full GC.\n");
}
#endif

int main(void) {
    signal(SIGPIPE, SIG_IGN);
#ifdef TEST_HTTPS_PARK_FULL_GC
    cwist_full_gc(true);
#endif
    /* Read once and cached by cwist, so set before anything starts. */
    setenv("CWIST_WORKER_THREADS", "1", 1);
    setenv("CWIST_HTTPS_MAX_THREADS", "1", 1);
    setenv("CWIST_HTTPS_IDLE_TIMEOUT_MS", "1500", 1);
    setenv("CWIST_HTTP2_IDLE_TIMEOUT_MS", "1500", 1);
    setenv("CWIST_HTTP2_GOAWAY_GRACE_MS", "200", 1);
    /* Shorter than the idle timeout, as the default is: a stream that was quiet
     * for the idle timeout does not outlast the grace window. */
    setenv("CWIST_HTTP2_STREAM_TIMEOUT_MS", "1000", 1);
    cwist_compress_register_backend(cwist_compress_backend_gzip());
    test_http2_sse_with_parking_off(); /* forks, so before any thread starts */
    assert(https_pool_init() == 0);

    test_http1_idle_connection_is_parked();
    test_http1_parked_connection_expires();
    test_http2_idle_session_is_parked();
    test_http2_parked_session_expires_with_goaway();
    test_http2_idle_sse_streams_are_parked();
    test_http2_idle_sse_streams_send_no_pings();
    test_http2_sse_burst_is_paced_to_the_end();
    test_http2_sse_handler_running_is_parked();
    test_http2_sse_beside_slow_request();
    test_http2_sse_with_failing_park();
    test_http2_sse_streams_share_a_parked_connection();
    test_http2_sse_blocked_by_window_is_parked();
    test_http2_sse_client_disconnect();
    test_http2_sse_after_goaway_is_parked();
    test_http2_deferred_response();
    test_http2_conn_closed_after_deferred_stream();
    test_http2_content_length_matches_compressed_body();
#ifdef TEST_HTTPS_PARK_FULL_GC
    test_pool_destroy_closes_parked_http1_full_gc();
    assert(https_pool_init() == 0);
#endif
    test_pool_destroy_closes_parked_connections();
    assert(https_pool_init() == 0);
    test_http2_parked_session_shutdown_goaway();
    assert(https_pool_init() == 0);
    test_http2_parked_sse_shutdown_grace();
    assert(https_pool_init() == 0);
    test_http2_parked_sse_shutdown_open_streams();
    assert(https_pool_init() == 0);
    test_http2_parked_sse_shutdown_running_handlers();
    printf("All HTTPS parking tests passed!\n");
    return 0;
}
