#define _POSIX_C_SOURCE 200809L

#include <cwist/net/http/https.h>
#include <cwist/net/http/writer_fast.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/sys/err/cwist_err.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/sys/app/shutdown.h>
#include "../../core/utils/buffer.h"
#include "../../core/mem/gc_internal.h"
#include "tls_chain.h"
#include "tls_ech.h"
#include "https_internal.h"
#include "async_internal.h"
#include "http_header_internal.h"
#include "simd_parser.h"
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <poll.h>
#ifdef __linux__
#include <sys/epoll.h>
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
#include <sys/types.h>
#include <sys/event.h>
#define HTTPS_PARK_KQUEUE 1
#endif
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <time.h>

/* Forward declarations: PQC layer applied inside TLS bootstrap */
void cwist_tls_get_pqc_config(const cwist_app *app, bool *out_enabled, const char **out_groups);
bool cwist_tls_apply_pqc_config(bool enabled, const char *groups, SSL_CTX *ctx);

/**
 * @brief Monotonic clock in milliseconds, for connection deadlines.
 * @return Milliseconds since an unspecified epoch; safe only for deltas.
 */
static uint64_t cwist_https_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/**
 * @brief Poll the socket for the direction OpenSSL is waiting on.
 * @return 0 if ready, 1 on timeout, -1 on error.
 */
static int cwist_ssl_wait(int fd, int ssl_error, int timeout_ms) {
    struct pollfd pfd = {.fd = fd, .events = 0};
    if (ssl_error == SSL_ERROR_WANT_READ) {
        pfd.events = POLLIN;
    } else if (ssl_error == SSL_ERROR_WANT_WRITE) {
        pfd.events = POLLOUT;
    } else {
        return -1;
    }

    int ret;
    do {
        ret = poll(&pfd, 1, timeout_ms);
    } while (ret < 0 && errno == EINTR);
    if (ret == 0) return 1;
    if (ret < 0) return -1;
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
    return 0;
}

struct https_thread_payload {
    int client_fd;
    cwist_https_context *ctx;
    void (*handler)(cwist_https_connection *, void *);
    void *user_ctx;
    SSL *pres_ssl;  /* non-NULL when the shepherd already finished the handshake */
    cwist_https_connection *conn; /* non-NULL when re-arming an established connection */
};

/* --- Thread Pool for HTTPS --- */
/* The task queue is a ring that starts small and doubles when a burst fills
 * it, up to HTTPS_TASK_QUEUE_MAX tasks; past that, submitters block until a
 * worker frees a slot (the old fixed-size behaviour). It used to be a static
 * HTTPS_TASK_QUEUE_MAX-entry array (~96 MiB) that https_pool_init()'s memset
 * made resident in every worker process before the first connection. The
 * ring never shrinks: a process keeps the capacity of its largest burst. */
#define HTTPS_TASK_QUEUE_INITIAL 1024
#define HTTPS_TASK_QUEUE_MAX 2097152

typedef struct {
    int client_fd;
    cwist_https_context *ctx;
    void (*handler)(cwist_https_connection *, void *);
    void *user_ctx;
    SSL *pres_ssl;
    cwist_https_connection *conn;
} https_pool_task_t;

#define HTTPS_POOL_THREADS_CAP 2048

typedef struct {
    pthread_t threads[HTTPS_POOL_THREADS_CAP];
    size_t threads_size;
    size_t nthreads; /* threads started; grows when every thread is busy */
    size_t idle;     /* threads waiting for a task; guarded by mutex */
    https_pool_task_t *queue; /* ring of queue_len slots; cwist_malloc'd, never GC-tracked */
    size_t queue_len;
    size_t head;
    size_t tail;
    size_t count;
    pthread_mutex_t mutex;
    pthread_cond_t cond_not_empty;
    pthread_cond_t cond_not_full;
    _Atomic int shutdown;
    bool resizing; /* a submitter is allocating a bigger ring outside the mutex */
} https_thread_pool_t;

static https_thread_pool_t g_https_pool;
static _Atomic bool g_https_pool_initialized = false;
static pthread_mutex_t g_https_pool_lifecycle_mu = PTHREAD_MUTEX_INITIALIZER;
/* Separate short-held gate protecting pool submitters from racing with
 * https_pool_destroy() tearing down mutex/conds/queue. Never held across
 * pthread_join() or blocking waits on the task queue. */
static pthread_mutex_t g_https_pool_gate_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_https_pool_submitters_cond = PTHREAD_COND_INITIALIZER;
static bool g_https_pool_accepting = false;
static size_t g_https_pool_active_submitters = 0;

static bool https_pool_submit_enter(void) {
    pthread_mutex_lock(&g_https_pool_gate_mu);
    if (!g_https_pool_accepting) {
        pthread_mutex_unlock(&g_https_pool_gate_mu);
        return false;
    }
    g_https_pool_active_submitters++;
    pthread_mutex_unlock(&g_https_pool_gate_mu);
    return true;
}

static void https_pool_submit_leave(void) {
    pthread_mutex_lock(&g_https_pool_gate_mu);
    g_https_pool_active_submitters--;
    if (g_https_pool_active_submitters == 0)
        pthread_cond_broadcast(&g_https_pool_submitters_cond);
    pthread_mutex_unlock(&g_https_pool_gate_mu);
}

/* Counts https_pool_destroy() calls; a response write compares the value it
 * started with to tell that the pool stopped while it was running. */
static atomic_uint g_https_pool_stop_epoch;

// Forward declaration of existing https_thread_handler
static void *https_thread_handler(void *arg);
void https_pool_submit_ready(int client_fd, SSL *pres_ssl, cwist_https_context *ctx,
                             void (*handler)(cwist_https_connection *, void *), void *user_ctx);
static cwist_error_t https_wrap_established(cwist_https_context *ctx, int client_fd, SSL *ssl,
                                            cwist_https_connection **conn);
int https_hs_shepherd_start(void);
void https_hs_shepherd_stop(void);
static void https_park_stop(void);
static void https_park_reopen(void);
static void https_connection_teardown(cwist_https_connection *conn);
static void https_park_teardown(cwist_https_connection *conn);
/* Set by cwist_https_park() on the pool thread that parked its connection:
 * the connection may already be served by another thread, so the pool
 * thread must not touch it (or close it) after the handler returns. */
static __thread bool t_https_parked = false;
static void https_close_conn_cb(void *handle);

/**
 * @brief Copy the queued tasks of the current ring into @p queue (unwrapped
 *        to start at slot 0) and make it the ring. Caller holds
 *        g_https_pool.mutex and guarantees new_len >= count.
 * @return The previous ring, for the caller to free after unlocking.
 */
static inline https_pool_task_t *resize_queue(https_pool_task_t *queue, size_t new_len) {
    https_pool_task_t *old = g_https_pool.queue;
    size_t count = g_https_pool.count;
    if (count > 0) {
        /* Two contiguous copies instead of a per-slot modulo walk: this is
         * the only part of a resize that still runs under the mutex. */
        size_t first = g_https_pool.queue_len - g_https_pool.head;
        if (first > count) first = count;
        memcpy(queue, old + g_https_pool.head, first * sizeof(*queue));
        memcpy(queue + first, old, (count - first) * sizeof(*queue));
    }
    g_https_pool.queue = queue;
    g_https_pool.queue_len = new_len;
    g_https_pool.head = 0;
    g_https_pool.tail = count;
    return old;
}

/**
 * @brief Make room for one more task, doubling the ring if it is full.
 *        Caller holds g_https_pool.mutex; it is released while the bigger
 *        ring is allocated and while the old one is freed, so a resize does
 *        not stall workers popping tasks or other submitters for the cost
 *        of a large malloc/free. Only one submitter resizes at a time; the
 *        others see resizing and wait on cond_not_full, which the resizer
 *        broadcasts when it is done.
 * @return true if a slot is free; false when the ring is at
 *         HTTPS_TASK_QUEUE_MAX, cannot grow, or is being grown by another
 *         submitter (the caller then waits on cond_not_full).
 */
static bool https_pool_reserve_locked(void) {
    while (g_https_pool.count >= g_https_pool.queue_len) {
        if (g_https_pool.resizing || g_https_pool.shutdown) return false;
        if (g_https_pool.queue_len >= HTTPS_TASK_QUEUE_MAX) return false;
        size_t new_len =
            g_https_pool.queue_len ? g_https_pool.queue_len * 2 : HTTPS_TASK_QUEUE_INITIAL;
        if (new_len > HTTPS_TASK_QUEUE_MAX) new_len = HTTPS_TASK_QUEUE_MAX;

        g_https_pool.resizing = true;
        pthread_mutex_unlock(&g_https_pool.mutex);
        /* cwist_malloc, not cwist_alloc: every pool thread touches the ring,
         * so it must not sit on one thread's full-GC sweep list. */
        https_pool_task_t *queue = cwist_malloc(new_len * sizeof(*queue));
        pthread_mutex_lock(&g_https_pool.mutex);
        if (!queue || g_https_pool.shutdown) {
            /* On shutdown https_pool_destroy() owns the ring; drop ours. */
            cwist_free(queue);
            g_https_pool.resizing = false;
            pthread_cond_broadcast(&g_https_pool.cond_not_full);
            return false;
        }

        /* Only this submitter grows the ring and nothing shrinks it, so
         * queue_len is unchanged and new_len still exceeds count. */
        https_pool_task_t *old = resize_queue(queue, new_len);
        pthread_cond_broadcast(&g_https_pool.cond_not_full); /* slots are free now */
        pthread_mutex_unlock(&g_https_pool.mutex);
        cwist_free(old);
        pthread_mutex_lock(&g_https_pool.mutex);
        /* resizing stays set until here so https_pool_destroy() cannot tear
         * down the mutex while this thread is still outside it. */
        g_https_pool.resizing = false;
        pthread_cond_broadcast(&g_https_pool.cond_not_full);
        /* Others may have filled the new slots meanwhile: loop rechecks. */
    }
    return true;
}

/** @brief Close the connection of a task that no worker will serve. */
static void https_task_close(const https_pool_task_t *task) {
    if (task->conn) {
        cwist_https_close_connection(task->conn);
        return;
    }
    if (task->pres_ssl) SSL_free(task->pres_ssl);
    if (task->client_fd >= 0) close(task->client_fd);
}

/**
 * @brief Worker loop for the HTTPS thread pool: blocks for queued tasks and
 *        runs each through https_thread_handler().
 *
 * After a graceful stop an HTTP/2 session that waits in the queue still gets
 * its GOAWAY grace window, from a worker that did not serve a connection
 * since the stop. The shutdown thus takes one window, not one per session;
 * https_pool_destroy() closes the sessions that are left.
 * @param arg Unused (worker index not needed).
 * @return Always NULL for pthread compatibility.
 * @note If the per-task payload allocation fails, the task's connection (or
 *       raw fd/SSL pair) is closed so no resource leaks.
 */
static void *https_pool_worker(void *arg) {
    (void)arg;
    bool served_after_stop = false;
    while (1) {
        pthread_mutex_lock(&g_https_pool.mutex);
        while (g_https_pool.count == 0 && !g_https_pool.shutdown) {
            g_https_pool.idle++;
            pthread_cond_wait(&g_https_pool.cond_not_empty, &g_https_pool.mutex);
            g_https_pool.idle--;
        }
        bool stopped = g_https_pool.shutdown;
        if (stopped && (g_https_pool.count == 0 || served_after_stop)) {
            pthread_mutex_unlock(&g_https_pool.mutex);
            break;
        }
        https_pool_task_t task = g_https_pool.queue[g_https_pool.head];
        g_https_pool.head = (g_https_pool.head + 1) % g_https_pool.queue_len;
        g_https_pool.count--;
        pthread_cond_signal(&g_https_pool.cond_not_full);
        pthread_mutex_unlock(&g_https_pool.mutex);
        if (stopped && (!task.conn || !task.conn->proto_state || atomic_load(&g_cwist_running))) {
            https_task_close(&task);
            continue;
        }

        /* A resubmitted or resumed connection was tracked by whichever
         * thread wrapped it; this thread serves it now, so its exit sweep
         * (not the tracker's) is the one that may close it (#345). */
        if (task.conn && cwist_full_gc_enabled()) cwist_conn_registry_adopt(task.conn);

        struct https_thread_payload *payload = cwist_alloc(sizeof(*payload));
        if (payload) {
            payload->client_fd = task.client_fd;
            payload->ctx = task.ctx;
            payload->handler = task.handler;
            payload->user_ctx = task.user_ctx;
            payload->pres_ssl = task.pres_ssl;
            payload->conn = task.conn;
            https_thread_handler(payload);
        } else {
            https_task_close(&task);
        }
        served_after_stop = !atomic_load(&g_cwist_running);
    }
    return NULL;
}

/**
 * @brief Create the worker threads, mutex, and condition variables of the
 *        global HTTPS thread pool. No-op if already initialized.
 * @return 0 on success (or if already initialized), -1 if a worker thread
 *         could not be created.
 */
/* Upper bound for the pool (CWIST_HTTPS_MAX_THREADS). A pool thread serves
 * one connection at a time and HTTP/2 sessions stay on it while they are
 * busy, so a fixed pool of one thread per pinned worker let a single stalled
 * connection hold back every other TLS connection of that worker. */
static size_t https_pool_max_threads(void) {
    static _Atomic size_t cached;
    size_t c = atomic_load_explicit(&cached, memory_order_relaxed);
    if (c != 0) return c;
    {
        size_t v = 256;
        const char *env = getenv("CWIST_HTTPS_MAX_THREADS");
        if (env && *env) {
            char *end = NULL;
            unsigned long n = strtoul(env, &end, 10);
            if (end && *end == '\0' && n >= 1) v = (size_t)n;
        }
        if (v > HTTPS_POOL_THREADS_CAP) v = HTTPS_POOL_THREADS_CAP;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
        return v;
    }
}

/* Start one more worker when queued tasks outnumber idle threads. Caller
 * holds g_https_pool.mutex, right after queueing a task. */
static void https_pool_grow_locked(void) {
    if (g_https_pool.idle >= g_https_pool.count) return;
    if (g_https_pool.nthreads >= https_pool_max_threads()) return;
    if (pthread_create(&g_https_pool.threads[g_https_pool.nthreads], NULL, https_pool_worker,
                       NULL) == 0)
        g_https_pool.nthreads++;
}

int https_pool_init(void) {
    pthread_mutex_lock(&g_https_pool_lifecycle_mu);
    if (atomic_load_explicit(&g_https_pool_initialized, memory_order_relaxed)) {
        pthread_mutex_unlock(&g_https_pool_lifecycle_mu);
        return 0;
    }
    https_park_reopen();
    memset(&g_https_pool, 0, sizeof(g_https_pool));
    pthread_mutex_init(&g_https_pool.mutex, NULL);
    pthread_cond_init(&g_https_pool.cond_not_empty, NULL);
    pthread_cond_init(&g_https_pool.cond_not_full, NULL);
    int nthreads = get_optimal_thread_count();
    if (nthreads > (int)(sizeof(g_https_pool.threads) / sizeof(g_https_pool.threads[0]))) {
        nthreads = (int)(sizeof(g_https_pool.threads) / sizeof(g_https_pool.threads[0]));
    }
    for (int i = 0; i < nthreads; i++) {
        if (pthread_create(&g_https_pool.threads[i], NULL, https_pool_worker, NULL) != 0) {
            pthread_mutex_lock(&g_https_pool.mutex);
            g_https_pool.shutdown = true;
            pthread_cond_broadcast(&g_https_pool.cond_not_empty);
            pthread_cond_broadcast(&g_https_pool.cond_not_full);
            pthread_mutex_unlock(&g_https_pool.mutex);
            for (int j = 0; j < i; j++) {
                pthread_join(g_https_pool.threads[j], NULL);
            }
            pthread_mutex_destroy(&g_https_pool.mutex);
            pthread_cond_destroy(&g_https_pool.cond_not_empty);
            pthread_cond_destroy(&g_https_pool.cond_not_full);
            pthread_mutex_unlock(&g_https_pool_lifecycle_mu);
            return -1;
        }
        g_https_pool.nthreads++;
    }
    pthread_mutex_lock(&g_https_pool_gate_mu);
    g_https_pool_accepting = true;
    pthread_mutex_unlock(&g_https_pool_gate_mu);
    atomic_store_explicit(&g_https_pool_initialized, true, memory_order_release);
    pthread_mutex_unlock(&g_https_pool_lifecycle_mu);
    return 0;
}

/**
 * @brief Queue a freshly accepted client socket whose TLS handshake still
 *        needs to run in a pool worker.
 * @param client_fd Accepted TCP socket descriptor.
 * @param ctx HTTPS context for the handshake.
 * @param handler Callback invoked once the connection is established.
 * @param user_ctx Opaque pointer forwarded to the handler.
 */
void https_pool_submit(int client_fd, cwist_https_context *ctx,
                       void (*handler)(cwist_https_connection *, void *), void *user_ctx) {
    https_pool_submit_ready(client_fd, NULL, ctx, handler, user_ctx);
}

/**
 * @brief Submit a connection whose TLS handshake already completed (pres_ssl).
 *        Blocks while the queue is full; on pool shutdown closes and frees
 *        the socket instead of queueing.
 * @param client_fd Accepted TCP socket descriptor.
 * @param pres_ssl Established SSL session, or NULL if the worker must run
 *        the handshake itself.
 * @param ctx HTTPS context.
 * @param handler Callback invoked for the connection.
 * @param user_ctx Opaque pointer forwarded to the handler.
 */
void https_pool_submit_ready(int client_fd, SSL *pres_ssl, cwist_https_context *ctx,
                             void (*handler)(cwist_https_connection *, void *), void *user_ctx) {
    if (!https_pool_submit_enter()) {
        if (pres_ssl) SSL_free(pres_ssl);
        if (client_fd >= 0) close(client_fd);
        return;
    }
    pthread_mutex_lock(&g_https_pool.mutex);
    while (!g_https_pool.shutdown && !https_pool_reserve_locked()) {
        pthread_cond_wait(&g_https_pool.cond_not_full, &g_https_pool.mutex);
    }
    if (g_https_pool.shutdown) {
        pthread_mutex_unlock(&g_https_pool.mutex);
        https_pool_submit_leave();
        if (pres_ssl) SSL_free(pres_ssl);
        if (client_fd >= 0) close(client_fd);
        return;
    }
    g_https_pool.queue[g_https_pool.tail].client_fd = client_fd;
    g_https_pool.queue[g_https_pool.tail].ctx = ctx;
    g_https_pool.queue[g_https_pool.tail].handler = handler;
    g_https_pool.queue[g_https_pool.tail].user_ctx = user_ctx;
    g_https_pool.queue[g_https_pool.tail].pres_ssl = pres_ssl;
    g_https_pool.queue[g_https_pool.tail].conn = NULL;
    g_https_pool.tail = (g_https_pool.tail + 1) % g_https_pool.queue_len;
    g_https_pool.count++;
    pthread_cond_signal(&g_https_pool.cond_not_empty);
    https_pool_grow_locked();
    pthread_mutex_unlock(&g_https_pool.mutex);
    https_pool_submit_leave();
}

/**
 * @brief Submit an established connection back to the worker pool (e.g.
 *        keep-alive re-arm after async defer). Blocks while the queue is
 *        full; on pool shutdown closes the connection instead of queueing.
 * @param conn Established connection wrapper (ownership transfers to the pool).
 * @param ctx HTTPS context.
 * @param handler Callback invoked for the connection.
 * @param user_ctx Opaque pointer forwarded to the handler.
 */
void https_pool_submit_conn(cwist_https_connection *conn, cwist_https_context *ctx,
                            void (*handler)(cwist_https_connection *, void *), void *user_ctx) {
    if (!conn) return;
    if (!https_pool_submit_enter()) {
        cwist_https_close_connection(conn);
        return;
    }
    pthread_mutex_lock(&g_https_pool.mutex);
    while (!g_https_pool.shutdown && !https_pool_reserve_locked()) {
        pthread_cond_wait(&g_https_pool.cond_not_full, &g_https_pool.mutex);
    }
    if (g_https_pool.shutdown) {
        pthread_mutex_unlock(&g_https_pool.mutex);
        https_pool_submit_leave();
        cwist_https_close_connection(conn);
        return;
    }
    /* The queue owns the connection until a worker adopts it; a submitter
     * that exits first must not sweep it, https_pool_destroy() closes it. */
    cwist_conn_registry_disown(conn);
    g_https_pool.queue[g_https_pool.tail].client_fd = conn->fd;
    g_https_pool.queue[g_https_pool.tail].ctx = ctx;
    g_https_pool.queue[g_https_pool.tail].handler = handler;
    g_https_pool.queue[g_https_pool.tail].user_ctx = user_ctx;
    g_https_pool.queue[g_https_pool.tail].pres_ssl = NULL;
    g_https_pool.queue[g_https_pool.tail].conn = conn;
    g_https_pool.tail = (g_https_pool.tail + 1) % g_https_pool.queue_len;
    g_https_pool.count++;
    pthread_cond_signal(&g_https_pool.cond_not_empty);
    https_pool_grow_locked();
    pthread_mutex_unlock(&g_https_pool.mutex);
    https_pool_submit_leave();
}

/* The pool context of the cleartext connections this pool serves (h2c,
 * #1584). It marks them for teardown, which must not count them as TLS
 * connections; nothing reads it as a TLS context. */
static cwist_https_context g_https_cleartext_ctx;

bool cwist_https_serve_cleartext(int fd, const char *replay, size_t replay_len,
                                 void (*handler)(cwist_https_connection *, void *),
                                 void *user_ctx) {
    if (fd < 0 || !handler || !https_pool_submit_enter())
        return false;
    cwist_https_connection *conn = (cwist_https_connection *)cwist_alloc(sizeof(*conn));
    if (!conn) {
        https_pool_submit_leave();
        return false;
    }
    memset(conn, 0, sizeof(*conn));
    conn->fd = fd;
    conn->negotiated_http2 = true;
    conn->negotiated_protocol = CWIST_HTTPS_PROTOCOL_HTTP2;
    conn->pool_ctx = &g_https_cleartext_ctx;
    if (replay && replay_len > 0) {
        /* Bytes the accept path already read (the preface and whatever
         * followed it); the HTTP/2 layer reads them before the socket. */
        conn->read_buf = (char *)cwist_alloc(replay_len);
        if (!conn->read_buf) {
            cwist_free(conn);
            https_pool_submit_leave();
            return false;
        }
        memcpy(conn->read_buf, replay, replay_len);
        conn->buf_len = replay_len;
    }
    pthread_mutex_lock(&g_https_pool.mutex);
    while (!g_https_pool.shutdown && !https_pool_reserve_locked()) {
        pthread_cond_wait(&g_https_pool.cond_not_full, &g_https_pool.mutex);
    }
    if (g_https_pool.shutdown) {
        pthread_mutex_unlock(&g_https_pool.mutex);
        https_pool_submit_leave();
        /* Caller retains ownership of fd on false return. */
        cwist_free(conn->read_buf);
        cwist_free(conn);
        return false;
    }
    if (cwist_full_gc_enabled()) {
        /* The queue owns the connection until a worker adopts it. */
        cwist_gc_scope_disown(conn);
        cwist_gc_scope_disown(conn->read_buf);
    }
    g_https_pool.queue[g_https_pool.tail].client_fd = conn->fd;
    g_https_pool.queue[g_https_pool.tail].ctx = &g_https_cleartext_ctx;
    g_https_pool.queue[g_https_pool.tail].handler = handler;
    g_https_pool.queue[g_https_pool.tail].user_ctx = user_ctx;
    g_https_pool.queue[g_https_pool.tail].pres_ssl = NULL;
    g_https_pool.queue[g_https_pool.tail].conn = conn;
    g_https_pool.tail = (g_https_pool.tail + 1) % g_https_pool.queue_len;
    g_https_pool.count++;
    pthread_cond_signal(&g_https_pool.cond_not_empty);
    https_pool_grow_locked();
    pthread_mutex_unlock(&g_https_pool.mutex);
    https_pool_submit_leave();
    return true;
}

/**
 * @brief Shut down the global HTTPS thread pool: signal workers to exit,
 *        join them, close any connections still queued, and destroy the
 *        pool's mutex and condition variables. No-op if never initialized.
 */
void https_pool_destroy(void) {
    pthread_mutex_lock(&g_https_pool_lifecycle_mu);
    if (!atomic_exchange_explicit(&g_https_pool_initialized, false, memory_order_acq_rel)) {
        pthread_mutex_unlock(&g_https_pool_lifecycle_mu);
        return;
    }
    /* A graceful stop ends the park set while the gate is still open, so that
     * it can hand sessions with open streams back to the workers. */
    if (!atomic_load(&g_cwist_running)) https_park_stop();
    /* Close the external submitter gate before stopping helper threads so no
     * new submitter can enter, and wake any submitter blocked on a full ring
     * so helper joins cannot deadlock. */
    pthread_mutex_lock(&g_https_pool_gate_mu);
    g_https_pool_accepting = false;
    pthread_mutex_unlock(&g_https_pool_gate_mu);
    pthread_mutex_lock(&g_https_pool.mutex);
    g_https_pool.shutdown = 1;
    pthread_cond_broadcast(&g_https_pool.cond_not_empty);
    pthread_cond_broadcast(&g_https_pool.cond_not_full);
    pthread_mutex_unlock(&g_https_pool.mutex);

    https_hs_shepherd_stop();
    https_park_stop();

    /* Wait for any in-flight submitter resizing the ring or finishing submit. */
    pthread_mutex_lock(&g_https_pool.mutex);
    while (g_https_pool.resizing)
        pthread_cond_wait(&g_https_pool.cond_not_full, &g_https_pool.mutex);
    pthread_mutex_unlock(&g_https_pool.mutex);
    pthread_mutex_lock(&g_https_pool_gate_mu);
    while (g_https_pool_active_submitters > 0)
        pthread_cond_wait(&g_https_pool_submitters_cond, &g_https_pool_gate_mu);
    pthread_mutex_unlock(&g_https_pool_gate_mu);

    for (size_t i = 0; i < g_https_pool.nthreads; i++) {
        pthread_join(g_https_pool.threads[i], NULL);
    }
    g_https_pool.nthreads = 0;
    for (size_t i = 0; i < g_https_pool.count; i++) {
        size_t slot = (g_https_pool.head + i) % g_https_pool.queue_len;
        const cwist_https_connection *conn = g_https_pool.queue[slot].conn;
        if (conn && conn->proto_state) cwist_http2_session_stop(conn->proto_state);
    }
    while (g_https_pool.count > 0) {
        https_pool_task_t task = g_https_pool.queue[g_https_pool.head];
        g_https_pool.head = (g_https_pool.head + 1) % g_https_pool.queue_len;
        g_https_pool.count--;
        https_task_close(&task);
    }
    pthread_mutex_destroy(&g_https_pool.mutex);
    pthread_cond_destroy(&g_https_pool.cond_not_empty);
    pthread_cond_destroy(&g_https_pool.cond_not_full);
    cwist_free(g_https_pool.queue);
    g_https_pool.queue = NULL;
    g_https_pool.queue_len = 0;

    /* Writes that were in progress see the new epoch and stop. The flag is
     * cleared so that a write started after this point is not cancelled: a
     * stand-alone cwist_https_send_response() after an app has stopped must
     * work, as it does before any app has run. */
    atomic_fetch_add(&g_https_pool_stop_epoch, 1);
    g_https_pool.shutdown = 0;
    pthread_mutex_unlock(&g_https_pool_lifecycle_mu);
}
/* --- End Thread Pool --- */

/* --- Idle connection park set ---------------------------------------------
 * Why this exists: a pool thread serving a TLS connection used to wait in
 * poll() for that connection's next request (30 s for HTTP/1.1 keep-alive,
 * up to the HTTP/2 idle timeout).  An idle client therefore held a whole
 * pool thread, and with one or two pool threads per worker only a few dozen
 * TLS connections could be served at once; the rest queued behind idle
 * ones.  A pool thread with nothing to read now parks the connection here
 * and returns.  One thread per process watches every parked fd (epoll on
 * Linux, kqueue on macOS and the BSDs) and resubmits a connection to the
 * pool when bytes arrive, so an idle connection costs memory, not a thread.
 *
 * An HTTP/2 session also parks while its open streams are live SSE streams or
 * wait for the rest of their request, and in the middle of a frame.  Its entry
 * then also watches the wake descriptor of the session's async queue, so the
 * next event resumes the session like client bytes do.
 *
 * Entries are kept in FIFO lists by the length of their wait, so each list is
 * nearly ordered by deadline and expiry only looks at the head (see
 * cwist_https_park_list() for how late an entry can be).  HTTP/1.1 entries are
 * closed on expiry, exactly as the blocking header read closed them.  HTTP/2
 * entries are resubmitted with park_expired set, and the session acts on the
 * deadline that passed: it sends GOAWAY and keeps its grace window, resets a
 * stalled request, or closes.
 *
 * Under full GC allocations are owned per thread, so everything a parked
 * connection holds is disowned first (https_park_enabled()).
 * ------------------------------------------------------------------------- */
#if defined(__linux__) || defined(HTTPS_PARK_KQUEUE)
typedef struct https_parked {
    cwist_https_connection *conn;
    uint64_t deadline_ms;
    cwist_https_park_class cls;
    int list;    /* index of the FIFO list */
    int wake_fd; /* also resumes the connection when readable; -1: none */
    bool linked;
    struct https_parked *prev, *next;
} https_parked_t;

/* The poller of the park thread. It reports a descriptor once. */
#ifdef __linux__
typedef struct epoll_event park_event_t;

static int park_poller_create(void) {
    return epoll_create1(EPOLL_CLOEXEC);
}

static int park_poller_add(int poller, int fd, https_parked_t *p) {
    struct epoll_event ev = {.events = EPOLLIN | EPOLLRDHUP | EPOLLONESHOT, .data.ptr = p};
    return epoll_ctl(poller, EPOLL_CTL_ADD, fd, &ev);
}

static void park_poller_del(int poller, int fd) {
    epoll_ctl(poller, EPOLL_CTL_DEL, fd, NULL);
}

static int park_poller_wait(int poller, park_event_t *events, int max, int timeout_ms) {
    return epoll_wait(poller, events, max, timeout_ms);
}

static https_parked_t *park_event_entry(const park_event_t *ev) {
    return (https_parked_t *)ev->data.ptr;
}
#else
typedef struct kevent park_event_t;

static int park_poller_create(void) {
    int kq = kqueue();
    if (kq >= 0) fcntl(kq, F_SETFD, FD_CLOEXEC);
    return kq;
}

static int park_poller_add(int poller, int fd, https_parked_t *p) {
    struct kevent ev;
    EV_SET(&ev, fd, EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, p);
    return kevent(poller, &ev, 1, NULL, 0, NULL);
}

static void park_poller_del(int poller, int fd) {
    struct kevent ev;
    EV_SET(&ev, fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    kevent(poller, &ev, 1, NULL, 0, NULL); /* ENOENT when it was reported */
}

static int park_poller_wait(int poller, park_event_t *events, int max, int timeout_ms) {
    struct timespec ts = {.tv_sec = timeout_ms / 1000,
                          .tv_nsec = (long)(timeout_ms % 1000) * 1000000};
    return kevent(poller, NULL, 0, events, max, &ts);
}

static https_parked_t *park_event_entry(const park_event_t *ev) {
    return (https_parked_t *)ev->udata;
}
#endif

static struct {
    pthread_mutex_t lock;
    pthread_t thread;
    int poll_fd;
    bool running;
    /* Set by https_park_stop() until the next https_pool_init(): pool
     * workers still run while the pool shuts down, and one that parked a
     * connection after the stop would start a second park thread, setting
     * running again under the thread being joined. */
    bool closed;
    pid_t owner;
    https_parked_t *head[CWIST_HTTPS_PARK_LISTS], *tail[CWIST_HTTPS_PARK_LISTS];
    /* Entries no longer watched. The events the park thread holds may name
     * an entry twice (its two descriptors), so it frees them after those. */
    https_parked_t *retired;
} g_park = {.lock = PTHREAD_MUTEX_INITIALIZER, .poll_fd = -1};

/**
 * @brief Detach a parked entry from its list, stop watching its descriptors
 *        and leave it to the park thread to free. The caller then owns the
 *        connection.
 * @param p Entry to remove; must be linked.
 * @note Called with g_park.lock held.
 */
static void park_remove_locked(https_parked_t *p) {
    if (p->prev)
        p->prev->next = p->next;
    else
        g_park.head[p->list] = p->next;
    if (p->next)
        p->next->prev = p->prev;
    else
        g_park.tail[p->list] = p->prev;
    p->linked = false;
    park_poller_del(g_park.poll_fd, p->conn->fd);
    if (p->wake_fd >= 0) park_poller_del(g_park.poll_fd, p->wake_fd);
    p->next = g_park.retired;
    g_park.retired = p;
}

/**
 * @brief Hand a parked connection back to the worker pool.
 * @param conn Connection to resubmit.
 * @param expired True when the park deadline passed; HTTP/2 sessions then act
 *        on that deadline instead of serving the wakeup read.
 */
static void park_resubmit(cwist_https_connection *conn, bool expired) {
    conn->park_expired = expired;
    https_pool_submit_conn(conn, conn->pool_ctx, conn->pool_handler, conn->pool_user_ctx);
}

/**
 * @brief Remove an entry that is past its deadline; NULL when none is.
 * @param list First list to look at; updated, so that one sweep looks at each
 *        list once.
 */
static cwist_https_connection *park_take_expired(uint64_t now, int *list,
                                                 cwist_https_park_class *cls) {
    cwist_https_connection *conn = NULL;
    pthread_mutex_lock(&g_park.lock);
    while (*list < CWIST_HTTPS_PARK_LISTS && !conn) {
        https_parked_t *p = g_park.head[*list];
        if (!p || p->deadline_ms > now) {
            (*list)++;
            continue;
        }
        conn = p->conn;
        *cls = p->cls;
        park_remove_locked(p);
    }
    pthread_mutex_unlock(&g_park.lock);
    return conn;
}

static void park_free_list(https_parked_t *p) {
    while (p) {
        https_parked_t *next = p->next;
        cwist_free(p);
        p = next;
    }
}

/**
 * @brief Park-thread main loop: wait on the parked fds, resubmit
 *        connections that become readable, and expire idle ones past their
 *        deadline (HTTP/1.1 closed, HTTP/2 resubmitted with park_expired).
 * @param arg Unused.
 * @return Always NULL for pthread compatibility.
 */
static void *https_park_thread(void *arg) {
    (void)arg;
    park_event_t events[1024];
    while (1) {
        /* poll_fd is (re)assigned under the lock by https_park_start_locked(),
         * so read it there together with running. */
        pthread_mutex_lock(&g_park.lock);
        bool running = g_park.running;
        int poller = g_park.poll_fd;
        https_parked_t *retired = g_park.retired;
        g_park.retired = NULL;
        pthread_mutex_unlock(&g_park.lock);
        park_free_list(retired);
        if (!running) break;

        int n = park_poller_wait(poller, events, 1024, 200);
        for (int i = 0; i < n; i++) {
            https_parked_t *p = park_event_entry(&events[i]);
            cwist_https_connection *conn = NULL;
            pthread_mutex_lock(&g_park.lock);
            if (p->linked) {
                conn = p->conn;
                park_remove_locked(p);
            }
            pthread_mutex_unlock(&g_park.lock);
            /* Readable or hung up: the pool thread's read reports either. */
            if (conn) park_resubmit(conn, false);
        }

        uint64_t now = cwist_https_now_ms();
        cwist_https_connection *conn;
        cwist_https_park_class cls;
        int list = 0;
        while ((conn = park_take_expired(now, &list, &cls)) != NULL) {
            if (cls == CWIST_HTTPS_PARK_HTTP1)
                https_park_teardown(conn);
            else
                park_resubmit(conn, true);
        }
    }
    return NULL;
}

/**
 * @brief Ensure the park thread and its poller are running for this
 *        process. After a fork the child starts a fresh, empty set because the
 *        parent's parked connections belong to the parent.
 * @return true if the park set is running when the call returns, false on
 *         poller/thread creation failure.
 * @note Called with g_park.lock held.
 */
static bool https_park_start_locked(void) {
    pid_t pid = getpid();
    if (g_park.running && g_park.owner == pid) return true;
    if (g_park.closed && g_park.owner == pid) return false; /* pool is shutting down */
    /* A forked worker inherits the parent's lists and poll_fd but not its
     * thread; start its own set (the parent's parked connections are the
     * parent's to serve). */
    memset(g_park.head, 0, sizeof(g_park.head));
    memset(g_park.tail, 0, sizeof(g_park.tail));
    g_park.retired = NULL;
    g_park.running = false;
    g_park.poll_fd = park_poller_create();
    if (g_park.poll_fd < 0) return false;
    g_park.running = true;
    g_park.owner = pid;
    if (pthread_create(&g_park.thread, NULL, https_park_thread, NULL) != 0) {
        g_park.running = false;
        close(g_park.poll_fd);
        g_park.poll_fd = -1;
        return false;
    }
    return true;
}

/**
 * @brief Report whether connection parking may be used: enabled unless the
 *        CWIST_HTTPS_PARK env var disables it.
 *
 * Under full GC a parked connection resumes on another pool thread, so
 * nothing it holds may stay on the parking thread's pending-sweep list. The
 * conn and its read buffer are disowned to the connection registry at wrap
 * time, which is all an idle HTTP/1.1 connection holds; http2.c disowns an
 * idle h2 session before parking it.
 * @return true if parking is allowed.
 */
static bool https_park_enabled(void) {
    /* Read once; pool threads may race to fill it with the same value. */
    static _Atomic int enabled = -1;
    int v = atomic_load_explicit(&enabled, memory_order_relaxed);
    if (v < 0) {
        const char *env = getenv("CWIST_HTTPS_PARK");
        v = !(env && (env[0] == '0' || strcmp(env, "false") == 0));
        atomic_store_explicit(&enabled, v, memory_order_relaxed);
    }
    return v;
}

/**
 * @brief Tear down a connection the park set owns. Under full GC the conn is
 *        still in the connection registry, so drop it there first or a later
 *        sweep would close it a second time.
 */
static void https_park_teardown(cwist_https_connection *conn) {
    if (cwist_full_gc_enabled()) cwist_conn_registry_untrack(conn);
    https_connection_teardown(conn);
}

static bool https_park_add(cwist_https_connection *conn, uint64_t idle_ms,
                           cwist_https_park_class cls, int wake_fd) {
    if (!conn || conn->fd < 0 || !conn->pool_handler || !https_park_enabled()) return false;
    if (!atomic_load(&g_cwist_running)) return false;
    /* An idle connection with nothing buffered does not need its 16 KiB
     * read buffer while parked; cwist_https_receive_request() allocates a
     * fresh one when the connection is served again. Measured on the C100k
     * gate this was ~4 KB of resident memory per idle connection. Done
     * before the fd is armed below, while no other thread can see conn. */
    if (conn->read_buf && conn->buf_len == 0) {
        cwist_free(conn->read_buf);
        conn->read_buf = NULL;
    }
    https_parked_t *p = (https_parked_t *)cwist_alloc(sizeof(*p));
    if (!p) return false;
    memset(p, 0, sizeof(*p));
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(p);
    p->conn = conn;
    p->cls = cls == CWIST_HTTPS_PARK_HTTP2 ? CWIST_HTTPS_PARK_HTTP2 : CWIST_HTTPS_PARK_HTTP1;
    p->wake_fd = wake_fd;
    p->deadline_ms = cwist_https_now_ms() + idle_ms;
    p->list = cwist_https_park_list(idle_ms);

    pthread_mutex_lock(&g_park.lock);
    if (!https_park_start_locked()) {
        pthread_mutex_unlock(&g_park.lock);
        cwist_free(p);
        return false;
    }
    p->prev = g_park.tail[p->list];
    if (p->prev)
        p->prev->next = p;
    else
        g_park.head[p->list] = p;
    g_park.tail[p->list] = p;
    p->linked = true;
    conn->park_expired = false;
    /* This thread stops serving the connection: if it exits while the
     * connection is parked or queued again, its sweep must not close it. */
    bool disowned = cwist_conn_registry_disown(conn);
    /* Register while holding the lock: once the fd is armed the park thread
     * may resubmit the connection, and it takes this lock first. */
    if (park_poller_add(g_park.poll_fd, conn->fd, p) != 0 ||
        (wake_fd >= 0 && park_poller_add(g_park.poll_fd, wake_fd, p) != 0)) {
        park_remove_locked(p);
        pthread_mutex_unlock(&g_park.lock);
        if (disowned) cwist_conn_registry_adopt(conn);
        return false;
    }
    t_https_parked = true;
    pthread_mutex_unlock(&g_park.lock);
    return true;
}

/** @brief Allow parking again for a new pool generation (see g_park.closed). */
static void https_park_reopen(void) {
    pthread_mutex_lock(&g_park.lock);
    g_park.closed = false;
    pthread_mutex_unlock(&g_park.lock);
}

static void https_park_stop(void) {
    pthread_mutex_lock(&g_park.lock);
    pid_t pid = getpid();
    bool running = g_park.running && g_park.owner == pid;
    g_park.running = false;
    g_park.closed = true;
    g_park.owner = pid;
    pthread_mutex_unlock(&g_park.lock);
    if (!running) return;
    pthread_join(g_park.thread, NULL);
    close(g_park.poll_fd);
    g_park.poll_fd = -1;
    for (int list = 0; list < CWIST_HTTPS_PARK_LISTS; list++) {
        for (https_parked_t *p = g_park.head[list]; p; p = p->next) {
            /* Open streams and unfinished input keep the grace window that a
             * session on a worker gets. Without a graceful stop the pool does
             * not take it. */
            if (p->wake_fd >= 0)
                park_resubmit(p->conn, false);
            else
                https_park_teardown(p->conn);
        }
        park_free_list(g_park.head[list]);
        g_park.head[list] = g_park.tail[list] = NULL;
    }
    park_free_list(g_park.retired);
    g_park.retired = NULL;
}
#else
static bool https_park_add(cwist_https_connection *conn, uint64_t idle_ms,
                           cwist_https_park_class cls, int wake_fd) {
    (void)conn;
    (void)idle_ms;
    (void)cls;
    (void)wake_fd;
    return false;
}

static void https_park_stop(void) {}
static void https_park_reopen(void) {}
#endif

bool cwist_https_park(cwist_https_connection *conn, uint64_t idle_ms, cwist_https_park_class cls) {
    return https_park_add(conn, idle_ms, cls, -1);
}

bool cwist_https_park_session(cwist_https_connection *conn, uint64_t wait_ms, int wake_fd) {
    return https_park_add(conn, wait_ms, CWIST_HTTPS_PARK_HTTP2, wake_fd);
}

bool cwist_https_reactor_handoff(cwist_https_connection *conn, cwist_async_handler_t handler,
                                 void *ctx) {
    static _Atomic int enabled_cache = -1;
    int enabled = atomic_load_explicit(&enabled_cache, memory_order_relaxed);
    if (enabled < 0) {
        const char *env = getenv("CWIST_HTTPS_REACTOR");
        enabled = !(env && (env[0] == '0' || strcmp(env, "false") == 0));
        atomic_store_explicit(&enabled_cache, enabled, memory_order_relaxed);
    }
    if (!enabled || !conn || conn->negotiated_protocol != CWIST_HTTPS_PROTOCOL_HTTP11) {
        return false;
    }
    bool disowned = cwist_conn_registry_disown(conn);
    if (!cwist_http_pool_submit_https_async(conn, handler, ctx)) {
        if (disowned) cwist_conn_registry_adopt(conn);
        return false;
    }
    t_https_parked = true;
    return true;
}

bool cwist_https_yield(cwist_https_connection *conn) {
    if (!conn || conn->fd < 0 || !conn->pool_handler || !atomic_load(&g_cwist_running))
        return false;
    if (!https_pool_submit_enter()) return false;
    pthread_mutex_lock(&g_https_pool.mutex);
    if (g_https_pool.shutdown || g_https_pool.count == 0) {
        pthread_mutex_unlock(&g_https_pool.mutex);
        https_pool_submit_leave();
        return false;
    }
    while (!g_https_pool.shutdown && !https_pool_reserve_locked()) {
        pthread_cond_wait(&g_https_pool.cond_not_full, &g_https_pool.mutex);
    }
    if (g_https_pool.shutdown) {
        pthread_mutex_unlock(&g_https_pool.mutex);
        https_pool_submit_leave();
        return false;
    }
    /* Same hand-off contract as a park: the pool handler must not close the
     * connection when this thread returns. */
    t_https_parked = true;
    cwist_conn_registry_disown(conn);
    g_https_pool.queue[g_https_pool.tail].client_fd = conn->fd;
    g_https_pool.queue[g_https_pool.tail].ctx = conn->pool_ctx;
    g_https_pool.queue[g_https_pool.tail].handler = conn->pool_handler;
    g_https_pool.queue[g_https_pool.tail].user_ctx = conn->pool_user_ctx;
    g_https_pool.queue[g_https_pool.tail].pres_ssl = NULL;
    g_https_pool.queue[g_https_pool.tail].conn = conn;
    g_https_pool.tail = (g_https_pool.tail + 1) % g_https_pool.queue_len;
    g_https_pool.count++;
    pthread_cond_signal(&g_https_pool.cond_not_empty);
    https_pool_grow_locked();
    pthread_mutex_unlock(&g_https_pool.mutex);
    https_pool_submit_leave();
    return true;
}

bool cwist_https_conn_idle(cwist_https_connection *conn) {
    if (!conn || conn->fd < 0 || conn->buf_len > 0) return false;
    /* A cleartext connection (h2c) has no TLS buffer, only the socket. */
    if (conn->ssl && SSL_pending(conn->ssl) > 0) return false;
    struct pollfd pfd = {.fd = conn->fd, .events = POLLIN};
    return poll(&pfd, 1, 0) == 0;
}

/* Re-arm immediate ACKs on a connected socket.
 *
 * Why: TCP_QUICKACK is not persistent - the kernel re-enters delayed-ACK
 * (pingpong) mode during the TLS handshake's request/response segment
 * pattern.  A client that sends its TLS Finished and then holds the first
 * HTTP request behind Nagle (no TCP_NODELAY: stock ab, many OpenSSL-based
 * clients) waits for the ACK of the Finished; the server's delayed ACK
 * holds it for ~40 ms, adding a fixed ~40-50 ms to every connection and
 * capping churn throughput at ~20 handshakes/s/thread.  Re-arming around
 * the handshake keeps the ACK of the client's final flight immediate, so
 * the request arrives right behind the handshake instead of one delayed-ACK
 * window later.  Best-effort: non-Linux or failure is fine, this only
 * tunes ACK timing. */
static void cwist_tcp_quickack(int fd) {
#if defined(__linux__) && defined(TCP_QUICKACK)
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
#endif
}

uint64_t cwist_https_idle_timeout_ms(void) {
    static _Atomic uint64_t cached = 0;
    uint64_t c = atomic_load_explicit(&cached, memory_order_relaxed);
    if (!c) {
        uint64_t v = CWIST_HTTP_TIMEOUT_MS;
        const char *env = getenv("CWIST_HTTPS_IDLE_TIMEOUT_MS");
        if (env && *env) {
            char *end = NULL;
            unsigned long long parsed = strtoull(env, &end, 10);
            if (end != env && *end == '\0' && parsed > 0) v = (uint64_t)parsed;
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
        c = v;
    }
    return c;
}

static uint64_t cwist_https_write_timeout_ms(void) {
    static _Atomic uint64_t cached = 0;
    uint64_t c = atomic_load_explicit(&cached, memory_order_relaxed);
    if (!c) {
        uint64_t v = 300000;
        const char *env = getenv("CWIST_HTTPS_WRITE_TIMEOUT_MS");
        if (env && *env) {
            char *end = NULL;
            unsigned long long parsed = strtoull(env, &end, 10);
            if (end != env && *end == '\0' && parsed > 0) v = (uint64_t)parsed;
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
        c = v;
    }
    return c;
}

/**
 * @brief Create an SSL from the context's current SSL_CTX, reload-safe.
 * @param ctx HTTPS context; may be NULL or hold no SSL_CTX.
 * @return New SSL (which holds its own SSL_CTX reference), or NULL.
 *
 * The read lock spans the pointer load and SSL_new(): a concurrent
 * cwist_https_reload_context() swaps and releases the listener's reference
 * under the write lock, and once SSL_new() returns the connection owns its
 * own reference, so the old SSL_CTX cannot die under the handshake.
 */
static SSL *cwist_https_ssl_new(cwist_https_context *ctx) {
    if (!ctx) return NULL;
    pthread_rwlock_rdlock(&ctx->ctx_lock);
    SSL *ssl = ctx->ctx ? SSL_new(ctx->ctx) : NULL;
    pthread_rwlock_unlock(&ctx->ctx_lock);
    return ssl;
}

/* --- TLS handshake shepherd ------------------------------------------------
 * Why this exists: the pool parks one worker per connection for the whole
 * connection lifetime.  A synchronous in-worker handshake made that fatal
 * under churn — a client that delays its ClientHello by a few seconds
 * (routine for h2load at thousands of connections per process) parked a
 * worker for the full 30 s poll, the pool collapsed to ~tens of
 * handshakes/s, the accept loop fell behind, the kernel accept queue
 * overflowed, and overflowing handshakes were dropped silently, leaving
 * clients ESTABLISHED with no server-side socket ("phantom" connections).
 *
 * The shepherd owns every in-progress handshake: cwist_https_dispatch()
 * tries SSL_accept once on a non-blocking socket; incomplete handshakes are
 * parked in a private epoll set and retried by a shepherd thread, which also
 * reaps connections whose handshake stalls for CWIST_HTTPS_HANDSHAKE_TIMEOUT_MS
 * (any completed event round refreshes the budget — the deadline bounds
 * stalls, not queueing, so healthy clients under connect bursts are never
 * swept for waiting).  The refresh never extends past a total budget counted
 * from dispatch (CWIST_HTTPS_HANDSHAKE_MAX_MS), so a client that trickles
 * one byte per stall window cannot hold the fd and SSL forever.  Only fully
 * established sessions enter the worker pool.
 *
 * The shepherd is sharded (CWIST_HTTPS_HS_MAX_SHARDS threads, hashed by fd):
 * a single thread caps per-process handshake crypto at one core, and under
 * C100k-scale connect bursts the backlog outlived the handshake deadline,
 * resetting clients mid-connect ("errored" in h2load).  Shards carry
 * independent epoll sets, locks and pending lists, so throughput scales with
 * cores exactly like the pre-shepherd pool path did.
 *
 * The shepherd is epoll-based and therefore Linux-only.  On other platforms
 * cwist_https_dispatch() falls back to the legacy blocking pool path. */

#ifdef __linux__

typedef struct https_hs_pending {
    int fd;
    SSL *ssl;
    cwist_https_context *ctx;
    void (*handler)(cwist_https_connection *, void *);
    void *user_ctx;
    uint64_t deadline_ms;
    uint64_t total_deadline_ms; /* never refreshed; caps deadline_ms */
    struct https_hs_pending *prev, *next;
    bool linked;
} https_hs_pending_t;

typedef struct https_hs_shard {
    int epoll_fd;
    int wakeup_rd;
    int wakeup_wr;
    pthread_t thread;
    /* Read lock-free by the shepherd loop and written by start/stop on other
     * threads, so it must stay atomic. */
    _Atomic bool running;
    pthread_mutex_t lock;
    /* Pending handshakes in deadline order: every entry is (re)queued at the
     * tail with now + CWIST_HTTPS_HANDSHAKE_TIMEOUT_MS, so the sweep only
     * looks at the head. An entry clamped to its total budget can sit
     * behind later deadlines; it is then reaped on its next event or once
     * the entries ahead of it expire, at most one stall window late. */
    https_hs_pending_t *head, *tail;
    _Atomic uint32_t pending;
} https_hs_shard_t;

/* One shepherd thread per shard; the count is fixed at start (see below). */
#define CWIST_HTTPS_HS_MAX_SHARDS 16

/* Total handshake budget from dispatch, independent of progress. Twice the
 * stall budget by default so queueing under connect bursts (see the comment
 * above) still fits; CWIST_HTTPS_HANDSHAKE_MAX_MS overrides it. */
static uint64_t https_hs_total_budget_ms(void) {
    static _Atomic uint64_t cached;
    uint64_t c = atomic_load_explicit(&cached, memory_order_relaxed);
    if (!c) {
        uint64_t v = 2 * (uint64_t)CWIST_HTTPS_HANDSHAKE_TIMEOUT_MS;
        const char *env = getenv("CWIST_HTTPS_HANDSHAKE_MAX_MS");
        if (env && *env) {
            char *end = NULL;
            unsigned long long parsed = strtoull(env, &end, 10);
            if (end != env && *end == '\0' && parsed > 0) v = (uint64_t)parsed;
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
        c = v;
    }
    return c;
}

static https_hs_shard_t g_hs_shards[CWIST_HTTPS_HS_MAX_SHARDS];
static _Atomic long g_hs_shard_count = 0;
static pthread_rwlock_t g_hs_lifecycle_lock = PTHREAD_RWLOCK_INITIALIZER;

/* Both called with sh->lock held; O(1), so the shepherd's per-event and
 * sweep costs no longer grow with the number of pending handshakes. */
static void https_hs_link_locked(https_hs_shard_t *sh, https_hs_pending_t *p) {
    p->next = NULL;
    p->prev = sh->tail;
    if (sh->tail)
        sh->tail->next = p;
    else
        sh->head = p;
    sh->tail = p;
    p->linked = true;
    atomic_fetch_add_explicit(&sh->pending, 1, memory_order_release);
}

static void https_hs_unlink_locked(https_hs_shard_t *sh, https_hs_pending_t *p) {
    if (!p->linked) return;
    if (p->prev)
        p->prev->next = p->next;
    else
        sh->head = p->next;
    if (p->next)
        p->next->prev = p->prev;
    else
        sh->tail = p->prev;
    p->prev = p->next = NULL;
    p->linked = false;
    atomic_fetch_sub_explicit(&sh->pending, 1, memory_order_release);
}

static void https_hs_abort(https_hs_shard_t *sh, https_hs_pending_t *p) {
    if (sh->epoll_fd >= 0) epoll_ctl(sh->epoll_fd, EPOLL_CTL_DEL, p->fd, NULL);
    SSL_free(p->ssl);
    close(p->fd);
    cwist_free(p);
}

/* Move a completed handshake into the request worker pool. */
static void https_hs_complete(https_hs_shard_t *sh, https_hs_pending_t *p) {
    if (sh->epoll_fd >= 0) epoll_ctl(sh->epoll_fd, EPOLL_CTL_DEL, p->fd, NULL);
    /* The request phase (cwist_https_receive_request & friends) predates
     * non-blocking sockets; restore blocking mode before handing over. */
    int fl = fcntl(p->fd, F_GETFL, 0);
    if (fl >= 0) fcntl(p->fd, F_SETFL, fl & ~O_NONBLOCK);
    https_pool_submit_ready(p->fd, p->ssl, p->ctx, p->handler, p->user_ctx);
    cwist_free(p);
}

static void *https_hs_shepherd(void *arg) {
    https_hs_shard_t *sh = (https_hs_shard_t *)arg;
    struct epoll_event events[512];
    while (sh->running) {
        int n = epoll_wait(sh->epoll_fd, events, 512, 500);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        uint64_t now = cwist_https_now_ms();
        for (int i = 0; i < n; i++) {
            if (events[i].data.ptr == NULL) {
                /* wakeup pipe: drain so writers never block */
                char drain[256];
                while (read(sh->wakeup_rd, drain, sizeof(drain)) > 0) { /* discard */
                }
                continue;
            }
            https_hs_pending_t *p = events[i].data.ptr;

            /* Detach from the list first: every event path below either
             * re-arms (re-add) or finishes with p freed. */
            pthread_mutex_lock(&sh->lock);
            bool found = p->linked;
            https_hs_unlink_locked(sh, p);
            pthread_mutex_unlock(&sh->lock);
            if (!found) continue; /* already reaped by the sweeper */

            ERR_clear_error();
            int rc = SSL_accept(p->ssl);
            cwist_tcp_quickack(p->fd);
            if (rc > 0) {
                https_hs_complete(sh, p);
                continue;
            }
            int ssl_err = SSL_get_error(p->ssl, rc);
            if ((ssl_err == SSL_ERROR_WANT_READ || ssl_err == SSL_ERROR_WANT_WRITE) &&
                now < p->deadline_ms && now < p->total_deadline_ms) {
                /* The deadline bounds *stall*, not queueing: every completed
                 * event round means the client is alive and the handshake is
                 * progressing, so refresh the budget.  Under C100k-scale
                 * bursts a fixed from-accept deadline was consumed by queue
                 * delay alone and healthy handshakes were swept en masse.
                 * The refresh stops at the total budget: a peer sending one
                 * byte per stall window is still progressing by this test. */
                p->deadline_ms = now + CWIST_HTTPS_HANDSHAKE_TIMEOUT_MS;
                if (p->deadline_ms > p->total_deadline_ms) p->deadline_ms = p->total_deadline_ms;
                struct epoll_event ev = {
                    .events = (ssl_err == SSL_ERROR_WANT_WRITE ? EPOLLOUT : EPOLLIN) | EPOLLRDHUP,
                    .data.ptr = p,
                };
                pthread_mutex_lock(&sh->lock);
                https_hs_link_locked(sh, p);
                pthread_mutex_unlock(&sh->lock);
                if (epoll_ctl(sh->epoll_fd, EPOLL_CTL_MOD, p->fd, &ev) != 0 &&
                    epoll_ctl(sh->epoll_fd, EPOLL_CTL_ADD, p->fd, &ev) != 0) {
                    pthread_mutex_lock(&sh->lock);
                    https_hs_unlink_locked(sh, p);
                    pthread_mutex_unlock(&sh->lock);
                    https_hs_abort(sh, p);
                }
                continue;
            }
            https_hs_abort(sh, p); /* hard failure or deadline exceeded */
        }

        /* Sweep expired handshakes that never became readable; the list is
         * in deadline order, so stop at the first live one. */
        uint64_t sweep_now = cwist_https_now_ms();
        pthread_mutex_lock(&sh->lock);
        while (sh->head && sweep_now >= sh->head->deadline_ms) {
            https_hs_pending_t *expired = sh->head;
            https_hs_unlink_locked(sh, expired);
            pthread_mutex_unlock(&sh->lock);
            https_hs_abort(sh, expired);
            pthread_mutex_lock(&sh->lock);
        }
        pthread_mutex_unlock(&sh->lock);
    }
    return NULL;
}

static void https_hs_shard_stop(https_hs_shard_t *sh) {
    pthread_mutex_lock(&sh->lock);
    if (!sh->running) {
        pthread_mutex_unlock(&sh->lock);
        return;
    }
    sh->running = false;
    if (sh->wakeup_wr >= 0) {
        char b = 1;
        if (write(sh->wakeup_wr, &b, 1) < 0) { /* shutdown path */
        }
    }
    pthread_mutex_unlock(&sh->lock);
    pthread_join(sh->thread, NULL);

    pthread_mutex_lock(&sh->lock);
    https_hs_pending_t *cur = sh->head;
    sh->head = sh->tail = NULL;
    pthread_mutex_unlock(&sh->lock);
    while (cur) {
        https_hs_pending_t *next = cur->next;
        SSL_free(cur->ssl);
        close(cur->fd);
        cwist_free(cur);
        cur = next;
    }
    if (sh->epoll_fd >= 0) close(sh->epoll_fd);
    if (sh->wakeup_rd >= 0) close(sh->wakeup_rd);
    if (sh->wakeup_wr >= 0) close(sh->wakeup_wr);
    sh->epoll_fd = -1;
    sh->wakeup_rd = sh->wakeup_wr = -1;
}

int https_hs_shepherd_start(void) {
    if (atomic_load_explicit(&g_hs_shard_count, memory_order_acquire) > 0) {
        return 0;
    }
    pthread_rwlock_wrlock(&g_hs_lifecycle_lock);
    if (atomic_load_explicit(&g_hs_shard_count, memory_order_relaxed) > 0) {
        pthread_rwlock_unlock(&g_hs_lifecycle_lock);
        return 0;
    }
    /* Spread handshakes across as many shepherd threads as this process has
     * request workers (bounded), matching the parallelism of the legacy
     * blocking pool path without parking request workers on handshakes. */
    long want = get_optimal_thread_count();
    if (want < 4) want = 4;
    if (want > CWIST_HTTPS_HS_MAX_SHARDS) want = CWIST_HTTPS_HS_MAX_SHARDS;
    /* CWIST_HTTPS_HS_SHARDS overrides the computed count for connect-burst
     * tuning; values outside [1, CWIST_HTTPS_HS_MAX_SHARDS] are ignored. */
    const char *env = getenv("CWIST_HTTPS_HS_SHARDS");
    if (env && *env) {
        char *end = NULL;
        long parsed = strtol(env, &end, 10);
        if (end != env && *end == '\0' && parsed >= 1 && parsed <= CWIST_HTTPS_HS_MAX_SHARDS)
            want = parsed;
    }

    long started = 0;
    for (long i = 0; i < want; i++) {
        https_hs_shard_t *sh = &g_hs_shards[i];
        memset(sh, 0, sizeof(*sh));
        sh->epoll_fd = -1;
        sh->wakeup_rd = sh->wakeup_wr = -1;
        pthread_mutex_init(&sh->lock, NULL);
        atomic_init(&sh->pending, 0);

        sh->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
        if (sh->epoll_fd < 0) break;
        int pfd[2];
#if defined(_GNU_SOURCE)
        if (pipe2(pfd, O_CLOEXEC | O_NONBLOCK) != 0) {
            close(sh->epoll_fd);
            sh->epoll_fd = -1;
            break;
        }
        sh->wakeup_rd = pfd[0];
        sh->wakeup_wr = pfd[1];
#else
        if (pipe(pfd) != 0) {
            close(sh->epoll_fd);
            sh->epoll_fd = -1;
            break;
        }
        sh->wakeup_rd = pfd[0];
        sh->wakeup_wr = pfd[1];
        fcntl(sh->wakeup_rd, F_SETFD, FD_CLOEXEC);
        fcntl(sh->wakeup_wr, F_SETFD, FD_CLOEXEC);
        fcntl(sh->wakeup_rd, F_SETFL, O_NONBLOCK);
        fcntl(sh->wakeup_wr, F_SETFL, O_NONBLOCK);
#endif
        struct epoll_event ev = {.events = EPOLLIN, .data.ptr = NULL};
        epoll_ctl(sh->epoll_fd, EPOLL_CTL_ADD, sh->wakeup_rd, &ev);
        sh->running = true;
        if (pthread_create(&sh->thread, NULL, https_hs_shepherd, sh) != 0) {
            sh->running = false;
            close(sh->wakeup_rd);
            close(sh->wakeup_wr);
            close(sh->epoll_fd);
            sh->epoll_fd = -1;
            sh->wakeup_rd = sh->wakeup_wr = -1;
            break;
        }
        started++;
    }
    if (started == 0) {
        pthread_rwlock_unlock(&g_hs_lifecycle_lock);
        return -1;
    }
    atomic_store_explicit(&g_hs_shard_count, started, memory_order_release);
    pthread_rwlock_unlock(&g_hs_lifecycle_lock);
    return 0;
}

void https_hs_shepherd_stop(void) {
    pthread_rwlock_wrlock(&g_hs_lifecycle_lock);
    long count = atomic_load_explicit(&g_hs_shard_count, memory_order_relaxed);
    atomic_store_explicit(&g_hs_shard_count, 0, memory_order_release);
    for (long i = 0; i < count; i++) {
        https_hs_shard_stop(&g_hs_shards[i]);
    }
    pthread_rwlock_unlock(&g_hs_lifecycle_lock);
}

long cwist_https_pending_handshakes(void) {
    long total = 0;
    pthread_rwlock_rdlock(&g_hs_lifecycle_lock);
    long count = atomic_load_explicit(&g_hs_shard_count, memory_order_acquire);
    for (long i = 0; i < count; i++) {
        total += atomic_load_explicit(&g_hs_shards[i].pending, memory_order_acquire);
    }
    pthread_rwlock_unlock(&g_hs_lifecycle_lock);
    return total;
}

/**
 * @brief Non-blocking TLS accept: offload the handshake immediately to
 * shepherd shards without blocking the accept thread with synchronous crypto.
 * Uses Power of Two Choices (P2C) to distribute pending handshakes evenly
 * across shards without lock contention or thread migration overhead.
 * Safe to call from any thread, including reactor callbacks.
 */
void cwist_https_dispatch(int client_fd, cwist_https_context *ctx,
                          void (*handler)(cwist_https_connection *, void *), void *user_ctx) {
    if (!ctx || client_fd < 0) {
        if (client_fd >= 0) close(client_fd);
        return;
    }
    /* Nagle off, like async_server.c and the cleartext accept loops. The
     * classic cwist_https_server_loop() reaches TLS only through here, and
     * without it a handshake-sized write followed by a small record (e.g. a
     * permessage-deflate echo) waits out the peer's ~40 ms delayed ACK --
     * which turns the Autobahn section 12/13 message streams into a de
     * facto timeout. */
    int nodelay = 1;
    (void)setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    if (atomic_load_explicit(&g_hs_shard_count, memory_order_acquire) <= 0 &&
        https_hs_shepherd_start() != 0) {
        /* No shepherd, no dispatch: fall back to the blocking pool path. */
        https_pool_submit(client_fd, ctx, handler, user_ctx);
        return;
    }

    int fl = fcntl(client_fd, F_GETFL, 0);
    if (fl >= 0) fcntl(client_fd, F_SETFL, fl | O_NONBLOCK);

    SSL *ssl = cwist_https_ssl_new(ctx);
    if (!ssl) {
        close(client_fd);
        return;
    }
    SSL_set_fd(ssl, client_fd);

    https_hs_pending_t *p = cwist_alloc(sizeof(*p));
    if (!p) {
        SSL_free(ssl);
        close(client_fd);
        return;
    }
    memset(p, 0, sizeof(*p));
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(p);
    p->fd = client_fd;
    p->ssl = ssl;
    p->ctx = ctx;
    p->handler = handler;
    p->user_ctx = user_ctx;
    uint64_t dispatched_ms = cwist_https_now_ms();
    p->deadline_ms = dispatched_ms + CWIST_HTTPS_HANDSHAKE_TIMEOUT_MS;
    p->total_deadline_ms = dispatched_ms + https_hs_total_budget_ms();
    if (p->deadline_ms > p->total_deadline_ms) p->deadline_ms = p->total_deadline_ms;

    /* Hold the lifecycle read lock across shard selection, linking,
     * epoll_ctl(ADD), and the wakeup write so https_hs_shepherd_stop() cannot
     * tear down or re-initialize shards concurrently. */
    pthread_rwlock_rdlock(&g_hs_lifecycle_lock);
    long shard_count = atomic_load_explicit(&g_hs_shard_count, memory_order_acquire);
    if (shard_count <= 0) {
        pthread_rwlock_unlock(&g_hs_lifecycle_lock);
        SSL_free(ssl);
        cwist_free(p);
        if (fl >= 0) fcntl(client_fd, F_SETFL, fl);
        https_pool_submit(client_fd, ctx, handler, user_ctx);
        return;
    }

    /* P2C (Power of Two Choices) Shard Selection:
     * Samples two shepherd shards and assigns to the one with lower pending count. */
    unsigned shard_idx = 0;
    if (shard_count > 1) {
        _Atomic uint32_t pending_arr[CWIST_HTTPS_HS_MAX_SHARDS];
        for (long i = 0; i < shard_count; i++) {
            atomic_init(&pending_arr[i],
                        atomic_load_explicit(&g_hs_shards[i].pending, memory_order_relaxed));
        }
        shard_idx = (unsigned)cwist_sched_p2c_select_worker(pending_arr, (uint32_t)shard_count);
    }

    https_hs_shard_t *sh = &g_hs_shards[shard_idx];
    struct epoll_event ev = {
        .events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET,
        .data.ptr = p,
    };

    /* Register while holding sh->lock so the shepherd cannot sweep and free p
     * before epoll_ctl(EPOLL_CTL_ADD) completes (matching cwist_https_park). */
    pthread_mutex_lock(&sh->lock);
    if (!atomic_load_explicit(&sh->running, memory_order_acquire) || sh->epoll_fd < 0) {
        pthread_mutex_unlock(&sh->lock);
        pthread_rwlock_unlock(&g_hs_lifecycle_lock);
        SSL_free(ssl);
        cwist_free(p);
        if (fl >= 0) fcntl(client_fd, F_SETFL, fl);
        https_pool_submit(client_fd, ctx, handler, user_ctx);
        return;
    }
    https_hs_link_locked(sh, p);
    if (epoll_ctl(sh->epoll_fd, EPOLL_CTL_ADD, client_fd, &ev) != 0) {
        https_hs_unlink_locked(sh, p);
        pthread_mutex_unlock(&sh->lock);
        pthread_rwlock_unlock(&g_hs_lifecycle_lock);
        SSL_free(ssl);
        close(client_fd);
        cwist_free(p);
        return;
    }
    pthread_mutex_unlock(&sh->lock);
    /* Wake the shepherd so pending handshakes are processed promptly. */
    if (sh->wakeup_wr >= 0) {
        char b = 1;
        if (write(sh->wakeup_wr, &b, 1) < 0) { /* non-fatal */
        }
    }
    pthread_rwlock_unlock(&g_hs_lifecycle_lock);
}

#else /* !__linux__ */

int https_hs_shepherd_start(void) {
    return -1;
}
void https_hs_shepherd_stop(void) {}

long cwist_https_pending_handshakes(void) {
    return 0;
}

/* Non-Linux fallback: no epoll shepherd, use the legacy blocking pool path. */
void cwist_https_dispatch(int client_fd, cwist_https_context *ctx,
                          void (*handler)(cwist_https_connection *, void *), void *user_ctx) {
    if (!ctx || client_fd < 0) {
        if (client_fd >= 0) close(client_fd);
        return;
    }
    int nodelay = 1;
    (void)setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    https_pool_submit(client_fd, ctx, handler, user_ctx);
}

#endif /* __linux__ */

#define CWIST_ALPN_HTTP11 ((const unsigned char *)"\x08http/1.1")
#define CWIST_ALPN_H2_HTTP11 ((const unsigned char *)"\x02h2\x08http/1.1")
#define CWIST_ALPN_H3_H2_HTTP11 ((const unsigned char *)"\x02h3\x02h2\x08http/1.1")
#define CWIST_ALPN_HTTP11_LEN 9
#define CWIST_ALPN_H2_HTTP11_LEN 12
#define CWIST_ALPN_H3_H2_HTTP11_LEN 15

/**
 * @file https.c
 * @brief OpenSSL-backed HTTPS accept, receive, send, and server-loop helpers.
 */

/**
 * @brief Build a JSON-rich cwist_error_t from the latest OpenSSL error state.
 * @param msg Human-readable message describing the failing HTTPS step.
 * @return Error object with module, message, and OpenSSL error string fields.
 */
static cwist_error_t make_ssl_error(const char *msg) {
    cwist_error_t err = make_error(CWIST_ERR_JSON);
    err.error.err_json = cJSON_CreateObject();

    unsigned long ssl_err = ERR_get_error();
    char buf[256];
    ERR_error_string_n(ssl_err, buf, sizeof(buf));

    cJSON_AddStringToObject(err.error.err_json, "module", "https");
    cJSON_AddStringToObject(err.error.err_json, "message", msg);
    cJSON_AddStringToObject(err.error.err_json, "openssl_error", buf);

    return err;
}

/**
 * @brief Initialize OpenSSL and create a server TLS context from PEM files.
 * @param ctx Output pointer that receives the allocated HTTPS context.
 * @param cert_path Path to the PEM certificate chain.
 * @param key_path Path to the PEM private key.
 * @return Tagged CWIST error describing success or failure.
 */
static void cwist_https_apply_base_tls_defaults(SSL_CTX *ssl_ctx) {
    SSL_CTX_set_options(ssl_ctx, SSL_OP_NO_COMPRESSION);
#ifdef SSL_OP_NO_RENEGOTIATION
    SSL_CTX_set_options(ssl_ctx, SSL_OP_NO_RENEGOTIATION);
#endif
    SSL_CTX_set_mode(ssl_ctx, SSL_MODE_AUTO_RETRY);

    /* Session resumption. TLS 1.3 tickets are stateless and already on by
     * default; this additionally enables the server-side session cache for
     * TLS 1.2 session IDs and sets the session-id context without which
     * OpenSSL refuses to resume cached sessions. Combined with HTTP/1.1
     * keep-alive this removes most full (asymmetric) handshakes. */
    SSL_CTX_set_session_cache_mode(ssl_ctx, SSL_SESS_CACHE_SERVER);
    SSL_CTX_sess_set_cache_size(ssl_ctx, cwist_tls_sess_cache_size());
    SSL_CTX_set_session_id_context(ssl_ctx, (const unsigned char *)"cwist-v1", 8);
    SSL_CTX_set_timeout(ssl_ctx, 300);
}

static cwist_error_t cwist_https_apply_http2_tls_profile(SSL_CTX *ssl_ctx) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (SSL_CTX_set_cipher_list(ssl_ctx, "ECDHE-ECDSA-AES128-GCM-SHA256:"
                                         "ECDHE-RSA-AES128-GCM-SHA256:"
                                         "ECDHE-ECDSA-AES256-GCM-SHA384:"
                                         "ECDHE-RSA-AES256-GCM-SHA384:"
                                         "ECDHE-ECDSA-CHACHA20-POLY1305:"
                                         "ECDHE-RSA-CHACHA20-POLY1305") != 1) {
        return make_ssl_error("Unable to apply HTTP/2-compatible TLS 1.2 cipher profile");
    }
#ifdef SSL_CTX_set_ciphersuites
    if (SSL_CTX_set_ciphersuites(ssl_ctx, "TLS_AES_128_GCM_SHA256:"
                                          "TLS_AES_256_GCM_SHA384:"
                                          "TLS_CHACHA20_POLY1305_SHA256") != 1) {
        return make_ssl_error("Unable to apply HTTP/2-compatible TLS 1.3 cipher suites");
    }
#endif
    SSL_CTX_set_options(ssl_ctx, SSL_OP_CIPHER_SERVER_PREFERENCE);
    err.error.err_i16 = 0;
    return err;
}

static int cwist_https_alpn_select_cb(SSL *ssl, const unsigned char **out, unsigned char *outlen,
                                      const unsigned char *in, unsigned int inlen, void *arg) {
    (void)ssl;
    bool enable_http2 = *(const bool *)arg;

    const unsigned char *supported;
    unsigned int supported_len;

    if (enable_http2) {
        supported = CWIST_ALPN_H2_HTTP11;
        supported_len = CWIST_ALPN_H2_HTTP11_LEN;
    } else {
        supported = CWIST_ALPN_HTTP11;
        supported_len = CWIST_ALPN_HTTP11_LEN;
    }

    if (SSL_select_next_proto((unsigned char **)out, outlen, supported, supported_len, in, inlen) ==
        OPENSSL_NPN_NEGOTIATED) {
        return SSL_TLSEXT_ERR_OK;
    }

    return SSL_TLSEXT_ERR_NOACK;
}

/* --- Context Management --- */

/* --- Shared session ticket key -------------------------------------------
 * cwist_app_listen() forks one worker per CPU core. BoringSSL/OpenSSL
 * generate their internal session-ticket keys lazily on first use, i.e.
 * AFTER the fork, so every worker would mint its own key and tickets issued
 * by one worker could never be resumed on another (SO_REUSEPORT scatters
 * connections across workers). Instead we generate one random key at
 * context creation (in the parent, pre-fork) and install an explicit
 * ticket-key callback; every forked worker inherits identical key material
 * and tickets resume regardless of which worker accepts the connection.
 *
 * Security trade-off — process-lifetime STEK (tracked in issue #98):
 *
 * The key lives for the process lifetime (no rotation), the same design
 * nginx uses with a static `ssl_session_ticket_key` file.  That is a
 * deliberate choice: rotation in a pre-fork model requires either a shared
 * mmap region with locking (cross-process visibility) or a control socket
 * from a parent/daemon process — significant complexity for a server that
 * is typically restarted nightly anyway.
 *
 * Actual exposure with the current codebase:
 *
 * 1. 0-RTT / early-data replay does NOT apply here.  CWIST never calls
 *    SSL_CTX_set_max_early_data() or equivalent, so early data is
 *    disabled at the library level and TLS 1.3 0-RTT is never offered.
 *
 * 2. What remains is the blast-radius argument: if the STEK leaks (memory
 *    disclosure, core dump, cold-boot) an attacker can decrypt any
 *    session ticket issued by this process for the rest of its uptime.
 *    Rotation would cap the valid window to the rotation interval.
 *
 * Mitigations short of full rotation:
 *   - Enable perfect forward secrecy by preferring ECDHE cipher suites
 *     (already the default here via BoringSSL's suite ordering) so that
 *     bulk traffic keys are independent of the STEK even if the STEK leaks.
 *   - Restart the server on a short cadence (e.g. daily) if the uptime
 *     window is a concern for your threat model; a new process generates a
 *     fresh STEK via RAND_bytes() in cwist_tls_setup_shared_ticket_key().
 *   - Disable ticket resumption entirely (SSL_CTX_set_options with
 *     SSL_OP_NO_TICKET) to opt into full handshakes on every connection.
 *
 * If in-process periodic rotation is ever added, the right approach is:
 *   a) Generate a new key on a timer (e.g. every hour).
 *   b) Keep the *previous* key for one rotation interval so in-flight
 *      tickets from the overlap window can still decrypt.
 *   c) Use an atomic pointer swap or reader-writer lock to avoid a
 *      race between the rotate timer and cwist_tls_ticket_key_cb().
 *
 * Certificate hot reload (cwist_https_reload_context()) does NOT rotate this
 * key: the reloaded SSL_CTX carries the same STEK so session resumption
 * survives the swap. See docs/decisions/0002-tls-hot-reload-stek.md.
 * ------------------------------------------------------------------------- */
/* --- Extended internal context state --------------------------------------
 * Stored right after the public cwist_https_context header so the public
 * struct layout (and v4.0 ABI baseline) stays completely unchanged. Every
 * context created by cwist_https_init_context*() is actually a
 * cwist_https_context_ext whose first member is cwist_https_context. */
#define CWIST_HTTPS_CTX_EXT_MAGIC 0x4357544CU /* "CWTL" */

typedef struct cwist_https_sni_entry {
    char *hostname;   /* normalized lowercase hostname or "*.domain" */
    char *cert_path;  /* PEM certificate chain path (for atomic rebuild) */
    char *key_path;   /* PEM private key path (for atomic rebuild) */
    SSL_CTX *ssl_ctx; /* dedicated SSL_CTX for this hostname */
    struct cwist_https_sni_entry *next;
} cwist_https_sni_entry;

typedef struct cwist_https_context_ext {
    cwist_https_context pub; /* MUST remain first member */
    uint32_t magic;
    cwist_https_sni_entry *sni_head;
    char *cert_path;
    char *key_path;
    bool pqc_layer_enabled;
    char *pqc_groups;
    char *client_ca_file;
    bool require_client_cert;
    bool client_verify_enabled;
    uint8_t *ocsp_der;
    size_t ocsp_len;
#if defined(OPENSSL_IS_BORINGSSL) && !defined(CWIST_TLS_MBEDTLS)
    SSL_ECH_KEYS *ech_keys; /* own reference; NULL until cwist_app_use_ech() */
#endif
} cwist_https_context_ext;

static char *cwist_https_dup_owned(const char *s) {
    if (!s) return NULL;
    char *copy = cwist_strdup(s);
    if (copy && cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);
    return copy;
}

static cwist_https_context_ext *cwist_https_ext(cwist_https_context *ctx) {
    if (!ctx || ctx == &g_https_cleartext_ctx) return NULL;
    cwist_https_context_ext *ext = (cwist_https_context_ext *)ctx;
    if (ext->magic != CWIST_HTTPS_CTX_EXT_MAGIC) return NULL;
    return ext;
}

/* --- Shared session ticket key ring (STEK with rotation) ------------------
 * cwist_app_listen() forks one worker per CPU core. We allocate a multi-key
 * STEK ring via cwist_alloc() pre-fork so every worker inherits identical
 * initial key material and callers/tests that release ctx->ticket_key via
 * cwist_free() remain ABI-compatible. New tickets are encrypted with keys[0]
 * (the newest key); decryption checks keys[0..count-1] in constant time
 * (CRYPTO_memcmp) and returns 2 when an older key matches so BoringSSL
 * re-issues a fresh ticket under the newest key.
 *
 * Automatic time-based rotation checks the monotonic clock lazily inside the
 * encrypt path (default interval: 3600s; configurable via
 * cwist_https_set_ticket_rotation_sec(), or triggered immediately via
 * cwist_https_rotate_ticket_key()).
 *
 * Certificate hot reload (cwist_https_reload_context()) carries the same STEK
 * ring over so session resumption survives certificate reloads.
 * ------------------------------------------------------------------------- */
#define CWIST_STEK_RING_SIZE 3
#define CWIST_STEK_DEFAULT_ROTATION_SEC 3600ULL

typedef struct cwist_tls_ticket_key {
    unsigned char name[16];     /* key_name sent in the ticket */
    unsigned char aes_key[32];  /* AES-256-CBC encryption key  */
    unsigned char hmac_key[32]; /* HMAC-SHA-256 MAC key        */
} cwist_tls_ticket_key;

typedef struct cwist_tls_ticket_ring {
    /* keys[0] is placed at offset 0 so mbedTLS's initial ex_data read sees
     * the active key directly. */
    cwist_tls_ticket_key keys[CWIST_STEK_RING_SIZE];
    size_t count;
    uint64_t rotation_interval_sec;
    uint64_t last_rotated_ms;
    uint64_t generation;
    pthread_rwlock_t lock;
} cwist_tls_ticket_ring;

static int g_ticket_key_ex_data_idx = -1;
static pthread_once_t g_ticket_key_ex_data_once = PTHREAD_ONCE_INIT;

static void cwist_tls_ticket_key_ex_data_init(void) {
    g_ticket_key_ex_data_idx = SSL_CTX_get_ex_new_index(0, NULL, NULL, NULL, NULL);
#ifdef CWIST_TLS_MBEDTLS
    extern void cwist_mtls_set_ticket_key_ex_index(int idx);
    cwist_mtls_set_ticket_key_ex_index(g_ticket_key_ex_data_idx);
#endif
}

/* Rotate ring in place. Caller holds write lock on ring->lock. */
static bool cwist_tls_ticket_ring_rotate_locked(cwist_tls_ticket_ring *ring, uint64_t now_ms) {
    cwist_tls_ticket_key fresh;
    if (RAND_bytes((uint8_t *)&fresh, sizeof(fresh)) != 1) {
        OPENSSL_cleanse(&fresh, sizeof(fresh));
        return false;
    }
    if (ring->count >= CWIST_STEK_RING_SIZE) {
        /* Scrub the evicted oldest key before overwriting it. */
        OPENSSL_cleanse(&ring->keys[CWIST_STEK_RING_SIZE - 1], sizeof(cwist_tls_ticket_key));
    }
    size_t keep = ring->count < CWIST_STEK_RING_SIZE ? ring->count : CWIST_STEK_RING_SIZE - 1;
    if (keep > 0) {
        memmove(&ring->keys[1], &ring->keys[0], keep * sizeof(cwist_tls_ticket_key));
    }
    ring->keys[0] = fresh;
    OPENSSL_cleanse(&fresh, sizeof(fresh));
    if (ring->count < CWIST_STEK_RING_SIZE) ring->count++;
    ring->last_rotated_ms = now_ms;
    ring->generation++;
    return true;
}

static int cwist_tls_ticket_key_cb(SSL *ssl, uint8_t *key_name, uint8_t *iv, EVP_CIPHER_CTX *ectx,
                                   HMAC_CTX *hctx, int encrypt) {
    SSL_CTX *ssl_ctx = ssl ? SSL_get_SSL_CTX(ssl) : NULL;
    cwist_tls_ticket_ring *ring = NULL;
    if (ssl_ctx && g_ticket_key_ex_data_idx >= 0) {
        ring = (cwist_tls_ticket_ring *)SSL_CTX_get_ex_data(ssl_ctx, g_ticket_key_ex_data_idx);
    }
    if (!ring) return 0;

    if (encrypt) {
        /* Fast path: check if rotation is due under read lock first. */
        pthread_rwlock_rdlock(&ring->lock);
        uint64_t interval_sec = ring->rotation_interval_sec;
        uint64_t last_ms = ring->last_rotated_ms;
        bool need_rotate = false;
        uint64_t now_ms = 0;
        if (interval_sec > 0) {
            now_ms = cwist_https_now_ms();
            if (now_ms >= last_ms && (now_ms - last_ms) >= interval_sec * 1000ULL) {
                need_rotate = true;
            }
        }
        if (need_rotate) {
            pthread_rwlock_unlock(&ring->lock);
            pthread_rwlock_wrlock(&ring->lock);
            /* Re-check under write lock so only one thread/worker rotates. */
            if (ring->rotation_interval_sec > 0) {
                now_ms = cwist_https_now_ms();
                if (now_ms >= ring->last_rotated_ms &&
                    (now_ms - ring->last_rotated_ms) >= ring->rotation_interval_sec * 1000ULL) {
                    (void)cwist_tls_ticket_ring_rotate_locked(ring, now_ms);
                }
            }
            cwist_tls_ticket_key active = ring->keys[0];
            pthread_rwlock_unlock(&ring->lock);

            memcpy(key_name, active.name, sizeof(active.name));
            int ok = (RAND_bytes(iv, 16) == 1 &&
                      EVP_EncryptInit_ex(ectx, EVP_aes_256_cbc(), NULL, active.aes_key, iv) == 1 &&
                      HMAC_Init_ex(hctx, active.hmac_key, sizeof(active.hmac_key), EVP_sha256(),
                                   NULL) == 1);
            OPENSSL_cleanse(&active, sizeof(active));
            return ok ? 1 : 0;
        }

        if (ring->count == 0) {
            pthread_rwlock_unlock(&ring->lock);
            return 0;
        }
        cwist_tls_ticket_key active = ring->keys[0];
        pthread_rwlock_unlock(&ring->lock);

        memcpy(key_name, active.name, sizeof(active.name));
        int ok = (RAND_bytes(iv, 16) == 1 &&
                  EVP_EncryptInit_ex(ectx, EVP_aes_256_cbc(), NULL, active.aes_key, iv) == 1 &&
                  HMAC_Init_ex(hctx, active.hmac_key, sizeof(active.hmac_key), EVP_sha256(),
                               NULL) == 1);
        OPENSSL_cleanse(&active, sizeof(active));
        return ok ? 1 : 0;
    }

    /* Decrypt path: search current and previous keys in constant time. */
    pthread_rwlock_rdlock(&ring->lock);
    size_t count = ring->count;
    if (count > CWIST_STEK_RING_SIZE) count = CWIST_STEK_RING_SIZE;
    int matched_idx = -1;
    cwist_tls_ticket_key matched_key;
    memset(&matched_key, 0, sizeof(matched_key));
    for (size_t i = 0; i < count; i++) {
        if (CRYPTO_memcmp(key_name, ring->keys[i].name, sizeof(ring->keys[i].name)) == 0) {
            matched_idx = (int)i;
            matched_key = ring->keys[i];
            break;
        }
    }
    pthread_rwlock_unlock(&ring->lock);

    if (matched_idx < 0) {
        return 0; /* Unknown key: decline the ticket, do a full handshake. */
    }
    int ok = (EVP_DecryptInit_ex(ectx, EVP_aes_256_cbc(), NULL, matched_key.aes_key, iv) == 1 &&
              HMAC_Init_ex(hctx, matched_key.hmac_key, sizeof(matched_key.hmac_key), EVP_sha256(),
                           NULL) == 1);
    OPENSSL_cleanse(&matched_key, sizeof(matched_key));
    if (!ok) return 0;
    /* Return 2 when decrypted with a previous key so TLS renews the ticket
     * under keys[0]; return 1 when already using the newest key. */
    return matched_idx == 0 ? 1 : 2;
}

/**
 * @brief Generate the shared ticket key ring and arm the ticket-key callback.
 * @param ssl_ctx Context being configured.
 * @param out_key Receives ownership of the ring (freed by the caller).
 */
static void cwist_tls_setup_shared_ticket_key(SSL_CTX *ssl_ctx, void **out_key) {
    *out_key = NULL;
    pthread_once(&g_ticket_key_ex_data_once, cwist_tls_ticket_key_ex_data_init);
    if (g_ticket_key_ex_data_idx < 0) return;

    cwist_tls_ticket_ring *ring = (cwist_tls_ticket_ring *)cwist_alloc(sizeof(*ring));
    if (!ring) return;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(ring);
    memset(ring, 0, sizeof(*ring));
    ring->rotation_interval_sec = CWIST_STEK_DEFAULT_ROTATION_SEC;
    pthread_rwlock_init(&ring->lock, NULL);

    if (RAND_bytes((uint8_t *)&ring->keys[0], sizeof(ring->keys[0])) != 1) {
        pthread_rwlock_destroy(&ring->lock);
        OPENSSL_cleanse(ring, sizeof(*ring));
        cwist_free(ring);
        return; /* Fall back to the library-internal (per-worker) keys. */
    }
    ring->count = 1;
    ring->last_rotated_ms = cwist_https_now_ms();
    ring->generation = 1;

    SSL_CTX_set_ex_data(ssl_ctx, g_ticket_key_ex_data_idx, ring);
    SSL_CTX_set_tlsext_ticket_key_cb(ssl_ctx, cwist_tls_ticket_key_cb);
    *out_key = ring;
}

static void cwist_tls_destroy_ticket_ring(void *ticket_key) {
    if (!ticket_key) return;
    cwist_tls_ticket_ring *ring = (cwist_tls_ticket_ring *)ticket_key;
    pthread_rwlock_destroy(&ring->lock);
    OPENSSL_cleanse(ring, sizeof(*ring));
    cwist_free(ring);
}

/* --- SNI multi-cert callback helpers ------------------------------------- */

static bool cwist_https_ascii_casecmp(const char *a, const char *b) {
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return *a == '\0' && *b == '\0';
}

/* Single-label wildcard match per RFC 6125 ("*.example.com" matches
 * "a.example.com" but not "example.com" or "a.b.example.com"). */
static bool cwist_https_sni_wildcard_match(const char *pattern, const char *servername) {
    if (!pattern || !servername) return false;
    if (pattern[0] != '*' || pattern[1] != '.' || pattern[2] == '\0') return false;
    const char *dot = strchr(servername, '.');
    if (!dot || dot == servername) return false;
    return cwist_https_ascii_casecmp(pattern + 1, dot);
}

static int cwist_https_sni_cb(SSL *ssl, int *out_alert, void *arg) {
    (void)out_alert;
    cwist_https_context_ext *ext = (cwist_https_context_ext *)arg;
    if (!ssl || !ext) return SSL_TLSEXT_ERR_NOACK;
    const char *servername = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
    if (!servername || !*servername) return SSL_TLSEXT_ERR_NOACK;

    SSL_CTX *selected = NULL;
    pthread_rwlock_rdlock(&ext->pub.ctx_lock);
    if (ext->sni_head) {
        /* Pass 1: exact hostname match takes precedence. */
        for (cwist_https_sni_entry *e = ext->sni_head; e; e = e->next) {
            if (e->hostname && e->ssl_ctx && cwist_https_ascii_casecmp(e->hostname, servername)) {
                selected = e->ssl_ctx;
                break;
            }
        }
        /* Pass 2: single-label wildcard match fallback. */
        if (!selected) {
            for (cwist_https_sni_entry *e = ext->sni_head; e; e = e->next) {
                if (e->hostname && e->ssl_ctx &&
                    cwist_https_sni_wildcard_match(e->hostname, servername)) {
                    selected = e->ssl_ctx;
                    break;
                }
            }
        }
    }
    if (selected) {
        SSL_set_SSL_CTX(ssl, selected);
    }
    pthread_rwlock_unlock(&ext->pub.ctx_lock);
    return selected ? SSL_TLSEXT_ERR_OK : SSL_TLSEXT_ERR_NOACK;
}

static cwist_error_t cwist_https_apply_client_ca_to_ssl_ctx(SSL_CTX *ssl_ctx, const char *ca_file,
                                                            bool require_client_cert) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!ssl_ctx || !ca_file || !*ca_file) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    if (SSL_CTX_load_verify_locations(ssl_ctx, ca_file, NULL) != 1) {
        return make_ssl_error("Unable to load client CA certificates");
    }
#ifndef CWIST_TLS_MBEDTLS
    STACK_OF(X509_NAME) *ca_list = SSL_load_client_CA_file(ca_file);
    if (ca_list) {
        SSL_CTX_set_client_CA_list(ssl_ctx, ca_list);
    }
#endif
    int mode = SSL_VERIFY_PEER | (require_client_cert ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0);
    SSL_CTX_set_verify(ssl_ctx, mode, NULL);
    err.error.err_i16 = 0;
    return err;
}

cwist_error_t cwist_https_init_context(cwist_https_context **ctx, const char *cert_path,
                                       const char *key_path) {
    return cwist_https_init_context_with_options(ctx, cert_path, key_path, NULL, NULL);
}

/**
 * @brief Build a fully configured server SSL_CTX from PEM files.
 * @param out Receives the new SSL_CTX (caller owns the reference).
 * @param cert_path Path to the PEM certificate chain.
 * @param key_path Path to the PEM private key.
 * @param options HTTP/2/HTTP/3 profile toggles (may be NULL).
 * @param pqc_enabled True when the PQC layer should be applied.
 * @param pqc_groups Optional colon-separated TLS groups list (NULL uses default).
 * @return Tagged CWIST error describing success or failure.
 *
 * Shared by initialization, certificate reload, SNI registration, client CA
 * rotation and application reconfiguration so every replacement gets the
 * same TLS profile as a fresh listener.
 */
static cwist_error_t cwist_https_build_ssl_ctx(SSL_CTX **out, const char *cert_path,
                                               const char *key_path,
                                               const cwist_https_options *options,
                                               bool pqc_enabled, const char *pqc_groups) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    bool enable_http3 = options && options->enable_http3;
    bool enable_http2 = options && (options->enable_http2 || enable_http3);

    // Initialize OpenSSL
    SSL_load_error_strings();
    OpenSSL_add_ssl_algorithms();

    const SSL_METHOD *method = TLS_server_method();
    SSL_CTX *ssl_ctx = SSL_CTX_new(method);
    if (!ssl_ctx) {
        return make_ssl_error("Unable to create SSL context");
    }

    if (SSL_CTX_set_min_proto_version(ssl_ctx, TLS1_2_VERSION) != 1) {
        SSL_CTX_free(ssl_ctx);
        return make_ssl_error("Unable to enforce TLS minimum version");
    }
    cwist_https_apply_base_tls_defaults(ssl_ctx);

    if (!cwist_tls_apply_pqc_config(pqc_enabled, pqc_groups, ssl_ctx)) {
        SSL_CTX_free(ssl_ctx);
        return make_ssl_error("PQC layer configuration failed");
    }

    if (enable_http2) {
        err = cwist_https_apply_http2_tls_profile(ssl_ctx);
        if (!cwist_error_is_ok(&err)) {
            SSL_CTX_free(ssl_ctx);
            return err;
        }
    }

    // Load Cert and Key
    if (SSL_CTX_use_certificate_chain_file(ssl_ctx, cert_path) <= 0) {
        SSL_CTX_free(ssl_ctx);
        return make_ssl_error("Unable to load certificate");
    }

    if (cwist_tls_autoload_intermediates(ssl_ctx) < 0) {
        SSL_CTX_free(ssl_ctx);
        return make_ssl_error("Unable to complete certificate chain");
    }

    if (SSL_CTX_use_PrivateKey_file(ssl_ctx, key_path, SSL_FILETYPE_PEM) <= 0) {
        SSL_CTX_free(ssl_ctx);
        return make_ssl_error("Unable to load private key");
    }

    // Verify key matches cert
    if (!SSL_CTX_check_private_key(ssl_ctx)) {
        SSL_CTX_free(ssl_ctx);
        return make_ssl_error("Private key does not match certificate");
    }

    /* mbedTLS evaluates the callback immediately. BoringSSL keeps it for
     * later handshakes. Bind both to this SSL_CTX's protocol selection. */
    static const bool http2[] = {false, true};
    SSL_CTX_set_alpn_select_cb(ssl_ctx, cwist_https_alpn_select_cb, (void *)&http2[enable_http2]);

    *out = ssl_ctx;
    err.error.err_i16 = 0;
    return err;
}

static void cwist_https_attach_ticket_key(SSL_CTX *ssl_ctx, cwist_https_context *ctx,
                                          bool create_if_missing) {
    if (ctx->ticket_key && g_ticket_key_ex_data_idx >= 0) {
        SSL_CTX_set_ex_data(ssl_ctx, g_ticket_key_ex_data_idx, ctx->ticket_key);
#ifdef CWIST_TLS_MBEDTLS
        cwist_tls_ticket_ring *ring = (cwist_tls_ticket_ring *)ctx->ticket_key;
        pthread_rwlock_rdlock(&ring->lock);
        SSL_CTX_set_tlsext_ticket_key_cb(ssl_ctx, cwist_tls_ticket_key_cb);
        pthread_rwlock_unlock(&ring->lock);
#else
        SSL_CTX_set_tlsext_ticket_key_cb(ssl_ctx, cwist_tls_ticket_key_cb);
#endif
    } else if (create_if_missing && !ctx->ticket_key) {
        /* No shared key was ever armed: do it now so the reloaded context
         * matches a fresh one. */
        cwist_tls_setup_shared_ticket_key(ssl_ctx, &ctx->ticket_key);
    }
}

cwist_error_t cwist_https_init_context_with_options(cwist_https_context **ctx,
                                                    const char *cert_path, const char *key_path,
                                                    const cwist_https_options *options,
                                                    cwist_app *app) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    bool enable_http3 = options && options->enable_http3;
    bool enable_http2 = options && (options->enable_http2 || enable_http3);

    if (!ctx || !cert_path || !key_path) {
        err.error.err_i16 = -1;
        return err;
    }

    bool pqc_enabled = false;
    const char *pqc_groups = NULL;
    cwist_tls_get_pqc_config(app, &pqc_enabled, &pqc_groups);

    SSL_CTX *ssl_ctx = NULL;
    err = cwist_https_build_ssl_ctx(&ssl_ctx, cert_path, key_path, options, pqc_enabled,
                                    pqc_groups);
    if (!cwist_error_is_ok(&err)) {
        return err;
    }

    cwist_https_context_ext *ext =
        (cwist_https_context_ext *)cwist_alloc(sizeof(cwist_https_context_ext));
    if (!ext) {
        SSL_CTX_free(ssl_ctx);
        err.error.err_i16 = -1;
        return err;
    }
    memset(ext, 0, sizeof(*ext));
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(ext);
    ext->cert_path = cwist_https_dup_owned(cert_path);
    ext->key_path = cwist_https_dup_owned(key_path);
    ext->pqc_layer_enabled = pqc_enabled;
    ext->pqc_groups = cwist_https_dup_owned(pqc_groups);
    if (!ext->cert_path || !ext->key_path || (pqc_groups && !ext->pqc_groups)) {
        cwist_free(ext->cert_path);
        cwist_free(ext->key_path);
        cwist_free(ext->pqc_groups);
        cwist_free(ext);
        SSL_CTX_free(ssl_ctx);
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }
    ext->magic = CWIST_HTTPS_CTX_EXT_MAGIC;
    ext->pub.ctx = ssl_ctx;
    ext->pub.http2_enabled = enable_http2;
    ext->pub.http3_enabled = enable_http3;
    ext->pub.ticket_key = NULL;
    pthread_rwlock_init(&ext->pub.ctx_lock, NULL);

    /* Pre-fork shared ticket key ring so every forked worker can resume tickets
     * issued by any other worker and share rotations. Must run before fork. */
    cwist_tls_setup_shared_ticket_key(ssl_ctx, &ext->pub.ticket_key);

    /* Always install the SNI callback once at context build time so
     * cwist_https_add_sni_cert() never mutates a live SSL_CTX. When no SNI
     * entries are registered, cwist_https_sni_cb() returns SSL_TLSEXT_ERR_NOACK. */
    SSL_CTX_set_tlsext_servername_callback(ssl_ctx, cwist_https_sni_cb);
    SSL_CTX_set_tlsext_servername_arg(ssl_ctx, ext);

    *ctx = &ext->pub;
    err.error.err_i16 = 0; // Success
    return err;
}

/**
 * @brief Swap in a new certificate chain and key without dropping connections.
 * @param ctx Live HTTPS context whose SSL_CTX is replaced.
 * @param cert_path Path to the new PEM certificate chain.
 * @param key_path Path to the new PEM private key.
 * @param app Application context for the PQC layer (may be NULL).
 * @return Tagged CWIST error describing success or failure. On failure the
 *         previous certificate keeps serving.
 *
 * The new SSL_CTX is fully built and validated before the swap. Connections
 * established (or handshaking) on the old SSL_CTX keep it alive through
 * BoringSSL's reference counting and finish on the old certificate; new
 * handshakes use the new one. The shared session-ticket key ring, SNI
 * callback, mTLS client CA, OCSP stapled response, and ECH keys are carried
 * over.
 */
static pthread_mutex_t g_https_reload_lock = PTHREAD_MUTEX_INITIALIZER;

cwist_error_t cwist_https_reload_context(cwist_https_context *ctx, const char *cert_path,
                                         const char *key_path, cwist_app *app) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!ctx || !cert_path || !key_path) {
        err.error.err_i16 = -1;
        return err;
    }

    pthread_mutex_lock(&g_https_reload_lock);

    bool pqc_enabled = false;
    const char *pqc_groups = NULL;
    cwist_tls_get_pqc_config(app, &pqc_enabled, &pqc_groups);

    cwist_https_options options = {.enable_http2 = ctx->http2_enabled,
                                   .enable_http3 = ctx->http3_enabled};
    SSL_CTX *new_ctx = NULL;
    err = cwist_https_build_ssl_ctx(&new_ctx, cert_path, key_path, &options, pqc_enabled,
                                    pqc_groups);
    if (!cwist_error_is_ok(&err)) {
        pthread_mutex_unlock(&g_https_reload_lock);
        return err;
    }

    char *new_cert_path = cwist_https_dup_owned(cert_path);
    char *new_key_path = cwist_https_dup_owned(key_path);
    char *new_pqc_groups = cwist_https_dup_owned(pqc_groups);
    if (!new_cert_path || !new_key_path || (pqc_groups && !new_pqc_groups)) {
        cwist_free(new_cert_path);
        cwist_free(new_key_path);
        cwist_free(new_pqc_groups);
        SSL_CTX_free(new_ctx);
        pthread_mutex_unlock(&g_https_reload_lock);
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }

    /* Carry the shared STEK ring over: the wrapper owns it and outlives every
     * SSL_CTX it is installed on (it is freed only by
     * cwist_https_destroy_context(), after the pool is drained). The once
     * gate runs here because the reloading thread may not be the one that
     * created the context. */
    pthread_once(&g_ticket_key_ex_data_once, cwist_tls_ticket_key_ex_data_init);
    pthread_rwlock_wrlock(&ctx->ctx_lock);
    cwist_https_attach_ticket_key(new_ctx, ctx, true);

    cwist_https_context_ext *ext = cwist_https_ext(ctx);
    char *old_cert_path = NULL;
    char *old_key_path = NULL;
    char *old_pqc_groups = NULL;
    if (ext) {
        SSL_CTX_set_tlsext_servername_callback(new_ctx, cwist_https_sni_cb);
        SSL_CTX_set_tlsext_servername_arg(new_ctx, ext);
        if (ext->client_verify_enabled && ext->client_ca_file) {
            cwist_error_t ca_err = cwist_https_apply_client_ca_to_ssl_ctx(
                new_ctx, ext->client_ca_file, ext->require_client_cert);
            if (!cwist_error_is_ok(&ca_err)) {
                pthread_rwlock_unlock(&ctx->ctx_lock);
                pthread_mutex_unlock(&g_https_reload_lock);
                cwist_free(new_cert_path);
                cwist_free(new_key_path);
                cwist_free(new_pqc_groups);
                SSL_CTX_free(new_ctx);
                return ca_err;
            }
        }
#ifndef CWIST_TLS_MBEDTLS
        if (ext->ocsp_der && ext->ocsp_len > 0) {
            (void)SSL_CTX_set_ocsp_response(new_ctx, ext->ocsp_der, ext->ocsp_len);
        }
#endif
#if defined(OPENSSL_IS_BORINGSSL) && !defined(CWIST_TLS_MBEDTLS)
        /* Clients that hold the published ECHConfig fail the handshake against
         * a context without its keys, so keep serving the old one instead. */
        if (ext->ech_keys && SSL_CTX_set1_ech_keys(new_ctx, ext->ech_keys) != 1) {
            pthread_rwlock_unlock(&ctx->ctx_lock);
            pthread_mutex_unlock(&g_https_reload_lock);
            cwist_free(new_cert_path);
            cwist_free(new_key_path);
            cwist_free(new_pqc_groups);
            SSL_CTX_free(new_ctx);
            return make_ssl_error("Unable to carry over ECH keys");
        }
#endif
        old_cert_path = ext->cert_path;
        old_key_path = ext->key_path;
        old_pqc_groups = ext->pqc_groups;
        ext->cert_path = new_cert_path;
        ext->key_path = new_key_path;
        ext->pqc_layer_enabled = pqc_enabled;
        ext->pqc_groups = new_pqc_groups;
    } else {
        cwist_free(new_cert_path);
        cwist_free(new_key_path);
        cwist_free(new_pqc_groups);
    }

    SSL_CTX *old_ctx = ctx->ctx;
    ctx->ctx = new_ctx;
    pthread_rwlock_unlock(&ctx->ctx_lock);
    pthread_mutex_unlock(&g_https_reload_lock);

    cwist_free(old_cert_path);
    cwist_free(old_key_path);
    cwist_free(old_pqc_groups);
    /* Drops only the listener's reference; in-flight handshakes and
     * established connections hold their own. */
    if (old_ctx) SSL_CTX_free(old_ctx);

    err.error.err_i16 = 0;
    return err;
}

cwist_error_t cwist_https_add_sni_cert(cwist_https_context *ctx, const char *hostname,
                                       const char *cert_path, const char *key_path) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    cwist_https_context_ext *ext = cwist_https_ext(ctx);
    if (!ext || !hostname || !*hostname || !cert_path || !*cert_path || !key_path || !*key_path) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    size_t hlen = strlen(hostname);
    if (hlen > 255) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    pthread_mutex_lock(&g_https_reload_lock);

    cwist_https_options options = {0};
    bool pqc_enabled = false;
    char *pqc_groups = NULL;
    pthread_rwlock_rdlock(&ctx->ctx_lock);
    options.enable_http2 = ctx->http2_enabled;
    options.enable_http3 = ctx->http3_enabled;
    pqc_enabled = ext->pqc_layer_enabled;
    pqc_groups = cwist_https_dup_owned(ext->pqc_groups);
    if (ext->pqc_groups && !pqc_groups) {
        pthread_rwlock_unlock(&ctx->ctx_lock);
        pthread_mutex_unlock(&g_https_reload_lock);
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }
    pthread_rwlock_unlock(&ctx->ctx_lock);

    SSL_CTX *sni_ssl_ctx = NULL;
    err = cwist_https_build_ssl_ctx(&sni_ssl_ctx, cert_path, key_path, &options, pqc_enabled,
                                    pqc_groups);
    cwist_free(pqc_groups);
    if (!cwist_error_is_ok(&err)) {
        pthread_mutex_unlock(&g_https_reload_lock);
        return err;
    }

    char *norm_host = (char *)cwist_alloc(hlen + 1);
    char *cert_copy = cwist_https_dup_owned(cert_path);
    char *key_copy = cwist_https_dup_owned(key_path);
    if (!norm_host || !cert_copy || !key_copy) {
        cwist_free(norm_host);
        cwist_free(cert_copy);
        cwist_free(key_copy);
        SSL_CTX_free(sni_ssl_ctx);
        pthread_mutex_unlock(&g_https_reload_lock);
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(norm_host);
    for (size_t i = 0; i < hlen; i++) {
        unsigned char c = (unsigned char)hostname[i];
        norm_host[i] = (char)((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c);
    }
    norm_host[hlen] = '\0';

    pthread_once(&g_ticket_key_ex_data_once, cwist_tls_ticket_key_ex_data_init);

    SSL_CTX *old_sni_ctx = NULL;
    char *old_sni_cert = NULL;
    char *old_sni_key = NULL;
    pthread_rwlock_wrlock(&ctx->ctx_lock);

    cwist_https_attach_ticket_key(sni_ssl_ctx, ctx, false);

    if (ext->client_verify_enabled && ext->client_ca_file) {
        cwist_error_t ca_err = cwist_https_apply_client_ca_to_ssl_ctx(
            sni_ssl_ctx, ext->client_ca_file, ext->require_client_cert);
        if (!cwist_error_is_ok(&ca_err)) {
            pthread_rwlock_unlock(&ctx->ctx_lock);
            pthread_mutex_unlock(&g_https_reload_lock);
            cwist_free(norm_host);
            cwist_free(cert_copy);
            cwist_free(key_copy);
            SSL_CTX_free(sni_ssl_ctx);
            return ca_err;
        }
    }

    /* Replace existing entry if hostname already registered, else prepend. */
    cwist_https_sni_entry *existing = NULL;
    for (cwist_https_sni_entry *e = ext->sni_head; e; e = e->next) {
        if (e->hostname && strcmp(e->hostname, norm_host) == 0) {
            existing = e;
            break;
        }
    }
    if (existing) {
        old_sni_ctx = existing->ssl_ctx;
        old_sni_cert = existing->cert_path;
        old_sni_key = existing->key_path;
        existing->ssl_ctx = sni_ssl_ctx;
        existing->cert_path = cert_copy;
        existing->key_path = key_copy;
        cwist_free(norm_host);
    } else {
        cwist_https_sni_entry *entry =
            (cwist_https_sni_entry *)cwist_alloc(sizeof(cwist_https_sni_entry));
        if (!entry) {
            pthread_rwlock_unlock(&ctx->ctx_lock);
            pthread_mutex_unlock(&g_https_reload_lock);
            cwist_free(norm_host);
            cwist_free(cert_copy);
            cwist_free(key_copy);
            SSL_CTX_free(sni_ssl_ctx);
            err.error.err_i16 = CWIST_ERROR_NOMEM;
            return err;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(entry);
        entry->hostname = norm_host;
        entry->cert_path = cert_copy;
        entry->key_path = key_copy;
        entry->ssl_ctx = sni_ssl_ctx;
        entry->next = ext->sni_head;
        ext->sni_head = entry;
    }

    /* The SNI callback is already installed on ctx->ctx at build/reload time,
     * so we never mutate the live SSL_CTX here. */
    pthread_rwlock_unlock(&ctx->ctx_lock);
    pthread_mutex_unlock(&g_https_reload_lock);

    cwist_free(old_sni_cert);
    cwist_free(old_sni_key);
    if (old_sni_ctx) SSL_CTX_free(old_sni_ctx);
    err.error.err_i16 = 0;
    return err;
}

typedef struct cwist_https_sni_rebuild {
    cwist_https_sni_entry *entry;
    char *cert_path;
    char *key_path;
    SSL_CTX *new_ctx;
    SSL_CTX *old_ctx;
} cwist_https_sni_rebuild;

typedef struct cwist_https_profile {
    const char *cert_path;
    const char *key_path;
    cwist_https_options options;
    bool pqc_enabled;
    const char *pqc_groups;
} cwist_https_profile;

/* Replace either the application profile or the client CA. Both operations
 * must validate the main and every SNI context before publishing any of them. */
static cwist_error_t cwist_https_rebuild(cwist_https_context *ctx,
                                         const cwist_https_profile *profile, const char *ca_file,
                                         bool require_client_cert) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    cwist_https_context_ext *ext = cwist_https_ext(ctx);
    if (!ext || (profile ? (!profile->cert_path || !profile->key_path) : (!ca_file || !*ca_file))) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    char *ca_copy = cwist_https_dup_owned(ca_file);
    if (ca_file && !ca_copy) {
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }

    pthread_mutex_lock(&g_https_reload_lock);

    /* Snapshot main and SNI rebuild inputs under the read lock so file I/O and
     * SSL_CTX construction never stall in-flight handshakes. */
    char *main_cert = NULL;
    char *main_key = NULL;
    bool pqc_enabled = false;
    char *pqc_groups = NULL;
    cwist_https_options options = {0};
    cwist_https_sni_rebuild *sni_rebuilds = NULL;
    size_t sni_count = 0;
    SSL_CTX *new_main_ctx = NULL;
    SSL_CTX *old_main_ctx = NULL;
    char *old_ca = NULL;

    pthread_rwlock_rdlock(&ctx->ctx_lock);
    if (!ctx->ctx || !ext->cert_path || !ext->key_path ||
        (profile && ext->client_verify_enabled && !ext->client_ca_file)) {
        pthread_rwlock_unlock(&ctx->ctx_lock);
        err.error.err_i16 = CWIST_FAILURE;
        goto fail;
    }
    const char *client_ca = ca_copy;
    const char *groups = ext->pqc_groups;
    if (profile) {
        /* The reload mutex keeps the installed CA path alive for this build. */
        client_ca = ext->client_verify_enabled ? ext->client_ca_file : NULL;
        require_client_cert = ext->require_client_cert;
        options = profile->options;
        pqc_enabled = profile->pqc_enabled;
        groups = profile->pqc_groups;
    } else {
        options.enable_http2 = ctx->http2_enabled;
        options.enable_http3 = ctx->http3_enabled;
        pqc_enabled = ext->pqc_layer_enabled;
    }
    main_cert = cwist_https_dup_owned(profile ? profile->cert_path : ext->cert_path);
    main_key = cwist_https_dup_owned(profile ? profile->key_path : ext->key_path);
    pqc_groups = cwist_https_dup_owned(groups);
    if (!main_cert || !main_key || (groups && !pqc_groups)) {
        pthread_rwlock_unlock(&ctx->ctx_lock);
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        goto fail;
    }
    for (cwist_https_sni_entry *e = ext->sni_head; e; e = e->next) {
        sni_count++;
    }
    if (sni_count > 0) {
        sni_rebuilds =
            (cwist_https_sni_rebuild *)cwist_alloc(sni_count * sizeof(cwist_https_sni_rebuild));
        if (!sni_rebuilds) {
            pthread_rwlock_unlock(&ctx->ctx_lock);
            err.error.err_i16 = CWIST_ERROR_NOMEM;
            goto fail;
        }
        memset(sni_rebuilds, 0, sni_count * sizeof(cwist_https_sni_rebuild));
        size_t i = 0;
        for (cwist_https_sni_entry *e = ext->sni_head; e; e = e->next, i++) {
            sni_rebuilds[i].entry = e;
            if (!e->cert_path || !e->key_path) {
                pthread_rwlock_unlock(&ctx->ctx_lock);
                err.error.err_i16 = CWIST_FAILURE;
                goto fail;
            }
            sni_rebuilds[i].cert_path = cwist_strdup(e->cert_path);
            sni_rebuilds[i].key_path = cwist_strdup(e->key_path);
            if (!sni_rebuilds[i].cert_path || !sni_rebuilds[i].key_path) {
                pthread_rwlock_unlock(&ctx->ctx_lock);
                err.error.err_i16 = CWIST_ERROR_NOMEM;
                goto fail;
            }
        }
    }
    pthread_rwlock_unlock(&ctx->ctx_lock);

    /* Rebuild from scratch so CA rotation replaces the previous trust store
     * instead of appending to it with SSL_CTX_load_verify_locations(). */
    err = cwist_https_build_ssl_ctx(&new_main_ctx, main_cert, main_key, &options, pqc_enabled,
                                    pqc_groups);
    if (!cwist_error_is_ok(&err)) {
        goto fail;
    }
    if (client_ca) {
        err = cwist_https_apply_client_ca_to_ssl_ctx(new_main_ctx, client_ca, require_client_cert);
        if (!cwist_error_is_ok(&err)) goto fail;
    }
    pthread_once(&g_ticket_key_ex_data_once, cwist_tls_ticket_key_ex_data_init);
    SSL_CTX_set_tlsext_servername_callback(new_main_ctx, cwist_https_sni_cb);
    SSL_CTX_set_tlsext_servername_arg(new_main_ctx, ext);

    /* Build and validate every SNI replacement SSL_CTX before swapping any
     * pointer so a failure on any SNI entry leaves all live contexts intact. */
    for (size_t i = 0; i < sni_count; i++) {
        SSL_CTX *sni_ctx = NULL;
        err = cwist_https_build_ssl_ctx(&sni_ctx, sni_rebuilds[i].cert_path,
                                        sni_rebuilds[i].key_path, &options, pqc_enabled,
                                        pqc_groups);
        if (!cwist_error_is_ok(&err)) {
            goto fail;
        }
        if (client_ca) {
            err = cwist_https_apply_client_ca_to_ssl_ctx(sni_ctx, client_ca, require_client_cert);
            if (!cwist_error_is_ok(&err)) {
                SSL_CTX_free(sni_ctx);
                goto fail;
            }
        }
        sni_rebuilds[i].new_ctx = sni_ctx;
    }

    /* Carry over live OCSP, ECH, and ticket ring state, then atomically swap
     * main and all SNI SSL_CTX pointers together under the write lock. */
    pthread_rwlock_wrlock(&ctx->ctx_lock);
    if (!ctx->ctx) {
        pthread_rwlock_unlock(&ctx->ctx_lock);
        err.error.err_i16 = CWIST_FAILURE;
        goto fail;
    }
#ifndef CWIST_TLS_MBEDTLS
    if (ext->ocsp_der && ext->ocsp_len > 0) {
        if (SSL_CTX_set_ocsp_response(new_main_ctx, ext->ocsp_der, ext->ocsp_len) != 1) {
            pthread_rwlock_unlock(&ctx->ctx_lock);
            err = make_ssl_error("Unable to carry over OCSP stapling response");
            goto fail;
        }
    }
#endif
#if defined(OPENSSL_IS_BORINGSSL) && !defined(CWIST_TLS_MBEDTLS)
    if (ext->ech_keys && SSL_CTX_set1_ech_keys(new_main_ctx, ext->ech_keys) != 1) {
        pthread_rwlock_unlock(&ctx->ctx_lock);
        err = make_ssl_error("Unable to carry over ECH keys");
        goto fail;
    }
#endif
    cwist_https_attach_ticket_key(new_main_ctx, ctx, true);
    for (size_t i = 0; i < sni_count; i++) {
        cwist_https_attach_ticket_key(sni_rebuilds[i].new_ctx, ctx, false);
    }

    old_main_ctx = ctx->ctx;
    ctx->ctx = new_main_ctx;
    new_main_ctx = NULL;
    for (size_t i = 0; i < sni_count; i++) {
        sni_rebuilds[i].old_ctx = sni_rebuilds[i].entry->ssl_ctx;
        sni_rebuilds[i].entry->ssl_ctx = sni_rebuilds[i].new_ctx;
        sni_rebuilds[i].new_ctx = NULL;
    }
    if (profile) {
        /* Keep the wrapper, callback arguments, ticket ring and CA policy.
         * Release the replaced strings with the other old state below. */
        char *old_cert = ext->cert_path;
        char *old_key = ext->key_path;
        char *old_groups = ext->pqc_groups;
        ext->cert_path = main_cert;
        ext->key_path = main_key;
        ext->pqc_groups = pqc_groups;
        ext->pqc_layer_enabled = pqc_enabled;
        main_cert = old_cert;
        main_key = old_key;
        pqc_groups = old_groups;
        ctx->http2_enabled = options.enable_http2 || options.enable_http3;
        ctx->http3_enabled = options.enable_http3;
    } else {
        old_ca = ext->client_ca_file;
        ext->client_ca_file = ca_copy;
        ext->require_client_cert = require_client_cert;
        ext->client_verify_enabled = true;
    }
    pthread_rwlock_unlock(&ctx->ctx_lock);
    pthread_mutex_unlock(&g_https_reload_lock);

    /* Free superseded SSL_CTX references and temporary buffers only after
     * releasing locks; in-flight handshakes hold their own SSL_CTX refs. */
    cwist_free(old_ca);
    if (old_main_ctx) SSL_CTX_free(old_main_ctx);
    for (size_t i = 0; i < sni_count; i++) {
        if (sni_rebuilds[i].old_ctx) SSL_CTX_free(sni_rebuilds[i].old_ctx);
        cwist_free(sni_rebuilds[i].cert_path);
        cwist_free(sni_rebuilds[i].key_path);
    }
    cwist_free(sni_rebuilds);
    cwist_free(main_cert);
    cwist_free(main_key);
    cwist_free(pqc_groups);

    err.error.err_i16 = 0;
    return err;

fail:
    pthread_mutex_unlock(&g_https_reload_lock);
    if (new_main_ctx) SSL_CTX_free(new_main_ctx);
    if (sni_rebuilds) {
        for (size_t i = 0; i < sni_count; i++) {
            if (sni_rebuilds[i].new_ctx) SSL_CTX_free(sni_rebuilds[i].new_ctx);
            cwist_free(sni_rebuilds[i].cert_path);
            cwist_free(sni_rebuilds[i].key_path);
        }
        cwist_free(sni_rebuilds);
    }
    cwist_free(main_cert);
    cwist_free(main_key);
    cwist_free(pqc_groups);
    cwist_free(ca_copy);
    return err;
}

cwist_error_t cwist_https_set_client_ca(cwist_https_context *ctx, const char *ca_file,
                                        bool require_client_cert) {
    return cwist_https_rebuild(ctx, NULL, ca_file, require_client_cert);
}

cwist_error_t cwist_https_reconfigure_context(cwist_https_context *ctx, const char *cert_path,
                                              const char *key_path, cwist_https_options options,
                                              const cwist_app *app) {
    cwist_https_profile profile = {
        .cert_path = cert_path, .key_path = key_path, .options = options};
    cwist_tls_get_pqc_config(app, &profile.pqc_enabled, &profile.pqc_groups);
    return cwist_https_rebuild(ctx, &profile, NULL, false);
}

cwist_error_t cwist_https_set_ocsp_response(cwist_https_context *ctx, const uint8_t *der,
                                            size_t len) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    cwist_https_context_ext *ext = cwist_https_ext(ctx);
    if (!ext || (!der && len > 0) || (der && len == 0)) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
#ifdef CWIST_TLS_MBEDTLS
    /* mbedTLS backend does not support server-side OCSP stapling: fail closed. */
    (void)der;
    (void)len;
    err.error.err_i16 = CWIST_FAILURE;
    return err;
#else
    uint8_t *copy = NULL;
    if (len > 0) {
        copy = (uint8_t *)cwist_alloc(len);
        if (!copy) {
            err.error.err_i16 = CWIST_ERROR_NOMEM;
            return err;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);
        memcpy(copy, der, len);
    }

    pthread_rwlock_wrlock(&ctx->ctx_lock);
    if (!ctx->ctx) {
        pthread_rwlock_unlock(&ctx->ctx_lock);
        cwist_free(copy);
        err.error.err_i16 = CWIST_FAILURE;
        return err;
    }
    if (SSL_CTX_set_ocsp_response(ctx->ctx, copy, len) != 1) {
        pthread_rwlock_unlock(&ctx->ctx_lock);
        cwist_free(copy);
        return make_ssl_error("Unable to set OCSP stapling response");
    }
    uint8_t *old_der = ext->ocsp_der;
    ext->ocsp_der = copy;
    ext->ocsp_len = len;
    pthread_rwlock_unlock(&ctx->ctx_lock);

    cwist_free(old_der);
    err.error.err_i16 = 0;
    return err;
#endif
}

#if defined(OPENSSL_IS_BORINGSSL) && !defined(CWIST_TLS_MBEDTLS)
bool cwist_https_set_ech_keys(cwist_https_context *ctx, SSL_ECH_KEYS *keys) {
    cwist_https_context_ext *ext = cwist_https_ext(ctx);
    if (!ext || !keys) return false;

    pthread_rwlock_wrlock(&ctx->ctx_lock);
    if (!ctx->ctx || SSL_CTX_set1_ech_keys(ctx->ctx, keys) != 1) {
        pthread_rwlock_unlock(&ctx->ctx_lock);
        return false;
    }
    SSL_ECH_KEYS *old_keys = ext->ech_keys;
    SSL_ECH_KEYS_up_ref(keys);
    ext->ech_keys = keys;
    pthread_rwlock_unlock(&ctx->ctx_lock);

    SSL_ECH_KEYS_free(old_keys);
    return true;
}
#endif

cwist_error_t cwist_https_set_ticket_rotation_sec(cwist_https_context *ctx,
                                                  uint64_t interval_sec) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!ctx || !ctx->ticket_key) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    cwist_tls_ticket_ring *ring = (cwist_tls_ticket_ring *)ctx->ticket_key;
    pthread_rwlock_wrlock(&ring->lock);
    ring->rotation_interval_sec = interval_sec;
    pthread_rwlock_unlock(&ring->lock);
    err.error.err_i16 = 0;
    return err;
}

cwist_error_t cwist_https_rotate_ticket_key(cwist_https_context *ctx) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!ctx || !ctx->ticket_key) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    cwist_tls_ticket_ring *ring = (cwist_tls_ticket_ring *)ctx->ticket_key;
    pthread_rwlock_wrlock(&ring->lock);
    bool ok = cwist_tls_ticket_ring_rotate_locked(ring, cwist_https_now_ms());
#ifdef CWIST_TLS_MBEDTLS
    unsigned char new_name[16];
    unsigned char new_aes[32];
    uint64_t new_gen = 0;
    if (ok) {
        memcpy(new_name, ring->keys[0].name, sizeof(new_name));
        memcpy(new_aes, ring->keys[0].aes_key, sizeof(new_aes));
        new_gen = ring->generation;
    }
#endif
    pthread_rwlock_unlock(&ring->lock);

    if (!ok) {
        err.error.err_i16 = CWIST_FAILURE;
        return err;
    }
#ifdef CWIST_TLS_MBEDTLS
    extern void cwist_mtls_ticket_rotate_key(SSL_CTX *ssl_ctx, const unsigned char name[16],
                                             const unsigned char aes_key[32], uint64_t generation);
    pthread_rwlock_rdlock(&ctx->ctx_lock);
    if (ctx->ctx) {
        cwist_mtls_ticket_rotate_key(ctx->ctx, new_name, new_aes, new_gen);
    }
    cwist_https_context_ext *ext = cwist_https_ext(ctx);
    if (ext) {
        for (cwist_https_sni_entry *e = ext->sni_head; e; e = e->next) {
            if (e->ssl_ctx) cwist_mtls_ticket_rotate_key(e->ssl_ctx, new_name, new_aes, new_gen);
        }
    }
    pthread_rwlock_unlock(&ctx->ctx_lock);
    OPENSSL_cleanse(new_name, sizeof(new_name));
    OPENSSL_cleanse(new_aes, sizeof(new_aes));
#endif
    err.error.err_i16 = 0;
    return err;
}

/**
 * @brief Free an HTTPS context and release its OpenSSL resources.
 * @param ctx Context to destroy.
 */
void cwist_https_destroy_context(cwist_https_context *ctx) {
    if (ctx) {
        cwist_https_context_ext *ext = cwist_https_ext(ctx);
        if (ext) {
            cwist_https_sni_entry *e = ext->sni_head;
            ext->sni_head = NULL;
            while (e) {
                cwist_https_sni_entry *next = e->next;
                if (e->ssl_ctx) SSL_CTX_free(e->ssl_ctx);
                cwist_free(e->hostname);
                cwist_free(e->cert_path);
                cwist_free(e->key_path);
                cwist_free(e);
                e = next;
            }
            cwist_free(ext->cert_path);
            ext->cert_path = NULL;
            cwist_free(ext->key_path);
            ext->key_path = NULL;
            cwist_free(ext->pqc_groups);
            ext->pqc_groups = NULL;
            cwist_free(ext->client_ca_file);
            ext->client_ca_file = NULL;
            cwist_free(ext->ocsp_der);
            ext->ocsp_der = NULL;
            ext->ocsp_len = 0;
#if defined(OPENSSL_IS_BORINGSSL) && !defined(CWIST_TLS_MBEDTLS)
            SSL_ECH_KEYS_free(ext->ech_keys);
            ext->ech_keys = NULL;
#endif
            ext->magic = 0;
        }
        if (ctx->ctx) {
            SSL_CTX_free(ctx->ctx);
        }
        pthread_rwlock_destroy(&ctx->ctx_lock);
        if (ctx->ticket_key) {
            cwist_tls_destroy_ticket_ring(ctx->ticket_key);
        }
        cwist_free(ctx);
        /* EVP_cleanup() intentionally not called: it is deprecated since
         * OpenSSL 1.1.0 and tears down global state other code may use. */
    }
}

/**
 * @brief Wrap an accepted TCP client socket in an OpenSSL connection object.
 * @param ctx HTTPS context holding the configured SSL_CTX.
 * @param client_fd Accepted TCP socket descriptor.
 * @param conn Output pointer that receives the allocated connection wrapper.
 * @return Tagged CWIST error describing success or failure.
 */
/* --- TLS observability counters ------------------------------------------
 * Owned here (not in the metrics registry) so the hot path never depends
 * on the sys/metrics layer; metrics.c mirrors them into the Prometheus
 * exposition on load/render, same pattern as
 * cwist_http_continuation_shed_count() in http.c. */
/* The counters sit in a shared anonymous mapping made when the library
 * loads, so forked workers add to one set and /metrics shows the same
 * totals whichever worker answers (#1672). */
struct https_tls_counters {
    _Atomic long handshakes_total;
    _Atomic long handshakes_resumed;
    _Atomic long handshakes_tls12;
    _Atomic long handshakes_tls13;
    _Atomic long ciphers_aes128_gcm;
    _Atomic long ciphers_aes256_gcm;
    _Atomic long ciphers_chacha20;
    _Atomic long ciphers_other;
    _Atomic long connections_active;
};
static struct https_tls_counters g_tls_ctr_local;
static struct https_tls_counters *g_tls_ctr = &g_tls_ctr_local;

__attribute__((constructor)) static void https_tls_counters_share(void) {
    void *shared = mmap(NULL, sizeof(struct https_tls_counters), PROT_READ | PROT_WRITE,
                        MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared != MAP_FAILED) g_tls_ctr = (struct https_tls_counters *)shared;
}

long cwist_https_tls_handshakes_total(void) {
    return atomic_load_explicit(&g_tls_ctr->handshakes_total, memory_order_relaxed);
}

long cwist_https_tls_handshakes_resumed_total(void) {
    return atomic_load_explicit(&g_tls_ctr->handshakes_resumed, memory_order_relaxed);
}

long cwist_https_tls_handshakes_tls12_total(void) {
    return atomic_load_explicit(&g_tls_ctr->handshakes_tls12, memory_order_relaxed);
}

long cwist_https_tls_handshakes_tls13_total(void) {
    return atomic_load_explicit(&g_tls_ctr->handshakes_tls13, memory_order_relaxed);
}

long cwist_https_tls_ciphers_aes128_gcm_total(void) {
    return atomic_load_explicit(&g_tls_ctr->ciphers_aes128_gcm, memory_order_relaxed);
}

long cwist_https_tls_ciphers_aes256_gcm_total(void) {
    return atomic_load_explicit(&g_tls_ctr->ciphers_aes256_gcm, memory_order_relaxed);
}

long cwist_https_tls_ciphers_chacha20_total(void) {
    return atomic_load_explicit(&g_tls_ctr->ciphers_chacha20, memory_order_relaxed);
}

long cwist_https_tls_ciphers_other_total(void) {
    return atomic_load_explicit(&g_tls_ctr->ciphers_other, memory_order_relaxed);
}

long cwist_https_tls_connections_active(void) {
    return atomic_load_explicit(&g_tls_ctr->connections_active, memory_order_relaxed);
}

/* Record a freshly established TLS session: version/cipher buckets and
 * resumption. Called from https_wrap_established only, which both the
 * in-worker handshake path (cwist_https_accept) and the shepherd's
 * pre-handshaked dispatch path funnel through. */
static void https_tls_record_handshake(SSL *ssl) {
    atomic_fetch_add_explicit(&g_tls_ctr->handshakes_total, 1, memory_order_relaxed);
    if (SSL_session_reused(ssl))
        atomic_fetch_add_explicit(&g_tls_ctr->handshakes_resumed, 1, memory_order_relaxed);

    switch (SSL_version(ssl)) {
        case TLS1_2_VERSION:
            atomic_fetch_add_explicit(&g_tls_ctr->handshakes_tls12, 1, memory_order_relaxed);
            break;
        case TLS1_3_VERSION:
            atomic_fetch_add_explicit(&g_tls_ctr->handshakes_tls13, 1, memory_order_relaxed);
            break;
        default: break;
    }

    const char *cipher = SSL_get_cipher_name(ssl);
    if (cipher) {
        if (strcmp(cipher, "TLS_AES_128_GCM_SHA256") == 0)
            atomic_fetch_add_explicit(&g_tls_ctr->ciphers_aes128_gcm, 1, memory_order_relaxed);
        else if (strcmp(cipher, "TLS_AES_256_GCM_SHA384") == 0)
            atomic_fetch_add_explicit(&g_tls_ctr->ciphers_aes256_gcm, 1, memory_order_relaxed);
        else if (strcmp(cipher, "TLS_CHACHA20_POLY1305_SHA256") == 0)
            atomic_fetch_add_explicit(&g_tls_ctr->ciphers_chacha20, 1, memory_order_relaxed);
        else
            atomic_fetch_add_explicit(&g_tls_ctr->ciphers_other, 1, memory_order_relaxed);
    }
}

/* Build the connection wrapper around an already-established TLS session.
 * Shared by the blocking cwist_https_accept path and the shepherd's
 * non-blocking dispatch path. */
static cwist_error_t https_wrap_established(cwist_https_context *ctx, int client_fd, SSL *ssl,
                                            cwist_https_connection **conn) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);

    *conn = (cwist_https_connection *)cwist_alloc(sizeof(cwist_https_connection));
    if (!*conn) {
        err.error.err_i16 = -1;
        return err;
    }

    memset(*conn, 0, sizeof(**conn));
    (*conn)->fd = client_fd;
    (*conn)->ssl = ssl;
#ifndef CWIST_TLS_MBEDTLS
    SSL_set_mode(ssl, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER | SSL_MODE_ENABLE_PARTIAL_WRITE);
#endif
    (*conn)->read_buf = cwist_alloc(CWIST_HTTP_READ_BUFFER_SIZE);
    if (!(*conn)->read_buf) {
        cwist_free(*conn);
        *conn = NULL;
        err.error.err_i16 = -1;
        return err;
    }
    (*conn)->buf_len = 0;
    (*conn)->read_buf[0] = '\0';
    (*conn)->negotiated_http2 = false;
    (*conn)->negotiated_protocol = CWIST_HTTPS_PROTOCOL_HTTP11;
    (*conn)->http3_enabled = ctx->http3_enabled;
    (*conn)->deferred = false;

    if (cwist_full_gc_enabled()) {
        /* *conn and its read_buf were just handed to the connection
         * registry's close_fn (below) as their sole eventual releaser.
         * They must NOT also sit on this thread's generic cwist_alloc
         * pending-sweep list: that list's own thread-exit destructor runs
         * independently of (and in unspecified order relative to) the
         * connection registry's destructor, so if it fired first it would
         * cwist_ebr_free() *conn out from under the registry's still-
         * pending entry -- the registry's sweep would then read a freed
         * conn->ssl. Disowning here hands sole ownership to the registry,
         * exactly the cross-list handoff cwist_gc_scope_disown() exists
         * for (see io_queue.c's job-handoff use of the same call). */
        cwist_gc_scope_disown(*conn);
        cwist_gc_scope_disown((*conn)->read_buf);
        /* Full-GC's safety net: if this connection is never explicitly
         * closed (worker crashes mid-request, an error path forgets), the
         * owning thread's exit -- or, failing that, process exit -- still
         * closes it instead of leaking the fd/TLS session. Normal explicit
         * close (cwist_https_close_connection) untracks first, so this is
         * a no-op on the common path. Registering here (rather than only
         * in cwist_https_accept) covers the shepherd's pre-handshaked
         * dispatch path too, which calls this function directly. */
        cwist_conn_registry_track(*conn, https_close_conn_cb);
    }

    const unsigned char *alpn = NULL;
    unsigned int alpn_len = 0;
    SSL_get0_alpn_selected(ssl, &alpn, &alpn_len);
    if (alpn && alpn_len == 2 && memcmp(alpn, "h2", 2) == 0) {
        (*conn)->negotiated_http2 = true;
        (*conn)->negotiated_protocol = CWIST_HTTPS_PROTOCOL_HTTP2;
    }
    /* h3 is QUIC-only and never negotiated over TCP TLS */

    /* The handshake's final client flight was just ACKed; stay in quickack
     * mode so the request that follows (held back by a Nagle-bound client)
     * is ACKed immediately and the connection does not stall one
     * delayed-ACK window before the request phase even starts. */
    cwist_tcp_quickack(client_fd);

    /* Both handshake paths funnel through here, so this is the single
     * choke point for TLS observability (issue #306). */
    https_tls_record_handshake(ssl);
    atomic_fetch_add_explicit(&g_tls_ctr->connections_active, 1, memory_order_relaxed);

    err.error.err_i16 = 0;
    return err;
}

/**
 * @brief cwist_conn_registry_track() callback adapter: the registry only
 *        knows `void (*)(void *)`. Points at the raw teardown
 *        (https_connection_teardown), NOT the public
 *        cwist_https_close_connection() -- see that raw helper's doc
 *        comment for why calling back into the registry from here would
 *        be a bug, not just redundant.
 */
static void https_close_conn_cb(void *handle) {
    https_connection_teardown((cwist_https_connection *)handle);
}

cwist_error_t cwist_https_accept(cwist_https_context *ctx, int client_fd,
                                 cwist_https_connection **conn) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);

    if (!ctx || client_fd < 0) {
        err.error.err_i16 = -1;
        return err;
    }

    /* Nagle off, like every other accept path (async_server.c and the
     * cleartext loops). Without it a handshake-sized write followed by a
     * small record (e.g. a permessage-deflate echo) sits until the peer's
     * delayed ACK fires: ~40 ms per back-to-back pair, which turns the
     * Autobahn section 12/13 message streams into a de facto timeout. */
    int nodelay = 1;
    (void)setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    SSL *ssl = cwist_https_ssl_new(ctx);
    if (!ssl) {
        return make_ssl_error("Failed to create SSL structure");
    }

    SSL_set_fd(ssl, client_fd);
    cwist_tcp_quickack(client_fd);

    /* Bound the whole handshake so a client dribbling bytes cannot pin a
     * pool worker forever. */
    uint64_t handshake_deadline = cwist_https_now_ms() + CWIST_HTTPS_HANDSHAKE_TIMEOUT_MS;
    int rc;
    while (ERR_clear_error(), (rc = SSL_accept(ssl)) <= 0) {
        /* Keep immediate ACKs armed: the kernel drops out of quickack mode
         * as the handshake segments flow, and the delayed ACK of the
         * client's Finished would hold a Nagle-bound request by ~40 ms. */
        cwist_tcp_quickack(client_fd);
        int ssl_err = SSL_get_error(ssl, rc);
        if (ssl_err == SSL_ERROR_WANT_READ || ssl_err == SSL_ERROR_WANT_WRITE) {
            uint64_t now = cwist_https_now_ms();
            if (now >= handshake_deadline) {
                cwist_error_t err_obj = make_ssl_error("SSL handshake timed out");
                SSL_free(ssl);
                return err_obj;
            }
            int wait_ms = CWIST_HTTP_TIMEOUT_MS;
            uint64_t remaining = handshake_deadline - now;
            if (remaining < (uint64_t)wait_ms) wait_ms = (int)remaining;
            if (cwist_ssl_wait(client_fd, ssl_err, wait_ms) != 0) {
                cwist_error_t err_obj = make_ssl_error("SSL handshake timed out or socket error");
                SSL_free(ssl);
                return err_obj;
            }
            continue;
        }
        cwist_error_t err_obj = make_ssl_error("SSL handshake failed");
        SSL_free(ssl);
        return err_obj;
    }

    cwist_error_t wrap_err = https_wrap_established(ctx, client_fd, ssl, conn);
    if (!cwist_error_is_ok(&wrap_err)) {
        SSL_free(ssl);
        return wrap_err;
    }
    return wrap_err;
}

/**
 * @brief Gracefully close an HTTPS connection and free its buffers.
 * @param conn HTTPS connection wrapper to close.
 */
bool cwist_https_connection_uses_http2(const cwist_https_connection *conn) {
    return conn && conn->negotiated_protocol == CWIST_HTTPS_PROTOCOL_HTTP2;
}

cwist_https_protocol cwist_https_connection_protocol(const cwist_https_connection *conn) {
    if (!conn) return CWIST_HTTPS_PROTOCOL_NONE;
    return conn->negotiated_protocol;
}

/**
 * @brief Raw teardown, no registry bookkeeping -- this is what the
 *        connection registry's sweep calls directly (it already owns
 *        removing the entry from its list as a batch, so re-entering
 *        cwist_conn_registry_untrack() from here would recreate a fresh
 *        thread-local pending list mid-destructor, since pthread clears
 *        the TLS association *before* invoking the destructor; that
 *        recursion is exactly what crashed the first version of this).
 *        cwist_https_close_connection() -- the public, explicit-close API
 *        -- calls this too, after its own untrack().
 */
static void https_connection_teardown(cwist_https_connection *conn) {
    if (conn) {
        /* Balances the increment at wrap time; teardown is the single exit
         * point for every established connection (public close and the
         * full-GC registry sweep alike). Cleartext h2c connections were
         * never counted. */
        if (conn->pool_ctx != &g_https_cleartext_ctx)
            atomic_fetch_sub_explicit(&g_tls_ctr->connections_active, 1, memory_order_relaxed);
        if (conn->proto_state && conn->proto_state_free) {
            conn->proto_state_free(conn->proto_state);
            conn->proto_state = NULL;
        }
        if (conn->ssl) {
            SSL_shutdown(conn->ssl);
            SSL_free(conn->ssl);
        }
        if (conn->fd >= 0) {
            /* close() on a socket with unread receive-queue data makes the
             * kernel answer with RST instead of a graceful FIN. TLS clients
             * routinely send their close_notify (or a pipelined next request)
             * that the request path never consumed, so under connection churn
             * nearly every teardown became an abortive close: the peer's
             * kernel flushes queued response bytes on the RST (the "read
             * error" burst load clients report) and the socket never settles
             * through TIME_WAIT normally. Drain whatever is pending before
             * closing; the socket is about to be destroyed anyway. */
            char drain[2048];
            ssize_t n;
            int guard = 16;
            while (guard-- > 0 && (n = recv(conn->fd, drain, sizeof(drain), MSG_DONTWAIT)) > 0) {
                /* discard */
            }
            (void)n;
            close(conn->fd);
        }
        cwist_free(conn->read_buf);
        cwist_free(conn);
    }
}

void cwist_https_close_connection(cwist_https_connection *conn) {
    if (conn && cwist_full_gc_enabled()) {
        cwist_conn_registry_untrack(conn);
    }
    https_connection_teardown(conn);
}

static ssize_t https_chunked_ssl_read(void *ctx, char *dst, size_t cap, int timeout_ms) {
    cwist_https_connection *conn = (cwist_https_connection *)ctx;
    for (;;) {
        if (SSL_pending(conn->ssl) == 0) {
            struct pollfd pfd = {.fd = conn->fd, .events = POLLIN};
            int pret = poll(&pfd, 1, timeout_ms);
            if (pret <= 0) {
                if (pret < 0 && errno == EINTR) continue;
                return -1;
            }
        }
        ERR_clear_error();
        int bytes = SSL_read(conn->ssl, dst, (int)cap);
        if (bytes > 0) return (ssize_t)bytes;
        int ssl_err = SSL_get_error(conn->ssl, bytes);
        if (ssl_err == SSL_ERROR_WANT_READ || ssl_err == SSL_ERROR_WANT_WRITE) {
            if (cwist_ssl_wait(conn->fd, ssl_err, timeout_ms) != 0) return -1;
            continue;
        }
        return -1;
    }
}

/* Header block end, found the way the request parser finds it: empty lines
 * before the request-line are skipped (RFC 9112 section 2.2), so the
 * receiver's framing and the parser's view of the request always agree.
 * The search resumes at @p scan_from; the skipped prefix only grows as
 * bytes arrive, so no earlier terminator can be missed. */
static const char *https_find_header_end(const char *buf, size_t len, size_t scan_from) {
    size_t start = 0;
    while (start + 1 < len && buf[start] == '\r' && buf[start + 1] == '\n') start += 2;
    if (scan_from > start) start = scan_from;
    if (start >= len) return NULL;
    return cwist_simd_find_crlfcrlf(buf + start, len - start);
}

static void https_send_continue(cwist_https_connection *conn);
static void https_send_parse_error(cwist_https_connection *conn, cwist_http_parse_error_t perr);

/* On NULL, *perr says whether the client is owed an error status
 * (CWIST_HTTP_PARSE_EOF: close quietly). */
static cwist_http_request *https_receive_request(cwist_https_connection *conn,
                                                 cwist_http_parse_error_t *perr) {
    *perr = CWIST_HTTP_PARSE_EOF;
    if (!conn->read_buf) {
        /* Released when the connection was parked (cwist_https_park()). */
        conn->read_buf = cwist_alloc(CWIST_HTTP_READ_BUFFER_SIZE);
        if (!conn->read_buf) return NULL;
        /* Same ownership as at wrap time: the conn's teardown frees it, so
         * it must not sit on this thread's full-GC sweep list. */
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(conn->read_buf);
        conn->buf_len = 0;
        conn->read_buf[0] = '\0';
    }

    size_t total_received = conn->buf_len;
    char *header_end = NULL;

    /* Total deadline for assembling the request headers. */
    uint64_t headers_deadline = cwist_https_now_ms() + CWIST_HTTP_HEADERS_TIMEOUT_MS;

    /* Rescanning from offset 0 on every read is O(n^2) over dribbled
     * headers; resume 3 bytes back so a terminator split across two reads
     * is still found. */
    size_t scan_from = 0;
    size_t lf_from = 0;
    bool deadline_grace_used = false;

    while (1) {
        header_end = (char *)https_find_header_end(conn->read_buf, total_received, scan_from);
        if (header_end) break;
        scan_from = total_received > 3 ? total_received - 3 : 0;

        /* A bare LF can never complete a CRLF header block: reject it now
         * instead of holding the worker until the buffer or the deadline
         * runs out. */
        for (; lf_from < total_received; lf_from++) {
            if (conn->read_buf[lf_from] == '\n' &&
                (lf_from == 0 || conn->read_buf[lf_from - 1] != '\r')) {
                *perr = CWIST_HTTP_PARSE_MALFORMED;
                return NULL;
            }
        }

        /* RFC 9112 section 3: 501 for a method longer than any
         * implemented, before the header limit is reached. */
        if (cwist_http_method_overlong(conn->read_buf, total_received)) {
            *perr = CWIST_HTTP_PARSE_METHOD_NOT_IMPLEMENTED;
            return NULL;
        }

        if (total_received >= CWIST_HTTP_READ_BUFFER_SIZE - 1) {
            *perr = cwist_http_overflow_error(conn->read_buf, total_received,
                                              CWIST_HTTP_READ_BUFFER_SIZE - 1);
            return NULL;
        }

        if (SSL_pending(conn->ssl) == 0) {
            uint64_t now = cwist_https_now_ms();
            if (now >= headers_deadline) {
                /* A request may have landed just as the idle deadline
                 * expired; dropping it here makes strict clients surface a
                 * network protocol error where lenient ones silently retry.
                 * Give the wire one non-blocking chance before closing.
                 * Bounded to a single retry so a dribbling peer cannot pin
                 * the worker past the deadline. */
                bool readable = false;
                if (!deadline_grace_used) {
                    deadline_grace_used = true;
                    struct pollfd gfd = {.fd = conn->fd, .events = POLLIN};
                    readable = (poll(&gfd, 1, 0) > 0 && (gfd.revents & POLLIN));
                }
                if (!readable) {
                    return NULL;
                }
            } else {
                int wait_ms = CWIST_HTTP_TIMEOUT_MS;
                uint64_t remaining = headers_deadline - now;
                if (remaining < (uint64_t)wait_ms) wait_ms = (int)remaining;

                struct pollfd pfd = {.fd = conn->fd, .events = POLLIN};
                int pret = poll(&pfd, 1, wait_ms);
                if (pret <= 0) {
                    return NULL;
                }
            }
        }

        ERR_clear_error();
        int bytes = SSL_read(conn->ssl, conn->read_buf + total_received,
                             (int)(CWIST_HTTP_READ_BUFFER_SIZE - 1 - total_received));
        if (bytes <= 0) {
            int ssl_err = SSL_get_error(conn->ssl, bytes);
            if (ssl_err == SSL_ERROR_WANT_READ || ssl_err == SSL_ERROR_WANT_WRITE) {
                uint64_t now = cwist_https_now_ms();
                if (now >= headers_deadline) return NULL;
                uint64_t remaining = headers_deadline - now;
                int wait_ms = remaining < (uint64_t)CWIST_HTTP_TIMEOUT_MS
                                  ? (int)remaining
                                  : CWIST_HTTP_TIMEOUT_MS;
                if (cwist_ssl_wait(conn->fd, ssl_err, wait_ms) != 0) return NULL;
                continue;
            }
            return NULL;
        }

        total_received += (size_t)bytes;
        conn->read_buf[total_received] = '\0';
    }

    /* Parse only this header block: body bytes and pipelined requests
     * after it are framed below and must not become req->body. */
    size_t header_len = (size_t)(header_end + 4 - conn->read_buf);
    cwist_http_request *req =
        cwist_http_parse_request_block(conn->read_buf, header_len, header_end, perr);
    if (!req) return NULL;
    *perr = CWIST_HTTP_PARSE_EOF;

    req->client_fd = conn->fd;
    req->https_conn = conn;

    size_t body_received = total_received - header_len;

    /* RFC 9110 section 10.1.1: the parser accepted Expect: 100-continue;
     * answer it before waiting for a body the client is holding back. */
    if (cwist_http_expect_continue_due(req, body_received)) https_send_continue(conn);

    if (req->content_length > 0) {
        if (req->content_length > CWIST_HTTP_MAX_BODY_SIZE) {
            cwist_http_request_destroy(req);
            *perr = CWIST_HTTP_PARSE_BODY_TOO_LARGE;
            return NULL;
        }

        char *body = cwist_alloc(req->content_length + 1);
        if (!body) {
            cwist_http_request_destroy(req);
            return NULL;
        }

        size_t to_copy = body_received < req->content_length ? body_received : req->content_length;
        memcpy(body, header_end + 4, to_copy);
        size_t current_body_len = to_copy;

        /* No total cap (slow 1 GiB uploads must keep working); abort only
         * when no bytes arrive for a cumulative idle span.  Any successful
         * read resets the idle clock. */
        uint64_t body_idle_start = cwist_https_now_ms();

        while (current_body_len < req->content_length) {
            if (SSL_pending(conn->ssl) == 0) {
                uint64_t now = cwist_https_now_ms();
                if (now - body_idle_start >= CWIST_HTTP_BODY_IDLE_TIMEOUT_MS) {
                    cwist_free(body);
                    cwist_http_request_destroy(req);
                    return NULL;
                }
                int wait_ms = CWIST_HTTP_TIMEOUT_MS;
                uint64_t idle_left = CWIST_HTTP_BODY_IDLE_TIMEOUT_MS - (now - body_idle_start);
                if (idle_left < (uint64_t)wait_ms) wait_ms = (int)idle_left;

                struct pollfd pfd = {.fd = conn->fd, .events = POLLIN};
                int pret = poll(&pfd, 1, wait_ms);
                if (pret <= 0) {
                    cwist_free(body);
                    cwist_http_request_destroy(req);
                    return NULL;
                }
            }

            ERR_clear_error();
            int bytes = SSL_read(conn->ssl, body + current_body_len,
                                 (int)(req->content_length - current_body_len));
            if (bytes <= 0) {
                int ssl_err = SSL_get_error(conn->ssl, bytes);
                if (ssl_err == SSL_ERROR_WANT_READ || ssl_err == SSL_ERROR_WANT_WRITE) {
                    uint64_t now = cwist_https_now_ms();
                    if (now - body_idle_start >= CWIST_HTTP_BODY_IDLE_TIMEOUT_MS) {
                        cwist_free(body);
                        cwist_http_request_destroy(req);
                        return NULL;
                    }
                    uint64_t idle_left = CWIST_HTTP_BODY_IDLE_TIMEOUT_MS - (now - body_idle_start);
                    int wait_ms = idle_left < (uint64_t)CWIST_HTTP_TIMEOUT_MS
                                      ? (int)idle_left
                                      : CWIST_HTTP_TIMEOUT_MS;
                    if (cwist_ssl_wait(conn->fd, ssl_err, wait_ms) != 0) {
                        cwist_free(body);
                        cwist_http_request_destroy(req);
                        return NULL;
                    }
                    continue;
                }
                cwist_free(body);
                cwist_http_request_destroy(req);
                return NULL;
            }
            current_body_len += (size_t)bytes;
            body_idle_start = cwist_https_now_ms();
        }
        body[req->content_length] = '\0';
        /* Adopt the filled buffer: one allocation, zero copies. */
        cwist_sstring_adopt_len(req->body, body, req->content_length);

        if (body_received > req->content_length) {
            size_t leftover_len = body_received - req->content_length;
            memmove(conn->read_buf, header_end + 4 + req->content_length, leftover_len);
            conn->buf_len = leftover_len;
        } else {
            conn->buf_len = 0;
        }
    } else if (req->te_chunked_seen) {
        if (body_received > 0) {
            memmove(conn->read_buf, header_end + 4, body_received);
        }
        conn->buf_len = body_received;
        conn->read_buf[conn->buf_len] = '\0';

        cwist_sstring *chunked = cwist_sstring_create();
        if (!chunked) {
            cwist_http_request_destroy(req);
            return NULL;
        }
        int chunk_rc = cwist_http_read_chunked_body_with(https_chunked_ssl_read, conn, conn->read_buf,
                                                         &conn->buf_len, CWIST_HTTP_READ_BUFFER_SIZE,
                                                         chunked);
        if (chunk_rc != 0) {
            cwist_sstring_destroy(chunked);
            cwist_http_request_destroy(req);
            *perr = chunk_rc == -2 ? CWIST_HTTP_PARSE_BODY_TOO_LARGE : CWIST_HTTP_PARSE_MALFORMED;
            return NULL;
        }
        char *chunked_data = chunked->data;
        size_t chunked_len = chunked->size;
        chunked->data = NULL;
        chunked->size = 0;
        cwist_sstring_destroy(chunked);
        cwist_sstring_adopt_len(req->body, chunked_data, chunked_len);
        conn->read_buf[conn->buf_len] = '\0';
    } else {
        if (body_received > 0) {
            memmove(conn->read_buf, header_end + 4, body_received);
            conn->buf_len = body_received;
        } else {
            conn->buf_len = 0;
        }
    }
    conn->read_buf[conn->buf_len] = '\0';

    return req;
}

/**
 * @brief Read from the TLS stream until a full HTTP request has been assembled.
 *
 * Answers a validated Expect: 100-continue before reading the body. When the
 * request is malformed or over a limit, the matching error response
 * (400/413/417/431/501/505, Connection: close) is written before NULL is
 * returned, so the caller only has to close the connection.
 * @param conn Active HTTPS connection wrapper.
 * @return Parsed HTTP request, or NULL on timeout, parse failure, or IO failure.
 */
cwist_http_request *cwist_https_receive_request(cwist_https_connection *conn) {
    if (!conn || !conn->ssl) return NULL;
    cwist_http_parse_error_t perr = CWIST_HTTP_PARSE_EOF;
    cwist_http_request *req = https_receive_request(conn, &perr);
    if (!req) https_send_parse_error(conn, perr);
    return req;
}

typedef struct cwist_ssl_write_budget {
    uint64_t started_ms;
    uint64_t last_progress_ms;
    unsigned stop_epoch;
} cwist_ssl_write_budget;

static void cwist_ssl_write_budget_init(cwist_ssl_write_budget *budget) {
    budget->started_ms = cwist_https_now_ms();
    budget->last_progress_ms = budget->started_ms;
    budget->stop_epoch = atomic_load(&g_https_pool_stop_epoch);
}

static bool cwist_https_write_cancelled(const cwist_ssl_write_budget *budget) {
    return !atomic_load(&g_cwist_running) || atomic_load(&g_https_pool.shutdown) ||
           atomic_load(&g_https_pool_stop_epoch) != budget->stop_epoch;
}

/**
 * @brief Write a full buffer over TLS, retrying through WANT_READ/WANT_WRITE.
 * @param conn Active HTTPS connection wrapper.
 * @param buf Bytes to write.
 * @param len Number of bytes to write.
 * @param budget Deadline and progress state shared by the whole response.
 * @return 0 on success, -1 on timeout, shutdown, or fatal SSL error.
 */
static int cwist_ssl_write_all(cwist_https_connection *conn, const char *buf, size_t len,
                               cwist_ssl_write_budget *budget) {
    int fl = fcntl(conn->fd, F_GETFL, 0);
    if (fl >= 0 && !(fl & O_NONBLOCK)) fcntl(conn->fd, F_SETFL, fl | O_NONBLOCK);

    size_t off = 0;
    while (off < len) {
        uint64_t now = cwist_https_now_ms();
        if (cwist_https_write_cancelled(budget) ||
            now - budget->started_ms >= cwist_https_write_timeout_ms() ||
            now - budget->last_progress_ms >= CWIST_HTTP_TIMEOUT_MS)
            return -1;

        /* Large non-blocking writes can stall after 64 KiB on OpenSSL. */
        size_t left = len - off;
        int chunk = left > 16384 ? 16384 : (int)left;
        ERR_clear_error();
        int sent = SSL_write(conn->ssl, buf + off, chunk);
        if (sent <= 0) {
            int ssl_err = SSL_get_error(conn->ssl, sent);
            if (ssl_err == SSL_ERROR_WANT_WRITE || ssl_err == SSL_ERROR_WANT_READ) {
                now = cwist_https_now_ms();
                uint64_t total_elapsed = now - budget->started_ms;
                uint64_t idle_elapsed = now - budget->last_progress_ms;
                if (total_elapsed >= cwist_https_write_timeout_ms() ||
                    idle_elapsed >= CWIST_HTTP_TIMEOUT_MS)
                    return -1;
                uint64_t total_left = cwist_https_write_timeout_ms() - total_elapsed;
                uint64_t idle_left = CWIST_HTTP_TIMEOUT_MS - idle_elapsed;
                int wait_ms = 100;
                if (total_left < (uint64_t)wait_ms) wait_ms = (int)total_left;
                if (idle_left < (uint64_t)wait_ms) wait_ms = (int)idle_left;
                if (wait_ms <= 0 || cwist_ssl_wait(conn->fd, ssl_err, wait_ms) < 0) return -1;
                continue;
            }
            return -1;
        }
        off += (size_t)sent;
        budget->last_progress_ms = cwist_https_now_ms();
    }
    return 0;
}

/* Interim 100 Continue. Best effort: a failed write surfaces on the next
 * read of the body. */
static void https_send_continue(cwist_https_connection *conn) {
    static const char k_continue[] = "HTTP/1.1 100 Continue\r\n\r\n";
    cwist_ssl_write_budget budget;
    cwist_ssl_write_budget_init(&budget);
    (void)cwist_ssl_write_all(conn, k_continue, sizeof(k_continue) - 1, &budget);
}

/* Same status mapping and response shape as the cleartext receivers
 * (app.c app_parse_error_status(), cwist_http_send_error_response()). */
static void https_send_parse_error(cwist_https_connection *conn, cwist_http_parse_error_t perr) {
    int status;
    switch (perr) {
        case CWIST_HTTP_PARSE_MALFORMED: status = 400; break;
        case CWIST_HTTP_PARSE_BODY_TOO_LARGE: status = 413; break;
        case CWIST_HTTP_PARSE_EXPECT_FAILED: status = 417; break;
        case CWIST_HTTP_PARSE_HEADER_OVERFLOW: status = 431; break;
        case CWIST_HTTP_PARSE_URI_TOO_LONG: status = 414; break;
        case CWIST_HTTP_PARSE_TE_UNSUPPORTED: status = 501; break;
        case CWIST_HTTP_PARSE_VERSION_UNSUPPORTED: status = 505; break;
        case CWIST_HTTP_PARSE_METHOD_NOT_IMPLEMENTED: status = 501; break;
        default: return;
    }
    if (!conn->ssl) return;
    const char *reason = cwist_http_status_reason(status);
    if (!reason) reason = "Error";
    char buf[256];
    int n = snprintf(buf, sizeof(buf),
                     "HTTP/1.1 %d %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\n"
                     "Connection: close\r\n\r\n%s",
                     status, reason, strlen(reason), reason);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return;
    cwist_ssl_write_budget budget;
    cwist_ssl_write_budget_init(&budget);
    (void)cwist_ssl_write_all(conn, buf, (size_t)n, &budget);
}

/**
 * @brief Serialize an HTTP response and send it over an active TLS connection.
 *
 * Pointer bodies are gathered in an internal dynamic buffer and written in
 * bounded TLS records. File streams retain their chunked read path.
 *
 * @param conn Active HTTPS connection wrapper.
 * @param res Response object to serialize.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_https_send_response(cwist_https_connection *conn, cwist_http_response *res) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);

    if (!conn || !conn->ssl || !res) {
        err.error.err_i16 = -1;
        return err;
    }
    cwist_ssl_write_budget write_budget;
    cwist_ssl_write_budget_init(&write_budget);
    /* A producer stream is sent as one buffered chunked body (#1552). */
    cwist_http_response_stream_finalize(res);

    // Inject Alt-Svc when HTTP/3 is enabled so clients discover the QUIC endpoint,
    // unless the application already set or cleared the Alt-Svc header.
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
        cwist_error_t alt_err = cwist_http_header_add(&res->headers, "Alt-Svc", alt_svc);
        if (!cwist_error_is_ok(&alt_err)) res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_error_dispose(&alt_err);
    }

    /* A block over CWIST_HTTP_MAX_HEADER_SIZE is built on the heap (#1585). */
    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    char *header_heap = NULL;
    size_t header_len =
        cwist_http_serialize_headers_alloc(res, header_buf, sizeof(header_buf), &header_heap);
    if (header_len == 0) return make_ssl_error("HTTP response headers too large");

    const bool bodyless = CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code);
    const void *body_ptr = NULL;
    size_t body_len = 0;
    if (!bodyless) cwist_http_response_body_view(res, &body_ptr, &body_len);

    const char *hdr_ptr = header_heap ? header_heap : header_buf;
    int write_rc = 0;
    if (header_len <= 16384) {
        char coalesce[16384];
        size_t copy_len = 0;
        memcpy(coalesce, hdr_ptr, header_len);
        if (body_len > 0 && body_ptr) {
            size_t avail = sizeof(coalesce) - header_len;
            copy_len = body_len < avail ? body_len : avail;
            if (copy_len > 0) memcpy(coalesce + header_len, body_ptr, copy_len);
        }
        cwist_free(header_heap);
        header_heap = NULL;
        write_rc = cwist_ssl_write_all(conn, coalesce, header_len + copy_len, &write_budget);
        if (write_rc == 0 && body_len > copy_len && body_ptr) {
            write_rc = cwist_ssl_write_all(conn, (const char *)body_ptr + copy_len,
                                           body_len - copy_len, &write_budget);
        }
    } else {
        write_rc = cwist_ssl_write_all(conn, hdr_ptr, header_len, &write_budget);
        cwist_free(header_heap);
        header_heap = NULL;
        if (write_rc == 0 && body_len > 0 && body_ptr) {
            write_rc = cwist_ssl_write_all(conn, (const char *)body_ptr, body_len, &write_budget);
        }
    }
    if (write_rc != 0) return make_ssl_error("SSL response write failed");

    // 3. File streams cannot use sendfile() through userland TLS; chunk them
    if (!bodyless && res->use_file_stream && res->file_stream_fd >= 0) {
        char fbuf[65536];
        size_t remaining = res->file_stream_len;
        off_t offset = res->file_stream_offset;
        while (remaining > 0) {
            size_t to_read = remaining < sizeof(fbuf) ? remaining : sizeof(fbuf);
            ssize_t n = pread(res->file_stream_fd, fbuf, to_read, offset);
            if (n < 0) {
                if (errno == EINTR) continue;
                return make_ssl_error("file stream read failed");
            }
            if (n == 0) {
                res->file_stream_offset = offset;
                return make_ssl_error("file stream truncated before Content-Length");
            }
            if (cwist_ssl_write_all(conn, fbuf, (size_t)n, &write_budget) != 0) {
                return make_ssl_error("SSL file stream write failed");
            }
            offset += n;
            remaining -= (size_t)n;
        }
        res->file_stream_offset = offset;
    }

    err.error.err_i16 = 0;
    return err;
}

cwist_error_t cwist_https_send_response_head(cwist_https_connection *conn,
                                             cwist_http_response *res) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);

    if (!conn || !conn->ssl || !res) {
        err.error.err_i16 = -1;
        return err;
    }
    cwist_ssl_write_budget write_budget;
    cwist_ssl_write_budget_init(&write_budget);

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
        cwist_error_t alt_err = cwist_http_header_add(&res->headers, "Alt-Svc", alt_svc);
        if (!cwist_error_is_ok(&alt_err)) res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_error_dispose(&alt_err);
    }

    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    char *header_heap = NULL;
    size_t header_len =
        cwist_http_serialize_headers_alloc(res, header_buf, sizeof(header_buf), &header_heap);
    if (header_len == 0) return make_ssl_error("HTTP response headers too large");
    int write_rc = cwist_ssl_write_all(conn, header_heap ? header_heap : header_buf, header_len,
                                       &write_budget);
    cwist_free(header_heap);
    if (write_rc != 0) return make_ssl_error("SSL header write failed");

    err.error.err_i16 = 0;
    return err;
}

int cwist_https_write_raw(cwist_https_connection *conn, const void *buf, size_t len) {
    if (!conn || !conn->ssl) return -1;
    if (len == 0) return 0;
    if (!buf) return -1;
    cwist_ssl_write_budget write_budget;
    cwist_ssl_write_budget_init(&write_budget);
    return cwist_ssl_write_all(conn, (const char *)buf, len, &write_budget);
}

/**
 * @brief Worker entry point that performs the TLS handshake before dispatching.
 * @param arg Thread payload containing the accepted socket and dispatch callback.
 * @return Always NULL for pthread compatibility.
 */
static void *https_thread_handler(void *arg) {
    struct https_thread_payload *payload = (struct https_thread_payload *)arg;
    cwist_https_connection *conn = NULL;
    cwist_error_t hs_err;

    if (payload->conn) {
        conn = payload->conn;
        hs_err = make_error(CWIST_ERR_INT16);
        hs_err.error.err_i16 = 0;
    } else if (payload->pres_ssl) {
        /* Handshake already completed by the shepherd thread. */
        hs_err = https_wrap_established(payload->ctx, payload->client_fd, payload->pres_ssl, &conn);
        if (!cwist_error_is_ok(&hs_err)) {
            SSL_free(payload->pres_ssl);
        }
    } else {
        hs_err = cwist_https_accept(payload->ctx, payload->client_fd, &conn);
    }

    if (cwist_error_is_ok(&hs_err)) {
        conn->pool_ctx = payload->ctx;
        conn->pool_handler = payload->handler;
        conn->pool_user_ctx = payload->user_ctx;
        t_https_parked = false;
        (void)cwist_async_https_take_deferred();
        payload->handler(conn, payload->user_ctx);
        /* A deferred conn belongs to its completion after the dispatch ack,
         * which may already have closed or resubmitted it: never read conn
         * here once it was deferred (#344). */
        bool deferred = cwist_async_https_take_deferred();
        if (t_https_parked) {
            t_https_parked = false;
        } else if (!deferred) {
            cwist_https_close_connection(conn);
        }
    } else {
        if (hs_err.errtype == CWIST_ERR_JSON) {
            cJSON_Delete(hs_err.error.err_json);
        }
        if (payload->conn) {
            cwist_https_close_connection(payload->conn);
        } else {
            close(payload->client_fd);
        }
    }

    cwist_free(payload);
    return NULL;
}

#if defined(__SANITIZE_THREAD__)
#define HTTPS_ACCEPT_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define HTTPS_ACCEPT_TSAN 1
#endif
#endif

static int https_accept_blocking(int server_fd, struct sockaddr_in *addr, socklen_t *len) {
#ifdef HTTPS_ACCEPT_TSAN
    /* TSan defers asynchronous signal delivery until a thread leaves a
     * blocking syscall, so wait with a bounded poll() first (#351). */
    struct pollfd pfd = {.fd = server_fd, .events = POLLIN};
    while (atomic_load(&g_cwist_running)) {
        int r = poll(&pfd, 1, 100);
        if (r > 0 || (r < 0 && errno != EINTR)) break;
    }
    if (!atomic_load(&g_cwist_running)) {
        errno = EINTR;
        return -1;
    }
#endif
    return accept(server_fd, (struct sockaddr *)addr, len);
}

/**
 * @brief Accept HTTPS clients in a loop and dispatch each one to the supplied handler.
 * @param server_fd Bound listening socket descriptor.
 * @param ctx HTTPS context shared by all accepted connections.
 * @param handler Callback invoked for each successful TLS client wrapper.
 * @param user_ctx Opaque pointer forwarded to the handler.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_https_server_loop(int server_fd, cwist_https_context *ctx,
                                      void (*handler)(cwist_https_connection *, void *),
                                      void *user_ctx) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (server_fd < 0 || !ctx || !handler) {
        err.error.err_i16 = -1;
        return err;
    }

    if (https_pool_init() != 0) {
        err.error.err_i16 = -1;
        return err;
    }

    while (atomic_load(&g_cwist_running)) {
        struct sockaddr_in addr;
        socklen_t len = sizeof(addr);
        int client_fd = https_accept_blocking(server_fd, &addr, &len);

        if (client_fd < 0) {
            if (errno == EINTR) continue;
            if (errno == EBADF || errno == EINVAL) break;
            continue;
        }

        /* Reap vanished peers within ~2 minutes instead of the ~2h kernel
         * default, so dead connections cannot park pool workers forever. */
        {
            int one = 1;
            setsockopt(client_fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
#ifdef TCP_KEEPIDLE
            int keepidle = 60;
            setsockopt(client_fd, IPPROTO_TCP, TCP_KEEPIDLE, &keepidle, sizeof(keepidle));
#endif
#ifdef TCP_KEEPINTVL
            int keepintvl = 10;
            setsockopt(client_fd, IPPROTO_TCP, TCP_KEEPINTVL, &keepintvl, sizeof(keepintvl));
#endif
#ifdef TCP_KEEPCNT
            int keepcnt = 6;
            setsockopt(client_fd, IPPROTO_TCP, TCP_KEEPCNT, &keepcnt, sizeof(keepcnt));
#endif
        }

        cwist_https_dispatch(client_fd, ctx, handler, user_ctx);
    }

    https_pool_destroy();
    return err;
}

/* --- Negotiated TLS parameters (tls_info.h) -------------------------------- */

#include "tls_info.h"

static __thread const cwist_http_request *t_h3_tls_req;
static __thread uint16_t t_h3_tls_group;

void cwist_tls_info_h3_set(const cwist_http_request *req, uint16_t group) {
    t_h3_tls_req = req;
    t_h3_tls_group = group;
}

void cwist_tls_info_h3_clear(void) {
    t_h3_tls_req = NULL;
    t_h3_tls_group = 0;
}

static __thread const cwist_http_request *t_h2_tls_req;
static __thread cwist_tls_info t_h2_tls;

void cwist_tls_info_h2_set(const cwist_http_request *req, uint16_t version, uint16_t group) {
    t_h2_tls_req = req;
    t_h2_tls.version = version;
    t_h2_tls.group = group;
}

void cwist_tls_info_h2_clear(void) {
    t_h2_tls_req = NULL;
    memset(&t_h2_tls, 0, sizeof(t_h2_tls));
}

bool cwist_tls_group_is_pq(uint16_t group) {
    switch (group) {
#ifdef SSL_GROUP_X25519_MLKEM768
        case SSL_GROUP_X25519_MLKEM768: return true;
#endif
#ifdef SSL_GROUP_X25519_KYBER768_DRAFT00
        case SSL_GROUP_X25519_KYBER768_DRAFT00: return true;
#endif
#ifdef SSL_GROUP_MLKEM1024
        case SSL_GROUP_MLKEM1024: return true;
#endif
        case 0x11eb: /* SecP256r1MLKEM768 */
        case 0x11ed: /* SecP384r1MLKEM1024 */ return true;
        default: return false;
    }
}

bool cwist_http_request_tls_info(const cwist_http_request *req, cwist_tls_info *out) {
    if (!req || !out) return false;
    memset(out, 0, sizeof(*out));
    if (t_h2_tls_req == req) {
        /* An HTTP/2 handler thread: the connection thread owns the SSL. */
        *out = t_h2_tls;
        return true;
    }
    if (req->https_conn) {
        const cwist_https_connection *conn = (const cwist_https_connection *)req->https_conn;
        if (!conn->ssl) return false;
        out->version = (uint16_t)SSL_version(conn->ssl);
#ifndef CWIST_TLS_MBEDTLS
        out->group = SSL_get_group_id(conn->ssl);
#endif
        return true;
    }
    if (t_h3_tls_req == req) {
        out->version = TLS1_3_VERSION; /* QUIC mandates TLS 1.3 */
        out->group = t_h3_tls_group;
        return true;
    }
    return false;
}
