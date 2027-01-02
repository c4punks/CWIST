/**
 * @file http3_wt.c
 * @brief WebTransport server session/stream callbacks, handles, and public APIs.
 */

#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#elif !defined(__FreeBSD__) && !defined(__NetBSD__) && !defined(__OpenBSD__) && \
    !defined(__DragonFly__)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif
#include "http3_internal.h"

#ifdef CWIST_WEBTRANSPORT_SERVER
/**
 * @brief Allocate a new typed WebTransport handle wrapping @p ptr.
 * @param kind Handle kind tag (session or stream).
 * @param ptr Underlying lsquic object to wrap; must not be NULL.
 * @return The new handle, or NULL if @p ptr is NULL or allocation fails.
 */
static cwist_wt_handle_t *cwist_wt_handle_new(cwist_wt_handle_kind_t kind, void *ptr) {
    if (!ptr) return NULL;
    cwist_wt_handle_t *handle = calloc(1, sizeof(*handle));
    if (!handle) return NULL;
    handle->magic = CWIST_WT_HANDLE_MAGIC;
    handle->version = CWIST_WT_HANDLE_VERSION;
    handle->kind = (uint16_t)kind;
    handle->ptr = ptr;
    return handle;
}

/**
 * @brief Free a handle and, recursively, all of its child handles.
 * Detaches the handle from its parent's child list first.  Safe to call
 * with NULL.
 * @param Handle to free; ownership is consumed.
 */
void cwist_h3_priv_wt_handle_free(cwist_wt_handle_t *handle) {
    if (!handle) return;
    while (handle->first_child) {
        cwist_wt_handle_t *next = handle->first_child;
        handle->first_child = next->next_sibling;
        next->magic = 0;
        next->ptr = NULL;
        next->parent = NULL;
        next->first_child = NULL;
        next->next_sibling = NULL;
        free(next);
    }
    if (handle->parent) {
        cwist_wt_handle_t **link = &handle->parent->first_child;
        while (*link) {
            if (*link == handle) {
                *link = handle->next_sibling;
                break;
            }
            link = &(*link)->next_sibling;
        }
    }
    handle->magic = 0;
    handle->ptr = NULL;
    handle->parent = NULL;
    handle->first_child = NULL;
    handle->next_sibling = NULL;
    free(handle);
}

/**
 * @brief Validate an opaque pointer and cast it to a typed handle.
 * Checks the magic, version, kind tag, and wrapped pointer.
 * @param handle Opaque pointer supplied by the application.
 * @param kind Expected handle kind.
 * @return The typed handle, or NULL if any validation check fails.
 */
static cwist_wt_handle_t *cwist_wt_handle_cast(void *handle, cwist_wt_handle_kind_t kind) {
    cwist_wt_handle_t *h = (cwist_wt_handle_t *)handle;
    if (!h || h->magic != CWIST_WT_HANDLE_MAGIC || h->version != CWIST_WT_HANDLE_VERSION ||
        h->kind != (uint16_t)kind || !h->ptr) {
        return NULL;
    }
    return h;
}

/**
 * @brief Resolve an opaque handle to its underlying lsquic stream.
 * @return The wrapped lsquic_stream_t*, or NULL if @p handle is not a valid
 *         stream-kind handle.  Not owned by the caller.
 */
static lsquic_stream_t *cwist_wt_handle_stream(void *handle) {
    cwist_wt_handle_t *h = cwist_wt_handle_cast(handle, CWIST_WT_HANDLE_STREAM);
    return h ? (lsquic_stream_t *)h->ptr : NULL;
}

#ifdef CWIST_WT_SESSION_API
/**
 * @brief Resolve an opaque handle to its underlying WebTransport session.
 * @return The wrapped lsquic_wt_session_t*, or NULL if @p handle is not a
 *         valid session-kind handle.  Not owned by the caller.
 */
static lsquic_wt_session_t *cwist_wt_handle_session(void *handle) {
    cwist_wt_handle_t *h = cwist_wt_handle_cast(handle, CWIST_WT_HANDLE_SESSION);
    return h ? (lsquic_wt_session_t *)h->ptr : NULL;
}
#endif

#endif /* CWIST_WEBTRANSPORT_SERVER */


#ifdef CWIST_WEBTRANSPORT_SERVER
static size_t h3_wt_header_count(const cwist_http_header_node *head, const char *key) {
    size_t n = 0;
    for (const cwist_http_header_node *curr = head; curr; curr = curr->next) {
        if (curr->key && curr->key->data && strcasecmp(curr->key->data, key) == 0) n++;
    }
    return n;
}

/* Default same-origin check for WebTransport extended CONNECT (over HTTPS).
 * Rejects duplicate Origin/Host headers and any Origin whose scheme is not
 * https or whose authority does not match Host (default port 443 omitted).
 * Requests with no Origin header are allowed so non-browser clients (and
 * existing WebTransport tests that omit Origin) continue to connect;
 * browsers always send Origin on WebTransport handshakes. */
static bool h3_wt_origin_allowed(cwist_http_header_node *headers) {
    size_t origin_count = h3_wt_header_count(headers, "origin");
    if (h3_wt_header_count(headers, "host") > 1 || origin_count > 1) return false;
    if (origin_count == 0) return true;
    const char *origin = cwist_http_header_get(headers, "origin");
    const char *host = cwist_http_header_get(headers, "host");
    if (!origin || !host) return false;
    if (strncasecmp(origin, "https://", 8) != 0) return false;
    const char *auth = origin + 8;
    size_t alen = strlen(auth);
    if (alen == 0 || memchr(auth, '/', alen) || memchr(auth, '@', alen) ||
        memchr(auth, '?', alen) || memchr(auth, '#', alen))
        return false;
    size_t hlen = strlen(host);
    while (hlen > 0 && (host[hlen - 1] == ' ' || host[hlen - 1] == '\t')) hlen--;
    while (hlen > 0 && (*host == ' ' || *host == '\t')) {
        host++;
        hlen--;
    }
    if (hlen == 0) return false;
    return cwist_h3_priv_authority_matches(auth, alen, host, hlen, 443);
}
#endif


#ifdef CWIST_WT_STOCK_LSQUIC
/* ------------------------------------------------------------------ */
/* WebTransport on stock lsquic                                       */
/* ------------------------------------------------------------------ */

/* Stock lsquic (LSQUIC_WEBTRANSPORT_SERVER_SUPPORT) advertises the draft-02
 * SETTINGS and turns a peer bidi stream that opens with the 0x41 signal into
 * a raw byte stream tagged with its session id; the rest lives here. The
 * session is the extended-CONNECT stream, kept open after a 2xx response.
 * Datagrams carry the session's quarter stream id (RFC 9297 Section 2.1).
 * Closing writes a CLOSE_WEBTRANSPORT_SESSION capsule and FIN on the CONNECT
 * stream. Everything runs on the engine thread, so the per-connection
 * session list needs no lock. */

#define H3_WT_CLOSE_SESSION_CAPSULE UINT64_C(0x2843)
#define H3_WT_MAX_CLOSE_REASON 1024
/* lsquic (this baseline) has no "largest DATAGRAM payload" query: assume the
 * 1200-byte QUIC minimum minus short-header, AEAD and frame overhead. */
#define H3_WT_DATAGRAM_BUDGET (1200 - 64)

/** @brief QUIC variable-length integer size of @p v (RFC 9000 Section 16). */
static size_t h3_wt_varint_len(uint64_t v) {
    return v < 64 ? 1 : v < 16384 ? 2 : v < 1073741824 ? 4 : 8;
}

/**
 * @brief Encode @p v as a QUIC varint into @p p.
 * @return Bytes written (1, 2, 4 or 8).  @p v must be below 2^62.
 */
static size_t h3_wt_varint_write(unsigned char *p, uint64_t v) {
    size_t n = h3_wt_varint_len(v);
    for (size_t i = 0; i < n; i++) p[n - 1 - i] = (unsigned char)(v >> (8 * i));
    p[0] |= (unsigned char)((n == 1 ? 0 : n == 2 ? 1 : n == 4 ? 2 : 3) << 6);
    return n;
}

/**
 * @brief Decode a QUIC varint from @p p.
 * @return Bytes consumed, or 0 when @p len is too short.
 */
static size_t h3_wt_varint_read(const unsigned char *p, size_t len, uint64_t *out) {
    if (len == 0) return 0;
    size_t n = (size_t)1 << (p[0] >> 6);
    if (len < n) return 0;
    uint64_t v = p[0] & 0x3f;
    for (size_t i = 1; i < n; i++) v = (v << 8) | p[i];
    *out = v;
    return n;
}

/** @brief Accepted session on @p conn whose CONNECT stream id is @p id. */
static cwist_wt_handle_t *h3_wt_find_session(lsquic_conn_t *conn, uint64_t id) {
    h3_conn_ctx_t *cc = conn ? (h3_conn_ctx_t *)lsquic_conn_get_ctx(conn) : NULL;
    for (cwist_wt_handle_t *h = cc ? cc->wt_sessions : NULL; h; h = h->next_session) {
        if (h->session_id == id) return h;
    }
    return NULL;
}

/** @brief Remove @p session from its connection's session list. */
void cwist_h3_priv_wt_unlink_session(cwist_wt_handle_t *session) {
    h3_conn_ctx_t *cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(session->conn);
    if (!cc) return;
    for (cwist_wt_handle_t **link = &cc->wt_sessions; *link; link = &(*link)->next_session) {
        if (*link == session) {
            *link = session->next_session;
            break;
        }
    }
    session->next_session = NULL;
}

/**
 * @brief Run the app's session handler for an extended CONNECT.
 *
 * A 2xx keeps the CONNECT stream open as the session: the response goes out
 * as HEADERS without FIN.  Any other status is sent as an ordinary response
 * and the session handle is freed when the handler returns.
 */
void cwist_h3_priv_wt_open_session(lsquic_stream_t *stream, h3_stream_ctx_t *st,
                               cwist_http3_context *h3_ctx) {
    st->wt_dispatched = 1;
    lsquic_conn_t *conn = lsquic_stream_conn(stream);
    h3_conn_ctx_t *cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(conn);
    if (!st->res) st->res = cwist_http_response_create();
    if (!st->res) {
        lsquic_stream_close(stream);
        return;
    }
    if (!h3_wt_origin_allowed(st->req ? st->req->headers : NULL)) {
        cwist_h3_priv_json_error(st->res, CWIST_HTTP_FORBIDDEN,
                      "{\"error\":\"webtransport origin forbidden\"}");
        st->malformed = 1;
        st->response_ready = 1;
        lsquic_stream_wantread(stream, 0);
        lsquic_stream_shutdown(stream, 0);
        lsquic_stream_wantwrite(stream, 1);
        return;
    }
    cwist_wt_handle_t *session =
        cc ? cwist_wt_handle_new(CWIST_WT_HANDLE_SESSION, stream) : NULL;
    if (!session) {
        lsquic_stream_close(stream);
        return;
    }
    session->conn = conn;
    session->session_id = lsquic_stream_id(stream);
    session->next_session = cc->wt_sessions;
    cc->wt_sessions = session;

    const cwist_http_request *outer_req = cwist_h3_priv_handler_req;
    lsquic_stream_t *outer_stream = cwist_h3_priv_handler_stream;
    cwist_h3_priv_handler_req = st->req;
    cwist_h3_priv_handler_stream = stream;
    h3_ctx->wt_handler(st->req, st->res, session);
    cwist_h3_priv_handler_req = outer_req;
    cwist_h3_priv_handler_stream = outer_stream;

    if (st->res->status_code >= 200 && st->res->status_code < 300) {
        st->wt_session = session;
        if (st->res->body && st->res->body->size > 0) {
            CWIST_LOG_WARN("[HTTP/3] WebTransport session response body dropped");
            cwist_sstring_assign(st->res->body, "");
        }
        cwist_http_header_add(&st->res->headers, "sec-webtransport-http3-draft", "draft02");
        st->response_ready = 1;
        lsquic_stream_wantwrite(stream, 1);
        return;
    }
    cwist_h3_priv_wt_unlink_session(session);
    cwist_h3_priv_wt_handle_free(session);
    st->response_ready = 1;
    lsquic_stream_wantread(stream, 0);
    lsquic_stream_shutdown(stream, 0);
    lsquic_stream_wantwrite(stream, 1);
}

/**
 * @brief Read side of an accepted session's CONNECT stream.
 *
 * Capsules carry nothing the server acts on, so they are drained.  FIN or a
 * reset ends the session; the stream is closed and on_close frees the
 * handle.
 */
void cwist_h3_priv_wt_session_on_read(lsquic_stream_t *stream) {
    unsigned char buf[1024];
    ssize_t n;
    while ((n = lsquic_stream_read(stream, buf, sizeof(buf))) > 0) {
    }
    if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
        lsquic_stream_close(stream);
    }
}

/**
 * @brief Bind a peer-opened WebTransport bidi stream to its session.
 * @retval true lsquic tagged @p stream as a WebTransport stream; it is now
 *         st->wt_stream, or closed when its session is unknown.  It must
 *         not be treated as a request.
 * @retval false An ordinary request stream.
 *
 * lsquic tags the stream while its filter reads the first frame header,
 * which happens before on_read or inside the first lsquic_stream_read();
 * that read then fails without consuming payload, so nothing is lost.
 */
bool cwist_h3_priv_wt_adopt_stream(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    if (st->wt_stream) return true;
    if (!lsquic_stream_is_webtransport_client_bidi_stream(stream)) return false;
    int sid = lsquic_stream_get_webtransport_session_stream_id(stream);
    cwist_wt_handle_t *session =
        sid >= 0 ? h3_wt_find_session(lsquic_stream_conn(stream), (uint64_t)sid) : NULL;
    cwist_wt_handle_t *handle =
        session ? cwist_wt_handle_new(CWIST_WT_HANDLE_STREAM, stream) : NULL;
    if (!handle) {
        lsquic_stream_close(stream);
        return true;
    }
    st->wt_stream = handle;
    return true;
}

/**
 * @brief on_read for a WebTransport stream: hand it to the app's new-stream
 *        handler, which reads with cwist_webtransport_read().  Without a
 *        handler the data is discarded.
 */
void cwist_h3_priv_wt_stream_on_read(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    cwist_http3_context *ctx = h3_shared_ctx(lsquic_stream_conn(stream));
    if (ctx && ctx->wt_new_stream_handler) {
        ctx->wt_new_stream_handler(st->wt_stream, ctx->wt_new_stream_ctx);
        return;
    }
    unsigned char buf[4096];
    ssize_t n;
    while ((n = lsquic_stream_read(stream, buf, sizeof(buf))) > 0) {
    }
    if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
        lsquic_stream_close(stream);
    }
}

/**
 * @brief Strip a WebTransport datagram's quarter stream id.
 * @return true when @p buf belongs to an accepted session on @p conn;
 *         @p payload / @p payload_len then describe the application bytes.
 */
bool cwist_h3_priv_wt_datagram_payload(lsquic_conn_t *conn, const void *buf, size_t len,
                                   const void **payload, size_t *payload_len) {
    h3_conn_ctx_t *cc = (h3_conn_ctx_t *)lsquic_conn_get_ctx(conn);
    if (!cc || !cc->wt_sessions) return false;
    uint64_t quarter = 0;
    size_t n = h3_wt_varint_read((const unsigned char *)buf, len, &quarter);
    if (n == 0 || quarter > (UINT64_MAX >> 2) || !h3_wt_find_session(conn, quarter << 2)) {
        return false;
    }
    *payload = (const unsigned char *)buf + n;
    *payload_len = len - n;
    return true;
}
#endif /* CWIST_WT_STOCK_LSQUIC */


#ifdef CWIST_WT_SESSION_API
static const struct lsquic_webtransport_if cwist_h3_wt_if;
#endif

#ifdef CWIST_WT_SESSION_API
/**
 * @brief Accept a WebTransport extended CONNECT as soon as its header block
 *        is in (session API backend).
 *
 * The client keeps the CONNECT stream open for the whole session, and FIN
 * on it ends the session, so waiting for end of stream (as this backend
 * used to) meant browsers never got a response. On success lsquic's
 * WebTransport layer owns the stream: its read side stays open for
 * capsules such as CLOSE_WEBTRANSPORT_SESSION. On failure the handler's
 * non-2xx status, or 500, is sent as an ordinary response.
 */
void cwist_h3_priv_wt_session_accept(lsquic_stream_t *stream, h3_stream_ctx_t *st) {
    if (!st->res) st->res = cwist_http_response_create();
    if (!st->res) {
        lsquic_stream_close(stream);
        return;
    }
    if (!h3_wt_origin_allowed(st->req ? st->req->headers : NULL)) {
        cwist_h3_priv_json_error(st->res, CWIST_HTTP_FORBIDDEN,
                      "{\"error\":\"webtransport origin forbidden\"}");
        st->malformed = 1;
        st->response_ready = 1;
        lsquic_stream_wantread(stream, 0);
        lsquic_stream_shutdown(stream, 0);
        lsquic_stream_wantwrite(stream, 1);
        return;
    }
    char *host = cwist_http_header_get(st->req->headers, "host");
    char *origin = cwist_http_header_get(st->req->headers, "origin");
    struct lsquic_wt_connect_info info = {
        .wtci_authority = host,
        .wtci_path = st->req->path ? st->req->path->data : NULL,
        .wtci_origin = origin,
        .wtci_protocol = NULL,
        .wtci_draft = lsquic_wt_peer_draft(lsquic_stream_conn(stream)),
    };
    struct lsquic_wt_accept_params params = {
        .wtap_status = LSQUIC_WTAP_STATUS_DEFAULT,
        .wtap_wt_if = &cwist_h3_wt_if,
        .wtap_wt_if_ctx = st,
        .wtap_connect_info = &info,
        .wtap_datagram_send_mode = LSQUIC_HTTP_DG_SEND_DEFAULT,
    };
    st->wt_taken = 1;
    if (lsquic_wt_accept(stream, &params) == 0) {
        lsquic_stream_flush(stream);
        return;
    }
    st->wt_taken = 0;
    /* Accept failed or app rejected: preserve a non-2xx status set by
     * wt_handler; otherwise answer 500. */
    if (st->res->status_code >= 200 && st->res->status_code < 300) {
        CWIST_LOG_WARN("[HTTP/3] WebTransport accept failed; answering 500");
        st->res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        if (st->res->body && st->res->body->size == 0) {
            cwist_sstring_assign(st->res->body, "{\"error\":\"webtransport accept failed\"}");
        }
        if (st->res->headers) {
            cwist_http_header_add(&st->res->headers, "Content-Type", "application/json");
        }
    }
    st->malformed = 1; /* never dispatched to the request handler */
    st->response_ready = 1;
    lsquic_stream_wantread(stream, 0);
    lsquic_stream_shutdown(stream, 0);
    lsquic_stream_wantwrite(stream, 1);
}
#endif


#ifdef CWIST_WT_SESSION_API

/**
 * @brief wti_on_session_open callback: accept an extended-CONNECT request as
 *        a WebTransport session.
 * @return Session ctx (a new session-kind cwist_wt_handle_t), or NULL if the
 *         stream ctx is unusable or the handle cannot be allocated.
 *
 * Invokes the application's wt_handler with the request/response pair so it
 * can respond and take over the session.
 */
static lsquic_wt_session_ctx_t *
cwist_h3_wt_on_session_open(void *ctx, lsquic_wt_session_t *sess,
                            const struct lsquic_wt_connect_info *info) {
    (void)info;
    h3_stream_ctx_t *st = (h3_stream_ctx_t *)ctx;
    if (st && st->req && st->res) {
        if (!h3_wt_origin_allowed(st->req->headers)) {
            cwist_h3_priv_json_error(st->res, CWIST_HTTP_FORBIDDEN,
                          "{\"error\":\"webtransport origin forbidden\"}");
            return NULL;
        }
        lsquic_conn_t *conn = lsquic_wt_session_conn(sess);
        cwist_http3_context *h3_ctx = h3_shared_ctx(conn);
        cwist_wt_handle_t *session_handle = cwist_wt_handle_new(CWIST_WT_HANDLE_SESSION, sess);
        if (!session_handle) return NULL;
        if (h3_ctx && h3_ctx->wt_handler) {
            const cwist_http_request *outer_req = cwist_h3_priv_handler_req;
            lsquic_stream_t *outer_stream = cwist_h3_priv_handler_stream;
            cwist_h3_priv_handler_req = st->req;
            cwist_h3_priv_handler_stream = st->stream;
            h3_ctx->wt_handler(st->req, st->res, session_handle);
            cwist_h3_priv_handler_req = outer_req;
            cwist_h3_priv_handler_stream = outer_stream;
            if (st->res->status_code < 200 || st->res->status_code >= 300) {
                cwist_h3_priv_wt_handle_free(session_handle);
                return NULL;
            }
        }
        return (lsquic_wt_session_ctx_t *)session_handle;
    }
    return NULL;
}

/**
 * @brief wti_on_session_rejected callback: the peer rejected the session.
 * Intentionally a no-op; rejection details are not surfaced to the app.
 */
static void cwist_h3_wt_on_session_rejected(void *ctx, const struct lsquic_wt_connect_info *info,
                                            unsigned status, const char *reason,
                                            size_t reason_len) {
    (void)ctx;
    (void)info;
    (void)status;
    (void)reason;
    (void)reason_len;
}

/**
 * @brief wti_on_session_close callback: free the session handle (and its
 *        child handles).
 *
 * WebTransport application error codes are 32-bit on the wire. The lsquic
 * WebTransport branch declared these two callbacks with uint64_t when this
 * code was written; the branch head (litespeedtech/lsquic#629) narrows both
 * to uint32_t.
 */
static void cwist_h3_wt_on_session_close(lsquic_wt_session_t *sess,
                                         lsquic_wt_session_ctx_t *sess_ctx, uint32_t code,
                                         const char *reason, size_t reason_len) {
    (void)sess;
    (void)code;
    (void)reason;
    (void)reason_len;
    cwist_h3_priv_wt_handle_free((cwist_wt_handle_t *)sess_ctx);
}

/**
 * @brief Open-callback helper shared by the uni- and bidi-stream callbacks:
 *        wrap the stream in a stream-kind handle and notify the app.
 * @return Stream ctx (a stream-kind handle), or NULL only if handle
 *         allocation fails while a new-stream handler is registered.
 *
 * When no new-stream handler is registered the stream is still wrapped so it
 * stays readable; the app can take it over later.
 */
static lsquic_stream_ctx_t *cwist_h3_wt_on_stream(lsquic_wt_session_t *sess,
                                                  lsquic_stream_t *stream) {
    cwist_http3_context *ctx = NULL;
    if (sess) {
        lsquic_conn_t *conn = lsquic_wt_session_conn(sess);
        if (conn) {
            ctx = h3_shared_ctx(conn);
        }
    }
    cwist_wt_handle_t *stream_handle = cwist_wt_handle_new(CWIST_WT_HANDLE_STREAM, stream);
    if (!stream_handle) return NULL;
    bool is_peer = (lsquic_wt_stream_initiator(stream) == LSQWT_CLIENT);
    bool readable = (lsquic_wt_stream_dir(stream) == LSQWT_BIDI || is_peer);
    if (readable && stream_handle->ptr) {
        lsquic_stream_wantread(stream, 1);
    }
    /* Notify peer-initiated streams immediately. Server-initiated streams
     * (opened via lsquic_wt_open_bidi/uni) are notified in
     * h3_wt_finish_opened_stream() once lsquic_stream_call_on_new() has
     * installed stream->st_ctx. Arm wantread before invoking user code so
     * stream_handle is never dereferenced after the handler may close or
     * free it. */
    if (is_peer && ctx && ctx->wt_new_stream_handler) {
        stream_handle->flags |= CWIST_WT_HANDLE_FLAG_NOTIFIED;
        ctx->wt_new_stream_handler(stream_handle, ctx->wt_new_stream_ctx);
    }
    return (lsquic_stream_ctx_t *)stream_handle;
}

/**
 * @brief wti_on_uni_stream callback: peer opened a unidirectional stream.
 * Delegates to cwist_h3_wt_on_stream().
 */
static lsquic_stream_ctx_t *cwist_h3_wt_on_uni_stream(lsquic_wt_session_t *sess,
                                                      lsquic_stream_t *stream) {
    return cwist_h3_wt_on_stream(sess, stream);
}

/**
 * @brief wti_on_bidi_stream callback: peer opened a bidirectional stream.
 * Delegates to cwist_h3_wt_on_stream().
 */
static lsquic_stream_ctx_t *cwist_h3_wt_on_bidi_stream(lsquic_wt_session_t *sess,
                                                       lsquic_stream_t *stream) {
    return cwist_h3_wt_on_stream(sess, stream);
}

/**
 * @brief wti_on_stream_read callback: first data on a WT stream; notifies
 *        the app's new-stream handler once with the stream handle.
 */
static void cwist_h3_wt_on_stream_read(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    cwist_wt_handle_t *stream_handle = (cwist_wt_handle_t *)st_h;
    if (!stream_handle || (stream_handle->flags & CWIST_WT_HANDLE_FLAG_NOTIFIED)) return;
    lsquic_wt_session_t *sess = lsquic_wt_session_from_stream(stream);
    if (!sess) return;
    lsquic_conn_t *conn = lsquic_wt_session_conn(sess);
    cwist_http3_context *ctx = h3_shared_ctx(conn);
    if (ctx && ctx->wt_new_stream_handler) {
        stream_handle->flags |= CWIST_WT_HANDLE_FLAG_NOTIFIED;
        ctx->wt_new_stream_handler(stream_handle, ctx->wt_new_stream_ctx);
    }
}

/**
 * @brief wti_on_stream_write callback: nothing to write from the server
 *        side for WT streams; no-op.
 */
static void cwist_h3_wt_on_stream_write(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    (void)stream;
    (void)st_h;
}

/**
 * @brief wti_on_stream_close callback: free the stream handle.
 */
static void cwist_h3_wt_on_stream_close(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    /* lsquic's wt_on_close() frees wctx right after returning from this
     * callback without clearing stream->st_ctx; wt_on_stream_committed() may
     * still fire when our FIN is ACKed and dereference the freed wctx. */
    lsquic_stream_set_ctx(stream, NULL);
    cwist_h3_priv_wt_handle_free((cwist_wt_handle_t *)st_h);
}

/**
 * @brief wti_on_stream_ss_code callback: application error code to send when
 *        this stream is reset.  Returns 0 (no specific code).
 */
static uint32_t cwist_h3_wt_on_stream_ss_code(lsquic_stream_t *stream, lsquic_stream_ctx_t *st_h) {
    (void)stream;
    (void)st_h;
    return 0;
}

/**
 * @brief WT datagram-read callback: deliver the payload to the app's
 *        registered datagram callback, if any.
 */
static void cwist_h3_wt_on_datagram_read(lsquic_wt_session_t *sess, const void *buf, size_t len) {
    lsquic_conn_t *conn = lsquic_wt_session_conn(sess);
    cwist_http3_context *ctx = h3_shared_ctx(conn);
    if (ctx && ctx->datagram_cb) {
        ctx->datagram_cb(buf, len, ctx->datagram_user_ctx);
    }
}

/**
 * @brief WT datagram-write callback: nothing queued from the server side;
 *        returns 0 (no datagram to send).
 */
static int cwist_h3_wt_on_datagram_write(lsquic_wt_session_t *sess, size_t max_datagram_size) {
    (void)sess;
    (void)max_datagram_size;
    return 0;
}

static const struct lsquic_webtransport_if cwist_h3_wt_if = {
    .wti_on_session_open = cwist_h3_wt_on_session_open,
    .wti_on_session_rejected = cwist_h3_wt_on_session_rejected,
    .wti_on_session_close = cwist_h3_wt_on_session_close,
    .wti_on_uni_stream = cwist_h3_wt_on_uni_stream,
    .wti_on_bidi_stream = cwist_h3_wt_on_bidi_stream,
    .wti_on_stream_read = cwist_h3_wt_on_stream_read,
    .wti_on_stream_write = cwist_h3_wt_on_stream_write,
    .wti_on_stream_close = cwist_h3_wt_on_stream_close,
    .wti_on_stream_ss_code = cwist_h3_wt_on_stream_ss_code,
    .wti_on_datagram_read = cwist_h3_wt_on_datagram_read,
    .wti_on_datagram_write = cwist_h3_wt_on_datagram_write,
};

#endif /* CWIST_WT_SESSION_API */


/* ------------------------------------------------------------------ */
/* WebTransport API                                                   */
/* ------------------------------------------------------------------ */

/**
 * @brief Register the WebTransport session handler (extended CONNECT).
 *
 * When set, the server loop enables the lsquic WebTransport settings and
 * extended-CONNECT requests with :protocol "webtransport" are handed to this
 * handler via cwist_h3_wt_on_session_open().
 */
void cwist_http3_set_webtransport_handler(cwist_http3_context *ctx,
                                          cwist_webtransport_handler_func handler) {
    if (ctx) ctx->wt_handler = handler;
}

/**
 * @brief Register the callback invoked for every new WebTransport stream.
 * @param user_ctx Passed through as the second argument of @p handler.
 */
void cwist_webtransport_set_new_stream_handler(cwist_http3_context *ctx,
                                               void (*handler)(void *stream, void *user_ctx),
                                               void *user_ctx) {
    if (ctx) {
        ctx->wt_new_stream_handler = handler;
        ctx->wt_new_stream_ctx = user_ctx;
    }
}

#ifdef CWIST_WEBTRANSPORT_SERVER

/**
 * @brief Read from a WebTransport stream (WebTransport server build).
 * @param stream Stream handle (opaque cwist_wt_handle_t).
 * @return Bytes read, or -1 on bad arguments/invalid handle.
 */
ssize_t cwist_webtransport_read(void *stream, void *buf, size_t len) {
    if (!stream || !buf) return -1;
    lsquic_stream_t *s = cwist_wt_handle_stream(stream);
    if (!s) return -1;
    ssize_t n = lsquic_stream_read(s, buf, len);
#ifdef CWIST_WT_STOCK_LSQUIC
    /* FIN consumed: stop on_read, which would otherwise keep firing on a
     * stream the app has finished reading but not closed. */
    if (n == 0) lsquic_stream_wantread(s, 0);
#endif
    return n;
}

/**
 * @brief Write to a WebTransport stream (WebTransport server build).
 * @param stream Stream handle (opaque cwist_wt_handle_t).
 * @return Bytes written, or -1 on bad arguments/invalid handle.
 */
ssize_t cwist_webtransport_write(void *stream, const void *data, size_t len) {
    if (!stream || !data) return -1;
    lsquic_stream_t *s = cwist_wt_handle_stream(stream);
    if (!s) return -1;
    return lsquic_stream_write(s, data, len);
}

/**
 * @brief Flush a WebTransport stream (WebTransport server build).
 * @retval 0 Flushed.
 * @retval -1 Bad arguments or invalid handle.
 */
int cwist_webtransport_flush(void *stream) {
    if (!stream) return -1;
    lsquic_stream_t *s = cwist_wt_handle_stream(stream);
    if (!s) return -1;
    return lsquic_stream_flush(s);
}

/**
 * @brief Close a WebTransport stream (WebTransport server build).
 * @retval 0 Closed.
 * @retval -1 Bad arguments or invalid handle.
 */
int cwist_webtransport_close_stream(void *stream) {
    if (!stream) return -1;
    cwist_wt_handle_t *h = cwist_wt_handle_cast(stream, CWIST_WT_HANDLE_STREAM);
    if (!h) return -1;
    lsquic_stream_t *s = (lsquic_stream_t *)h->ptr;
    h->ptr = NULL;
    return lsquic_stream_close(s);
}

#ifdef CWIST_WT_STOCK_LSQUIC

/**
 * @brief Open a bidirectional WebTransport stream: unsupported on stock
 *        lsquic, which cannot open server-initiated WebTransport streams.
 * @retval -1 Always.
 */
int cwist_webtransport_open_bidi_stream(void *session) {
    (void)session;
    return -1;
}

/**
 * @brief Open a unidirectional WebTransport stream: unsupported on stock
 *        lsquic, which cannot open server-initiated WebTransport streams.
 * @retval -1 Always.
 */
int cwist_webtransport_open_uni_stream(void *session) {
    (void)session;
    return -1;
}

#else /* CWIST_WT_SESSION_API */

static int h3_wt_finish_opened_stream(lsquic_stream_t *stream) {
    if (!stream) return -1;
    /* lsquic_wt_open_bidi()/uni() invokes wt_on_new_stream() ->
     * cwist_h3_wt_on_stream() synchronously, which allocates the single
     * cwist_wt_handle_t owned by wctx->app_ctx (freed by
     * cwist_h3_wt_on_stream_close()) and notifies wt_new_stream_handler. */
    cwist_wt_handle_t *stream_handle = (cwist_wt_handle_t *)lsquic_wt_stream_get_ctx(stream);
    if (!stream_handle) {
        lsquic_stream_close(stream);
        return -1;
    }
    if (!(stream_handle->flags & CWIST_WT_HANDLE_FLAG_NOTIFIED)) {
        lsquic_wt_session_t *sess = lsquic_wt_session_from_stream(stream);
        if (sess) {
            lsquic_conn_t *conn = lsquic_wt_session_conn(sess);
            cwist_http3_context *ctx = h3_shared_ctx(conn);
            if (ctx && ctx->wt_new_stream_handler) {
                stream_handle->flags |= CWIST_WT_HANDLE_FLAG_NOTIFIED;
                ctx->wt_new_stream_handler(stream_handle, ctx->wt_new_stream_ctx);
            }
        }
    }
    return 0;
}

/**
 * @brief Open a bidirectional WebTransport stream (WebTransport server
 *        build).
 * @param session Session handle (opaque cwist_wt_handle_t).
 * @retval 0 Stream opened (and reported to the new-stream handler when one
 *         is registered).
 * @retval -1 Bad arguments, invalid session, stream open failure, or handle
 *         allocation failure.
 */
int cwist_webtransport_open_bidi_stream(void *session) {
    if (!session) return -1;
    cwist_wt_handle_t *session_handle = cwist_wt_handle_cast(session, CWIST_WT_HANDLE_SESSION);
    lsquic_wt_session_t *raw_session =
        session_handle ? (lsquic_wt_session_t *)session_handle->ptr : NULL;
    if (!raw_session) return -1;
    return h3_wt_finish_opened_stream(lsquic_wt_open_bidi(raw_session));
}

/**
 * @brief Open a unidirectional WebTransport stream (WebTransport server
 *        build).
 * @param session Session handle (opaque cwist_wt_handle_t).
 * @retval 0 Stream opened (and reported to the new-stream handler when one
 *         is registered).
 * @retval -1 Bad arguments, invalid session, stream open failure, or handle
 *         allocation failure.
 */
int cwist_webtransport_open_uni_stream(void *session) {
    if (!session) return -1;
    cwist_wt_handle_t *session_handle = cwist_wt_handle_cast(session, CWIST_WT_HANDLE_SESSION);
    lsquic_wt_session_t *raw_session =
        session_handle ? (lsquic_wt_session_t *)session_handle->ptr : NULL;
    if (!raw_session) return -1;
    return h3_wt_finish_opened_stream(lsquic_wt_open_uni(raw_session));
}

#endif /* CWIST_WT_STOCK_LSQUIC */

#else /* CWIST_WEBTRANSPORT_SERVER */

/**
 * @brief Stub used when the WebTransport server is not compiled in: always -1.
 */
ssize_t cwist_webtransport_read(void *stream, void *buf, size_t len) {
    (void)stream;
    (void)buf;
    (void)len;
    return -1;
}

/**
 * @brief Stub used when the WebTransport server is not compiled in: always -1.
 */
ssize_t cwist_webtransport_write(void *stream, const void *data, size_t len) {
    (void)stream;
    (void)data;
    (void)len;
    return -1;
}

/**
 * @brief Stub used when the WebTransport server is not compiled in: always -1.
 */
int cwist_webtransport_flush(void *stream) {
    (void)stream;
    return -1;
}

/**
 * @brief Stub used when the WebTransport server is not compiled in: always -1.
 */
int cwist_webtransport_close_stream(void *stream) {
    (void)stream;
    return -1;
}

/**
 * @brief Stub used when the WebTransport server is not compiled in: always -1.
 */
int cwist_webtransport_open_bidi_stream(void *session) {
    (void)session;
    return -1;
}

/**
 * @brief Stub used when the WebTransport server is not compiled in: always -1.
 */
int cwist_webtransport_open_uni_stream(void *session) {
    (void)session;
    return -1;
}

#endif /* CWIST_WEBTRANSPORT_SERVER */


#ifdef CWIST_WEBTRANSPORT_SERVER

#ifdef CWIST_WT_STOCK_LSQUIC

/**
 * @brief Send a datagram on a WebTransport session (stock lsquic backend).
 * @param session Session handle (opaque cwist_wt_handle_t).
 * @return @p len once queued, or -1 on bad arguments, an invalid handle, a
 *         payload over cwist_webtransport_max_datagram_size(), or OOM.
 *         cwist_http3_send_datagram() copies the payload, so it is staged
 *         on the stack.
 *
 * Prefixes the session's quarter stream id (RFC 9297 Section 2.1) and
 * queues the datagram on the connection like cwist_http3_send_datagram().
 */
ssize_t cwist_webtransport_send_datagram(void *session, const void *data, size_t len) {
    if (!session || !data || len == 0) return -1;
    cwist_wt_handle_t *h = cwist_wt_handle_cast(session, CWIST_WT_HANDLE_SESSION);
    if (!h || len > cwist_webtransport_max_datagram_size(session)) return -1;
    unsigned char pbuf[8];
    size_t prefix = h3_wt_varint_write(pbuf, h->session_id >> 2);
    return cwist_h3_priv_send_datagram_prefixed((lsquic_conn_t *)h->conn, pbuf, prefix, data, len) == 0
               ? (ssize_t)len
               : -1;
}

/**
 * @brief Largest payload cwist_webtransport_send_datagram() accepts (stock
 *        lsquic backend).
 * @return A conservative bound derived from the 1200-byte QUIC minimum
 *         packet size, or 0 on bad arguments/invalid handle.
 */
size_t cwist_webtransport_max_datagram_size(void *session) {
    cwist_wt_handle_t *h = cwist_wt_handle_cast(session, CWIST_WT_HANDLE_SESSION);
    if (!h) return 0;
    return H3_WT_DATAGRAM_BUDGET - h3_wt_varint_len(h->session_id >> 2);
}

/**
 * @brief Close a WebTransport session (stock lsquic backend).
 * @param session Session handle (opaque cwist_wt_handle_t).
 * @param code 32-bit WebTransport application error code.
 * @param reason Human-readable reason; may be NULL.  At most 1024 bytes.
 * @retval 0 CLOSE_WEBTRANSPORT_SESSION capsule written and FIN queued.
 * @retval -1 Bad arguments, invalid handle, @p code above UINT32_MAX, an
 *         over-long reason, or a failed stream write.
 *
 * The handle stays valid until lsquic closes the CONNECT stream.
 */
int cwist_webtransport_close_session(void *session, uint64_t code, const char *reason) {
    cwist_wt_handle_t *h = cwist_wt_handle_cast(session, CWIST_WT_HANDLE_SESSION);
    if (!h || code > UINT32_MAX) return -1;
    size_t reason_len = reason ? strlen(reason) : 0;
    if (reason_len > H3_WT_MAX_CLOSE_REASON) return -1;
    unsigned char capsule[8 + 8 + 4 + H3_WT_MAX_CLOSE_REASON];
    size_t off = h3_wt_varint_write(capsule, H3_WT_CLOSE_SESSION_CAPSULE);
    off += h3_wt_varint_write(capsule + off, 4 + reason_len);
    capsule[off++] = (unsigned char)(code >> 24);
    capsule[off++] = (unsigned char)(code >> 16);
    capsule[off++] = (unsigned char)(code >> 8);
    capsule[off++] = (unsigned char)code;
    if (reason_len) memcpy(capsule + off, reason, reason_len);
    off += reason_len;
    lsquic_stream_t *s = (lsquic_stream_t *)h->ptr;
    if (lsquic_stream_write(s, capsule, off) != (ssize_t)off) return -1;
    lsquic_stream_flush(s);
    return lsquic_stream_shutdown(s, 1);
}

#else /* CWIST_WT_SESSION_API */

/**
 * @brief Send a datagram on a WebTransport session (WebTransport server
 *        build).
 * @param session Session handle (opaque cwist_wt_handle_t).
 * @return lsquic_wt_send_datagram() result, or -1 on bad arguments/invalid
 *         handle.
 */
ssize_t cwist_webtransport_send_datagram(void *session, const void *data, size_t len) {
    if (!session || !data || len == 0) return -1;
    lsquic_wt_session_t *sess = cwist_wt_handle_session(session);
    if (!sess) return -1;
    return lsquic_wt_send_datagram(sess, data, len);
}

/**
 * @brief Maximum datagram size on a WebTransport session
 *        (WebTransport server build).
 * @param session Session handle (opaque cwist_wt_handle_t).
 * @return Maximum payload size, or 0 on bad arguments/invalid handle.
 */
size_t cwist_webtransport_max_datagram_size(void *session) {
    if (!session) return 0;
    lsquic_wt_session_t *sess = cwist_wt_handle_session(session);
    if (!sess) return 0;
    return lsquic_wt_max_datagram_size(sess);
}

/**
 * @brief Close a WebTransport session with an application error code
 *        (WebTransport server build).
 * @param session Session handle (opaque cwist_wt_handle_t).
 * @param code 32-bit WebTransport application error code.
 * @param reason Human-readable reason; may be NULL.
 * @retval 0 Close frame sent.
 * @retval -1 Bad arguments or invalid handle.
 */
int cwist_webtransport_close_session(void *session, uint64_t code, const char *reason) {
    if (!session) return -1;
    lsquic_wt_session_t *sess = cwist_wt_handle_session(session);
    if (!sess) return -1;
    return lsquic_wt_close(sess, code, reason, reason ? strlen(reason) : 0);
}

#endif /* CWIST_WT_STOCK_LSQUIC */

#else /* CWIST_WEBTRANSPORT_SERVER */

/**
 * @brief Stub used when the WebTransport server is not compiled in: always -1.
 */
ssize_t cwist_webtransport_send_datagram(void *session, const void *data, size_t len) {
    (void)session;
    (void)data;
    (void)len;
    return -1;
}

/**
 * @brief Stub used when the WebTransport server is not compiled in: always 0.
 */
size_t cwist_webtransport_max_datagram_size(void *session) {
    (void)session;
    return 0;
}

/**
 * @brief Stub used when the WebTransport server is not compiled in: always -1.
 */
int cwist_webtransport_close_session(void *session, uint64_t code, const char *reason) {
    (void)session;
    (void)code;
    (void)reason;
    return -1;
}

#endif /* CWIST_WEBTRANSPORT_SERVER */

