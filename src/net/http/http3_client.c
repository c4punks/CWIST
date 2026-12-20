/**
 * @file http3_client.c
 * @brief lsquic/BoringSSL-based HTTP/3 client for CWIST.
 */

#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#elif !defined(__FreeBSD__) && !defined(__NetBSD__) && !defined(__OpenBSD__) && \
    !defined(__DragonFly__)
#define _POSIX_C_SOURCE 200809L
#endif
#include <cwist/net/http/http3_client.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/sys/err/cwist_err.h>
#include "h3_hdr_out.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <poll.h>
#include <pthread.h>
#include <ctype.h>
#include <strings.h>

#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/evp.h>

#include <lsquic.h>
/* The WebTransport client is experimental and lives on dev. It needs
 * lsquic_wt.h, which main's lsquic does not have, so the Makefile refuses
 * CWIST_WEBTRANSPORT=client here; main builds CWIST_WEBTRANSPORT=server. */
#ifdef CWIST_WEBTRANSPORT_CLIENT
#error "the WebTransport client is experimental and not built on main"
#include <lsquic_wt.h>
#endif
#include <lsxpack_header.h>

/* BSD sockets do not universally provide MSG_DONTWAIT.  This client creates
 * its UDP socket in non-blocking mode before lsquic can emit packets. */
#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0
#endif

/* ------------------------------------------------------------------ */
/* Globals                                                            */
/* ------------------------------------------------------------------ */

static pthread_mutex_t g_h3c_global_mtx = PTHREAD_MUTEX_INITIALIZER;
static int g_h3c_global_ref = 0;

/**
 * @brief Initialize lsquic global client state on first use.
 * Thread-safe via g_h3c_global_mtx; reference-counted so paired calls with
 * h3c_global_cleanup() nest correctly.
 */
static void h3c_global_init(void) {
    pthread_mutex_lock(&g_h3c_global_mtx);
    if (g_h3c_global_ref == 0) {
        lsquic_global_init(LSQUIC_GLOBAL_CLIENT);
    }
    g_h3c_global_ref++;
    pthread_mutex_unlock(&g_h3c_global_mtx);
}

/**
 * @brief Release one reference to lsquic global client state.
 * Runs lsquic_global_cleanup() when the last reference is dropped.
 * Safe to call more often than h3c_global_init().
 */
static void h3c_global_cleanup(void) {
    pthread_mutex_lock(&g_h3c_global_mtx);
    if (g_h3c_global_ref > 0) {
        g_h3c_global_ref--;
        if (g_h3c_global_ref == 0) {
            lsquic_global_cleanup();
        }
    }
    pthread_mutex_unlock(&g_h3c_global_mtx);
}

/* ------------------------------------------------------------------ */
/* Client handle                                                      */
/* ------------------------------------------------------------------ */

typedef struct h3c_stream_ctx {
    /* lsquic's WebTransport committed-stream hook reads every stream context
     * as its own type. Keep the first member NULL on ordinary streams. */
    void *wt_ctx_guard;
    lsquic_stream_t *stream;
    cwist_http_response *res;
    char *req_path;
    cwist_http_method_t req_method;
    cwist_http_header_node *req_headers;
    char *req_body;
    size_t req_body_len;
    size_t req_body_sent;
    char *resp_body;
    size_t resp_body_len;
    size_t resp_body_cap;
    bool has_content_length;
    size_t content_length;
    int headers_done;
    int response_ready;
    int response_complete;
    int stream_closed;
    int request_waiting;
    int headers_sent;
    int write_done;
#ifdef CWIST_WEBTRANSPORT_CLIENT
    int is_webtransport_connect;
#endif
} h3c_stream_ctx_t;
_Static_assert(offsetof(h3c_stream_ctx_t, wt_ctx_guard) == 0, "wt_ctx_guard must be first");

#ifdef CWIST_WEBTRANSPORT_CLIENT
struct cwist_webtransport_client_session {
    lsquic_wt_session_t *native;
    struct cwist_http3_client *client;
    int open;
    int rejected;
    struct cwist_webtransport_client_session *next;
};
#endif

struct cwist_http3_client {
    SSL_CTX *ssl_ctx;
    lsquic_engine_t *engine;
    lsquic_conn_t *conn;
    int udp_fd;
    struct sockaddr_storage peer_addr;
    socklen_t peer_addr_len;
    struct sockaddr_storage local_addr;
    socklen_t local_addr_len;
    char *host;
    uint16_t port;
    int timeout_ms;
    int datagram_enabled;
    int max_retries;
    int retry_delay_ms;
    int conn_timeout_ms;

    pthread_mutex_t mtx;
    pthread_cond_t cond;
    h3c_stream_ctx_t *active_stream;

    pthread_mutex_t dgram_mtx;
    struct {
        void *data;
        size_t len;
        int pending;
    } out_dgram;
    struct {
        void *data;
        size_t len;
        int ready;
    } in_dgram;
#ifdef CWIST_WEBTRANSPORT_CLIENT
    cwist_webtransport_client_session *wt_connecting;
#endif
};

/* ------------------------------------------------------------------ */
/* Packet-out callback                                                */
/* ------------------------------------------------------------------ */

/**
 * @brief lsquic packets-out callback: send queued QUIC packets via UDP.
 * @param ctx Client handle (ea_packets_out_ctx).
 * @param specs Array of output specs; each carries iovecs and a destination.
 * @param n_specs Number of entries in @p specs.
 * @return Number of specs consumed (send progress), or -1 on a send error
 *         other than would-block.
 * @retval -1 A sendmsg() error other than EAGAIN/EWOULDBLOCK occurred.
 *
 * The UDP socket is connected once the peer is known, so the destination
 * address is only attached while the socket is still unconnected.
 */
static int h3c_packets_out(void *ctx, const struct lsquic_out_spec *specs, unsigned n_specs) {
    cwist_http3_client *client = ctx;
    unsigned i;
    for (i = 0; i < n_specs; ++i) {
        const struct lsquic_out_spec *spec = &specs[i];
        struct msghdr msg = {0};
        /* The socket is connected once the peer is known (see
         * cwist_http3_client_request); specifying a destination on a
         * connected UDP socket fails with EISCONN. */
        if (client->local_addr_len == 0) {
            msg.msg_name = (void *)spec->dest_sa;
            msg.msg_namelen = (spec->dest_sa && spec->dest_sa->sa_family == AF_INET)
                                  ? sizeof(struct sockaddr_in)
                                  : sizeof(struct sockaddr_in6);
        }
        msg.msg_iov = (struct iovec *)spec->iov;
        msg.msg_iovlen = spec->iovlen;
        ssize_t nw = sendmsg(client->udp_fd, &msg, MSG_DONTWAIT);
        if (nw < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            return (i > 0) ? (int)i : -1;
        }
    }
    return (int)i;
}

/* ------------------------------------------------------------------ */
/* Header-set interface (server sends us headers)                     */
/* ------------------------------------------------------------------ */

#define H3C_MAX_HEADERS 64
#define H3C_DECODE_BUF_SIZE 65536

typedef struct h3c_hset {
    struct lsxpack_header headers[H3C_MAX_HEADERS];
    size_t count;
    char decode_buf[H3C_DECODE_BUF_SIZE];
    size_t decode_off;
} h3c_hset_t;

/**
 * @brief lsquic header-set callback: allocate a new header set for a stream.
 * @return Newly allocated h3c_hset_t, or NULL on allocation failure
 *         (ownership passes to lsquic and later h3c_hsi_discard()).
 */
static void *h3c_hsi_create(void *hsi_ctx, lsquic_stream_t *stream, int is_push_promise) {
    (void)hsi_ctx;
    (void)stream;
    (void)is_push_promise;
    /* Only the counters need initializing: header slots are prepared one
     * by one in h3c_hsi_prepare(), and zeroing the 64 KiB decode buffer on
     * every response was pure overhead. */
    h3c_hset_t *hset = malloc(sizeof(*hset));
    if (hset) {
        hset->count = 0;
        hset->decode_off = 0;
    }
    return hset;
}

/**
 * @brief lsquic header-set callback: reserve decode space for one header.
 * @param hset_p h3c_hset_t allocated by h3c_hsi_create().
 * @param xhdr Non-NULL when lsquic retries the same header with a larger
 *             required value space; the decoded name must still fit.
 * @param req_space Required value capacity in bytes.
 * @return Prepared lsxpack_header slot, or NULL if the header set is full or
 *         the requested space does not fit in the shared decode buffer.
 *
 * Header name/value slices are carved out of a single 64 KiB decode buffer
 * shared by all headers in the set.
 */
static struct lsxpack_header *h3c_hsi_prepare(void *hset_p, struct lsxpack_header *xhdr,
                                              size_t req_space) {
    h3c_hset_t *hset = hset_p;
    if (!hset) return NULL;

    /* lsquic calls us again with the same header when its initial output
     * buffer was too small.  Preserve the decoded name and grow only the
     * value capacity; reinitializing the slot here loses the header. */
    if (xhdr) {
        if (req_space > LSXPACK_MAX_STRLEN || xhdr->name_offset < 0 ||
            (size_t)xhdr->name_offset >= sizeof(hset->decode_buf) ||
            (size_t)xhdr->name_len > sizeof(hset->decode_buf) - (size_t)xhdr->name_offset ||
            xhdr->val_offset < 0 || (size_t)xhdr->val_offset > sizeof(hset->decode_buf)) {
            return NULL;
        }
        size_t val_start = (size_t)xhdr->name_offset + (size_t)xhdr->name_len;
        if (xhdr->val_offset > 0 && (size_t)xhdr->val_offset > val_start) {
            val_start = (size_t)xhdr->val_offset;
        }
        if (req_space > sizeof(hset->decode_buf) - val_start) {
            return NULL;
        }
        xhdr->val_len = (lsxpack_strlen_t)req_space;
        return xhdr;
    }

    if (hset->count >= H3C_MAX_HEADERS) return NULL;
    if (req_space > sizeof(hset->decode_buf) - hset->decode_off) return NULL;
    lsxpack_header_prepare_decode(&hset->headers[hset->count], hset->decode_buf, hset->decode_off,
                                  sizeof(hset->decode_buf) - hset->decode_off);
    return &hset->headers[hset->count];
}

/**
 * @brief lsquic header-set callback: commit a fully decoded header.
 * @return 0 on success; -1 if the decoded header no longer fits the decode
 *         buffer.
 * A NULL @p xhdr marks the end of a header block and is accepted as no-op.
 */
static int h3c_hsi_process_header(void *hset_p, struct lsxpack_header *xhdr) {
    h3c_hset_t *hset = hset_p;
    /* A NULL header marks the end of a header block. */
    if (!hset || !xhdr) return 0;

    /* The QPACK decoder exposes the exact storage used by this completed
     * header. */
    size_t total = lsxpack_header_get_dec_size(xhdr);
    if (total > sizeof(hset->decode_buf) - hset->decode_off) return -1;
    hset->decode_off += total;
    hset->count++;
    return 0;
}

/**
 * @brief lsquic header-set callback: free a header set.
 * Frees the h3c_hset_t allocated by h3c_hsi_create(), including its
 * embedded header array and decode buffer.
 */
static void h3c_hsi_discard(void *hset_p) {
    free(hset_p);
}

static const struct lsquic_hset_if h3c_hset_if = {
    .hsi_create_header_set = h3c_hsi_create,
    .hsi_prepare_decode = h3c_hsi_prepare,
    .hsi_process_header = h3c_hsi_process_header,
    .hsi_discard_header_set = h3c_hsi_discard,
};

/* ------------------------------------------------------------------ */
/* Stream callbacks                                                   */
/* ------------------------------------------------------------------ */

/**
 * @brief lsquic stream-iface callback: new connection established.
 * @return The client handle as connection context, so later callbacks can
 *         recover it via lsquic_conn_get_ctx().
 */
static lsquic_conn_ctx_t *h3c_on_new_conn(void *stream_if_ctx, lsquic_conn_t *conn) {
    cwist_http3_client *client = stream_if_ctx;
    (void)conn;
    return (lsquic_conn_ctx_t *)client;
}

/**
 * @brief lsquic stream-iface callback: connection is being destroyed.
 *
 * The engine destroys the connection after this callback; clears the cached
 * client->conn pointer so a later request never dereferences freed memory
 * (e.g. after a certificate verification failure).
 */
static void h3c_on_conn_closed(lsquic_conn_t *conn) {
    cwist_http3_client *client = (cwist_http3_client *)lsquic_conn_get_ctx(conn);
    if (client && client->conn == conn) {
        client->conn = NULL;
    }
}

/**
 * @brief lsquic stream-iface callback: a new stream was created.
 * @return Newly calloc'ed h3c_stream_ctx_t, or NULL on allocation failure
 *         (ownership passes to lsquic and later h3c_on_close()).
 *
 * Registers the stream as client->active_stream under client->mtx. Does not
 * arm the write side: the request function populates path/method/headers/
 * body first and enables wantwrite() afterwards, so no default "GET /" is
 * ever emitted.
 */
static lsquic_stream_ctx_t *h3c_on_new_stream(void *stream_if_ctx, lsquic_stream_t *stream) {
    cwist_http3_client *client = stream_if_ctx;
    h3c_stream_ctx_t *st = calloc(1, sizeof(*st));
    if (!st) return NULL;
    st->stream = stream;
    st->req_method = CWIST_HTTP_GET;
    /* Do not wantwrite() here: the engine would dispatch h3c_on_write
     * before cwist_http3_client_request() has populated req_path/method/
     * headers/body, sending a default "GET /" instead of the real request.
     * The request function arms the write side once the fields are set. */
    pthread_mutex_lock(&client->mtx);
    client->active_stream = st;
    pthread_mutex_unlock(&client->mtx);
    return (lsquic_stream_ctx_t *)st;
}

#ifdef CWIST_WEBTRANSPORT_CLIENT
/**
 * @brief WebTransport callback: session opened after a successful CONNECT.
 * @return The cwist_webtransport_client_session as session context.
 *
 * Records the native session, marks the session open, and wakes any waiter
 * blocked in cwist_http3_client_request().
 */
static lsquic_wt_session_ctx_t *h3c_wt_on_session_open(void *ctx, lsquic_wt_session_t *native,
                                                       const struct lsquic_wt_connect_info *info) {
    (void)info;
    cwist_http3_client *client = ctx;
    if (!client || !client->wt_connecting) return NULL;
    pthread_mutex_lock(&client->mtx);
    client->wt_connecting->native = native;
    client->wt_connecting->open = 1;
    if (client->active_stream) {
        client->active_stream->response_complete = 1;
        client->active_stream->response_ready = 1;
    }
    pthread_cond_broadcast(&client->cond);
    pthread_mutex_unlock(&client->mtx);
    return (lsquic_wt_session_ctx_t *)client->wt_connecting;
}

/**
 * @brief WebTransport callback: session establishment was rejected.
 *
 * Marks the pending session as rejected and wakes waiters so the CONNECT
 * request completes with an error.
 */
static void h3c_wt_on_session_rejected(void *ctx, const struct lsquic_wt_connect_info *info,
                                       unsigned status, const char *reason, size_t reason_len) {
    (void)info;
    (void)status;
    (void)reason;
    (void)reason_len;
    cwist_http3_client *client = ctx;
    if (!client || !client->wt_connecting) return;
    pthread_mutex_lock(&client->mtx);
    client->wt_connecting->rejected = 1;
    if (client->active_stream) {
        client->active_stream->response_complete = 1;
        client->active_stream->response_ready = 1;
    }
    pthread_cond_broadcast(&client->cond);
    pthread_mutex_unlock(&client->mtx);
}

static void h3c_wt_on_session_close(lsquic_wt_session_t *native, lsquic_wt_session_ctx_t *ctx,
                                    uint64_t code, const char *reason, size_t reason_len) {
    (void)native;
    (void)code;
    (void)reason;
    (void)reason_len;
    cwist_webtransport_client_session *session = (cwist_webtransport_client_session *)ctx;
    if (session) {
        session->open = 0;
        session->native = NULL;
    }
}

/* Applications poll WebTransport streams directly. */
static void h3c_wt_on_stream_read(lsquic_stream_t *stream, lsquic_stream_ctx_t *h) {
    (void)h;
    lsquic_stream_wantread(stream, 0);
}

static const struct lsquic_webtransport_if h3c_wt_if = {
    .wti_on_session_open = h3c_wt_on_session_open,
    .wti_on_session_rejected = h3c_wt_on_session_rejected,
    .wti_on_session_close = h3c_wt_on_session_close,
    .wti_on_stream_read = h3c_wt_on_stream_read,
};
#endif

static bool h3c_regular_name_valid(const char *name, size_t len) {
    if (!name || len == 0) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '!' || c == '#' ||
              c == '$' || c == '%' || c == '&' || c == '\'' || c == '*' || c == '+' || c == '-' ||
              c == '.' || c == '^' || c == '_' || c == '`' || c == '|' || c == '~'))
            return false;
    }
    return true;
}

static bool h3c_field_value_valid(const char *value, size_t len) {
    if (!value) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)value[i];
        if ((c < 0x20 && c != '\t') || c == 0x7f) return false;
    }
    return true;
}

static bool h3c_connection_field(const char *name) {
    return strcmp(name, "connection") == 0 || strcmp(name, "keep-alive") == 0 ||
           strcmp(name, "proxy-connection") == 0 || strcmp(name, "transfer-encoding") == 0 ||
           strcmp(name, "upgrade") == 0;
}

static int h3c_parse_content_length(const char *value, size_t len, size_t *out) {
    if (!value || len == 0) return -1;
    size_t parsed = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)value[i];
        if (c < '0' || c > '9' || parsed > (SIZE_MAX - 9) / 10) return -1;
        parsed = parsed * 10 + (size_t)(c - '0');
    }
    *out = parsed;
    return 0;
}

static bool h3c_content_length_forbidden(int status) {
    return (status >= 100 && status < 200) || status == 204;
}

static bool h3c_response_body_malformed(const h3c_stream_ctx_t *st, int status) {
    return st->resp_body_len > 0 &&
           (st->req_method == CWIST_HTTP_HEAD || status == 204 || status == 205 || status == 304);
}

/**
 * @brief lsquic_stream_read() wrapper that drains trailing HEADERS frames
 *        once the final response headers have been processed.
 */
static ssize_t h3c_read_body(lsquic_stream_t *stream, const h3c_stream_ctx_t *st,
                             unsigned char *buf, size_t len) {
    for (;;) {
        errno = 0;
        ssize_t n = lsquic_stream_read(stream, buf, len);
        if (n >= 0 || !st->headers_done || errno == EAGAIN || errno == EWOULDBLOCK ||
            errno == ECONNRESET) {
            return n;
        }
        int saved = errno;
        void *hset = lsquic_stream_get_hset(stream);
        if (!hset) {
            errno = saved;
            return n;
        }
        /* Discard trailing header set so lsquic can proceed to FIN. */
        h3c_hsi_discard(hset);
    }
}

/**
 * @brief lsquic stream read callback: decode response headers and body.
 *
 * Informational header sets are consumed until a final response arrives. The
 * final header set becomes a cwist_http_response_t and is released. When
 * WebTransport is enabled and this is an extended-connect
 * stream, a 2xx status is promoted to a WebTransport session via
 * lsquic_wt_accept(); anything else marks the request rejected. Reads the
 * body incrementally into a growing buffer; on end-of-stream the body is
 * attached to the response and @p st_h ->response_ready is set to unblock
 * the waiting request thread.
 *
 * @param stream   The lsquic stream data arrived on.
 * @param st_h     Per-stream context (h3c_stream_ctx_t).
 */
static void h3c_on_read(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    h3c_stream_ctx_t *st = (h3c_stream_ctx_t *)st_h;
    if (!st) return;

    unsigned char buf[8192];
    ssize_t nread;

    if (!st->headers_done) {
        void *hset = lsquic_stream_get_hset(stream);
        if (hset) {
            h3c_hset_t *hs = hset;
            st->res = cwist_http_response_create();
            bool malformed = !st->res;
            /* RFC 9114 section 4.3.2: exactly one :status, three digits,
             * before any regular field; otherwise the response is malformed
             * (section 4.1.2) and the request fails. */
            bool status_seen = false, regular_seen = false;
            size_t i;
            for (i = 0; i < hs->count && st->res; ++i) {
                const char *raw_name = lsxpack_header_get_name(&hs->headers[i]);
                const char *raw_value = lsxpack_header_get_value(&hs->headers[i]);
                size_t name_len = hs->headers[i].name_len;
                size_t value_len = hs->headers[i].val_len;
                if (!raw_name || !raw_value || name_len == 0 || name_len > 1024 ||
                    value_len > H3C_DECODE_BUF_SIZE - 1) {
                    malformed = true;
                    break;
                }
                /* lsxpack exposes counted slices, not C strings: copy before
                 * using strcmp/atoi, which read past the slice end. */
                char *name = malloc(name_len + 1);
                char *value = malloc(value_len + 1);
                if (!name || !value) {
                    free(name);
                    free(value);
                    malformed = true;
                    break;
                }
                memcpy(name, raw_name, name_len);
                name[name_len] = '\0';
                memcpy(value, raw_value, value_len);
                value[value_len] = '\0';
                if (strcmp(name, ":status") == 0) {
                    bool digits = value_len == 3 && value[0] >= '1' && value[0] <= '5' &&
                                  value[1] >= '0' && value[1] <= '9' && value[2] >= '0' &&
                                  value[2] <= '9';
                    if (status_seen || regular_seen || !digits) malformed = true;
                    status_seen = true;
                    if (digits)
                        st->res->status_code =
                            (cwist_http_status_t)((value[0] - '0') * 100 + (value[1] - '0') * 10 +
                                                  (value[2] - '0'));
                } else if (name[0] == ':') {
                    malformed = true; /* no other response pseudo-header exists */
                } else {
                    regular_seen = true;
                    if (!h3c_regular_name_valid(name, name_len) ||
                        !h3c_field_value_valid(value, value_len) || h3c_connection_field(name) ||
                        (strcmp(name, "te") == 0 &&
                         (value_len != 8 || memcmp(value, "trailers", 8) != 0))) {
                        malformed = true;
                    } else if (strcmp(name, "content-length") == 0) {
                        size_t content_length;
                        if (h3c_parse_content_length(value, value_len, &content_length) != 0 ||
                            (st->has_content_length && st->content_length != content_length)) {
                            malformed = true;
                        } else {
                            st->has_content_length = true;
                            st->content_length = content_length;
                        }
                    }
                    if (!malformed) {
                        cwist_error_t header_err =
                            cwist_http_header_add(&st->res->headers, name, value);
                        if (!cwist_error_is_ok(&header_err)) malformed = true;
                        cwist_error_dispose(&header_err);
                    }
                }
                free(value);
                free(name);
            }
            if (st->res && st->has_content_length &&
                h3c_content_length_forbidden(st->res->status_code))
                malformed = true;
            if (!st->res || malformed || !status_seen) {
                if (st->res) cwist_http_response_destroy(st->res);
                st->res = NULL;
                h3c_hsi_discard(hset);
                st->headers_done = 1;
                lsquic_stream_close(stream);
                return;
            }
            if (st->res->status_code >= 100 && st->res->status_code < 200) {
                cwist_http_response_destroy(st->res);
                st->res = NULL;
                st->has_content_length = false;
                st->content_length = 0;
                h3c_hsi_discard(hset);
                return;
            }
            /* Ownership moved to us with lsquic_stream_get_hset(): lsquic
             * no longer discards the header set on stream teardown, so it
             * must be freed here (it is a ~68 KiB h3c_hset_t).  All header
             * name/value slices were copied out of decode_buf above. */
            h3c_hsi_discard(hset);
            st->headers_done = 1;
#ifdef CWIST_WEBTRANSPORT_CLIENT
            if (st->is_webtransport_connect) {
                cwist_http3_client *client =
                    (cwist_http3_client *)lsquic_conn_get_ctx(lsquic_stream_conn(stream));
                if (!client || !st->res || st->res->status_code < 200 ||
                    st->res->status_code >= 300) {
                    if (client && client->wt_connecting) client->wt_connecting->rejected = 1;
                    st->response_complete = 1;
                    st->response_ready = 1;
                    return;
                }
                struct lsquic_wt_connect_info info = {
                    .wtci_authority = client->host,
                    .wtci_path = st->req_path,
                    .wtci_draft = lsquic_wt_peer_draft(lsquic_stream_conn(stream)),
                };
                struct lsquic_wt_accept_params params = {
                    .wtap_wt_if = &h3c_wt_if,
                    .wtap_wt_if_ctx = client,
                    .wtap_connect_info = &info,
                };
                if (lsquic_wt_accept(stream, &params) != 0) {
                    if (client->wt_connecting) client->wt_connecting->rejected = 1;
                    st->response_ready = 1;
                }
                return;
            }
#endif
        }
    }

    while ((nread = h3c_read_body(stream, st, buf, sizeof(buf))) > 0) {
        if (st->resp_body_len > CWIST_HTTP_MAX_BODY_SIZE ||
            (size_t)nread > CWIST_HTTP_MAX_BODY_SIZE - st->resp_body_len) {
            lsquic_stream_close(stream);
            return;
        }
        size_t need = st->resp_body_len + (size_t)nread;
        if (need > st->resp_body_cap) {
            size_t new_cap = st->resp_body_cap ? st->resp_body_cap : 4096;
            while (new_cap < need) {
                if (new_cap > CWIST_HTTP_MAX_BODY_SIZE / 2) {
                    new_cap = CWIST_HTTP_MAX_BODY_SIZE;
                    break;
                }
                new_cap *= 2;
            }
            char *tmp = realloc(st->resp_body, new_cap);
            if (!tmp) {
                lsquic_stream_close(stream);
                return;
            }
            st->resp_body = tmp;
            st->resp_body_cap = new_cap;
        }
        memcpy(st->resp_body + st->resp_body_len, buf, (size_t)nread);
        st->resp_body_len += (size_t)nread;
    }

    if (nread == 0) {
        int status = st->res ? st->res->status_code : 0;
        if (!st->res || h3c_response_body_malformed(st, status)) {
            lsquic_stream_close(stream);
            return;
        }
        bool length_exception = st->req_method == CWIST_HTTP_HEAD || status == 304;
        if (st->has_content_length && !length_exception && st->content_length != st->resp_body_len) {
            lsquic_stream_close(stream);
            return;
        }
        if (st->resp_body_len > 0 && st->res->body) {
            cwist_error_t body_err =
                cwist_sstring_assign_len(st->res->body, st->resp_body, st->resp_body_len);
            if (!cwist_error_is_ok(&body_err)) {
                cwist_error_dispose(&body_err);
                lsquic_stream_close(stream);
                return;
            }
            cwist_error_dispose(&body_err);
        }
        st->response_complete = 1;
        st->response_ready = 1;
        lsquic_stream_wantread(stream, 0);
    }
}

/**
 * @brief lsquic stream write callback: serialize and send the request.
 *
 * Builds the QPACK pseudo-headers (:method, :path, :scheme, :authority and
 * optional extra headers) plus the request body, and hands them to lsquic.
 * Afterwards the write side is shut down (FIN) and the stream switches to
 * read mode unless the request expects an interim response. No-op once
 * @p st_h ->write_done is set.
 *
 * @param stream   The lsquic stream to write the request on.
 * @param st_h     Per-stream context (h3c_stream_ctx_t).
 */
static void h3c_on_write(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    h3c_stream_ctx_t *st = (h3c_stream_ctx_t *)st_h;
    if (!st || st->write_done) return;

    int has_body = (st->req_body && st->req_body_len > 0);
    if (!st->headers_sent) {
        /* Send request headers */
        struct lsxpack_header headers_arr[64];
        char hbuf[8192];
        h3_hdr_out hdrs = {.arr = headers_arr, .max = 64, .buf = hbuf, .cap = sizeof(hbuf)};

        const char *method_str = cwist_http_method_to_string(st->req_method);
        cwist_http3_client *client =
            (cwist_http3_client *)lsquic_conn_get_ctx(lsquic_stream_conn(stream));
        char authority[300];
        const char *ahost = client && client->host ? client->host : "localhost";
        bool v6 = strchr(ahost, ':') != NULL && ahost[0] != '[';
        int an;
        if (client && client->port && client->port != 443) {
            an = snprintf(authority, sizeof(authority), v6 ? "[%s]:%u" : "%s:%u", ahost,
                          (unsigned)client->port);
        } else {
            an = snprintf(authority, sizeof(authority), v6 ? "[%s]" : "%s", ahost);
        }
        const char *req_path = st->req_path ? st->req_path : "/";
        size_t req_path_len = strlen(req_path);
        if (an < 0 || (size_t)an >= sizeof(authority) ||
            !h3c_field_value_valid(authority, (size_t)an) ||
            memchr(authority, '\t', (size_t)an) != NULL ||
            !h3c_field_value_valid(req_path, req_path_len) ||
            memchr(req_path, '\t', req_path_len) != NULL ||
            !h3_hdr_out_add_str(&hdrs, ":method", method_str && *method_str ? method_str : "GET") ||
            !h3_hdr_out_add(&hdrs, ":path", 5, req_path, req_path_len) ||
            !h3_hdr_out_add(&hdrs, ":authority", 10, authority, (size_t)an) ||
            !h3_hdr_out_add_str(&hdrs, ":scheme", "https")) {
            lsquic_stream_close(stream);
            return;
        }

        cwist_http_header_node *node = st->req_headers;
        while (node && hdrs.count < hdrs.max) {
            if (!node->key || !node->key->data || !node->value || !node->value->data) {
                node = node->next;
                continue;
            }
            const char *name = node->key->data;
            const char *value = node->value->data;
            size_t nlen = node->key->size;
            size_t vlen = node->value->size;
            if ((nlen == 7 && strncasecmp(name, ":method", nlen) == 0) ||
                (nlen == 5 && strncasecmp(name, ":path", nlen) == 0) ||
                (nlen == 10 && strncasecmp(name, ":authority", nlen) == 0) ||
                (nlen == 7 && strncasecmp(name, ":scheme", nlen) == 0)) {
                node = node->next;
                continue;
            }
            if (!h3c_field_value_valid(value, vlen)) {
                lsquic_stream_close(stream);
                return;
            }
            if (name[0] == ':') {
                if (strcmp(name, ":protocol") != 0 || st->req_method != CWIST_HTTP_CONNECT) {
                    lsquic_stream_close(stream);
                    return;
                }
            } else {
                if (!h3c_regular_name_valid(name, nlen) || h3c_connection_field(name) ||
                    (strcmp(name, "te") == 0 &&
                     (vlen != 8 || memcmp(value, "trailers", 8) != 0))) {
                    lsquic_stream_close(stream);
                    return;
                }
                if (strcasecmp(name, "host") == 0 && strcmp(value, authority) != 0) {
                    lsquic_stream_close(stream);
                    return;
                }
                if (strcasecmp(name, "content-length") == 0) {
                    size_t content_length;
                    if (h3c_parse_content_length(value, vlen, &content_length) != 0 ||
                        content_length != st->req_body_len) {
                        lsquic_stream_close(stream);
                        return;
                    }
                }
                if (strcasecmp(name, "host") == 0) {
                    node = node->next;
                    continue;
                }
            }
            if (!h3_hdr_out_add(&hdrs, name, nlen, value, vlen)) {
                lsquic_stream_close(stream);
                return;
            }
            node = node->next;
        }
        if (node) {
            lsquic_stream_close(stream);
            return;
        }

        lsquic_http_headers_t headers = {
            .count = (unsigned)hdrs.count,
            .headers = headers_arr,
        };

        errno = 0;
        if (lsquic_stream_send_headers(stream, &headers, !has_body) != 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            lsquic_stream_close(stream);
            return;
        }
        st->headers_sent = 1;
    }

    if (has_body) {
        while (st->req_body_sent < st->req_body_len) {
            errno = 0;
            ssize_t n = lsquic_stream_write(stream, st->req_body + st->req_body_sent,
                                            st->req_body_len - st->req_body_sent);
            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) return;
                lsquic_stream_close(stream);
                return;
            }
            if (n == 0) return;
            st->req_body_sent += (size_t)n;
        }
        lsquic_stream_shutdown(stream, 1);
        st->write_done = 1;
        lsquic_stream_wantwrite(stream, 0);
        lsquic_stream_wantread(stream, 1);
    } else {
        st->write_done = 1;
        /* lsquic ignores the eos argument of lsquic_stream_send_headers()
         * for IETF QUIC; shut down the write side explicitly so the server
         * sees FIN on a bodyless request.  A WebTransport CONNECT
         * stays open: closing the request would end the session. */
#ifdef CWIST_WEBTRANSPORT_CLIENT
        if (st->is_webtransport_connect)
            lsquic_stream_flush(stream); /* no FIN to push the HEADERS out */
        else
#endif
            lsquic_stream_shutdown(stream, 1);
        lsquic_stream_wantwrite(stream, 0);
        lsquic_stream_wantread(stream, 1);
    }
}

static void h3c_stream_ctx_free(h3c_stream_ctx_t *st) {
    if (st->res) cwist_http_response_destroy(st->res);
    free(st->req_path);
    free(st->req_body);
    free(st->resp_body);
    free(st);
}

/**
 * @brief lsquic stream close callback: complete the request and free state.
 *
 * Marks the stream closed and signals @p st_h ->response_ready to wake any
 * waiter on the client condition variable, and detaches the stream from the
 * client's active_stream pointer.  The close itself says nothing about
 * response completeness: cwist_http3_client_request() only reports success
 * when h3c_on_read() observed end-of-stream, so an early close (peer reset,
 * truncated headers) surfaces as an error instead of a NULL response.
 *
 * The context is freed here unless the request thread is still waiting on
 * it; in that case the request path frees it once it has observed the close.
 *
 * @param stream   The lsquic stream being closed.
 * @param st_h     Per-stream context (h3c_stream_ctx_t); may be NULL.
 */
static void h3c_on_close(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    h3c_stream_ctx_t *st = (h3c_stream_ctx_t *)st_h;
    if (!st) return;
    cwist_http3_client *client =
        (cwist_http3_client *)lsquic_conn_get_ctx(lsquic_stream_conn(stream));
    lsquic_stream_set_ctx(stream, NULL);
    pthread_mutex_lock(&client->mtx);
    st->stream_closed = 1;
    st->response_ready = 1;
    if (client->active_stream == st) {
        client->active_stream = NULL;
    }
    pthread_cond_broadcast(&client->cond);
    int defer_free = st->request_waiting;
    pthread_mutex_unlock(&client->mtx);
    if (!defer_free) {
        h3c_stream_ctx_free(st);
    }
}

/**
 * @brief lsquic datagram-write callback: emit one pending outgoing datagram.
 *
 * Copies the complete client-held pending datagram (protected by dgram_mtx)
 * into lsquic's buffer, frees the stored copy, and clears the pending flag.
 * An entry that no longer fits is discarded whole rather than truncated.
 *
 * @param conn   The lsquic connection asking for a datagram.
 * @param buf    Destination buffer provided by lsquic.
 * @param len    Capacity of @p buf in bytes.
 * @return Number of bytes written to @p buf, or 0 if nothing was emitted.
 */
static ssize_t h3c_on_dg_write(lsquic_conn_t *conn, void *buf, size_t len) {
    cwist_http3_client *client = (cwist_http3_client *)lsquic_conn_get_ctx(conn);
    if (!client) return 0;
    pthread_mutex_lock(&client->dgram_mtx);
    if (client->out_dgram.pending && client->out_dgram.data && client->out_dgram.len > 0) {
        ssize_t written = 0;
        if (client->out_dgram.len <= len) {
            memcpy(buf, client->out_dgram.data, client->out_dgram.len);
            written = (ssize_t)client->out_dgram.len;
        }
        free(client->out_dgram.data);
        client->out_dgram.data = NULL;
        client->out_dgram.len = 0;
        client->out_dgram.pending = 0;
        lsquic_conn_set_min_datagram_size(conn, 0);
        lsquic_conn_want_datagram_write(conn, 0);
        pthread_mutex_unlock(&client->dgram_mtx);
        return written;
    }
    pthread_mutex_unlock(&client->dgram_mtx);
    return 0;
}

/**
 * @brief lsquic datagram-received callback: store one incoming datagram.
 *
 * Takes ownership of the datagram payload by copying it into the client's
 * in_dgram slot (protected by dgram_mtx), replacing any previously received
 * datagram that was not yet consumed, and sets the ready flag so the
 * receiving thread can pick it up.
 *
 * @param conn   The lsquic connection the datagram arrived on.
 * @param buf    Pointer to the datagram payload.
 * @param len    Payload length in bytes.
 */
static void h3c_on_datagram(lsquic_conn_t *conn, const void *buf, size_t len) {
    cwist_http3_client *client = (cwist_http3_client *)lsquic_conn_get_ctx(conn);
    if (!client || !buf || len == 0) return;
    pthread_mutex_lock(&client->dgram_mtx);
    if (client->in_dgram.data) free(client->in_dgram.data);
    client->in_dgram.data = malloc(len);
    if (client->in_dgram.data) {
        memcpy(client->in_dgram.data, buf, len);
        client->in_dgram.len = len;
        client->in_dgram.ready = 1;
    }
    pthread_mutex_unlock(&client->dgram_mtx);
}

static const struct lsquic_stream_if h3c_stream_if = {
    .on_new_conn = h3c_on_new_conn,
    .on_conn_closed = h3c_on_conn_closed,
    .on_new_stream = h3c_on_new_stream,
    .on_read = h3c_on_read,
    .on_write = h3c_on_write,
    .on_close = h3c_on_close,
    .on_dg_write = h3c_on_dg_write,
    .on_datagram = h3c_on_datagram,
};

/* ------------------------------------------------------------------ */
/* I/O loop helper                                                    */
/* ------------------------------------------------------------------ */

static int h3c_retry_backoff_ms(int base_ms, unsigned int attempt) {
    if (base_ms <= 0) return 0;
    unsigned int shift = attempt - 1;
    if (base_ms >= 30000 || shift >= 15) return 30000;
    unsigned int factor = 1u << shift;
    if ((unsigned int)base_ms > 30000u / factor) return 30000;
    return (int)((unsigned int)base_ms * factor);
}

/**
 * @brief Run one iteration of the QUIC I/O loop.
 *
 * Computes how long lsquic wants to wait until its next timer (bounded to
 * [0, 1s]), polls the UDP socket for that interval, feeds any received
 * datagram into lsquic_engine_packet_in(), and finally runs
 * lsquic_engine_process_conns() to advance all connections.
 *
 * @param client      The HTTP/3 client whose engine and socket are polled.
 * @param timeout_ms  Desired poll timeout in milliseconds; values <= 0
 *                    fall back to 1 ms.
 */
/* Datagrams read per wakeup before the engine processes them. */
#define H3C_RECV_BATCH 64

static void h3c_process_io(cwist_http3_client *client, int timeout_ms) {
    lsquic_engine_t *engine = client->engine;
    int diff = timeout_ms * 1000; /* microseconds */
    if (diff <= 0) diff = 1000;
    int tick;
    if (lsquic_engine_earliest_adv_tick(engine, &tick) && tick < diff) diff = tick < 0 ? 0 : tick;
    /* Round up: truncating a sub-millisecond deadline to 0 turned the
     * caller's wait loop into a busy spin until the deadline passed. */
    int wait_ms = (diff + 999) / 1000;

    struct pollfd pfd = {.fd = client->udp_fd, .events = POLLIN};
    int pret = poll(&pfd, 1, wait_ms);

    if (pret > 0 && (pfd.revents & POLLIN)) {
        unsigned char buf[65535];
        for (int i = 0; i < H3C_RECV_BATCH; i++) {
            struct sockaddr_storage peer_addr;
            socklen_t peer_addr_len = sizeof(peer_addr);
            ssize_t nr = recvfrom(client->udp_fd, buf, sizeof(buf), MSG_DONTWAIT,
                                  (struct sockaddr *)&peer_addr, &peer_addr_len);
            if (nr <= 0) break;
            lsquic_engine_packet_in(engine, buf, (size_t)nr,
                                    client->local_addr_len ? (struct sockaddr *)&client->local_addr
                                                           : NULL,
                                    (struct sockaddr *)&peer_addr, NULL, 0);
        }
    }

    lsquic_engine_process_conns(engine);
}

/* True while @p status still allows a new request stream on the connection. */
static bool h3c_conn_usable(enum LSQUIC_CONN_STATUS status) {
    return status == LSCONN_ST_HSK_IN_PROGRESS || status == LSCONN_ST_CONNECTED;
}

/**
 * @brief Close the client's connection and wait until the engine reaps it.
 *
 * h3c_on_conn_closed() clears client->conn. A connection that does not
 * close in an orderly way within about two seconds is aborted.
 */
static void h3c_drop_conn(cwist_http3_client *client) {
    if (!client->conn) return;
    lsquic_conn_close(client->conn);
    for (int i = 0; i < 100 && client->conn; ++i) h3c_process_io(client, 20);
    if (client->conn) {
        lsquic_conn_abort(client->conn);
        for (int i = 0; i < 100 && client->conn; ++i) h3c_process_io(client, 20);
    }
    client->conn = NULL;
}

/**
 * @brief lsquic SSL-context callback: hand lsquic the client SSL_CTX.
 *
 * Returns the client-configured SSL_CTX so the QUIC handshake honors the
 * client's trust store and verify mode.
 *
 * @param peer_ctx   The cwist_http3_client registered as peer context.
 * @param local      Unused.
 * @return The client's SSL_CTX, or NULL if @p peer_ctx is NULL.
 */
static SSL_CTX *h3c_get_ssl_ctx(void *peer_ctx, const struct sockaddr *local) {
    (void)local;
    cwist_http3_client *client = peer_ctx;
    return client ? client->ssl_ctx : NULL;
}

/* ------------------------------------------------------------------ */
/* Client API                                                         */
/* ------------------------------------------------------------------ */

cwist_http3_client *cwist_http3_client_create(void) {
    h3c_global_init();

    cwist_http3_client *client = calloc(1, sizeof(*client));
    if (!client) {
        h3c_global_cleanup();
        return NULL;
    }

    client->udp_fd = -1;
    client->timeout_ms = 30000;
    client->max_retries = 0;
    client->retry_delay_ms = 1000;
    client->conn_timeout_ms = 5000;
    pthread_mutex_init(&client->mtx, NULL);
    pthread_cond_init(&client->cond, NULL);
    pthread_mutex_init(&client->dgram_mtx, NULL);

    const SSL_METHOD *method = TLS_method();
    client->ssl_ctx = SSL_CTX_new(method);
    if (!client->ssl_ctx) {
        pthread_mutex_destroy(&client->dgram_mtx);
        pthread_mutex_destroy(&client->mtx);
        pthread_cond_destroy(&client->cond);
        free(client);
        h3c_global_cleanup();
        return NULL;
    }

    SSL_CTX_set_min_proto_version(client->ssl_ctx, TLS1_3_VERSION);
    SSL_CTX_set_max_proto_version(client->ssl_ctx, TLS1_3_VERSION);
    /* Secure default: verify the peer certificate chain and hostname
     * (SNI set by lsquic also feeds BoringSSL's X509_VERIFY_PARAM host
     * check).  cwist_http3_client_set_insecure() opts out explicitly. */
    SSL_CTX_set_verify(client->ssl_ctx, SSL_VERIFY_PEER, NULL);
    SSL_CTX_set_default_verify_paths(client->ssl_ctx);

    struct lsquic_engine_settings settings;
    lsquic_engine_init_settings(&settings, LSENG_HTTP);
    settings.es_versions = (1 << LSQVER_I001) | (1 << LSQVER_I002);
    settings.es_ping_period = 15;
    settings.es_noprogress_timeout = 30;
    settings.es_ecn = 1;
    settings.es_pace_packets = 1;
    settings.es_optimistic_nat = 1;
    settings.es_datagrams = client->datagram_enabled ? 1 : 0;
#ifdef CWIST_WEBTRANSPORT_CLIENT
    settings.es_webtransport = 1;
    settings.es_max_webtransport_sessions = 4;
    settings.es_http_datagrams = 1;
    settings.es_reset_stream_at = 1;
#endif

    char err_buf[256];
    if (lsquic_engine_check_settings(&settings, LSENG_HTTP, err_buf, sizeof(err_buf)) != 0) {
        fprintf(stderr, "[HTTP/3-CLIENT] Invalid engine settings: %s\n", err_buf);
        SSL_CTX_free(client->ssl_ctx);
        pthread_mutex_destroy(&client->mtx);
        pthread_cond_destroy(&client->cond);
        free(client);
        h3c_global_cleanup();
        return NULL;
    }

    struct lsquic_engine_api api = {
        .ea_stream_if = &h3c_stream_if,
        .ea_stream_if_ctx = client,
        .ea_packets_out = h3c_packets_out,
        .ea_packets_out_ctx = client,
        .ea_get_ssl_ctx = h3c_get_ssl_ctx,
        .ea_hsi_if = &h3c_hset_if,
        .ea_hsi_ctx = NULL,
        .ea_settings = &settings,
        .ea_alpn = "h3",
    };

    client->engine = lsquic_engine_new(LSENG_HTTP, &api);
    if (!client->engine) {
        SSL_CTX_free(client->ssl_ctx);
        pthread_mutex_destroy(&client->mtx);
        pthread_cond_destroy(&client->cond);
        free(client);
        h3c_global_cleanup();
        return NULL;
    }

    return client;
}

static void h3c_dgram_reset(cwist_http3_client *client) {
    pthread_mutex_lock(&client->dgram_mtx);
    free(client->out_dgram.data);
    client->out_dgram.data = NULL;
    client->out_dgram.len = 0;
    client->out_dgram.pending = 0;
    free(client->in_dgram.data);
    client->in_dgram.data = NULL;
    client->in_dgram.len = 0;
    client->in_dgram.ready = 0;
    pthread_mutex_unlock(&client->dgram_mtx);
}

void cwist_http3_client_destroy(cwist_http3_client *client) {
    if (!client) return;
    if (client->engine) {
        lsquic_engine_destroy(client->engine);
    }
    if (client->ssl_ctx) {
        SSL_CTX_free(client->ssl_ctx);
    }
    if (client->udp_fd >= 0) {
        close(client->udp_fd);
    }
    free(client->host);
#ifdef CWIST_WEBTRANSPORT_CLIENT
    free(client->wt_connecting);
#endif
    h3c_dgram_reset(client);
    pthread_mutex_destroy(&client->dgram_mtx);
    pthread_mutex_destroy(&client->mtx);
    pthread_cond_destroy(&client->cond);
    free(client);
    h3c_global_cleanup();
}

int cwist_http3_client_set_server(cwist_http3_client *client, const char *host, uint16_t port) {
    if (!client || !host) return -1;
    if (client->host && client->port == port && strcmp(client->host, host) == 0) return 0;

    char *copy = strdup(host);
    if (!copy) return -1; /* keep the previous server */

    h3c_drop_conn(client);
    h3c_dgram_reset(client);
    if (client->udp_fd >= 0) {
        close(client->udp_fd);
        client->udp_fd = -1;
    }
    memset(&client->peer_addr, 0, sizeof(client->peer_addr));
    memset(&client->local_addr, 0, sizeof(client->local_addr));
    client->peer_addr_len = 0;
    client->local_addr_len = 0;

    free(client->host);
    client->host = copy;
    client->port = port;
    return 0;
}

int cwist_http3_client_set_ca_bundle(cwist_http3_client *client, const char *ca_path) {
    if (!client || !client->ssl_ctx) return -1;
    /* Replace the trust store instead of appending so previously trusted CAs
     * do not stay valid after switching bundles or resetting to defaults. */
    X509_STORE *store = X509_STORE_new();
    if (!store) return -1;
    if (ca_path) {
        if (X509_STORE_load_locations(store, ca_path, NULL) != 1) {
            X509_STORE_free(store);
            return -1;
        }
    } else {
        if (X509_STORE_set_default_paths(store) != 1) {
            X509_STORE_free(store);
            return -1;
        }
    }
    SSL_CTX_set_cert_store(client->ssl_ctx, store);
    return 0;
}

void cwist_http3_client_set_insecure(cwist_http3_client *client, int enabled) {
    if (!client || !client->ssl_ctx) return;
    SSL_CTX_set_verify(client->ssl_ctx, enabled ? SSL_VERIFY_NONE : SSL_VERIFY_PEER, NULL);
}

void cwist_http3_client_set_timeout_ms(cwist_http3_client *client, int timeout_ms) {
    if (client && timeout_ms >= 0) client->timeout_ms = timeout_ms;
}

void cwist_http3_client_enable_0rtt(cwist_http3_client *client, int enabled) {
    if (!client || !client->ssl_ctx) return;
    SSL_CTX_set_early_data_enabled(client->ssl_ctx, enabled ? 1 : 0);
}

void cwist_http3_client_enable_datagrams(cwist_http3_client *client, int enabled) {
    if (client) client->datagram_enabled = enabled;
}

/* ------------------------------------------------------------------ */
/* Synchronous request                                                */
/* ------------------------------------------------------------------ */

cwist_error_t cwist_http3_client_request(cwist_http3_client *client, const char *path,
                                         cwist_http_method_t method,
                                         cwist_http_header_node *headers, const char *body,
                                         size_t body_len, cwist_http_response **out_response) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!client || !client->engine || !client->host || !path || !out_response) {
        err.error.err_i16 = -1;
        return err;
    }

    *out_response = NULL;

    /* Create UDP socket if needed */
    if (client->udp_fd < 0) {
        client->udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (client->udp_fd < 0) {
            err.error.err_i16 = -1;
            return err;
        }
        int flags = fcntl(client->udp_fd, F_GETFL, 0);
        if (flags >= 0) fcntl(client->udp_fd, F_SETFL, flags | O_NONBLOCK);
    }

    /* Resolve host if not already done */
    if (client->peer_addr_len == 0) {
        struct addrinfo hints = {0}, *res = NULL;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        char port_str[8];
        snprintf(port_str, sizeof(port_str), "%u", client->port);
        if (getaddrinfo(client->host, port_str, &hints, &res) != 0 || !res) {
            err.error.err_i16 = -1;
            return err;
        }
        memcpy(&client->peer_addr, res->ai_addr, res->ai_addrlen);
        client->peer_addr_len = res->ai_addrlen;
        freeaddrinfo(res);
    }

    /* lsquic dereferences the local address in client mode
     * (ietf_full_conn_ci_record_addrs), so a NULL local_sa segfaults.
     * Connect the UDP socket to the peer and learn the local endpoint. */
    if (client->local_addr_len == 0) {
        if (connect(client->udp_fd, (struct sockaddr *)&client->peer_addr, client->peer_addr_len) !=
            0) {
            err.error.err_i16 = -1;
            return err;
        }
        client->local_addr_len = sizeof(client->local_addr);
        if (getsockname(client->udp_fd, (struct sockaddr *)&client->local_addr,
                        &client->local_addr_len) != 0) {
            client->local_addr_len = 0;
            err.error.err_i16 = -1;
            return err;
        }
    }

    /* ---------------------------------------------------------------- */
    /* Retry loop with exponential backoff                               */
    /* ---------------------------------------------------------------- */
    unsigned int attempt = 0;
    unsigned int max_attempts = (unsigned int)client->max_retries + 1u;
    while (attempt < max_attempts) {
        /* Ensure connection is healthy */
        if (client->conn) {
            /* Any other status (failed, closing, going away, aborted) takes
             * no new stream: connect again. */
            if (!h3c_conn_usable(lsquic_conn_status(client->conn, NULL, 0))) {
                client->conn = NULL; /* lsquic will clean it up via engine */
            }
        }

        if (!client->conn) {
            client->conn = lsquic_engine_connect(client->engine, N_LSQVER,
                                                 (struct sockaddr *)&client->local_addr,
                                                 (struct sockaddr *)&client->peer_addr, client,
                                                 NULL, client->host, 0, NULL, 0, NULL, 0);
            if (!client->conn) {
                err.error.err_i16 = -1;
                goto retry_backoff;
            }
        }

        /* Request a new stream */
        pthread_mutex_lock(&client->mtx);
        client->active_stream = NULL;
        pthread_mutex_unlock(&client->mtx);
        lsquic_conn_make_stream(client->conn);

        /* I/O loop until stream is created */
        struct timespec stream_deadline;
        clock_gettime(CLOCK_MONOTONIC, &stream_deadline);
        stream_deadline.tv_sec += client->conn_timeout_ms / 1000;
        stream_deadline.tv_nsec += (client->conn_timeout_ms % 1000) * 1000000;
        if (stream_deadline.tv_nsec >= 1000000000) {
            stream_deadline.tv_sec++;
            stream_deadline.tv_nsec -= 1000000000;
        }
        h3c_stream_ctx_t *st = NULL;
        while (!st) {
            /* On an established connection lsquic_conn_make_stream() creates
             * the stream synchronously: look before waiting, or every
             * request first sat out an I/O wait (about 1 ms). */
            pthread_mutex_lock(&client->mtx);
            st = client->active_stream;
            pthread_mutex_unlock(&client->mtx);
            if (st) break;
            h3c_process_io(client, 100);
            pthread_mutex_lock(&client->mtx);
            st = client->active_stream;
            pthread_mutex_unlock(&client->mtx);
            if (st) break;
            /* Fail fast when the handshake is dead (e.g. certificate
             * verification failure) instead of waiting out the timeout.
             * h3c_on_conn_closed() NULLs client->conn once the engine
             * tears the connection down. */
            if (!client->conn) break;
            if (!h3c_conn_usable(lsquic_conn_status(client->conn, NULL, 0))) {
                /* The engine owns and may already have destroyed the failed
                 * connection; drop our pointer before the next attempt. */
                client->conn = NULL;
                break;
            }
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec > stream_deadline.tv_sec ||
                (now.tv_sec == stream_deadline.tv_sec && now.tv_nsec >= stream_deadline.tv_nsec)) {
                break;
            }
        }
        if (!st) {
            /* No stream within the connect timeout: the handshake did not
             * finish. Leaving the half-open connection in place made the
             * next attempt and the next request wait on it again, and kept
             * the client "connected" for the setters that need it idle. */
            h3c_drop_conn(client);
            err.error.err_i16 = -1;
            goto retry_backoff;
        }

        st->req_path = strdup(path);
        if (!st->req_path) {
            err.error.err_i16 = -1;
            pthread_mutex_lock(&client->mtx);
            if (client->active_stream == st) {
                client->active_stream = NULL;
            }
            st->request_waiting = 0;
            int aborted = st->stream_closed;
            pthread_mutex_unlock(&client->mtx);
            if (aborted) {
                h3c_stream_ctx_free(st);
            } else {
                lsquic_stream_close(st->stream);
            }
            goto retry_backoff;
        }
        st->req_method = method;
        st->req_headers = headers;
#ifdef CWIST_WEBTRANSPORT_CLIENT
        for (cwist_http_header_node *header = headers; header; header = header->next) {
            if (header->key && header->value && header->key->data && header->value->data &&
                strcasecmp(header->key->data, ":protocol") == 0 &&
                strcasecmp(header->value->data, "webtransport") == 0) {
                st->is_webtransport_connect = 1;
                break;
            }
        }
#endif

        /* Store request body */
        if (body && body_len > 0) {
            st->req_body = malloc(body_len);
            if (!st->req_body) {
                err.error.err_i16 = -1;
                pthread_mutex_lock(&client->mtx);
                if (client->active_stream == st) {
                    client->active_stream = NULL;
                }
                st->request_waiting = 0;
                int aborted = st->stream_closed;
                pthread_mutex_unlock(&client->mtx);
                if (aborted) {
                    h3c_stream_ctx_free(st);
                } else {
                    lsquic_stream_close(st->stream);
                }
                goto retry_backoff;
            }
            memcpy(st->req_body, body, body_len);
            st->req_body_len = body_len;
        }

        /* All request fields are in place: arm the write side and send the
         * request now, not at the next advisory tick. */
        pthread_mutex_lock(&client->mtx);
        st->request_waiting = 1;
        pthread_mutex_unlock(&client->mtx);
        lsquic_stream_wantwrite(st->stream, 1);
        lsquic_engine_process_conns(client->engine);

        /* I/O loop until response is ready or timeout */
        struct timespec deadline;
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_sec += client->timeout_ms / 1000;
        deadline.tv_nsec += (client->timeout_ms % 1000) * 1000000;
        if (deadline.tv_nsec >= 1000000000) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000;
        }

        pthread_mutex_lock(&client->mtx);
        while (!st->response_ready) {
            pthread_mutex_unlock(&client->mtx);
            h3c_process_io(client, 100);
            pthread_mutex_lock(&client->mtx);
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec > deadline.tv_sec ||
                (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec)) {
                break;
            }
        }
        pthread_mutex_unlock(&client->mtx);

        if (st->response_ready && st->response_complete && st->res) {
            *out_response = st->res;
            st->res = NULL; /* Transfer ownership */
            pthread_mutex_lock(&client->mtx);
            st->request_waiting = 0;
            int closed = st->stream_closed;
            pthread_mutex_unlock(&client->mtx);
            if (closed) {
                /* h3c_on_close() ran while we were waiting and deferred
                 * the context free to this thread. */
                h3c_stream_ctx_free(st);
            }
            err.error.err_i16 = 0;
            return err;
        }

        /* Timeout or aborted stream: close the stream so lsquic releases the
         * context via h3c_on_close.  Freeing it here would leave lsquic
         * holding a dangling stream ctx (use-after-free on the next event).
         * When the close callback already ran, it deferred the free to us. */
        err.error.err_i16 = -1;
        pthread_mutex_lock(&client->mtx);
        if (client->active_stream == st) {
            client->active_stream = NULL;
        }
        st->request_waiting = 0;
        int aborted = st->stream_closed;
        pthread_mutex_unlock(&client->mtx);
        if (st->res) {
            cwist_http_response_destroy(st->res);
            st->res = NULL;
        }
        if (aborted) {
            h3c_stream_ctx_free(st);
        } else {
            lsquic_stream_close(st->stream);
        }

    retry_backoff:
        attempt++;
        if (attempt < max_attempts && client->retry_delay_ms > 0) {
            int backoff = h3c_retry_backoff_ms(client->retry_delay_ms, attempt);
            if (backoff > 0) {
                struct timespec ts = {
                    .tv_sec = backoff / 1000,
                    .tv_nsec = (long)(backoff % 1000) * 1000000L,
                };
                while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
            }
        }
    }

    return err;
}

/* ------------------------------------------------------------------ */
/* Datagram API (RFC 9221)                                            */
/* ------------------------------------------------------------------ */

int cwist_http3_client_send_datagram(cwist_http3_client *client, const void *data, size_t len) {
    if (!client || !client->conn || !data || len == 0) return -1;
    if (!client->datagram_enabled) return -1;

    pthread_mutex_lock(&client->dgram_mtx);
    if (client->out_dgram.pending) {
        pthread_mutex_unlock(&client->dgram_mtx);
        return -1;
    }
    size_t previous_min = lsquic_conn_get_min_datagram_size(client->conn);
    if (lsquic_conn_set_min_datagram_size(client->conn, len) != 0) {
        pthread_mutex_unlock(&client->dgram_mtx);
        return -1;
    }
    client->out_dgram.data = malloc(len);
    if (!client->out_dgram.data) {
        lsquic_conn_set_min_datagram_size(client->conn, previous_min);
        pthread_mutex_unlock(&client->dgram_mtx);
        return -1;
    }
    memcpy(client->out_dgram.data, data, len);
    client->out_dgram.len = len;
    client->out_dgram.pending = 1;
    pthread_mutex_unlock(&client->dgram_mtx);

    lsquic_conn_want_datagram_write(client->conn, 1);
    return 0;
}

ssize_t cwist_http3_client_recv_datagram(cwist_http3_client *client, void *buf, size_t len) {
    if (!client || !buf || len == 0) return -1;

    pthread_mutex_lock(&client->dgram_mtx);
    if (!client->in_dgram.ready || !client->in_dgram.data) {
        pthread_mutex_unlock(&client->dgram_mtx);
        return -1;
    }
    if (len < client->in_dgram.len) {
        pthread_mutex_unlock(&client->dgram_mtx);
        errno = EMSGSIZE;
        return -1;
    }
    size_t to_copy = client->in_dgram.len;
    memcpy(buf, client->in_dgram.data, to_copy);
    free(client->in_dgram.data);
    client->in_dgram.data = NULL;
    client->in_dgram.len = 0;
    client->in_dgram.ready = 0;
    pthread_mutex_unlock(&client->dgram_mtx);
    return (ssize_t)to_copy;
}
/* ------------------------------------------------------------------ */
/* Resilience knobs                                                   */
/* ------------------------------------------------------------------ */

void cwist_http3_client_set_max_retries(cwist_http3_client *client, int max_retries) {
    if (client) client->max_retries = max_retries > 0 ? max_retries : 0;
}

void cwist_http3_client_set_retry_delay_ms(cwist_http3_client *client, int delay_ms) {
    if (client) client->retry_delay_ms = delay_ms > 0 ? delay_ms : 0;
}

void cwist_http3_client_set_conn_timeout_ms(cwist_http3_client *client, int timeout_ms) {
    if (client) client->conn_timeout_ms = timeout_ms > 0 ? timeout_ms : 5000;
}
