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
struct cwist_https_connection;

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
 * @brief Give the HTTPS pool thread serving @p conn to a waiting task.
 *
 * Re-queues the connection at the tail of the pool's task queue when other
 * tasks are waiting. The caller must have no in-flight work on @p conn and,
 * on true, must return without touching it.
 */
bool cwist_https_yield(struct cwist_https_connection *conn);

/**
 * @brief Write @p len bytes to a cleartext HTTP/1 socket (short writes are
 *        retried). Used by the live producer-stream sink (#1590).
 * @return 0 on success, -1 on send failure.
 */
int cwist_http_write_raw(int client_fd, const void *buf, size_t len);

/**
 * @brief Write @p len bytes over an HTTPS/1 connection's SSL object, retrying
 *        WANT_READ/WANT_WRITE. Used by the live producer-stream sink (#1590).
 * @return 0 on success, -1 on failure.
 */
int cwist_https_write_raw(struct cwist_https_connection *conn, const void *buf, size_t len);

#endif
