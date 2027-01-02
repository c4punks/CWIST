/**
 * @file http2_frames.c
 * @brief HTTP/2 frame I/O, batching buffers, flow-control frames, and HEADERS/SETTINGS/PUSH handling.
 * @author Lee Yunjin
 * @date 2026-04-27
 */

#include "http2_internal.h"

/* --- I/O Helpers --- */

static int h2_read(cwist_https_connection *conn, void *buf, int len) {
    if (conn->ssl) return SSL_read(conn->ssl, buf, len);
    /* Cleartext connections may carry bytes the accept-path sniffer already
     * consumed (e.g. the h2c preface and the frames pipelined with it);
     * drain that prebuffer before touching the socket. */
    if (conn->read_buf && conn->buf_len > 0) {
        size_t n = conn->buf_len < (size_t)len ? conn->buf_len : (size_t)len;
        memcpy(buf, conn->read_buf, n);
        memmove(conn->read_buf, conn->read_buf + n, conn->buf_len - n);
        conn->buf_len -= n;
        return (int)n;
    }
    /* A connection outside the pool can have a blocking socket. The waits are
     * in poll(), with a deadline, and never in here. */
    return (int)recv(conn->fd, buf, (size_t)len, MSG_DONTWAIT);
}

/* Match h2_read: TLS owns its plaintext buffer; h2c uses sniffed bytes. */
static bool h2_has_buffered_input(const cwist_https_connection *conn) {
    if (conn->ssl) return SSL_pending(conn->ssl) > 0;
    return conn->read_buf && conn->buf_len > 0;
}

/**
 * @brief Write bytes to the underlying transport.
 * @param conn Connection; TLS via SSL_write when ssl is set, else write(2).
 * @param buf Bytes to send.
 * @param len Number of bytes to send.
 * @return Bytes written, or the SSL_write/write result (negative on error).
 */
static int h2_write(cwist_https_connection *conn, const void *buf, int len) {
    if (conn->ssl) return SSL_write(conn->ssl, buf, len);
    return write(conn->fd, buf, len);
}

pthread_mutex_t *cwist_h2_priv_ssl_mu(h2_conn *hc) {
    return hc && hc->conn && hc->conn->ssl && hc->ssl_mu_init ? &hc->ssl_mu : NULL;
}

/* h2_read plus, for TLS, the SSL_get_error of a failed read, both under
 * ssl_mu: a concurrent SSL_write resets the state SSL_get_error reads, and
 * turned a plain WANT_READ into SSL_ERROR_SYSCALL, dropping the connection. */
static int h2_read_locked(h2_conn *hc, void *buf, int len, int *ssl_err) {
    pthread_mutex_t *mu = cwist_h2_priv_ssl_mu(hc);
    if (mu) pthread_mutex_lock(mu);
    int n = h2_read(hc->conn, buf, len);
    *ssl_err = (n < 0 && hc->conn->ssl) ? SSL_get_error(hc->conn->ssl, n) : 0;
    if (mu) pthread_mutex_unlock(mu);
    return n;
}

/* h2_write counterpart of h2_read_locked; @p mu may be NULL. */
int cwist_h2_priv_write_locked(pthread_mutex_t *mu, cwist_https_connection *conn, const void *buf,
                           int len, int *ssl_err) {
    if (mu) pthread_mutex_lock(mu);
    int n = h2_write(conn, buf, len);
    *ssl_err = (n < 0 && conn->ssl) ? SSL_get_error(conn->ssl, n) : 0;
    if (mu) pthread_mutex_unlock(mu);
    return n;
}

static bool h2_has_buffered_input_locked(h2_conn *hc) {
    pthread_mutex_t *mu = cwist_h2_priv_ssl_mu(hc);
    if (mu) pthread_mutex_lock(mu);
    bool pending = h2_has_buffered_input(hc->conn);
    if (mu) pthread_mutex_unlock(mu);
    return pending;
}

/* Lightweight XOR checksum over a byte buffer. */
uint8_t cwist_h2_priv_xor_bytes(const unsigned char *buf, size_t len) {
    if (!buf) return 0;
    uint8_t x = 0;
    for (size_t i = 0; i < len; i++) x ^= buf[i];
    return x;
}

/* Poll the socket for the direction OpenSSL is waiting on, or for plain
 * socket writability. Returns 0 when the wait completes, -1 on error. */
static int h2_wait_socket(cwist_https_connection *conn, int ssl_error, int timeout_ms) {
    struct pollfd pfd = {.fd = conn->fd, .events = 0};
    if (conn->ssl) {
        if (ssl_error == SSL_ERROR_WANT_READ) {
            pfd.events = POLLIN;
        } else if (ssl_error == SSL_ERROR_WANT_WRITE) {
            pfd.events = POLLOUT;
        } else {
            return -1;
        }
    } else {
        pfd.events = POLLOUT;
    }
    int ret = poll(&pfd, 1, timeout_ms);
    if (ret < 0 && errno != EINTR) return -1;
    if (ret > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
    return 0;
}

/* Poll until frame bytes can be read, an async defer completion lands on the
 * connection queue, or the connection idle deadline expires.  Skips the poll
 * when decrypted bytes are already buffered.
 * @p deadline_ms optionally bounds the wait to an absolute monotonic
 * timestamp (used for the post-GOAWAY grace window); 0 disables it.
 * With hc->send_more set it only checks for input and never blocks.
 * Returns 0 when readable, 1 when the async queue woke the wait or a
 * response has more to send, -1 on idle
 * timeout, deadline expiry, or socket error. */

int cwist_h2_priv_wait_readable(h2_conn *hc, uint64_t deadline_ms) {
    /* Never block with unflushed frames in the batch buffer. */
    if (cwist_h2_priv_out_flush(hc) != 0) return -1;
    int afd = cwist_h2_priv_async_queue_fd(hc->async_q);
    while (!h2_has_buffered_input_locked(hc)) {
        uint64_t idle_ms = (uint64_t)cwist_h2_priv_idle_timeout_ms();
        uint64_t now = cwist_h2_priv_now_ms();
        uint64_t idle_left = UINT64_MAX;
        /* After our GOAWAY only the grace deadline counts: the idle budget
         * that triggered an idle GOAWAY is spent by definition, and checking
         * it here closed the connection at once instead of serving the
         * grace window (#1530). A frame that is still arriving has its own
         * deadline, which the caller passes. */
        if (!hc->goaway_sent && !hc->rx_deadline_ms) {
            if (now - hc->last_activity >= idle_ms) return -1;
            idle_left = idle_ms - (now - hc->last_activity);
        }
        if (deadline_ms) {
            if (now >= deadline_ms) return -1;
            uint64_t deadline_left = deadline_ms - now;
            if (deadline_left < idle_left) idle_left = deadline_left;
        }
        int wait_ms = CWIST_HTTP_TIMEOUT_MS;
        if (idle_left < (uint64_t)wait_ms) wait_ms = (int)idle_left;
        if (hc->send_more) wait_ms = 0;
        struct pollfd pfd[3];
        nfds_t nfd = 1;
        pfd[0].fd = hc->conn->fd;
        pfd[0].events = POLLIN;
        pfd[0].revents = 0;
        if (afd >= 0) {
            pfd[1].fd = afd;
            pfd[1].events = POLLIN;
            pfd[1].revents = 0;
            nfd = 2;
        }
        /* Until this session announced GOAWAY, a shutdown request wakes the
         * wait so the loop sends GOAWAY at once instead of at the next
         * timeout (#1531). The descriptor stays readable, so it is dropped
         * from the set once the GOAWAY is out. */
        int sfd = hc->goaway_sent || hc->preface_stopping ? -1 : cwist_shutdown_wake_fd();
        nfds_t sidx = 0;
        if (sfd >= 0) {
            sidx = nfd;
            pfd[nfd].fd = sfd;
            pfd[nfd].events = POLLIN;
            pfd[nfd].revents = 0;
            nfd++;
        }
        int pret = poll(pfd, nfd, wait_ms);
        if (pret < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pret > 0) {
            if (sidx && (pfd[sidx].revents & POLLIN)) return 1;
            if (afd >= 0 && (pfd[1].revents & POLLIN)) return 1;
            if (pfd[0].revents & POLLIN) {
                if (afd >= 0 && hc->async_q) {
                    /* If async queue has pending completions, drain them first */
                    pthread_mutex_lock(&hc->async_q->mu);
                    bool has_items = (hc->async_q->head != NULL);
                    pthread_mutex_unlock(&hc->async_q->mu);
                    if (has_items) return 1;
                }
                return 0;
            }
            return 0; /* error/hup on the socket: let the read path report it */
        }
        if (hc->send_more) return 1;
    }
    return 0;
}

/* Note @p n new bytes of a frame (or of the preface) and move its deadline. */
static void h2_rx_note(h2_conn *hc, size_t n) {
    hc->rx_burst += n;
    hc->rx_progress += n;
    if (hc->rx_deadline_ms && hc->rx_progress < H2_RX_MIN_PROGRESS) return;
    hc->rx_deadline_ms = cwist_h2_priv_now_ms() + (uint64_t)cwist_h2_priv_idle_timeout_ms();
    hc->rx_progress = 0;
}

/* The pending frame is complete; its payload has moved to the caller. */
void cwist_h2_priv_rx_done(h2_conn *hc) {
    hc->rx_head_len = 0;
    hc->rx_payload = NULL;
    hc->rx_payload_len = 0;
    hc->rx_deadline_ms = 0;
    hc->rx_progress = 0;
}

/* Whether a read makes progress now: input is buffered or on the socket, or
 * the peer closed the connection. */
bool cwist_h2_priv_input_ready(h2_conn *hc) {
    if (h2_has_buffered_input_locked(hc)) return true;
    struct pollfd pfd = {.fd = hc->conn->fd, .events = POLLIN};
    return poll(&pfd, 1, 0) > 0;
}

/**
 * @brief Read what has arrived of a @p len byte item, without waiting for the
 * rest: the caller returns to the frame loop, which can park the session.
 * @param got Bytes of @p buf already read; updated.
 * @return 1 when the item is complete, 0 when more has to arrive, -1 on EOF or
 *         a socket error.
 */
int cwist_h2_priv_rx_fill(h2_conn *hc, unsigned char *buf, size_t len, size_t *got) {
    uint64_t write_until = 0;
    while (*got < len) {
        size_t want = len - *got;
        int ssl_err = 0;
        int n = h2_read_locked(hc, buf + *got, (int)want, &ssl_err);
        if (n > 0) {
            *got += (size_t)n;
            h2_rx_note(hc, (size_t)n);
            continue;
        }
        if (n == 0) return -1;
        if (!hc->conn->ssl) {
            if (errno == EINTR) continue;
            return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
        }
        if (ssl_err == SSL_ERROR_WANT_READ) return 0;
        if (ssl_err != SSL_ERROR_WANT_WRITE) return -1;
        /* TLS has to write before it can read on, and the bytes it holds do
         * not show in poll(). Wait for the socket here as h2_write_all() does. */
        uint64_t now = cwist_h2_priv_now_ms();
        if (!write_until) write_until = now + (uint64_t)cwist_h2_priv_idle_timeout_ms();
        if (now >= write_until || h2_wait_socket(hc->conn, ssl_err, 100) != 0) return -1;
    }
    return 1;
}

static int h2_write_all(cwist_https_connection *conn, pthread_mutex_t *ssl_mu, const void *buf,
                        size_t len, size_t *written) {
    const unsigned char *p = (const unsigned char *)buf;
    if (written) *written = 0;
    int retries = 0;
    /* 100ms polls; keep the total wait under the connection idle deadline. */
    int max_retries = cwist_h2_priv_idle_timeout_ms() / 100;
    if (max_retries > 1000) max_retries = 1000;
    if (max_retries < 1) max_retries = 1;
    while (len > 0) {
        int err = 0;
        int n = cwist_h2_priv_write_locked(ssl_mu, conn, p, (int)len, &err);
        if (n <= 0) {
            if (n < 0) {
                if (conn->ssl) {
                    if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ) {
                        if (++retries > max_retries) return -1; /* ~overall timeout guard */
                        if (h2_wait_socket(conn, err, 100) != 0) return -1;
                        continue;
                    }
                } else {
                    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                        if (++retries > max_retries) return -1;
                        if (h2_wait_socket(conn, 0, 100) != 0) return -1;
                        continue;
                    }
                }
            }
            return -1;
        }
        retries = 0;
        p += n;
        len -= (size_t)n;
        if (written) *written += (size_t)n;
    }
    return 0;
}

void cwist_h2_priv_make_frame_header(unsigned char out[CWIST_HTTP2_FRAME_HEADER_SIZE], uint32_t len,
                                 uint8_t type, uint8_t flags, uint32_t stream_id) {
    h2_put_u24(out, len);
    out[3] = type;
    out[4] = flags;
    h2_put_u31(out + 5, stream_id);
}

/* --- Userspace frame batching ---
 * Frames accumulate in hc->out_buf and flush when the batch reaches the
 * threshold (CWIST_H2_BATCH_BYTES, default 64 KiB) or before any blocking
 * wait.  One write/SSL_write per batch instead of two per frame. */
#define CWIST_H2_BATCH_DEFAULT_BYTES (64 * 1024)

static size_t h2_batch_threshold(void) {
    static _Atomic size_t threshold = 0;
    size_t v = atomic_load_explicit(&threshold, memory_order_relaxed);
    if (v == 0) {
        v = (size_t)h2_env_long(getenv("CWIST_H2_BATCH_BYTES"), CWIST_H2_BATCH_DEFAULT_BYTES, 4096);
        atomic_store_explicit(&threshold, v, memory_order_relaxed);
    }
    return v;
}

/* Raw variants: caller must hold out_mu (or be single-threaded setup). */
static int h2_out_flush_raw(h2_conn *hc) {
    if (hc->out_len == 0) return 0;
    size_t written = 0;
    if (h2_write_all(hc->conn, cwist_h2_priv_ssl_mu(hc), hc->out_buf, hc->out_len, &written) != 0) {
        if (written > hc->out_len) written = hc->out_len;
        hc->out_len -= written;
        if (written > 0) memmove(hc->out_buf, hc->out_buf + written, hc->out_len);
        return -1;
    }
    hc->out_len = 0;
    return 0;
}

static int h2_out_reserve_raw(h2_conn *hc, size_t extra) {
    if (extra == 0) return 0;
    if (extra > SIZE_MAX - hc->out_len) return -1;
    size_t need = hc->out_len + extra;
    if (need <= hc->out_cap) return 0;
    size_t cap = hc->out_cap ? hc->out_cap : 16384;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    unsigned char *nb = (unsigned char *)cwist_realloc(hc->out_buf, cap);
    if (!nb) return -1;
    hc->out_buf = nb;
    hc->out_cap = cap;
    return 0;
}

static int h2_out_append_noflush_raw(h2_conn *hc, const void *buf, size_t len) {
    if (len == 0) return 0;
    if (h2_out_reserve_raw(hc, len) != 0) return -1;
    memcpy(hc->out_buf + hc->out_len, buf, len);
    hc->out_len += len;
    return 0;
}

static int h2_out_append_raw(h2_conn *hc, const void *buf, size_t len) {
    if (h2_out_append_noflush_raw(hc, buf, len) != 0) return -1;
    if (hc->out_len >= h2_batch_threshold()) return h2_out_flush_raw(hc);
    return 0;
}

/* The batch buffer is shared with hook-taken stream handler threads that
 * emit frames directly, so every mutation is serialized on out_mu. */
int cwist_h2_priv_out_flush(h2_conn *hc) {
    if (!hc->out_mu_init) return h2_out_flush_raw(hc);
    pthread_mutex_lock(&hc->out_mu);
    int rc = h2_out_flush_raw(hc);
    pthread_mutex_unlock(&hc->out_mu);
    return rc;
}

static int h2_out_append(h2_conn *hc, const void *buf, size_t len) {
    if (!hc->out_mu_init) return h2_out_append_raw(hc, buf, len);
    pthread_mutex_lock(&hc->out_mu);
    int rc = h2_out_append_raw(hc, buf, len);
    pthread_mutex_unlock(&hc->out_mu);
    return rc;
}

/* Batched frame write: appends to the connection batch buffer. */
/* Dynamic table size update to 0 (RFC 7541 section 6.3). */
static const unsigned char h2_hpack_size_update_zero = 0x20;

static bool h2_headers_need_size_update(const h2_conn *hc, uint8_t type) {
    return type == CWIST_HTTP2_FRAME_HEADERS && hc &&
           atomic_load_explicit(&hc->hpack_size_update, memory_order_acquire);
}

static void h2_out_lock(h2_conn *hc);
static void h2_out_unlock(h2_conn *hc);

/* Reserve header, optional HPACK size-update prefix, and payload together so
 * an OOM never leaves a dangling 9-byte frame header in hc->out_buf.
 * Caller holds out_mu. */
static int h2_write_frame_prefixed_locked(h2_conn *hc, uint8_t type, uint8_t flags,
                                          uint32_t stream_id, const unsigned char *payload,
                                          uint32_t len, bool prefix) {
    if (len > 0 && !payload) return -1;
    size_t prefix_len = prefix ? 1u : 0u;
    if ((size_t)len + prefix_len > 0xFFFFFFu) return -1;
    size_t total = CWIST_HTTP2_FRAME_HEADER_SIZE + prefix_len + (size_t)len;
    if (h2_out_reserve_raw(hc, total) != 0) return -1;
    unsigned char frame[CWIST_HTTP2_FRAME_HEADER_SIZE];
    cwist_h2_priv_make_frame_header(frame, len + (uint32_t)prefix_len, type, flags, stream_id);
    memcpy(hc->out_buf + hc->out_len, frame, sizeof(frame));
    hc->out_len += sizeof(frame);
    if (prefix) hc->out_buf[hc->out_len++] = h2_hpack_size_update_zero;
    if (len > 0) {
        memcpy(hc->out_buf + hc->out_len, payload, len);
        hc->out_len += len;
    }
    if (hc->out_len >= h2_batch_threshold()) return h2_out_flush_raw(hc);
    return 0;
}

int cwist_h2_priv_write_frame(h2_conn *hc, uint8_t type, uint8_t flags, uint32_t stream_id,
                          const unsigned char *payload, uint32_t len) {
    h2_out_lock(hc);
    bool prefix = h2_headers_need_size_update(hc, type);
    int rc = h2_write_frame_prefixed_locked(hc, type, flags, stream_id, payload, len, prefix);
    h2_out_unlock(hc);
    return rc;
}

/* Immediate frame write for paths without a connection context (push). */
static int h2_write_frame_now(cwist_https_connection *conn, uint8_t type, uint8_t flags,
                              uint32_t stream_id, const unsigned char *payload, uint32_t len) {
    unsigned char frame[CWIST_HTTP2_FRAME_HEADER_SIZE];
    cwist_h2_priv_make_frame_header(frame, len, type, flags, stream_id);
    if (h2_write_all(conn, NULL, frame, sizeof(frame), NULL) != 0) return -1;
    if (len > 0 && payload) return h2_write_all(conn, NULL, payload, len, NULL);
    return 0;
}

/* --- GOAWAY & WINDOW_UPDATE Helpers --- */

int cwist_h2_priv_send_goaway(h2_conn *hc, uint32_t last_stream_id, uint32_t error_code) {
    if (!hc->goaway_sent) {
        hc->goaway_sent = true;
        hc->goaway_last_id = last_stream_id;
    }
    unsigned char payload[8];
    h2_put_u31(payload, last_stream_id);
    h2_put_u32(payload + 4, error_code);
    return cwist_h2_priv_write_frame(hc, CWIST_HTTP2_FRAME_GOAWAY, 0, 0, payload, 8);
}

void cwist_h2_priv_drain_peer_goaway(cwist_https_connection *conn) {
    if (!conn || conn->fd < 0) return;
    shutdown(conn->fd, SHUT_WR);
    struct timeval timeout = {.tv_usec = 250000};
    setsockopt(conn->fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    unsigned char buf[2048];
    for (int i = 0; i < 64; i++) {
        ssize_t n = recv(conn->fd, buf, sizeof(buf), 0);
        if (n == 0) break;
        if (n < 0 && errno != EINTR) break;
    }
}

/* Remember a stream we reset so late frames from the peer are ignored. */
static void h2_note_local_reset(h2_conn *hc, uint32_t stream_id) {
    size_t n = sizeof(hc->local_reset_ids) / sizeof(hc->local_reset_ids[0]);
    hc->local_reset_ids[hc->local_reset_pos % n] = stream_id;
    hc->local_reset_pos++;
}

bool cwist_h2_priv_was_locally_reset(const h2_conn *hc, uint32_t stream_id) {
    size_t n = sizeof(hc->local_reset_ids) / sizeof(hc->local_reset_ids[0]);
    for (size_t i = 0; i < n; i++)
        if (stream_id != 0 && hc->local_reset_ids[i] == stream_id) return true;
    return false;
}

/* Unbudgeted RST_STREAM for paths that reset a stream we already accepted. */
int cwist_h2_priv_write_rst_raw(h2_conn *hc, uint32_t stream_id, uint32_t error_code) {
    unsigned char payload[4];
    h2_put_u32(payload, error_code);
    h2_note_local_reset(hc, stream_id);
    return cwist_h2_priv_write_frame(hc, CWIST_HTTP2_FRAME_RST_STREAM, 0, stream_id, payload, 4);
}

/* Send RST_STREAM for stream_id with error_code.
 * Returns  0 on success,
 *         -1 on write error,
 *         -2 when the outbound RST budget is depleted (GOAWAY/ENHANCE_YOUR_CALM
 *            already sent; caller must close the connection).
 * The -2 path implements the "Made You Reset" mitigation (issue #97): once
 * the server has sent as many RST_STREAMs in a rolling window as it accepts
 * from the client (h2_max_rst_burst/h2_max_rst_rate), it switches to GOAWAY
 * so a client flooding new streams past the concurrency cap can't drive
 * unbounded frame writes from the server. */
int cwist_h2_priv_send_rst_stream(h2_conn *hc, uint32_t stream_id, uint32_t error_code) {
    if (!cwist_h2_priv_conn_consume_out_rst_budget(hc)) {
        CWIST_LOG_WARN("[h2] outbound RST_STREAM budget exhausted on stream %u "
                       "(Made You Reset / issue #97 mitigation triggered)",
                       stream_id);
        cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_ENHANCE_YOUR_CALM);
        return -2;
    }
    return cwist_h2_priv_write_rst_raw(hc, stream_id, error_code);
}

int cwist_h2_priv_send_window_update(h2_conn *hc, uint32_t stream_id, int32_t increment) {
    unsigned char payload[4];
    h2_put_u31(payload, (uint32_t)increment);
    return cwist_h2_priv_write_frame(hc, CWIST_HTTP2_FRAME_WINDOW_UPDATE, 0, stream_id, payload, 4);
}

/* A request stream still waiting on client input (header block complete,
 * no END_STREAM yet). Hook-taken streams are excluded: the hook owns their
 * lifetime and deadline (gRPC streaming calls may legitimately idle). */
bool cwist_h2_priv_stream_awaits_input(const h2_stream *s) {
    return s->input_deadline_ms && !s->remote_closed && !s->hook_ctx && !s->sse_handle && s->req &&
           !s->response && !s->async_response;
}

/* Most body bytes a stream may send. A body of unknown length gets one byte
 * past the limit, so an oversized one is refused instead of left waiting. */
static int64_t h2_upload_max(const h2_stream *s) {
    return s->has_content_length ? (int64_t)s->content_length
                                 : (int64_t)CWIST_HTTP_MAX_BODY_SIZE + 1;
}

/* Receive window an upload should have open now. */
static int64_t h2_upload_want(const h2_stream *s) {
    int64_t got = (int64_t)s->body_charged;
    int64_t want = h2_upload_max(s) - got;
    if (!s->has_content_length) {
        int64_t step = got > CWIST_HTTP2_UPLOAD_STEP ? got : CWIST_HTTP2_UPLOAD_STEP;
        if (want > step) want = step;
    }
    return want;
}

/* Whether enough of that window is missing to be worth a WINDOW_UPDATE. */
static bool h2_upload_wants_credit(const h2_stream *s) {
    int64_t want = h2_upload_want(s);
    int64_t missing = want - (int64_t)s->fc.receive_window;
    return missing > 0 && missing * 4 >= want;
}

/**
 * @brief Return stream credit to buffered uploads while the body budget has
 * room for it (#1629).
 * Handlers run only on complete bodies, so credit handed out evenly could
 * leave several half-received bodies waiting for each other. Room for one
 * full body is therefore kept for the oldest upload that still needs credit,
 * so it always finishes and its share returns. The initial window of every
 * stream the client may still open is set aside as well. A budget too small for that layout gives
 * the oldest upload all the credit it asks for, and REFUSED_STREAM enforces the budget. Not used
 * for hook-taken streams and sequenced connections.
 * @param hc Connection to serve, called on its own thread.
 * @return 0 on success, -1 on a write error, -2 when the outbound RST budget is exhausted.
 */
int cwist_h2_priv_upload_credit(h2_conn *hc) {
    hc->upload_check = false;
    hc->upload_waiting = false;
    if (hc->sequenced_data) return 0;

    const int64_t budget = (int64_t)cwist_h2_priv_conn_body_budget();
    const int64_t full_body = (int64_t)CWIST_HTTP_MAX_BODY_SIZE + 1;
    const int64_t limit = budget < full_body - 1 ? budget : full_body - 1;
    h2_stream *uploads[CWIST_HTTP2_MAX_CONCURRENT_STREAMS];
    size_t count = 0;
    int64_t held = 0;

    for (h2_stream *s = hc->streams, *next; s; s = next) {
        next = s->next;
        if (!cwist_h2_priv_stream_awaits_input(s)) {
            held += (int64_t)s->body_charged;
            continue;
        }
        if (s->has_content_length && (int64_t)s->content_length > limit) {
            /* It can never fit: refuse it before the client sends it. */
            uint32_t id = s->stream_id;
            CWIST_LOG_WARN("[h2] content-length of stream %u is over the request body limit", id);
            int rc = cwist_h2_priv_send_rst_stream(hc, id, H2_ERR_REFUSED_STREAM);
            cwist_h2_priv_stream_remove(hc, id);
            if (rc != 0) return rc;
            continue;
        }
        int64_t share = (int64_t)s->body_charged + (int64_t)s->fc.receive_window;
        held += share < h2_upload_max(s) ? share : h2_upload_max(s);
        if (count < CWIST_HTTP2_MAX_CONCURRENT_STREAMS) uploads[count++] = s;
    }

    int64_t unopened = hc->active_client_streams < CWIST_HTTP2_MAX_CONCURRENT_STREAMS
                           ? CWIST_HTTP2_MAX_CONCURRENT_STREAMS - (int64_t)hc->active_client_streams
                           : 0;
    const bool small_budget = budget < full_body + (int64_t)CWIST_HTTP2_MAX_CONCURRENT_STREAMS *
                                                       CWIST_HTTP2_INITIAL_STREAM_CREDIT;
    uint64_t deadline = cwist_h2_priv_now_ms() + cwist_h2_priv_stream_timeout_ms();
    bool oldest = true;
    /* The stream list is newest first. */
    while (count > 0) {
        h2_stream *s = uploads[--count];
        if (h2_upload_max(s) - (int64_t)s->body_charged <= (int64_t)s->fc.receive_window)
            continue; /* every byte it may send is already granted */
        bool first = oldest;
        oldest = false;
        if (!h2_upload_wants_credit(s)) continue;

        int64_t missing = h2_upload_want(s) - (int64_t)s->fc.receive_window;
        int64_t room = budget - held - unopened * CWIST_HTTP2_INITIAL_STREAM_CREDIT;
        if (!first)
            room -= full_body;
        else if (small_budget)
            room = missing;
        int64_t grant = missing < room ? missing : room;
        if (grant > 0 && (grant == missing || first || grant >= CWIST_HTTP2_UPLOAD_MIN_GRANT)) {
            if (cwist_h2_priv_send_window_update(hc, s->stream_id, (int32_t)grant) != 0) return -1;
            s->fc.receive_window += (uint32_t)grant;
            held += grant;
        }
        if (grant < missing) {
            /* Held back by us, not stalled by the client. */
            hc->upload_waiting = true;
            s->input_deadline_ms = deadline;
        }
    }
    return 0;
}

/* Adaptive receive-window refill driven by the flow-control module: emits a
 * WINDOW_UPDATE only once at least half of the (RTT-scaled) target window
 * has been consumed, instead of the old fixed 32 KiB threshold. Streams
 * buffered for a handler get their credit from h2_upload_credit() instead;
 * the others are raised to the full window once they use the initial one. */
int cwist_h2_priv_auto_window_update(h2_conn *hc, h2_stream *s) {
    unsigned char frame_buf[13];
    size_t written = 0;
    uint64_t now = cwist_h2_priv_now_us();

    int r = cwist_http2_flow_control_maybe_window_update(&hc->fc, frame_buf, sizeof(frame_buf),
                                                         &written, now, false);
    if (r < 0) return -1;
    if (r > 0 && h2_out_append(hc, frame_buf, written) != 0) return -1;

    if (s && !s->hook_ctx && !hc->sequenced_data) {
        if (!s->remote_closed && h2_upload_wants_credit(s)) hc->upload_check = true;
    } else if (s && !s->window_raised) {
        if (s->remote_closed || s->fc.receive_window > CWIST_HTTP2_INITIAL_STREAM_CREDIT / 2)
            return 0;
        uint32_t increment = CWIST_HTTP2_MAX_RECEIVE_WINDOW - s->fc.receive_window;
        if (cwist_h2_priv_send_window_update(hc, s->stream_id, (int32_t)increment) != 0) return -1;
        s->fc.receive_window = CWIST_HTTP2_MAX_RECEIVE_WINDOW;
        s->fc.pending_update = 0;
        s->window_raised = true;
    } else if (s) {
        written = 0;
        r = cwist_http2_stream_flow_control_maybe_window_update(
            &hc->fc, &s->fc, frame_buf, sizeof(frame_buf), &written, now, false);
        if (r < 0) return -1;
        if (r > 0 && h2_out_append(hc, frame_buf, written) != 0) return -1;
    }
    return 0;
}

void cwist_h2_priv_fc_lock(h2_conn *hc) {
    if (hc->fc_mu_init) pthread_mutex_lock(&hc->fc_mu);
}

void cwist_h2_priv_fc_unlock(h2_conn *hc) {
    if (hc->fc_mu_init) pthread_mutex_unlock(&hc->fc_mu);
}

/* Pace at twice what the peer's connection window allows per round trip, so
 * pacing smooths bursts and the windows limit the throughput (#1628). Call
 * with fc_mu held after an RTT sample or when the window reached a new
 * peak. */
void cwist_h2_priv_pacing_retune(h2_conn *hc) {
    if (!hc->fc.rtt_initialized) return;
    uint64_t window =
        hc->peak_send_window > hc->fc.target_window ? hc->peak_send_window : hc->fc.target_window;
    uint64_t rate = 2 * window * 1000000U / (hc->fc.srtt_us ? hc->fc.srtt_us : 1U);
    if (rate > hc->fc.pacing_rate_bytes_per_sec) hc->fc.pacing_rate_bytes_per_sec = rate;
}

/* How many bytes may be sent right now: peer window credit, throttled by
 * RTT pacing once the first PING sample has calibrated it. */
uint32_t cwist_h2_priv_send_allowance_raw(h2_conn *hc, h2_stream *s, uint32_t requested) {
    if (s && s->fc.send_window <= 0) return 0;
    uint32_t allowed = requested;
    if (allowed > hc->fc.send_window) allowed = hc->fc.send_window;
    if (s && (int64_t)allowed > s->fc.send_window) allowed = (uint32_t)s->fc.send_window;
    if (s && hc->fc.rtt_initialized && allowed > 0) {
        size_t paced =
            cwist_http2_flow_control_pacing_allowance(&hc->fc, &s->fc, allowed, cwist_h2_priv_now_us());
        if (paced < allowed) allowed = (uint32_t)paced;
    }
    return allowed;
}

static uint32_t h2_send_allowance(h2_conn *hc, h2_stream *s, uint32_t requested) {
    cwist_h2_priv_fc_lock(hc);
    uint32_t allowed = cwist_h2_priv_send_allowance_raw(hc, s, requested);
    cwist_h2_priv_fc_unlock(hc);
    return allowed;
}

void cwist_h2_priv_commit_send_raw(h2_conn *hc, h2_stream *s, uint32_t bytes) {
    atomic_fetch_add_explicit(&hc->wu_credit_earned,
                              2 + bytes / CWIST_HTTP2_BYTES_PER_WINDOW_UPDATE,
                              memory_order_relaxed);
    if (s && hc->fc.rtt_initialized) {
        /* Allowance was already vetted by h2_send_allowance, so this always
         * succeeds and debits windows + pacing tokens together. */
        cwist_http2_flow_control_reserve_send(&hc->fc, &s->fc, bytes, cwist_h2_priv_now_us());
        return;
    }
    hc->fc.send_window -= bytes;
    if (s) s->fc.send_window -= bytes;
}

static uint32_t h2_connection_send_window(h2_conn *hc) {
    cwist_h2_priv_fc_lock(hc);
    uint32_t window = hc->fc.send_window;
    cwist_h2_priv_fc_unlock(hc);
    return window;
}

static int64_t h2_stream_send_window(h2_conn *hc, h2_stream *s) {
    cwist_h2_priv_fc_lock(hc);
    int64_t window = s->fc.send_window;
    cwist_h2_priv_fc_unlock(hc);
    return window;
}

/* Park a hook-taken handler thread until send credit may be available again,
 * the stream is aborted/detached, or no frame has arrived for a full idle
 * deadline.  The dispatcher thread owns socket reads and applies WINDOW_UPDATE
 * credit, then signals fc_cond; the caller must hold fc_mu with s->fc_waiters
 * already incremented, and must NOT hold out_mu (the dispatcher may need it to
 * flush its own frames while we wait).
 * Returns 0 when credit may be available, -1 on abort, teardown, or stall
 * timeout. */
static int h2_fc_wait_credit_locked(h2_conn *hc, h2_stream *s) {
    int rc = -1;
    for (;;) {
        if (s->send_aborted || s->fc_detached) break;
        if (cwist_h2_priv_send_allowance_raw(hc, s, 1) > 0) {
            rc = 0;
            break;
        }
        if (cwist_h2_priv_now_ms() -
                atomic_load_explicit(&hc->last_activity, memory_order_relaxed) >=
            (uint64_t)cwist_h2_priv_idle_timeout_ms())
            break;
        struct timespec ts;
        clock_gettime(cwist_cond_clockid(), &ts);
        /* With window left only pacing holds us back, and its tokens refill
         * without a signal; otherwise a WINDOW_UPDATE wakes the wait. */
        bool paced = hc->fc.send_window > 0 && s->fc.send_window > 0;
        ts.tv_nsec += paced ? 2000000L : 100000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&hc->fc_cond, &hc->fc_mu, &ts);
    }
    return rc;
}

/* Send a PING carrying a monotonic timestamp; the matching ACK yields an
 * RTT sample that feeds the adaptive window/pacing tuning. */
int cwist_h2_priv_send_ping(h2_conn *hc) {
    uint64_t now = cwist_h2_priv_now_us();
    unsigned char p[8];
    for (int i = 0; i < 8; i++) p[i] = (unsigned char)(now >> (56 - 8 * i));
    if (cwist_h2_priv_write_frame(hc, CWIST_HTTP2_FRAME_PING, 0, 0, p, 8) != 0) return -1;
    memcpy(hc->ping_payload, p, 8);
    hc->ping_sent_us = now;
    hc->ping_outstanding = true;
    return 0;
}

/* Ask for the next RTT sample unless one is under way or the PING credits are
 * used up. The frame loop calls it again on its next turn. */
void cwist_h2_priv_sample_rtt(h2_conn *hc) {
    if (hc->ping_outstanding) return;
    uint64_t now = cwist_h2_priv_now_ms();
    uint64_t earned = (now - hc->rtt_refill_ms) / H2_RTT_PING_INTERVAL_MS;
    if (earned >= H2_RTT_PING_BURST - hc->rtt_pings) {
        hc->rtt_pings = H2_RTT_PING_BURST;
        hc->rtt_refill_ms = now;
    } else {
        hc->rtt_pings += (uint32_t)earned;
        hc->rtt_refill_ms += earned * H2_RTT_PING_INTERVAL_MS;
    }
    if (hc->rtt_pings == 0) return;
    hc->rtt_pings--;
    hc->rtt_sampling = false;
    cwist_h2_priv_send_ping(hc);
}

/* --- Response Senders --- */

static int h2_stream_write_frame_prefixed_locked(h2_conn *hc, uint8_t type, uint8_t flags,
                                                 uint32_t stream_id, const unsigned char *payload,
                                                 uint32_t len, bool prefix);

static int h2_stream_write_frame_locked(h2_conn *hc, uint8_t type, uint8_t flags,
                                        uint32_t stream_id, const unsigned char *payload,
                                        uint32_t len);

/* Send an encoded header block as HEADERS, splitting into CONTINUATION
 * frames when it exceeds the peer's advertised max frame size.  base_flags
 * (e.g. END_STREAM) applies to the HEADERS frame only.  Caller holds out_mu
 * when hc != NULL so HEADERS and CONTINUATION frames remain contiguous. */
static int h2_send_header_block_locked(h2_conn *hc, cwist_https_connection *conn,
                                       uint32_t stream_id, const unsigned char *block,
                                       size_t block_len, uint32_t max_frame, uint8_t base_flags) {
    if (max_frame == 0) max_frame = CWIST_HTTP2_MAX_FRAME_SIZE;
    size_t sent = 0;
    uint8_t type = CWIST_HTTP2_FRAME_HEADERS;
    uint8_t flags = base_flags;
    while (true) {
        size_t chunk = block_len - sent;
        /* Read hpack_size_update once under out_mu and pass prefix through so
         * a concurrent SETTINGS frame cannot grow the frame past max_frame. */
        bool prefix = h2_headers_need_size_update(hc, type);
        size_t cap = max_frame - (prefix ? 1u : 0u);
        if (cap == 0) return -1;
        if (chunk > cap) chunk = cap;
        uint8_t frame_flags = flags;
        if (sent + chunk == block_len) frame_flags |= CWIST_HTTP2_FLAG_END_HEADERS;
        int rc = hc ? h2_stream_write_frame_prefixed_locked(hc, type, frame_flags, stream_id,
                                                            block + sent, (uint32_t)chunk, prefix)
                    : h2_write_frame_now(conn, type, frame_flags, stream_id, block + sent,
                                         (uint32_t)chunk);
        if (rc != 0) return -1;
        sent += chunk;
        if (sent == block_len) return 0;
        type = CWIST_HTTP2_FRAME_CONTINUATION;
        flags = 0; /* END_STREAM is illegal on CONTINUATION */
    }
}

static int h2_send_header_block(h2_conn *hc, cwist_https_connection *conn, uint32_t stream_id,
                                const unsigned char *block, size_t block_len, uint32_t max_frame,
                                uint8_t base_flags) {
    if (!hc) {
        return h2_send_header_block_locked(NULL, conn, stream_id, block, block_len, max_frame,
                                           base_flags);
    }
    h2_out_lock(hc);
    int rc =
        h2_send_header_block_locked(hc, conn, stream_id, block, block_len, max_frame, base_flags);
    h2_out_unlock(hc);
    return rc;
}

/* Encode response headers into stack_buf if provided and large enough,
 * falling back to a heap buffer that doubles until the block fits (up to
 * 1 MiB).  The old fixed 8 KiB stack buffer made any response with a large
 * header set (big cookies, JWTs) abort the whole connection, which browsers
 * surface as ERR_INVALID_RESPONSE. */
static unsigned char *h2_encode_response_block_buf(cwist_http_response *res,
                                                   unsigned char *stack_buf, size_t stack_cap,
                                                   size_t *out_len, uint64_t *out_list_size,
                                                   bool grpc_mode, bool head) {
    if (stack_buf && stack_cap > 0) {
        uint64_t list_size = 0;
        size_t n =
            cwist_h2_priv_encode_response_headers(res, stack_buf, stack_cap, grpc_mode, head, &list_size);
        if (n > 0) {
            *out_len = n;
            if (out_list_size) *out_list_size = list_size;
            return stack_buf;
        }
        if (res->stream_mode) return NULL;
    }
    size_t cap = 16384;
    unsigned char *buf = NULL;
    while (cap <= (1u << 20)) {
        unsigned char *nb = (unsigned char *)cwist_realloc(buf, cap);
        if (!nb) {
            cwist_free(buf);
            return NULL;
        }
        buf = nb;
        uint64_t list_size = 0;
        size_t n = cwist_h2_priv_encode_response_headers(res, buf, cap, grpc_mode, head, &list_size);
        if (n > 0) {
            *out_len = n;
            if (out_list_size) *out_list_size = list_size;
            return buf;
        }
        if (res->stream_mode) break;
        cap *= 2;
    }
    cwist_free(buf);
    return NULL;
}

static unsigned char *h2_encode_response_block(cwist_http_response *res, size_t *out_len,
                                               uint64_t *out_list_size, bool grpc_mode, bool head) {
    return h2_encode_response_block_buf(res, NULL, 0, out_len, out_list_size, grpc_mode, head);
}

/* Encode literal (never-indexed, non-huffman) header pairs; used for
 * trailer blocks and hook-driven response headers. */
static size_t h2_encode_header_pairs(unsigned char *dst, size_t dst_cap,
                                     const cwist_http2_header *pairs, size_t count) {
    size_t pos = 0;
    for (size_t i = 0; i < count; i++) {
        if (!pairs[i].name || !pairs[i].value) continue;
        size_t n =
            cwist_h2_priv_encode_literal_header(dst + pos, dst_cap - pos, pairs[i].name, pairs[i].value);
        if (n == 0) return 0;
        pos += n;
    }
    return pos;
}

/**
 * @brief Compute a sequenced chunk payload size that fits the current window.
 */
static uint16_t h2_seq_chunk_payload(h2_conn *hc, h2_stream *s, uint32_t max_frame_size) {
    uint16_t max_payload = CWIST_HTTP2_SEQ_CHUNK_PAYLOAD(max_frame_size);
    uint32_t eff_window = h2_send_allowance(hc, s, max_payload + CWIST_SEQ_HEADER_SIZE);
    if (eff_window <= CWIST_SEQ_HEADER_SIZE) return 0;
    uint32_t allowed_payload = eff_window - CWIST_SEQ_HEADER_SIZE;
    return (allowed_payload < (uint32_t)max_payload) ? (uint16_t)allowed_payload : max_payload;
}

/**
 * @brief Send a file body as sequenced DATA frames that resume when credit arrives.
 */
static int h2_send_seq_file_body(h2_conn *hc, h2_stream *s, uint32_t stream_id, int fd,
                                 off_t offset, size_t body_len, uint32_t max_frame_size) {
    if (body_len == 0) return -1;
    if (s->response_chunk_payload == 0) {
        uint16_t chunk_payload = h2_seq_chunk_payload(hc, s, max_frame_size);
        while (chunk_payload == 0) {
            if (h2_connection_send_window(hc) <= CWIST_SEQ_HEADER_SIZE ||
                h2_stream_send_window(hc, s) <= CWIST_SEQ_HEADER_SIZE) {
                if (cwist_h2_priv_out_flush(hc) != 0) return -1;
                return 1;
            }
            hc->pacing_waiting = true;
            return 1;
        }
        size_t total_chunks = (body_len - 1) / chunk_payload + 1;
        if (total_chunks > UINT16_MAX) {
            CWIST_LOG_WARN("[h2] sequenced file body needs %zu chunks (max %u); rejecting",
                           total_chunks, (unsigned)UINT16_MAX);
            return -1;
        }
        s->response_chunk_payload = chunk_payload;
        s->response_total_chunks = (uint32_t)total_chunks;
    }

    uint16_t chunk_payload = s->response_chunk_payload;
    const size_t turn_start = s->response_sent;
    while (s->response_chunk_index < s->response_total_chunks && s->response_sent < body_len) {
        if (s->response_sent - turn_start >= CWIST_HTTP2_SEND_QUANTUM) {
            hc->send_more = true;
            return 1;
        }
        if (h2_connection_send_window(hc) == 0 || h2_stream_send_window(hc, s) <= 0) {
            if (cwist_h2_priv_out_flush(hc) != 0) return -1;
            return 1;
        }
        size_t remaining = body_len - s->response_sent;
        size_t plen = remaining > chunk_payload ? chunk_payload : remaining;
        size_t chunk_len = CWIST_SEQ_HEADER_SIZE + plen;

        cwist_scratch_t chunk_s CWIST_SCRATCH_DEFER = {0};
        unsigned char *chunk = (unsigned char *)cwist_scratch_alloc(&chunk_s, chunk_len);
        if (!chunk) return -1;
        size_t got = 0;
        while (got < plen) {
            ssize_t r;
            do {
                r = pread(fd, chunk + CWIST_SEQ_HEADER_SIZE + got, plen - got,
                          offset + (off_t)(s->response_sent + got));
            } while (r < 0 && errno == EINTR);
            if (r <= 0) return -1;
            got += (size_t)r;
        }
        uint32_t index = s->response_chunk_index + 1;
        cwist_seq_chunk_build_header(chunk, index, (uint16_t)s->response_total_chunks,
                                     (uint16_t)plen, chunk_payload);
        uint8_t flags = (index == s->response_total_chunks) ? CWIST_HTTP2_FLAG_END_STREAM : 0;

        h2_out_lock(hc);
        cwist_h2_priv_fc_lock(hc);
        if (cwist_h2_priv_send_allowance_raw(hc, s, (uint32_t)chunk_len) < chunk_len) {
            bool exhausted = (hc->fc.send_window < (uint32_t)chunk_len ||
                              s->fc.send_window < (int64_t)chunk_len);
            cwist_h2_priv_fc_unlock(hc);
            if (h2_out_flush_raw(hc) != 0) {
                h2_out_unlock(hc);
                return -1;
            }
            h2_out_unlock(hc);
            if (!exhausted) hc->pacing_waiting = true;
            return 1;
        }
        s->send_xor ^= cwist_h2_priv_xor_bytes(chunk, chunk_len);
        cwist_h2_priv_commit_send_raw(hc, s, (uint32_t)chunk_len);
        cwist_h2_priv_fc_unlock(hc);
        if (h2_stream_write_frame_locked(hc, CWIST_HTTP2_FRAME_DATA, flags, stream_id, chunk,
                                         (uint32_t)chunk_len) != 0) {
            h2_out_unlock(hc);
            return -1;
        }
        h2_out_unlock(hc);
        s->response_sent += plen;
        s->response_chunk_index = index;
    }
    return cwist_h2_priv_out_flush(hc);
}

/**
 * @brief Send a memory body as sequenced DATA frames that resume when credit arrives.
 */
static int h2_send_seq_memory_body(h2_conn *hc, h2_stream *s, uint32_t stream_id,
                                   const uint8_t *body_data, size_t body_len,
                                   uint32_t max_frame_size) {
    if (s->response_chunk_payload == 0) {
        uint16_t chunk_payload = h2_seq_chunk_payload(hc, s, max_frame_size);
        while (chunk_payload == 0) {
            if (h2_connection_send_window(hc) <= CWIST_SEQ_HEADER_SIZE ||
                h2_stream_send_window(hc, s) <= CWIST_SEQ_HEADER_SIZE) {
                if (cwist_h2_priv_out_flush(hc) != 0) return -1;
                return 1;
            }
            hc->pacing_waiting = true;
            return 1;
        }
        if (body_len == 0) return -1;
        size_t total_chunks = (body_len - 1) / chunk_payload + 1;
        if (total_chunks > UINT16_MAX) {
            CWIST_LOG_WARN("[h2] sequenced memory body needs %zu chunks (max %u); rejecting",
                           total_chunks, (unsigned)UINT16_MAX);
            return -1;
        }
        s->response_chunk_payload = chunk_payload;
        s->response_total_chunks = (uint32_t)total_chunks;
    }

    cwist_seq_message_t msg;
    if (!cwist_seq_split(body_data, body_len, s->response_chunk_payload, &msg)) return -1;

    /* Splitting copies the whole body, so a resumed turn is kept long. */
    const size_t turn_start = s->response_sent;
    const size_t turn_len =
        CWIST_HTTP2_SEND_QUANTUM > body_len / 8 ? CWIST_HTTP2_SEND_QUANTUM : body_len / 8;
    for (size_t i = s->response_chunk_index; i < msg.count; i = s->response_chunk_index) {
        if (s->response_sent - turn_start >= turn_len) {
            hc->send_more = true;
            cwist_seq_message_free(&msg);
            return 1;
        }
        if (h2_connection_send_window(hc) == 0 || h2_stream_send_window(hc, s) <= 0) {
            if (cwist_h2_priv_out_flush(hc) != 0) goto fail;
            cwist_seq_message_free(&msg);
            return 1;
        }
        size_t chunk_len = msg.chunk_lens[i];
        uint8_t flags = (i + 1 == msg.count) ? CWIST_HTTP2_FLAG_END_STREAM : 0;
        h2_out_lock(hc);
        cwist_h2_priv_fc_lock(hc);
        if (cwist_h2_priv_send_allowance_raw(hc, s, (uint32_t)chunk_len) < chunk_len) {
            bool exhausted = (hc->fc.send_window < (uint32_t)chunk_len ||
                              s->fc.send_window < (int64_t)chunk_len);
            cwist_h2_priv_fc_unlock(hc);
            if (h2_out_flush_raw(hc) != 0) {
                h2_out_unlock(hc);
                goto fail;
            }
            h2_out_unlock(hc);
            cwist_seq_message_free(&msg);
            if (!exhausted) hc->pacing_waiting = true;
            return 1;
        }
        s->send_xor ^= cwist_h2_priv_xor_bytes(msg.chunks[i], chunk_len);
        cwist_h2_priv_commit_send_raw(hc, s, (uint32_t)chunk_len);
        cwist_h2_priv_fc_unlock(hc);
        if (h2_stream_write_frame_locked(hc, CWIST_HTTP2_FRAME_DATA, flags, stream_id,
                                         msg.chunks[i], (uint32_t)chunk_len) != 0) {
            h2_out_unlock(hc);
            goto fail;
        }
        h2_out_unlock(hc);
        s->response_sent += chunk_len - CWIST_SEQ_HEADER_SIZE;
        s->response_chunk_index++;
    }

    cwist_seq_message_free(&msg);
    return cwist_h2_priv_out_flush(hc);

fail:
    cwist_seq_message_free(&msg);
    return -1;
}

/* --- Hook-driven stream senders (public API) ---
 *
 * Called from hook-taken stream handler threads; frames are appended under
 * out_mu (so a whole frame never interleaves with dispatcher writes) and
 * flushed immediately for low-latency streaming. */

/**
 * @brief Take the outbound batch buffer mutex.
 * Serializes frame writes between the dispatcher loop and hook-taken handler
 * threads.  No-op when the mutex was never initialized.
 */
static void h2_out_lock(h2_conn *hc) {
    if (hc->out_mu_init) pthread_mutex_lock(&hc->out_mu);
}

/**
 * @brief Release the outbound batch buffer mutex.  No-op when the mutex was
 * never initialized.
 */
static void h2_out_unlock(h2_conn *hc) {
    if (hc->out_mu_init) pthread_mutex_unlock(&hc->out_mu);
}

/* Caller holds out_mu. */
static int h2_stream_write_frame_prefixed_locked(h2_conn *hc, uint8_t type, uint8_t flags,
                                                 uint32_t stream_id, const unsigned char *payload,
                                                 uint32_t len, bool prefix) {
    return h2_write_frame_prefixed_locked(hc, type, flags, stream_id, payload, len, prefix);
}

static int h2_stream_write_frame_locked(h2_conn *hc, uint8_t type, uint8_t flags,
                                        uint32_t stream_id, const unsigned char *payload,
                                        uint32_t len) {
    return h2_stream_write_frame_prefixed_locked(hc, type, flags, stream_id, payload, len, false);
}

/* Caller holds out_mu.  Encode :status plus literal header pairs into a
 * heap block (doubling until it fits, capped at 1 MiB). */
static unsigned char *h2_encode_stream_block_locked(int status, const cwist_http2_header *pairs,
                                                    size_t count, size_t *out_len) {
    size_t cap = 1024;
    unsigned char *buf = NULL;
    while (cap <= (1u << 20)) {
        unsigned char *nb = (unsigned char *)cwist_realloc(buf, cap);
        if (!nb) {
            cwist_free(buf);
            return NULL;
        }
        buf = nb;
        size_t pos = 0;
        if (status == 200) {
            buf[pos++] = 0x88;
        } else {
            char status_str[16];
            snprintf(status_str, sizeof(status_str), "%d", status);
            buf[pos] = 0x00;
            size_t n = h2_encode_integer(buf + pos, cap - pos, 0, 4);
            if (n == 0) goto grow;
            pos += n;
            n = h2_encode_string(buf + pos, cap - pos, ":status");
            if (n == 0) goto grow;
            pos += n;
            n = h2_encode_string(buf + pos, cap - pos, status_str);
            if (n == 0) goto grow;
            pos += n;
        }
        {
            size_t n = h2_encode_header_pairs(buf + pos, cap - pos, pairs, count);
            if (n == 0 && count > 0) goto grow;
            pos += n;
        }
        *out_len = pos;
        return buf;
    grow:
        cap *= 2;
    }
    cwist_free(buf);
    return NULL;
}

int cwist_http2_stream_send_headers(cwist_h2_stream *stream, int status,
                                    const cwist_http2_header *headers, size_t header_count,
                                    int end_stream) {
    if (!stream || !stream->hc) return -1;
    h2_conn *hc = stream->hc;
    uint64_t list_size = cwist_h2_priv_status_headers_list_size(status, headers, header_count);
    if (cwist_h2_priv_exceeds_peer_header_list_size(hc, list_size)) {
        CWIST_LOG_WARN("[HTTP/2] stream %u headers (%llu bytes) exceed peer "
                       "SETTINGS_MAX_HEADER_LIST_SIZE",
                       stream->stream_id, (unsigned long long)list_size);
        return -1;
    }
    h2_out_lock(hc);
    size_t block_len = 0;
    unsigned char *block = h2_encode_stream_block_locked(status, headers, header_count, &block_len);
    if (!block) {
        h2_out_unlock(hc);
        return -1;
    }
    uint8_t flags = end_stream ? CWIST_HTTP2_FLAG_END_STREAM : 0;
    uint32_t max_frame = atomic_load_explicit(&hc->peer_max_frame_size, memory_order_acquire);
    int rc = h2_send_header_block_locked(hc, hc->conn, stream->stream_id, block, block_len,
                                         max_frame, flags);
    cwist_free(block);
    if (rc == 0) rc = h2_out_flush_raw(hc);
    h2_out_unlock(hc);
    return rc;
}

/**
 * @brief Send DATA on a hook-taken stream, honoring flow-control credit.
 * Splits @p data into peer_max_frame_size chunks.  When the send window is
 * exhausted the batch buffer is flushed and the calling handler thread parks
 * on the connection's fc_cond until the dispatcher applies WINDOW_UPDATE
 * credit or the stream goes away; credit is re-checked under out_mu before
 * each frame is written.
 * @param stream Stream to send on; must belong to a live connection.
 * @param data Payload bytes.
 * @param len Payload length.
 * @return 0 when the whole payload was queued/written, -1 on send failure or
 *         stream/connection teardown.
 */
/* Wake any handler thread blocked in h2_fc_wait_credit() on this stream and
 * prevent further DATA frames from being emitted (used by gRPC deadline/fail
 * paths on the dispatcher thread to break session->wmu deadlocks). */
void cwist_http2_stream_abort_send(cwist_h2_stream *stream) {
    if (!stream || !stream->hc) return;
    h2_conn *hc = stream->hc;
    if (!hc->fc_mu_init) return;
    pthread_mutex_lock(&hc->fc_mu);
    stream->send_aborted = true;
    pthread_cond_broadcast(&hc->fc_cond);
    pthread_mutex_unlock(&hc->fc_mu);
}

int cwist_http2_stream_send_data(cwist_h2_stream *stream, const unsigned char *data, size_t len) {
    if (!stream || !stream->hc) return -1;
    if (len == 0) return 0;
    h2_conn *hc = stream->hc;
    uint32_t max_frame = atomic_load_explicit(&hc->peer_max_frame_size, memory_order_acquire);
    if (max_frame == 0) max_frame = CWIST_HTTP2_MAX_FRAME_SIZE;

    /* Keep fc_waiters > 0 for the full send loop, including across the
     * unlock/relock between h2_fc_wait_credit_locked() and out_mu -> fc_mu,
     * so cwist_h2_priv_stream_remove() cannot free or recycle @p stream into
     * the stream pool while this thread still references it. */
    bool waiter_held = false;
    uint32_t stream_id = 0;
    if (hc->fc_mu_init) {
        pthread_mutex_lock(&hc->fc_mu);
        if (stream->send_aborted || stream->fc_detached) {
            pthread_mutex_unlock(&hc->fc_mu);
            return -1;
        }
        stream_id = stream->stream_id;
        stream->fc_waiters++;
        waiter_held = true;
        pthread_mutex_unlock(&hc->fc_mu);
    } else {
        stream_id = stream->stream_id;
    }

    size_t sent = 0;
    int rc = 0;
    while (sent < len) {
        uint32_t chunk = (uint32_t)((len - sent) > max_frame ? max_frame : (len - sent));
        bool need_wait = false;
        if (hc->fc_mu_init) {
            pthread_mutex_lock(&hc->fc_mu);
            if (stream->send_aborted || stream->fc_detached) {
                pthread_mutex_unlock(&hc->fc_mu);
                rc = -1;
                break;
            }
            need_wait = (cwist_h2_priv_send_allowance_raw(hc, stream, chunk) == 0);
            pthread_mutex_unlock(&hc->fc_mu);
        } else {
            need_wait = (cwist_h2_priv_send_allowance_raw(hc, stream, chunk) == 0);
        }
        if (need_wait) {
            /* No peer credit: the handler thread must not read the socket
             * (the dispatcher owns reads), so flush whatever is batched and
             * wait for the dispatcher to apply WINDOW_UPDATE credit. */
            if (cwist_h2_priv_out_flush(hc) != 0) {
                rc = -1;
                break;
            }
            if (!hc->fc_mu_init) {
                rc = -1;
                break;
            }
            pthread_mutex_lock(&hc->fc_mu);
            int wait_rc = h2_fc_wait_credit_locked(hc, stream);
            pthread_mutex_unlock(&hc->fc_mu);
            if (wait_rc != 0) {
                rc = -1;
                break;
            }
        }
        h2_out_lock(hc);
        cwist_h2_priv_fc_lock(hc);
        if (stream->send_aborted || stream->fc_detached) {
            cwist_h2_priv_fc_unlock(hc);
            h2_out_unlock(hc);
            rc = -1;
            break;
        }
        /* Recheck under out_mu: another handler thread may have consumed the
         * credit between our wait and the lock. */
        uint32_t allowed = cwist_h2_priv_send_allowance_raw(hc, stream, chunk);
        if (allowed == 0) {
            cwist_h2_priv_fc_unlock(hc);
            h2_out_unlock(hc);
            continue;
        }
        cwist_h2_priv_commit_send_raw(hc, stream, allowed);
        cwist_h2_priv_fc_unlock(hc);
        if (h2_stream_write_frame_locked(hc, CWIST_HTTP2_FRAME_DATA, 0, stream_id,
                                         data + sent, allowed) != 0) {
            h2_out_unlock(hc);
            rc = -1;
            break;
        }
        sent += allowed;
        if (sent >= len) rc = h2_out_flush_raw(hc);
        h2_out_unlock(hc);
        if (rc != 0) break;
    }

    if (waiter_held) {
        pthread_mutex_lock(&hc->fc_mu);
        stream->fc_waiters--;
        /* Wake h2_stream_drain_waiters if it is waiting for us to leave. */
        pthread_cond_broadcast(&hc->fc_cond);
        pthread_mutex_unlock(&hc->fc_mu);
    }
    return rc;
}

int cwist_http2_stream_send_trailers(cwist_h2_stream *stream, const cwist_http2_header *trailers,
                                     size_t trailer_count) {
    if (!stream || !stream->hc) return -1;
    h2_conn *hc = stream->hc;
    uint64_t list_size = cwist_h2_priv_header_pairs_list_size(trailers, trailer_count);
    if (cwist_h2_priv_exceeds_peer_header_list_size(hc, list_size)) {
        CWIST_LOG_WARN("[HTTP/2] stream %u trailers (%llu bytes) exceed peer "
                       "SETTINGS_MAX_HEADER_LIST_SIZE",
                       stream->stream_id, (unsigned long long)list_size);
        return -1;
    }
    unsigned char stack_block[1024];
    size_t block_len =
        h2_encode_header_pairs(stack_block, sizeof(stack_block), trailers, trailer_count);
    unsigned char *block = stack_block;
    if (block_len == 0 && trailer_count > 0) {
        /* Oversized trailer set: grow on the heap. */
        size_t cap = 4096;
        block = NULL;
        while (cap <= (1u << 20)) {
            unsigned char *nb = (unsigned char *)cwist_realloc(block, cap);
            if (!nb) {
                cwist_free(block);
                return -1;
            }
            block = nb;
            block_len = h2_encode_header_pairs(block, cap, trailers, trailer_count);
            if (block_len > 0) break;
            cap *= 2;
        }
        if (block_len == 0) {
            cwist_free(block);
            return -1;
        }
    }
    h2_out_lock(hc);
    uint32_t max_frame = atomic_load_explicit(&hc->peer_max_frame_size, memory_order_acquire);
    int rc = h2_send_header_block_locked(hc, hc->conn, stream->stream_id, block, block_len,
                                         max_frame, CWIST_HTTP2_FLAG_END_STREAM);
    if (rc == 0) rc = h2_out_flush_raw(hc);
    h2_out_unlock(hc);
    if (block != stack_block) cwist_free(block);
    return rc;
}

/* Offer a newly completed request header block to the stream hooks.  On
 * takeover the hook assumes ownership of the request object. */
void cwist_h2_priv_hook_offer(h2_conn *hc, h2_stream *s) {
    if (!s || s->hook_offered || !hc->hooks || !hc->hooks->on_headers || !s->req) return;
    s->hook_offered = true;
    void *hctx = hc->hooks->on_headers(hc->hook_ctx, s->req, s);
    if (hctx) {
        s->hook_ctx = hctx;
        s->req = NULL; /* ownership moved to the hook session */
    }
}

/**
 * @brief Whether a response is a gRPC response.
 * @param res Response to inspect.
 * @retval true Its content-type starts with "application/grpc".
 * @retval false Otherwise, or when no content-type is present.
 */
static bool h2_response_is_grpc(cwist_http_response *res) {
    const char *ct = cwist_http_header_get(res->headers, "content-type");
    if (!ct) ct = cwist_http_header_get(res->headers, "Content-Type");
    return ct && strncmp(ct, "application/grpc", 16) == 0;
}

/**
 * @brief Case-insensitive lookup of a response header value.
 * @param res Response whose header list is searched.
 * @param name Header name to find.
 * @return Pointer to the header value, or NULL when absent.
 */
static const char *h2_grpc_header_value(cwist_http_response *res, const char *name) {
    for (cwist_http_header_node *h = res->headers; h; h = h->next) {
        if (h->key && h->key->data && h->value && h->value->data &&
            strcasecmp(h->key->data, name) == 0)
            return h->value->data;
    }
    return NULL;
}

/* Emit the gRPC trailer block (grpc-status/grpc-message, last write wins,
 * plus optional grpc-retry-pushback-ms) as a dedicated HEADERS frame with
 * END_STREAM. */
static int h2_send_grpc_trailers(h2_conn *hc, uint32_t stream_id, cwist_http_response *res,
                                 uint32_t max_frame) {
    const char *status = h2_grpc_header_value(res, "grpc-status");
    const char *message = h2_grpc_header_value(res, "grpc-message");
    const char *pushback = h2_grpc_header_value(res, "grpc-retry-pushback-ms");
    cwist_http2_header pairs[3];
    size_t count = 0;
    pairs[count].name = "grpc-status";
    pairs[count].value = status ? status : "0";
    count++;
    if (message) {
        pairs[count].name = "grpc-message";
        pairs[count].value = message;
        count++;
    }
    if (pushback) {
        pairs[count].name = "grpc-retry-pushback-ms";
        pairs[count].value = pushback;
        count++;
    }
    uint64_t list_size = cwist_h2_priv_header_pairs_list_size(pairs, count);
    if (cwist_h2_priv_exceeds_peer_header_list_size(hc, list_size)) {
        CWIST_LOG_WARN("[HTTP/2] stream %u gRPC trailers (%llu bytes) exceed peer "
                       "SETTINGS_MAX_HEADER_LIST_SIZE; resetting stream",
                       stream_id, (unsigned long long)list_size);
        return cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR);
    }
    unsigned char stack_block[1024];
    size_t block_len = h2_encode_header_pairs(stack_block, sizeof(stack_block), pairs, count);
    unsigned char *block = stack_block;
    if (block_len == 0) {
        size_t cap = 4096;
        block = NULL;
        while (cap <= (1u << 20)) {
            unsigned char *nb = (unsigned char *)cwist_realloc(block, cap);
            if (!nb) {
                cwist_free(block);
                return -1;
            }
            block = nb;
            block_len = h2_encode_header_pairs(block, cap, pairs, count);
            if (block_len > 0) break;
            cap *= 2;
        }
        if (block_len == 0) {
            cwist_free(block);
            return -1;
        }
    }
    int rc = h2_send_header_block(hc, hc->conn, stream_id, block, block_len, max_frame,
                                  CWIST_HTTP2_FLAG_END_STREAM);
    if (block != stack_block) cwist_free(block);
    return rc;
}

/* gRPC error responses go out Trailers-Only (PROTOCOL-HTTP2, gRFC A6): one
 * HEADERS frame carrying :status 200, content-type, grpc-accept-encoding and
 * the grpc-status/message/pushback fields with END_STREAM, no DATA.  Keeping
 * Response-Headers unsent is what lets conforming clients retry the RPC. */
static int h2_send_grpc_trailers_only(h2_conn *hc, uint32_t stream_id, cwist_http_response *res,
                                      uint32_t max_frame) {
    size_t base_len = 0;
    uint64_t base_list_size = 0;
    unsigned char *block = h2_encode_response_block(res, &base_len, &base_list_size, true, false);
    if (!block) return -1;
    const char *status = h2_grpc_header_value(res, "grpc-status");
    const char *message = h2_grpc_header_value(res, "grpc-message");
    const char *pushback = h2_grpc_header_value(res, "grpc-retry-pushback-ms");
    cwist_http2_header pairs[3];
    size_t count = 0;
    pairs[count].name = "grpc-status";
    pairs[count].value = status ? status : "13";
    count++;
    if (message) {
        pairs[count].name = "grpc-message";
        pairs[count].value = message;
        count++;
    }
    if (pushback) {
        pairs[count].name = "grpc-retry-pushback-ms";
        pairs[count].value = pushback;
        count++;
    }
    uint64_t pairs_size = cwist_h2_priv_header_pairs_list_size(pairs, count);
    uint64_t total_list_size =
        (pairs_size > UINT64_MAX - base_list_size) ? UINT64_MAX : base_list_size + pairs_size;
    if (cwist_h2_priv_exceeds_peer_header_list_size(hc, total_list_size)) {
        cwist_free(block);
        CWIST_LOG_WARN("[HTTP/2] stream %u gRPC trailers-only (%llu bytes) exceed peer "
                       "SETTINGS_MAX_HEADER_LIST_SIZE; resetting stream",
                       stream_id, (unsigned long long)total_list_size);
        return cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR);
    }
    size_t cap = 4096;
    size_t tail_len = 0;
    unsigned char *tail = NULL;
    while (cap <= (1u << 20)) {
        unsigned char *nb = (unsigned char *)cwist_realloc(tail, cap);
        if (!nb) {
            cwist_free(tail);
            cwist_free(block);
            return -1;
        }
        tail = nb;
        tail_len = h2_encode_header_pairs(tail, cap, pairs, count);
        if (tail_len > 0) break;
        cap *= 2;
    }
    if (tail_len == 0 || tail_len > SIZE_MAX - base_len) {
        cwist_free(tail);
        cwist_free(block);
        return -1;
    }
    size_t total_len = base_len + tail_len;
    unsigned char *nb = (unsigned char *)cwist_realloc(block, total_len);
    if (!nb) {
        cwist_free(tail);
        cwist_free(block);
        return -1;
    }
    block = nb;
    memcpy(block + base_len, tail, tail_len);
    cwist_free(tail);
    int rc = h2_send_header_block(hc, hc->conn, stream_id, block, total_len, max_frame,
                                  CWIST_HTTP2_FLAG_END_STREAM);
    cwist_free(block);
    return rc;
}

int cwist_h2_priv_send_response_hc(h2_conn *hc, uint32_t stream_id, cwist_http_response *res,
                               bool standard_data) {
    h2_stream *s = cwist_h2_priv_stream_find(hc, stream_id);
    if (!s) return -1;

    if (res->status_code < 200 || res->status_code > 999) {
        CWIST_LOG_WARN("[HTTP/2] invalid status %d; coercing to 500", res->status_code);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
    }

    /* gRPC responses carry grpc-status in a trailer HEADERS frame, so the
     * main header block and the DATA frames never set END_STREAM. */
    bool grpc_mode = h2_response_is_grpc(res);

    if (!grpc_mode && res->stream_mode && !cwist_h2_priv_materialize_stream_body(res)) return -1;

    size_t body_len = 0;
    const unsigned char *body_data = NULL;
    if (grpc_mode) {
        if (res->body) {
            body_len = res->body->size;
            body_data = (const unsigned char *)res->body->data;
        }
    } else if (res->use_file_stream) {
        body_len = res->file_stream_len;
    } else if (res->is_ptr_body) {
        body_len = res->ptr_body_len;
        body_data = (const unsigned char *)res->ptr_body;
    } else if (res->body) {
        body_len = res->body->size;
        body_data = (const unsigned char *)res->body->data;
    }

    bool head = s->is_head_request || (s->req && s->req->method == CWIST_HTTP_HEAD);
    bool no_content = cwist_h2_priv_status_forbids_body(res->status_code) || head;
    if (!no_content && body_len > 0) {
        if (!grpc_mode && res->use_file_stream) {
            if (res->file_stream_fd < 0) {
                CWIST_LOG_WARN("[HTTP/2] stream %u invalid file_stream_fd %d; resetting stream",
                               stream_id, res->file_stream_fd);
                return s->response_headers_sent
                           ? -1
                           : cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR);
            }
        } else if (!body_data) {
            CWIST_LOG_WARN("[HTTP/2] stream %u NULL body buffer for %zu-byte response; resetting stream",
                           stream_id, body_len);
            return s->response_headers_sent
                       ? -1
                       : cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR);
        }
    }
    uint32_t max_frame = atomic_load_explicit(&hc->peer_max_frame_size, memory_order_acquire);
    if (max_frame == 0) max_frame = CWIST_HTTP2_MAX_FRAME_SIZE;

    if (!s->response_headers_sent) {
        if (grpc_mode) {
            const char *gs = h2_grpc_header_value(res, "grpc-status");
            if (gs && strcmp(gs, "0") != 0)
                return h2_send_grpc_trailers_only(hc, stream_id, res, max_frame);
        }

        uint8_t header_flags = 0;
        if (body_len == 0 || no_content) {
            body_len = 0;
            if (!grpc_mode) header_flags |= CWIST_HTTP2_FLAG_END_STREAM;
        }
        unsigned char stack_block[4096];
        size_t block_len = 0;
        uint64_t list_size = 0;
        unsigned char *block = h2_encode_response_block_buf(
            res, stack_block, sizeof(stack_block), &block_len, &list_size, grpc_mode, head);
        if (!block) return -1;
        if (cwist_h2_priv_exceeds_peer_header_list_size(hc, list_size)) {
            if (block != stack_block) cwist_free(block);
            CWIST_LOG_WARN("[HTTP/2] stream %u response headers (%llu bytes) exceed peer "
                           "SETTINGS_MAX_HEADER_LIST_SIZE; resetting stream",
                           stream_id, (unsigned long long)list_size);
            return cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR);
        }
        int rc = h2_send_header_block(hc, hc->conn, stream_id, block, block_len, max_frame,
                                      header_flags);
        if (block != stack_block) cwist_free(block);
        if (rc != 0) return -1;
        s->response_headers_sent = true;
    }

    if (body_len == 0 || no_content) {
        if (grpc_mode) return h2_send_grpc_trailers(hc, stream_id, res, max_frame);
        return 0;
    }

    if (grpc_mode) {
        size_t sent = s->response_sent;
        const size_t turn_start = sent;
        while (sent < body_len) {
            if (sent - turn_start >= CWIST_HTTP2_SEND_QUANTUM) {
                hc->send_more = true;
                return 1;
            }
            if (h2_connection_send_window(hc) == 0 || h2_stream_send_window(hc, s) <= 0) {
                if (cwist_h2_priv_out_flush(hc) != 0) return -1;
                return 1;
            }
            size_t remaining = body_len - sent;
            uint32_t chunk = (uint32_t)(remaining > max_frame ? max_frame : remaining);
            h2_out_lock(hc);
            cwist_h2_priv_fc_lock(hc);
            uint32_t allowed = cwist_h2_priv_send_allowance_raw(hc, s, chunk);
            if (allowed == 0) {
                bool exhausted = (hc->fc.send_window == 0 || s->fc.send_window <= 0);
                cwist_h2_priv_fc_unlock(hc);
                if (h2_out_flush_raw(hc) != 0) {
                    h2_out_unlock(hc);
                    return -1;
                }
                h2_out_unlock(hc);
                if (!exhausted) hc->pacing_waiting = true;
                return 1;
            }
            s->send_xor ^= cwist_h2_priv_xor_bytes(body_data + sent, allowed);
            cwist_h2_priv_commit_send_raw(hc, s, allowed);
            cwist_h2_priv_fc_unlock(hc);
            if (h2_stream_write_frame_locked(hc, CWIST_HTTP2_FRAME_DATA, 0, stream_id,
                                             body_data + sent, allowed) != 0) {
                h2_out_unlock(hc);
                return -1;
            }
            h2_out_unlock(hc);
            sent += allowed;
            s->response_sent = sent;
            if (allowed < chunk && h2_connection_send_window(hc) > 0 &&
                h2_stream_send_window(hc, s) > 0) {
                if (cwist_h2_priv_out_flush(hc) != 0) return -1;
                hc->pacing_waiting = true;
                return 1;
            }
        }
        return h2_send_grpc_trailers(hc, stream_id, res, max_frame);
    }

    if (hc->sequenced_data && !standard_data) {
        if (res->use_file_stream) {
            if (res->file_stream_fd < 0) return -1;
            return h2_send_seq_file_body(hc, s, stream_id, res->file_stream_fd,
                                         res->file_stream_offset, body_len, max_frame);
        }
        if (!body_data) return -1;
        return h2_send_seq_memory_body(hc, s, stream_id, body_data, body_len, max_frame);
    }

    size_t sent = s->response_sent;
    const size_t turn_start = sent;
    while (sent < body_len) {
        if (sent - turn_start >= CWIST_HTTP2_SEND_QUANTUM) {
            hc->send_more = true;
            return 1;
        }
        if (h2_connection_send_window(hc) == 0 || h2_stream_send_window(hc, s) <= 0) {
            if (cwist_h2_priv_out_flush(hc) != 0) return -1;
            return 1;
        }
        size_t remaining = body_len - sent;
        uint32_t chunk = (uint32_t)(remaining > max_frame ? max_frame : remaining);
        h2_out_lock(hc);
        cwist_h2_priv_fc_lock(hc);
        uint32_t allowed = cwist_h2_priv_send_allowance_raw(hc, s, chunk);
        if (allowed == 0) {
            bool exhausted = (hc->fc.send_window == 0 || s->fc.send_window <= 0);
            cwist_h2_priv_fc_unlock(hc);
            if (h2_out_flush_raw(hc) != 0) {
                h2_out_unlock(hc);
                return -1;
            }
            h2_out_unlock(hc);
            if (!exhausted) hc->pacing_waiting = true;
            return 1;
        }

        const unsigned char *data = body_data ? body_data + sent : NULL;
        cwist_scratch_t file_buf_s CWIST_SCRATCH_DEFER = {0};
        if (res->use_file_stream) {
            if (res->file_stream_fd < 0) {
                cwist_h2_priv_fc_unlock(hc);
                h2_out_unlock(hc);
                return -1;
            }
            data = (const unsigned char *)cwist_scratch_alloc(&file_buf_s, allowed);
            if (!data) {
                cwist_h2_priv_fc_unlock(hc);
                h2_out_unlock(hc);
                return -1;
            }
            ssize_t r;
            do {
                r = pread(res->file_stream_fd, (void *)data, allowed,
                          res->file_stream_offset + (off_t)sent);
            } while (r < 0 && errno == EINTR);
            if (r <= 0) {
                cwist_h2_priv_fc_unlock(hc);
                h2_out_unlock(hc);
                return -1;
            }
            allowed = (uint32_t)r;
        } else if (!data) {
            cwist_h2_priv_fc_unlock(hc);
            h2_out_unlock(hc);
            return -1;
        }
        uint8_t flags = (sent + allowed == body_len) ? CWIST_HTTP2_FLAG_END_STREAM : 0;
        s->send_xor ^= cwist_h2_priv_xor_bytes(data, allowed);
        cwist_h2_priv_commit_send_raw(hc, s, allowed);
        cwist_h2_priv_fc_unlock(hc);
        if (h2_stream_write_frame_locked(hc, CWIST_HTTP2_FRAME_DATA, flags, stream_id, data,
                                         allowed) != 0) {
            h2_out_unlock(hc);
            return -1;
        }
        h2_out_unlock(hc);
        sent += allowed;
        s->response_sent = sent;
        if (allowed < chunk && h2_connection_send_window(hc) > 0 &&
            h2_stream_send_window(hc, s) > 0) {
            if (cwist_h2_priv_out_flush(hc) != 0) return -1;
            hc->pacing_waiting = true;
            return 1;
        }
    }
    return cwist_h2_priv_out_flush(hc);
}

static int h2_reject_expectation(h2_conn *hc, h2_stream *s) {
    cwist_http_response *res = cwist_http_response_create();
    if (!res) return -1;
    res->status_code = CWIST_HTTP_EXPECTATION_FAILED;
    cwist_http_response_set_body_ptr(res, "417 Expectation Failed",
                                     sizeof("417 Expectation Failed") - 1);
    int rc = cwist_h2_priv_send_response_hc(hc, s->stream_id, res, false);
    if (rc == 1) {
        s->response = res;
        s->rejected = true;
        s->input_deadline_ms = 0;
        if (s->req) {
            cwist_http_request_destroy(s->req);
            s->req = NULL;
        }
        return 1;
    }
    cwist_http_response_destroy(res);
    cwist_h2_priv_stream_remove(hc, s->stream_id);
    return rc < 0 ? -1 : 1;
}

/* --- CONTINUATION & Header Assembly --- */

/* Whether a new peer stream must be refused with REFUSED_STREAM (its header
 * block is still decoded for HPACK): the concurrent stream limit is reached
 * (RFC 9113 section 5.1.2), or we already sent GOAWAY announcing a lower
 * last stream id (section 6.8; the peer retries it elsewhere). */
static bool h2_refuse_new_stream(h2_conn *hc, uint32_t stream_id) {
    if (hc->goaway_sent && stream_id > hc->goaway_last_id) return true;
    if (hc->peer_goaway) return true; /* the peer said it opens no more */
    if (hc->active_client_streams >= CWIST_HTTP2_MAX_CONCURRENT_STREAMS) {
        CWIST_LOG_WARN("[h2] refusing stream %u: concurrent stream limit %u reached", stream_id,
                       (unsigned)CWIST_HTTP2_MAX_CONCURRENT_STREAMS);
        return true;
    }
    return false;
}

/* Create a stream for an incoming request header block, enforcing
 * CWIST_HTTP2_MAX_CONCURRENT_STREAMS (RFC 7540 section 5.1.2).
 * Returns the stream, or NULL with *refused set when the peer exceeded the
 * limit (RST_STREAM/REFUSED_STREAM already queued).
 * *goaway_sent is set when the outbound RST budget was exhausted and GOAWAY
 * was sent instead; the caller must close the connection. */
static h2_stream *h2_request_stream_create(h2_conn *hc, uint32_t stream_id, bool *refused,
                                           bool *goaway_sent) {
    *refused = false;
    *goaway_sent = false;
    if (h2_refuse_new_stream(hc, stream_id)) {
        int rst_rc = cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_REFUSED_STREAM);
        if (rst_rc == -2) {
            *goaway_sent = true;
            return NULL;
        }
        *refused = true;
        return NULL;
    }
    h2_stream *s = cwist_h2_priv_stream_create(hc, stream_id);
    if (!s) return NULL;
    s->req = cwist_http_request_create();
    if (!s->req) {
        cwist_h2_priv_stream_remove(hc, stream_id);
        return NULL;
    }
    cwist_sstring_assign(s->req->version, "HTTP/2");
    s->req->stream_id = stream_id;
    s->req->private_data = hc->conn;
    s->req->https_conn = hc->conn;
    s->req->client_fd = hc->conn ? hc->conn->fd : -1;
    s->req->h2_queue = hc->async_q; /* async defer completions route here */
    s->input_deadline_ms = cwist_h2_priv_now_ms() + cwist_h2_priv_stream_timeout_ms();
    hc->upload_check = true;
    return s;
}

static int h2_decode_refused_headers(h2_conn *hc, const unsigned char *block, size_t block_len);

/**
 * @brief Decode a completed header block into the stream's request,
 * translating decode failures into RST_STREAM.
 * @param hc Connection the stream belongs to.
 * @param s Stream whose request receives the decoded headers.
 * @param block HPACK header block bytes.
 * @param block_len Length of @p block.
 * @param is_request Whether this is a new request (pseudo-header validation).
 * @retval 0 Success.
 * @retval 1 Stream-level error answered with RST_STREAM (stream removed).
 * @retval -1 Connection error (outbound RST budget exhausted, GOAWAY
 *         already sent).
 * @retval -2 The block expanded past CWIST_HTTP2_MAX_DECODED_HEADER_BYTES;
 *         caller sends GOAWAY(ENHANCE_YOUR_CALM).
 * @retval H2_RC_COMPRESSION_ERROR HPACK decoding failed.
 */
static int h2_decode_stream_headers(h2_conn *hc, h2_stream *s, const unsigned char *block,
                                    size_t block_len, bool is_request) {
    /* A stream hook that took the stream also took its request, so trailers
     * (RFC 9113 section 8.1) on it are decoded into a scratch request: the
     * fields are validated and the HPACK table stays in sync, then they are
     * dropped, as the hook API has no trailer callback (#1535). The same
     * holds for a stream whose request went to its handler: the block is
     * kept only to keep the table in sync, and the caller then resets the
     * stream (h2_check_followup_headers). */
    if (!is_request && s->remote_closed) {
        /* HEADERS on a half-closed (remote) stream, such as one whose
         * handler is still running, is a STREAM_CLOSED stream error
         * whatever the block holds (RFC 9113 section 5.1): only keep the
         * HPACK table in sync, h2_check_followup_headers resets it. */
        return h2_decode_refused_headers(hc, block, block_len);
    }
    cwist_http_request *scratch = NULL;
    if (!is_request && !s->req) {
        scratch = cwist_http_request_create();
        if (!scratch) return -1;
        s->req = scratch;
    }
    int rc = cwist_h2_priv_decode_header_block(hc, s, block, block_len, is_request);
    if (scratch) {
        s->req = NULL;
        cwist_http_request_destroy(scratch);
    }
    if (rc == H2_DECODE_COMPRESSION_ERROR) return H2_RC_COMPRESSION_ERROR;
    if (rc == H2_DECODE_TOO_LARGE) {
        CWIST_LOG_WARN("[h2] header block expands past %u decoded bytes",
                       (unsigned)CWIST_HTTP2_MAX_DECODED_HEADER_BYTES);
        return -2;
    }
    if (rc == H2_DECODE_STREAM_ERROR) {
        if (s->hook_ctx && hc->hooks && hc->hooks->on_cancel)
            hc->hooks->on_cancel(hc->hook_ctx, s->hook_ctx);
        int rst_rc = cwist_h2_priv_send_rst_stream(hc, s->stream_id, H2_ERR_PROTOCOL_ERROR);
        cwist_h2_priv_stream_remove(hc, s->stream_id);
        /* rst_rc == -2: outbound budget exhausted, GOAWAY already sent. */
        return (rst_rc == -2) ? -1 : 1;
    }
    return 0;
}

bool cwist_h2_priv_content_length_matches(const h2_stream *s) {
    return !s->has_content_length || s->content_length == s->received_content;
}

int cwist_h2_priv_reject_content_length(h2_conn *hc, h2_stream *s) {
    int rc = cwist_h2_priv_send_rst_stream(hc, s->stream_id, H2_ERR_PROTOCOL_ERROR);
    if (rc == 0 && cwist_h2_priv_auto_window_update(hc, NULL) != 0) rc = -1;
    cwist_h2_priv_stream_remove(hc, s->stream_id);
    return rc == 0 ? 1 : rc;
}

/**
 * @brief Validate a header block that arrived on an already open stream.
 * Called after the block was decoded, so the HPACK state stays in sync.
 * RFC 9113 section 5.1: HEADERS on a half-closed (remote) stream is a
 * STREAM_CLOSED stream error. Section 8.1: a second header block on a request
 * is a trailer section and must carry END_STREAM.
 * @retval 0 Valid trailers.
 * @retval 1 Stream reset; framing continues.
 * @retval -2 Outbound RST budget exhausted; GOAWAY already sent.
 */
static int h2_check_followup_headers(h2_conn *hc, h2_stream *s, bool end_stream) {
    uint32_t err = 0;
    if (s->remote_closed)
        err = H2_ERR_STREAM_CLOSED;
    else if (!end_stream)
        err = H2_ERR_PROTOCOL_ERROR;
    if (!err) return 0;
    uint32_t id = s->stream_id;
    if (s->hook_ctx && hc->hooks && hc->hooks->on_cancel)
        hc->hooks->on_cancel(hc->hook_ctx, s->hook_ctx);
    int rst_rc = cwist_h2_priv_send_rst_stream(hc, id, err);
    cwist_h2_priv_stream_remove(hc, id);
    return rst_rc == -2 ? -2 : 1;
}

/* Decode the block of a refused or reset stream only to keep the HPACK table
 * in sync; its fields are not validated or kept. Returns 0, -2 when the
 * block expanded past the decode budget, or H2_RC_COMPRESSION_ERROR. */
static int h2_decode_refused_headers(h2_conn *hc, const unsigned char *block, size_t block_len) {
    if (!block || block_len == 0) return 0;
    int rc = cwist_h2_priv_decode_header_block(hc, NULL, block, block_len, true);
    if (rc == H2_DECODE_COMPRESSION_ERROR) return H2_RC_COMPRESSION_ERROR;
    if (rc == H2_DECODE_TOO_LARGE) return -2;
    return 0;
}

/* Start buffering a header block that continues in CONTINUATION frames and
 * store its first fragment.  The buffer is kept for the next block; it is
 * replaced only when it is too small. */
static int h2_cont_begin(h2_conn *hc, const unsigned char *fragment, size_t len) {
    size_t need = len < 1024 ? 1024 : len * 2;
    if (!hc->cont_buf || hc->cont_cap < need) {
        unsigned char *buf = (unsigned char *)cwist_alloc(need);
        if (!buf) return -1;
        cwist_free(hc->cont_buf);
        hc->cont_buf = buf;
        hc->cont_cap = need;
    }
    if (fragment && len > 0) memcpy(hc->cont_buf, fragment, len);
    hc->cont_len = len;
    return 0;
}

/**
 * @brief Handle a HEADERS frame opening (or continuing) a header block.
 * With END_HEADERS the block is decoded immediately; otherwise buffering for
 * CONTINUATION frames begins, subject to the max block size and concurrent
 * stream limits (refused streams still consume their CONTINUATION sequence
 * so framing stays in sync).
 * @param hc Connection receiving the frame.
 * @param stream_id Stream the header block targets.
 * @param payload Frame payload (fragment of the header block).
 * @param len Length of @p payload.
 * @param end_headers Whether this fragment completes the block.
 * @param end_stream Whether END_STREAM is set (deferred to block completion).
 * @retval 0 Block buffered or decoded successfully.
 * @retval 1 Stream refused (RST_STREAM sent) but framing continues.
 * @retval -1 Protocol/alloc error; caller must send GOAWAY.
 * @retval -2 Unrecoverable limit hit or outbound RST budget exhausted;
 *         GOAWAY already sent.
 * @retval H2_RC_COMPRESSION_ERROR HPACK decoding failed; caller sends
 *         GOAWAY(COMPRESSION_ERROR).
 */
int cwist_h2_priv_begin_headers(h2_conn *hc, uint32_t stream_id, const unsigned char *payload,
                            size_t len, bool end_headers, bool end_stream) {
    if (hc->expecting_continuation) {
        return -1; /* PROTOCOL_ERROR: HEADERS while expecting CONTINUATION */
    }

    size_t block_offset = 0;
    size_t block_len = len;

    h2_stream *existing = cwist_h2_priv_stream_find(hc, stream_id);
    bool is_new = (existing == NULL);
    if (is_new && stream_id <= hc->last_processed_stream_id) {
        if (!cwist_h2_priv_was_locally_reset(hc, stream_id)) return -1;
        if (end_headers) {
            int rc =
                h2_decode_refused_headers(hc, block_len ? payload + block_offset : NULL, block_len);
            return rc < 0 ? rc : 1;
        }
        if (block_len > CWIST_HTTP2_MAX_HEADER_BLOCK_SIZE) return -2;
        if (h2_cont_begin(hc, block_len ? payload + block_offset : NULL, block_len) != 0) return -1;
        hc->expecting_continuation = true;
        hc->cont_stream_id = stream_id;
        hc->cont_end_stream = end_stream;
        hc->cont_is_new = false;
        hc->cont_discard = true;
        hc->cont_frame_count = 0;
        return 1;
    }

    if (end_headers) {
        h2_stream *s = existing;
        if (!s) {
            bool refused = false, goaway_sent = false;
            s = h2_request_stream_create(hc, stream_id, &refused, &goaway_sent);
            if (!s) {
                if (goaway_sent) return -2;
                if (refused) {
                    int rc = h2_decode_refused_headers(
                        hc, block_len ? payload + block_offset : NULL, block_len);
                    return rc < 0 ? rc : 1;
                }
                return -1;
            }
        }
        if (payload && block_len > 0) {
            int rc = h2_decode_stream_headers(hc, s, payload + block_offset, block_len, is_new);
            if (rc != 0) return rc;
            if (is_new) {
                if (s->expectation_failed) {
                    if (end_stream) s->remote_closed = true;
                    return h2_reject_expectation(hc, s);
                }
                return 0;
            }
            return h2_check_followup_headers(hc, s, end_stream);
        }
        /* An empty request header block still owes :method and :path. */
        if (is_new) {
            int rst_rc = cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_PROTOCOL_ERROR);
            cwist_h2_priv_stream_remove(hc, stream_id);
            return (rst_rc == -2) ? -2 : 1;
        }
        return h2_check_followup_headers(hc, s, end_stream);
    }

    if (block_len > CWIST_HTTP2_MAX_HEADER_BLOCK_SIZE) {
        CWIST_LOG_WARN("[h2] HEADERS block length %zu exceeds maximum %u", block_len,
                       (unsigned)CWIST_HTTP2_MAX_HEADER_BLOCK_SIZE);
        return -2;
    }

    /* Follow-up HEADERS on a half-closed (remote) stream is always
     * STREAM_CLOSED (RFC 9113 section 5.1); reset immediately and keep
     * consuming CONTINUATION frames in discard mode for HPACK sync so the
     * closed stream can never be resurrected when CONTINUATION finishes. */
    if (!is_new && existing->remote_closed) {
        if (existing->hook_ctx && hc->hooks && hc->hooks->on_cancel)
            hc->hooks->on_cancel(hc->hook_ctx, existing->hook_ctx);
        int rst_rc = cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_STREAM_CLOSED);
        cwist_h2_priv_stream_remove(hc, stream_id);
        if (rst_rc == -2) return -2;
        if (rst_rc < 0) return -1;
        if (h2_cont_begin(hc, block_len ? payload + block_offset : NULL, block_len) != 0) return -1;
        hc->expecting_continuation = true;
        hc->cont_stream_id = stream_id;
        hc->cont_end_stream = end_stream;
        hc->cont_is_new = false;
        hc->cont_discard = true;
        hc->cont_frame_count = 0;
        return 1;
    }

    /* Refused streams must still have their CONTINUATION sequence consumed
     * and decoded so HPACK dynamic state stays in sync. */
    if (is_new && h2_refuse_new_stream(hc, stream_id)) {
        int rst_rc = cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_REFUSED_STREAM);
        if (rst_rc == -2) return -2; /* outbound budget gone, GOAWAY already sent */
        if (rst_rc < 0) return -1;
        /* The block is decoded as a whole at END_HEADERS, so this fragment
         * is kept too: its table insertions count like any other. */
        if (h2_cont_begin(hc, block_len ? payload + block_offset : NULL, block_len) != 0) return -1;
        hc->expecting_continuation = true;
        hc->cont_stream_id = stream_id;
        hc->cont_end_stream = end_stream;
        hc->cont_is_new = false;
        hc->cont_discard = true;
        hc->cont_frame_count = 0;
        return 1;
    }

    /* Need continuation */
    hc->expecting_continuation = true;
    hc->cont_stream_id = stream_id;
    hc->cont_end_stream = end_stream;
    hc->cont_is_new = is_new;
    hc->cont_discard = false;
    hc->cont_frame_count = 0;
    if (h2_cont_begin(hc, block_len ? payload + block_offset : NULL, block_len) != 0) {
        hc->expecting_continuation = false;
        hc->cont_is_new = false;
        return -1;
    }
    return 0;
}

/**
 * @brief Append one CONTINUATION fragment to the pending header block.
 * Enforces the continuation-count (CVE-2024-27983) and total block-size
 * limits; buffers grow by doubling.  Fragments of a refused stream are
 * consumed but discarded.  On END_HEADERS the completed block is decoded
 * into a request stream.
 * @param hc Connection receiving the frame.
 * @param stream_id Stream the continuation belongs to.
 * @param payload Fragment bytes.
 * @param len Length of @p payload.
 * @param end_headers Whether this fragment completes the block.
 * @retval 0 Fragment buffered (or discarded) successfully.
 * @retval 1 Stream refused; framing continues.
 * @retval -1 Protocol error or allocation failure; caller sends GOAWAY.
 * @retval -2 Continuation/block limit exceeded; caller tears down the
 *         connection.
 * @retval H2_RC_COMPRESSION_ERROR HPACK decoding failed.
 */
int cwist_h2_priv_handle_continuation(h2_conn *hc, uint32_t stream_id, const unsigned char *payload,
                                  size_t len, bool end_headers) {
    if (!hc->expecting_continuation || hc->cont_stream_id != stream_id) {
        return -1; /* PROTOCOL_ERROR */
    }

    hc->cont_frame_count++;
    if (hc->cont_frame_count > CWIST_HTTP2_MAX_CONTINUATIONS) {
        CWIST_LOG_WARN("[h2] excessive CONTINUATION frames (%u) received (CVE-2024-27983)",
                       hc->cont_frame_count);
        return -2;
    }

    if (hc->cont_len + len > CWIST_HTTP2_MAX_HEADER_BLOCK_SIZE) {
        CWIST_LOG_WARN("[h2] CONTINUATION accumulated header block size %zu exceeds maximum %u",
                       hc->cont_len + len, (unsigned)CWIST_HTTP2_MAX_HEADER_BLOCK_SIZE);
        return -2;
    }

    if (len > 0) {
        if (hc->cont_len + len > hc->cont_cap) {
            size_t new_cap = hc->cont_cap ? hc->cont_cap * 2 : 1024;
            while (new_cap < hc->cont_len + len) new_cap *= 2;
            unsigned char *tmp = (unsigned char *)cwist_realloc(hc->cont_buf, new_cap);
            if (!tmp) return -1;
            hc->cont_buf = tmp;
            hc->cont_cap = new_cap;
        }
        memcpy(hc->cont_buf + hc->cont_len, payload, len);
        hc->cont_len += len;
    }

    if (end_headers) {
        if (hc->cont_discard) {
            int rc = h2_decode_refused_headers(hc, hc->cont_buf, hc->cont_len);
            hc->expecting_continuation = false;
            hc->cont_discard = false;
            hc->cont_is_new = false;
            hc->cont_stream_id = 0;
            hc->cont_frame_count = 0;
            hc->cont_len = 0;
            return rc < 0 ? rc : 1;
        }
        h2_stream *s = cwist_h2_priv_stream_find(hc, hc->cont_stream_id);
        bool is_new = false;
        int rc = 0;
        if (!s) {
            if (!hc->cont_is_new || hc->cont_stream_id <= hc->last_processed_stream_id) {
                /* Stream existed when HEADERS started (or was already closed)
                 * and is gone before CONTINUATION finished: keep HPACK in sync
                 * and never resurrect the closed stream ID. */
                int dec_rc = h2_decode_refused_headers(hc, hc->cont_buf, hc->cont_len);
                if (dec_rc < 0) {
                    rc = dec_rc;
                } else if (!cwist_h2_priv_was_locally_reset(hc, hc->cont_stream_id)) {
                    int rst_rc = cwist_h2_priv_send_rst_stream(hc, hc->cont_stream_id, H2_ERR_STREAM_CLOSED);
                    rc = rst_rc < 0 ? rst_rc : 1;
                } else {
                    rc = 1;
                }
            } else {
                is_new = true;
                bool refused = false, goaway_sent = false;
                s = h2_request_stream_create(hc, hc->cont_stream_id, &refused, &goaway_sent);
                if (!s) {
                    if (goaway_sent) {
                        rc = -2;
                    } else if (refused) {
                        int dec_rc = h2_decode_refused_headers(hc, hc->cont_buf, hc->cont_len);
                        rc = dec_rc < 0 ? dec_rc : 1;
                    } else {
                        rc = -1;
                    }
                }
            }
        }
        if (s && hc->cont_buf && hc->cont_len > 0) {
            rc = h2_decode_stream_headers(hc, s, hc->cont_buf, hc->cont_len, is_new);
            if (rc == 0 && is_new && s->expectation_failed) {
                if (hc->cont_end_stream) s->remote_closed = true;
                rc = h2_reject_expectation(hc, s);
            } else if (rc == 0 && !is_new)
                rc = h2_check_followup_headers(hc, s, hc->cont_end_stream);
        } else if (s && !is_new) {
            rc = h2_check_followup_headers(hc, s, hc->cont_end_stream);
        } else if (s && is_new) {
            /* Empty request header block: mandatory pseudo-headers missing. */
            int rst_rc = cwist_h2_priv_send_rst_stream(hc, s->stream_id, H2_ERR_PROTOCOL_ERROR);
            cwist_h2_priv_stream_remove(hc, s->stream_id);
            rc = (rst_rc == -2) ? -2 : 1;
        }
        hc->expecting_continuation = false;
        hc->cont_is_new = false;
        hc->cont_len = 0;
        hc->cont_stream_id = 0;
        hc->cont_frame_count = 0;
        return rc;
    }
    return 0;
}

/* --- SETTINGS Parser --- */

/**
 * @brief Apply a SETTINGS frame to connection and stream state.
 * Validates the frame (6-byte entries, legal values per RFC 7540 section
 * 6.5.2); an INITIAL_WINDOW_SIZE delta is propagated to every open stream's
 * send window and parked senders are woken.
 * @param hc Connection receiving the frame.
 * @param payload Frame payload (ignored for acks).
 * @param len Length of @p payload.
 * @param ack Whether this is a SETTINGS ack; RFC 7540 section 6.5 requires an
 *            empty payload for acks.
 * @retval 0 Settings applied, or a zero-length ack accepted.
 * @retval H2_ERR_FRAME_SIZE_ERROR Payload is not a multiple of 6, or an ack
 *         carries a non-empty payload.
 * @retval H2_ERR_PROTOCOL_ERROR / H2_ERR_FLOW_CONTROL_ERROR Illegal setting value.
 */
int cwist_h2_priv_handle_settings(h2_conn *hc, const unsigned char *payload, size_t len, bool ack) {
    if (ack) {
        return len == 0 ? 0 : H2_ERR_FRAME_SIZE_ERROR;
    }

    if (len % 6 != 0) {
        return H2_ERR_FRAME_SIZE_ERROR;
    }

    for (size_t i = 0; i + 6 <= len; i += 6) {
        uint16_t id = h2_get_u16(payload + i);
        uint32_t value = h2_get_u32(payload + i + 2);
        switch (id) {
            case 0x1: /* SETTINGS_HEADER_TABLE_SIZE */
                if (value < CWIST_HTTP2_HEADER_TABLE_SIZE) {
                    h2_out_lock(hc);
                    atomic_store_explicit(&hc->hpack_size_update, true, memory_order_release);
                    h2_out_unlock(hc);
                }
                break;
            case 0x2: /* SETTINGS_ENABLE_PUSH */
                if (value > 1) return H2_ERR_PROTOCOL_ERROR;
                hc->peer_enable_push = value != 0;
                break;
            case 0x3: /* SETTINGS_MAX_CONCURRENT_STREAMS */
                hc->peer_max_concurrent_streams = value;
                hc->peer_max_concurrent_streams_set = true;
                break;
            case 0x4: /* SETTINGS_INITIAL_WINDOW_SIZE */
                if (value > 2147483647U) return H2_ERR_FLOW_CONTROL_ERROR;
                {
                    cwist_h2_priv_fc_lock(hc);
                    int32_t delta = (int32_t)value - (int32_t)hc->peer_initial_window_size;
                    /* RFC 9113 section 6.9.2: when SETTINGS_INITIAL_WINDOW_SIZE
                     * causes a stream flow-control window to exceed 2^31 - 1,
                     * treat this as FLOW_CONTROL_ERROR. */
                    h2_stream *s = hc->streams;
                    while (s) {
                        int64_t next = (int64_t)s->fc.send_window + delta;
                        if (next > (int64_t)CWIST_HTTP2_MAX_WINDOW) {
                            cwist_h2_priv_fc_unlock(hc);
                            return H2_ERR_FLOW_CONTROL_ERROR;
                        }
                        s = s->next;
                    }
                    hc->peer_initial_window_size = value;
                    s = hc->streams;
                    while (s) {
                        cwist_http2_stream_flow_control_adjust_send_window(&s->fc, delta);
                        s = s->next;
                    }
                    cwist_h2_priv_fc_unlock(hc);
                    cwist_h2_priv_fc_credit_signal(hc);
                }
                break;
            case 0x5: /* SETTINGS_MAX_FRAME_SIZE */
                if (value < 16384 || value > 16777215) return H2_ERR_PROTOCOL_ERROR;
                atomic_store_explicit(&hc->peer_max_frame_size, value, memory_order_release);
                break;
            case 0x6: /* SETTINGS_MAX_HEADER_LIST_SIZE */
                atomic_store_explicit(&hc->peer_max_header_list_size, (uint64_t)value,
                                      memory_order_release);
                break;
            case CWIST_HTTP2_SETTINGS_ENABLE_CONNECT_PROTOCOL: /* RFC 8441 Section 3 */
                if (value > 1) return H2_ERR_PROTOCOL_ERROR;
                if (hc->peer_enable_connect_protocol && value == 0) return H2_ERR_PROTOCOL_ERROR;
                hc->peer_enable_connect_protocol = (value != 0);
                break;
        }
    }
    return 0;
}

/* --- WINDOW_UPDATE Parser --- */

/**
 * @brief Apply a WINDOW_UPDATE credit increment.
 * Increments the connection (stream_id 0) or stream send window; increments
 * that would exceed CWIST_HTTP2_MAX_WINDOW are protocol errors.  Parked
 * senders are woken.  WINDOW_UPDATE for an unknown stream is ignored for
 * leniency (RFC 7540).
 * @param hc Connection receiving the frame.
 * @param stream_id Stream to credit (0 = connection-level).
 * @param payload 4-byte increment with the reserved high bit masked.
 * @param len Must be exactly 4.
 * @retval 0 Credit applied or ignored (closed stream, RFC 9113 section 6.9).
 * @retval >0 Stream error: the H2_ERR_* code to reset @p stream_id with
 *         (zero increment or stream window overflow, section 6.9.1).
 * @retval -1 Connection error PROTOCOL_ERROR (idle stream or zero
 *         connection-level increment).
 * @retval -2 Connection error FLOW_CONTROL_ERROR (connection window
 *         overflow).
 */
bool cwist_h2_priv_stream_is_idle(const h2_conn *hc, uint32_t stream_id) {
    if (stream_id & 1u) return stream_id > hc->last_processed_stream_id;
    return stream_id >= atomic_load(&hc->next_server_stream_id);
}

int cwist_h2_priv_handle_window_update(h2_conn *hc, uint32_t stream_id, const unsigned char *payload,
                                   size_t len) {
    if (len != 4) return -1;

    int32_t increment = (int32_t)h2_get_u31(payload);
    int rc = 0;
    bool credit_changed = false;
    cwist_h2_priv_fc_lock(hc);
    if (stream_id == 0) {
        if (increment <= 0) {
            rc = -1;
        } else if ((uint64_t)hc->fc.send_window + (uint32_t)increment > CWIST_HTTP2_MAX_WINDOW) {
            rc = -2;
        } else {
            hc->fc.send_window += (uint32_t)increment;
            if (hc->fc.send_window > hc->peak_send_window) {
                hc->peak_send_window = hc->fc.send_window;
                cwist_h2_priv_pacing_retune(hc);
            }
            credit_changed = true;
        }
    } else {
        h2_stream *s = cwist_h2_priv_stream_find(hc, stream_id);
        if (!s) {
            /* Idle client stream: connection error (section 5.1). A closed
             * stream may still see WINDOW_UPDATE in flight; ignore it. */
            rc = cwist_h2_priv_stream_is_idle(hc, stream_id) ? -1 : 0;
        } else if (increment <= 0) {
            rc = H2_ERR_PROTOCOL_ERROR;
        } else {
            int64_t next = (int64_t)s->fc.send_window + (uint32_t)increment;
            if (next > CWIST_HTTP2_MAX_WINDOW) {
                rc = H2_ERR_FLOW_CONTROL_ERROR;
            } else {
                s->fc.send_window = (int32_t)next;
                credit_changed = true;
            }
        }
    }
    cwist_h2_priv_fc_unlock(hc);
    if (credit_changed) cwist_h2_priv_fc_credit_signal(hc);
    return rc;
}

/* --- Preface Verification --- */

/**
 * @brief Read and validate the client connection preface.
 * It can arrive in a later TLS record than the handshake, and in pieces.
 * @param hc Connection to verify.
 * @retval 1 Preface received and matched.
 * @retval 0 More of it has to arrive.
 * @retval -1 The connection ended or the preface does not match.
 */
int cwist_h2_priv_verify_preface(h2_conn *hc) {
    int rc = cwist_h2_priv_rx_fill(hc, hc->rx_head, CWIST_HTTP2_CONNECTION_PREFACE_LEN, &hc->rx_head_len);
    if (rc <= 0) return rc;
    cwist_h2_priv_rx_done(hc);
    if (memcmp(hc->rx_head, CWIST_HTTP2_CONNECTION_PREFACE, CWIST_HTTP2_CONNECTION_PREFACE_LEN) !=
        0) {
        /* RFC 9113 section 3.4: an invalid preface is a connection error. */
        if (cwist_h2_priv_send_goaway(hc, 0, H2_ERR_PROTOCOL_ERROR) == 0) (void)cwist_h2_priv_out_flush(hc);
        return -1;
    }
    hc->preface_done = true;
    return 1;
}

/* --- Alt-Svc Injection Helper --- */

/**
 * @brief Add an Alt-Svc advertisement for HTTP/3 to a response.
 * When the connection has HTTP/3 enabled and the response has no Alt-Svc
 * header yet, adds "h3=":<port>"; ma=86400" using the socket's local port.
 * @param conn Connection serving the response.
 * @param res Response to augment.
 */
void cwist_h2_priv_inject_alt_svc(cwist_https_connection *conn, cwist_http_response *res) {
    if (conn->http3_enabled && !cwist_http_header_get(res->headers, "Alt-Svc")) {
        struct sockaddr_storage ss;
        socklen_t ss_len = sizeof(ss);
        int port = 443;
        if (getsockname(conn->fd, (struct sockaddr *)&ss, &ss_len) == 0) {
            if (ss.ss_family == AF_INET) {
                port = ntohs(((struct sockaddr_in *)&ss)->sin_port);
            } else if (ss.ss_family == AF_INET6) {
                port = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
            }
        }
        char alt_svc[64];
        snprintf(alt_svc, sizeof(alt_svc), "h3=\":%d\"; ma=86400", port);
        cwist_error_t err = cwist_http_header_add(&res->headers, "Alt-Svc", alt_svc);
        if (!cwist_error_is_ok(&err)) res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_error_dispose(&err);
    }
}

/* ------------------------------------------------------------------ */
/* HTTP/2 Server Push                                                 */
/* ------------------------------------------------------------------ */

/**
 * @brief Run a server push on the connection thread.
 * Sends a PUSH_PROMISE on stream @p parent_id for a fresh server-initiated
 * stream, then responds on that promised stream with a 200 and the body of
 * @p cmd. A body larger than the peer's window stays queued on the promised
 * stream.
 * @retval 0 Response queued/written successfully.
 * @retval -1 Push disabled or refused, parent stream gone, or send failure.
 */
int cwist_h2_priv_push_on_conn(h2_conn *hc, uint32_t parent_id, const h2_push_cmd *cmd) {
    cwist_https_connection *conn = hc->conn;
    const char *authority = cmd->authority;
    const char *path = cmd->path;
    const char *content_type = cmd->content_type;
    const unsigned char *data = cmd->data;
    size_t data_len = cmd->data_len;
    if (!hc->peer_enable_push) return -1;
    /* The PUSH_PROMISE goes on the request's stream, which must still be
     * open or half-closed (remote) (RFC 9113 section 8.4); a stream the peer
     * reset while its handler ran is gone. */
    if (!cwist_h2_priv_stream_find(hc, parent_id)) return -1;

    if (hc->peer_max_concurrent_streams_set &&
        hc->active_server_streams >= hc->peer_max_concurrent_streams)
        return -1;
    uint32_t next_id = atomic_load_explicit(&hc->next_server_stream_id, memory_order_relaxed);
    if (next_id == 0 || next_id > 0x7ffffffe) return -1;
    uint32_t promised_stream_id =
        atomic_fetch_add_explicit(&hc->next_server_stream_id, 2, memory_order_relaxed);

    unsigned char header_block[4096];
    size_t pos = 0;
    /* A PUSH_PROMISE block is a header block like HEADERS: once the peer
     * lowered SETTINGS_HEADER_TABLE_SIZE it opens with the size update too
     * (RFC 7541 section 4.2). h2_write_frame only adds it to HEADERS. */
    if (atomic_load_explicit(&hc->hpack_size_update, memory_order_acquire))
        header_block[pos++] = h2_hpack_size_update_zero;
    header_block[pos++] = 0x82;
    /* :scheme of the promised request: https over TLS, http on cleartext
     * h2c, where the server is not authoritative for https (RFC 9113
     * section 8.4, #1588). Static table index 7 is https, 6 is http. */
    header_block[pos++] = conn->ssl ? 0x87 : 0x86;

    /* Every write below is bounded: a long authority or path makes the push
     * fail instead of running past header_block. */
    header_block[pos] = 0x00;
    size_t n = h2_encode_integer(header_block + pos, sizeof(header_block) - pos, 0, 4);
    if (n == 0) return -1;
    pos += n;
    n = h2_encode_string(header_block + pos, sizeof(header_block) - pos, ":authority");
    if (n == 0) return -1;
    pos += n;
    n = h2_encode_string(header_block + pos, sizeof(header_block) - pos, authority);
    if (n == 0) return -1;
    pos += n;

    if (pos >= sizeof(header_block)) return -1;
    header_block[pos] = 0x00;
    n = h2_encode_integer(header_block + pos, sizeof(header_block) - pos, 0, 4);
    if (n == 0) return -1;
    pos += n;
    n = h2_encode_string(header_block + pos, sizeof(header_block) - pos, ":path");
    if (n == 0) return -1;
    pos += n;
    n = h2_encode_string(header_block + pos, sizeof(header_block) - pos, path);
    if (n == 0) return -1;
    pos += n;

    unsigned char pp_payload[4096 + 4];
    h2_put_u31(pp_payload, promised_stream_id);
    memcpy(pp_payload + 4, header_block, pos);
    if (cwist_h2_priv_write_frame(hc, 0x05, CWIST_HTTP2_FLAG_END_HEADERS, parent_id, pp_payload,
                       (uint32_t)(pos + 4)) != 0)
        return -1;

    /* Not in the request arena: a body larger than the peer's window stays
     * queued on the promised stream after this request is gone. */
    cwist_http_response *res = cwist_http_response_create();
    if (!res) {
        cwist_h2_priv_send_rst_stream(hc, promised_stream_id, 0x08);
        return -1;
    }
    res->status_code = CWIST_HTTP_OK;
    if (content_type) {
        cwist_error_t hdr_err = cwist_http_header_add(&res->headers, "content-type", content_type);
        if (!cwist_error_is_ok(&hdr_err)) {
            cwist_error_dispose(&hdr_err);
            cwist_http_response_destroy(res);
            cwist_h2_priv_send_rst_stream(hc, promised_stream_id, 0x08);
            return -1;
        }
        cwist_error_dispose(&hdr_err);
    }
    if (data && data_len > 0) {
        cwist_error_t body_err = cwist_sstring_assign_len(res->body, (const char *)data, data_len);
        if (!cwist_error_is_ok(&body_err)) {
            cwist_error_dispose(&body_err);
            cwist_http_response_destroy(res);
            cwist_h2_priv_send_rst_stream(hc, promised_stream_id, 0x08);
            return -1;
        }
        cwist_error_dispose(&body_err);
    }

    h2_stream *s = cwist_h2_priv_stream_create(hc, promised_stream_id);
    if (!s) {
        cwist_http_response_destroy(res);
        cwist_h2_priv_send_rst_stream(hc, promised_stream_id, 0x08);
        return -1;
    }
    s->standard_data = true;
    s->remote_closed = true; /* a promised stream is reserved (local) */
    int ret = cwist_h2_priv_send_response_hc(hc, promised_stream_id, res, true);
    if (ret == 1) {
        /* Out of flow-control credit: the rest goes out like any other
         * pending response as WINDOW_UPDATE arrives (#1534). The stream
         * owns the response from here. */
        s->response = res;
        return 0;
    }
    if (ret != 0) cwist_h2_priv_send_rst_stream(hc, promised_stream_id, 0x08);
    cwist_h2_priv_stream_remove(hc, promised_stream_id);
    cwist_http_response_destroy(res);
    return ret == 0 ? 0 : -1;
}

/**
 * @brief Push a resource to the client (HTTP/2 server push).
 * Sends a PUSH_PROMISE on the request's stream for a fresh server-initiated
 * stream, then responds on that promised stream with a 200 and the supplied
 * body.  The :authority pseudo-header is copied from the request's Host
 * header.
 * Call it from the route handler of @p req. The handler runs on a handler
 * pool thread, while only the connection thread writes frames and changes
 * the stream table (#1583): the push is queued to the connection thread and
 * this call waits for its result, so the PUSH_PROMISE leaves before the
 * handler's response. @p path, @p content_type and @p data need to stay
 * valid only until it returns.
 * @param req Request of the stream that triggered the push.
 * @param path :path for the promised request.
 * @param content_type Optional content-type header value.
 * @param data Body bytes (may be NULL when @p data_len is 0).
 * @param data_len Body length.
 * @retval 0 Response queued/written successfully.
 * @retval -1 Invalid arguments, not an HTTP/2 request, not called from its
 *         handler, missing Host header, push disabled or refused by the peer,
 *         or send failure.
 */
int cwist_http2_push_resource(cwist_http_request *req, const char *path, const char *content_type,
                              const unsigned char *data, size_t data_len) {
    if (!req || !path || (data_len > 0 && !data)) return -1;
    /* req->h2_queue is set only by the HTTP/2 layer, for the connection the
     * request arrived on. req->private_data is not a connection: the app
     * router points it at its middleware executor while a route handler
     * runs (#1528). */
    cwist_h2_async_queue *q = (cwist_h2_async_queue *)req->h2_queue;
    if (!q) return -1;

    const char *authority = NULL;
    for (cwist_http_header_node *h = req->headers; h; h = h->next) {
        if (h->key && h->key->data && strcasecmp(h->key->data, "host") == 0) {
            authority = h->value ? h->value->data : NULL;
            break;
        }
    }
    if (!authority) return -1;

    h2_push_cmd cmd = {.authority = authority,
                       .path = path,
                       .content_type = content_type,
                       .data = data,
                       .data_len = data_len,
                       .result = -1,
                       .done = false};
    /* Handler run on the connection thread itself (no handler thread). */
    if (cwist_h2_priv_t_inline_hc && cwist_h2_priv_t_inline_hc->async_q == q)
        return cwist_h2_priv_push_on_conn(cwist_h2_priv_t_inline_hc, req->stream_id, &cmd);
    /* Any other thread than a handler of this connection could outlive it. */
    if (cwist_h2_priv_t_job_q != q) return -1;

    h2_async_node node;
    memset(&node, 0, sizeof(node));
    node.stream_id = req->stream_id;
    node.push = &cmd;
    pthread_mutex_lock(&q->mu);
    if (q->closed) {
        pthread_mutex_unlock(&q->mu);
        return -1;
    }
    cwist_h2_priv_async_queue_push_locked(q, &node);
    /* The connection thread answers every push node it takes, also when it
     * closes the queue, so done is always set before node goes away. */
    while (!cmd.done) pthread_cond_wait(&q->cond, &q->mu);
    int result = cmd.result;
    pthread_mutex_unlock(&q->mu);
    return result;
}
