/**
 * @file http2_async.c
 * @brief HTTP/2 async defer completion queue, live SSE handle, and handler thread pool.
 * @author Lee Yunjin
 * @date 2026-04-27
 */

#include "http2_internal.h"

static struct cwist_h2_sse_handle *cwist_h2_sse_handle_acquire(struct cwist_h2_sse_handle *h) {
    if (h) atomic_fetch_add_explicit(&h->refs, 1, memory_order_relaxed);
    return h;
}

void cwist_h2_priv_sse_handle_release(struct cwist_h2_sse_handle *h) {
    if (!h) return;
    if (atomic_fetch_sub_explicit(&h->refs, 1, memory_order_acq_rel) != 1) return;
    if (h->q) cwist_h2_async_queue_release(h->q);
    cwist_free(h);
}

/**
 * @brief Destroy a deferred-response queue node and everything it owns.
 * Frees the send response (when separately owned), the handler response, and
 * the request, then the node itself.  Thread-safe: only called when no other
 * party holds the node.
 * @param n Node to discard; must not be on a queue.
 */
void cwist_h2_priv_async_node_discard(h2_async_node *n) {
    if (n->sse_data) cwist_free(n->sse_data);
    if (n->sse_handle) {
        if (n->sse_op == H2_SSE_OP_OPEN)
            atomic_store_explicit(&n->sse_handle->dead, 1, memory_order_release);
        cwist_h2_priv_sse_handle_release(n->sse_handle);
    }
    if (n->send_owned && n->send && n->send != n->res) cwist_http_response_destroy(n->send);
    if (n->res) cwist_http_response_destroy(n->res);
    if (n->req) cwist_http_request_destroy(n->req);
    cwist_free(n);
}

/**
 * @brief Create the deferred-response completion queue.
 * Allocates the queue and its wake descriptor (eventfd on Linux, a pipe
 * elsewhere), both non-blocking.  The queue is born with one reference held
 * by the connection.
 * @return Newly allocated queue, or NULL on allocation or descriptor failure.
 */
cwist_h2_async_queue *cwist_h2_priv_async_queue_create(void) {
    cwist_h2_async_queue *q = (cwist_h2_async_queue *)cwist_alloc(sizeof(*q));
    if (!q) return NULL;
    memset(q, 0, sizeof(*q));
    q->wake_rd = -1;
    q->wake_wr = -1;
    if (pthread_mutex_init(&q->mu, NULL) != 0) {
        cwist_free(q);
        return NULL;
    }
    if (pthread_cond_init(&q->cond, NULL) != 0) {
        pthread_mutex_destroy(&q->mu);
        cwist_free(q);
        return NULL;
    }
    atomic_init(&q->refs, 1);
    atomic_init(&q->has_items, false);
#ifdef __linux__
    q->wake_rd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    q->wake_wr = q->wake_rd;
#else
    int pfds[2];
    if (pipe(pfds) == 0) {
        for (int i = 0; i < 2; i++) {
            int fl = fcntl(pfds[i], F_GETFL, 0);
            if (fl >= 0) (void)fcntl(pfds[i], F_SETFL, fl | O_NONBLOCK);
            int fd_fl = fcntl(pfds[i], F_GETFD, 0);
            if (fd_fl >= 0) (void)fcntl(pfds[i], F_SETFD, fd_fl | FD_CLOEXEC);
        }
        q->wake_rd = pfds[0];
        q->wake_wr = pfds[1];
    }
#endif
    if (q->wake_rd < 0) {
        /* Responses reach the connection only through this queue, so a
         * queue the connection cannot wait on is no queue. */
        pthread_cond_destroy(&q->cond);
        pthread_mutex_destroy(&q->mu);
        cwist_free(q);
        return NULL;
    }
    /* Explicit queue refs can outlive the connection thread's TLS GC. */
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(q);
    return q;
}

/**
 * @brief Take an additional reference on the queue (for an in-flight
 * cwist_async handle).
 * @param q Queue to retain; NULL is tolerated.
 * @return @p q.
 */
cwist_h2_async_queue *cwist_h2_async_queue_acquire(cwist_h2_async_queue *q) {
    if (q) atomic_fetch_add_explicit(&q->refs, 1, memory_order_relaxed);
    return q;
}

/**
 * @brief Drop a reference on the queue.
 * On the last reference: closes the wake descriptors, destroys the mutex, and
 * frees the queue.  Callers must not enqueue after close().
 * @param q Queue to release; NULL is tolerated.
 */
void cwist_h2_async_queue_release(cwist_h2_async_queue *q) {
    if (!q) return;
    if (atomic_fetch_sub_explicit(&q->refs, 1, memory_order_acq_rel) != 1) return;
    if (q->wake_rd >= 0) close(q->wake_rd);
    if (q->wake_wr >= 0 && q->wake_wr != q->wake_rd) close(q->wake_wr);
    pthread_cond_destroy(&q->cond);
    pthread_mutex_destroy(&q->mu);
    cwist_free(q);
}

/* Publish @p n on the queue and wake the connection thread. Caller holds
 * q->mu and checked q->closed. */
void cwist_h2_priv_async_queue_push_locked(cwist_h2_async_queue *q, h2_async_node *n) {
    n->next = NULL;
    if (q->tail)
        q->tail->next = n;
    else
        q->head = n;
    q->tail = n;
    atomic_store_explicit(&q->has_items, true, memory_order_release);
    /* Wake while holding mu: after close()+release the fds may be recycled,
     * and closed is flipped under the same mutex before fds are closed. */
    if (q->wake_wr >= 0) {
        uint64_t one = 1;
        ssize_t w = write(q->wake_wr, &one, sizeof(one));
        (void)w; /* EAGAIN: counter already non-zero, fd stays readable */
    }
}

/* Answer a push request with @p result and wake its handler. Caller holds
 * q->mu; @p n lives on the handler's stack and must not be touched after. */
static void h2_push_complete_locked(cwist_h2_async_queue *q, h2_async_node *n, int result) {
    n->push->result = result;
    n->push->done = true;
    pthread_cond_broadcast(&q->cond);
}

/* Drop a detached list of queue nodes: responses are discarded, push
 * requests are answered with failure. */
static void h2_async_nodes_drop(cwist_h2_async_queue *q, h2_async_node *list) {
    h2_async_node *responses = NULL;
    pthread_mutex_lock(&q->mu);
    while (list) {
        h2_async_node *next = list->next;
        if (list->sse_op == H2_SSE_OP_DATA && list->sse_handle && list->sse_len > 0) {
            list->sse_handle->pending_bytes -= list->sse_len;
        }
        if (list->push) {
            h2_push_complete_locked(q, list, -1);
        } else {
            list->next = responses;
            responses = list;
        }
        list = next;
    }
    pthread_mutex_unlock(&q->mu);
    while (responses) {
        h2_async_node *next = responses->next;
        cwist_h2_priv_async_node_discard(responses);
        responses = next;
    }
}

/* Worker-thread entry point: enqueue the finished exchange and wake the
 * connection thread.  After connection teardown (closed) the node is
 * discarded without sending. */
int cwist_h2_async_queue_enqueue(cwist_h2_async_queue *q, uint32_t stream_id,
                                 cwist_http_request *req, cwist_http_response *send,
                                 cwist_http_response *res, bool send_owned) {
    if (!q) return -1;
    h2_async_node *n = (h2_async_node *)cwist_alloc(sizeof(*n));
    if (!n) {
        /* Enqueue consumes the exchange even when staging fails. Its
         * producer already relinquished ownership before calling us. */
        if (send_owned && send && send != res) cwist_http_response_destroy(send);
        cwist_http_response_destroy(res);
        cwist_http_request_destroy(req);
        return -1;
    }
    n->stream_id = stream_id;
    n->req = req;
    n->send = send;
    n->res = res;
    n->send_owned = send_owned;
    n->push = NULL;
    n->next = NULL;
    pthread_mutex_lock(&q->mu);
    if (q->closed) {
        pthread_mutex_unlock(&q->mu);
        cwist_h2_priv_async_node_discard(n);
        return -1;
    }
    /* The connection may drain immediately after the mutex is released;
     * producer TLS sweeping must no longer own this published node. */
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(n);
    cwist_h2_priv_async_queue_push_locked(q, n);
    pthread_mutex_unlock(&q->mu);
    return 0;
}

/**
 * @brief Wake descriptor to poll from the connection's event loop.
 * @param q Queue to query.
 * @return Read side of the wake fd, or -1 when @p q is NULL or has none.
 */
int cwist_h2_priv_async_queue_fd(const cwist_h2_async_queue *q) {
    return q ? q->wake_rd : -1;
}

static void h2w_withdraw(cwist_h2_async_queue *q);

/* Stop accepting completions, discard everything still queued (the worker
 * already gave up ownership of req/res), fail pending push requests and drop
 * handler jobs that have not started, in the backlog and on the handler pool.
 * Handlers still running learn it on their next SSE send or push. */
void cwist_h2_priv_async_queue_stop(cwist_h2_async_queue *q) {
    pthread_mutex_lock(&q->mu);
    q->closed = true;
    h2_async_node *list = q->head;
    q->head = q->tail = NULL;
    atomic_store_explicit(&q->has_items, false, memory_order_relaxed);
    h2_job *backlog = q->backlog;
    q->backlog = q->backlog_tail = NULL;
    bool active = q->jobs_active > 0;
    pthread_mutex_unlock(&q->mu);
    h2_async_nodes_drop(q, list);
    while (backlog) {
        h2_job *next = backlog->next;
        cwist_h2_priv_job_discard(backlog);
        backlog = next;
    }
    if (active) h2w_withdraw(q);
}

/* Whether the connection of @p q stopped it. */
static bool h2_async_queue_closed(cwist_h2_async_queue *q) {
    pthread_mutex_lock(&q->mu);
    bool closed = q->closed;
    pthread_mutex_unlock(&q->mu);
    return closed;
}

/* Connection teardown: stop the queue and wait for the handlers that are
 * running. A handler may still use req->https_conn and req->client_fd, so the
 * connection must outlive it (#1583). */
void cwist_h2_priv_async_queue_close(cwist_h2_async_queue *q) {
    cwist_h2_priv_async_queue_stop(q);
    pthread_mutex_lock(&q->mu);
    while (q->jobs_active > 0) pthread_cond_wait(&q->cond, &q->mu);
    pthread_mutex_unlock(&q->mu);
}

/* --- Route handler pool (#1583) ---
 *
 * The frame loop never runs a route handler itself: a slow handler would
 * hold back every other stream, PING ACK and WINDOW_UPDATE of the
 * connection. A completed request becomes an h2_job that one of these
 * threads runs. The handler thread touches only the request it owns; it
 * hands the response, and any server push it asks for, back to the
 * connection thread through the connection's async queue, so HPACK, flow
 * control, frame writes and the stream table stay with the connection
 * thread. The pool starts threads on demand up to h2_handler_threads_max()
 * and keeps them for the life of the process, as the HTTPS pool keeps the
 * threads that ran handlers before. */

/* The queue whose job this thread is running a handler for, so
 * cwist_http2_push_resource() can tell a handler of that connection from
 * any other caller. */
__thread cwist_h2_async_queue *cwist_h2_priv_t_job_q;

static struct {
    pthread_mutex_t mu;
    pthread_cond_t cond;
    h2_job *head;
    h2_job *tail;
    size_t queued;
    size_t idle;
    size_t nthreads;
} g_h2w = {.mu = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER};
static pthread_once_t g_h2w_once = PTHREAD_ONCE_INIT;

static void h2w_atfork_prepare(void) {
    pthread_mutex_lock(&g_h2w.mu);
}

static void h2w_atfork_parent(void) {
    pthread_mutex_unlock(&g_h2w.mu);
}

/* A forked child has none of the parent's pool threads, and queued jobs
 * belong to the parent's connections: start from an empty pool. */
static void h2w_atfork_child(void) {
    g_h2w.head = g_h2w.tail = NULL;
    g_h2w.queued = g_h2w.idle = g_h2w.nthreads = 0;
    pthread_mutex_init(&g_h2w.mu, NULL);
    pthread_cond_init(&g_h2w.cond, NULL);
}

static void h2w_init_once(void) {
    pthread_atfork(h2w_atfork_prepare, h2w_atfork_parent, h2w_atfork_child);
}

/**
 * @brief Free a handler job that will not run, with its request.
 * The request was disowned when the job was made, so any thread may free it.
 */
void cwist_h2_priv_job_discard(h2_job *j) {
    cwist_http_request_destroy(j->req);
    cwist_h2_async_queue_release(j->q);
    cwist_free(j);
}

/**
 * @brief Run the route handler of @p j and hand its response to the
 * connection thread.
 * A deferred response (cwist_async_defer) reaches the same queue when its
 * producer completes it; dispatch is acknowledged here, on the thread the
 * handler ran on, as the deferral handoff requires. Everything handed over
 * is disowned first so a full-GC sweep of this thread cannot free it.
 */
static void h2_job_run(h2_job *j) {
    cwist_h2_async_queue *q = j->q;
    cwist_http_request *req = j->req;
    j->req = NULL;
    cwist_http_response *res = cwist_http_response_create_in_arena(req->arena);
    if (!res) {
        /* No response object: the connection thread resets the stream. */
        cwist_h2_async_queue_enqueue(q, j->stream_id, req, NULL, NULL, false);
        return;
    }
    cwist_h2_async_queue *prev_q = cwist_h2_priv_t_job_q;
    cwist_h2_priv_t_job_q = q;
    if (j->has_tls) cwist_tls_info_h2_set(req, j->tls.version, j->tls.group);
    j->handler(j->user_ctx, req, res);
    if (j->has_tls) cwist_tls_info_h2_clear();
    cwist_h2_priv_t_job_q = prev_q;
    if (req->upgraded) {
        /* Live SSE (or another stream-level handoff) took ownership of the
         * HTTP/2 stream response; discard the unused req/res objects unless
         * a deferred async handle now owns them. */
        cwist_async *deferred = cwist_async_dispatch_take(res);
        if (deferred) {
            cwist_async_dispatch_ack(deferred);
            return;
        }
        cwist_http_response_destroy(res);
        cwist_http_request_destroy(req);
        return;
    }
    cwist_async *deferred = cwist_async_dispatch_take(res);
    if (deferred) {
        /* req/res now belong to the cwist_async handle. */
        cwist_async_dispatch_ack(deferred);
        return;
    }
    cwist_http_async_disown_request(req);
    cwist_http_async_disown_response(res);
    cwist_h2_async_queue_enqueue(q, j->stream_id, req, res, res, false);
}

/**
 * @brief Retire a finished job and pick the next one of its connection.
 * @return The connection's oldest backlog job, which takes over the
 *         finished job's slot, or NULL.
 */
static h2_job *h2_job_finish(h2_job *j) {
    cwist_h2_async_queue *q = j->q;
    h2_job *next = NULL;
    pthread_mutex_lock(&q->mu);
    if (q->backlog) {
        next = q->backlog;
        q->backlog = next->next;
        if (!q->backlog) q->backlog_tail = NULL;
        next->next = NULL;
    } else if (--q->jobs_active == 0) {
        /* Teardown waits for this. */
        pthread_cond_broadcast(&q->cond);
    }
    pthread_mutex_unlock(&q->mu);
    cwist_free(j);
    cwist_h2_async_queue_release(q);
    return next;
}

/* Retire a job without running its handler; returns what h2_job_finish()
 * returns. */
static h2_job *h2_job_drop(h2_job *j) {
    cwist_http_request_destroy(j->req);
    j->req = NULL;
    return h2_job_finish(j);
}

static void h2w_enqueue_locked(h2_job *j) {
    j->next = NULL;
    if (g_h2w.tail)
        g_h2w.tail->next = j;
    else
        g_h2w.head = j;
    g_h2w.tail = j;
    g_h2w.queued++;
}

/**
 * @brief Drop the jobs of a stopped connection that no handler thread took.
 * Its teardown waits for its jobs. One that is only queued can sit behind the
 * handlers of other connections, such as SSE handlers that run until their own
 * connection closes. During a shutdown the thread that would close that
 * connection can be the one that waits here.
 * @param q Queue of the connection; closed, so it gets no new jobs.
 */
static void h2w_withdraw(cwist_h2_async_queue *q) {
    h2_job *mine = NULL;
    pthread_mutex_lock(&g_h2w.mu);
    h2_job **pp = &g_h2w.head;
    g_h2w.tail = NULL;
    while (*pp) {
        h2_job *j = *pp;
        if (j->q == q) {
            *pp = j->next;
            g_h2w.queued--;
            j->next = mine;
            mine = j;
        } else {
            g_h2w.tail = j;
            pp = &j->next;
        }
    }
    pthread_mutex_unlock(&g_h2w.mu);
    while (mine) {
        h2_job *next = mine->next;
        (void)h2_job_drop(mine); /* the backlog is empty: no job follows */
        mine = next;
    }
}

static void *h2w_main(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_h2w.mu);
    for (;;) {
        while (!g_h2w.head) {
            g_h2w.idle++;
            pthread_cond_wait(&g_h2w.cond, &g_h2w.mu);
            g_h2w.idle--;
        }
        h2_job *j = g_h2w.head;
        g_h2w.head = j->next;
        if (!g_h2w.head) g_h2w.tail = NULL;
        g_h2w.queued--;
        pthread_mutex_unlock(&g_h2w.mu);

        /* The connection may have stopped after this job left the queue. */
        h2_job *next = NULL;
        if (h2_async_queue_closed(j->q)) {
            next = h2_job_drop(j);
        } else {
            h2_job_run(j);
            next = h2_job_finish(j);
        }

        pthread_mutex_lock(&g_h2w.mu);
        /* The connection's next job goes behind the jobs of other
         * connections already waiting, so one busy connection cannot keep
         * this thread to itself. The check runs under g_h2w.mu: a connection
         * that stops after it still finds the job in h2w_withdraw(). */
        if (next && h2_async_queue_closed(next->q)) {
            pthread_mutex_unlock(&g_h2w.mu);
            (void)h2_job_drop(next);
            pthread_mutex_lock(&g_h2w.mu);
        } else if (next) {
            h2w_enqueue_locked(next);
        }
    }
    return NULL;
}

/**
 * @brief Queue @p j on the handler pool, starting a thread when queued jobs
 * outnumber idle threads.
 * @return false when the pool has no thread and none could be started; the
 *         caller then still owns @p j.
 */
static bool h2w_submit(h2_job *j) {
    pthread_once(&g_h2w_once, h2w_init_once);
    pthread_mutex_lock(&g_h2w.mu);
    h2w_enqueue_locked(j);
    if (g_h2w.queued > g_h2w.idle && g_h2w.nthreads < cwist_h2_priv_handler_threads_max()) {
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) == 0) {
            pthread_t tid;
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&tid, &attr, h2w_main, NULL) == 0) g_h2w.nthreads++;
            pthread_attr_destroy(&attr);
        }
    }
    if (g_h2w.nthreads == 0) {
        /* No thread ever started, so nothing else is queued either. */
        g_h2w.head = g_h2w.tail = NULL;
        g_h2w.queued = 0;
        pthread_mutex_unlock(&g_h2w.mu);
        return false;
    }
    pthread_cond_signal(&g_h2w.cond);
    pthread_mutex_unlock(&g_h2w.mu);
    return true;
}

/* Flush buffered live SSE DATA frames on @p s respecting flow control.
 * Returns 0 if drained & open, 1 if blocked on flow-control credit, 2 if
 * finished (END_STREAM sent; caller removes stream), or -1 on write error. */
int cwist_h2_priv_sse_flush_stream(h2_conn *hc, h2_stream *s) {
    uint32_t peer_max = atomic_load_explicit(&hc->peer_max_frame_size, memory_order_acquire);
    uint32_t max_frame = peer_max ? peer_max : CWIST_HTTP2_MAX_FRAME_SIZE;
    while (s->sse_buf_sent < s->sse_buf_len) {
        size_t rem = s->sse_buf_len - s->sse_buf_sent;
        uint32_t want = (uint32_t)(rem > max_frame ? max_frame : rem);
        cwist_h2_priv_fc_lock(hc);
        uint32_t allowed = cwist_h2_priv_send_allowance_raw(hc, s, want);
        if (allowed > 0) cwist_h2_priv_commit_send_raw(hc, s, allowed);
        bool exhausted = hc->fc.send_window == 0 || s->fc.send_window <= 0;
        cwist_h2_priv_fc_unlock(hc);
        if (allowed == 0) {
            if (cwist_h2_priv_out_flush(hc) != 0) return -1;
            if (!exhausted) hc->pacing_waiting = true;
            return 1;
        }
        bool fin = s->sse_eof && (s->sse_buf_sent + allowed == s->sse_buf_len);
        uint8_t flags = fin ? CWIST_HTTP2_FLAG_END_STREAM : 0;
        if (cwist_h2_priv_write_frame(hc, CWIST_HTTP2_FRAME_DATA, flags, s->stream_id,
                           (const unsigned char *)(s->sse_buf + s->sse_buf_sent), allowed) != 0)
            return -1;
        s->sse_buf_sent += allowed;
        atomic_store_explicit(&hc->last_activity, cwist_h2_priv_now_ms(), memory_order_relaxed);
        if (fin) {
            s->sse_buf_len = 0;
            s->sse_buf_sent = 0;
            if (cwist_h2_priv_out_flush(hc) != 0) return -1;
            return 2;
        }
    }
    s->sse_buf_len = 0;
    s->sse_buf_sent = 0;
    if (s->sse_eof) {
        if (cwist_h2_priv_write_frame(hc, CWIST_HTTP2_FRAME_DATA, CWIST_HTTP2_FLAG_END_STREAM, s->stream_id,
                           NULL, 0) != 0)
            return -1;
        atomic_store_explicit(&hc->last_activity, cwist_h2_priv_now_ms(), memory_order_relaxed);
        if (cwist_h2_priv_out_flush(hc) != 0) return -1;
        return 2;
    }
    if (cwist_h2_priv_out_flush(hc) != 0) return -1;
    return 0;
}

static int h2_sse_open_on_conn(h2_conn *hc, uint32_t stream_id, struct cwist_h2_sse_handle *h,
                               bool head_only) {
    h2_stream *s = cwist_h2_priv_stream_find(hc, stream_id);
    if (!s || s->response || s->rejected || s->sse_handle) {
        atomic_store_explicit(&h->dead, 1, memory_order_release);
        cwist_h2_priv_sse_handle_release(h);
        return 0;
    }
    static const cwist_http2_header sse_headers[] = {
        {"content-type", "text/event-stream; charset=utf-8"},
        {"cache-control", "no-cache"},
        {"x-accel-buffering", "no"},
    };
    const size_t sse_header_count = sizeof(sse_headers) / sizeof(sse_headers[0]);
    /* Over the peer's limit nothing is on the wire yet: reset only this stream. */
    uint64_t list_size = cwist_h2_priv_status_headers_list_size(200, sse_headers, sse_header_count);
    if (cwist_h2_priv_exceeds_peer_header_list_size(hc, list_size)) {
        CWIST_LOG_WARN("[HTTP/2] stream %u SSE headers (%llu bytes) exceed peer "
                       "SETTINGS_MAX_HEADER_LIST_SIZE; resetting stream",
                       stream_id, (unsigned long long)list_size);
        atomic_store_explicit(&h->dead, 1, memory_order_release);
        cwist_h2_priv_sse_handle_release(h);
        int rst_rc = cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR);
        cwist_h2_priv_stream_remove(hc, stream_id);
        return rst_rc == 0 ? 0 : -1;
    }
    if (cwist_http2_stream_send_headers(s, 200, sse_headers, sse_header_count,
                                        head_only ? 1 : 0) != 0) {
        atomic_store_explicit(&h->dead, 1, memory_order_release);
        cwist_h2_priv_sse_handle_release(h);
        cwist_h2_priv_stream_remove(hc, stream_id);
        return -1;
    }
    atomic_store_explicit(&hc->last_activity, cwist_h2_priv_now_ms(), memory_order_relaxed);
    if (head_only) {
        atomic_store_explicit(&h->dead, 1, memory_order_release);
        cwist_h2_priv_sse_handle_release(h);
        cwist_h2_priv_stream_remove(hc, stream_id);
        return 0;
    }
    s->sse_handle = h; /* transfers node's ref to stream */
    s->standard_data = true;
    return 0;
}

static int h2_sse_data_on_conn(h2_conn *hc, uint32_t stream_id, struct cwist_h2_sse_handle *h,
                               char *data, size_t len) {
    h2_stream *s = cwist_h2_priv_stream_find(hc, stream_id);
    if (!s || !s->sse_handle || s->sse_eof) {
        if (h) atomic_store_explicit(&h->dead, 1, memory_order_release);
        cwist_free(data);
        cwist_h2_priv_sse_handle_release(h);
        return 0;
    }
    cwist_h2_priv_sse_handle_release(h);
    if (len > 0) {
        if (s->sse_buf_sent > 0) {
            size_t unread = s->sse_buf_len - s->sse_buf_sent;
            if (unread > 0) memmove(s->sse_buf, s->sse_buf + s->sse_buf_sent, unread);
            s->sse_buf_len = unread;
            s->sse_buf_sent = 0;
        }
        if (len > CWIST_HTTP2_SSE_MAX_BUF || s->sse_buf_len > CWIST_HTTP2_SSE_MAX_BUF - len) {
            cwist_free(data);
            int rst_rc = cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_CANCEL);
            cwist_h2_priv_stream_remove(hc, stream_id);
            return rst_rc == 0 ? 0 : -1;
        }
        size_t need = s->sse_buf_len + len;
        if (need > s->sse_buf_cap) {
            size_t new_cap = s->sse_buf_cap ? s->sse_buf_cap : 4096;
            while (new_cap < need) new_cap *= 2;
            if (new_cap > CWIST_HTTP2_SSE_MAX_BUF) new_cap = CWIST_HTTP2_SSE_MAX_BUF;
            char *nb = (char *)cwist_realloc(s->sse_buf, new_cap);
            if (!nb) {
                cwist_free(data);
                int rst_rc = cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR);
                cwist_h2_priv_stream_remove(hc, stream_id);
                return rst_rc == 0 ? 0 : -1;
            }
            if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
            s->sse_buf = nb;
            s->sse_buf_cap = new_cap;
        }
        memcpy(s->sse_buf + s->sse_buf_len, data, len);
        s->sse_buf_len += len;
    }
    cwist_free(data);
    int rc = cwist_h2_priv_sse_flush_stream(hc, s);
    if (rc == 2) {
        cwist_h2_priv_stream_remove(hc, stream_id);
        return 0;
    }
    if (rc < 0) {
        cwist_h2_priv_stream_remove(hc, stream_id);
        return -1;
    }
    return 0;
}

static int h2_sse_close_on_conn(h2_conn *hc, uint32_t stream_id, struct cwist_h2_sse_handle *h) {
    cwist_h2_priv_sse_handle_release(h);
    h2_stream *s = cwist_h2_priv_stream_find(hc, stream_id);
    if (!s || !s->sse_handle) return 0;
    s->sse_eof = true;
    int rc = cwist_h2_priv_sse_flush_stream(hc, s);
    if (rc == 2) {
        cwist_h2_priv_stream_remove(hc, stream_id);
        return 0;
    }
    if (rc < 0) {
        cwist_h2_priv_stream_remove(hc, stream_id);
        return -1;
    }
    return 0;
}

/* Drain the async queue on the connection thread: responses of route
 * handlers and of deferred exchanges, and push requests of running
 * handlers. Sends remain attached to their stream while flow control is
 * exhausted. */
int cwist_h2_priv_async_drain(h2_conn *hc) {
    cwist_h2_async_queue *q = hc->async_q;
    if (!q) return 0;
    int afd = cwist_h2_priv_async_queue_fd(q);
    /* Clear the descriptor under the lock that producers write it under: it
     * is then readable only while the queue has items, and a session that
     * parks on it is not resumed for nothing. */
    pthread_mutex_lock(&q->mu);
    if (afd >= 0) {
        uint64_t junk;
        while (read(afd, &junk, sizeof(junk)) == (ssize_t)sizeof(junk)) {
        }
    }
    h2_async_node *list = q->head;
    q->head = q->tail = NULL;
    atomic_store_explicit(&q->has_items, false, memory_order_relaxed);
    pthread_mutex_unlock(&q->mu);

    while (list) {
        h2_async_node *n = list;
        list = n->next;
        if (n->push) {
            /* A handler waits for this; answer even if the push fails. */
            int push_rc = cwist_h2_priv_push_on_conn(hc, n->stream_id, n->push);
            pthread_mutex_lock(&q->mu);
            h2_push_complete_locked(q, n, push_rc);
            pthread_mutex_unlock(&q->mu);
            continue;
        }
        if (n->sse_op != H2_SSE_OP_NONE) {
            int sse_rc = 0;
            uint32_t sid = n->stream_id;
            h2_sse_op_t op = n->sse_op;
            struct cwist_h2_sse_handle *sh = n->sse_handle;
            char *sdata = n->sse_data;
            size_t slen = n->sse_len;
            bool shead = n->sse_head_only;
            cwist_free(n);
            if (op == H2_SSE_OP_DATA && sh && slen > 0) {
                pthread_mutex_lock(&q->mu);
                sh->pending_bytes -= slen;
                pthread_mutex_unlock(&q->mu);
            }
            if (op == H2_SSE_OP_OPEN)
                sse_rc = h2_sse_open_on_conn(hc, sid, sh, shead);
            else if (op == H2_SSE_OP_DATA)
                sse_rc = h2_sse_data_on_conn(hc, sid, sh, sdata, slen);
            else if (op == H2_SSE_OP_CLOSE)
                sse_rc = h2_sse_close_on_conn(hc, sid, sh);
            if (sse_rc != 0) {
                h2_async_nodes_drop(q, list);
                return -1;
            }
            continue;
        }
        h2_stream *s = cwist_h2_priv_stream_find(hc, n->stream_id);
        if (!s || s->response || s->rejected || s->sse_handle) {
            cwist_h2_priv_async_node_discard(n);
            continue;
        }
        if (!n->send) {
            /* The handler could not run (no response object). */
            uint32_t id = n->stream_id;
            cwist_h2_priv_async_node_discard(n);
            int rst_rc = cwist_h2_priv_write_rst_raw(hc, id, H2_ERR_INTERNAL_ERROR);
            cwist_h2_priv_stream_remove(hc, id);
            if (rst_rc != 0) {
                h2_async_nodes_drop(q, list);
                return -1;
            }
            continue;
        }
        s->req = NULL;
        s->response = n->send;
        s->async_response = n;
        cwist_h2_priv_inject_alt_svc(hc->conn, n->send);
        int rc = cwist_h2_priv_send_response_hc(hc, n->stream_id, n->send, false);
        if (rc == 1) continue;
        cwist_h2_priv_stream_remove(hc, n->stream_id);
        if (rc != 0) {
            h2_async_nodes_drop(q, list);
            return -1;
        }
    }
    return 0;
}

/* Run @p j, and the backlog jobs that take its slot, on the connection
 * thread. Only when the handler pool cannot start a thread: the frame loop
 * then waits for these handlers as it did before the pool existed. */
__thread h2_conn *cwist_h2_priv_t_inline_hc;

static void h2_run_inline(h2_conn *hc, h2_job *j) {
    h2_conn *prev = cwist_h2_priv_t_inline_hc;
    cwist_h2_priv_t_inline_hc = hc;
    while (j) {
        h2_job_run(j);
        j = h2_job_finish(j);
    }
    cwist_h2_priv_t_inline_hc = prev;
}

/**
 * @brief Hand the completed request of @p s to its route handler (#1583).
 * The handler runs on the handler pool; its response comes back through the
 * async queue and h2_async_drain sends it. The stream stays in the table,
 * half-closed (remote), with no request: frames that arrive for it meanwhile
 * are handled like those for any stream awaiting its response, and a reset
 * stream's late response is discarded.
 * @return 0, or -1 when resetting the stream for want of memory failed.
 */
int cwist_h2_priv_dispatch(h2_conn *hc, h2_stream *s, cwist_http2_request_handler_func handler,
                       void *user_ctx) {
    cwist_h2_async_queue *q = hc->async_q;
    h2_job *j = (h2_job *)cwist_alloc(sizeof(*j));
    if (!j) {
        uint32_t id = s->stream_id;
        int rc = cwist_h2_priv_write_rst_raw(hc, id, H2_ERR_INTERNAL_ERROR);
        cwist_h2_priv_stream_remove(hc, id);
        return rc == 0 ? 0 : -1;
    }
    memset(j, 0, sizeof(*j));
    cwist_http_request *req = s->req;
    s->req = NULL;
    s->dispatched = true;
    /* A sequenced body is already assembled into req->body. */
    cwist_seq_assembler_destroy(s->body_assembler);
    s->body_assembler = NULL;
    j->q = cwist_h2_async_queue_acquire(q);
    j->handler = handler;
    j->user_ctx = user_ctx;
    j->req = req;
    j->stream_id = s->stream_id;
    if (hc->conn && hc->conn->ssl) {
        /* Read the TLS parameters here: the SSL object is used by one thread
         * at a time, and a handler thread is not one of the users. */
        pthread_mutex_t *mu = cwist_h2_priv_ssl_mu(hc);
        if (mu) pthread_mutex_lock(mu);
        j->has_tls = cwist_http_request_tls_info(req, &j->tls);
        if (mu) pthread_mutex_unlock(mu);
    }
    if (cwist_full_gc_enabled()) {
        /* The job and the request leave this thread's sweep list: the
         * handler thread and, later, this connection free them. */
        cwist_gc_scope_disown(j);
        cwist_http_async_disown_request(req);
    }
    bool run = false;
    pthread_mutex_lock(&q->mu);
    if (q->jobs_active < cwist_h2_priv_conn_handlers()) {
        q->jobs_active++;
        run = true;
    } else if (q->backlog_tail) {
        q->backlog_tail->next = j;
        q->backlog_tail = j;
    } else {
        q->backlog = q->backlog_tail = j;
    }
    pthread_mutex_unlock(&q->mu);
    if (run && !h2w_submit(j)) h2_run_inline(hc, j);
    return 0;
}

/* True when no handler job, queued completion or push request of this
 * connection is outstanding. */
bool cwist_h2_priv_jobs_quiet(h2_conn *hc) {
    cwist_h2_async_queue *q = hc->async_q;
    if (!q) return true;
    pthread_mutex_lock(&q->mu);
    bool quiet = q->jobs_active == 0 && !q->backlog && !q->head;
    pthread_mutex_unlock(&q->mu);
    return quiet;
}

/* --- Live SSE over HTTP/2 (internal; called by src/net/http/sse.c) ------- */

struct cwist_h2_sse_handle *cwist_h2_sse_open(cwist_http_request *req, bool head_only) {
    if (!req || !req->h2_queue || req->stream_id == 0) return NULL;
    cwist_h2_async_queue *q = (cwist_h2_async_queue *)req->h2_queue;
    struct cwist_h2_sse_handle *h =
        (struct cwist_h2_sse_handle *)cwist_alloc(sizeof(*h));
    if (!h) return NULL;
    memset(h, 0, sizeof(*h));
    atomic_init(&h->refs, 2); /* one for caller, one for OPEN node / stream */
    atomic_init(&h->dead, 0);
    h->q = cwist_h2_async_queue_acquire(q);
    h->stream_id = req->stream_id;
    h->head_only = head_only;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(h);

    h2_async_node *n = (h2_async_node *)cwist_alloc(sizeof(*n));
    if (!n) {
        cwist_h2_priv_sse_handle_release(h);
        cwist_h2_priv_sse_handle_release(h);
        return NULL;
    }
    memset(n, 0, sizeof(*n));
    n->stream_id = req->stream_id;
    n->sse_op = H2_SSE_OP_OPEN;
    n->sse_handle = h;
    n->sse_head_only = head_only;

    pthread_mutex_lock(&q->mu);
    if (q->closed) {
        pthread_mutex_unlock(&q->mu);
        cwist_free(n);
        cwist_h2_priv_sse_handle_release(h);
        cwist_h2_priv_sse_handle_release(h);
        return NULL;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(n);
    cwist_h2_priv_async_queue_push_locked(q, n);
    pthread_mutex_unlock(&q->mu);
    return h;
}

int cwist_h2_sse_send(struct cwist_h2_sse_handle *h, const char *data, size_t len) {
    if (!h || !h->q || h->head_only) return -1;
    if (atomic_load_explicit(&h->dead, memory_order_acquire)) return -1;
    if (len > CWIST_HTTP2_SSE_MAX_BUF) return -1;
    char *copy = NULL;
    if (len > 0) {
        if (!data) return -1;
        copy = (char *)cwist_alloc(len);
        if (!copy) return -1;
        memcpy(copy, data, len);
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);
    }
    h2_async_node *n = (h2_async_node *)cwist_alloc(sizeof(*n));
    if (!n) {
        cwist_free(copy);
        return -1;
    }
    memset(n, 0, sizeof(*n));
    n->stream_id = h->stream_id;
    n->sse_op = H2_SSE_OP_DATA;
    n->sse_data = copy;
    n->sse_len = len;

    cwist_h2_async_queue *q = h->q;
    pthread_mutex_lock(&q->mu);
    if (q->closed || atomic_load_explicit(&h->dead, memory_order_acquire)) {
        pthread_mutex_unlock(&q->mu);
        atomic_store_explicit(&h->dead, 1, memory_order_release);
        cwist_free(copy);
        cwist_free(n);
        return -1;
    }
    if (h->pending_bytes > CWIST_HTTP2_SSE_MAX_BUF - len) {
        pthread_mutex_unlock(&q->mu);
        cwist_free(copy);
        cwist_free(n);
        return -1;
    }
    n->sse_handle = cwist_h2_sse_handle_acquire(h);
    h->pending_bytes += len;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(n);
    cwist_h2_priv_async_queue_push_locked(q, n);
    pthread_mutex_unlock(&q->mu);
    return 0;
}

void cwist_h2_sse_close(struct cwist_h2_sse_handle *h) {
    if (!h) return;
    if (!h->head_only && !atomic_load_explicit(&h->dead, memory_order_acquire) && h->q) {
        h2_async_node *n = (h2_async_node *)cwist_alloc(sizeof(*n));
        if (n) {
            memset(n, 0, sizeof(*n));
            n->stream_id = h->stream_id;
            n->sse_op = H2_SSE_OP_CLOSE;
            n->sse_handle = cwist_h2_sse_handle_acquire(h);
            cwist_h2_async_queue *q = h->q;
            pthread_mutex_lock(&q->mu);
            if (!q->closed) {
                if (cwist_full_gc_enabled()) cwist_gc_scope_disown(n);
                cwist_h2_priv_async_queue_push_locked(q, n);
            } else {
                cwist_h2_priv_sse_handle_release(h);
                cwist_free(n);
            }
            pthread_mutex_unlock(&q->mu);
        }
    }
    cwist_h2_priv_sse_handle_release(h);
}
