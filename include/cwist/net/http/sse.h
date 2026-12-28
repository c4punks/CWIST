/** @file sse.h @brief Server-Sent Events stream API. */
#ifndef CWIST_NET_HTTP_SSE_H
#define CWIST_NET_HTTP_SSE_H

#include <cwist/net/http/http.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cwist_sse_stream cwist_sse_stream_t;

/** A structured SSE event.  NULL fields are omitted; retry_ms < 0 omits retry. */
typedef struct cwist_sse_event {
    const char *event;
    const char *id;
    int retry_ms;
    const char *data;
} cwist_sse_event_t;

cwist_error_t cwist_sse_response_init(cwist_http_response *res);
cwist_error_t cwist_sse_response_event(cwist_http_response *res, const char *event, const char *id,
                                       int retry_ms, const char *data);
cwist_error_t cwist_sse_response_comment(cwist_http_response *res, const char *comment);
cwist_error_t cwist_sse_response_write(cwist_http_response *res, const cwist_sse_event_t *event);

/** Opens a live SSE stream on the request's transport (HTTP/1.x cleartext or
 *  HTTPS, HTTP/2, or HTTP/3), sends the 200 text/event-stream response headers
 *  (omitting HTTP/1.1 hop-by-hop headers on HTTP/2 and HTTP/3), and sets
 *  req->upgraded. On HTTP/1.x the headers are written before this returns, and
 *  on HTTP/2 the connection thread sends them, also while the handler runs. On
 *  HTTP/3 neither headers nor events are sent before the handler returns, so
 *  send later events from another thread. The stream owns the connection or
 *  stream lifetime and may outlive the handler; release it with
 *  cwist_sse_stream_close(), which closes the HTTP/1.x socket/TLS session or
 *  emits END_STREAM/FIN on HTTP/2 and HTTP/3. On a HEAD request only the
 *  headers are sent and the returned stream is already closed. On HTTP/2 an
 *  open stream does not keep a quiet connection open: see
 *  cwist_sse_stream_comment(). */
cwist_sse_stream_t *cwist_sse_stream_open(cwist_http_request *req);
cwist_error_t cwist_sse_stream_send(cwist_sse_stream_t *stream, const char *event, const char *id,
                                    int retry_ms, const char *data);
/** Sends a comment line, which clients ignore, for example as a heartbeat.
 *
 *  On HTTP/2 the application must send its own heartbeats when its events can
 *  be further apart than CWIST_HTTP2_IDLE_TIMEOUT_MS. When a connection makes no
 *  progress for that time, the server sends GOAWAY, also if an SSE stream is
 *  open. With the default timeouts a stream that stays quiet is then cut after
 *  CWIST_HTTP2_GOAWAY_GRACE_MS without END_STREAM, and later sends on it fail.
 *  An event or a comment starts the time again when the server writes it. Send
 *  one more often than the configured timeout, with a margin: for the default
 *  of 300 s, for example, every 240 s.
 *
 *  CWIST_HTTP2_STREAM_TIMEOUT_MS is a different limit, for a request whose
 *  header block or body stops arriving. Heartbeats do not extend it. */
cwist_error_t cwist_sse_stream_comment(cwist_sse_stream_t *stream, const char *comment);
cwist_error_t cwist_sse_stream_write(cwist_sse_stream_t *stream, const cwist_sse_event_t *event);
void cwist_sse_stream_close(cwist_sse_stream_t *stream);

/** Convenience forms for the common SSE payload styles. */
#define CWIST_SSE_EVENT(payload) \
    ((cwist_sse_event_t){.event = NULL, .id = NULL, .retry_ms = -1, .data = (payload)})
#define CWIST_SSE_NAMED(event_name, payload) \
    ((cwist_sse_event_t){.event = (event_name), .id = NULL, .retry_ms = -1, .data = (payload)})
#define CWIST_SSE_JSON(payload) CWIST_SSE_NAMED("message", (payload))
#define CWIST_SSE_RESPONSE_SEND(res, event) cwist_sse_response_write((res), &(event))
#define CWIST_SSE_STREAM_SEND(stream, event) cwist_sse_stream_write((stream), &(event))

#ifdef __cplusplus
}
#endif
#endif
