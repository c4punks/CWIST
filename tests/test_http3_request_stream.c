/**
 * @file test_http3_request_stream.c
 * @brief HTTP/3 request stream handling in src/net/http/http3.c, driven
 *        directly through its lsquic callbacks with the lsquic stream calls
 *        replaced by a scripted stream.
 *
 * Covers:
 *  - a trailer section (RFC 9114 section 4.1) is taken and the request is
 *    served; a trailer section with a pseudo-header is H3_MESSAGE_ERROR
 *    (#1605). lsquic fails every read, without setting errno, until the
 *    application takes a queued header set.
 *  - a stream that ends before its header section is reset with
 *    H3_REQUEST_INCOMPLETE (RFC 9114 section 4.1) (#1605).
 *  - CONNECT and extended CONNECT without end of stream are answered (501)
 *    on their header section (#1606).
 *  - an HTTP Datagram for an open POST stream aborts it with
 *    H3_DATAGRAM_ERROR (RFC 9297 section 2); one for a request already
 *    received is dropped (RFC 9297 section 2.1).
 *  - packets joined into one UDP GSO send keep their boundaries (#1660).
 */
#if !defined(__APPLE__) && !defined(__FreeBSD__) && !defined(__NetBSD__) && \
    !defined(__OpenBSD__) && !defined(__DragonFly__)
#define _POSIX_C_SOURCE 200809L
#endif

#include <lsquic.h>
#include <lsxpack_header.h>

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

/* --- Scripted stream ----------------------------------------------------
 * One fake stream at a time. Header sets are handed out in order by
 * lsquic_stream_get_hset(); like lsquic, a read fails (errno untouched)
 * while a header set is queued after the first one was taken. */
#define MOCK_MAX_HSETS 4

static struct {
    void *hsets[MOCK_MAX_HSETS];
    int nhsets, next_hset;
    const char *body;
    size_t body_len, body_off;
    int fin;        /* the body ends the stream */
    int read_errno; /* when set, reads fail with it once the body is out */
    uint64_t reset_code;
    int reset, closed, wantwrite, wantread;
} g_mock;

static int g_mock_stream_obj, g_mock_conn_obj;
static void *g_mock_conn_ctx;

static void mock_reset_stream(void) {
    memset(&g_mock, 0, sizeof(g_mock));
    g_mock.wantread = 1;
}

static void *mock_get_hset(lsquic_stream_t *s) {
    (void)s;
    if (g_mock.next_hset >= g_mock.nhsets) return NULL;
    return g_mock.hsets[g_mock.next_hset++];
}

static ssize_t mock_read(lsquic_stream_t *s, void *buf, size_t len) {
    (void)s;
    if (g_mock.next_hset == 0 && g_mock.nhsets > 0) {
        errno = EWOULDBLOCK; /* headers not taken yet */
        return -1;
    }
    if (g_mock.next_hset < g_mock.nhsets) return -1; /* "header set not claimed" */
    if (g_mock.body_off < g_mock.body_len) {
        size_t n = g_mock.body_len - g_mock.body_off;
        if (n > len) n = len;
        memcpy(buf, g_mock.body + g_mock.body_off, n);
        g_mock.body_off += n;
        return (ssize_t)n;
    }
    if (g_mock.read_errno) {
        errno = g_mock.read_errno;
        return -1;
    }
    if (g_mock.fin) return 0;
    errno = EWOULDBLOCK;
    return -1;
}

static int mock_stream_reset(lsquic_stream_t *s, uint64_t code) {
    (void)s;
    g_mock.reset = 1;
    g_mock.reset_code = code;
    return 0;
}

static int mock_close(lsquic_stream_t *s) {
    (void)s;
    g_mock.closed = 1;
    return 0;
}

static int mock_wantread(lsquic_stream_t *s, int on) {
    (void)s;
    g_mock.wantread = on;
    return 0;
}

static int mock_wantwrite(lsquic_stream_t *s, int on) {
    (void)s;
    g_mock.wantwrite = on;
    return 0;
}

static int mock_shutdown(lsquic_stream_t *s, int how) {
    (void)s;
    (void)how;
    return 0;
}

static lsquic_conn_t *mock_stream_conn(const lsquic_stream_t *s) {
    (void)s;
    return (lsquic_conn_t *)&g_mock_conn_obj;
}

static lsquic_conn_ctx_t *mock_conn_get_ctx(const lsquic_conn_t *c) {
    (void)c;
    return (lsquic_conn_ctx_t *)g_mock_conn_ctx;
}

static enum LSQUIC_CONN_STATUS mock_conn_status(lsquic_conn_t *c, char *buf, size_t sz) {
    (void)c;
    (void)buf;
    (void)sz;
    return LSCONN_ST_CONNECTED;
}

static void mock_set_ctx(lsquic_stream_t *s, lsquic_stream_ctx_t *ctx) {
    (void)s;
    (void)ctx;
}

static int g_sent_ct_count;
static char g_sent_ct[128];
static int g_sent_cl_count;
static char g_sent_cl[64];
static int g_push_calls;
static int g_mock_send_headers_rc;
static int g_mock_engine_obj;
static lsquic_engine_t *g_mock_engine = (lsquic_engine_t *)&g_mock_engine_obj;
static int g_mock_sendmsg_errno;
static int g_mock_sendmmsg_errno;
static int g_mock_sendmsg_calls;
static int g_mock_sendmmsg_calls;

static lsquic_engine_t *mock_conn_get_engine(const lsquic_conn_t *c) {
    (void)c;
    return g_mock_engine;
}

static int mock_stream_flush(lsquic_stream_t *s) {
    (void)s;
    return 0;
}

#ifdef CWIST_HAVE_LSQUIC_WT
static size_t mock_get_max_http_dg_size(const lsquic_stream_t *s) {
    (void)s;
    return 1200;
}

static int mock_set_http_dg_if(lsquic_stream_t *s, const struct lsquic_http_dg_if *iface) {
    (void)s;
    (void)iface;
    return 0;
}
#endif

static ssize_t mock_sendmsg(int fd, const struct msghdr *msg, int flags) {
    g_mock_sendmsg_calls++;
    if (g_mock_sendmsg_errno) {
        errno = g_mock_sendmsg_errno;
        return -1;
    }
    return sendmsg(fd, msg, flags);
}

#if defined(__linux__) && defined(_GNU_SOURCE)
static int mock_sendmmsg(int fd, struct mmsghdr *msgvec, unsigned int vlen, int flags) {
    g_mock_sendmmsg_calls++;
    if (g_mock_sendmmsg_errno) {
        errno = g_mock_sendmmsg_errno;
        return -1;
    }
    return sendmmsg(fd, msgvec, vlen, flags);
}
#endif

static int mock_send_headers(lsquic_stream_t *s, const lsquic_http_headers_t *hdrs, int eos) {
    (void)s;
    (void)eos;
    if (g_mock_send_headers_rc != 0) return g_mock_send_headers_rc;
    g_sent_ct_count = 0;
    g_sent_ct[0] = '\0';
    g_sent_cl_count = 0;
    g_sent_cl[0] = '\0';
    for (int i = 0; i < hdrs->count; i++) {
        const char *name = lsxpack_header_get_name(&hdrs->headers[i]);
        const char *val = lsxpack_header_get_value(&hdrs->headers[i]);
        if (hdrs->headers[i].name_len == 12 && memcmp(name, "content-type", 12) == 0) {
            size_t n = hdrs->headers[i].val_len;
            if (n >= sizeof(g_sent_ct)) n = sizeof(g_sent_ct) - 1;
            memcpy(g_sent_ct, val, n);
            g_sent_ct[n] = '\0';
            g_sent_ct_count++;
        } else if (hdrs->headers[i].name_len == 14 && memcmp(name, "content-length", 14) == 0) {
            size_t n = hdrs->headers[i].val_len;
            if (n >= sizeof(g_sent_cl)) n = sizeof(g_sent_cl) - 1;
            memcpy(g_sent_cl, val, n);
            g_sent_cl[n] = '\0';
            g_sent_cl_count++;
        }
    }
    return 0;
}

static int mock_is_push_enabled(lsquic_conn_t *c) {
    (void)c;
    return 1;
}

static int mock_push_stream(lsquic_conn_t *c, void *hset, lsquic_stream_t *s,
                            const lsquic_http_headers_t *hdrs) {
    (void)c;
    (void)hset;
    (void)s;
    (void)hdrs;
    g_push_calls++;
    return 0;
}

#define lsquic_stream_get_hset mock_get_hset
#define lsquic_stream_read mock_read
#define lsquic_stream_reset mock_stream_reset
#define lsquic_stream_close mock_close
#define lsquic_stream_wantread mock_wantread
#define lsquic_stream_wantwrite mock_wantwrite
#define lsquic_stream_shutdown mock_shutdown
#define lsquic_stream_conn mock_stream_conn
#define lsquic_conn_get_ctx mock_conn_get_ctx
#define lsquic_conn_status mock_conn_status
#define lsquic_stream_set_ctx mock_set_ctx
#define lsquic_stream_send_headers mock_send_headers
#define lsquic_conn_is_push_enabled mock_is_push_enabled
#define lsquic_conn_push_stream mock_push_stream
#define lsquic_conn_get_engine mock_conn_get_engine
#define lsquic_stream_flush mock_stream_flush
#ifdef CWIST_HAVE_LSQUIC_WT
#define lsquic_stream_get_max_http_dg_size mock_get_max_http_dg_size
#define lsquic_stream_set_http_dg_if mock_set_http_dg_if
#endif
#define sendmsg mock_sendmsg
#if defined(__linux__) && defined(_GNU_SOURCE)
#define sendmmsg mock_sendmmsg
#endif

#include "../src/net/http/http3.c"
#include "../src/net/http/http3_early_dgram.c"
#include "../src/net/http/http3_wt.c"
#include "../src/net/http/http3_tls.c"

#undef sendmsg
#if defined(__linux__) && defined(_GNU_SOURCE)
#undef sendmmsg
#endif

static int g_failures;

#define CHECK(cond, msg)                                              \
    do {                                                              \
        if (!(cond)) {                                                \
            fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, \
                    msg);                                             \
            g_failures++;                                             \
        }                                                             \
    } while (0)

static void report(int before, const char *name) {
    printf("[%s] %s\n", g_failures == before ? "PASS" : "FAIL", name);
}

static int g_handler_calls;
static char g_handler_body[64];

static void test_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)user_ctx;
    g_handler_calls++;
    size_t n = req->body ? req->body->size : 0;
    if (n >= sizeof(g_handler_body)) n = sizeof(g_handler_body) - 1;
    if (n) memcpy(g_handler_body, req->body->data, n);
    g_handler_body[n] = '\0';
    res->status_code = CWIST_HTTP_OK;
}

/* Build a header set the way the QPACK decoder fills one. @p fields is
 * name, value, ..., NULL. */
static void *make_hset(const char *const *fields) {
    lsquic_stream_t *stream = (lsquic_stream_t *)&g_mock_stream_obj;
    cwist_h3_hset_t *hs = (cwist_h3_hset_t *)cwist_h3_hsi_create(NULL, stream, 0);
    if (!hs) return NULL;
    for (size_t i = 0; fields[i]; i += 2) {
        size_t nlen = strlen(fields[i]), vlen = strlen(fields[i + 1]);
        struct lsxpack_header *x = cwist_h3_hsi_prepare(hs, NULL, nlen + vlen);
        if (!x) break;
        memcpy(hs->decode_buf + hs->decode_off, fields[i], nlen);
        memcpy(hs->decode_buf + hs->decode_off + nlen, fields[i + 1], vlen);
        lsxpack_header_set_offset2(x, hs->decode_buf + hs->decode_off, 0, nlen, nlen, vlen);
        cwist_h3_hsi_process_header(hs, x);
    }
    cwist_h3_hsi_process_header(hs, NULL);
    return hs;
}

static void queue_hset(const char *const *fields) {
    g_mock.hsets[g_mock.nhsets++] = make_hset(fields);
}

static h3_stream_ctx_t *open_stream(cwist_http3_context *ctx) {
    g_handler_calls = 0;
    g_handler_body[0] = '\0';
    return (h3_stream_ctx_t *)cwist_h3_on_new_stream(ctx, (lsquic_stream_t *)&g_mock_stream_obj);
}

static void close_stream(h3_stream_ctx_t *st) {
    cwist_h3_on_close((lsquic_stream_t *)&g_mock_stream_obj, (lsquic_stream_ctx_t *)st);
    /* Header sets the code under test never took. */
    for (int i = g_mock.next_hset; i < g_mock.nhsets; i++) cwist_h3_hsi_discard(g_mock.hsets[i]);
    g_mock.nhsets = g_mock.next_hset = 0;
}

static void on_read(h3_stream_ctx_t *st) {
    /* lsquic leaves errno alone on the "header set not claimed" path; a
     * stale EAGAIN from earlier work must not hide that failure. */
    errno = EAGAIN;
    cwist_h3_on_read((lsquic_stream_t *)&g_mock_stream_obj, (lsquic_stream_ctx_t *)st);
}

static const char *const k_post3[] = {":method", "POST", ":scheme", "https", ":path", "/",
                                      ":authority", "localhost", "content-length", "3", NULL};
static const char *const k_post[] = {":method", "POST", ":scheme", "https", ":path", "/",
                                     ":authority", "localhost", NULL};

static void test_trailers_served(cwist_http3_context *ctx) {
    int f0 = g_failures;
    static const char *const trailers[] = {"x-checksum", "1", NULL};
    mock_reset_stream();
    queue_hset(k_post3);
    queue_hset(trailers);
    g_mock.body = "abc", g_mock.body_len = 3, g_mock.fin = 1;
    h3_stream_ctx_t *st = open_stream(ctx);
    CHECK(st != NULL, "stream context");
    if (!st) return;
    on_read(st);
    CHECK(g_mock.next_hset == 2, "trailer section taken");
    CHECK(g_handler_calls == 1, "request with trailers reaches the handler");
    CHECK(strcmp(g_handler_body, "abc") == 0, "request body before the trailers kept");
    CHECK(st->response_ready && g_mock.wantwrite, "response queued");
    CHECK(!g_mock.reset && !g_mock.closed, "stream not reset");
    close_stream(st);
    report(f0, "request with trailers is served");
}

static void test_trailers_pseudo_header(cwist_http3_context *ctx) {
    int f0 = g_failures;
    static const char *const trailers[] = {":path", "/x", NULL};
    mock_reset_stream();
    queue_hset(k_post3);
    queue_hset(trailers);
    g_mock.body = "abc", g_mock.body_len = 3, g_mock.fin = 1;
    h3_stream_ctx_t *st = open_stream(ctx);
    if (!st) return;
    on_read(st);
    CHECK(g_mock.reset && g_mock.reset_code == 0x10e,
          "pseudo-header in trailers resets with H3_MESSAGE_ERROR");
    CHECK(g_handler_calls == 0, "malformed request not dispatched");
    close_stream(st);
    report(f0, "pseudo-header in trailers is H3_MESSAGE_ERROR");
}

static void test_trailers_connection_field(cwist_http3_context *ctx) {
    int f0 = g_failures;
    static const char *const trailers[] = {"connection", "close", NULL};
    mock_reset_stream();
    queue_hset(k_post3);
    queue_hset(trailers);
    g_mock.body = "abc", g_mock.body_len = 3, g_mock.fin = 1;
    h3_stream_ctx_t *st = open_stream(ctx);
    if (!st) return;
    on_read(st);
    CHECK(g_mock.reset && g_mock.reset_code == 0x10e,
          "connection-specific field in trailers resets with H3_MESSAGE_ERROR");
    CHECK(g_handler_calls == 0, "malformed request not dispatched");
    close_stream(st);
    report(f0, "connection-specific field in trailers is H3_MESSAGE_ERROR");
}

static void test_incomplete_request(cwist_http3_context *ctx) {
    int f0 = g_failures;
    /* lsquic fails the read with EBADMSG at end of stream without HEADERS. */
    mock_reset_stream();
    g_mock.read_errno = EBADMSG;
    h3_stream_ctx_t *st = open_stream(ctx);
    if (!st) return;
    on_read(st);
    CHECK(g_mock.reset && g_mock.reset_code == 0x10d,
          "stream ended before HEADERS resets with H3_REQUEST_INCOMPLETE");
    close_stream(st);

    /* Same when the read reports a clean end of stream. */
    mock_reset_stream();
    g_mock.fin = 1;
    st = open_stream(ctx);
    if (!st) return;
    on_read(st);
    CHECK(g_mock.reset && g_mock.reset_code == 0x10d,
          "FIN before HEADERS resets with H3_REQUEST_INCOMPLETE");
    close_stream(st);
    report(f0, "stream that ends before HEADERS is H3_REQUEST_INCOMPLETE");
}

static void check_connect_refused(cwist_http3_context *ctx, const char *const *fields,
                                  const char *what) {
    mock_reset_stream();
    queue_hset(fields); /* no FIN, no body: the client keeps the stream open */
    h3_stream_ctx_t *st = open_stream(ctx);
    if (!st) return;
    on_read(st);
    CHECK(st->response_ready && st->res && st->res->status_code == CWIST_HTTP_NOT_IMPLEMENTED,
          what);
    CHECK(g_mock.wantwrite && !g_mock.wantread, "answer queued, reading stopped");
    CHECK(g_handler_calls == 0, "CONNECT not dispatched to the request handler");
    CHECK(!g_mock.reset, "CONNECT answered, not reset");
    close_stream(st);
}

static void test_connect_answered(cwist_http3_context *ctx) {
    int f0 = g_failures;
    static const char *const plain[] = {":method", "CONNECT", ":authority", "localhost:443", NULL};
    static const char *const ws[] = {
        ":method", "CONNECT", ":protocol", "websocket", ":scheme", "https", ":path", "/sync",
        ":authority", "localhost", "sec-websocket-version", "13", NULL};
    check_connect_refused(ctx, plain, "plain CONNECT without FIN answered 501");
    check_connect_refused(ctx, ws, "extended CONNECT (websocket) without FIN answered 501");
    report(f0, "CONNECT and extended CONNECT without FIN are answered 501");
}

static void test_datagram_on_request_stream(cwist_http3_context *ctx) {
    int f0 = g_failures;
#ifdef CWIST_HAVE_LSQUIC_WT
    lsquic_stream_t *stream = (lsquic_stream_t *)&g_mock_stream_obj;
    mock_reset_stream();
    queue_hset(k_post); /* request still open: no FIN */
    h3_stream_ctx_t *st = open_stream(ctx);
    if (!st) return;
    on_read(st);
    CHECK(!g_mock.reset && !st->response_ready, "POST still open");
    CHECK(cwist_h3_stream_if.on_http_dg_read != NULL, "request streams take HTTP Datagrams");
    if (cwist_h3_stream_if.on_http_dg_read)
        cwist_h3_stream_if.on_http_dg_read(stream, (lsquic_stream_ctx_t *)st, "x", 1);
    CHECK(g_mock.reset && g_mock.reset_code == 0x33,
          "datagram on an open POST stream resets it with H3_DATAGRAM_ERROR");
    on_read(st);
    CHECK(g_handler_calls == 0, "aborted request not dispatched");
    close_stream(st);

    /* Request fully received: the datagram is dropped. */
    mock_reset_stream();
    queue_hset(k_post);
    g_mock.fin = 1;
    st = open_stream(ctx);
    if (!st) return;
    on_read(st);
    CHECK(st->response_ready, "POST served");
    if (cwist_h3_stream_if.on_http_dg_read)
        cwist_h3_stream_if.on_http_dg_read(stream, (lsquic_stream_ctx_t *)st, "x", 1);
    CHECK(!g_mock.reset, "datagram after the request is in is dropped");
    close_stream(st);
    report(f0, "HTTP Datagram on a POST stream is H3_DATAGRAM_ERROR");
#else
    (void)ctx;
    (void)f0;
    printf("[SKIP] HTTP Datagram case: lsquic without the HTTP Datagram stream callback\n");
#endif
}

#if defined(__linux__)
/* Equal-size packets to one peer go out as one UDP GSO send. The receiver
 * must still get every QUIC packet as a datagram of its own (#1660). */
static void test_gso_keeps_packet_boundaries(size_t size, unsigned count) {
    int f0 = g_failures;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    int rx = socket(AF_INET, SOCK_DGRAM, 0);
    int tx = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(rx >= 0 && tx >= 0, "open UDP sockets");
    int rcvbuf = 1 << 20;
    (void)setsockopt(rx, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    CHECK(bind(rx, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
              getsockname(rx, (struct sockaddr *)&addr, &len) == 0,
          "bind the receiver");

    static char data[64][1500];
    struct iovec iov[64];
    struct lsquic_out_spec specs[64];
    memset(specs, 0, sizeof(specs));
    for (unsigned i = 0; i < count; i++) {
        memset(data[i], (int)i + 1, size);
        iov[i].iov_base = data[i];
        iov[i].iov_len = i + 1 < count ? size : size / 2; /* a shorter last packet */
        specs[i].iov = &iov[i];
        specs[i].iovlen = 1;
        specs[i].dest_sa = (const struct sockaddr *)&addr;
    }
    h3_gso_state = 0;
    CHECK(cwist_h3_packets_out(&tx, specs, count) == (int)count, "every packet is sent");
    CHECK(h3_gso_state == 0, "the kernel accepts the GSO send");
    for (unsigned i = 0; i < count; i++) {
        char got[65536];
        ssize_t n = recv(rx, got, sizeof(got), MSG_DONTWAIT);
        CHECK(n == (ssize_t)iov[i].iov_len, "packet arrives with the size it was sent");
        if (n != (ssize_t)iov[i].iov_len) break;
        CHECK(memcmp(got, data[i], (size_t)n) == 0, "packet content");
    }
    h3_gso_state = -1;
    close(rx);
    close(tx);
    report(f0, "GSO keeps packet boundaries");
}
#endif

static void test_content_type_sanitized(void) {
    int f0 = g_failures;
    lsquic_stream_t *stream = (lsquic_stream_t *)&g_mock_stream_obj;
    h3_stream_ctx_t st;
    memset(&st, 0, sizeof(st));
    st.res = cwist_http_response_create();
    CHECK(st.res != NULL, "allocate response");
    if (!st.res) return;

    st.res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(st.res->body, "ok");
    cwist_http_header_add(&st.res->headers, "content-type", "  \ttext/plain \t");
    g_sent_ct_count = -1;
    h3_write_response_headers(stream, &st);
    CHECK(g_sent_ct_count == 1, "trimmed content-type emitted once");
    CHECK(strcmp(g_sent_ct, "text/plain") == 0, "content-type trimmed of SP/HTAB");
    cwist_http_response_destroy(st.res);

    memset(&st, 0, sizeof(st));
    st.res = cwist_http_response_create();
    CHECK(st.res != NULL, "allocate response for unsafe ct");
    if (!st.res) return;
    st.res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(st.res->body, "ok");
    cwist_http_header_add(&st.res->headers, "content-type", "text/plain\r\nX-Injected: 1");
    g_sent_ct_count = -1;
    h3_write_response_headers(stream, &st);
    CHECK(g_sent_ct_count == 0, "unsafe content-type with CRLF dropped");
    cwist_http_response_destroy(st.res);
    report(f0, "HTTP/3 content-type validated and trimmed (#1731)");
}

static void test_push_resource_overflow(void) {
    int f0 = g_failures;
    cwist_http_request *req = cwist_http_request_create();
    CHECK(req != NULL, "allocate request");
    if (!req) return;
    cwist_http_header_add(&req->headers, "host", "example.com");

    lsquic_stream_t *stream = (lsquic_stream_t *)&g_mock_stream_obj;
    const cwist_http_request *prev_req = cwist_h3_priv_handler_req;
    lsquic_stream_t *prev_stream = cwist_h3_priv_handler_stream;
    cwist_h3_priv_handler_req = req;
    cwist_h3_priv_handler_stream = stream;

    char long_path[2200];
    long_path[0] = '/';
    memset(long_path + 1, 'a', sizeof(long_path) - 2);
    long_path[sizeof(long_path) - 1] = '\0';

    g_push_calls = 0;
    CHECK(cwist_http3_push_resource(req, long_path, NULL) == -1,
          "oversized push path returns -1");
    CHECK(g_push_calls == 0, "lsquic_conn_push_stream not called on header overflow");

    CHECK(cwist_http3_push_resource(req, "/ok.js", NULL) == 0,
          "valid push path succeeds");
    CHECK(g_push_calls == 1, "lsquic_conn_push_stream called once for valid push");

    cwist_h3_priv_handler_req = prev_req;
    cwist_h3_priv_handler_stream = prev_stream;
    cwist_http_request_destroy(req);
    report(f0, "HTTP/3 push_resource rejects header overflow (#1731)");
}

static void test_early_data_lock(void) {
    int f0 = g_failures;
    cwist_http3_context ctx;
    memset(&ctx, 0, sizeof(ctx));
    pthread_rwlock_init(&ctx.ssl_ctx_lock, NULL);

    cwist_http3_set_early_data(&ctx, true);
    CHECK(ctx.early_data_enabled == 0 && ctx.early_data_guard == 0,
          "set_early_data is a no-op without ssl_ctx");

    ctx.ssl_ctx = SSL_CTX_new(TLS_method());
    CHECK(ctx.ssl_ctx != NULL, "allocate SSL_CTX");
    if (ctx.ssl_ctx) {
        cwist_http3_set_early_data(&ctx, true);
        CHECK(ctx.early_data_enabled == 1 && ctx.early_data_guard == 1,
              "set_early_data enables early_data and arms replay guard");
        cwist_http3_set_early_data(&ctx, false);
        CHECK(ctx.early_data_enabled == 0, "set_early_data disables early_data");
        SSL_CTX_free(ctx.ssl_ctx);
        ctx.ssl_ctx = NULL;
    }
    pthread_rwlock_destroy(&ctx.ssl_ctx_lock);
    report(f0, "HTTP/3 set_early_data updates under wrlock (#1719)");
}

/* #1867: case-insensitive :authority/host comparison with :443 normalization,
 * 304 Not Modified metadata preservation, 0-byte content-type preservation,
 * and cwist_http_response_stream_*() de-chunking on HTTP/3. */
static void test_h3_authority_304_and_streaming(void) {
    int f0 = g_failures;
    lsquic_stream_t *stream = (lsquic_stream_t *)&g_mock_stream_obj;

    /* 1. :authority vs host: case-insensitive + default port :443 match. */
    h3_stream_ctx_t st;
    memset(&st, 0, sizeof(st));
    st.req = cwist_http_request_create();
    CHECK(st.req != NULL, "allocate request for authority test");
    if (st.req) {
        CHECK(h3_apply_header(&st, ":authority", 10, "Example.COM:443", 15) == 0,
              "accept :authority with :443");
        CHECK(h3_apply_header(&st, "host", 4, "example.com", 11) == 0,
              "host without :443 matches :authority with :443 case-insensitively");
        CHECK(h3_apply_header(&st, "host", 4, "example.com:8443", 16) == -1,
              "mismatched non-default port rejected");
        cwist_http_request_destroy(st.req);
    }

    /* 2. 304 Not Modified preserves content-length and content-type metadata. */
    memset(&st, 0, sizeof(st));
    st.res = cwist_http_response_create();
    CHECK(st.res != NULL, "allocate 304 response");
    if (st.res) {
        st.res->status_code = CWIST_HTTP_NOT_MODIFIED;
        cwist_http_response_header_add(st.res, "content-length", "4096");
        cwist_http_response_header_add(st.res, "content-type", "text/html");
        h3_write_response_headers(stream, &st);
        CHECK(g_sent_cl_count == 1 && strcmp(g_sent_cl, "4096") == 0,
              "304 preserves content-length metadata");
        CHECK(g_sent_ct_count == 1 && strcmp(g_sent_ct, "text/html") == 0,
              "304 preserves content-type metadata");
        cwist_http_response_destroy(st.res);
    }

    /* 3. 0-byte 200 OK preserves content-type. */
    memset(&st, 0, sizeof(st));
    st.res = cwist_http_response_create();
    CHECK(st.res != NULL, "allocate empty 200 response");
    if (st.res) {
        st.res->status_code = CWIST_HTTP_OK;
        cwist_http_response_header_add(st.res, "content-type", "application/json");
        h3_write_response_headers(stream, &st);
        CHECK(g_sent_ct_count == 1 && strcmp(g_sent_ct, "application/json") == 0,
              "0-byte 200 preserves content-type");
        cwist_http_response_destroy(st.res);
    }

    /* 4. cwist_http_response_stream_*() materializes payload for HTTP/3. */
    memset(&st, 0, sizeof(st));
    st.res = cwist_http_response_create();
    CHECK(st.res != NULL, "allocate streaming response");
    if (st.res) {
        st.res->status_code = CWIST_HTTP_OK;
        CHECK(cwist_http_response_stream_begin(st.res) == 0, "stream_begin");
        CHECK(cwist_http_response_stream_write(st.res, "hello ", 6) == 0, "stream_write 1");
        CHECK(cwist_http_response_stream_write(st.res, "h3-stream", 9) == 0, "stream_write 2");
        CHECK(cwist_http_response_stream_end(st.res) == 0, "stream_end");
        h3_write_response_headers(stream, &st);
        CHECK(g_sent_cl_count == 1 && strcmp(g_sent_cl, "15") == 0,
              "H3 streaming response emits unchunked content-length 15");
        CHECK(st.res->body && st.res->body->size == 15 &&
                  memcmp(st.res->body->data, "hello h3-stream", 15) == 0,
              "H3 streaming response materializes unchunked payload");
        cwist_http_response_destroy(st.res);
    }
    report(f0, "HTTP/3 authority normalization, 304 metadata, and response streaming (#1867)");
}

static int g_wt_early_calls;

static void wt_early_spy_handler(cwist_http_request *req, cwist_http_response *res, void *sess) {
    (void)req;
    (void)res;
    (void)sess;
    g_wt_early_calls++;
}

static void dummy_dgram_cb(const void *buf, size_t len, void *ctx) {
    (void)buf;
    (void)len;
    (void)ctx;
}

/* #1910, #1928: 0-RTT extended CONNECT guard, request_client_ip safety,
 * mini-conn early failure tracking, ALPN fatal alert, GSO/sendmmsg per-peer
 * error resilience, and datagram-channel error/rollback handling. */
static void test_r10_security_hardening(cwist_http3_context *ctx, h3_conn_ctx_t *cc) {
    int f0 = g_failures;

    /* 1. #1928: ALPN mismatch must return SSL_TLSEXT_ERR_ALERT_FATAL (RFC 9001 section 8.1). */
    {
        const uint8_t h2_only[] = {2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
        const uint8_t h3_list[] = {2, 'h', '3'};
        const uint8_t *out = NULL;
        uint8_t outlen = 0;
        CHECK(cwist_h3_priv_alpn_select_cb(NULL, &out, &outlen, h2_only, sizeof(h2_only), NULL) ==
                  SSL_TLSEXT_ERR_ALERT_FATAL,
              "ALPN mismatch returns SSL_TLSEXT_ERR_ALERT_FATAL");
        CHECK(cwist_h3_priv_alpn_select_cb(NULL, &out, &outlen, h3_list, sizeof(h3_list), NULL) ==
                      SSL_TLSEXT_ERR_OK &&
                  outlen == 2 && memcmp(out, "h3", 2) == 0,
              "ALPN selects h3");
    }

    /* 2. #1928: cwist_http3_request_client_ip() must ignore req->private_data outside handler. */
    {
        cwist_http_request *req = cwist_http_request_create();
        CHECK(req != NULL, "allocate req for client_ip test");
        if (req) {
            int bogus_ctx = 0x12345678;
            req->private_data = &bogus_ctx;
            cwist_sstring *ip = cwist_http3_request_client_ip(req);
            CHECK(ip == NULL, "request_client_ip returns NULL outside handler bracket");
            req->private_data = NULL;
            cwist_http_request_destroy(req);
        }
    }

    /* 3. #1928: mini-conn early failure tracking survives promotion to a new conn address. */
    {
        int fake_eng_obj = 0, mini_obj = 0, full_obj = 0;
        lsquic_engine_t *saved_eng = g_mock_engine;
        g_mock_engine = (lsquic_engine_t *)&fake_eng_obj;
        lsquic_conn_t *mini_conn = (lsquic_conn_t *)&mini_obj;
        lsquic_conn_t *full_conn = (lsquic_conn_t *)&full_obj;

        cwist_h3_priv_early_clear_engine(g_mock_engine);
        /* Repeated calls for the same mini_conn must deduplicate to 1 pending failure. */
        cwist_h3_priv_early_note_fail(mini_conn);
        cwist_h3_priv_early_note_fail(mini_conn);
        bool done = false;
        int group = 0;
        CHECK(cwist_h3_priv_early_claim(full_conn, &done, &group) && !done,
              "full_conn at new address inherits mini-conn early tracking failure");
        CHECK(!cwist_h3_priv_early_claim(full_conn, &done, &group),
              "deduplicated mini-conn failure consumed once");

        /* Engine teardown clears unconsumed failures without leaking slots. */
        cwist_h3_priv_early_note_fail(mini_conn);
        cwist_h3_priv_early_clear_engine(g_mock_engine);
        CHECK(!cwist_h3_priv_early_claim(full_conn, &done, &group),
              "h3_early_clear_engine reclaims unconsumed mini-conn failure");
        g_mock_engine = saved_eng;
    }

    /* 4. #1910: WebTransport and datagram-channel extended CONNECT rejected with 425 in 0-RTT. */
    {
        static const char *const wt_connect[] = {":method",    "CONNECT",
                                                 ":protocol",  "webtransport",
                                                 ":scheme",    "https",
                                                 ":path",      "/wt",
                                                 ":authority", "localhost",
                                                 NULL};
        static const char *const dgc_connect[] = {":method",    "CONNECT",
                                                  ":protocol",  CWIST_HTTP3_DATAGRAM_PROTOCOL,
                                                  ":scheme",    "https",
                                                  ":path",      "/.well-known/cwist-datagram",
                                                  ":authority", "localhost",
                                                  NULL};
        cwist_webtransport_handler_func saved_wt = ctx->wt_handler;
        ctx->wt_handler = wt_early_spy_handler;
        ctx->datagram_cb = dummy_dgram_cb;
        __atomic_store_n(&ctx->early_data_enabled, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&ctx->early_data_guard, 1, __ATOMIC_RELEASE);
        cc->tls_early = 1;

        g_wt_early_calls = 0;
        mock_reset_stream();
        queue_hset(wt_connect);
        h3_stream_ctx_t *st = open_stream(ctx);
        CHECK(st != NULL, "open early WT CONNECT stream");
        if (st) {
            on_read(st);
            CHECK(st->response_ready && st->res && st->res->status_code == 425,
                  "0-RTT WebTransport extended CONNECT rejected with 425 Too Early");
            CHECK(g_wt_early_calls == 0, "0-RTT WebTransport handler not invoked");
            close_stream(st);
        }

#ifdef CWIST_WT_SESSION_API
        mock_reset_stream();
        queue_hset(dgc_connect);
        st = open_stream(ctx);
        CHECK(st != NULL, "open early datagram-channel CONNECT stream");
        if (st) {
            on_read(st);
            CHECK(st->response_ready && st->res && st->res->status_code == 425,
                  "0-RTT datagram-channel extended CONNECT rejected with 425 Too Early");
            CHECK(cc->dgc_stream == NULL, "0-RTT datagram-channel not bound");
            close_stream(st);
        }
#else
        (void)dgc_connect;
#endif

        cc->tls_early = 0;
        __atomic_store_n(&ctx->early_data_enabled, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&ctx->early_data_guard, 0, __ATOMIC_RELEASE);
        ctx->wt_handler = saved_wt;
        ctx->datagram_cb = NULL;
    }

#ifdef CWIST_WT_SESSION_API
    /* 5. #1928: datagram-channel send_headers failure and non-EAGAIN read error cleanup. */
    {
        ctx->datagram_cb = dummy_dgram_cb;
        pthread_mutex_init(&cc->dgram_lock, NULL);

        mock_reset_stream();
        h3_stream_ctx_t *st = open_stream(ctx);
        CHECK(st != NULL, "open stream for dgc failure test");
        if (st) {
            g_mock_send_headers_rc = -1;
            h3_dgc_accept((lsquic_stream_t *)&g_mock_stream_obj, st);
            g_mock_send_headers_rc = 0;
            CHECK(cc->dgc_stream == NULL, "failed dgc accept leaves cc->dgc_stream NULL");
            CHECK(g_mock.closed == 1, "failed dgc accept closes stream");
            close_stream(st);
        }

        mock_reset_stream();
        st = open_stream(ctx);
        CHECK(st != NULL, "open stream for dgc read error test");
        if (st) {
            h3_dgc_accept((lsquic_stream_t *)&g_mock_stream_obj, st);
            CHECK(cc->dgc_stream == (lsquic_stream_t *)&g_mock_stream_obj,
                  "successful dgc accept binds cc->dgc_stream");
            /* Enqueue a datagram and simulate ECONNRESET on read. */
            h3_dgram_node_t *node = h3_dgram_node_new("abc", 3);
            CHECK(node != NULL, "allocate dgc test node");
            if (node) {
                pthread_mutex_lock(&cc->dgram_lock);
                cwist_h3_priv_dgram_append_locked(cc, &cc->dgc_head, &cc->dgc_tail, node);
                pthread_mutex_unlock(&cc->dgram_lock);
            }
            g_mock.read_errno = ECONNRESET;
            h3_dgc_on_read((lsquic_stream_t *)&g_mock_stream_obj);
            CHECK(cc->dgc_stream == NULL && cc->dgc_head == NULL && cc->dgram_count == 0,
                  "dgc read error detaches channel and drains queued datagrams");
            CHECK(g_mock.wantread == 0 && g_mock.closed == 1,
                  "dgc read error stops reading and closes stream");
            close_stream(st);
        }
        pthread_mutex_destroy(&cc->dgram_lock);
        ctx->datagram_cb = NULL;
    }
#endif

#if defined(__linux__) && defined(_GNU_SOURCE)
    /* 6. #1928: per-peer UDP errors must not permanently disable GSO or fail sendmmsg. */
    {
        struct sockaddr_in dst = {0};
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        dst.sin_port = htons(12345);
        char pkt[1200];
        memset(pkt, 0x42, sizeof(pkt));
        struct iovec iovs[2] = {{pkt, sizeof(pkt)}, {pkt, sizeof(pkt)}};
        struct lsquic_out_spec specs[2];
        memset(specs, 0, sizeof(specs));
        for (int i = 0; i < 2; i++) {
            specs[i].iov = &iovs[i];
            specs[i].iovlen = 1;
            specs[i].dest_sa = (const struct sockaddr *)&dst;
        }
        int dummy_fd = 999;

        /* ECONNREFUSED on coalesced GSO sendmsg: consumes run, keeps GSO enabled. */
        h3_gso_state = 0;
        g_mock_sendmsg_errno = ECONNREFUSED;
        CHECK(cwist_h3_packets_out(&dummy_fd, specs, 2) == 2,
              "GSO ECONNREFUSED consumes peer run without failing ea_packets_out");
        CHECK(h3_gso_state == 0, "GSO stays enabled after ECONNREFUSED");

        /* EMSGSIZE on coalesced GSO sendmsg: falls back per-packet, keeps GSO enabled. */
        g_mock_sendmsg_errno = EMSGSIZE;
        CHECK(cwist_h3_packets_out(&dummy_fd, specs, 2) == 2,
              "GSO EMSGSIZE consumes packets without failing ea_packets_out");
        CHECK(h3_gso_state == 0, "GSO stays enabled after EMSGSIZE");

        /* sendmmsg fallback path: ECONNREFUSED skips bad packet without returning -1. */
        h3_gso_state = 1;
        g_mock_sendmmsg_errno = ECONNREFUSED;
        g_mock_sendmsg_errno = ECONNREFUSED;
        CHECK(cwist_h3_packets_out(&dummy_fd, specs, 2) == 2,
              "sendmmsg skips per-peer ECONNREFUSED instead of returning -1");

        g_mock_sendmsg_errno = 0;
        g_mock_sendmmsg_errno = 0;
        h3_gso_state = -1;
    }
#endif

    report(f0, "R10 HTTP/3 & WebTransport security hardening (#1910, #1928)");
}

int main(void) {
#if defined(__linux__)
    test_gso_keeps_packet_boundaries(1200, 8);
    test_gso_keeps_packet_boundaries(1252, 60);
    /* 48 x 1365 is over the largest IPv4 UDP payload (65507 bytes). */
    test_gso_keeps_packet_boundaries(1365, 50);
#endif
    cwist_http3_context ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.handler = test_handler;
    h3_conn_ctx_t cc;
    memset(&cc, 0, sizeof(cc));
    cc.h3_ctx = &ctx;
    g_mock_conn_ctx = &cc;

    test_trailers_served(&ctx);
    test_trailers_pseudo_header(&ctx);
    test_trailers_connection_field(&ctx);
    test_incomplete_request(&ctx);
    test_connect_answered(&ctx);
    test_datagram_on_request_stream(&ctx);
    test_content_type_sanitized();
    test_push_resource_overflow();
    test_early_data_lock();
    test_h3_authority_304_and_streaming();
    test_r10_security_hardening(&ctx, &cc);

    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("All HTTP/3 request stream tests passed.\n");
    return 0;
}
