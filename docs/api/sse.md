# Server-Sent Events API

*Header:* `<cwist/net/http/sse.h>`

Helpers for sending `text/event-stream` data. There are two ways to use them:

* **Response mode** (`cwist_sse_response_*`): frames are appended to the
  response body of an ordinary handler. The response is sent when the handler
  returns, so this suits a fixed batch of events.
* **Stream mode** (`cwist_sse_stream_*`): the headers and each event are sent
  without waiting for the end of the response. This suits events produced over
  time.

Most functions return a `cwist_error_t`. A call that is rejected for a bad
argument (a `NULL` pointer, or `retry_ms` below `-1`) or fails to build the
frame returns `err_i16 == -1`. The tests check success with
`err.error.err_i16 == 0`.

Every event is written as lines of the form `field:value` followed by a blank
line. The fields appear in the order `id`, `event`, `retry`, `data`. A `NULL`
`event` or `id` is omitted. A `data` string that contains newlines is split
into one `data:` line per line, and a `NULL` `data` produces an empty `data:`
line. There is no space after the colon, so the event
`("update", "42", 1500, "first\nsecond")` is sent as:

```
id:42
event:update
retry:1500
data:first
data:second

```

## Types

### `cwist_sse_event_t`
```c
typedef struct cwist_sse_event {
    const char *event;
    const char *id;
    int retry_ms;
    const char *data;
} cwist_sse_event_t;
```
A structured event for `cwist_sse_response_write` and `cwist_sse_stream_write`.
`NULL` fields are omitted. `retry_ms` is sent when it is `0` or greater and
omitted when it is `-1`.

### `cwist_sse_stream_t`
An opaque handle for an open stream, created by `cwist_sse_stream_open`.

## Response mode

### `cwist_sse_response_init`
```c
cwist_error_t cwist_sse_response_init(cwist_http_response *res);
```
Adds the SSE headers to `res` and sets `res->keep_alive` to `true`. The headers
are:

| Header | Value |
|--------|-------|
| `Content-Type` | `text/event-stream; charset=utf-8` |
| `Cache-Control` | `no-cache` |
| `X-Accel-Buffering` | `no` |

Returns `err_i16 == -1` if `res` is `NULL` or a header cannot be added.

### `cwist_sse_response_event`
```c
cwist_error_t cwist_sse_response_event(cwist_http_response *res, const char *event,
                                       const char *id, int retry_ms, const char *data);
```
Appends one event to the response body. Pass `NULL` for `event` or `id`, and
`-1` for `retry_ms`, to leave that field out. A `retry_ms` below `-1` is
rejected with `err_i16 == -1`.

### `cwist_sse_response_write`
```c
cwist_error_t cwist_sse_response_write(cwist_http_response *res,
                                       const cwist_sse_event_t *event);
```
Same as `cwist_sse_response_event`, taking the fields from a
`cwist_sse_event_t`. Returns `err_i16 == -1` if `event` is `NULL`.

### `cwist_sse_response_comment`
```c
cwist_error_t cwist_sse_response_comment(cwist_http_response *res, const char *comment);
```
Appends a comment line (`:text`) followed by a blank line. Clients ignore
comments, so they are used as heartbeats to keep a connection open.

## Stream mode

### `cwist_sse_stream_open`
```c
cwist_sse_stream_t *cwist_sse_stream_open(cwist_http_request *req);
```
Opens a live stream on the transport of the request: HTTP/1.x (cleartext or
HTTPS), HTTP/2 or HTTP/3. It sends the `200 OK` status and the SSE headers and
sets `req->upgraded`, so the server writes no response of its own. The stream
can outlive the handler: keep the handle, send events from any thread, and
release it with `cwist_sse_stream_close()`. On a `HEAD` request only the headers
are sent and the returned stream is already closed. Returns `NULL` if `req` is
`NULL`, `req->upgraded` is already set, or the stream cannot be opened.

When the headers are sent depends on the transport. On HTTP/1.x they are written
before the call returns. On HTTP/2 the connection thread sends them, also while
the handler is still running. On HTTP/3 neither the headers nor the events are
sent before the handler returns, so the handler has to return and another thread
has to send the later events.

On HTTP/2 an open stream does not keep a quiet connection open. See
`cwist_sse_stream_comment` for the heartbeats that the application has to send.

### `cwist_sse_stream_send`
```c
cwist_error_t cwist_sse_stream_send(cwist_sse_stream_t *stream, const char *event,
                                    const char *id, int retry_ms, const char *data);
```
Sends one event on the stream with the same field rules as
`cwist_sse_response_event`. Writes are serialized with a mutex, so one stream
can be used from several threads. If a write fails, the stream is marked closed
and every later send on it returns `err_i16 == -1`.

### `cwist_sse_stream_write`
```c
cwist_error_t cwist_sse_stream_write(cwist_sse_stream_t *stream,
                                     const cwist_sse_event_t *event);
```
Same as `cwist_sse_stream_send`, taking the fields from a `cwist_sse_event_t`.

### `cwist_sse_stream_comment`
```c
cwist_error_t cwist_sse_stream_comment(cwist_sse_stream_t *stream, const char *comment);
```
Sends a comment line on the stream, for example as a heartbeat.

On HTTP/2 the application must send its own heartbeats when its events can be
further apart than `CWIST_HTTP2_IDLE_TIMEOUT_MS`. When a connection makes no
progress for that time, the server sends GOAWAY, also if an SSE stream is open.
With the default timeouts a stream that stays quiet is then cut after
`CWIST_HTTP2_GOAWAY_GRACE_MS`. The client gets no END_STREAM, and later sends on
the stream return `err_i16 == -1`.

An event or a comment starts the time again when the server writes it. Send one
more often than the configured timeout, with a margin. For the default of 300 s,
one comment every 240 s is an example. An application that changes the timeout
has to change its interval too.

`CWIST_HTTP2_STREAM_TIMEOUT_MS` is a different limit. It applies to a request
whose header block or body stops arriving, and heartbeats do not extend it. The
[runtime configuration](../runtime-config.md) page describes all three settings.

### `cwist_sse_stream_close`
```c
void cwist_sse_stream_close(cwist_sse_stream_t *stream);
```
Ends the stream and frees the handle. On HTTP/1.x this closes the socket or the
TLS session. On HTTP/2 and HTTP/3 it ends only the stream. Passing `NULL` is
allowed.

## Convenience macros

| Macro | Expands to |
|-------|-----------|
| `CWIST_SSE_EVENT(payload)` | a `cwist_sse_event_t` with only `data` set |
| `CWIST_SSE_NAMED(name, payload)` | a `cwist_sse_event_t` with `event` and `data` set |
| `CWIST_SSE_JSON(payload)` | `CWIST_SSE_NAMED("message", payload)` |
| `CWIST_SSE_RESPONSE_SEND(res, event)` | `cwist_sse_response_write(res, &event)` |
| `CWIST_SSE_STREAM_SEND(stream, event)` | `cwist_sse_stream_write(stream, &event)` |

The two `SEND` macros take the event as an lvalue because they take its
address.

## Example

A handler that sends a fixed batch of events (this is the pattern used by
[tutorial 08](../../tutorials/08-sse-realtime/README.md)):

```c
static void handle_events(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sse_response_init(res);
    cwist_sse_response_event(res, "message", "1", -1, "Welcome to Live SSE Stream");
    cwist_sse_response_event(res, "update", "2", -1, "Tick 1");
}
```

A handler that opens a stream and sends events itself. On HTTP/1.x and HTTP/2
the events are sent while the handler is still running, on HTTP/3 after it
returns:

```c
static void handle_stream(cwist_http_request *req, cwist_http_response *res) {
    (void)res;
    cwist_sse_stream_t *stream = cwist_sse_stream_open(req);
    if (!stream) return;

    cwist_sse_event_t ev = CWIST_SSE_NAMED("tick", "1");
    CWIST_SSE_STREAM_SEND(stream, ev);
    cwist_sse_stream_comment(stream, "heartbeat");

    cwist_sse_stream_close(stream);
}
```

See `tests/test_sse.c` for the exact output of each call.
