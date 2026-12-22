#include <cwist/net/http/http3.h>
#include <cwist/net/http/http3_client.h>
#include <cwist/sys/err/cwist_err.h>
#include <cwist/core/seq/seq.h>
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
#include "../src/net/http/http3_global.h"

#define TEST_CERT "example/othello-web/server.crt"
#define TEST_KEY "example/othello-web/server.key"

int cwist_http3_normalize_response_header_name(const char *name, char *out, size_t out_len);
int cwist_http3_response_header_value_is_safe(const char *value);
int cwist_http3_method_is_idempotent(const char *method_str);

static _Atomic int g_handler_called = 0; /* set on the server thread */
static char g_large_response[CWIST_HTTP_MAX_BODY_SIZE + 1];
static unsigned char g_oversized_dgram[65536];
static _Atomic int g_server_oversized_dgram_result = -2;
static _Atomic int g_server_datagram_result = -2;
static _Atomic size_t g_server_datagram_len;
static _Atomic(void *) g_saved_conn;
static _Atomic int g_flood_ok = -1;
static unsigned char g_server_datagram[8];
/* Issue #1538: the server context, read by the handler on the engine thread. */
static cwist_http3_context *g_server_ctx = NULL;
static _Atomic int g_hsets_live = -1;
static _Atomic int g_last_method = -1;
static _Atomic size_t g_last_body_len = 0;

static void http3_test_datagram(const void *data, size_t len, void *user_ctx) {
    (void)user_ctx;
    assert(len <= sizeof(g_server_datagram));
    memcpy(g_server_datagram, data, len);
    atomic_store(&g_server_datagram_len, len);
}

static void http3_test_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    if (user_ctx) atomic_fetch_add((_Atomic int *)user_ctx, 1);
    g_handler_called = 1;
    atomic_store(&g_last_method, (int)req->method);
    atomic_store(&g_last_body_len, req->body ? req->body->size : 0);
    cwist_sstring *peer_ip = cwist_http_request_client_ip(req);
    assert(peer_ip && (strcmp(peer_ip->data, "127.0.0.1") == 0 ||
                       strcmp(peer_ip->data, "::1") == 0));
    cwist_sstring_destroy(peer_ip);
    if (req->path && strcmp(req->path->data, "/hset-probe") == 0 && g_server_ctx) {
        /* Every earlier request has finished and this one's header set was
         * consumed before dispatch, so none may still be tracked. */
        atomic_store(&g_hsets_live, g_server_ctx->hsets != NULL);
    }
    if (req->path && (strcmp(req->path->data, "/many-headers") == 0 ||
                      strcmp(req->path->data, "/big-headers") == 0)) {
        /* Issue #1546: more fields (300) or more bytes (40 KB) than the
         * 256-field / 32 KiB stack block holds, a long name and an HTAB
         * inside a value must all reach the client. */
        bool big = strcmp(req->path->data, "/big-headers") == 0;
        static char value[1001];
        memset(value, 'v', sizeof(value) - 1);
        for (int i = 0; i < (big ? 40 : 300); i++) {
            char name[32];
            snprintf(name, sizeof(name), "X-Many-%d", i);
            cwist_http_header_add(&res->headers, name, big ? value : value + 980);
        }
        static char long_name[301];
        memset(long_name, 'l', sizeof(long_name) - 1);
        cwist_http_header_add(&res->headers, long_name, "long");
        cwist_http_header_add(&res->headers, "X-Tab", "a\tb");
        cwist_sstring_assign(res->body, "many");
    }
    if (req->path && strcmp(req->path->data, "/over-limit") == 0) {
        cwist_http_response_set_body_ptr(res, g_large_response, sizeof(g_large_response));
    }
    if (req->path && req->private_data && strcmp(req->path->data, "/datagram-limit") == 0) {
        lsquic_conn_t *conn = lsquic_stream_conn((lsquic_stream_t *)req->private_data);
        g_server_oversized_dgram_result =
            cwist_http3_send_datagram(conn, g_oversized_dgram, sizeof(g_oversized_dgram));
    }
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
    if (req->path && req->private_data && strcmp(req->path->data, "/datagram-reply") == 0) {
        lsquic_conn_t *conn = lsquic_stream_conn((lsquic_stream_t *)req->private_data);
        g_server_datagram_result = cwist_http3_send_datagram(conn, "pong", 4);
    }
    /* Issue #521 regressions: abort the response stream before any headers,
     * or after headers but before end-of-stream. */
    if (req->path && req->private_data &&
        (strcmp(req->path->data, "/abort") == 0 ||
         strcmp(req->path->data, "/abort-headers") == 0)) {
        lsquic_stream_t *stream = (lsquic_stream_t *)req->private_data;
        if (strcmp(req->path->data, "/abort-headers") == 0) {
            struct lsxpack_header hdr_arr[1];
            char hbuf[64];
            h3_hdr_out hdrs = {.arr = hdr_arr, .max = 1, .buf = hbuf, .cap = sizeof(hbuf)};
            h3_hdr_out_add_str(&hdrs, ":status", "200");
            lsquic_http_headers_t headers = {.count = 1, .headers = hdr_arr};
            if (lsquic_stream_send_headers(stream, &headers, 0) == 0) lsquic_stream_flush(stream);
        }
        lsquic_conn_abort(lsquic_stream_conn(stream));
    }
}

typedef struct {
    int udp_fd;
    cwist_http3_context *ctx;
    void *user_ctx;
} server_thread_args_t;

/* --- Minimal raw-lsquic client -----------------------------------------
 * Used by Test 12 to exercise a peer-initiated CONNECTION_CLOSE.  The
 * high-level cwist client has no connection-close API (its engine destroy
 * drops connections silently), so drive lsquic directly: complete the
 * handshake, then lsquic_conn_abort().  The pinned lsquic turns the abort
 * into a transport-level CONNECTION_CLOSE (NO_ERROR, "user aborted
 * connection"), which the server records on its context.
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

static lsquic_conn_ctx_t *raw_on_new_conn(void *stream_if_ctx, lsquic_conn_t *conn) {
    (void)conn;
    return (lsquic_conn_ctx_t *)stream_if_ctx;
}

static void raw_on_conn_closed(lsquic_conn_t *conn) {
    raw_h3_client_t *cl = (raw_h3_client_t *)lsquic_conn_get_ctx(conn);
    if (cl) cl->conn_closed = 1;
}

static lsquic_stream_ctx_t *raw_on_new_stream(void *stream_if_ctx, lsquic_stream_t *stream) {
    (void)stream_if_ctx;
    lsquic_stream_wantread(stream, 1);
    return NULL;
}

static void raw_on_read(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    (void)st_h;
    lsquic_stream_wantread(stream, 0);
}

static void raw_on_write(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    (void)stream;
    (void)st_h;
}

static void raw_on_close(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    (void)stream;
    (void)st_h;
}

static const struct lsquic_stream_if raw_stream_if = {
    .on_new_conn = raw_on_new_conn,
    .on_conn_closed = raw_on_conn_closed,
    .on_new_stream = raw_on_new_stream,
    .on_read = raw_on_read,
    .on_write = raw_on_write,
    .on_close = raw_on_close,
};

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
} raw_rq_client_t;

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

static const struct lsquic_stream_if rq_stream_if = {
    .on_new_conn = rq_on_new_conn,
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

static void raw_rq_open_ex(raw_rq_client_t *cl, uint16_t port, int webtransport,
                           const unsigned char *resume, size_t resume_len, int zero_rtt);

/* Connect a raw client to 127.0.0.1:@p port and finish the handshake. */
static void raw_rq_open(raw_rq_client_t *cl, uint16_t port, int webtransport) {
    raw_rq_open_ex(cl, port, webtransport, NULL, 0, 0);
}

/* As raw_rq_open(); with @p zero_rtt the client uses lsquic's own SSL_CTX
 * (to receive session resumption info), resumes from @p resume when given,
 * and returns right after connecting so that requests go out as 0-RTT. */
static void raw_rq_open_ex(raw_rq_client_t *cl, uint16_t port, int webtransport,
                           const unsigned char *resume, size_t resume_len, int zero_rtt) {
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
#ifdef CWIST_HAVE_LSQUIC_WT
    if (webtransport) {
        settings.es_webtransport = 1;
        settings.es_max_webtransport_sessions = 1;
        settings.es_http_datagrams = 1;
        settings.es_datagrams = 1;
        settings.es_reset_stream_at = 1;
    }
#else
    (void)webtransport;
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

typedef struct {
    struct sockaddr_in target;
    _Atomic int stop;
} udp_flood_args_t;

static void *udp_flood_thread(void *arg) {
    udp_flood_args_t *f = (udp_flood_args_t *)arg;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return NULL;
    unsigned char junk[64];
    memset(junk, 0xA5, sizeof(junk));
    while (!atomic_load_explicit(&f->stop, memory_order_acquire)) {
        for (int i = 0; i < 64; i++) {
            (void)sendto(fd, junk, sizeof(junk), 0, (struct sockaddr *)&f->target,
                         sizeof(f->target));
        }
        usleep(100);
    }
    close(fd);
    return NULL;
}

static void *http3_server_thread(void *arg) {
    server_thread_args_t *args = (server_thread_args_t *)arg;
    cwist_http3_server_loop(args->udp_fd, args->ctx, http3_test_handler, args->user_ctx);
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

    /* Connection migration is on by default and can be turned off
     * (issue #1547: an explicit 0 used to be ignored). */
    struct lsquic_engine_settings es;
    assert(ctx->allow_migration == 1);
    cwist_http3_internal_engine_settings(ctx, &es);
    assert(es.es_allow_migration == 1);
    ctx->allow_migration = 0;
    cwist_http3_internal_engine_settings(ctx, &es);
    assert(es.es_allow_migration == 0);
    printf("[PASS] HTTP/3 connection migration defaults.\n");

    /* Issue #1547: millisecond knobs round up to lsquic's whole seconds
     * (500 ms used to become 0, which lsquic reads as "no idle timeout"),
     * the idle timeout is capped at lsquic's 600 s maximum, and <= 0 keeps
     * lsquic's default. Every result must pass lsquic's own check. */
    struct lsquic_engine_settings defaults;
    lsquic_engine_init_settings(&defaults, LSENG_HTTP_SERVER);
    static const struct {
        int ms;
        unsigned idle_s, other_s; /* expected idle; ping and no-progress */
    } to_cases[] = {
        {500, 1, 1}, {1000, 1, 1}, {1001, 2, 2}, {45000, 45, 45}, {700000, 600, 700},
    };
    char es_err[256];
    for (size_t i = 0; i < sizeof(to_cases) / sizeof(to_cases[0]); i++) {
        cwist_http3_set_idle_timeout(ctx, to_cases[i].ms);
        cwist_http3_set_ping_period(ctx, to_cases[i].ms);
        cwist_http3_set_noprogress_timeout(ctx, to_cases[i].ms);
        cwist_http3_internal_engine_settings(ctx, &es);
        assert(es.es_idle_timeout == to_cases[i].idle_s);
        assert(es.es_ping_period == to_cases[i].other_s);
        assert(es.es_noprogress_timeout == to_cases[i].other_s);
        assert(lsquic_engine_check_settings(&es, LSENG_HTTP_SERVER, es_err, sizeof(es_err)) == 0);
    }
    cwist_http3_set_idle_timeout(ctx, 0);
    cwist_http3_set_ping_period(ctx, -5);
    cwist_http3_set_noprogress_timeout(ctx, 0);
    cwist_http3_internal_engine_settings(ctx, &es);
    assert(es.es_idle_timeout == defaults.es_idle_timeout && es.es_idle_timeout > 0);
    assert(es.es_ping_period == defaults.es_ping_period);
    assert(es.es_noprogress_timeout == defaults.es_noprogress_timeout);
    cwist_http3_destroy_context(ctx);
    printf("[PASS] HTTP/3 timeout setters round up and keep lsquic limits.\n");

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
    assert(cwist_http3_response_header_value_is_safe("a\tb")); /* RFC 9110 section 5.5 */
    assert(!cwist_http3_response_header_value_is_safe("a\x01b"));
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

    /* --- Test 10: RFC 9114 Section 4.3.1 pseudo-header validation over the
     * wire: a well-formed request is dispatched, an unknown pseudo-header is
     * rejected with 400 and never reaches the handler. --- */
    ctx = NULL;
    err = cwist_http3_init_context_ephemeral(&ctx);
    assert(err.error.err_i16 == 0);

    udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(udp_fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(0);
    assert(bind(udp_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t addr_len = sizeof(addr);
    assert(getsockname(udp_fd, (struct sockaddr *)&addr, &addr_len) == 0);

    cwist_http3_set_datagram_enabled(ctx, 1);
    cwist_http3_set_datagram_callback(ctx, http3_test_datagram, NULL);
    server_thread_args_t args10 = {.udp_fd = udp_fd, .ctx = ctx};
    rc = pthread_create(&tid, NULL, http3_server_thread, &args10);
    assert(rc == 0);
    usleep(50000);

    cwist_http3_client *client = cwist_http3_client_create();
    assert(client != NULL);
    cwist_http3_client_enable_datagrams(client, 1);
    assert(cwist_http3_client_set_server(client, "127.0.0.1", ntohs(addr.sin_port)) == 0);
    cwist_http3_client_set_timeout_ms(client, 10000);
    cwist_http3_client_set_conn_timeout_ms(client, 10000);

    /* Verification is on by default: the ephemeral self-signed certificate
     * must fail the handshake, and the failure must surface as a request
     * error, not a crash or a fake response. */
    g_handler_called = 0;
    cwist_http_response *res = NULL;
    err = cwist_http3_client_request(client, "/", CWIST_HTTP_GET, NULL, NULL, 0, &res);
    assert(err.error.err_i16 != 0);
    assert(res == NULL);
    assert(g_handler_called == 0);
    printf("[PASS] HTTP/3 self-signed server rejected by default verify.\n");

    /* Explicit opt-out for the self-signed development certificate. */
    cwist_http3_client_set_insecure(client, 1);

    /* Well-formed request: handler runs, 200 comes back. */
    g_handler_called = 0;
    res = NULL;
    err = cwist_http3_client_request(client, "/", CWIST_HTTP_GET, NULL, NULL, 0, &res);
    assert(err.error.err_i16 == 0);
    assert(res != NULL);
    assert(g_handler_called == 1);
    assert(res->status_code == 200);
    cwist_http_response_destroy(res);
    printf("[PASS] HTTP/3 well-formed request is dispatched (200).\n");

    atomic_store(&g_server_datagram_len, 0);
    assert(cwist_http3_client_send_datagram(client, "ping", 4) == 0);
    for (int i = 0; i < 20 && atomic_load(&g_server_datagram_len) == 0; i++) {
        res = NULL;
        err = cwist_http3_client_request(client, "/", CWIST_HTTP_GET, NULL, NULL, 0, &res);
        assert(err.error.err_i16 == 0 && res != NULL);
        cwist_http_response_destroy(res);
    }
    assert(atomic_load(&g_server_datagram_len) == 4);
    assert(memcmp(g_server_datagram, "ping", 4) == 0);

    res = NULL;
    err =
        cwist_http3_client_request(client, "/datagram-reply", CWIST_HTTP_GET, NULL, NULL, 0, &res);
    assert(err.error.err_i16 == 0 && res != NULL);
    cwist_http_response_destroy(res);
    assert(g_server_datagram_result == 0);
    char pong[4];
    ssize_t pong_len = -1;
    for (int i = 0; i < 20 && pong_len != 4; i++) {
        pong_len = cwist_http3_client_recv_datagram(client, pong, sizeof(pong));
        if (pong_len == 4) break;
        assert(pong_len == -1 && errno == EAGAIN);
        res = NULL;
        err = cwist_http3_client_request(client, "/", CWIST_HTTP_GET, NULL, NULL, 0, &res);
        assert(err.error.err_i16 == 0 && res != NULL);
        cwist_http_response_destroy(res);
    }
    assert(pong_len == 4 && memcmp(pong, "pong", 4) == 0);
    printf("[PASS] HTTP/3 datagrams negotiated and exchanged in both directions.\n");

    /* Issue #1579: a datagram sent from a thread other than the engine
     * thread is queued there and still delivered. */
    res = NULL;
    err = cwist_http3_client_request(client, "/save-conn", CWIST_HTTP_GET, NULL, NULL, 0, &res);
    assert(err.error.err_i16 == 0 && res != NULL);
    cwist_http_response_destroy(res);
    assert(atomic_load(&g_saved_conn) != NULL);
    assert(cwist_http3_send_datagram(atomic_load(&g_saved_conn), "off", 3) == 0);
    pong_len = -1;
    for (int i = 0; i < 20 && pong_len != 3; i++) {
        pong_len = cwist_http3_client_recv_datagram(client, pong, sizeof(pong));
        if (pong_len == 3) break;
        assert(pong_len == -1 && errno == EAGAIN);
        res = NULL;
        err = cwist_http3_client_request(client, "/", CWIST_HTTP_GET, NULL, NULL, 0, &res);
        assert(err.error.err_i16 == 0 && res != NULL);
        cwist_http_response_destroy(res);
    }
    assert(pong_len == 3 && memcmp(pong, "off", 3) == 0);
    printf("[PASS] HTTP/3 datagrams sent off the engine thread are delivered.\n");

    /* Issue #1579: the outgoing datagram queue is bounded per connection
     * (1024 datagrams); further sends fail instead of growing it. */
    res = NULL;
    err = cwist_http3_client_request(client, "/datagram-flood", CWIST_HTTP_GET, NULL, NULL, 0,
                                     &res);
    assert(err.error.err_i16 == 0 && res != NULL);
    cwist_http_response_destroy(res);
    assert(atomic_load(&g_flood_ok) == 1024);
    for (int i = 0; i < 2000; i++) {
        if (cwist_http3_client_recv_datagram(client, pong, sizeof(pong)) < 0) break;
    }
    printf("[PASS] HTTP/3 outgoing datagram queue is bounded.\n");

    cwist_http3_client_enable_datagrams(client, 1);
    assert(cwist_http3_client_send_datagram(client, g_oversized_dgram, sizeof(g_oversized_dgram)) ==
           -1);
    res = NULL;
    err =
        cwist_http3_client_request(client, "/datagram-limit", CWIST_HTTP_GET, NULL, NULL, 0, &res);
    assert(err.error.err_i16 == 0 && res != NULL);
    assert(res->status_code == 200);
    assert(g_server_oversized_dgram_result == -1);
    cwist_http_response_destroy(res);
    printf("[PASS] HTTP/3 client and server reject oversized outgoing datagrams.\n");

    res = NULL;
    err = cwist_http3_client_request(client, "/over-limit", CWIST_HTTP_GET, NULL, NULL, 0, &res);
    assert(err.error.err_i16 != 0);
    assert(res == NULL);
    printf("[PASS] HTTP/3 client rejects a response above the body limit.\n");

    /* Unknown pseudo-header: rejected by cwist_http_header_add() AND by the
     * HTTP/3 client if passed in a manually constructed header node. */
    g_handler_called = 0;
    cwist_http_header_node *hdrs = NULL;
    cwist_error_t bad_hdr_err = cwist_http_header_add(&hdrs, ":bogus", "1");
    assert(!cwist_error_is_ok(&bad_hdr_err));
    cwist_error_dispose(&bad_hdr_err);
    assert(hdrs == NULL);
    cwist_sstring *bogus_k = cwist_sstring_create();
    cwist_sstring *bogus_v = cwist_sstring_create();
    assert(bogus_k && bogus_v);
    cwist_sstring_assign(bogus_k, ":bogus");
    cwist_sstring_assign(bogus_v, "1");
    cwist_http_header_node bogus_node = {.key = bogus_k, .value = bogus_v, .next = NULL};
    res = NULL;
    err = cwist_http3_client_request(client, "/", CWIST_HTTP_GET, &bogus_node, NULL, 0, &res);
    cwist_sstring_destroy(bogus_k);
    cwist_sstring_destroy(bogus_v);
    assert(err.error.err_i16 != 0);
    assert(res == NULL);
    assert(g_handler_called == 0);
    printf("[PASS] HTTP/3 client rejects an unknown pseudo-header before sending.\n");

    /* Plain CONNECT carrying :scheme/:path is malformed (RFC 9114 4.3.1):
     * the client always sends :scheme and :path, so this must be rejected.
     * A malformed request is a stream error of type H3_MESSAGE_ERROR
     * (Section 4.1.2): the server resets the stream and sends no response. */
    g_handler_called = 0;
    res = NULL;
    err = cwist_http3_client_request(client, "/", CWIST_HTTP_CONNECT, NULL, NULL, 0, &res);
    assert(err.error.err_i16 != 0);
    assert(res == NULL);
    assert(g_handler_called == 0);
    printf("[PASS] HTTP/3 CONNECT with :scheme/:path reset with H3_MESSAGE_ERROR.\n");

    static const struct {
        const char *name;
        const char *value;
        const char *body;
        bool valid;
    } request_cases[] = {
        {"content-length", "-1", NULL, false},
        {"content-length", "18446744073709551616", NULL, false},
        {"connection", "close", NULL, false},
        {"upgrade", "websocket", NULL, false},
        {"te", "gzip", NULL, false},
        {"content-length", "0", "x", false},
        {"Connection", "close", NULL, false},
        {"X-Uppercase", "value", NULL, true},
        {"Content-Type", "text/plain", NULL, true},
        {"Authorization", "Bearer tok", NULL, true},
        {"te", "trailers", NULL, true},
        {"content-length", "1", "x", true},
    };
    for (size_t i = 0; i < sizeof(request_cases) / sizeof(request_cases[0]); i++) {
        g_handler_called = 0;
        hdrs = NULL;
        cwist_http_header_add(&hdrs, request_cases[i].name, request_cases[i].value);
        res = NULL;
        size_t body_len = request_cases[i].body ? strlen(request_cases[i].body) : 0;
        err = cwist_http3_client_request(client, "/", CWIST_HTTP_POST, hdrs, request_cases[i].body,
                                         body_len, &res);
        cwist_http_header_free_all(hdrs);
        if (request_cases[i].valid) {
            assert(err.error.err_i16 == 0);
            assert(res != NULL && res->status_code == CWIST_HTTP_OK);
            assert(g_handler_called == 1);
        } else {
            /* Reset with H3_MESSAGE_ERROR: no response (RFC 9114 4.1.2). */
            assert(err.error.err_i16 != 0 && res == NULL);
            assert(g_handler_called == 0);
        }
        if (res) cwist_http_response_destroy(res);
    }
    printf("[PASS] HTTP/3 field validation and Content-Length enforcement.\n");

    for (int matching = 1; matching >= 0; matching--) {
        g_handler_called = 0;
        hdrs = NULL;
        cwist_http_header_add(&hdrs, "content-length", "0");
        cwist_http_header_add(&hdrs, "content-length", matching ? "0" : "1");
        res = NULL;
        err = cwist_http3_client_request(client, "/", CWIST_HTTP_POST, hdrs, NULL, 0, &res);
        cwist_http_header_free_all(hdrs);
        if (matching) {
            assert((err.error.err_i16 == 0 && res &&
                    (res->status_code == CWIST_HTTP_OK || res->status_code == CWIST_HTTP_BAD_REQUEST)) ||
                   (err.error.err_i16 != 0 && res == NULL));
            assert(g_handler_called == 0 || g_handler_called == 1);
        } else {
            assert(err.error.err_i16 != 0 && res == NULL);
            assert(g_handler_called == 0);
        }
        if (res) cwist_http_response_destroy(res);
    }
    printf("[PASS] HTTP/3 duplicate Content-Length consistency checks.\n");

    /* Issue #1538: header sets taken with lsquic_stream_get_hset() are freed
     * once copied into the request, not kept until context destroy. */
    g_server_ctx = ctx;
    for (int i = 0; i < 8; i++) {
        res = NULL;
        err = cwist_http3_client_request(client, "/", CWIST_HTTP_GET, NULL, NULL, 0, &res);
        assert(err.error.err_i16 == 0 && res != NULL);
        cwist_http_response_destroy(res);
    }
    res = NULL;
    err = cwist_http3_client_request(client, "/hset-probe", CWIST_HTTP_GET, NULL, NULL, 0, &res);
    assert(err.error.err_i16 == 0 && res != NULL && res->status_code == 200);
    cwist_http_response_destroy(res);
    assert(atomic_load(&g_hsets_live) == 0);
    g_server_ctx = NULL;
    printf("[PASS] HTTP/3 request header sets are freed after use.\n");

    cwist_http3_client_destroy(client);
    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    rc = pthread_join(tid, NULL);
    assert(rc == 0);
    cwist_http3_destroy_context(ctx);
    close(udp_fd);

    /* --- Test 11: certificate verification succeeds when the self-signed
     * server certificate (CA:TRUE) is loaded as the trust anchor. --- */
    ctx = NULL;
    err = cwist_http3_init_context(&ctx, TEST_CERT, TEST_KEY);
    assert(err.error.err_i16 == 0);

    struct sockaddr_in6 addr6;
    udp_fd = socket(AF_INET6, SOCK_DGRAM, 0);
    assert(udp_fd >= 0);
    memset(&addr6, 0, sizeof(addr6));
    addr6.sin6_family = AF_INET6;
    addr6.sin6_addr = in6addr_any;
    addr6.sin6_port = htons(0);
    assert(bind(udp_fd, (struct sockaddr *)&addr6, sizeof(addr6)) == 0);
    addr_len = sizeof(addr6);
    assert(getsockname(udp_fd, (struct sockaddr *)&addr6, &addr_len) == 0);

    server_thread_args_t args11 = {.udp_fd = udp_fd, .ctx = ctx};
    rc = pthread_create(&tid, NULL, http3_server_thread, &args11);
    assert(rc == 0);
    usleep(50000);

    client = cwist_http3_client_create();
    assert(client != NULL);
    /* TEST_CERT is issued for DNS:localhost (not 127.0.0.1). Even with
     * TEST_CERT in the CA bundle, connecting via IP 127.0.0.1 must fail
     * hostname/IP verification (#1910). */
    assert(cwist_http3_client_set_ca_bundle(client, TEST_CERT) == 0);
    assert(cwist_http3_client_set_server(client, "127.0.0.1", ntohs(addr6.sin6_port)) == 0);
    cwist_http3_client_set_timeout_ms(client, 5000);
    cwist_http3_client_set_conn_timeout_ms(client, 3000);

    g_handler_called = 0;
    res = NULL;
    err = cwist_http3_client_request(client, "/", CWIST_HTTP_GET, NULL, NULL, 0, &res);
    assert(err.error.err_i16 != 0);
    assert(res == NULL);
    assert(g_handler_called == 0);
    printf("[PASS] HTTP/3 verify rejects trusted cert with mismatched IP/hostname (#1910).\n");

    /* Switching the same client to matching hostname "localhost" must succeed. */
    assert(cwist_http3_client_set_server(client, "localhost", ntohs(addr6.sin6_port)) == 0);
    cwist_http3_client_set_timeout_ms(client, 10000);
    cwist_http3_client_set_conn_timeout_ms(client, 10000);

    g_handler_called = 0;
    res = NULL;
    err = cwist_http3_client_request(client, "/", CWIST_HTTP_GET, NULL, NULL, 0, &res);
    assert(err.error.err_i16 == 0);
    assert(res != NULL);
    assert(res->status_code == 200);
    assert(g_handler_called == 1);
    cwist_http_response_destroy(res);
    printf("[PASS] HTTP/3 verify succeeds with CA bundle for matching hostname.\n");

    /* Switching back to mismatched IP "127.0.0.1" must fail again (no stale host state). */
    assert(cwist_http3_client_set_server(client, "127.0.0.1", ntohs(addr6.sin6_port)) == 0);
    cwist_http3_client_set_conn_timeout_ms(client, 3000);
    res = NULL;
    err = cwist_http3_client_request(client, "/", CWIST_HTTP_GET, NULL, NULL, 0, &res);
    assert(err.error.err_i16 != 0);
    assert(res == NULL);
    printf("[PASS] HTTP/3 verify re-rejects mismatched IP after server switch (#1910).\n");

    cwist_http3_client_destroy(client);
    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    rc = pthread_join(tid, NULL);
    assert(rc == 0);
    cwist_http3_destroy_context(ctx);
    close(udp_fd);

    /* --- Test 12: a peer-initiated CONNECTION_CLOSE is recorded on the
     * context.  The high-level client cannot close a connection (engine
     * destroy is silent), so use the raw lsquic client above: complete the
     * handshake, then abort.  The pinned lsquic notifies the peer with a
     * transport-level CONNECTION_CLOSE (NO_ERROR, "user aborted
     * connection"); the server must record it and expose it via
     * cwist_http3_last_close_error(). --- */
    ctx = NULL;
    err = cwist_http3_init_context_ephemeral(&ctx);
    assert(err.error.err_i16 == 0);

    udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(udp_fd >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(0);
    assert(bind(udp_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    addr_len = sizeof(addr);
    assert(getsockname(udp_fd, (struct sockaddr *)&addr, &addr_len) == 0);

    server_thread_args_t args12 = {.udp_fd = udp_fd, .ctx = ctx};
    rc = pthread_create(&tid, NULL, http3_server_thread, &args12);
    assert(rc == 0);
    usleep(50000);

    /* No close frame received yet. */
    bool close_app = true;
    uint64_t close_code = UINT64_MAX;
    char close_reason[256];
    assert(cwist_http3_last_close_error(ctx, &close_app, &close_code, close_reason,
                                        sizeof(close_reason)) == -1);

    /* Raw client: connect and wait for the handshake to complete. */
    raw_h3_client_t raw = {0};
    raw.udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(raw.udp_fd >= 0);
    struct sockaddr_in raw_local = {0};
    raw_local.sin_family = AF_INET;
    raw_local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    raw_local.sin_port = htons(0);
    assert(bind(raw.udp_fd, (struct sockaddr *)&raw_local, sizeof(raw_local)) == 0);
    raw.local_addr_len = sizeof(raw.local_addr);
    assert(getsockname(raw.udp_fd, (struct sockaddr *)&raw.local_addr, &raw.local_addr_len) == 0);

    raw.ssl_ctx = SSL_CTX_new(TLS_method());
    assert(raw.ssl_ctx != NULL);
    SSL_CTX_set_min_proto_version(raw.ssl_ctx, TLS1_3_VERSION);
    SSL_CTX_set_max_proto_version(raw.ssl_ctx, TLS1_3_VERSION);
    /* No verification: the server uses an ephemeral self-signed cert. */

    struct lsquic_engine_settings raw_settings;
    lsquic_engine_init_settings(&raw_settings, LSENG_HTTP);
    raw_settings.es_versions = (1 << LSQVER_I001) | (1 << LSQVER_I002);

    struct lsquic_engine_api raw_api = {
        .ea_stream_if = &raw_stream_if,
        .ea_stream_if_ctx = &raw,
        .ea_packets_out = raw_packets_out,
        .ea_packets_out_ctx = &raw,
        .ea_get_ssl_ctx = raw_get_ssl_ctx,
        .ea_settings = &raw_settings,
        .ea_alpn = "h3",
    };
    raw.engine = lsquic_engine_new(LSENG_HTTP, &raw_api);
    assert(raw.engine != NULL);

    raw.conn = lsquic_engine_connect(raw.engine, N_LSQVER, (struct sockaddr *)&raw.local_addr,
                                     (struct sockaddr *)&addr, &raw, NULL, "localhost", 0, NULL, 0,
                                     NULL, 0);
    assert(raw.conn != NULL);

    int hsk_ok = 0;
    for (int i = 0; i < 200 && !hsk_ok; ++i) {
        raw_process_io(&raw, 50);
        if (!raw.conn_closed && lsquic_conn_status(raw.conn, NULL, 0) == LSCONN_ST_CONNECTED)
            hsk_ok = 1;
    }
    assert(hsk_ok);
    printf("[PASS] HTTP/3 raw client handshake completed.\n");

    /* Let the server promote its mini connection to a full one. */
    usleep(200000);

    /* Abort: the pinned lsquic notifies the peer with CONNECTION_CLOSE. */
    lsquic_conn_abort(raw.conn);
    for (int i = 0; i < 20; ++i) raw_process_io(&raw, 25);

    lsquic_engine_destroy(raw.engine);
    SSL_CTX_free(raw.ssl_ctx);
    close(raw.udp_fd);

    /* The close frame is recorded on the engine thread; poll briefly. */
    int close_rc = -1;
    for (int i = 0; i < 60 && close_rc != 0; ++i) {
        close_rc = cwist_http3_last_close_error(ctx, &close_app, &close_code, close_reason,
                                                sizeof(close_reason));
        if (close_rc != 0) usleep(50000);
    }
    assert(close_rc == 0);
    assert(close_app == false); /* transport-level close (0x1C), not H3 */
    assert(close_code == 0);    /* TEC_NO_ERROR pinned by lsquic abort path */
    printf("[PASS] HTTP/3 peer CONNECTION_CLOSE recorded (transport, code=0, reason=\"%s\").\n",
           close_reason);

    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    rc = pthread_join(tid, NULL);
    assert(rc == 0);
    cwist_http3_destroy_context(ctx);
    close(udp_fd);

    /* --- Test 13: early stream close never yields success + NULL response
     * (issue #521).  The server handler aborts the stream before response
     * headers, then after headers but before end-of-stream; both must
     * surface as errors.  A normal response still succeeds. --- */
    ctx = NULL;
    err = cwist_http3_init_context(&ctx, TEST_CERT, TEST_KEY);
    assert(err.error.err_i16 == 0);

    udp_fd = socket(AF_INET6, SOCK_DGRAM, 0);
    assert(udp_fd >= 0);
    memset(&addr6, 0, sizeof(addr6));
    addr6.sin6_family = AF_INET6;
    addr6.sin6_addr = in6addr_any;
    addr6.sin6_port = htons(0);
    assert(bind(udp_fd, (struct sockaddr *)&addr6, sizeof(addr6)) == 0);
    addr_len = sizeof(addr6);
    assert(getsockname(udp_fd, (struct sockaddr *)&addr6, &addr_len) == 0);

    server_thread_args_t args13 = {.udp_fd = udp_fd, .ctx = ctx};
    rc = pthread_create(&tid, NULL, http3_server_thread, &args13);
    assert(rc == 0);
    usleep(50000);

    client = cwist_http3_client_create();
    assert(client != NULL);
    assert(cwist_http3_client_set_server(client, "localhost", ntohs(addr6.sin6_port)) == 0);
    assert(cwist_http3_client_set_ca_bundle(client, TEST_CERT) == 0);
    cwist_http3_client_set_timeout_ms(client, 5000);
    cwist_http3_client_set_conn_timeout_ms(client, 5000);
    cwist_http3_client_set_max_retries(client, 0);

    static const char *paths13[] = {"/abort", "/abort-headers", "/"};
    for (int i = 0; i < 3; ++i) {
        res = NULL;
        err = cwist_http3_client_request(client, paths13[i], CWIST_HTTP_GET, NULL, NULL, 0, &res);
        if (i < 2) {
            assert(err.error.err_i16 != 0);
            assert(res == NULL);
            printf("[PASS] HTTP/3 early close (%s) returns error, NULL response.\n", paths13[i]);
        } else {
            assert(err.error.err_i16 == 0);
            assert(res != NULL);
            assert(res->status_code == 200);
            cwist_http_response_destroy(res);
            printf("[PASS] HTTP/3 valid response after early closes succeeds.\n");
        }
    }

    cwist_http3_client_destroy(client);
    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    rc = pthread_join(tid, NULL);
    assert(rc == 0);
    cwist_http3_destroy_context(ctx);
    close(udp_fd);

    /* --- Test 14: changing the server selects a new connection and address. --- */
    ctx = NULL;
    cwist_http3_context *ctx_b = NULL;
    err = cwist_http3_init_context_ephemeral(&ctx);
    assert(err.error.err_i16 == 0);
    err = cwist_http3_init_context_ephemeral(&ctx_b);
    assert(err.error.err_i16 == 0);

    udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    int udp_fd_b = socket(AF_INET, SOCK_DGRAM, 0);
    assert(udp_fd >= 0 && udp_fd_b >= 0);
    struct sockaddr_in addr_b;
    memset(&addr, 0, sizeof(addr));
    memset(&addr_b, 0, sizeof(addr_b));
    addr.sin_family = addr_b.sin_family = AF_INET;
    addr.sin_addr.s_addr = addr_b.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(udp_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(bind(udp_fd_b, (struct sockaddr *)&addr_b, sizeof(addr_b)) == 0);
    addr_len = sizeof(addr);
    socklen_t addr_b_len = sizeof(addr_b);
    assert(getsockname(udp_fd, (struct sockaddr *)&addr, &addr_len) == 0);
    assert(getsockname(udp_fd_b, (struct sockaddr *)&addr_b, &addr_b_len) == 0);

    _Atomic int calls_a = 0;
    _Atomic int calls_b = 0;
    server_thread_args_t args14a = {.udp_fd = udp_fd, .ctx = ctx, .user_ctx = &calls_a};
    server_thread_args_t args14b = {.udp_fd = udp_fd_b, .ctx = ctx_b, .user_ctx = &calls_b};
    pthread_t tid_b;
    assert(pthread_create(&tid, NULL, http3_server_thread, &args14a) == 0);
    assert(pthread_create(&tid_b, NULL, http3_server_thread, &args14b) == 0);
    usleep(50000);

    client = cwist_http3_client_create();
    assert(client != NULL);
    cwist_http3_client_set_insecure(client, 1);
    cwist_http3_client_set_timeout_ms(client, 5000);
    cwist_http3_client_set_conn_timeout_ms(client, 5000);
    assert(cwist_http3_client_set_server(client, "127.0.0.1", ntohs(addr.sin_port)) == 0);
    res = NULL;
    err = cwist_http3_client_request(client, "/", CWIST_HTTP_GET, NULL, NULL, 0, &res);
    assert(err.error.err_i16 == 0 && res != NULL);
    cwist_http_response_destroy(res);
    assert(atomic_load(&calls_a) == 1 && atomic_load(&calls_b) == 0);

    assert(cwist_http3_client_set_server(client, "127.0.0.1", ntohs(addr_b.sin_port)) == 0);
    res = NULL;
    err = cwist_http3_client_request(client, "/", CWIST_HTTP_GET, NULL, NULL, 0, &res);
    assert(err.error.err_i16 == 0 && res != NULL);
    cwist_http_response_destroy(res);
    assert(atomic_load(&calls_a) == 1 && atomic_load(&calls_b) == 1);
    printf("[PASS] HTTP/3 set_server switches subsequent requests to the new server.\n");

    cwist_http3_client_destroy(client);
    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&ctx_b->running, 0, __ATOMIC_RELEASE);
    assert(pthread_join(tid, NULL) == 0);
    assert(pthread_join(tid_b, NULL) == 0);
    cwist_http3_destroy_context(ctx);
    cwist_http3_destroy_context(ctx_b);
    close(udp_fd);
    close(udp_fd_b);

    /* --- Test 15: hand-built header blocks on a raw connection. --- */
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
    server_thread_args_t args15 = {.udp_fd = udp_fd, .ctx = ctx};
    assert(pthread_create(&tid, NULL, http3_server_thread, &args15) == 0);
    usleep(50000);

    static raw_rq_client_t rqc;
    raw_rq_open(&rqc, ntohs(addr.sin_port), 0);

    /* Issue #1543: :method must be a token (RFC 9110 section 9.1); anything
     * else is malformed (RFC 9114 section 4.1.2) and never dispatched. */
    static const struct {
        const char *method;
        int dispatched;
        int expect_method;
    } method_cases[] = {
        {"GET", 1, CWIST_HTTP_GET},
        {"G@T", 0, -1},
        {"", 0, -1},
        {"GET x", 0, -1},
        {"GET/", 0, -1},
        {"DELEZZ", 1, CWIST_HTTP_UNKNOWN},
        {"GETX", 1, CWIST_HTTP_UNKNOWN},
        {"DELETE", 1, CWIST_HTTP_DELETE},
    };
    for (size_t i = 0; i < sizeof(method_cases) / sizeof(method_cases[0]); i++) {
        const char *fields[] = {":method", method_cases[i].method, ":scheme", "https",
                                ":path", "/", ":authority", "localhost"};
        raw_req_t rq = {.fields = fields, .nfields = 4, .fin = 1};
        g_handler_called = 0;
        atomic_store(&g_last_method, -1);
        raw_rq_send(&rqc, &rq);
        if (method_cases[i].dispatched) {
            assert(raw_rq_status(&rq) == 200);
            assert(g_handler_called == 1);
            assert(atomic_load(&g_last_method) == method_cases[i].expect_method);
        } else {
            assert(rq.reset);
            assert(g_handler_called == 0);
        }
    }
    printf("[PASS] HTTP/3 :method must be a token and is matched as a whole.\n");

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

    /* Issue #1545: a header section the server will not take is answered
     * 431 on its own stream; the connection and its other requests live on.
     * Each case is followed by a plain GET on the same connection. */
    static char big_value[401];
    memset(big_value, 'v', sizeof(big_value) - 1);
    static char long_name[1501];
    memset(long_name, 'n', sizeof(long_name) - 1);
    static char names[300][24];
    static const char *many[2 * 304];
    static const struct {
        size_t extra; /* extra fields */
        const char *value;
        int long_name;
        int status;
    } size_cases[] = {
        {100, "v", 0, 200},      /* well within the limits */
        {300, "v", 0, 431},      /* more fields than slots */
        {200, NULL, 0, 431},     /* 200 x 400 bytes: more than 64 KiB decoded */
        {0, "v", 1, 431},        /* 1500-byte field name */
        {120, NULL, 0, 200},     /* 120 x 400 bytes: fits */
    };
    for (size_t c = 0; c < sizeof(size_cases) / sizeof(size_cases[0]); c++) {
        size_t n = 0;
        many[2 * n] = ":method", many[2 * n + 1] = "GET", n++;
        many[2 * n] = ":scheme", many[2 * n + 1] = "https", n++;
        many[2 * n] = ":path", many[2 * n + 1] = "/", n++;
        many[2 * n] = ":authority", many[2 * n + 1] = "localhost", n++;
        for (size_t i = 0; i < size_cases[c].extra; i++) {
            /* Repeat one large field: QPACK sends it once and references
             * it from the dynamic table, so the encoded block stays small
             * (lsquic will not send one over 64 KiB) while the decoded
             * section is not. */
            snprintf(names[i], sizeof(names[i]), "x-f%zu", size_cases[c].value ? i : 0);
            many[2 * n] = names[i];
            many[2 * n + 1] = size_cases[c].value ? size_cases[c].value : big_value;
            n++;
        }
        if (size_cases[c].long_name) {
            many[2 * n] = long_name, many[2 * n + 1] = "v", n++;
        }
        raw_req_t rq = {.fields = many, .nfields = n, .fin = 1};
        g_handler_called = 0;
        raw_rq_send(&rqc, &rq);
        assert(raw_rq_status(&rq) == size_cases[c].status);
        assert(g_handler_called == (size_cases[c].status == 200));

        const char *plain[] = {":method", "GET", ":scheme", "https", ":path", "/",
                               ":authority", "localhost"};
        raw_req_t ok = {.fields = plain, .nfields = 4, .fin = 1};
        raw_rq_send(&rqc, &ok);
        assert(raw_rq_status(&ok) == 200);
    }
    printf("[PASS] HTTP/3 oversized request headers get 431, the connection survives.\n");

    /* Issue #1546: response fields past the old 32 KiB / 256-field block,
     * a 300-byte name and an HTAB in a value are all sent. */
    static const struct {
        const char *path;
        int fields;
    } hdr_cases[] = {{"/many-headers", 300}, {"/big-headers", 40}};
    for (size_t c = 0; c < 2; c++) {
        const char *fields[] = {":method", "GET", ":scheme", "https", ":path", hdr_cases[c].path,
                                ":authority", "localhost"};
        static raw_req_t rq;
        memset(&rq, 0, sizeof(rq));
        rq.fields = fields, rq.nfields = 4, rq.fin = 1;
        raw_rq_send(&rqc, &rq);
        assert(raw_rq_status(&rq) == 200);
        int many = 0;
        for (const char *p = rq.resp; (p = strstr(p, "\r\nx-many-")); p++) many++;
        assert(many == hdr_cases[c].fields);
        static char long_line[320];
        memset(long_line, 'l', 300);
        long_line[300] = '\0';
        strcat(long_line, ": long\r\n");
        assert(strstr(rq.resp, long_line));
        assert(strstr(rq.resp, "\r\nx-tab: a\tb\r\n"));
    }
    printf("[PASS] HTTP/3 large response header sets are sent whole.\n");

    /* Issue #1541: request bodies buffered on one connection are capped.
     * Four concurrent 9 MiB bodies without FIN need 40 MiB of buffers, over
     * the 32 MiB per-connection budget: one stream gets 503. Once those
     * streams are gone the budget is free again. */
    {
        static char body[9 * 1024 * 1024];
        memset(body, 'b', sizeof(body));
        char cl_value[32];
        snprintf(cl_value, sizeof(cl_value), "%zu", sizeof(body));
        const char *fields[] = {":method", "POST", ":scheme", "https", ":path", "/",
                                ":authority", "localhost", "content-length", cl_value};
        static raw_req_t big[4];
        raw_req_t *ptrs[4];
        for (int i = 0; i < 4; i++) {
            memset(&big[i], 0, sizeof(big[i]));
            big[i].fields = fields, big[i].nfields = 5;
            big[i].body = body, big[i].body_len = sizeof(body);
            ptrs[i] = &big[i];
        }
        g_handler_called = 0;
        raw_rq_send_many(&rqc, ptrs, 4, 1);
        int refused = 0;
        for (int i = 0; i < 4; i++) refused += raw_rq_status(&big[i]) == 503;
        assert(refused == 1);
        assert(g_handler_called == 0);

        static raw_req_t one;
        memset(&one, 0, sizeof(one));
        one.fields = fields, one.nfields = 5, one.fin = 1;
        one.body = body, one.body_len = sizeof(body);
        raw_rq_send(&rqc, &one);
        assert(raw_rq_status(&one) == 200);
        assert(atomic_load(&g_last_body_len) == sizeof(body));
    }
    printf("[PASS] HTTP/3 buffered request bodies are capped per connection.\n");

    /* Issue #1578: sequenced bodies (x-cwist-sequenced-data: 1) count
     * against the same budget. One chunk announcing 8192 x 1280 bytes makes
     * the assembler reserve 10 MiB; four such streams without FIN are over
     * 32 MiB, so one gets 503 instead of all being buffered. */
    {
        static uint8_t chunk[CWIST_SEQ_HEADER_SIZE + 1280];
        cwist_seq_chunk_build_header(chunk, 1, CWIST_SEQ_MAX_CHUNKS, 1280, 1280);
        memset(chunk + CWIST_SEQ_HEADER_SIZE, 's', 1280);
        const char *fields[] = {":method", "POST", ":scheme", "https", ":path", "/",
                                ":authority", "localhost", "x-cwist-sequenced-data", "1"};
        static raw_req_t seq[4];
        raw_req_t *ptrs[4];
        for (int i = 0; i < 4; i++) {
            memset(&seq[i], 0, sizeof(seq[i]));
            seq[i].fields = fields, seq[i].nfields = 5;
            seq[i].body = (const char *)chunk, seq[i].body_len = sizeof(chunk);
            ptrs[i] = &seq[i];
        }
        g_handler_called = 0;
        raw_rq_send_many(&rqc, ptrs, 4, 1);
        int refused = 0;
        for (int i = 0; i < 4; i++) refused += raw_rq_status(&seq[i]) == 503;
        assert(refused == 1);
        assert(g_handler_called == 0);

        const char *plain[] = {":method", "GET", ":scheme", "https", ":path", "/",
                               ":authority", "localhost"};
        raw_req_t ok = {.fields = plain, .nfields = 4, .fin = 1};
        raw_rq_send(&rqc, &ok);
        assert(raw_rq_status(&ok) == 200);

        /* A complete sequenced body (two chunks, "abcd" + "ef") is still
         * reassembled and dispatched, and its buffers are released. */
        static uint8_t two[2 * CWIST_SEQ_HEADER_SIZE + 6];
        cwist_seq_chunk_build_header(two, 1, 2, 4, 4);
        memcpy(two + CWIST_SEQ_HEADER_SIZE, "abcd", 4);
        cwist_seq_chunk_build_header(two + CWIST_SEQ_HEADER_SIZE + 4, 2, 2, 2, 4);
        memcpy(two + 2 * CWIST_SEQ_HEADER_SIZE + 4, "ef", 2);
        const char *seq_fields[] = {":method", "POST", ":scheme", "https", ":path", "/",
                                   ":authority", "localhost", "x-cwist-sequenced-data", "1"};
        raw_req_t whole = {.fields = seq_fields, .nfields = 5, .fin = 1,
                           .body = (const char *)two, .body_len = sizeof(two)};
        atomic_store(&g_last_body_len, 0);
        raw_rq_send(&rqc, &whole);
        assert(raw_rq_status(&whole) == 200);
        assert(atomic_load(&g_last_body_len) == 6);
    }
    printf("[PASS] HTTP/3 sequenced request bodies count against the body budget.\n");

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

    /* --- Test 17 (issue #1571): requests that arrive as 0-RTT early data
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
    server_thread_args_t args17 = {.udp_fd = udp_fd, .ctx = ctx};
    assert(pthread_create(&tid, NULL, http3_server_thread, &args17) == 0);
    usleep(50000);
    {
        static raw_rq_client_t zc;
        const char *get_fields[] = {":method", "GET", ":scheme", "https", ":path", "/",
                                    ":authority", "localhost"};
        const char *post_fields[] = {":method", "POST", ":scheme", "https", ":path", "/",
                                     ":authority", "localhost"};

        /* Full handshake first, to get a session ticket. */
        g_resume_len = 0;
        raw_rq_open_ex(&zc, ntohs(addr.sin_port), 0, NULL, 0, 1);
        raw_req_t first = {.fields = get_fields, .nfields = 4, .fin = 1};
        raw_rq_send(&zc, &first);
        assert(raw_rq_status(&first) == 200);
        for (int i = 0; i < 200 && g_resume_len == 0; i++) raw_process_io(&zc.base, 10);
        assert(g_resume_len > 0);
        raw_rq_close(&zc);

        /* Resumed: a POST in the 0-RTT flight is refused with 425, a GET
         * is served. */
        static unsigned char resume[sizeof(g_resume)];
        size_t resume_len = g_resume_len;
        memcpy(resume, g_resume, resume_len);
        raw_rq_open_ex(&zc, ntohs(addr.sin_port), 0, resume, resume_len, 1);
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
        raw_rq_open_ex(&zc, ntohs(addr.sin_port), 0, resume, resume_len, 1);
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

#if defined(CWIST_WEBTRANSPORT_SERVER) && defined(CWIST_HAVE_LSQUIC_WT)
    /* --- Test 16 (issue #1544): the session-API WebTransport backend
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
    server_thread_args_t args16 = {.udp_fd = udp_fd, .ctx = ctx};
    assert(pthread_create(&tid, NULL, http3_server_thread, &args16) == 0);
    usleep(50000);

    raw_rq_open(&rqc, ntohs(addr.sin_port), 1);
    {
        const char *fields[] = {":method", "CONNECT", ":protocol", "webtransport",
                                ":scheme", "https", ":path", "/wt",
                                ":authority", "localhost"};
        static raw_req_t rq;
        memset(&rq, 0, sizeof(rq));
        rq.fields = fields, rq.nfields = 5, rq.fin = 0;
        atomic_store(&g_wt_sessions, 0);
        raw_rq_send(&rqc, &rq);
        assert(raw_rq_status(&rq) == 200);
        assert(atomic_load(&g_wt_sessions) == 1);
    }
    printf("[PASS] HTTP/3 WebTransport session accepted without FIN on CONNECT.\n");
    raw_rq_close(&rqc);
    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    assert(pthread_join(tid, NULL) == 0);
    cwist_http3_destroy_context(ctx);
    close(udp_fd);
#endif

    /* --- Test 17 (issue #1928): a continuous junk UDP flood must not starve
     * HTTP/3 request processing or graceful shutdown. --- */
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
    server_thread_args_t args_flood = {.udp_fd = udp_fd, .ctx = ctx};
    assert(pthread_create(&tid, NULL, http3_server_thread, &args_flood) == 0);
    usleep(50000);

    udp_flood_args_t flood = {.target = addr};
    atomic_init(&flood.stop, 0);
    pthread_t flood_tid;
    assert(pthread_create(&flood_tid, NULL, udp_flood_thread, &flood) == 0);
    usleep(30000);

    client = cwist_http3_client_create();
    assert(client != NULL);
    cwist_http3_client_set_insecure(client, 1);
    assert(cwist_http3_client_set_server(client, "127.0.0.1", ntohs(addr.sin_port)) == 0);
    cwist_http3_client_set_timeout_ms(client, 5000);
    cwist_http3_client_set_conn_timeout_ms(client, 5000);
    res = NULL;
    err = cwist_http3_client_request(client, "/", CWIST_HTTP_GET, NULL, NULL, 0, &res);
    assert(err.error.err_i16 == 0);
    assert(res != NULL && res->status_code == 200);
    cwist_http_response_destroy(res);
    cwist_http3_client_destroy(client);

    __atomic_store_n(&ctx->running, 0, __ATOMIC_RELEASE);
    assert(pthread_join(tid, NULL) == 0);
    atomic_store_explicit(&flood.stop, 1, memory_order_release);
    assert(pthread_join(flood_tid, NULL) == 0);
    cwist_http3_destroy_context(ctx);
    close(udp_fd);
    printf("[PASS] HTTP/3 server serves requests and shuts down cleanly under UDP flood (#1928).\n");

    printf("All HTTP/3 infrastructure tests passed!\n");
    lsquic_global_cleanup();
    return 0;
}
