#include <cwist/net/http/http3.h>
#include <cwist/sys/err/cwist_err.h>
#include <lsquic.h>
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <pthread.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <time.h>
#include "../src/net/http/h3_hdr_out.h"

#define TEST_CERT "example/othello-web/server.crt"
#define TEST_KEY "example/othello-web/server.key"

int cwist_http3_normalize_response_header_name(const char *name, char *out, size_t out_len);
int cwist_http3_response_header_value_is_safe(const char *value);
int cwist_http3_method_is_idempotent(const char *method_str);

static _Atomic int g_handler_called = 0; /* set on the server thread */
static _Atomic int g_last_method = -1;
static _Atomic(void *) g_saved_conn;
static _Atomic int g_flood_ok = -1;

static void http3_test_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)user_ctx;
    (void)res;
    g_handler_called = 1;
    atomic_store(&g_last_method, (int)req->method);
    if (req->path && req->private_data && strcmp(req->path->data, "/save-conn") == 0) {
        atomic_store(&g_saved_conn, (void *)lsquic_stream_conn((lsquic_stream_t *)req->private_data));
    }
    if (req->path && req->private_data && strcmp(req->path->data, "/datagram-flood") == 0) {
        /* Issue #1579: nothing drains the queue while the handler runs. */
        lsquic_conn_t *conn = lsquic_stream_conn((lsquic_stream_t *)req->private_data);
        int ok = 0;
        for (int i = 0; i < 2000; i++) ok += cwist_http3_send_datagram(conn, "f", 1) == 0;
        atomic_store(&g_flood_ok, ok);
    }
}

/* Issue #1579: senders that are not the engine thread. */
#define DGRAM_SENDERS 4
#define DGRAM_PER_SENDER 200
static _Atomic int g_sender_fail = 0;

static void *dgram_sender_thread(void *arg) {
    (void)arg;
    void *conn = atomic_load(&g_saved_conn);
    for (int i = 0; i < DGRAM_PER_SENDER; i++) {
        if (cwist_http3_send_datagram(conn, "thr", 3) != 0) atomic_fetch_add(&g_sender_fail, 1);
        if (i % 16 == 0) usleep(500);
    }
    return NULL;
}



typedef struct {
    int udp_fd;
    cwist_http3_context *ctx;
} server_thread_args_t;

/* --- Minimal raw-lsquic client (test only) ----------------------------
 * Ported from the dev branch's tests/test_http3.c. The cwist client cannot
 * send malformed header blocks, resume a session into 0-RTT, or close a
 * connection explicitly, so these tests drive lsquic directly.
 * ---------------------------------------------------------------------- */
typedef struct {
    int udp_fd;
    lsquic_engine_t *engine;
    SSL_CTX *ssl_ctx;
    lsquic_conn_t *conn;
    struct sockaddr_storage local_addr;
    socklen_t local_addr_len;
    int conn_closed;
} raw_h3_client_t;

static int raw_packets_out(void *ctx, const struct lsquic_out_spec *specs, unsigned n_specs) {
    raw_h3_client_t *cl = ctx;
    unsigned i;
    for (i = 0; i < n_specs; ++i) {
        const struct lsquic_out_spec *spec = &specs[i];
        struct msghdr msg = {0};
        msg.msg_name = (void *)spec->dest_sa;
        msg.msg_namelen = spec->dest_sa->sa_family == AF_INET ? sizeof(struct sockaddr_in)
                                                              : sizeof(struct sockaddr_in6);
        msg.msg_iov = (struct iovec *)spec->iov;
        msg.msg_iovlen = spec->iovlen;
        if (sendmsg(cl->udp_fd, &msg, MSG_DONTWAIT) < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            return -1;
        }
    }
    return (int)i;
}

static SSL_CTX *raw_get_ssl_ctx(void *peer_ctx, const struct sockaddr *local) {
    (void)local;
    raw_h3_client_t *cl = peer_ctx;
    return cl ? cl->ssl_ctx : NULL;
}

static void raw_process_io(raw_h3_client_t *cl, int timeout_ms) {
    int diff = timeout_ms * 1000;
    if (diff <= 0) diff = 1000;
    if (lsquic_engine_earliest_adv_tick(cl->engine, &diff)) {
        if (diff <= 0)
            diff = 0;
        else if (diff > 1000000)
            diff = 1000000;
    }

    struct pollfd pfd = {.fd = cl->udp_fd, .events = POLLIN};
    int pret = poll(&pfd, 1, diff / 1000);
    if (pret > 0 && (pfd.revents & POLLIN)) {
        unsigned char buf[65535];
        struct sockaddr_storage peer_addr;
        socklen_t peer_addr_len = sizeof(peer_addr);
        ssize_t nr = recvfrom(cl->udp_fd, buf, sizeof(buf), 0, (struct sockaddr *)&peer_addr,
                              &peer_addr_len);
        if (nr > 0) {
            lsquic_engine_packet_in(cl->engine, buf, (size_t)nr, (struct sockaddr *)&cl->local_addr,
                                    (struct sockaddr *)&peer_addr, NULL, 0);
        }
    }
    lsquic_engine_process_conns(cl->engine);
}

static uint64_t test_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* Pump @p cl's I/O for up to @p ms of wall-clock time, or until *@p done is
 * nonzero (NULL: the whole time). Returns the milliseconds spent. A loop
 * that counts raw_process_io() calls is no clock: the call returns at once
 * whenever the client engine has a tick due, so under load 200 calls can
 * pass in well under a millisecond, before the server thread has run. */
static uint64_t raw_process_io_for(raw_h3_client_t *cl, int ms, const volatile unsigned *done) {
    uint64_t t0 = test_mono_ms();
    while ((!done || *done == 0) && test_mono_ms() - t0 < (uint64_t)ms) raw_process_io(cl, 10);
    return test_mono_ms() - t0;
}

/* --- Raw request helper ------------------------------------------------
 * Sends a hand-built header block that the cwist client would refuse to
 * produce (bad :method, hundreds of fields, ...) on a raw lsquic
 * connection, and renders the response header block as HTTP/1.x-style text
 * ("HTTP/1.1 431\r\nname: value\r\n...\r\n"). Several requests can share
 * one connection, so a test can check that a rejected request did not take
 * the connection down.
 * ---------------------------------------------------------------------- */
typedef struct {
    const char *const *fields; /* name, value, name, value, ... */
    size_t nfields;            /* number of name/value pairs */
    int fin;                   /* end the request after its header block (and body) */
    const char *body;          /* optional request body, sent after the headers */
    size_t body_len, body_sent;
    int headers_sent;
    int done;
    int reset; /* the stream failed (reset) before a full header block */
    int timed_out; /* no answer and no reset before raw_rq_send_many gave up */
    lsquic_stream_t *stream;
    char resp[96 * 1024];
    size_t resp_len;
} raw_req_t;

/* Response header set: every decoded field goes to text as it completes. */
typedef struct {
    struct lsxpack_header xhdr;
    char *buf;
    size_t cap;
    char text[96 * 1024];
    size_t len;
} rq_hset_t;

static void rq_hset_append(rq_hset_t *h, const char *a, size_t alen, const char *sep,
                           const char *b, size_t blen) {
    size_t slen = strlen(sep);
    if (h->len + alen + slen + blen + 3 > sizeof(h->text)) return;
    memcpy(h->text + h->len, a, alen), h->len += alen;
    memcpy(h->text + h->len, sep, slen), h->len += slen;
    memcpy(h->text + h->len, b, blen), h->len += blen;
    memcpy(h->text + h->len, "\r\n", 2), h->len += 2;
    h->text[h->len] = '\0';
}

static void *rq_hsi_create(void *ctx, lsquic_stream_t *stream, int is_push_promise) {
    (void)ctx, (void)stream, (void)is_push_promise;
    return calloc(1, sizeof(rq_hset_t));
}

static struct lsxpack_header *rq_hsi_prepare(void *hset, struct lsxpack_header *xhdr,
                                             size_t space) {
    rq_hset_t *h = hset;
    if (space > LSXPACK_MAX_STRLEN) return NULL;
    if (space > h->cap) {
        char *nb = realloc(h->buf, space);
        if (!nb) return NULL;
        h->buf = nb, h->cap = space;
    }
    if (!xhdr) {
        lsxpack_header_prepare_decode(&h->xhdr, h->buf, 0, h->cap);
        return &h->xhdr;
    }
    xhdr->buf = h->buf;
    xhdr->val_len = (lsxpack_strlen_t)space;
    return xhdr;
}

static int rq_hsi_process(void *hset, struct lsxpack_header *xhdr) {
    rq_hset_t *h = hset;
    if (!xhdr) {
        rq_hset_append(h, "", 0, "", "", 0);
        return 0;
    }
    const char *name = lsxpack_header_get_name(xhdr);
    const char *value = lsxpack_header_get_value(xhdr);
    if (xhdr->name_len == 7 && memcmp(name, ":status", 7) == 0)
        rq_hset_append(h, "HTTP/1.1", 8, " ", value, xhdr->val_len);
    else
        rq_hset_append(h, name, xhdr->name_len, ": ", value, xhdr->val_len);
    return 0;
}

static void rq_hsi_discard(void *hset) {
    rq_hset_t *h = hset;
    if (h) free(h->buf);
    free(h);
}

static const struct lsquic_hset_if rq_hset_if = {
    .hsi_create_header_set = rq_hsi_create,
    .hsi_prepare_decode = rq_hsi_prepare,
    .hsi_process_header = rq_hsi_process,
    .hsi_discard_header_set = rq_hsi_discard,
};

typedef struct {
    raw_h3_client_t base;
    raw_req_t **queue; /* requests waiting for their stream */
    size_t nqueue, next;
    unsigned dgrams_thr;  /* "thr" datagrams received */
    unsigned dgrams_off;  /* "off" datagrams received */
    unsigned dgrams_other; /* anything else received */
} raw_rq_client_t;

/* Negotiate QUIC datagrams on the next raw_rq_open*() (issue #1579 test;
 * the cwist client on LTS fixes its datagram setting at create time). */
static int g_raw_datagrams;
#ifdef CWIST_HAVE_LSQUIC_WT
/* Negotiate WebTransport on the next raw_rq_open*() (issue #1544 test). */
static int g_raw_webtransport;
#endif

static lsquic_conn_ctx_t *rq_on_new_conn(void *stream_if_ctx, lsquic_conn_t *conn) {
    (void)conn;
    return (lsquic_conn_ctx_t *)stream_if_ctx;
}

static void rq_on_conn_closed(lsquic_conn_t *conn) {
    raw_rq_client_t *cl = (raw_rq_client_t *)lsquic_conn_get_ctx(conn);
    if (cl) cl->base.conn_closed = 1;
    lsquic_conn_set_ctx(conn, NULL);
}

static lsquic_stream_ctx_t *rq_on_new_stream(void *stream_if_ctx, lsquic_stream_t *stream) {
    raw_rq_client_t *cl = stream_if_ctx;
    if (!stream || cl->next >= cl->nqueue) return NULL;
    raw_req_t *rq = cl->queue[cl->next++];
    rq->stream = stream;
    lsquic_stream_wantwrite(stream, 1);
    return (lsquic_stream_ctx_t *)rq;
}

/* Close @p stream for @p rq. A request that has not sent its whole body and
 * its FIN is reset with H3_REQUEST_CANCELLED instead: lsquic_stream_close()
 * would send FIN after a part of the body, and a request whose content is
 * shorter than its content-length is malformed. lsquic answers that by
 * closing the whole connection (H3_MESSAGE_ERROR), which fails every later
 * request on it. Under load the 9 MiB bodies below are cut off like that. */
static void rq_close_stream(lsquic_stream_t *stream, const raw_req_t *rq) {
    int whole = rq->headers_sent && rq->fin && rq->body_sent == rq->body_len;
    if (whole || lsquic_stream_reset(stream, 0x10c /* H3_REQUEST_CANCELLED */) != 0)
        lsquic_stream_close(stream);
}

/* The answer is in: detach @p rq and close the stream. */
static void rq_finish(lsquic_stream_t *stream, raw_req_t *rq) {
    rq->done = 1;
    rq->stream = NULL;
    lsquic_stream_set_ctx(stream, NULL);
    rq_close_stream(stream, rq);
}

static void rq_on_write(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    raw_req_t *rq = (raw_req_t *)st_h;
    if (!rq) {
        lsquic_stream_wantwrite(stream, 0);
        return;
    }
    if (!rq->headers_sent) {
        static struct lsxpack_header arr[512];
        static char buf[256 * 1024];
        h3_hdr_out hdrs = {.arr = arr, .max = 512, .buf = buf, .cap = sizeof(buf)};
        for (size_t i = 0; i < rq->nfields; i++)
            assert(h3_hdr_out_add_str(&hdrs, rq->fields[2 * i], rq->fields[2 * i + 1]));
        lsquic_http_headers_t headers = {.count = (int)hdrs.count, .headers = arr};
        if (lsquic_stream_send_headers(stream, &headers, rq->fin && !rq->body_len) != 0) {
            rq->reset = 1;
            rq_finish(stream, rq);
            return;
        }
        rq->headers_sent = 1;
        lsquic_stream_wantread(stream, 1);
    }
    while (rq->body_sent < rq->body_len) {
        ssize_t n = lsquic_stream_write(stream, rq->body + rq->body_sent,
                                        rq->body_len - rq->body_sent);
        if (n <= 0) {
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                rq->reset = 1;
                rq_finish(stream, rq);
            }
            return; /* wantwrite stays armed */
        }
        rq->body_sent += (size_t)n;
    }
    if (rq->fin)
        lsquic_stream_shutdown(stream, 1);
    else
        lsquic_stream_flush(stream);
    lsquic_stream_wantwrite(stream, 0);
}

static void rq_on_read(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    raw_req_t *rq = (raw_req_t *)st_h;
    if (!rq) {
        lsquic_stream_wantread(stream, 0);
        return;
    }
    rq_hset_t *h = lsquic_stream_get_hset(stream);
    if (h) {
        memcpy(rq->resp, h->text, h->len + 1);
        rq->resp_len = h->len;
        rq_hsi_discard(h);
    } else {
        /* No header block yet: wait, unless the stream already failed. */
        char c;
        ssize_t n = lsquic_stream_read(stream, &c, 1);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        rq->reset = 1;
    }
    lsquic_stream_wantread(stream, 0);
    rq_finish(stream, rq);
}

static void rq_on_close(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    (void)stream;
    raw_req_t *rq = (raw_req_t *)st_h;
    if (rq && !rq->done) {
        rq->reset = rq->done = 1;
        rq->stream = NULL;
    }
}

/* Count server datagrams by payload. */
static void rq_on_datagram(lsquic_conn_t *conn, const void *buf, size_t len) {
    raw_rq_client_t *cl = (raw_rq_client_t *)lsquic_conn_get_ctx(conn);
    if (!cl) return;
    if (len == 3 && memcmp(buf, "thr", 3) == 0)
        cl->dgrams_thr++;
    else if (len == 3 && memcmp(buf, "off", 3) == 0)
        cl->dgrams_off++;
    else
        cl->dgrams_other++;
}

static ssize_t rq_on_dg_write(lsquic_conn_t *conn, void *buf, size_t len) {
    (void)buf, (void)len;
    lsquic_conn_want_datagram_write(conn, 0);
    return 0;
}

static const struct lsquic_stream_if rq_stream_if = {
    .on_new_conn = rq_on_new_conn,
    .on_datagram = rq_on_datagram,
    .on_dg_write = rq_on_dg_write,
    .on_conn_closed = rq_on_conn_closed,
    .on_new_stream = rq_on_new_stream,
    .on_read = rq_on_read,
    .on_write = rq_on_write,
    .on_close = rq_on_close,
};

/* Session resumption state for the 0-RTT test: lsquic reports it through
 * on_sess_resume_info, which it only calls when it owns the SSL_CTX. */
static unsigned char g_resume[16384];
static size_t g_resume_len;

static void zr_on_sess_resume_info(lsquic_conn_t *c, const unsigned char *buf, size_t sz) {
    (void)c;
    if (sz <= sizeof(g_resume)) {
        memcpy(g_resume, buf, sz);
        g_resume_len = sz;
    }
}

static const struct lsquic_stream_if zr_stream_if = {
    .on_new_conn = rq_on_new_conn,
    .on_conn_closed = rq_on_conn_closed,
    .on_new_stream = rq_on_new_stream,
    .on_read = rq_on_read,
    .on_write = rq_on_write,
    .on_close = rq_on_close,
    .on_sess_resume_info = zr_on_sess_resume_info,
};

static void raw_rq_open_ex(raw_rq_client_t *cl, uint16_t port, const unsigned char *resume,
                           size_t resume_len, int zero_rtt);

/* Connect a raw client to 127.0.0.1:@p port and finish the handshake. */
static void raw_rq_open(raw_rq_client_t *cl, uint16_t port) {
    raw_rq_open_ex(cl, port, NULL, 0, 0);
}

/* As raw_rq_open(); with @p zero_rtt the client uses lsquic's own SSL_CTX
 * (to receive session resumption info), resumes from @p resume when given,
 * and returns right after connecting so that requests go out as 0-RTT. */
static void raw_rq_open_ex(raw_rq_client_t *cl, uint16_t port, const unsigned char *resume,
                           size_t resume_len, int zero_rtt) {
    memset(cl, 0, sizeof(*cl));
    raw_h3_client_t *b = &cl->base;
    b->udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(b->udp_fd >= 0);
    struct sockaddr_in local = {.sin_family = AF_INET};
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(b->udp_fd, (struct sockaddr *)&local, sizeof(local)) == 0);
    b->local_addr_len = sizeof(b->local_addr);
    assert(getsockname(b->udp_fd, (struct sockaddr *)&b->local_addr, &b->local_addr_len) == 0);
    b->ssl_ctx = SSL_CTX_new(TLS_method());
    assert(b->ssl_ctx);
    SSL_CTX_set_min_proto_version(b->ssl_ctx, TLS1_3_VERSION);
    SSL_CTX_set_max_proto_version(b->ssl_ctx, TLS1_3_VERSION);

    static struct lsquic_engine_settings settings;
    lsquic_engine_init_settings(&settings, LSENG_HTTP);
    settings.es_versions = (1 << LSQVER_I001) | (1 << LSQVER_I002);
    settings.es_datagrams = g_raw_datagrams;
#ifdef CWIST_HAVE_LSQUIC_WT
    if (g_raw_webtransport) {
        settings.es_webtransport = 1;
        settings.es_max_webtransport_sessions = 1;
        settings.es_http_datagrams = 1;
        settings.es_datagrams = 1;
        settings.es_reset_stream_at = 1;
    }
#endif
    static struct lsquic_engine_api api;
    memset(&api, 0, sizeof(api));
    api.ea_stream_if = zero_rtt ? &zr_stream_if : &rq_stream_if;
    api.ea_stream_if_ctx = cl;
    api.ea_packets_out = raw_packets_out;
    api.ea_packets_out_ctx = b;
    api.ea_get_ssl_ctx = zero_rtt ? NULL : raw_get_ssl_ctx;
    api.ea_settings = &settings;
    api.ea_alpn = "h3";
    api.ea_hsi_if = &rq_hset_if;
    b->engine = lsquic_engine_new(LSENG_HTTP, &api);
    assert(b->engine);
    struct sockaddr_in srv = {.sin_family = AF_INET, .sin_port = htons(port)};
    srv.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    b->conn = lsquic_engine_connect(b->engine, N_LSQVER, (struct sockaddr *)&b->local_addr,
                                    (struct sockaddr *)&srv, b, NULL, "localhost", 0, resume,
                                    resume_len, NULL, 0);
    assert(b->conn);
    lsquic_conn_set_ctx(b->conn, (lsquic_conn_ctx_t *)cl);
    if (resume) return; /* requests made now travel as 0-RTT */
    for (int i = 0; i < 200; ++i) {
        raw_process_io(b, 50);
        if (!b->conn_closed && lsquic_conn_status(b->conn, NULL, 0) == LSCONN_ST_CONNECTED) return;
    }
    assert(!"raw client handshake did not complete");
}

/* Send @p n concurrent requests on @p cl's connection and wait (up to 20 s)
 * until one of them is answered (@p any) or all are. Streams still open
 * then are closed (reset) and marked done without an answer. Every stream
 * is detached from its request before this returns, so later callbacks
 * never touch it. */
static void raw_rq_send_many(raw_rq_client_t *cl, raw_req_t **rqs, size_t n, int any) {
    assert(!cl->base.conn_closed);
    cl->queue = rqs, cl->nqueue = n, cl->next = 0;
    for (size_t i = 0; i < n; i++) lsquic_conn_make_stream(cl->base.conn);
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        raw_process_io(&cl->base, 25);
        size_t done = 0;
        for (size_t i = 0; i < n; i++) done += rqs[i]->done ? 1 : 0;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((any ? done > 0 : done == n) || cl->base.conn_closed || now.tv_sec - t0.tv_sec >= 20)
            break;
    }
    for (size_t i = 0; i < n; i++) {
        raw_req_t *rq = rqs[i];
        if (!rq->done) rq->reset = rq->done = rq->timed_out = 1;
        if (rq->stream) {
            lsquic_stream_set_ctx(rq->stream, NULL);
            rq_close_stream(rq->stream, rq);
            rq->stream = NULL;
        }
    }
    raw_process_io(&cl->base, 0);
    cl->queue = NULL, cl->nqueue = cl->next = 0;
}

/* Send one request and wait for its answer. */
static void raw_rq_send(raw_rq_client_t *cl, raw_req_t *rq) {
    raw_rq_send_many(cl, &rq, 1, 0);
}

static void raw_rq_close(raw_rq_client_t *cl) {
    lsquic_engine_destroy(cl->base.engine);
    SSL_CTX_free(cl->base.ssl_ctx);
    close(cl->base.udp_fd);
}

/* Status code of a raw response ("HTTP/1.1 431 ..."), or -1. */
static int raw_rq_status(const raw_req_t *rq) {
    if (rq->reset || strncmp(rq->resp, "HTTP/1.1 ", 9) != 0) return -1;
    return atoi(rq->resp + 9);
}


#if defined(CWIST_WEBTRANSPORT_SERVER) && defined(CWIST_HAVE_LSQUIC_WT)
static _Atomic int g_wt_sessions = 0;
static void http3_test_wt_handler(cwist_http_request *req, cwist_http_response *res,
                                  void *session) {
    (void)req;
    (void)session;
    atomic_fetch_add(&g_wt_sessions, 1);
    res->status_code = CWIST_HTTP_OK;
}
#endif

static void *http3_server_thread(void *arg) {
    server_thread_args_t *args = (server_thread_args_t *)arg;
    cwist_http3_server_loop(args->udp_fd, args->ctx, http3_test_handler, NULL);
    return NULL;
}

int main(void) {
    printf("Testing HTTP/3 (BoringSSL + lsquic) infrastructure...\n");

    /* --- Test 1: init_context with valid cert/key --- */
    cwist_http3_context *ctx = NULL;
    cwist_error_t err = cwist_http3_init_context(&ctx, TEST_CERT, TEST_KEY);
    assert(err.error.err_i16 == 0);
    assert(ctx != NULL);
    assert(ctx->ssl_ctx != NULL);
    cwist_http3_destroy_context(ctx);
    printf("[PASS] HTTP/3 context initialization with PEM files.\n");

    /* --- Test 2: init_context with missing cert --- */
    ctx = NULL;
    err = cwist_http3_init_context(&ctx, "/nonexistent/cert.pem", "/nonexistent/key.pem");
    assert(err.error.err_i16 == -1);
    assert(ctx == NULL);
    printf("[PASS] HTTP/3 context fails gracefully with missing PEM files.\n");

    /* --- Test 3: ephemeral context (self-signed cert) --- */
    ctx = NULL;
    err = cwist_http3_init_context_ephemeral(&ctx);
    assert(err.error.err_i16 == 0);
    assert(ctx != NULL);
    assert(ctx->ssl_ctx != NULL);
    cwist_http3_destroy_context(ctx);
    printf("[PASS] HTTP/3 ephemeral context initialization.\n");

    /* --- Test 4: server_loop rejects invalid args --- */
    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(udp_fd >= 0);

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(0);
    assert(bind(udp_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);

    ctx = NULL;
    err = cwist_http3_init_context_ephemeral(&ctx);
    assert(err.error.err_i16 == 0);

    /* Invalid: NULL handler should fail */
    err = cwist_http3_server_loop(udp_fd, ctx, NULL, NULL);
    assert(err.error.err_i16 == -1);
    printf("[PASS] HTTP/3 server_loop rejects NULL handler.\n");

    /* --- Test 5: server_loop runs and stops gracefully --- */
    server_thread_args_t args = {.udp_fd = udp_fd, .ctx = ctx};
    pthread_t tid;
    int rc = pthread_create(&tid, NULL, http3_server_thread, &args);
    assert(rc == 0);

    /* Let the server start polling */
    usleep(50000);

    /* Verify the context is marked running */
    assert(__atomic_load_n(&ctx->running, __ATOMIC_ACQUIRE) == 1);

    /* The server loop must force the UDP socket into non-blocking mode */
    int fl = fcntl(udp_fd, F_GETFL, 0);
    assert(fl >= 0 && (fl & O_NONBLOCK));
    printf("[PASS] HTTP/3 server_loop sets O_NONBLOCK on the UDP socket.\n");

    /* Stop the server */
    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);

    rc = pthread_join(tid, NULL);
    assert(rc == 0);
    printf("[PASS] HTTP/3 server_loop starts and stops gracefully.\n");

    cwist_http3_destroy_context(ctx);
    close(udp_fd);

    /* --- Test 6: Advanced features (API smoke test) --- */
    ctx = NULL;
    err = cwist_http3_init_context_ephemeral(&ctx);
    assert(err.error.err_i16 == 0);

    /* Enable server push */
    cwist_http3_set_push_enabled(ctx, 1);
    assert(ctx->push_enabled == 1);
    printf("[PASS] HTTP/3 server push enable API.\n");

    /* Connection migration is on by default; an explicit 0 now turns it
     * off (issue #1547). */
    assert(ctx->allow_migration == 1);
    cwist_http3_destroy_context(ctx);
    printf("[PASS] HTTP/3 connection migration defaults.\n");

    /* --- Test 7: response header normalization for browser strictness --- */
    char h3_name[64];
    assert(cwist_http3_normalize_response_header_name("Set-Cookie", h3_name, sizeof(h3_name)) == 0);
    assert(strcmp(h3_name, "set-cookie") == 0);
    assert(cwist_http3_normalize_response_header_name("Location", h3_name, sizeof(h3_name)) == 0);
    assert(strcmp(h3_name, "location") == 0);
    assert(cwist_http3_normalize_response_header_name(":bad", h3_name, sizeof(h3_name)) == -1);
    assert(cwist_http3_normalize_response_header_name("Bad Header", h3_name, sizeof(h3_name)) ==
           -1);
    assert(cwist_http3_response_header_value_is_safe("sid=gone; Path=/; Max-Age=0"));
    assert(!cwist_http3_response_header_value_is_safe("ok\r\nbad: value"));
    printf("[PASS] HTTP/3 response headers are lowercased and CRLF-safe.\n");

    /* --- Test 8: 0-RTT early data setter (opt-in, default OFF) --- */
    ctx = NULL;
    err = cwist_http3_init_context_ephemeral(&ctx);
    assert(err.error.err_i16 == 0);
    assert(ctx->early_data_enabled == 0);
    assert(ctx->early_data_guard == 0);

    cwist_http3_set_early_data(ctx, true);
    assert(ctx->early_data_enabled == 1);
    /* Guard defaults ON when early data is enabled */
    assert(ctx->early_data_guard == 1);

    cwist_http3_set_early_data_guard(ctx, 0);
    assert(ctx->early_data_guard == 0);
    cwist_http3_set_early_data_guard(ctx, 1);
    assert(ctx->early_data_guard == 1);

    cwist_http3_set_early_data(ctx, false);
    assert(ctx->early_data_enabled == 0);
    cwist_http3_destroy_context(ctx);
    printf("[PASS] HTTP/3 0-RTT early data setter and replay guard defaults.\n");

    /* Same behavior on the certificate-based init path */
    ctx = NULL;
    err = cwist_http3_init_context(&ctx, TEST_CERT, TEST_KEY);
    assert(err.error.err_i16 == 0);
    assert(ctx->early_data_enabled == 0);
    cwist_http3_set_early_data(ctx, true);
    assert(ctx->early_data_enabled == 1 && ctx->early_data_guard == 1);
    cwist_http3_destroy_context(ctx);
    printf("[PASS] HTTP/3 0-RTT setter works on certificate-based context.\n");

    /* --- Test 9: replay guard method classification --- */
    assert(cwist_http3_method_is_idempotent("GET") == 1);
    assert(cwist_http3_method_is_idempotent("HEAD") == 1);
    assert(cwist_http3_method_is_idempotent("OPTIONS") == 1);
    assert(cwist_http3_method_is_idempotent("PUT") == 1);
    assert(cwist_http3_method_is_idempotent("DELETE") == 1);
    assert(cwist_http3_method_is_idempotent("TRACE") == 1);
    assert(cwist_http3_method_is_idempotent("POST") == 0);
    assert(cwist_http3_method_is_idempotent("PATCH") == 0);
    assert(cwist_http3_method_is_idempotent("CONNECT") == 0);
    assert(cwist_http3_method_is_idempotent(NULL) == 0);
    assert(cwist_http3_method_is_idempotent("garbage") == 0);
    printf("[PASS] HTTP/3 replay guard method classification.\n");

    /* --- Test 10: hand-built header blocks on a raw connection. --- */
    socklen_t addr_len;
    ctx = NULL;
    err = cwist_http3_init_context_ephemeral(&ctx);
    assert(err.error.err_i16 == 0);
    udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(udp_fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(udp_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    addr_len = sizeof(addr);
    assert(getsockname(udp_fd, (struct sockaddr *)&addr, &addr_len) == 0);
    server_thread_args_t args10 = {.udp_fd = udp_fd, .ctx = ctx};
    assert(pthread_create(&tid, NULL, http3_server_thread, &args10) == 0);
    usleep(50000);

    static raw_rq_client_t rqc;
    raw_rq_open(&rqc, ntohs(addr.sin_port));

    /* Issue #1589: a field name must be a token (RFC 9110 section 5.1);
     * anything else makes the request malformed (RFC 9114 section 4.1.2). */
    static const char *const bad_names[] = {"a=b", "x(y", "a,b", "x\"y", "a\\b", "x{y", "a/b"};
    for (size_t i = 0; i < sizeof(bad_names) / sizeof(bad_names[0]); i++) {
        const char *fields[] = {":method", "GET", ":scheme", "https", ":path", "/",
                                ":authority", "localhost", bad_names[i], "v"};
        raw_req_t rq = {.fields = fields, .nfields = 5, .fin = 1};
        g_handler_called = 0;
        raw_rq_send(&rqc, &rq);
        assert(rq.reset && !rq.timed_out);
        assert(g_handler_called == 0);
    }
    {
        const char *fields[] = {":method", "GET", ":scheme", "https", ":path", "/",
                                ":authority", "localhost", "x-ok_name.1~", "v"};
        raw_req_t rq = {.fields = fields, .nfields = 5, .fin = 1};
        raw_rq_send(&rqc, &rq);
        assert(raw_rq_status(&rq) == 200);
    }
    printf("[PASS] HTTP/3 request field names must be tokens.\n");

    /* RFC 9114 section 4.1.2: an invalid :scheme value (not ALPHA *( ALPHA /
     * DIGIT / "+" / "-" / "." ), RFC 3986 section 3.1) makes the request
     * malformed. Ported from aioquic tests/test_h3.py
     * test_validate_request_headers. */
    static const char *const bad_schemes[] = {"", "ht tp", "1x", "h_s"};
    for (size_t i = 0; i < sizeof(bad_schemes) / sizeof(bad_schemes[0]); i++) {
        const char *fields[] = {":method", "GET", ":scheme", bad_schemes[i], ":path", "/",
                                ":authority", "localhost"};
        raw_req_t rq = {.fields = fields, .nfields = 4, .fin = 1};
        g_handler_called = 0;
        raw_rq_send(&rqc, &rq);
        assert(rq.reset && !rq.timed_out);
        assert(g_handler_called == 0);
    }
    /* te carries the "trailers" keyword, which is case-insensitive (RFC 9110
     * section 10.1.4); aioquic test_validate_request_headers. */
    {
        const char *fields[] = {":method", "GET", ":scheme", "web+x.1-a", ":path", "/",
                                ":authority", "localhost", "te", "Trailers"};
        raw_req_t rq = {.fields = fields, .nfields = 5, .fin = 1};
        raw_rq_send(&rqc, &rq);
        assert(raw_rq_status(&rq) == 200);
    }
    printf("[PASS] HTTP/3 :scheme must be a URI scheme; te: Trailers is accepted.\n");

    /* Issue #1589: a declared content-length over the cap gets 413 as soon
     * as the header block is in, without buffering the body first (no FIN
     * is sent here, so the old FIN-time check never answered). */
    {
        static char body[1024];
        memset(body, 'o', sizeof(body));
        g_handler_called = 0;
        char cl_value[32];
        snprintf(cl_value, sizeof(cl_value), "%zu", (size_t)CWIST_HTTP_MAX_BODY_SIZE + 1);
        const char *big_fields[] = {":method", "POST", ":scheme", "https", ":path", "/",
                                    ":authority", "localhost", "content-length", cl_value};
        raw_req_t big = {.fields = big_fields, .nfields = 5, .body = body, .body_len = sizeof(body)};
        raw_rq_send(&rqc, &big);
        assert(raw_rq_status(&big) == 413);
        assert(g_handler_called == 0);
    }
    printf("[PASS] HTTP/3 an over-cap content-length gets 413 before the body.\n");

    /* Issue #1579: once the server has closed a connection, sending on its
     * old pointer is refused without touching freed state (the old code
     * read the freed connection and its context). */
    {
        const char *fields[] = {":method", "GET", ":scheme", "https", ":path", "/save-conn",
                                ":authority", "localhost"};
        atomic_store(&g_saved_conn, NULL);
        raw_req_t rq = {.fields = fields, .nfields = 4, .fin = 1};
        raw_rq_send(&rqc, &rq);
        assert(raw_rq_status(&rq) == 200);
        void *gone = atomic_load(&g_saved_conn);
        assert(gone != NULL);
        lsquic_conn_abort(rqc.base.conn);
        for (int i = 0; i < 10; i++) raw_process_io(&rqc.base, 10);
        int refused = 0;
        for (int i = 0; i < 300 && !refused; i++) {
            refused = cwist_http3_send_datagram(gone, "x", 1) == -1;
            if (!refused) usleep(10000);
        }
        assert(refused);
    }
    printf("[PASS] HTTP/3 datagram send on a closed connection is refused.\n");

    raw_rq_close(&rqc);
    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    assert(pthread_join(tid, NULL) == 0);
    cwist_http3_destroy_context(ctx);
    close(udp_fd);

    /* --- Test 11 (issue #1571): requests that arrive as 0-RTT early data
     * are seen as early. lsquic reports the server handshake done as soon
     * as BoringSSL accepts early data, so the old guard (connection status
     * HSK_IN_PROGRESS) never fired and a replayable POST ran. --- */
    ctx = NULL;
    err = cwist_http3_init_context_ephemeral(&ctx);
    assert(err.error.err_i16 == 0);
    cwist_http3_set_early_data(ctx, true);
    udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(udp_fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(udp_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    addr_len = sizeof(addr);
    assert(getsockname(udp_fd, (struct sockaddr *)&addr, &addr_len) == 0);
    server_thread_args_t args11 = {.udp_fd = udp_fd, .ctx = ctx};
    assert(pthread_create(&tid, NULL, http3_server_thread, &args11) == 0);
    usleep(50000);
    {
        static raw_rq_client_t zc;
        const char *get_fields[] = {":method", "GET", ":scheme", "https", ":path", "/",
                                    ":authority", "localhost"};
        const char *post_fields[] = {":method", "POST", ":scheme", "https", ":path", "/",
                                     ":authority", "localhost"};

        /* Full handshake first, to get a session ticket. */
        g_resume_len = 0;
        raw_rq_open_ex(&zc, ntohs(addr.sin_port), NULL, 0, 1);
        raw_req_t first = {.fields = get_fields, .nfields = 4, .fin = 1};
        raw_rq_send(&zc, &first);
        assert(raw_rq_status(&first) == 200);
        for (uint64_t t0 = test_mono_ms(); g_resume_len == 0 && test_mono_ms() - t0 < 2000;)
            raw_process_io(&zc.base, 10);
        assert(g_resume_len > 0);
        raw_rq_close(&zc);

        /* Resumed: a POST in the 0-RTT flight is refused with 425, a GET
         * is served. */
        static unsigned char resume[sizeof(g_resume)];
        size_t resume_len = g_resume_len;
        memcpy(resume, g_resume, resume_len);
        raw_rq_open_ex(&zc, ntohs(addr.sin_port), resume, resume_len, 1);
        raw_req_t early_post = {.fields = post_fields, .nfields = 4, .fin = 1};
        raw_req_t early_get = {.fields = get_fields, .nfields = 4, .fin = 1};
        raw_req_t *early[] = {&early_post, &early_get};
        g_handler_called = 0;
        atomic_store(&g_last_method, -1);
        raw_rq_send_many(&zc, early, 2, 0);
        assert(raw_rq_status(&early_post) == 425);
        assert(raw_rq_status(&early_get) == 200);
        assert(atomic_load(&g_last_method) == CWIST_HTTP_GET);

        /* Once the handshake is complete the same POST is served. */
        for (int i = 0; i < 200 && lsquic_conn_status(zc.base.conn, NULL, 0) !=
                                       LSCONN_ST_CONNECTED; i++)
            raw_process_io(&zc.base, 10);
        for (int i = 0; i < 10; i++) raw_process_io(&zc.base, 10);
        raw_req_t late_post = {.fields = post_fields, .nfields = 4, .fin = 1};
        raw_rq_send(&zc, &late_post);
        assert(raw_rq_status(&late_post) == 200);
        assert(atomic_load(&g_last_method) == CWIST_HTTP_POST);
        raw_rq_close(&zc);
    }
    printf("[PASS] HTTP/3 0-RTT POST gets 425; after the handshake it is served.\n");

    /* Issue #1572: from early data only bodiless GET/HEAD/OPTIONS are
     * served, at most four per connection; PUT, DELETE and a GET with a
     * body get 425. */
    {
        static raw_rq_client_t zc;
        assert(g_resume_len > 0);
        static unsigned char resume[sizeof(g_resume)];
        size_t resume_len = g_resume_len;
        memcpy(resume, g_resume, resume_len);
        raw_rq_open_ex(&zc, ntohs(addr.sin_port), resume, resume_len, 1);
        const char *put_fields[] = {":method", "PUT", ":scheme", "https", ":path", "/",
                                    ":authority", "localhost"};
        const char *del_fields[] = {":method", "DELETE", ":scheme", "https", ":path", "/",
                                    ":authority", "localhost"};
        const char *get_fields[] = {":method", "GET", ":scheme", "https", ":path", "/",
                                    ":authority", "localhost"};
        static raw_req_t rqs[8];
        raw_req_t *ptrs[8];
        memset(rqs, 0, sizeof(rqs));
        rqs[0].fields = put_fields;
        rqs[1].fields = del_fields;
        rqs[2].fields = get_fields, rqs[2].body = "x", rqs[2].body_len = 1;
        for (int i = 3; i < 8; i++) rqs[i].fields = get_fields;
        for (int i = 0; i < 8; i++) {
            rqs[i].nfields = 4, rqs[i].fin = 1;
            ptrs[i] = &rqs[i];
        }
        raw_rq_send_many(&zc, ptrs, 8, 0);
        assert(raw_rq_status(&rqs[0]) == 425);
        assert(raw_rq_status(&rqs[1]) == 425);
        assert(raw_rq_status(&rqs[2]) == 425);
        int served = 0, refused = 0;
        for (int i = 3; i < 8; i++) {
            served += raw_rq_status(&rqs[i]) == 200;
            refused += raw_rq_status(&rqs[i]) == 425;
        }
        assert(served == 4 && refused == 1);
        raw_rq_close(&zc);
    }
    printf("[PASS] HTTP/3 0-RTT serves only bodiless safe methods, four per connection.\n");
    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    assert(pthread_join(tid, NULL) == 0);
    cwist_http3_destroy_context(ctx);
    close(udp_fd);

    /* --- Test 12 (issue #1579): datagrams sent off the engine thread. The
     * old cwist_http3_send_datagram() called into lsquic (minimum datagram
     * size, want-write, the engine's tickable queue) from the caller's
     * thread, racing the engine thread, and queued without bound. --- */
    ctx = NULL;
    err = cwist_http3_init_context_ephemeral(&ctx);
    assert(err.error.err_i16 == 0);
    cwist_http3_set_datagram_enabled(ctx, 1);
    udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(udp_fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(udp_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    addr_len = sizeof(addr);
    assert(getsockname(udp_fd, (struct sockaddr *)&addr, &addr_len) == 0);
    server_thread_args_t args12 = {.udp_fd = udp_fd, .ctx = ctx};
    assert(pthread_create(&tid, NULL, http3_server_thread, &args12) == 0);
    usleep(50000);
    {
        static raw_rq_client_t dc;
        g_raw_datagrams = 1;
        raw_rq_open(&dc, ntohs(addr.sin_port));
        g_raw_datagrams = 0;
        const char *save_fields[] = {":method", "GET", ":scheme", "https", ":path", "/save-conn",
                                     ":authority", "localhost"};
        raw_req_t save = {.fields = save_fields, .nfields = 4, .fin = 1};
        atomic_store(&g_saved_conn, NULL);
        raw_rq_send(&dc, &save);
        assert(raw_rq_status(&save) == 200);
        void *conn = atomic_load(&g_saved_conn);
        assert(conn != NULL);

        /* One datagram from this (non-engine) thread is delivered; one over
         * the peer's limit is dropped on the engine thread without taking
         * the rest of the queue with it. */
        static unsigned char oversized[65536];
        assert(cwist_http3_send_datagram(conn, oversized, sizeof(oversized)) == 0);
        assert(cwist_http3_send_datagram(conn, "off", 3) == 0);
        /* Within 2 s of wall-clock time, also under load: the loop thread
         * arms the connection as soon as the send wakes it. */
        uint64_t off_ms = raw_process_io_for(&dc.base, 2000, &dc.dgrams_off);
        assert(dc.dgrams_off == 1 && dc.dgrams_other == 0);
        assert(off_ms < 2000);
        printf("[PASS] HTTP/3 datagrams sent off the engine thread are delivered (%llu ms).\n",
               (unsigned long long)off_ms);

        /* Several threads send at once while the engine thread serves
         * requests on the same connection (run under TSan/ASan). */
        pthread_t senders[DGRAM_SENDERS];
        atomic_store(&g_sender_fail, 0);
        for (int i = 0; i < DGRAM_SENDERS; i++)
            assert(pthread_create(&senders[i], NULL, dgram_sender_thread, NULL) == 0);
        const char *get_fields[] = {":method", "GET", ":scheme", "https", ":path", "/",
                                    ":authority", "localhost"};
        for (int i = 0; i < 10; i++) {
            raw_req_t rq = {.fields = get_fields, .nfields = 4, .fin = 1};
            raw_rq_send(&dc, &rq);
            assert(raw_rq_status(&rq) == 200);
        }
        for (int i = 0; i < DGRAM_SENDERS; i++) assert(pthread_join(senders[i], NULL) == 0);
        assert(atomic_load(&g_sender_fail) == 0);
        (void)raw_process_io_for(&dc.base, 1000, NULL);
        /* Datagrams are unreliable, but on loopback most arrive. */
        assert(dc.dgrams_thr > 0 && dc.dgrams_thr <= DGRAM_SENDERS * DGRAM_PER_SENDER);
        printf("[PASS] HTTP/3 concurrent off-thread datagram sends are safe (%u/%d arrived).\n",
               dc.dgrams_thr, DGRAM_SENDERS * DGRAM_PER_SENDER);

        raw_rq_close(&dc);

        /* The queue is bounded per connection (1024 datagrams); further
         * sends fail instead of growing it. The flood runs on a fresh
         * connection: datagrams from the senders above can still be queued
         * on dc (lsquic sends them only as fast as this client acks, which
         * under load can take longer than the drain loop), and each one
         * left would take a slot. The handler runs on the engine thread,
         * so nothing drains the new connection's queue while it floods. */
        static raw_rq_client_t fc;
        g_raw_datagrams = 1;
        raw_rq_open(&fc, ntohs(addr.sin_port));
        g_raw_datagrams = 0;
        const char *flood_fields[] = {":method", "GET", ":scheme", "https", ":path",
                                      "/datagram-flood", ":authority", "localhost"};
        raw_req_t flood = {.fields = flood_fields, .nfields = 4, .fin = 1};
        atomic_store(&g_flood_ok, -1);
        raw_rq_send(&fc, &flood);
        assert(raw_rq_status(&flood) == 200);
        assert(atomic_load(&g_flood_ok) == 1024);
        printf("[PASS] HTTP/3 outgoing datagram queue is bounded.\n");

        raw_rq_close(&fc);
    }
    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    assert(pthread_join(tid, NULL) == 0);
    cwist_http3_destroy_context(ctx);
    close(udp_fd);

#if defined(CWIST_WEBTRANSPORT_SERVER) && defined(CWIST_HAVE_LSQUIC_WT)
    /* --- Test 13 (issue #1544): the session-API WebTransport backend
     * accepts an extended CONNECT on its header block. A WebTransport
     * client never sends FIN on the CONNECT stream while the session lives;
     * the server used to wait for one and never answered. --- */
    ctx = NULL;
    err = cwist_http3_init_context_ephemeral(&ctx);
    assert(err.error.err_i16 == 0);
    cwist_http3_set_webtransport_handler(ctx, http3_test_wt_handler);
    udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(udp_fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(udp_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    addr_len = sizeof(addr);
    assert(getsockname(udp_fd, (struct sockaddr *)&addr, &addr_len) == 0);
    server_thread_args_t args13 = {.udp_fd = udp_fd, .ctx = ctx};
    assert(pthread_create(&tid, NULL, http3_server_thread, &args13) == 0);
    usleep(50000);
    {
        static raw_rq_client_t wc;
        g_raw_webtransport = 1;
        raw_rq_open(&wc, ntohs(addr.sin_port));
        g_raw_webtransport = 0;
        const char *fields[] = {":method", "CONNECT", ":protocol", "webtransport",
                                ":scheme", "https", ":path", "/wt",
                                ":authority", "localhost"};
        static raw_req_t rq;
        memset(&rq, 0, sizeof(rq));
        rq.fields = fields, rq.nfields = 5, rq.fin = 0;
        atomic_store(&g_wt_sessions, 0);
        raw_rq_send(&wc, &rq);
        assert(raw_rq_status(&rq) == 200);
        assert(atomic_load(&g_wt_sessions) == 1);
        printf("[PASS] HTTP/3 WebTransport session accepted without FIN on CONNECT.\n");
        raw_rq_close(&wc);
    }
    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    assert(pthread_join(tid, NULL) == 0);
    cwist_http3_destroy_context(ctx);
    close(udp_fd);
#endif

    printf("All HTTP/3 infrastructure tests passed!\n");
    lsquic_global_cleanup();
    return 0;
}
