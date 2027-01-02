#define _POSIX_C_SOURCE 200809L
#include <cwist/net/http/sse.h>
#include <cwist/net/http/https.h>
#include <cwist/sys/app/app.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/sstring/sstring.h>
#include "async_internal.h"
#include "../../core/mem/gc_internal.h"
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CWIST_SSE_SEND_TIMEOUT_MS 5000

typedef enum {
    SSE_TRANSPORT_H1 = 0,
    SSE_TRANSPORT_H2 = 1,
    SSE_TRANSPORT_H3 = 2,
} sse_transport_t;

struct cwist_sse_stream {
    sse_transport_t transport;
    atomic_int fd; /* Owned by the stream (closed when refs drops to 0); -1 for HEAD / H2 / H3. */
    cwist_https_connection
        *https_conn; /* Owned TLS connection when live over HTTPS; NULL for cleartext. */
    bool owns_https_conn; /* True: close via cwist_https_close_connection(); false: detached shell.
                           */
    struct cwist_h2_sse_handle *h2_handle;
#ifdef CWIST_HTTP3
    struct cwist_h3_sse_handle *h3_handle;
#endif
    atomic_int closed;
    atomic_int closing;
    atomic_int refs;
    pthread_mutex_t mutex;
};

/** @brief Wrap a plain integer result as a cwist error value.
 * @param value 0 on success, -1 on failure.
 * @return Error value on the CWIST_ERR_INT16 channel.
 */
static cwist_error_t sse_error(int value) {
    return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = value};
}

/** @brief Check an sstring error result and dispose of it.
 *
 * sstring calls report on the INT8 channel and a failed allocation on the
 * JSON channel, so neither shows up in err_i16; check with
 * cwist_error_is_ok() and release the error payload.
 *
 * @param err Error value to check; ownership is always consumed.
 * @return true on success, false on failure.
 */
static bool sse_ok(cwist_error_t err) {
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    return ok;
}

/** @brief Append raw bytes to an sstring, translating its error result.
 * @param out Destination string.
 * @param data Bytes to append.
 * @param len Number of bytes in @p data.
 * @return true on success, false on allocation or append failure.
 */
static bool sse_append(cwist_sstring *out, const char *data, size_t len) {
    return sse_ok(cwist_sstring_append_len(out, data, len));
}

/** @brief Append one SSE field line to a frame, splitting multi-line values.
 *
 * Writes "name: value\n" for each line of @p value, treating CR, LF and CRLF
 * as line terminators. A NULL value is written as an empty field.
 *
 * @param out Destination string.
 * @param name Field name; an empty name produces a comment line (": value").
 * @param value Field value, may be NULL or contain newlines.
 * @return 0 on success, -1 if appending fails (out may be partially written).
 */
static int append_field(cwist_sstring *out, const char *name, const char *value) {
    const char *line = value ? value : "";
    do {
        size_t len = strcspn(line, "\r\n");
        if (!sse_append(out, name, strlen(name)) || !sse_append(out, ": ", 2) ||
            (len && !sse_append(out, line, len)) || !sse_append(out, "\n", 1))
            return -1;
        line += len;
        if (!*line) {
            line = NULL;
        } else {
            char terminator = *line++;
            if (terminator == '\r' && *line == '\n') line++;
        }
    } while (line);
    return 0;
}

/** @brief Build a complete SSE frame as an sstring.
 *
 * Formats either a comment line (when @p is_comment is set) or the full
 * event block with id/event/retry/data fields followed by the mandatory
 * blank line.
 *
 * @param event Event type field, optional.
 * @param id Event id field, optional.
 * @param retry_ms Reconnection delay in milliseconds, negative to omit.
 * @param data Field payload; for comments this is the comment text.
 * @param is_comment Non-zero to format a comment instead of an event.
 * @return Newly allocated frame on success, NULL on allocation or
 *         formatting failure (the frame is destroyed in that case).
 */
static bool sse_has_crlf(const char *value) {
    return value && strpbrk(value, "\r\n") != NULL;
}

static cwist_sstring *format_event(const char *event, const char *id, int retry_ms,
                                   const char *data, int is_comment) {
    if (!is_comment && (sse_has_crlf(id) || sse_has_crlf(event))) return NULL;
    cwist_sstring *frame = cwist_sstring_create();
    if (!frame) return NULL;
    int failed = is_comment ? append_field(frame, "", data) : 0;
    if (!is_comment && id) failed |= append_field(frame, "id", id);
    if (!is_comment && event) failed |= append_field(frame, "event", event);
    if (!is_comment && retry_ms >= 0) {
        char retry[32];
        snprintf(retry, sizeof(retry), "%d", retry_ms);
        failed |= append_field(frame, "retry", retry);
    }
    if (!is_comment) failed |= append_field(frame, "data", data);
    if (failed || !sse_append(frame, "\n", 1)) {
        cwist_sstring_destroy(frame);
        return NULL;
    }
    return frame;
}

/** @brief Prepare a response buffer for a Server-Sent Events reply.
 *
 * Adds the Content-Type, Cache-Control, and X-Accel-Buffering headers
 * required for SSE and enables keep-alive.
 *
 * @param res Response to initialize; must not be NULL.
 * @return 0 on success, -1 if @p res is NULL or a header could not be added.
 */
cwist_error_t cwist_sse_response_init(cwist_http_response *res) {
    if (!res ||
        !sse_ok(cwist_http_header_add(&res->headers, "Content-Type",
                                      "text/event-stream; charset=utf-8")) ||
        !sse_ok(cwist_http_header_add(&res->headers, "Cache-Control", "no-cache")) ||
        !sse_ok(cwist_http_header_add(&res->headers, "X-Accel-Buffering", "no")))
        return sse_error(-1);
    res->keep_alive = true;
    return sse_error(0);
}

/** @brief Append a formatted SSE event to a response buffer.
 *
 * @param res Response whose body receives the frame; must not be NULL.
 * @param event Event type field, optional.
 * @param id Event id field, optional.
 * @param retry_ms Reconnection delay in milliseconds; -1 to omit.
 * @param data Event payload data.
 * @return 0 on success, -1 if @p res is NULL, @p retry_ms is less than -1,
 *         or the frame could not be built or appended.
 */
cwist_error_t cwist_sse_response_event(cwist_http_response *res, const char *event, const char *id,
                                       int retry_ms, const char *data) {
    if (!res || retry_ms < -1) return sse_error(-1);
    cwist_sstring *frame = format_event(event, id, retry_ms, data, 0);
    if (!frame) return sse_error(-1);
    cwist_error_t result = cwist_sstring_append_len(res->body, frame->data, frame->size);
    cwist_sstring_destroy(frame);
    return result;
}

/** @brief Append an SSE comment line to a response buffer.
 * @param res Response whose body receives the comment; must not be NULL.
 * @param comment Comment text.
 * @return 0 on success, -1 if @p res is NULL or the comment frame could not
 *         be built or appended.
 */
cwist_error_t cwist_sse_response_comment(cwist_http_response *res, const char *comment) {
    if (!res) return sse_error(-1);
    cwist_sstring *frame = format_event(NULL, NULL, -1, comment, 1);
    if (!frame) return sse_error(-1);
    cwist_error_t result = cwist_sstring_append_len(res->body, frame->data, frame->size);
    cwist_sstring_destroy(frame);
    return result;
}

/** @brief Append an SSE event described by a cwist_sse_event_t to a response.
 * @param res Response whose body receives the frame.
 * @param event Event descriptor; must not be NULL.
 * @return 0 on success, -1 on failure (see cwist_sse_response_event()).
 */
cwist_error_t cwist_sse_response_write(cwist_http_response *res, const cwist_sse_event_t *event) {
    if (!event) return sse_error(-1);
    return cwist_sse_response_event(res, event->event, event->id, event->retry_ms, event->data);
}

/** @brief Send all bytes on a socket, retrying on EINTR.
 *
 * Suppresses SIGPIPE via MSG_NOSIGNAL. The C1M server hands over its
 * sockets non-blocking, so EAGAIN waits for POLLOUT instead of failing the
 * stream (#1574); cwist_sse_stream_close() shuts the socket down, which
 * ends that wait. Not thread-safe by itself; callers must serialize access
 * to @p fd.
 *
 * @param fd Socket file descriptor.
 * @param data Bytes to send.
 * @param len Number of bytes in @p data.
 * @return 0 when all bytes were sent, -1 on send error or closed socket.
 */
static int sse_send_all(int fd, const char *data, size_t len, size_t *out_sent) {
    if (out_sent) *out_sent = 0;
    if (fd < 0) return -1;
    if (len == 0) return 0;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (len) {
        ssize_t n = send(fd, data, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long elapsed_ms = (now.tv_sec - start.tv_sec) * 1000L +
                              (now.tv_nsec - start.tv_nsec) / 1000000L;
            long remaining_ms = (long)CWIST_SSE_SEND_TIMEOUT_MS - elapsed_ms;
            if (remaining_ms <= 0) return -1;
            struct pollfd pfd = {.fd = fd, .events = POLLOUT};
            int pr = poll(&pfd, 1, (int)remaining_ms);
            if (pr < 0 && errno == EINTR) continue;
            if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
            continue;
        }
        if (n <= 0) return -1;
        data += n;
        len -= (size_t)n;
        if (out_sent) *out_sent += (size_t)n;
    }
    return 0;
}

static bool sse_stream_acquire(cwist_sse_stream_t *stream) {
    int refs = atomic_load_explicit(&stream->refs, memory_order_acquire);
    while (refs > 0) {
        if (atomic_compare_exchange_weak_explicit(&stream->refs, &refs, refs + 1,
                                                  memory_order_acq_rel, memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

static void sse_stream_release(cwist_sse_stream_t *stream) {
    if (atomic_fetch_sub_explicit(&stream->refs, 1, memory_order_acq_rel) == 1) {
        pthread_mutex_destroy(&stream->mutex);
        if (stream->https_conn) {
            atomic_store_explicit(&stream->fd, -1, memory_order_relaxed);
            if (stream->owns_https_conn) {
                cwist_https_close_connection(stream->https_conn);
            } else {
                if (stream->https_conn->ssl) {
                    SSL_shutdown(stream->https_conn->ssl);
                    SSL_free(stream->https_conn->ssl);
                }
                if (stream->https_conn->fd >= 0) close(stream->https_conn->fd);
                cwist_free(stream->https_conn);
            }
        } else {
            int fd = atomic_exchange_explicit(&stream->fd, -1, memory_order_acq_rel);
            if (fd >= 0) close(fd);
        }
        cwist_free(stream);
    }
}

/* True when @p req arrived on an HTTP/1.x byte stream (cleartext or TLS).
 * On HTTP/2 or HTTP/3 the socket carries framed streams, so raw writes would
 * corrupt the connection (#956). On HTTPS we require a live cwist_https_connection
 * with an established HTTP/1.x SSL handle. */
static bool sse_req_is_h1(const cwist_http_request *req) {
    if (req->h2_queue || req->stream_id != 0) return false;
    if (req->version && req->version->data &&
        (strncmp(req->version->data, "HTTP/2", 6) == 0 ||
         strncmp(req->version->data, "HTTP/3", 6) == 0))
        return false;
    if (req->https_conn) {
        const cwist_https_connection *https = (const cwist_https_connection *)req->https_conn;
        if (!https->ssl || https->fd < 0 || cwist_https_connection_uses_http2(https)) return false;
        return true;
    }
    if (req->app && req->app->use_ssl) return false;
    return req->client_fd >= 0;
}

/* Caller holds stream->mutex. */
static int sse_stream_write_locked(cwist_sse_stream_t *stream, const char *data, size_t len) {
    if (atomic_load_explicit(&stream->closed, memory_order_acquire)) return -1;
    if (stream->transport == SSE_TRANSPORT_H2) {
        return cwist_h2_sse_send(stream->h2_handle, data, len);
    }
#ifdef CWIST_HTTP3
    if (stream->transport == SSE_TRANSPORT_H3) {
        return cwist_h3_sse_send(stream->h3_handle, data, len);
    }
#endif
    if (stream->https_conn) {
        return cwist_https_write_raw(stream->https_conn, data, len) == 0 ? 0 : -1;
    }
    int fd = atomic_load_explicit(&stream->fd, memory_order_acquire);
    return fd < 0 ? -1 : sse_send_all(fd, data, len, NULL);
}

/** @brief Upgrade a request connection to a live SSE stream.
 *
 * Sends the SSE HTTP response headers and marks the request as upgraded.
 * The stream takes ownership of the connection (#1574): the server neither
 * closes nor reuses the socket (or TLS session) when the handler returns, so
 * the stream can be kept and written from another thread. Release it with
 * cwist_sse_stream_close(), which closes the transport.
 *
 * Responses the server buffered for earlier pipelined requests on the same
 * connection are written out before the SSE head.
 *
 * A HEAD request gets the same head with Connection: close and no body
 * (RFC 9110 section 9.3.2, RFC 9112 section 6.3): the returned stream is
 * already closed, so every send on it fails, and the connection closes.
 *
 * Live streams are available on HTTP/1.x connections (cleartext and HTTPS).
 * On HTTP/2 and HTTP/3 requests this returns NULL without writing anything,
 * and the handler can answer with a buffered response instead
 * (cwist_sse_response_init() and cwist_sse_response_event()).
 *
 * @param req Request to upgrade; must not be NULL and must not already be
 *            upgraded.
 * @return New stream on success, NULL if the request is invalid, arrived over
 *         HTTP/2 or HTTP/3, the headers could not be sent, or the stream
 *         could not be allocated.
 */
cwist_sse_stream_t *cwist_sse_stream_open(cwist_http_request *req) {
    /* RFC 9112 section 6.3: an HTTP/1.1 response without Content-Length or
     * Transfer-Encoding is close-delimited; the stream owns and closes the
     * socket on cwist_sse_stream_close(), so Connection: close matches the
     * actual connection lifetime (#1867). */
    static const char headers[] =
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; charset=utf-8\r\nCache-Control: no-cache\r\nX-Accel-Buffering: no\r\nConnection: close\r\n\r\n";
    if (!req || req->upgraded) return NULL;
    const bool head_only = req->method == CWIST_HTTP_HEAD;

    /* Live SSE over HTTP/2: queue response HEADERS (END_STREAM = head_only)
     * and stream DATA frames on the HTTP/2 connection thread without HTTP/1.1
     * hop-by-hop headers. */
    if (req->h2_queue && req->stream_id != 0) {
        cwist_sse_stream_t *stream = cwist_alloc(sizeof(*stream));
        if (!stream) return NULL;
        memset(stream, 0, sizeof(*stream));
        struct cwist_h2_sse_handle *h2h = cwist_h2_sse_open(req, head_only);
        if (!h2h) {
            cwist_free(stream);
            return NULL;
        }
        stream->transport = SSE_TRANSPORT_H2;
        stream->h2_handle = h2h;
        atomic_init(&stream->fd, -1);
        atomic_init(&stream->closed, head_only ? 1 : 0);
        atomic_init(&stream->closing, 0);
        atomic_init(&stream->refs, 1);
        pthread_mutex_init(&stream->mutex, NULL);
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(stream);
        req->upgraded = true;
        return stream;
    }

#ifdef CWIST_HTTP3
    /* Live SSE over HTTP/3: bind a stream-backed chunk pusher to the active
     * HTTP/3 stream and emit response headers without hop-by-hop fields. */
    if (cwist_h3_sse_is_active_req(req)) {
        cwist_sse_stream_t *stream = cwist_alloc(sizeof(*stream));
        if (!stream) return NULL;
        memset(stream, 0, sizeof(*stream));
        struct cwist_h3_sse_handle *h3h = cwist_h3_sse_open(req, head_only);
        if (!h3h) {
            cwist_free(stream);
            return NULL;
        }
        stream->transport = SSE_TRANSPORT_H3;
        stream->h3_handle = h3h;
        atomic_init(&stream->fd, -1);
        atomic_init(&stream->closed, head_only ? 1 : 0);
        atomic_init(&stream->closing, 0);
        atomic_init(&stream->refs, 1);
        pthread_mutex_init(&stream->mutex, NULL);
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(stream);
        req->upgraded = true;
        return stream;
    }
#endif

    if (!sse_req_is_h1(req)) return NULL;
    cwist_https_connection *https = (cwist_https_connection *)req->https_conn;
    cwist_http_async_conn_t *aconn = (cwist_http_async_conn_t *)req->async_conn;
    /* Allocate first: once the head is on the wire the request must be
     * marked upgraded, or the app would write a second response after it. */
    cwist_sse_stream_t *stream = cwist_alloc(sizeof(*stream));
    if (!stream) return NULL;
    memset(stream, 0, sizeof(*stream));

    /* Classic HTTPS thread-pool connections are freed by https_thread_handler()
     * once the handler returns, so detach ssl/fd into a stream-owned shell. */
    cwist_https_connection *detached_https = NULL;
    if (https && !aconn && https->pool_handler && !head_only) {
        detached_https = cwist_alloc(sizeof(*detached_https));
        if (!detached_https) {
            cwist_free(stream);
            return NULL;
        }
        memset(detached_https, 0, sizeof(*detached_https));
    }

    /* The C1M server coalesces responses: earlier pipelined ones may still
     * sit in the connection buffer and must reach the wire first. */
    if (aconn && aconn->olen > 0 &&
        cwist_http_coalesce_flush_blocking(https ? https->fd : req->client_fd, aconn) != 0) {
        req->keep_alive = false;
        req->upgraded = true;
        if (https) req->https_conn = NULL;
        cwist_free(detached_https);
        cwist_free(stream);
        return NULL;
    }

    if (https) {
        if (cwist_https_write_raw(https, headers, sizeof(headers) - 1) != 0) {
            req->keep_alive = false;
            req->upgraded = true;
            if (aconn) {
                req->https_conn = NULL;
            } else {
                req->ws_async_handoff = true;
            }
            cwist_free(detached_https);
            cwist_free(stream);
            return NULL;
        }
    } else {
        size_t sent = 0;
        if (sse_send_all(req->client_fd, headers, sizeof(headers) - 1, &sent) != 0) {
            req->keep_alive = false;
            if (sent > 0) {
                /* Partial SSE headers already reached the wire: prevent the
                 * server loop from serializing a second HTTP response on top. */
                req->upgraded = true;
            }
            cwist_free(stream);
            return NULL;
        }
    }

    atomic_init(&stream->closed, head_only ? 1 : 0);
    atomic_init(&stream->closing, 0);
    atomic_init(&stream->refs, 1);
    pthread_mutex_init(&stream->mutex, NULL);
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(stream);
    req->upgraded = true;

    if (head_only) {
        if (https && aconn) {
            /* C1M HTTPS: detach so app_serve_parsed_request does not write a
             * second response head; cwist_sse_stream_close() tears down TLS. */
            aconn->https_conn = NULL;
            req->https_conn = NULL;
            req->ws_async_handoff = true;
            if (cwist_full_gc_enabled()) cwist_conn_registry_disown(https);
            stream->https_conn = https;
            stream->owns_https_conn = true;
            atomic_init(&stream->fd, https->fd);
            return stream;
        }
        if (https) req->ws_async_handoff = true;
        /* The server still owns the transport and closes it after the handler. */
        atomic_init(&stream->fd, -1);
        req->keep_alive = false;
        return stream;
    }

    /* Ownership moves to the stream: the serve loops treat this like the
     * WebSocket and proxy-tunnel handoffs and release the connection without
     * closing the fd/TLS session. */
    if (https) {
        if (detached_https) {
            detached_https->fd = https->fd;
            detached_https->ssl = https->ssl;
            https->fd = -1;
            https->ssl = NULL;
            if (cwist_full_gc_enabled()) cwist_gc_scope_disown(detached_https);
            stream->https_conn = detached_https;
            stream->owns_https_conn = false;
            atomic_init(&stream->fd, detached_https->fd);
        } else {
            if (aconn) aconn->https_conn = NULL;
            req->https_conn = NULL;
            if (cwist_full_gc_enabled()) cwist_conn_registry_disown(https);
            stream->https_conn = https;
            stream->owns_https_conn = true;
            atomic_init(&stream->fd, https->fd);
        }
        req->ws_async_handoff = true;
        return stream;
    }

    atomic_init(&stream->fd, req->client_fd);
    req->ws_async_handoff = true;
    return stream;
}

/** @brief Send a formatted SSE event on a live stream.
 *
 * Serializes access to the stream with its mutex; a failed send marks the
 * stream as closed.
 *
 * @param stream Stream to write to; must not be NULL.
 * @param event Event type field, optional.
 * @param id Event id field, optional.
 * @param retry_ms Reconnection delay in milliseconds; -1 to omit.
 * @param data Event payload data.
 * @return 0 on success, -1 if the stream or frame is invalid, the stream is
 *         closed, or the send fails.
 */
cwist_error_t cwist_sse_stream_send(cwist_sse_stream_t *stream, const char *event, const char *id,
                                    int retry_ms, const char *data) {
    if (!stream || retry_ms < -1) return sse_error(-1);
    if (!sse_stream_acquire(stream)) return sse_error(-1);
    if (atomic_load_explicit(&stream->closed, memory_order_acquire)) {
        sse_stream_release(stream);
        return sse_error(-1);
    }
    cwist_sstring *frame = format_event(event, id, retry_ms, data, 0);
    if (!frame) {
        sse_stream_release(stream);
        return sse_error(-1);
    }
    pthread_mutex_lock(&stream->mutex);
    int rc = sse_stream_write_locked(stream, frame->data, frame->size);
    if (rc) atomic_store_explicit(&stream->closed, 1, memory_order_release);
    pthread_mutex_unlock(&stream->mutex);
    cwist_sstring_destroy(frame);
    sse_stream_release(stream);
    return sse_error(rc);
}

/** @brief Send an SSE comment line on a live stream.
 *
 * Serializes access to the stream with its mutex; a failed send marks the
 * stream as closed.
 *
 * @param stream Stream to write to; must not be NULL.
 * @param comment Comment text.
 * @return 0 on success, -1 if the stream or frame is invalid, the stream is
 *         closed, or the send fails.
 */
cwist_error_t cwist_sse_stream_comment(cwist_sse_stream_t *stream, const char *comment) {
    if (!stream) return sse_error(-1);
    if (!sse_stream_acquire(stream)) return sse_error(-1);
    if (atomic_load_explicit(&stream->closed, memory_order_acquire)) {
        sse_stream_release(stream);
        return sse_error(-1);
    }
    cwist_sstring *frame = format_event(NULL, NULL, -1, comment, 1);
    if (!frame) {
        sse_stream_release(stream);
        return sse_error(-1);
    }
    pthread_mutex_lock(&stream->mutex);
    int rc = sse_stream_write_locked(stream, frame->data, frame->size);
    if (rc) atomic_store_explicit(&stream->closed, 1, memory_order_release);
    pthread_mutex_unlock(&stream->mutex);
    cwist_sstring_destroy(frame);
    sse_stream_release(stream);
    return sse_error(rc);
}

/** @brief Send an SSE event described by a cwist_sse_event_t on a stream.
 * @param stream Stream to write to.
 * @param event Event descriptor; must not be NULL.
 * @return 0 on success, -1 on failure (see cwist_sse_stream_send()).
 */
cwist_error_t cwist_sse_stream_write(cwist_sse_stream_t *stream, const cwist_sse_event_t *event) {
    if (!event) return sse_error(-1);
    return cwist_sse_stream_send(stream, event->event, event->id, event->retry_ms, event->data);
}

/** @brief Close a live SSE stream and release its resources.
 *
 * Shuts the socket down if a concurrent send is blocked (ending a send waiting
 * on a slow client in another thread), waits for any active send to leave the
 * mutex, and drops the owner reference so the socket (or TLS session) and
 * mutex are destroyed once all started calls finish. Must be called once;
 * concurrent calls started before the stream is freed are ignored.
 *
 * @param stream Stream to close; NULL is silently ignored.
 */
void cwist_sse_stream_close(cwist_sse_stream_t *stream) {
    if (!stream) return;
    if (atomic_exchange_explicit(&stream->closing, 1, memory_order_acq_rel)) return;
    atomic_store_explicit(&stream->closed, 1, memory_order_release);
    if (stream->transport == SSE_TRANSPORT_H2) {
        pthread_mutex_lock(&stream->mutex);
        struct cwist_h2_sse_handle *h2h = stream->h2_handle;
        stream->h2_handle = NULL;
        pthread_mutex_unlock(&stream->mutex);
        cwist_h2_sse_close(h2h);
        sse_stream_release(stream);
        return;
    }
#ifdef CWIST_HTTP3
    if (stream->transport == SSE_TRANSPORT_H3) {
        pthread_mutex_lock(&stream->mutex);
        struct cwist_h3_sse_handle *h3h = stream->h3_handle;
        stream->h3_handle = NULL;
        pthread_mutex_unlock(&stream->mutex);
        cwist_h3_sse_close(h3h);
        sse_stream_release(stream);
        return;
    }
#endif
    int fd = atomic_load_explicit(&stream->fd, memory_order_acquire);
    if (stream->https_conn) {
        /* When no sender holds the mutex, let SSL_shutdown() emit close_notify
         * cleanly; if a sender is blocked in TLS write, shut the socket down
         * first so it unwinds promptly. */
        if (pthread_mutex_trylock(&stream->mutex) != 0) {
            if (fd >= 0) (void)shutdown(fd, SHUT_RDWR);
            pthread_mutex_lock(&stream->mutex);
        }
        pthread_mutex_unlock(&stream->mutex);
    } else {
        if (fd >= 0) (void)shutdown(fd, SHUT_RDWR);
        pthread_mutex_lock(&stream->mutex);
        pthread_mutex_unlock(&stream->mutex);
    }
    sse_stream_release(stream);
}
