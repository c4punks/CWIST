/**
 * @file async_internal.h
 * @brief Private wiring between the deferred-response path (async.c) and the
 *        C1M connection engine (http.c).
 */

#ifndef CWIST_NET_HTTP_ASYNC_INTERNAL_H
#define CWIST_NET_HTTP_ASYNC_INTERNAL_H

#include <cwist/net/http/http.h>
#include <cwist/sys/io/reactor.h>
#include <stdbool.h>
#include <stdint.h>

struct cwist_async;

bool cwist_get_cached_date_header(char out_buf[36]);

/** Current generation of the C1M worker reactors; changes when the pool is destroyed. */
uint64_t cwist_http_reactor_generation(void);

/**
 * Post @p node to @p reactor only while the reactor still belongs to
 * generation @p gen. Returns false, without posting, once the pool that owned
 * it has been destroyed.
 */
bool cwist_http_reactor_post_live(cwist_reactor_t *reactor, uint64_t gen,
                                  cwist_reactor_post_t *node);

/**
 * Close a deferred connection whose worker reactor is gone: close @p client_fd
 * and release @p conn without touching the worker load counters.
 */
void cwist_http_async_close_orphan(int client_fd, cwist_http_async_conn_t *conn);

/**
 * Return whether cwist_async_defer() handed an HTTP/1.1 HTTPS connection to
 * its completion on this thread since the last call, and clear the flag
 * (deferring an h2 stream leaves the conn with the h2 loop). The HTTPS pool worker checks this
 * instead of conn->deferred: once the dispatch ack is published the
 * completion owns the conn and may already have closed or resubmitted it.
 */
bool cwist_async_https_take_deferred(void);

/* Dispatch-thread handoff record (async_tls.c). It has no other dependency,
 * so http.c and the middleware link it on every target, WASM included. */

/** Record that @p a now owns @p res; called by cwist_async_defer(). */
void cwist_async_record_pending(struct cwist_async *a, const cwist_http_response *res);

/** Drop this thread's record if it names @p a (ack, final release). */
void cwist_async_forget_handle(const struct cwist_async *a);

/**
 * Dispatch side of the handoff: return the handle cwist_async_defer() created
 * for @p res on this thread, or NULL if the handler did not defer it, and
 * forget it. Dispatch calls this right after the handler returns and uses the
 * result instead of res->deferred/res->async, which a producer can reach and
 * overwrite before the ack. A mismatch between the two is reported (and
 * aborts under CWIST_ASYNC_STRICT=1).
 */
struct cwist_async *cwist_async_dispatch_take(cwist_http_response *res);

/**
 * Return whether @p res is deferred as seen from this thread: either
 * cwist_async_defer() deferred it here and dispatch has not taken it yet, or
 * res->deferred is set. Middleware uses this so a producer that clears
 * res->deferred early cannot make the dispatch thread touch the response.
 */
bool cwist_async_res_deferred(const cwist_http_response *res);

/**
 * Drop this thread's pending handoff if it names @p res, so a response later
 * allocated at the same address is not mistaken for it. Called when a
 * response is destroyed without dispatch having taken it (a defer outside
 * dispatch, or a path such as HTTP/3 that does not hand off).
 */
void cwist_async_forget_response(const cwist_http_response *res);

/**
 * Classic-pool pipelining carry: bytes a plain HTTP/1.1 connection had
 * already read past a deferred request. The classic handler's read buffer
 * lives on its stack and is gone once the handler returns, so dispatch
 * copies the surplus onto the handle before the ack and the completion
 * resubmits the connection with it (cwist_app_http_handler_resume).
 */
typedef struct cwist_http_carry {
    struct cwist_app *app;
    size_t len;
    char bytes[];
} cwist_http_carry;

/**
 * Copy @p len pipelined bytes onto @p a for the classic re-arm. Call on the
 * dispatch thread before cwist_async_dispatch_ack(). On allocation failure the
 * exchange is downgraded to Connection: close, so the client sees the close
 * and retries instead of waiting on requests that were dropped.
 */
void cwist_async_set_carry(struct cwist_async *a, const char *bytes, size_t len);
cwist_http_request *cwist_async_request(struct cwist_async *a);
cwist_http_response *cwist_async_final_response(struct cwist_async *a);
bool cwist_async_add_completion_hook(struct cwist_async *a,
                                     void (*fn)(struct cwist_async *, void *), void *ctx);

/** Classic pool handler that first serves a cwist_http_carry (app.c); takes ownership of @p ctx. */
void cwist_app_http_handler_resume(int client_fd, void *ctx);

/* --- Streaming deferred responses (HTTP/1.1 cleartext and TLS) ------------ */

struct cwist_https_connection;

int cwist_http_write_raw(int client_fd, const void *buf, size_t len);
int cwist_http_write_chunk(int client_fd, const void *buf, size_t len);
void cwist_http_async_finish_stream(int client_fd, cwist_reactor_t *reactor,
                                    cwist_http_async_conn_t *conn, bool keep_alive);
int cwist_https_write_raw(struct cwist_https_connection *conn, const void *buf, size_t len);

/** True when @p a is an HTTP/1.1 exchange whose body can be streamed incrementally. */
bool cwist_async_can_stream(const struct cwist_async *a);
/** True once cwist_async_stream_start() has claimed @p a for streaming. */
bool cwist_async_is_streamed(const struct cwist_async *a);
/** Claim @p a and send the status line and headers of @p res immediately. */
bool cwist_async_stream_start(struct cwist_async *a, cwist_http_response *res, bool chunked);
/** Write one body chunk (chunk-framed when @p chunked is true, raw otherwise). */
bool cwist_async_stream_write(struct cwist_async *a, const void *data, size_t len, bool chunked);
/** Emit the terminating chunk (when @p ok && @p chunked) and finish/release @p a. */
void cwist_async_stream_finish(struct cwist_async *a, bool ok, bool chunked);

/* --- HTTP/3 deferred responses ------------------------------------------
 *
 * lsquic runs every HTTP/3 connection of a server loop on one engine thread
 * and is not thread-safe, so a completing producer never touches the stream.
 * It enqueues the finished exchange on the loop's queue and pokes its wake
 * fd; the engine thread drains the queue and resumes the stream. The stream
 * is named by a refcounted token the engine thread detaches when the stream
 * closes first, so a late completion is discarded instead of reaching freed
 * stream state. Implemented in http3.c. */
struct cwist_h3_async_queue;
struct cwist_h3_pending;

struct cwist_h3_async_queue *cwist_h3_async_queue_acquire(struct cwist_h3_async_queue *q);
void cwist_h3_async_queue_release(struct cwist_h3_async_queue *q);
struct cwist_h3_pending *cwist_h3_pending_acquire(struct cwist_h3_pending *p);
void cwist_h3_pending_release(struct cwist_h3_pending *p);
/** Consumes req/send/res and one reference on @p p, whatever it returns. */
int cwist_h3_async_queue_enqueue(struct cwist_h3_async_queue *q, struct cwist_h3_pending *p,
                                 cwist_http_request *req, cwist_http_response *send,
                                 cwist_http_response *res, bool send_owned);

/**
 * Engine-thread bracket around one HTTP/3 handler call: a cwist_async_defer()
 * of @p req on this thread routes its completion through @p q / @p p.
 * cwist_async_h3_end() clears the target and reports whether it deferred.
 */
void cwist_async_h3_begin(cwist_http_request *req, struct cwist_h3_async_queue *q,
                          struct cwist_h3_pending *p);
bool cwist_async_h3_end(void);

/**
 * @brief Give the HTTPS pool thread serving @p conn to a waiting task.
 *
 * Re-queues the connection at the tail of the pool's task queue when other
 * tasks are waiting, so one busy connection cannot hold a pool thread while
 * other connections queue behind it. The caller must have no in-flight
 * work on the connection and, on true, must return without touching
 * @p conn (another pool thread may already be serving it).
 * @return true when the connection was re-queued; false when nothing is
 *         waiting or @p conn is not a pool-served connection.
 */
struct cwist_https_connection;
bool cwist_https_yield(struct cwist_https_connection *conn);

/* The park set keeps its entries in FIFO lists by the length of their wait and
 * looks only at the head of each list. The waits of one list differ by less
 * than 1/16, so an entry is found at most 1/16 of its wait after its deadline
 * (plus the 200 ms between two looks). */
#define CWIST_HTTPS_PARK_STEP_BITS 4
#define CWIST_HTTPS_PARK_LISTS 512

/** @brief Index of the park list for a wait of @p wait_ms. */
static inline int cwist_https_park_list(uint64_t wait_ms) {
    int shift = 0;
    while ((wait_ms >> shift) >> (CWIST_HTTPS_PARK_STEP_BITS + 1)) shift++;
    uint64_t list = ((uint64_t)shift << CWIST_HTTPS_PARK_STEP_BITS) + (wait_ms >> shift);
    return list < CWIST_HTTPS_PARK_LISTS ? (int)list : CWIST_HTTPS_PARK_LISTS - 1;
}

/**
 * @brief Park the HTTP/2 session of @p conn: cwist_https_park() with a second
 *        descriptor that resumes it.
 *
 * A session with an open stream or with unfinished input passes the wake
 * descriptor of its async queue, so an event of the app resumes it like client
 * bytes do. The session must keep the descriptor open while it is parked. When
 * a graceful shutdown stops the pool, a session with a wake descriptor goes
 * back to a pool thread instead of being closed at once.
 * @param wait_ms Time until the session resumes with park_expired set, late by
 *        what cwist_https_park_list() allows.
 * @param wake_fd Second descriptor to watch, or -1.
 */
bool cwist_https_park_session(struct cwist_https_connection *conn, uint64_t wait_ms, int wake_fd);

/**
 * @brief Tell an HTTP/2 session that no thread serves that its connection will
 *        be closed: send GOAWAY on a graceful shutdown and end its SSE streams
 *        for the app. The caller still has to close the connection.
 *
 * It does not wait, but the close waits for the route handlers of the session.
 * So a caller that closes several connections calls this for each one first,
 * and their handlers end at the same time.
 * @param proto_state conn->proto_state of the connection.
 */
void cwist_http2_session_stop(void *proto_state);

/**
 * @brief Serve a cleartext HTTP/2 (h2c) connection on the HTTPS pool (#1584).
 *
 * The pool serves it as it serves TLS HTTP/2: a pool thread runs @p handler
 * while the session is busy, and an idle session parks and costs no thread.
 * @p replay holds bytes already read from @p fd (the connection preface and
 * whatever followed it); they are copied.
 * @return true when the pool took @p fd (it closes it); false when the pool is
 *         not running or memory ran out, and the caller still owns @p fd.
 */
bool cwist_https_serve_cleartext(int fd, const char *replay, size_t replay_len,
                                 void (*handler)(struct cwist_https_connection *, void *),
                                 void *user_ctx);

bool cwist_http_pool_submit_https_async(struct cwist_https_connection *https_conn,
                                        cwist_async_handler_t handler, void *ctx);
bool cwist_https_reactor_handoff(struct cwist_https_connection *conn, cwist_async_handler_t handler,
                                 void *ctx);

/**
 * @brief Send a pre-serialized raw response blob on a C1M async connection
 *        without blocking the reactor thread (#1893).
 *
 * Prepends any bytes currently buffered in @p conn's coalesce stash, attempts
 * one non-blocking write, and parks the unsent remainder on POLLOUT/TLS wait
 * if the socket cannot drain immediately. The caller may release @p data as
 * soon as this function returns.
 */
cwist_async_send_status_t cwist_http_send_raw_async(int client_fd, cwist_http_async_conn_t *conn,
                                                    const void *data, size_t len, bool keep_alive);

/**
 * @brief Track whether cwist_http_coalesce_flush_blocking() failed on @p conn
 *        on the current dispatch thread, so cwist_async_dispatch_ack() can keep
 *        the handle alive and abort safely before any post-ack abort call (#1911).
 */
void cwist_http_coalesce_clear_broken(const cwist_http_async_conn_t *conn);
bool cwist_http_coalesce_take_broken(const cwist_http_async_conn_t *conn);

/* --- Live SSE over HTTP/2 and HTTP/3 (internal; used by sse.c) ----------- */
struct cwist_h2_sse_handle;
struct cwist_h2_sse_handle *cwist_h2_sse_open(cwist_http_request *req, bool head_only);
int cwist_h2_sse_send(struct cwist_h2_sse_handle *h, const char *data, size_t len);
void cwist_h2_sse_close(struct cwist_h2_sse_handle *h);

#ifdef CWIST_HTTP3
struct cwist_h3_sse_handle;
bool cwist_h3_sse_is_active_req(const cwist_http_request *req);
struct cwist_h3_sse_handle *cwist_h3_sse_open(cwist_http_request *req, bool head_only);
int cwist_h3_sse_send(struct cwist_h3_sse_handle *h, const char *data, size_t len);
void cwist_h3_sse_close(struct cwist_h3_sse_handle *h);
#endif

#endif
