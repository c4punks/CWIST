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
#include "http_internal.h"
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/log.h>
#include <cwist/sys/app/shutdown.h>
#include <cwist/sys/metrics/metrics.h>
#include <ttak/net/lattice.h>
#include "../../sys/io/reactor_rx.h"
#include "../../sys/io/async_debug.h"
#include "async_internal.h"
#include "http_date_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifndef CWIST_BAREMETAL
#include <sys/socket.h>
#endif

#ifndef CWIST_PLATFORM_NO_SOCKETS /* async connection path */
/* --- Async (one-shot, event-driven) connection path ------------------------
 * See include/cwist/net/http/http.h for the model overview.  The connection
 * shell lives across events; the recv stash is allocated lazily and released
 * whenever it drains to empty, so an idle keep-alive connection costs only
 * the shell plus its reactor slot. */

typedef struct {
    int client_fd;
    cwist_async_handler_t handler;
    void *ctx;
    cwist_reactor_t *reactor;
    cwist_http_async_conn_t *conn;
} http_async_ctx_t;

/* Defined below; referenced earlier by the RX-uring helpers. */
static void http_async_event_cb(int fd, void *ctx);
static void http_async_event_cb(int fd, void *ctx);

/**
 * @brief Keep-alive idle timeout in seconds.
 * @return The validated CWIST_HTTP_KEEP_ALIVE_TIMEOUT env override or the
 *         CWIST_HTTP_KEEP_ALIVE_TIMEOUT_SEC default; cached after first use.
 */
uint32_t cwist_http_priv_keep_alive_timeout_sec(void) {
    static _Atomic int cached_timeout = -1;
    int v = atomic_load_explicit(&cached_timeout, memory_order_relaxed);
    if (v < 0) {
        const char *env = getenv("CWIST_HTTP_KEEP_ALIVE_TIMEOUT");
        int val = 0;
        if (env && *env) {
            char *end = NULL;
            long parsed = strtol(env, &end, 10);
            if (end != env && *end == '\0' && parsed > 0 && parsed <= INT_MAX) val = (int)parsed;
        }
        v = (val > 0) ? val : CWIST_HTTP_KEEP_ALIVE_TIMEOUT_SEC;
        atomic_store_explicit(&cached_timeout, v, memory_order_relaxed);
    }
    return (uint32_t)v;
}

/* Default hysteresis window (seconds) before an async connection's stash is
 * shrunk at re-arm; see http_async_stash_idle_shrink(). */
#define CWIST_ASYNC_STASH_IDLE_SEC_DEFAULT 10

/**
 * @brief Idle-stash hysteresis window in seconds.
 * @return The validated CWIST_ASYNC_STASH_IDLE_SEC env override or
 *         CWIST_ASYNC_STASH_IDLE_SEC_DEFAULT (10); cached after first read.
 *         0 restores the legacy immediate shrink at every re-arm.
 */
static uint32_t http_async_stash_idle_sec(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *s = getenv("CWIST_ASYNC_STASH_IDLE_SEC");
        if (s) {
            char *end = NULL;
            long parsed = strtol(s, &end, 10);
            v = (end != s && *end == '\0' && parsed >= 0 && parsed < INT_MAX)
                    ? (int)parsed
                    : CWIST_ASYNC_STASH_IDLE_SEC_DEFAULT;
        } else {
            v = CWIST_ASYNC_STASH_IDLE_SEC_DEFAULT;
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (uint32_t)v;
}

/* --- Idle keep-alive sweep ------------------------------------------------
 * http_async_event_cb() reaps a keep-alive connection past its idle timeout,
 * but only when an event arrives. A client that opens a connection (or
 * finishes a request) and then sends nothing never fires one, so without a
 * timer it holds its fd, shell and reactor slot forever. Each C1M worker
 * therefore runs a periodic sweep over the connections it owns and calls
 * shutdown() on those that have waited longer than the keep-alive timeout.
 * shutdown() completes the armed POLL or RECV, and the existing event path
 * closes the connection on its owner thread, so ownership never moves.
 *
 * Only connections with an armed wait are candidates: deferred responses
 * (SSE, long poll) are running a handler and are skipped, while a parked
 * writer marks reap_waiting from its first park (#1521) so the same kick
 * enforces its write deadline even when the reader stops draining the
 * socket and POLLOUT never fires. */

#define CWIST_HTTP_REAP_ST_NONE 0
#define CWIST_HTTP_REAP_ST_INCOMING 1
#define CWIST_HTTP_REAP_ST_LISTED 2


/** Worker that owns @p conn's sweep list, or NULL once the pool is gone. */
static cwist_http_priv_worker_t *http_reap_owner(const cwist_http_async_conn_t *conn) {
    if (!cwist_http_priv_workers || conn->worker_id >= (uint32_t)cwist_http_priv_thread_count) return NULL;
    return &cwist_http_priv_workers[conn->worker_id];
}

/** Acceptor side: publish @p conn to its worker before the first arm. */
static void http_reap_push(cwist_http_priv_worker_t *w, cwist_http_async_conn_t *conn) {
    conn->reap_state = CWIST_HTTP_REAP_ST_INCOMING;
    cwist_http_async_conn_t *head = atomic_load_explicit(&w->reap_incoming, memory_order_relaxed);
    do {
        conn->reap_in_next = head;
    } while (!atomic_compare_exchange_weak_explicit(&w->reap_incoming, &head, conn,
                                                    memory_order_release, memory_order_relaxed));
}

/** Owner thread: move every handed-off connection onto the sweep list. */
static void http_reap_drain_incoming(cwist_http_priv_worker_t *w) {
    cwist_http_async_conn_t *c =
        atomic_exchange_explicit(&w->reap_incoming, NULL, memory_order_acquire);
    while (c) {
        cwist_http_async_conn_t *next = c->reap_in_next;
        c->reap_in_next = NULL;
        c->reap_prev = NULL;
        c->reap_next = w->reap_head;
        if (w->reap_head) w->reap_head->reap_prev = c;
        w->reap_head = c;
        c->reap_state = CWIST_HTTP_REAP_ST_LISTED;
        c = next;
    }
}

/** Owner thread: drop @p conn from its worker's sweep list before it is freed. */
static void http_reap_unlink(cwist_http_async_conn_t *conn) {
    if (conn->reap_state == CWIST_HTTP_REAP_ST_NONE) return;
    cwist_http_priv_worker_t *w = http_reap_owner(conn);
    if (!w) {
        conn->reap_state = CWIST_HTTP_REAP_ST_NONE;
        return;
    }
    if (conn->reap_state == CWIST_HTTP_REAP_ST_INCOMING) http_reap_drain_incoming(w);
    if (conn->reap_prev)
        conn->reap_prev->reap_next = conn->reap_next;
    else if (w->reap_head == conn)
        w->reap_head = conn->reap_next;
    if (conn->reap_next) conn->reap_next->reap_prev = conn->reap_prev;
    conn->reap_prev = conn->reap_next = NULL;
    conn->reap_state = CWIST_HTTP_REAP_ST_NONE;
}

/** Sweep period: half the keep-alive timeout, clamped to [1 s, 30 s]. */
uint64_t cwist_http_priv_reap_interval_us(void) {
    uint32_t sec = cwist_http_priv_keep_alive_timeout_sec() / 2;
    if (sec < 1) sec = 1;
    if (sec > 30) sec = 30;
    return (uint64_t)sec * 1000000ull;
}

static void http_async_conn_release(cwist_http_async_conn_t *conn);

static uint32_t http_async_idle_timeout_sec(const cwist_http_async_conn_t *conn) {
#ifndef CWIST_PLATFORM_NO_PROC
    if (conn->https_conn) {
        uint64_t seconds = (cwist_https_idle_timeout_ms() + 999) / 1000;
        return seconds > UINT32_MAX ? UINT32_MAX : (uint32_t)seconds;
    }
#endif
    return cwist_http_priv_keep_alive_timeout_sec();
}

int cwist_http_priv_async_tls_pending(const cwist_https_connection *https) {
#ifndef CWIST_PLATFORM_NO_PROC
    return https && https->ssl ? SSL_pending(https->ssl) : 0;
#else
    (void)https;
    return 0;
#endif
}

static bool http_async_close_https(cwist_http_async_conn_t *conn) {
#ifndef CWIST_PLATFORM_NO_PROC
    if (conn && conn->https_conn) {
        cwist_https_close_connection((cwist_https_connection *)conn->https_conn);
        conn->https_conn = NULL;
        return true;
    }
#else
    (void)conn;
#endif
    return false;
}

/** Reactor timer: wake idle keep-alive connections past the timeout. */
void cwist_http_priv_reap_sweep_cb(void *ctx) {
    cwist_http_priv_worker_t *w = (cwist_http_priv_worker_t *)ctx;
    http_reap_drain_incoming(w);
    uint32_t now = cwist_fast_monotonic_sec();
    /* Shutdown drain (#1522): close waiting connections between requests at
     * once instead of waiting out their keep-alive timeout, so the drain
     * window is spent on in-flight responses only. Connections mid-request
     * (partial bytes buffered) are left alone to finish. */
    const bool draining = !atomic_load(&g_cwist_running);
    cwist_http_async_conn_t *c = w->reap_head;
    while (c) {
        cwist_http_async_conn_t *next = c->reap_next;
        if (__atomic_load_n(&c->reap_dead, __ATOMIC_ACQUIRE)) {
            if (!c->https_conn && c->fd >= 0) {
                if (c->reactor) cwist_reactor_rx_release(c->reactor, c->fd);
                close(c->fd);
                c->fd = -1;
            }
            http_async_conn_release(c);
            c = next;
            continue;
        }
        uint32_t last_active = __atomic_load_n(&c->last_active_sec, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&c->reap_waiting, __ATOMIC_ACQUIRE) &&
            !__atomic_load_n(&c->reap_kicked, __ATOMIC_ACQUIRE) && last_active > 0) {
            uint32_t timeout_sec = http_async_idle_timeout_sec(c);
            bool expired = now - last_active > timeout_sec;
            if (expired || (draining && c->len == 0)) {
                int fd = __atomic_load_n(&c->fd, __ATOMIC_ACQUIRE);
                if (fd < 0 || __atomic_load_n(&c->reap_dead, __ATOMIC_ACQUIRE)) {
                    c = next;
                    continue;
                }
                if (!expired) {
                    /* Backdate the deadline so the completing event takes the
                     * existing idle-reap branch and closes the connection;
                     * the sweep runs on the owner thread, so this is safe. */
                    __atomic_store_n(&c->last_active_sec, now - timeout_sec - 1, __ATOMIC_RELEASE);
                }
                /* Completes the armed wait; http_async_event_cb (POLL) sees the
                 * idle deadline and closes, a RECV completes with EOF. */
                __atomic_store_n(&c->reap_kicked, true, __ATOMIC_RELEASE);
                shutdown(fd, SHUT_RDWR);
                cwist_metric_inc(cwist_metrics_registry(), CWIST_METRIC_HTTP_IDLE_REAPED);
            }
        }
        c = next;
    }
    if (!atomic_load(&cwist_http_priv_pool_stopping))
        cwist_reactor_timer_arm(w->reactor, &w->reap_timer,
                                draining ? 100000ull : cwist_http_priv_reap_interval_us());
}

static void http_async_detach_finish(cwist_http_async_conn_t *conn, bool held, bool release_rx);

/** Pool teardown, after every worker thread joined and before its reactor is
 * destroyed: forget the lists so a connection released later (close_orphan)
 * never walks freed worker state. Release shells whose initial arm failed
 * (reap_dead), connections still armed in the stopping reactor (reap_waiting),
 * closing multishot conns, detached multishot conns (without closing fd or
 * releasing the new owner's RX slot), and resumed multishot conns. Any other
 * connection may still be owned by a deferred cwist_async: clear c->reactor
 * so close_orphan() or reactor_destroy()'s post drain closes it without
 * touching a destroyed reactor (#1522, #2124, #2127). */
void cwist_http_priv_reap_teardown(cwist_http_priv_worker_t *w) {
    http_reap_drain_incoming(w);
    cwist_http_async_conn_t *c = w->reap_head;
    while (c) {
        cwist_http_async_conn_t *next = c->reap_next;
        bool dead = __atomic_load_n(&c->reap_dead, __ATOMIC_ACQUIRE);
        bool waiting = __atomic_load_n(&c->reap_waiting, __ATOMIC_ACQUIRE);
        uint8_t mshot_st = HTTP_CONN_PBUF_MSHOT_ST(c);
        bool mshot_closing = mshot_st == CWIST_RX_PBUF_MSHOT_ST_CLOSING;
        bool mshot_detach = mshot_st == CWIST_RX_PBUF_MSHOT_ST_DETACH ||
                            mshot_st == CWIST_RX_PBUF_MSHOT_ST_DETACH_HELD;
        bool mshot_resume = mshot_st == CWIST_RX_PBUF_MSHOT_ST_RESUME;
        if (mshot_detach) {
            bool held = mshot_st == CWIST_RX_PBUF_MSHOT_ST_DETACH_HELD;
            c->reactor = NULL;
            http_async_detach_finish(c, held, false);
        } else if (dead || waiting || mshot_closing || mshot_resume) {
            if (dead || mshot_closing) {
                if (!c->https_conn && c->fd >= 0) {
                    if (c->reactor) cwist_reactor_rx_release(c->reactor, c->fd);
                    close(c->fd);
                    c->fd = -1;
                }
            } else {
                if (c->fd >= 0 && c->reactor) cwist_reactor_rx_release(c->reactor, c->fd);
                if (!http_async_close_https(c) && c->fd >= 0) {
                    close(c->fd);
                }
                c->fd = -1;
            }
            c->reactor = NULL;
            http_async_conn_release(c);
        } else {
            c->reactor = NULL;
            c->reap_prev = c->reap_next = NULL;
            c->reap_state = CWIST_HTTP_REAP_ST_NONE;
        }
        c = next;
    }
    w->reap_head = NULL;
}

/**
 * @brief Release an async connection shell and its stashes.
 *
 * Decrements the worker load slot and the global inflight count, and frees
 * rbuf, obuf, and the shell itself. The fd is NOT closed here.
 */
/* Progress of a request that cwist_http_receive_request_nb() could not
 * finish in one turn. Kept in a side table keyed by the connection so that
 * cwist_http_async_conn_t keeps its v4.0 layout. Only the connection's
 * owner thread takes, changes and puts back its entry. */

#define HTTP_NB_STATE_BUCKETS 1024u

static pthread_mutex_t g_nb_state_mu = PTHREAD_MUTEX_INITIALIZER;
static cwist_http_priv_nb_state_t *g_nb_state_tab[HTTP_NB_STATE_BUCKETS];
/* Entries in the table: zero lets complete single-turn requests skip the lock. */
static _Atomic size_t g_nb_state_count;

static size_t http_nb_state_bucket(const cwist_http_async_conn_t *conn) {
    uintptr_t p = (uintptr_t)conn;
    return (size_t)(((p >> 4) * 0x9E3779B97F4A7C15ull) >> 32) & (HTTP_NB_STATE_BUCKETS - 1);
}

cwist_http_priv_nb_state_t *cwist_http_priv_nb_state_take(const cwist_http_async_conn_t *conn) {
    if (atomic_load_explicit(&g_nb_state_count, memory_order_acquire) == 0) return NULL;
    cwist_http_priv_nb_state_t *found = NULL;
    pthread_mutex_lock(&g_nb_state_mu);
    cwist_http_priv_nb_state_t **pp = &g_nb_state_tab[http_nb_state_bucket(conn)];
    while (*pp) {
        if ((*pp)->conn == conn) {
            found = *pp;
            *pp = found->next;
            found->next = NULL;
            atomic_fetch_sub_explicit(&g_nb_state_count, 1, memory_order_relaxed);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_nb_state_mu);
    return found;
}

void cwist_http_priv_nb_state_put(cwist_http_priv_nb_state_t *st) {
    if (!st) return;
    pthread_mutex_lock(&g_nb_state_mu);
    cwist_http_priv_nb_state_t **head = &g_nb_state_tab[http_nb_state_bucket(st->conn)];
    st->next = *head;
    *head = st;
    atomic_fetch_add_explicit(&g_nb_state_count, 1, memory_order_release);
    pthread_mutex_unlock(&g_nb_state_mu);
}

void cwist_http_priv_nb_state_free(cwist_http_priv_nb_state_t *st) {
    if (!st) return;
    cwist_http_request_destroy(st->req);
    cwist_sstring_destroy(st->assembled);
    cwist_free(st);
}

static void http_nb_state_discard(const cwist_http_async_conn_t *conn) {
    cwist_http_priv_nb_state_free(cwist_http_priv_nb_state_take(conn));
}

/** Fresh mid-request state stamped with @p now_sec (the header-budget start). */
cwist_http_priv_nb_state_t *cwist_http_priv_nb_state_new(const cwist_http_async_conn_t *conn, uint32_t now_sec) {
    cwist_http_priv_nb_state_t *st = (cwist_http_priv_nb_state_t *)cwist_alloc(sizeof(*st));
    if (!st) return NULL;
    memset(st, 0, sizeof(*st));
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(st);
    st->conn = conn;
    st->start_sec = now_sec;
    return st;
}

/* Body progress window (#1520): a body must move CWIST_HTTP_READ_BUFFER_SIZE-ish
 * worth of bytes inside CWIST_HTTP_BODY_IDLE_TIMEOUT_MS, otherwise the trickle
 * is a slowloris. False means the budget expired. */
#define HTTP_NB_BODY_PROGRESS_MIN 4096u

bool cwist_http_priv_nb_body_progress(cwist_http_priv_nb_state_t *st, uint64_t body_seen, uint32_t now_sec) {
    if (!st->body_started) {
        st->body_started = true;
        st->window_sec = now_sec;
        st->window_base = body_seen;
        return true;
    }
    if (body_seen - st->window_base >= HTTP_NB_BODY_PROGRESS_MIN) {
        st->window_sec = now_sec;
        st->window_base = body_seen;
    }
    return now_sec - st->window_sec <= (CWIST_HTTP_BODY_IDLE_TIMEOUT_MS / 1000u);
}

/** A read deadline expired (#1520): answer 408 and fail the receive. */
cwist_recv_status_t cwist_http_priv_nb_receive_timeout(cwist_http_async_conn_t *conn,
                                                   cwist_http_priv_nb_state_t *st,
                                                   cwist_http_parse_error_t *err_out) {
    (void)cwist_http_coalesce_error_response(conn, 408);
    cwist_http_priv_nb_state_free(st);
    if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
    return CWIST_RECV_FATAL;
}

static void http_async_conn_release(cwist_http_async_conn_t *conn) {
    if (!conn) return;
    cwist_http_coalesce_clear_broken(conn);
    /* The fd is closed (or handed off) by now; give up the RX slot before the
     * event loop runs again, so a stale event cannot reach a connection that
     * reuses the fd number on another reactor (issue #950). */
    if (conn->fd >= 0 && conn->reactor) cwist_reactor_rx_release(conn->reactor, conn->fd);
    http_reap_unlink(conn);
    if (cwist_http_priv_worker_loads && conn->worker_id < (uint32_t)cwist_http_priv_thread_count) {
        atomic_fetch_sub_explicit(&cwist_http_priv_worker_loads[conn->worker_id], 1, memory_order_relaxed);
    }
    if (!HTTP_CONN_PBUF_IS_BORROWED(conn)) {
        cwist_free(conn->rbuf);
    }
    cwist_free(conn->obuf);
    http_nb_state_discard(conn);
    cwist_free(conn);
    atomic_fetch_sub_explicit(&cwist_http_priv_inflight, 1, memory_order_release);
}

/* Minimum free stash bytes required before arming a RECV SQE.  Below this
 * floor the legacy POLL + recv-drain path runs the stash growth instead. */
#define CWIST_RX_REARM_MIN_AVAIL 1024


/** Shrink an async connection's stashes toward the idle floor when the
 *  capacity has not been needed for CWIST_ASYNC_STASH_IDLE_SEC seconds
 *  (conn->stash_grown_sec, stamped at every rbuf/obuf growth).
 *
 *  Churn mechanism the hysteresis exists for: shrinking at every keep-alive
 *  re-arm and regrowing on the next request above the floor is a
 *  shrink->regrow realloc pair per request -- glibc arena lock, a possible
 *  buffer move with memcpy, and fresh page touches on regrow -- a
 *  rare-but-large P99.999 stall source at C1M concurrency. A busy keep-alive
 *  connection keeps its capacity for as long as requests keep needing it;
 *  a quiet one still converges to the small floor, one window after its
 *  last growth, so the C1M idle-RSS goal is preserved, delayed by the
 *  window. CWIST_ASYNC_STASH_IDLE_SEC=0 restores the legacy immediate
 *  shrink.
 *
 *  Single policy for both re-arm sites (http_async_dispatch's CWIST_ASYNC_REARM
 *  path and cwist_http_async_rearm): rbuf cap > 64 KiB and idle -> freed
 *  entirely (big-buffer return); otherwise rbuf cap above the floor and idle
 *  -> realloc'd down to the floor; obuf is handled symmetrically at both
 *  sites.
 *
 *  RX-uring invariant: only call at re-arm points where no RECV SQE
 *  references the buffers (rx_recv_inflight == false). Both call sites
 *  satisfy this; keep it so. */
static void http_async_stash_idle_shrink(cwist_http_async_conn_t *conn) {
    uint32_t now = cwist_fast_monotonic_sec();
    if (now - conn->stash_grown_sec < http_async_stash_idle_sec()) return;
    if (conn->len == 0 && !HTTP_CONN_PBUF_IS_BORROWED(conn)) {
        if (!conn->https_conn && conn->rbuf && cwist_reactor_rx_pbuf_supported(conn->reactor)) {
            cwist_free(conn->rbuf);
            conn->rbuf = NULL;
            conn->cap = 0;
        } else if (conn->cap > 65536) {
            cwist_free(conn->rbuf);
            conn->rbuf = NULL;
            conn->cap = 0;
        } else {
            size_t floor = conn->https_conn ? CWIST_ASYNC_TLS_STASH_IDLE : CWIST_ASYNC_STASH_IDLE;
            if (conn->cap > floor) {
                char *nb = cwist_realloc(conn->rbuf, floor);
                if (nb) {
                    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
                    conn->rbuf = nb;
                    conn->cap = floor;
                }
            }
        }
    }
    if (conn->olen == 0 && conn->obuf) {
        if (!conn->https_conn && cwist_reactor_rx_pbuf_supported(conn->reactor)) {
            cwist_free(conn->obuf);
            conn->obuf = NULL;
            conn->ocap = 0;
        } else if (conn->ocap > CWIST_ASYNC_STASH_IDLE) {
            char *nb = cwist_realloc(conn->obuf, CWIST_ASYNC_STASH_IDLE);
            if (nb) {
                if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
                conn->obuf = nb;
                conn->ocap = CWIST_ASYNC_STASH_IDLE;
            }
        }
    }
}

/** Arm the connection's next receive wait.  RX-uring first when the reactor
 * has a real io_uring ring: one RECV SQE into rbuf + len whose completion
 * drives the state machine, replacing the one-shot POLL + recv() pair.
 * Falls back to the legacy one-shot POLL on unsupported reactors, low stash
 * headroom, or submission failure (byte-identical legacy behavior).
 *
 * Wait-state invariant (owner thread only): at most one RECV SQE per
 * connection at a time, and a POLL is armed only when no RECV is in flight,
 * so the two can never double-dispatch.  The stash buffer never moves or is
 * consumed while a RECV referencing it is in flight; growth and compaction
 * happen only after the completion lands (rx_recv_inflight == false). */
static bool http_async_pbuf_detach(cwist_http_async_conn_t *conn) {
    if (!HTTP_CONN_PBUF_IS_BORROWED(conn)) return true;
    if (conn->len == 0) {
        conn->rbuf = NULL;
        conn->cap = 0;
        HTTP_CONN_PBUF_CLR_BORROWED(conn);
        return true;
    }
    size_t cap = conn->len + 1;
    if (cap < CWIST_ASYNC_STASH_IDLE) cap = CWIST_ASYNC_STASH_IDLE;
    char *nb = cwist_alloc(cap);
    if (!nb) {
        conn->rbuf = NULL;
        conn->cap = 0;
        conn->len = 0;
        HTTP_CONN_PBUF_CLR_BORROWED(conn);
        return false;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
    memcpy(nb, conn->rbuf, conn->len + 1);
    conn->rbuf = nb;
    conn->cap = cap;
    conn->stash_grown_sec = cwist_fast_monotonic_sec();
    HTTP_CONN_PBUF_CLR_BORROWED(conn);
    return true;
}

static bool http_async_pbuf_append(cwist_http_async_conn_t *conn, const char *pbuf, size_t n) {
    if (!conn || !pbuf || n == 0) return true;
    /* Provided buffer SQEs read into the reactor ring, never conn->rbuf, so
     * growing conn->rbuf while a multishot pbuf SQE is in flight is safe. */
    if (conn->len > SIZE_MAX - n - 1) return false;
    bool saved_inflight = conn->rx_recv_inflight;
    conn->rx_recv_inflight = false;
    bool ok = cwist_http_priv_async_stash_grow(conn, conn->len + n + 1);
    conn->rx_recv_inflight = saved_inflight;
    if (!ok) return false;
    memcpy(conn->rbuf + conn->len, pbuf, n);
    conn->len += n;
    conn->rbuf[conn->len] = '\0';
    return true;
}

static void http_async_detach_finish(cwist_http_async_conn_t *conn, bool held, bool release_rx) {
    if (release_rx && conn->fd >= 0 && conn->reactor) {
        cwist_reactor_rx_release(conn->reactor, conn->fd);
    }
    cwist_http_coalesce_clear_broken(conn);
    http_reap_unlink(conn);
    http_nb_state_discard(conn);
    if (cwist_http_priv_worker_loads && conn->worker_id < (uint32_t)cwist_http_priv_thread_count) {
        atomic_fetch_sub_explicit(&cwist_http_priv_worker_loads[conn->worker_id], 1, memory_order_relaxed);
    }
    if (!HTTP_CONN_PBUF_IS_BORROWED(conn)) {
        cwist_free(conn->rbuf);
    }
    cwist_free(conn->obuf);
    cwist_free(conn);
    if (!held) {
        atomic_fetch_sub_explicit(&cwist_http_priv_inflight, 1, memory_order_release);
    }
}

static bool http_async_arm_wait(int fd, cwist_http_async_conn_t *conn,
                                cwist_async_handler_t handler, void *ctx,
                                cwist_reactor_t *reactor) {
    http_async_ctx_t next = {
        .client_fd = fd,
        .handler = handler,
        .ctx = ctx,
        .reactor = reactor,
        .conn = conn,
    };
    /* Idle sweep: the wait starts now. Written before arming, because once
     * the wait is armed the owner thread may complete and free conn. */
    __atomic_store_n(&conn->last_active_sec, cwist_fast_monotonic_sec(), __ATOMIC_RELEASE);
    __atomic_store_n(&conn->reap_waiting, true, __ATOMIC_RELEASE);
    if (!conn->https_conn && HTTP_CONN_PBUF_IS_MULTISHOT(conn) && conn->rx_recv_inflight) {
        /* Multishot pbuf RECV is still active (IORING_CQE_F_MORE was set):
         * never arm a second RECV or POLL on top of it (#1923, #1955). */
        return true;
    }
    if (!conn->https_conn && cwist_reactor_rx_supported(reactor) && !conn->peer_eof &&
        !conn->rx_recv_inflight && !conn->rx_prefers_poll) {
        if (conn->len == 0 && conn->rbuf == NULL && cwist_reactor_rx_pbuf_supported(reactor)) {
            if (cwist_reactor_rx_pbuf_multishot_supported(reactor)) {
                /* Bounded multishot pbuf RECV (#1955 Step 2): mark in flight
                 * and multishot BEFORE submitting, matching Step 1. */
                HTTP_CONN_PBUF_SET_MULTISHOT(conn);
                conn->rx_recv_inflight = true;
                if (cwist_reactor_recv_pbuf_multishot_arm(reactor, fd, conn, &conn->rx_armed_ns)) {
                    return true;
                }
                conn->rx_recv_inflight = false;
                HTTP_CONN_PBUF_CLR_MULTISHOT(conn);
            }
            /* Provided buffer ring path (#1955 Step 1): arm one-shot RECV with
             * IOSQE_BUFFER_SELECT so idle keep-alive connections hold no
             * per-connection rbuf stash. */
            conn->rx_recv_inflight = true;
            if (cwist_reactor_recv_pbuf_arm(reactor, fd, conn, &conn->rx_armed_ns)) {
                return true;
            }
            conn->rx_recv_inflight = false;
        } else {
            /* Virgin stash: grow to the 4 KiB idle floor, not the 16 KiB read
             * buffer. A mostly-idle C1M connection then pays ~4 KiB, not 16 KiB,
             * of rbuf on first arm; any request above the floor regrows through
             * cwist_http_priv_async_stash_grow exactly as a regrown stash does today. */
            if (conn->cap == 0 && !cwist_http_priv_async_stash_grow(conn, CWIST_ASYNC_STASH_IDLE)) {
                /* Stash allocation failed: the legacy fill path retries growth
                 * when POLL fires and closes on failure, matching today. */
            } else if (conn->cap > 0) {
                size_t avail = conn->cap - 1 - conn->len;
                if (avail >= CWIST_RX_REARM_MIN_AVAIL) {
                    /* Mark the RECV in flight BEFORE submitting the SQE. The
                     * acceptor thread is not this reactor's owner, so the kernel
                     * can complete the SQE and the owner thread can dispatch the
                     * connection to close (and free it) while this function is
                     * still running; any conn write after submission is a
                     * use-after-free. Roll back on submission failure so the
                     * POLL fallback below sees the un-armed state. */
                    conn->rx_recv_inflight = true;
                    if (cwist_reactor_recv_arm(reactor, fd, conn->rbuf + conn->len,
                                               (unsigned)avail, conn, &conn->rx_armed_ns)) {
                        return true;
                    }
                    conn->rx_recv_inflight = false;
                }
            }
        }
        /* Low headroom or arm failure: fall through to the POLL wait. */
    }
    if (conn->https_conn && conn->tls_wait) {
        return cwist_reactor_add_out(reactor, fd, http_async_event_cb, &next, sizeof(next));
    }
    return cwist_reactor_add(reactor, fd, http_async_event_cb, &next, sizeof(next));
}

/** Run the connection handler and act on its verdict.  Shared by the POLL
 * entry (http_async_event_cb) and the RX-uring RECV completion entry
 * (cwist_http_priv_rx_recv_cb).  Takes over fd/conn ownership in every outcome. */
static void http_async_dispatch(int fd, cwist_http_async_conn_t *conn,
                                cwist_async_handler_t handler, void *ctx,
                                cwist_reactor_t *reactor) {
#ifndef CWIST_PLATFORM_NO_PROC
    if (conn->https_conn && cwist_full_gc_enabled()) {
        cwist_conn_registry_adopt(conn->https_conn);
    }
#endif
    cwist_async_action_t action = handler(fd, conn);

    if (action == CWIST_ASYNC_DEFER) {
        /* The handler parked the request on a cwist_async; the completion
         * path owns fd and conn now and re-arms or closes when done.
         *
         * A deferred connection used to hold its full rbuf/obuf stashes for
         * the entire deferral (SSE, long-poll): the idle shrink only ran at
         * re-arm, which a parked connection never reaches. Shrink toward the
         * idle floor here instead, so a parked connection pays ~KB, not
         * ~32 KB, for the whole deferral.
         *
         * Defer-specific shrink: the shared helper is keep-alive hysteresis-
         * gated (it must be: a busy connection would otherwise
         * shrink->regrow every request, a P99.999 stall source). That
         * hysteresis is exactly wrong at defer -- the stash was grown moments
         * ago, yet the connection is now parked indefinitely and the capacity
         * is not needed until the completion re-arms (which regrows on
         * demand). So age the anchor out before calling it; the resulting
         * shrink->regrow pair costs one realloc per defer cycle, not per
         * request. RX-uring invariant holds: defer runs with no RECV SQE in
         * flight (rx_recv_inflight was cleared by the RECV completion entry,
         * or the wait was a POLL), same as at re-arm. */
        /* Never hold a reactor provided buffer across a deferred response
         * (#1955): copy any leftover pipelined bytes into a heap stash and
         * detach before cwist_http_priv_rx_pbuf_cb returns the slot to the ring.
         * If copying fails (OOM), mark peer_eof so the connection closes
         * after the deferred response rather than silently keeping alive
         * with lost pipelined bytes. */
        if (!http_async_pbuf_detach(conn)) {
            conn->peer_eof = true;
        }
        if (HTTP_CONN_PBUF_IS_MULTISHOT(conn)) {
            /* Cancel the active multishot SQE while the request is parked so
             * it does not dispatch re-entrantly; keep conn alive until the
             * terminal CQE (!IORING_CQE_F_MORE) lands. */
            if (cwist_reactor_rx_cancel_conn(reactor, conn) != 0) {
                HTTP_CONN_PBUF_SET_MSHOT_ST(conn, CWIST_RX_PBUF_MSHOT_ST_DEFER);
            } else {
                HTTP_CONN_PBUF_CLR_MULTISHOT(conn);
                conn->rx_recv_inflight = false;
            }
        }
        conn->stash_grown_sec = 0;
        http_async_stash_idle_shrink(conn);
        return;
    }
    if (action == CWIST_ASYNC_DETACH || action == CWIST_ASYNC_DETACH_HELD) {
        /* The handler owns fd now (h2c preface, protocol upgrade). Release the
         * RX-epoll slot so a detached fd never retains a dangling slot->conn or
         * stays armed in this reactor's epoll_fd (#1927), then free the shell
         * without touching the fd. DETACH_HELD keeps the inflight slot counted
         * until the handler calls cwist_http_inflight_release(). */
        if (HTTP_CONN_PBUF_IS_MULTISHOT(conn)) {
            if (cwist_reactor_rx_cancel_conn(reactor, conn) != 0) {
                HTTP_CONN_PBUF_SET_MSHOT_ST(conn, action == CWIST_ASYNC_DETACH_HELD
                                                      ? CWIST_RX_PBUF_MSHOT_ST_DETACH_HELD
                                                      : CWIST_RX_PBUF_MSHOT_ST_DETACH);
                return;
            }
            HTTP_CONN_PBUF_CLR_MULTISHOT(conn);
            conn->rx_recv_inflight = false;
        }
        http_async_detach_finish(conn, action == CWIST_ASYNC_DETACH_HELD, true);
        return;
    }
    if (action == CWIST_ASYNC_CLOSE) {
        if (HTTP_CONN_PBUF_IS_MULTISHOT(conn)) {
            cwist_http_priv_async_close(fd, conn);
            return;
        }
        if (!http_async_close_https(conn)) close(fd);
        http_async_conn_release(conn);
        return;
    }

    /* Detach any borrowed reactor pool buffer before re-arming: a complete
     * request drops rbuf to NULL (zero-stash idle); a partial request copies
     * its bytes into a heap stash so the pool slot returns immediately. */
    if (!http_async_pbuf_detach(conn)) {
        cwist_http_priv_async_close(fd, conn);
        return;
    }

    /* CWIST_ASYNC_REARM: keep the stashes allocated across keep-alive
     * requests to avoid per-request heap churn. Shrinking toward the idle
     * floor is gated by the stash_grown_sec hysteresis: a served keep-alive
     * connection otherwise holds 16 KiB rbuf + 16 KiB obuf whenever its
     * capacity was recently needed (~24 KB RSS per connection at C1M scale);
     * a quiet connection still converges to the small floor one
     * CWIST_ASYNC_STASH_IDLE_SEC window after its last growth. The
     * grow-on-demand paths (cwist_http_priv_async_stash_grow, coalesce serialize)
     * restore capacity on the next busy turn. */
    http_async_stash_idle_shrink(conn);

    if (conn->https_conn &&
        cwist_http_priv_async_tls_pending((cwist_https_connection *)conn->https_conn) > 0) {
        cwist_http_async_rearm(fd, reactor, conn);
        return;
    }
    if (!http_async_arm_wait(fd, conn, handler, ctx, reactor)) {
        if (cwist_async_debug_enabled()) {
            static _Atomic long dbg_rearm_fail;
            long n = atomic_fetch_add(&dbg_rearm_fail, 1) + 1;
            if (n <= 5 || n % 10000 == 0)
                fprintf(stderr, "[async] rearm failed fd=%d total=%ld\n", fd, n);
        }
        if (!http_async_close_https(conn)) close(fd);
        http_async_conn_release(conn);
    }
}

/** RX-uring RECV completion entry (see reactor_rx.h for the SQE namespace).
 * The completion IS the readiness signal: positive res staged bytes into the
 * stash, -EAGAIN means the POLL fallback takes over the wait, 0 is EOF, and
 * any other negative res is a recv error.  Runs on the reactor owner thread
 * while dispatching, so re-arms made here join the deferred SQE batch. */
void cwist_http_priv_rx_recv_cb(void *conn_ptr, int res) {
    cwist_http_async_conn_t *conn = (cwist_http_async_conn_t *)conn_ptr;
    conn->rx_recv_inflight = false;
    __atomic_store_n(&conn->reap_waiting, false, __ATOMIC_RELEASE);

    if (res == -ECANCELED) {
        /* The deferred submission failed (SQ wedged) or the ring tore down;
         * legacy arm-failure semantics: close fd and release the shell. */
        close(conn->fd);
        http_async_conn_release(conn);
        return;
    }
    if (res == 0) {
        /* EOF: do not re-arm; the handler drains complete buffered requests
         * and then closes through the existing peer_eof path. */
        conn->peer_eof = true;
    } else if (res < 0 && res != -EAGAIN) {
        close(conn->fd);
        http_async_conn_release(conn);
        return;
    } else if (res > 0) {
        conn->len += (size_t)res;
        conn->rbuf[conn->len] = '\0';
        conn->virgin = false;
    }
    /* res == -EAGAIN: nothing staged; the POLL fallback below resumes the
     * wait without running the handler on an empty stash. */

    /* Latency probe: rx_armed_ns is only written while the probe is enabled,
     * so a zero value means the probe is off and both clock reads below are
     * skipped.  Snapshot it now: the serve path re-arms the next RECV and
     * would overwrite conn->rx_armed_ns before the queue delay is computed. */
    uint64_t t0 = 0;
    uint64_t armed_ns = conn->rx_armed_ns;
    if (armed_ns) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        t0 = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    }
    __atomic_store_n(&conn->last_active_sec, cwist_fast_monotonic_sec(), __ATOMIC_RELEASE);

    if (res == -EAGAIN) {
        /* Data not ready: hand the wait to the legacy one-shot POLL.  Arm
         * POLL directly (NOT http_async_arm_wait, which is RECV-first and
         * would immediately re-arm a RECV, livelocking on -EAGAIN).  When
         * POLL fires, http_async_event_cb re-arms a RECV and the completion
         * drives from there.
         *
         * Learn: this client sends one request per idle period (wrk-style
         * keepalive), so an armed RECV just burns an SQE before the POLL
         * fallback every round.  Prefer POLL until a RECV actually stages
         * bytes again (pipelining detected), keeping the steady-state op
         * count identical to the legacy path. */
        conn->rx_prefers_poll = true;
        __atomic_store_n(&conn->reap_waiting, true, __ATOMIC_RELEASE);
        http_async_ctx_t next = {
            .client_fd = conn->fd,
            .handler = conn->handler,
            .ctx = conn->user_ctx,
            .reactor = conn->reactor,
            .conn = conn,
        };
        if (!cwist_reactor_add(conn->reactor, conn->fd, http_async_event_cb, &next, sizeof(next))) {
            close(conn->fd);
            http_async_conn_release(conn);
        }
        return;
    }

    /* rx_data_ready tells cwist_http_async_conn_fill the bytes are already
     * in the stash (or EOF is already recorded); never recv() on top of a
     * RECV completion.  Bytes flowed: a pipelining client gets the SQE
     * path again. */
    conn->rx_data_ready = true;
    conn->rx_prefers_poll = false;
    cwist_reactor_t *reactor = conn->reactor;
    http_async_dispatch(conn->fd, conn, conn->handler, conn->user_ctx, reactor);

    if (armed_ns) {
        uint64_t queue_us = (t0 - armed_ns) / 1000;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t t1 = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
        cwist_reactor_probe_record(reactor, true, queue_us);
        cwist_reactor_probe_record(reactor, false, (t1 - t0) / 1000);
    }
}

/** Provided-buffer RX completion entry (#1955).  Handles -ENOBUFS pool
 *  exhaustion by growing the buffer ring (up to its cap) and falling back
 *  to one POLL + recv() turn without closing the connection.  On data,
 *  lends @p pbuf to @p conn for in-place parsing and always returns @p bid
 *  to the ring as soon as http_async_dispatch() returns. */
void cwist_http_priv_rx_pbuf_cb(void *conn_ptr, int res, char *pbuf, uint16_t bid, bool has_buf) {
    cwist_http_priv_rx_pbuf_mshot_cb(conn_ptr, res, pbuf, bid, has_buf, false);
}

/** Bounded multishot provided-buffer RX completion entry (#1955 Step 2).
 *  Strictly tracks @p has_more (IORING_CQE_F_MORE): conn->rx_recv_inflight
 *  remains true while has_more is true, and conn is never freed while a
 *  multishot SQE can still deliver CQEs.  Provided buffers are always
 *  returned immediately on every completion. */
void cwist_http_priv_rx_pbuf_mshot_cb(void *conn_ptr, int res, char *pbuf, uint16_t bid, bool has_buf,
                                  bool has_more) {
    cwist_http_async_conn_t *conn = (cwist_http_async_conn_t *)conn_ptr;
    cwist_reactor_t *reactor = conn->reactor;
    uint8_t mshot_st = HTTP_CONN_PBUF_MSHOT_ST(conn);
    bool was_multishot = HTTP_CONN_PBUF_IS_MULTISHOT(conn);

    if (mshot_st == CWIST_RX_PBUF_MSHOT_ST_CLOSING) {
        if (has_buf) cwist_reactor_rx_pbuf_return(reactor, bid);
        if (!has_more) {
            HTTP_CONN_PBUF_CLR_MULTISHOT(conn);
            HTTP_CONN_PBUF_SET_MSHOT_ST(conn, CWIST_RX_PBUF_MSHOT_ST_NONE);
            conn->rx_recv_inflight = false;
            http_async_conn_release(conn);
        }
        return;
    }
    if (mshot_st == CWIST_RX_PBUF_MSHOT_ST_DETACH ||
        mshot_st == CWIST_RX_PBUF_MSHOT_ST_DETACH_HELD) {
        if (has_buf) cwist_reactor_rx_pbuf_return(reactor, bid);
        if (!has_more) {
            bool held = (mshot_st == CWIST_RX_PBUF_MSHOT_ST_DETACH_HELD);
            HTTP_CONN_PBUF_CLR_MULTISHOT(conn);
            HTTP_CONN_PBUF_SET_MSHOT_ST(conn, CWIST_RX_PBUF_MSHOT_ST_NONE);
            conn->rx_recv_inflight = false;
            http_async_detach_finish(conn, held, false);
        }
        return;
    }
    if (mshot_st == CWIST_RX_PBUF_MSHOT_ST_DEFER ||
        mshot_st == CWIST_RX_PBUF_MSHOT_ST_RESUME) {
        if (res > 0 && has_buf && pbuf) {
            if (!http_async_pbuf_append(conn, pbuf, (size_t)res)) {
                conn->peer_eof = true;
            }
            cwist_reactor_rx_pbuf_return(reactor, bid);
        } else if (has_buf) {
            cwist_reactor_rx_pbuf_return(reactor, bid);
        }
        if (res == 0) conn->peer_eof = true;
        if (!has_more) {
            HTTP_CONN_PBUF_CLR_MULTISHOT(conn);
            HTTP_CONN_PBUF_SET_MSHOT_ST(conn, CWIST_RX_PBUF_MSHOT_ST_NONE);
            conn->rx_recv_inflight = false;
            if (mshot_st == CWIST_RX_PBUF_MSHOT_ST_RESUME) {
                if (res == -ENOBUFS) {
                    (void)cwist_reactor_rx_pbuf_grow(reactor);
                    HTTP_CONN_PBUF_SET_SKIP_ONCE(conn);
                    __atomic_store_n(&conn->last_active_sec, cwist_fast_monotonic_sec(),
                                     __ATOMIC_RELEASE);
                    __atomic_store_n(&conn->reap_waiting, true, __ATOMIC_RELEASE);
                    http_async_ctx_t next = {
                        .client_fd = conn->fd,
                        .handler = conn->handler,
                        .ctx = conn->user_ctx,
                        .reactor = reactor,
                        .conn = conn,
                    };
                    if (!cwist_reactor_add(reactor, conn->fd, http_async_event_cb, &next,
                                           sizeof(next))) {
                        cwist_http_priv_async_close(conn->fd, conn);
                    }
                    return;
                }
                (void)cwist_http_async_rearm(conn->fd, reactor, conn);
            }
        }
        return;
    }

    if (!has_more && (res == -EINVAL || res == -EOPNOTSUPP) && was_multishot) {
        /* Kernel rejected bounded multishot (e.g. Linux < 6.17): disable on
         * this reactor and seamlessly fall back to Step 1 one-shot pbuf. */
        if (has_buf) cwist_reactor_rx_pbuf_return(reactor, bid);
        HTTP_CONN_PBUF_CLR_MULTISHOT(conn);
        conn->rx_recv_inflight = false;
        __atomic_store_n(&conn->reap_waiting, false, __ATOMIC_RELEASE);
        cwist_reactor_rx_pbuf_multishot_disable(reactor);
        if (!http_async_arm_wait(conn->fd, conn, conn->handler, conn->user_ctx, reactor)) {
            close(conn->fd);
            http_async_conn_release(conn);
        }
        return;
    }

    if (res == -ENOBUFS) {
        if (has_buf) cwist_reactor_rx_pbuf_return(reactor, bid);
        __atomic_store_n(&conn->reap_waiting, false, __ATOMIC_RELEASE);
        if (!has_more) {
            HTTP_CONN_PBUF_CLR_MULTISHOT(conn);
            conn->rx_recv_inflight = false;
            (void)cwist_reactor_rx_pbuf_grow(reactor);
            HTTP_CONN_PBUF_SET_SKIP_ONCE(conn);
            __atomic_store_n(&conn->last_active_sec, cwist_fast_monotonic_sec(), __ATOMIC_RELEASE);
            __atomic_store_n(&conn->reap_waiting, true, __ATOMIC_RELEASE);
            http_async_ctx_t next = {
                .client_fd = conn->fd,
                .handler = conn->handler,
                .ctx = conn->user_ctx,
                .reactor = reactor,
                .conn = conn,
            };
            if (!cwist_reactor_add(reactor, conn->fd, http_async_event_cb, &next, sizeof(next))) {
                close(conn->fd);
                http_async_conn_release(conn);
            }
        }
        return;
    }

    if (!has_more) {
        HTTP_CONN_PBUF_CLR_MULTISHOT(conn);
    }

    if (!has_buf) {
        if (has_more) {
            if (res == 0) conn->peer_eof = true;
            return;
        }
        cwist_http_priv_rx_recv_cb(conn_ptr, res);
        return;
    }

    if (res <= 0) {
        cwist_reactor_rx_pbuf_return(reactor, bid);
        if (has_more) {
            if (res == 0) conn->peer_eof = true;
            return;
        }
        cwist_http_priv_rx_recv_cb(conn_ptr, res);
        return;
    }

    if (!pbuf) {
        cwist_reactor_rx_pbuf_return(reactor, bid);
        if (has_more) {
            cwist_http_priv_async_close(conn->fd, conn);
            return;
        }
        conn->rx_recv_inflight = false;
        __atomic_store_n(&conn->reap_waiting, false, __ATOMIC_RELEASE);
        close(conn->fd);
        http_async_conn_release(conn);
        return;
    }

    conn->rx_recv_inflight = has_more;
    __atomic_store_n(&conn->reap_waiting, false, __ATOMIC_RELEASE);

    uint64_t t0 = 0;
    uint64_t armed_ns = conn->rx_armed_ns;
    if (armed_ns) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        t0 = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    }
    __atomic_store_n(&conn->last_active_sec, cwist_fast_monotonic_sec(), __ATOMIC_RELEASE);

    bool hold_bid = false;
    if (conn->len == 0 && conn->rbuf == NULL) {
        pbuf[res] = '\0';
        conn->rbuf = pbuf;
        conn->len = (size_t)res;
        conn->cap = CWIST_RX_PBUF_SIZE;
        HTTP_CONN_PBUF_SET_BORROWED(conn);
        hold_bid = true;
    } else {
        bool appended = http_async_pbuf_append(conn, pbuf, (size_t)res);
        cwist_reactor_rx_pbuf_return(reactor, bid);
        if (!appended) {
            cwist_http_priv_async_close(conn->fd, conn);
            return;
        }
    }
    conn->virgin = false;
    conn->rx_data_ready = true;
    conn->rx_prefers_poll = false;

    http_async_dispatch(conn->fd, conn, conn->handler, conn->user_ctx, reactor);
    /* Always return the provided buffer immediately after dispatch: every
     * exit path (REARM, DEFER, DETACH, CLOSE) has detached or freed conn. */
    if (hold_bid) cwist_reactor_rx_pbuf_return(reactor, bid);

    if (armed_ns) {
        uint64_t queue_us = (t0 - armed_ns) / 1000;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t t1 = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
        cwist_reactor_probe_record(reactor, true, queue_us);
        cwist_reactor_probe_record(reactor, false, (t1 - t0) / 1000);
    }
}

/* Engine-internal teardown for the async pool: drain pending receive-queue
 * bytes so the kernel answers with FIN instead of RST, then close and release.
 * Must run on the connection's reactor owner thread (the reactor may still
 * have the fd armed); not part of the public API. Defined below. */

/** Reactor one-shot callback for an async connection.
 *
 * Reaps keep-alive connections past the idle timeout (draining first so the
 * teardown is a graceful FIN, not an RST), prefers an RX-uring RECV SQE over
 * POLL when the ring is free, and otherwise dispatches the connection handler
 * via http_async_dispatch().
 */
static void http_async_event_cb(int fd, void *ctx) {
    http_async_ctx_t *c = (http_async_ctx_t *)ctx;
    cwist_http_async_conn_t *conn = c->conn;
    cwist_async_handler_t handler = c->handler;
    __atomic_store_n(&conn->reap_waiting, false, __ATOMIC_RELEASE);

    uint32_t now = cwist_fast_monotonic_sec();
    uint32_t timeout_sec = http_async_idle_timeout_sec(conn);
    uint32_t last_active = __atomic_load_n(&conn->last_active_sec, __ATOMIC_ACQUIRE);

    /* Idle connection reaper: close keep-alive sockets that exceeded timeout.
     * A client may have pipelined a request into the post-timeout,
     * pre-dispatch window; drain before closing so the teardown is a
     * graceful FIN, not an RST that flushes the peer's queued bytes. The
     * triggering one-shot slot is consumed, so closing here is safe. */
    if (last_active > 0 && (now - last_active) > timeout_sec) {
        cwist_http_priv_async_close(fd, conn);
        return;
    }
    __atomic_store_n(&conn->last_active_sec, now, __ATOMIC_RELEASE);

    bool skip_rx_once = HTTP_CONN_PBUF_IS_SKIP_ONCE(conn);
    if (skip_rx_once) {
        HTTP_CONN_PBUF_CLR_SKIP_ONCE(conn);
    }

    if (!skip_rx_once && !conn->https_conn && cwist_reactor_rx_supported(c->reactor) &&
        !conn->rx_recv_inflight && !conn->peer_eof && conn->len == 0 && !conn->rx_prefers_poll) {
        /* POLL is only a readiness trigger on the RX path: with an empty
         * stash the wait moves to a RECV SQE whose completion drives the
         * state machine.  (POLL gets armed only by the -EAGAIN and
         * low-headroom fallbacks.)  Buffered bytes (continuation posts,
         * parked-writer resumes) must be served, not waited on, so they
         * fall through to the legacy dispatch below.  If the arm fails,
         * fall through to the legacy inline drain. */
        if (http_async_arm_wait(fd, conn, handler, c->ctx, c->reactor)) return;
    }

    http_async_dispatch(fd, conn, handler, c->ctx, c->reactor);
}

typedef struct {
    cwist_reactor_post_t post;
    http_async_ctx_t next;
} http_async_continuation_t;

/**
 * @brief Reactor-posted continuation: resume a pipelined async connection.
 *
 * Runs on the target reactor thread; closes instead of serving once the app
 * or the pool is stopping.
 */
static void http_async_continue(void *ctx) {
    http_async_continuation_t *continuation = ctx;
    http_async_ctx_t next = continuation->next;
    cwist_free(continuation);
    /* Workers outlive g_cwist_running for the shutdown drain (#1522); only a
     * dying pool must drop the continuation instead of serving it. */
    if (atomic_load(&cwist_http_priv_pool_stopping)) {
        cwist_http_priv_async_close(next.client_fd, next.conn);
        return;
    }
    http_async_event_cb(next.client_fd, &next);
}

/**
 * @brief Re-arm an async connection for its next event.
 *
 * Handles deferred-completion shutdown races, peer EOF, pipelined bytes
 * (posted as a continuation so other connections run between batches), and
 * RECV-first re-arm with a POLL fallback.
 * @return false when the connection was closed or the re-arm failed.
 */
bool cwist_http_async_rearm(int client_fd, cwist_reactor_t *reactor,
                            cwist_http_async_conn_t *conn) {
    if (client_fd < 0 || !reactor || !conn) return false;
    /* A deferred response may finish in reactor_destroy's final drain. Never
     * enqueue new work into that final snapshot or the connection is orphaned. */
    if (atomic_load(&cwist_http_priv_pool_stopping)) {
        cwist_http_priv_async_close(client_fd, conn);
        return false;
    }
    if (HTTP_CONN_PBUF_IS_MULTISHOT(conn)) {
        uint8_t mshot_st = HTTP_CONN_PBUF_MSHOT_ST(conn);
        if (mshot_st == CWIST_RX_PBUF_MSHOT_ST_DEFER) {
            /* Cancel is still in flight; resume once terminal !has_more lands. */
            HTTP_CONN_PBUF_SET_MSHOT_ST(conn, CWIST_RX_PBUF_MSHOT_ST_RESUME);
            return true;
        }
        if (mshot_st == CWIST_RX_PBUF_MSHOT_ST_RESUME) {
            return true;
        }
        if (mshot_st == CWIST_RX_PBUF_MSHOT_ST_CLOSING ||
            mshot_st == CWIST_RX_PBUF_MSHOT_ST_DETACH ||
            mshot_st == CWIST_RX_PBUF_MSHOT_ST_DETACH_HELD) {
            return false;
        }
        if (conn->rx_recv_inflight) {
            return true;
        }
    }
    if (conn->peer_eof && conn->len == 0) {
        cwist_http_priv_async_close(client_fd, conn);
        return false;
    }
    __atomic_store_n(&conn->last_active_sec, cwist_fast_monotonic_sec(), __ATOMIC_RELEASE);
    http_async_ctx_t next = {
        .client_fd = client_fd,
        .handler = conn->handler,
        .ctx = conn->user_ctx,
        .reactor = reactor,
        .conn = conn,
    };
    if (conn->len > 0 || (conn->https_conn &&
                          cwist_http_priv_async_tls_pending((cwist_https_connection *)conn->https_conn) > 0)) {
        /* Pipelined plaintext and decrypted TLS records do not necessarily
         * have fd readiness, so resume them through a posted continuation. */
        http_async_continuation_t *continuation = cwist_alloc(sizeof(*continuation));
        if (!continuation) {
            cwist_http_priv_async_close(client_fd, conn);
            return false;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(continuation);
        continuation->next = next;
        continuation->post = (cwist_reactor_post_t){
            .cb = http_async_continue,
            .ctx = continuation,
        };
        if (!cwist_reactor_post(reactor, &continuation->post)) {
            long n =
                atomic_fetch_add_explicit(cwist_http_priv_continuation_shed_ptr, 1, memory_order_relaxed) +
                1;
            cwist_metric_inc(cwist_metrics_registry(), CWIST_METRIC_HTTP_CONTINUATION_SHED);
            if (cwist_async_debug_enabled() && (n <= 5 || n % 10000 == 0))
                fprintf(stderr, "[async] continuation shed fd=%d total=%ld\n", client_fd, n);
            cwist_free(continuation);
            cwist_http_priv_async_close(client_fd, conn);
            return false;
        }
        return true;
    }
    /* Same stash shrink as the REARM path in http_async_dispatch, through
     * the one shared policy (rbuf > 64 KiB freed entirely, otherwise
     * realloc'd to the floor; obuf symmetric). */
    http_async_stash_idle_shrink(conn);
    /* RX-uring: RECV-first re-arm when the ring supports it (peer_eof was
     * handled above, so the wait is a plain receive wait).  arm_wait falls
     * back to the legacy one-shot POLL on unsupported reactors or arm
     * failure. */
    if (!http_async_arm_wait(client_fd, conn, conn->handler, conn->user_ctx, reactor)) {
        cwist_http_priv_async_close(client_fd, conn);
        return false;
    }
    return true;
}

/** Close an async connection: drain pending receive-queue bytes (so the
 * kernel answers with FIN instead of RST, mirroring
 * https_connection_teardown()), close the fd, and release the connection
 * shell.  Must run on the connection's reactor owner thread.
 */
void cwist_http_priv_async_close(int client_fd, cwist_http_async_conn_t *conn) {
    if (HTTP_CONN_PBUF_IS_MULTISHOT(conn)) {
        bool wait_cqe = conn->reactor
                            ? (cwist_reactor_rx_cancel_conn(conn->reactor, conn) != 0)
                            : false;
        if (!http_async_close_https(conn) && client_fd >= 0) {
            if (conn->reactor) cwist_reactor_rx_release(conn->reactor, client_fd);
            close(client_fd);
            conn->fd = -1;
        }
        if (wait_cqe) {
            HTTP_CONN_PBUF_SET_MSHOT_ST(conn, CWIST_RX_PBUF_MSHOT_ST_CLOSING);
            __atomic_store_n(&conn->reap_waiting, false, __ATOMIC_RELEASE);
            return;
        }
        HTTP_CONN_PBUF_CLR_MULTISHOT(conn);
        HTTP_CONN_PBUF_SET_MSHOT_ST(conn, CWIST_RX_PBUF_MSHOT_ST_NONE);
        conn->rx_recv_inflight = false;
        http_async_conn_release(conn);
        return;
    }
    if (!http_async_close_https(conn) && client_fd >= 0) {
        char drain[2048];
        ssize_t n;
        int guard = 16;
        while (guard-- > 0 && (n = recv(client_fd, drain, sizeof(drain), MSG_DONTWAIT)) > 0) {
            /* discard */
        }
        (void)n;
        close(client_fd);
    }
    http_async_conn_release(conn);
}

/**
 * @brief Close an async connection whose owning worker pool is gone.
 *
 * Marks the load slot index invalid so the teardown does not touch load
 * counters that may belong to a later pool generation.
 */
void cwist_http_async_close_orphan(int client_fd, cwist_http_async_conn_t *conn) {
    /* The worker that owned conn is gone, and its load slot index may belong
     * to a later pool by now: leave the load counters alone. Never touch a
     * destroyed reactor for multishot cancel or RX slot release (#2124). */
    if (!conn) {
        if (client_fd >= 0) close(client_fd);
        return;
    }
    conn->worker_id = UINT32_MAX;
    conn->reactor = NULL;
    HTTP_CONN_PBUF_CLR_MULTISHOT(conn);
    HTTP_CONN_PBUF_SET_MSHOT_ST(conn, CWIST_RX_PBUF_MSHOT_ST_NONE);
    conn->rx_recv_inflight = false;
    cwist_http_priv_async_close(client_fd, conn);
}

/**
 * @brief Submit a connection to the C1M async reactor pool.
 *
 * Enforces the inflight limit (503 + close on overflow), sets the socket
 * non-blocking, allocates the connection shell, and load-balances with
 * power-of-two-choices over the per-worker load counters.
 * @return false when the connection was rejected or the initial arm failed.
 */
static bool http_pool_submit_async_common(int client_fd, cwist_https_connection *https,
                                          cwist_async_handler_t handler, void *ctx) {
    if (!cwist_http_priv_workers || cwist_http_priv_thread_count <= 0 || atomic_load(&cwist_http_priv_pool_stopping)) {
        if (!https && client_fd >= 0) close(client_fd);
        return false;
    }
    long limit = cwist_http_priv_inflight_limit();
    long inflight = atomic_fetch_add_explicit(&cwist_http_priv_inflight, 1, memory_order_acq_rel) + 1;
    if (inflight > limit) {
        atomic_fetch_sub_explicit(&cwist_http_priv_inflight, 1, memory_order_release);
        if (!https) {
#ifdef MSG_NOSIGNAL
            send(client_fd, cwist_http_priv_http_503, cwist_http_priv_http_503_len,
                 MSG_NOSIGNAL | MSG_DONTWAIT);
#endif
            close(client_fd);
        }
        return false;
    }

    int fl = fcntl(client_fd, F_GETFL, 0);
    if (fl >= 0) fcntl(client_fd, F_SETFL, fl | O_NONBLOCK);
    int fd_fl = fcntl(client_fd, F_GETFD, 0);
    if (fd_fl >= 0) fcntl(client_fd, F_SETFD, fd_fl | FD_CLOEXEC);

    cwist_http_async_conn_t *conn = cwist_alloc(sizeof(*conn));
    if (!conn) {
        atomic_fetch_sub_explicit(&cwist_http_priv_inflight, 1, memory_order_release);
        if (!https) close(client_fd);
        return false;
    }
    memset(conn, 0, sizeof(*conn));
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(conn);
    conn->fd = client_fd;
    conn->user_ctx = ctx;
    conn->https_conn = https;
    conn->virgin = true;
    __atomic_store_n(&conn->last_active_sec, cwist_fast_monotonic_sec(), __ATOMIC_RELEASE);
    conn->stash_grown_sec = __atomic_load_n(&conn->last_active_sec, __ATOMIC_ACQUIRE);
    if (https) {
        size_t init_cap = CWIST_ASYNC_TLS_STASH_IDLE;
        if (https->read_buf && https->buf_len > 0 && https->buf_len + 1 > init_cap) {
            init_cap = https->buf_len + 1;
        }
        if (!cwist_http_priv_async_stash_grow(conn, init_cap)) {
            cwist_free(conn);
            atomic_fetch_sub_explicit(&cwist_http_priv_inflight, 1, memory_order_release);
            return false;
        }
        if (https->read_buf && https->buf_len > 0) {
            memcpy(conn->rbuf, https->read_buf, https->buf_len);
            conn->len = https->buf_len;
            conn->rbuf[conn->len] = '\0';
            conn->virgin = false;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(conn->rbuf);
    }

    size_t worker_idx;
    if (cwist_http_priv_worker_loads && cwist_http_priv_thread_count > 1) {
        worker_idx = cwist_sched_p2c_select_worker(cwist_http_priv_worker_loads, (uint32_t)cwist_http_priv_thread_count);
    } else {
        worker_idx = cwist_http_priv_rr_index;
        cwist_http_priv_rr_index = (cwist_http_priv_rr_index + 1) % (size_t)cwist_http_priv_thread_count;
    }
    cwist_http_priv_worker_t *w = &cwist_http_priv_workers[worker_idx];

    conn->worker_id = (uint32_t)worker_idx;
    if (cwist_http_priv_worker_loads) {
        atomic_fetch_add_explicit(&cwist_http_priv_worker_loads[worker_idx], 1, memory_order_relaxed);
    }
    conn->reactor = w->reactor;
    conn->handler = handler;
    http_reap_push(w, conn);

    if (https) {
        http_async_continuation_t *continuation = cwist_alloc(sizeof(*continuation));
        if (continuation) {
            if (cwist_full_gc_enabled()) cwist_gc_scope_disown(continuation);
            continuation->next = (http_async_ctx_t){
                .client_fd = client_fd,
                .handler = handler,
                .ctx = ctx,
                .reactor = w->reactor,
                .conn = conn,
            };
            continuation->post = (cwist_reactor_post_t){
                .cb = http_async_continue,
                .ctx = continuation,
            };
            /* Detach https->read_buf before posting: once posted, the reactor
             * worker owns https and may close/free it before we return (#1911). */
            char *saved_read_buf = https->read_buf;
            size_t saved_buf_len = https->buf_len;
            https->read_buf = NULL;
            https->buf_len = 0;
            if (cwist_reactor_post(w->reactor, &continuation->post)) {
                cwist_free(saved_read_buf);
                return true;
            }
            https->read_buf = saved_read_buf;
            https->buf_len = saved_buf_len;
            cwist_free(continuation);
        }
    } else if (http_async_arm_wait(client_fd, conn, handler, ctx, w->reactor)) {
        return true;
    }

    __atomic_store_n(&conn->reap_waiting, false, __ATOMIC_RELEASE);
    if (https) {
        /* Caller owns and closes the HTTPS connection on false return. */
        __atomic_store_n(&conn->fd, -1, __ATOMIC_RELEASE);
    } else if (client_fd >= 0) {
        /* Shutdown now so the peer observes disconnect; leave closing conn->fd
         * to the worker owner thread on reap_dead so cwist_http_priv_reap_sweep_cb() can
         * never shutdown() a closed or reused fd. */
        shutdown(client_fd, SHUT_RDWR);
    }
    __atomic_store_n(&conn->reap_dead, true, __ATOMIC_RELEASE);
    return false;
}

bool cwist_http_pool_submit_async(int client_fd, cwist_async_handler_t handler, void *ctx) {
    return http_pool_submit_async_common(client_fd, NULL, handler, ctx);
}

bool cwist_http_pool_submit_https_async(cwist_https_connection *https,
                                        cwist_async_handler_t handler, void *ctx) {
    if (!https || https->fd < 0 || !https->ssl) return false;
    return http_pool_submit_async_common(https->fd, https, handler, ctx);
}

/* --- End Async Connection Path --- */
#endif /* !CWIST_PLATFORM_NO_SOCKETS (socket worker runtime) */
