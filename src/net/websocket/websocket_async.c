#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/**
 * @file websocket_async.c
 * @brief Reactor-driven, callback-shaped non-blocking WebSocket path (C1M mode).
 *
 * Issue #181: on the C1M path the route handler runs on the reactor thread,
 * so the blocking recv() loop of cwist_websocket_receive() would park the
 * entire worker.  This module instead registers the upgraded fd with the
 * reactor, drains it with non-blocking recv() calls, parses frames
 * incrementally from a grow-by-doubling stash buffer (same model as the HTTP
 * async connection rbuf), and delivers each complete message through the
 * route's on_message callback.
 *
 * Frame validation mirrors cwist_websocket_receive() rule-for-rule so both
 * paths enforce identical RFC 6455 semantics (issues #145-#164).
 */

#include "ws_async_internal.h"
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/net/http/writer_fast.h>
#include <cwist/sys/io/reactor.h>
#include "../../sys/io/reactor_rx.h"
bool cwist_reactor_is_single_slot(const cwist_reactor_t *reactor);
#include "ws_frame_validation.h"
#include "ws_tls.h"
#include "ws_deflate.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Same caps as websocket.c: per-frame 16 MiB, reassembled message 64 MiB. */
#define WS_ASYNC_MAX_PAYLOAD_BYTES ((uint64_t)(16u * 1024u * 1024u))
#define WS_ASYNC_MAX_MESSAGE_BYTES ((size_t)(64u * 1024u * 1024u))
#define WS_ASYNC_MAX_FRAME_HEADER_BYTES ((size_t)14u)
#define WS_ASYNC_MAX_STASH_BYTES ((size_t)WS_ASYNC_MAX_PAYLOAD_BYTES + WS_ASYNC_MAX_FRAME_HEADER_BYTES)

/* Absolute parked-write deadline budget (seconds), mirroring the HTTP
 * parked-response writer's progress-reset + absolute-deadline scheme. */
#define WS_ASYNC_PARK_DEADLINE_SEC 30u

#define WS_ASYNC_READ_CHUNK 16384u
/* Max bytes drained per reactor read turn so one client cannot starve a worker. */
#define WS_ASYNC_READ_BUDGET ((size_t)(256u * 1024u))
/* Non-blocking TLS directional outcomes from ws_tls_{recv,send}_nb(). */
#define WS_TLS_NB_WANT_READ ((ssize_t)-2)
#define WS_TLS_NB_WANT_WRITE ((ssize_t)-3)

/* Reactor slot payload: connection pointer plus write-slot direction. */
typedef struct {
    cwist_websocket_async *ws;
    bool out;
} ws_async_slot_t;

_Static_assert(sizeof(ws_async_slot_t) <= CWIST_REACTOR_PAYLOAD_SIZE,
               "ws async slot state must fit a reactor slot payload");

typedef struct ws_async_sweep ws_async_sweep_t;

typedef struct ws_async_park_node {
    uint8_t *buf;
    size_t off;
    size_t len;
    struct ws_async_park_node *next;
} ws_async_park_node;

struct cwist_websocket_async {
    int fd;
    cwist_reactor_t *reactor;
    cwist_ws_on_message_t on_message;
    cwist_ws_on_close_t on_close;
    void *user_data;
    void *protocol_data; /* cwist_ws_internal_async_set_protocol_data() */

    /* Read stash: raw bytes not yet consumed by the incremental parser. */
    uint8_t *stash;
    size_t stash_len;
    size_t stash_cap;
    size_t max_message_bytes;

    /* Fragmented-message reassembly state (RFC 6455 section 5.4), same
     * shape as cwist_websocket in websocket.h. */
    uint8_t *frag_buf;
    size_t frag_len;
    size_t frag_cap;
    cwist_ws_opcode_t frag_opcode;
    bool frag_active;
    bool frag_compressed; /* reassembled message arrived with RSV1 (RFC 7692) */
    /* Fail-fast UTF-8 check of a text frame still arriving in the stash:
     * payload bytes of that partial frame already checked, and the stream
     * state after them (RFC 6455 section 8.1). */
    size_t part_checked;
    cwist_ws_utf8_stream part_utf8;
    /* TLS transport (wss), or NULL for a plain socket. The ops close it,
     * which also closes fd. */
    void *tls;
    const cwist_ws_async_tls_ops *tls_ops;
    /* RFC 7692 permessage-deflate codec, or NULL when not negotiated. */
    ws_deflate *deflate;

    /* Parked frames are queued without copying previous frames on append. */
    ws_async_park_node *park_head;
    ws_async_park_node *park_tail;
    size_t parked_bytes;
    size_t parked_nodes;
    uint32_t park_deadline_sec;

    uint32_t last_active_sec; /* Monotonic timestamp of last frame activity (idle reaping). */
    uint32_t last_ping_sec;   /* When the sweep last sent a keepalive Ping (0: never). */
    /* Copy of the upgrade request (cwist_websocket_async_request()), or NULL. */
    cwist_http_request *request;
    /* Ends a connection whose Close went out outside a read turn; armed on
     * the reactor thread, canceled at teardown. */
    cwist_reactor_timer_t close_timer;
    /* Re-drives TLS reads after yielding at WS_ASYNC_READ_BUDGET. */
    cwist_reactor_timer_t read_timer;
    /* Re-drives TLS reads on the reactor thread after attach yields at WS_ASYNC_READ_BUDGET. */
    cwist_reactor_post_t read_post;
    ws_async_sweep_t *sweep;  /* Owning idle-sweep context (NULL when reaping is disabled). */
    struct cwist_websocket_async *sweep_next; /* Intrusive sweep list link. */
    bool closed;              /* CLOSE handshake initiated (send side). */
    bool closing;             /* Termination deferred to the woken slot callback. */
    bool terminate_pending;   /* Connection must be torn down this turn. */
    bool read_armed;          /* A one-shot read slot is registered. */
    bool read_armed_out;      /* Armed read slot is POLLOUT (TLS WANT_WRITE). */
    bool write_in_armed;      /* A one-shot write POLLIN slot is registered (TLS WANT_READ). */
    bool write_out_armed;     /* A one-shot write POLLOUT slot is registered. */
    bool read_post_armed;     /* Attach-time read_post is queued on the reactor. */
    bool read_want_write;     /* Deferred TLS WANT_WRITE for read until write slot drains. */
    bool write_want_read;     /* Multi-slot: parked write waits on already-armed read POLLIN. */
    bool write_want_out;      /* Multi-slot: parked write waits on already-armed read POLLOUT. */
    bool tls_read_pending;    /* Deferred TLS buffered-read continuation after write drains. */
    bool in_turn;             /* A read turn or the attach is running: it tears down itself. */
    bool ping_failed;         /* The keepalive Ping could not be queued. */
};

static inline bool ws_async_write_armed(const cwist_websocket_async *ws) {
    return ws->write_in_armed || ws->write_out_armed;
}

static inline bool ws_async_write_armed_for(const cwist_websocket_async *ws, bool want_out) {
    return want_out ? ws->write_out_armed : ws->write_in_armed;
}

static void ws_async_read_ready(int fd, void *ctx);
static void ws_async_write_ready(int fd, void *ctx);
static void ws_async_read_post_cb(void *ctx);
static int ws_async_queue_frame(cwist_websocket_async *ws, cwist_ws_opcode_t opcode,
                                const uint8_t *data, size_t len);

/* One watchdog thread per reactor drives the idle sweep; see the comment
 * above ws_async_sweep_get.  Connections link into their reactor's sweep
 * list intrusively. */
struct ws_async_sweep {
    cwist_reactor_t *reactor;
    uint32_t interval_sec;
    cwist_websocket_async *head; /* Guarded by lock. */
    bool dead;                 /* Destruction decided; no new connections. */
    unsigned int posts;        /* Posted sweeps not yet consumed (0 or 1). */
    cwist_reactor_post_t node; /* Embedded post node (watchdog -> reactor). */
    pthread_mutex_t lock;
    ws_async_sweep_t *next; /* Global registry. */
};

static ws_async_sweep_t *g_ws_sweeps;
static pthread_mutex_t g_ws_sweeps_lock = PTHREAD_MUTEX_INITIALIZER;

static void ws_async_sweep_watchdog_free(ws_async_sweep_t *sweep);
static void ws_async_sweep_post_cb(void *ctx);
static void *ws_async_sweep_watchdog(void *arg);

/**
 * @brief Mark a sweep context dead exactly once.
 *
 * Lock order is always g_ws_sweeps_lock -> sweep->lock, so a foreign-thread
 * attach cannot push a new connection onto a sweep whose destruction was
 * already decided.  The context itself is released by the watchdog thread
 * once it has exited and no posted sweep can still reference it.
 *
 * @param sweep Sweep context to mark dead. Must not be NULL.
 */
static void ws_async_sweep_mark_dead(ws_async_sweep_t *sweep) {
    pthread_mutex_lock(&g_ws_sweeps_lock);
    pthread_mutex_lock(&sweep->lock);
    /* The caller saw the list empty and then dropped sweep->lock, so another
     * thread may have attached a connection to this (still live) context in
     * between. Marking it dead then would leave that connection on a context
     * whose watchdog exits and frees it. Re-check under both locks: link()
     * holds g_ws_sweeps_lock too, so the answer is final. */
    if (sweep->head == NULL) sweep->dead = true;
    pthread_mutex_unlock(&sweep->lock);
    pthread_mutex_unlock(&g_ws_sweeps_lock);
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

static void ws_async_park_clear(cwist_websocket_async *ws) {
    ws_async_park_node *node = ws->park_head;
    while (node) {
        ws_async_park_node *next = node->next;
        cwist_free(node->buf);
        cwist_free(node);
        node = next;
    }
    ws->park_head = ws->park_tail = NULL;
    ws->parked_bytes = 0;
    ws->parked_nodes = 0;
    ws->park_deadline_sec = 0;
    ws->write_want_read = false;
    ws->write_want_out = false;
}

/**
 * @brief Final teardown: close the fd and release all state.
 *
 * Only called once no reactor slot can still dispatch into this connection
 * (the current slot has been consumed, and any other pending slot was either
 * canceled or is the callback doing the teardown).  Runs on the reactor
 * thread only.
 *
 * @param ws Connection to destroy; ownership of the struct and all buffers
 *           is released. Must not be NULL.
 */
/* recv() and send() with MSG_DONTWAIT on the connection's transport. */
static ssize_t ws_async_io_recv(cwist_websocket_async *ws, void *buf, size_t len) {
    if (ws->tls) return ws->tls_ops->recv(ws->tls, buf, len);
    return recv(ws->fd, buf, len, MSG_DONTWAIT);
}

static ssize_t ws_async_io_send(cwist_websocket_async *ws, const void *buf, size_t len) {
    if (ws->tls) return ws->tls_ops->send(ws->tls, buf, len);
    return send(ws->fd, buf, len, MSG_NOSIGNAL | MSG_DONTWAIT);
}

/* Close the transport: the TLS connection (which closes fd) or the fd. */
static void ws_async_close_transport(int fd, void *tls, const cwist_ws_async_tls_ops *ops) {
    if (tls)
        ops->close(tls);
    else
        cwist_ws_internal_close_fd(fd);
}

/* Release the buffers and the struct; the transport is already closed. */
static void ws_async_free(cwist_websocket_async *ws) {
    cwist_free(ws->stash);
    cwist_free(ws->frag_buf);
    ws_async_park_clear(ws);
    ws_deflate_destroy(ws->deflate);
    cwist_http_request_destroy(ws->request);
    cwist_free(ws);
}

static void ws_async_teardown(cwist_websocket_async *ws) {
    /* Protocol layers (e.g. graphql-ws) release per-connection state here;
     * runs before any memory is freed and exactly once per connection. */
    if (ws->on_close) ws->on_close(ws, ws->user_data);
    /* After on_close, which may itself have closed the connection: no timer
     * may fire into the freed state. */
    cwist_reactor_timer_cancel(ws->reactor, &ws->close_timer);
    cwist_reactor_timer_cancel(ws->reactor, &ws->read_timer);
    if (ws->fd >= 0 || ws->tls) {
        ws_async_close_transport(ws->fd, ws->tls, ws->tls_ops);
        ws->fd = -1;
        ws->tls = NULL;
    }
    ws_async_free(ws);
}

/**
 * @brief Unlink @p ws from its reactor's idle-sweep list, if it is on one.
 *
 * When the last connection is gone the sweep context is marked dead and its
 * watchdog frees it once the last posted sweep has drained.
 */
static void ws_async_sweep_unlink(cwist_websocket_async *ws) {
    ws_async_sweep_t *sweep = ws->sweep;
    if (!sweep) return;
    pthread_mutex_lock(&sweep->lock);
    cwist_websocket_async **pp = &sweep->head;
    while (*pp && *pp != ws) pp = &(*pp)->sweep_next;
    if (*pp) *pp = ws->sweep_next;
    bool empty = (sweep->head == NULL);
    pthread_mutex_unlock(&sweep->lock);
    ws->sweep = NULL;
    if (empty) ws_async_sweep_mark_dead(sweep);
}

/**
 * @brief Tear down the connection.
 *
 * Single owner of destruction; every exit path funnels through here, so it is
 * called at most once per connection.  Runs on the reactor thread only (read/
 * write events, sweep, inline attach).
 *
 * Termination is subtle under the one-shot io_uring poll model: a poll
 * request still pending in the kernel holds a reference to the file, so
 * close() alone would neither free the state safely (the woken poll would
 * dispatch into freed memory) nor promptly signal the peer.  When a slot is
 * pending, termination is therefore deferred: shutdown() severs the
 * connection for the peer immediately (FIN), the pending slot is woken (or
 * canceled), and its callback performs the real teardown.  When nothing is
 * pending — e.g. the read slot that delivered a CLOSE/EOF was just consumed —
 * teardown happens right here, matching the HTTP layer's close() behavior.
 *
 * @param ws Connection to terminate. Safe to call with NULL (no-op).
 */
static void ws_async_terminate(cwist_websocket_async *ws) {
    if (!ws) return;
    ws_async_sweep_unlink(ws);
    if (cwist_reactor_is_single_slot(ws->reactor)) {
        bool armed = ws->read_armed || ws_async_write_armed(ws) || ws->read_post_armed;
        if (armed) {
            ws->closing = true;
            /* FIN now; the peer sees EOF immediately and the armed slot/post
             * performs the real teardown once woken. */
            shutdown(ws->fd, SHUT_RDWR);
            return;
        }
    } else {
        if (ws->read_armed || ws_async_write_armed(ws) || ws->read_post_armed) {
            /* shutdown() wakes every armed fd slot (and any queued post runs
             * on the next reactor tick). Each one clears its flag and the last
             * one tears the connection down; a slot is never canceled here,
             * because a readiness that beat the cancel is still delivered and
             * both slots would then free the connection. */
            ws->closing = true;
            shutdown(ws->fd, SHUT_RDWR);
            return;
        }
    }
    ws_async_teardown(ws);
}

#define WS_ASYNC_MAX_PARKED_BYTES_DEFAULT (16 * 1024 * 1024 + 10)
#define WS_ASYNC_MAX_PARKED_NODES 4096u

static size_t ws_async_park_limit(void) {
    static _Atomic long cached = -1;
    long v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *env = getenv("CWIST_WS_ASYNC_MAX_PARKED_BYTES");
        v = WS_ASYNC_MAX_PARKED_BYTES_DEFAULT;
        if (env && *env) {
            char *end = NULL;
            long parsed = strtol(env, &end, 10);
            if (end != env && *end == '\0' && parsed > 0) v = parsed;
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (size_t)v;
}

/**
 * @brief Compute the absolute parked-write deadline.
 * @return Monotonic timestamp (seconds) WS_ASYNC_PARK_DEADLINE_SEC from now.
 */
static uint32_t ws_async_park_deadline(void) {
    return cwist_fast_monotonic_sec() + WS_ASYNC_PARK_DEADLINE_SEC;
}

/* ------------------------------------------------------------------ */
/* Idle reaping                                                        */
/* ------------------------------------------------------------------ */

/**
 * @brief Read CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC: seconds a WS async connection
 * may stay event-free before the lazy reaper closes it.
 *
 * Default 300 (5 minutes); 0 disables reaping.  Cached once per process,
 * following the reactor_drain_chunk() env-knob idiom in src/sys/io/reactor.c.
 *
 * @return Idle timeout in seconds (0 means reaping disabled).
 */
static uint32_t ws_async_idle_timeout_sec(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *env = getenv("CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC");
        v = 300; /* default: 5 minutes */
        if (env && *env) {
            char *end = NULL;
            long parsed = strtol(env, &end, 10);
            if (end != env && *end == '\0' && parsed >= 0 && parsed <= INT_MAX) v = (int)parsed;
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (uint32_t)v;
}

/**
 * @brief Refresh the connection activity clock.
 *
 * Any complete frame received, any send, or any PING/PONG traffic counts as
 * activity (mirrors the HTTP conn's last_active_sec updates in
 * src/net/http/http.c).
 *
 * @param ws Connection whose last_active_sec timestamp is updated.
 */
static void ws_async_touch(cwist_websocket_async *ws) {
    ws->last_active_sec = cwist_fast_monotonic_sec();
}

/**
 * @brief Whether @p ws has been idle for more than @p timeout_sec at @p now.
 *
 * @p now may be older than last_active_sec: the sweep reads the clock once,
 * and a connection attached from another thread meanwhile stamps a later
 * second. Unsigned subtraction would wrap and reap that fresh connection,
 * so a timestamp from the future counts as active.
 */
static bool ws_async_idle_expired(const cwist_websocket_async *ws, uint32_t now,
                                  uint32_t timeout_sec) {
    uint32_t last = ws->last_active_sec;
    return last > 0 && now > last && (now - last) > timeout_sec;
}

/**
 * @brief Lazy per-event idle reaper, modeled on http_async_event_cb (http.c).
 *
 * The one-shot slot model gives each fd at most one read + one POLLOUT slot,
 * so a totally silent connection receives no events and is only reaped on its
 * first post-timeout event — the same trade-off the HTTP keep-alive reaper
 * makes.
 *
 * @param ws Connection to check.
 * @retval true The connection exceeded the idle timeout and was terminated.
 * @retval false The connection is still within the timeout (or reaping is
 *         disabled).
 */
static bool ws_async_idle_reap(cwist_websocket_async *ws) {
    uint32_t timeout_sec = ws_async_idle_timeout_sec();
    if (timeout_sec == 0) return false;
    if (ws_async_idle_expired(ws, cwist_fast_monotonic_sec(), timeout_sec)) {
        ws_async_terminate(ws);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Periodic idle sweep (one watchdog thread per reactor)                */
/* ------------------------------------------------------------------ */

/* Lazy per-event reaping (the HTTP keep-alive precedent) cannot reap a
 * totally silent connection: the one-shot slot model gives each fd at most
 * one read + one POLLOUT slot, so an idle fd fires no event.  Instead each
 * reactor that owns WS async connections gets ONE watchdog thread (plain
 * pthreads + nanosleep — portable across io_uring, epoll, and kqueue, with
 * no Linux-only timerfd).  The thread sleeps the sweep interval, then hands
 * the sweep to the reactor thread via cwist_reactor_post(); the posted
 * callback runs the same conn-list walk + terminate as the per-event reaper,
 * so all list mutation stays on the reactor thread.  The per-event reaper
 * still runs at every read/write event, so the sweep cadence only affects
 * how late a silent connection is reaped, not whether.
 *
 * Lifetime: the context is marked dead when its connection list empties
 * (terminate) or the walk finds it empty.  The watchdog notices the dead
 * flag within one 100 ms sleep slice, stops posting, and exits; the context
 * is freed by the watchdog thread alone after it exits its posting loop and
 * observes posts == 0: the callback only ever decrements the posts counter
 * (as its last touch of the context), so the watchdog can never reference
 * freed memory.  The posts counter covers the window where a post is in
 * flight while the context is being torn down; cwist_reactor_destroy()
 * drains pending posts, so the wait always terminates. */

/**
 * @brief Compute the watchdog sweep cadence.
 *
 * Half the shorter of the idle timeout and the keepalive Ping interval
 * (each when enabled), clamped to [1, 60]s, so a silent connection is reaped
 * within roughly timeout + interval and pinged within 1.5 Ping intervals.
 *
 * @param timeout_sec Idle timeout in seconds (0: disabled).
 * @param ping_sec Keepalive Ping interval in seconds (0: disabled).
 * @return Sweep interval in seconds.
 */
static uint32_t ws_async_sweep_interval(uint32_t timeout_sec, uint32_t ping_sec) {
    uint32_t base = timeout_sec;
    if (ping_sec > 0 && (base == 0 || ping_sec < base)) base = ping_sec;
    uint32_t interval = base / 2;
    if (interval < 1) interval = 1;
    if (interval > 60) interval = 60;
    return interval;
}

/**
 * @brief Release the sweep context from the watchdog thread after it has
 * exited its posting loop.
 *
 * Waits (in short slices) for any posted sweep still queued on the reactor
 * to drain, then unlinks and frees.  The context is never freed from the
 * reactor thread, so the watchdog can never touch freed memory.
 * cwist_reactor_destroy() drains pending posts, so queued callbacks always
 * run and the wait terminates.
 *
 * @param sweep Sweep context to free. Must not be NULL.
 */
static void ws_async_sweep_watchdog_free(ws_async_sweep_t *sweep) {
    const struct timespec slice = {.tv_sec = 0, .tv_nsec = 100000000L};
    for (;;) {
        pthread_mutex_lock(&sweep->lock);
        bool drained = (sweep->posts == 0);
        pthread_mutex_unlock(&sweep->lock);
        if (drained) break;
        nanosleep(&slice, NULL);
    }

    pthread_mutex_lock(&g_ws_sweeps_lock);
    ws_async_sweep_t **pp = &g_ws_sweeps;
    while (*pp && *pp != sweep) pp = &(*pp)->next;
    if (*pp) *pp = sweep->next;
    pthread_mutex_unlock(&g_ws_sweeps_lock);
    pthread_mutex_destroy(&sweep->lock);
    cwist_free(sweep);
}

/**
 * @brief Sweep tick callback; runs on the reactor thread, delivered by
 * cwist_reactor_post().
 *
 * Reaps every currently timed-out connection, then decrements the posts
 * counter; posts-- is the last touch of the context (the watchdog frees it
 * only after observing posts == 0). Marks the sweep dead when the list is
 * empty.
 *
 * @param ctx The sweep context (@p sweep pointer).
 */
/* A connection whose own Close is fully on the wire, closed outside a read
 * turn (a timer, a posted task): no read turn will tear it down unless the
 * peer sends something, so the sweep does (#1586). */
static bool ws_async_close_drained(const cwist_websocket_async *ws) {
    return ws->closed && !ws->closing && ws->park_head == NULL && !ws_async_write_armed(ws);
}

static bool ws_async_close_expired(const cwist_websocket_async *ws, uint32_t now) {
    return ws->closed && !ws->closing && ws->park_head != NULL && ws->park_deadline_sec > 0 &&
           now > ws->park_deadline_sec;
}

/* Keepalive Ping (#1577 follow-up): the async counterpart of the Ping the
 * blocking path sends while a read waits. A connection that received
 * nothing, and was not pinged, for CWIST_WS_PING_INTERVAL_SEC gets a Ping;
 * a live peer's Pong is traffic and keeps it inside the idle timeout, and
 * the Pong is consumed instead of reaching on_message. The Ping itself is
 * not activity: a peer that never answers is still reaped. */
static void ws_async_keepalive(cwist_websocket_async *ws, uint32_t now, uint32_t ping_sec) {
    if (ws->closed || ws->closing || ws->terminate_pending || ws->ping_failed) return;
    uint32_t since = ws->last_active_sec;
    if (ws->last_ping_sec > since) since = ws->last_ping_sec;
    if (now <= since || now - since < ping_sec) return;
    uint32_t last_active = ws->last_active_sec;
    int rc = ws_async_queue_frame(ws, CWIST_WS_FRAME_PING,
                                  (const uint8_t *)CWIST_WS_KEEPALIVE_PAYLOAD,
                                  CWIST_WS_KEEPALIVE_PAYLOAD_LEN);
    ws->last_active_sec = last_active;
    ws->last_ping_sec = now;
    /* A full queue (rc 1) skips this Ping; the parked-write deadline deals
     * with a peer that stopped reading. */
    if (rc < 0) ws->ping_failed = true;
}

static void ws_async_sweep_post_cb(void *ctx) {
    ws_async_sweep_t *sweep = (ws_async_sweep_t *)ctx;

    uint32_t timeout_sec = ws_async_idle_timeout_sec();
    uint32_t ping_sec = cwist_ws_internal_ping_interval_sec();
    uint32_t now = cwist_fast_monotonic_sec();
    if (ping_sec > 0) {
        /* Queueing a frame never touches the sweep list, so this walk can
         * hold the lock; a failure is reaped by the loop below. */
        pthread_mutex_lock(&sweep->lock);
        for (cwist_websocket_async *ws = sweep->head; ws; ws = ws->sweep_next)
            ws_async_keepalive(ws, now, ping_sec);
        pthread_mutex_unlock(&sweep->lock);
    }
    for (;;) {
        pthread_mutex_lock(&sweep->lock);
        cwist_websocket_async *victim = NULL;
        for (cwist_websocket_async *ws = sweep->head; ws; ws = ws->sweep_next) {
            if ((timeout_sec > 0 && ws_async_idle_expired(ws, now, timeout_sec)) ||
                ws->ping_failed || ws_async_close_drained(ws) ||
                ws_async_close_expired(ws, now)) {
                victim = ws;
                break;
            }
        }
        pthread_mutex_unlock(&sweep->lock);
        if (!victim) break;
        ws_async_terminate(victim);
    }

    pthread_mutex_lock(&sweep->lock);
    bool empty = (sweep->head == NULL);
    pthread_mutex_unlock(&sweep->lock);
    if (empty) ws_async_sweep_mark_dead(sweep);

    /* posts-- is the last touch of the context: the watchdog frees it only
     * after observing posts == 0. */
    pthread_mutex_lock(&sweep->lock);
    if (sweep->posts > 0) sweep->posts--;
    pthread_mutex_unlock(&sweep->lock);
}

/**
 * @brief Reactor destroy hook: stop sweeping a reactor that is going away.
 *
 * A connection still attached when its reactor is destroyed (a server that
 * stops with clients connected) kept the sweep alive, and the watchdog
 * posted the next sweep to the freed reactor. Every sweep of @p reactor is
 * emptied and marked dead here; a sweep already posted is drained by
 * cwist_reactor_destroy() right after this returns. The connections
 * themselves are not torn down: no reactor is left to run their callbacks.
 */
static void ws_async_reactor_gone(cwist_reactor_t *reactor) {
    pthread_mutex_lock(&g_ws_sweeps_lock);
    for (ws_async_sweep_t *s = g_ws_sweeps; s; s = s->next) {
        if (s->reactor != reactor) continue;
        pthread_mutex_lock(&s->lock);
        cwist_websocket_async *ws = s->head;
        while (ws) {
            cwist_websocket_async *next = ws->sweep_next;
            ws->sweep = NULL;
            ws->sweep_next = NULL;
            ws = next;
        }
        s->head = NULL;
        s->dead = true;
        pthread_mutex_unlock(&s->lock);
    }
    pthread_mutex_unlock(&g_ws_sweeps_lock);
}

/* Sleep the interval in 100 ms slices so dead-flag shutdown latency stays
 * low without a condvar; nanosleep is EINTR-tolerant. */
#define WS_ASYNC_SWEEP_SLICE_MS 100u

/**
 * @brief Watchdog thread body: sleep the sweep interval, then post a sweep
 * to the reactor.
 *
 * Sleeps the interval in 100 ms slices so dead-flag shutdown latency stays
 * low without a condvar; nanosleep is EINTR-tolerant.  On exit (dead flag)
 * frees the context via ws_async_sweep_watchdog_free().
 *
 * @param arg The sweep context (@p sweep pointer).
 * @return Always NULL.
 */
static void *ws_async_sweep_watchdog(void *arg) {
    ws_async_sweep_t *sweep = (ws_async_sweep_t *)arg;
    const struct timespec slice = {.tv_sec = 0, .tv_nsec = 100000000L};
    uint32_t slices = sweep->interval_sec * (1000u / WS_ASYNC_SWEEP_SLICE_MS);

    for (;;) {
        for (uint32_t i = 0; i < slices; i++) {
            nanosleep(&slice, NULL);
            pthread_mutex_lock(&sweep->lock);
            bool dead = sweep->dead;
            pthread_mutex_unlock(&sweep->lock);
            if (dead) goto out;
        }
        /* sweep->node is an intrusive link in the reactor's post stack:
         * pushing it again while the previous sweep is still queued would
         * make it point at itself and drop every post queued behind it.
         * A slow reactor (sanitizers, a long batch) simply skips a tick. */
        /* The post happens under the lock: ws_async_reactor_gone() sets
         * dead under the same lock, so once it returns this thread never
         * touches the reactor again and the reactor can be freed. */
        pthread_mutex_lock(&sweep->lock);
        bool dead = sweep->dead;
        if (!dead && sweep->posts == 0) {
            sweep->posts++;
            if (!cwist_reactor_post(sweep->reactor, &sweep->node)) sweep->posts--;
        }
        pthread_mutex_unlock(&sweep->lock);
        if (dead) goto out;
    }

out:
    /* Sole freer of the context: the watchdog is done with it, and any
     * posted sweep still queued must drain before the memory is released. */
    ws_async_sweep_watchdog_free(sweep);
    return NULL;
}

/**
 * @brief Attach @p ws to the sweep context for @p reactor, creating one if
 * needed.
 *
 * No-op when idle reaping is disabled (timeout 0) or on setup failure;
 * connections then only get the per-event reaper.  Holds g_ws_sweeps_lock ->
 * sweep->lock across lookup and link so a sweep marked dead between lookup
 * and link is never returned without linking @p ws into a live sweep.
 *
 * @param ws Connection to register with the reactor's idle sweep.
 * @param reactor Reactor whose sweep context is looked up or created.
 */
typedef enum {
    WS_ATTACH_ARM_READ = 0,
    WS_ATTACH_ARM_READ_OUT = 1,
    WS_ATTACH_ARM_POST = 2,
    WS_ATTACH_ARM_NONE = 3,
} ws_attach_arm_t;

static bool ws_async_attach_arm(cwist_websocket_async *ws, cwist_reactor_t *reactor, int fd,
                                ws_async_slot_t *slot, ws_attach_arm_t arm_mode) {
    if (arm_mode == WS_ATTACH_ARM_NONE) return true;
    if (arm_mode == WS_ATTACH_ARM_POST) {
        ws->read_post_armed = true;
        if (!cwist_reactor_post(reactor, &ws->read_post)) {
            ws->read_post_armed = false;
            return false;
        }
        return true;
    }
    bool out = (arm_mode == WS_ATTACH_ARM_READ_OUT);
    ws->read_armed = true;
    ws->read_armed_out = out;
    bool ok = out ? cwist_reactor_add_out(reactor, fd, ws_async_read_ready, slot, sizeof(*slot))
                  : cwist_reactor_add(reactor, fd, ws_async_read_ready, slot, sizeof(*slot));
    if (!ok) {
        ws->read_armed = false;
        ws->read_armed_out = false;
    }
    return ok;
}

static bool ws_async_sweep_link_and_add(cwist_websocket_async *ws, cwist_reactor_t *reactor,
                                        int fd, ws_async_slot_t *slot, ws_attach_arm_t arm_mode) {
    uint32_t timeout_sec = ws_async_idle_timeout_sec();
    uint32_t ping_sec = cwist_ws_internal_ping_interval_sec();
    if (timeout_sec == 0 && ping_sec == 0) {
        return ws_async_attach_arm(ws, reactor, fd, slot, arm_mode);
    }

    pthread_mutex_lock(&g_ws_sweeps_lock);
    for (ws_async_sweep_t *s = g_ws_sweeps; s; s = s->next) {
        /* A dead context awaiting teardown is unowned: a fresh one is
         * created so the new connection is swept.  dead is only written
         * under g_ws_sweeps_lock (mark_dead), so this read is safe. */
        if (s->reactor == reactor && !s->dead) {
            pthread_mutex_lock(&s->lock);
            ws->sweep = s;
            ws->sweep_next = s->head;
            s->head = ws;
            pthread_mutex_unlock(&g_ws_sweeps_lock);
            bool ok = ws_async_attach_arm(ws, reactor, fd, slot, arm_mode);
            if (!ok) {
                cwist_websocket_async **pp = &s->head;
                while (*pp && *pp != ws) pp = &(*pp)->sweep_next;
                if (*pp) *pp = ws->sweep_next;
                bool empty = (s->head == NULL);
                ws->sweep = NULL;
                ws->sweep_next = NULL;
                pthread_mutex_unlock(&s->lock);
                if (empty) ws_async_sweep_mark_dead(s);
                return false;
            }
            pthread_mutex_unlock(&s->lock);
            return true;
        }
    }
    ws_async_sweep_t *sweep = (ws_async_sweep_t *)cwist_alloc(sizeof(*sweep));
    if (!sweep) {
        pthread_mutex_unlock(&g_ws_sweeps_lock);
        return ws_async_attach_arm(ws, reactor, fd, slot, arm_mode);
    }
    sweep->reactor = reactor;
    sweep->interval_sec = ws_async_sweep_interval(timeout_sec, ping_sec);
    sweep->head = ws;
    sweep->dead = false;
    sweep->posts = 0;
    sweep->node.cb = ws_async_sweep_post_cb;
    sweep->node.ctx = sweep;
    sweep->next = NULL;
    pthread_mutex_init(&sweep->lock, NULL);

    ws->sweep = sweep;
    ws->sweep_next = NULL;

    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(sweep);

    pthread_mutex_lock(&sweep->lock);
    pthread_t thread;
    if (pthread_create(&thread, NULL, ws_async_sweep_watchdog, sweep) != 0) {
        ws->sweep = NULL;
        pthread_mutex_unlock(&sweep->lock);
        pthread_mutex_destroy(&sweep->lock);
        cwist_free(sweep);
        pthread_mutex_unlock(&g_ws_sweeps_lock);
        return ws_async_attach_arm(ws, reactor, fd, slot, arm_mode);
    }
    pthread_detach(thread);
    cwist_reactor_internal_set_destroy_hook(ws_async_reactor_gone);

    sweep->next = g_ws_sweeps;
    g_ws_sweeps = sweep;
    pthread_mutex_unlock(&g_ws_sweeps_lock);

    bool ok = ws_async_attach_arm(ws, reactor, fd, slot, arm_mode);
    if (!ok) {
        cwist_websocket_async **pp = &sweep->head;
        while (*pp && *pp != ws) pp = &(*pp)->sweep_next;
        if (*pp) *pp = ws->sweep_next;
        bool empty = (sweep->head == NULL);
        ws->sweep = NULL;
        ws->sweep_next = NULL;
        pthread_mutex_unlock(&sweep->lock);
        if (empty) ws_async_sweep_mark_dead(sweep);
        return false;
    }
    pthread_mutex_unlock(&sweep->lock);
    return true;
}

/* ------------------------------------------------------------------ */
/* Parked (POLLOUT-resumable) writes                                   */
/* ------------------------------------------------------------------ */

/**
 * @brief Serialize one FIN-terminated server frame (server frames are never
 * masked) into a fresh owned buffer.
 *
 * @param opcode Frame opcode.
 * @param data Payload bytes; may be NULL when len is 0 (not copied).
 * @param len Payload length in bytes.
 * @param out_total Receives the total serialized size (header + payload).
 * @return Newly allocated buffer owned by the caller, or NULL on allocation
 *         failure.
 */
static uint8_t *ws_async_serialize_frame(cwist_ws_opcode_t opcode, bool rsv1, const uint8_t *data,
                                         size_t len, size_t *out_total) {
    uint8_t head[10];
    size_t head_len = 2;

    head[0] = (uint8_t)(0x80 | (rsv1 ? 0x40 : 0x00) | (opcode & 0x0F));
    if (len < 126) {
        head[1] = (uint8_t)len;
    } else if (len < 65536) {
        head[1] = 126;
        head[2] = (uint8_t)((len >> 8) & 0xFF);
        head[3] = (uint8_t)(len & 0xFF);
        head_len += 2;
    } else {
        head[1] = 127;
        for (int i = 0; i < 8; i++) head[2 + i] = (uint8_t)(len >> ((7 - i) * 8));
        head_len += 8;
    }

    if (len > SIZE_MAX - head_len) return NULL;
    uint8_t *buf = (uint8_t *)cwist_alloc(head_len + len);
    if (!buf) return NULL;
    memcpy(buf, head, head_len);
    if (len > 0) memcpy(buf + head_len, data, len);
    *out_total = head_len + len;
    return buf;
}

/* Return: 0 drained, 1 blocked wanting WRITE, 2 blocked wanting READ (TLS), -1 error. */
static int ws_async_park_drain(cwist_websocket_async *ws, bool *made_progress) {
    *made_progress = false;
    while (ws->park_head) {
        ws_async_park_node *node = ws->park_head;
        ssize_t n = ws_async_io_send(ws, node->buf + node->off, node->len - node->off);
        if (n > 0) {
            node->off += (size_t)n;
            ws->parked_bytes -= (size_t)n;
            *made_progress = true;
            if (node->off == node->len) {
                ws->park_head = node->next;
                if (!ws->park_head) ws->park_tail = NULL;
                if (ws->parked_nodes > 0) ws->parked_nodes--;
                cwist_free(node->buf);
                cwist_free(node);
            }
            continue;
        }
        if (n == WS_TLS_NB_WANT_READ) return 2;
        if (n == WS_TLS_NB_WANT_WRITE) return 1;
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 1;
        return -1;
    }
    return 0;
}

static bool ws_async_arm_write(cwist_websocket_async *ws, int fd, int drain_rc) {
    bool want_out = (drain_rc == 1);
    if (ws_async_write_armed_for(ws, want_out)) return true;
    if (!cwist_reactor_is_single_slot(ws->reactor) && ws->read_armed &&
        ws->read_armed_out == want_out) {
        /* Multi-slot: read_ready already owns the matching event direction. */
        if (want_out)
            ws->write_want_out = true;
        else
            ws->write_want_read = true;
        return true;
    }
    ws_async_slot_t slot = {.ws = ws, .out = want_out};
    bool ok = want_out ? cwist_reactor_add_out(ws->reactor, fd, ws_async_write_ready, &slot,
                                               sizeof(slot))
                       : cwist_reactor_add(ws->reactor, fd, ws_async_write_ready, &slot,
                                           sizeof(slot));
    if (!ok) return false;
    /* On single-slot epoll, adding replaces any existing registration on fd. */
    if (cwist_reactor_is_single_slot(ws->reactor)) {
        ws->read_armed = false;
        ws->read_armed_out = false;
        ws->write_in_armed = false;
        ws->write_out_armed = false;
    }
    if (want_out)
        ws->write_out_armed = true;
    else
        ws->write_in_armed = true;
    return true;
}

/**
 * @brief Queue one frame without copying previously parked frames.
 *
 * @retval 0 The frame was fully sent or parked.
 * @retval 1 The per-connection parked-byte limit would be exceeded.
 * @retval -1 Allocation, send, or reactor registration failure.
 */
static int ws_async_queue_frame(cwist_websocket_async *ws, cwist_ws_opcode_t opcode,
                                const uint8_t *data, size_t len) {
    if (!cwist_ws_internal_send_args_valid(opcode, len)) return -1;

    /* RFC 7692: compress data messages (never control frames) when the
     * extension was negotiated for this connection. */
    uint8_t *compressed = NULL;
    bool rsv1 = false;
    if (ws->deflate && (opcode == CWIST_WS_FRAME_TEXT || opcode == CWIST_WS_FRAME_BINARY)) {
        size_t compressed_len = 0;
        int c = ws_deflate_compress_message(ws->deflate, data, len, &compressed, &compressed_len);
        if (c < 0) return -1;
        if (c > 0) {
            data = compressed;
            len = compressed_len;
            rsv1 = true;
        }
        /* c == 0: short or incompressible, sent with RSV1 clear (#1587). */
    }

    size_t frame_len = 0;
    uint8_t *frame = ws_async_serialize_frame(opcode, rsv1, data, len, &frame_len);
    cwist_free(compressed);
    if (!frame) return -1;

    size_t limit = ws_async_park_limit();
    if (ws->parked_nodes >= WS_ASYNC_MAX_PARKED_NODES || frame_len > limit ||
        ws->parked_bytes > limit - frame_len) {
        cwist_free(frame);
        return 1;
    }
    ws_async_park_node *node = (ws_async_park_node *)cwist_alloc(sizeof(*node));
    if (!node) {
        cwist_free(frame);
        return -1;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(frame);
        cwist_gc_scope_disown(node);
    }
    node->buf = frame;
    node->off = 0;
    node->len = frame_len;
    node->next = NULL;
    bool was_empty = (ws->park_head == NULL);
    if (ws->park_tail)
        ws->park_tail->next = node;
    else
        ws->park_head = node;
    ws->park_tail = node;
    ws->parked_bytes += frame_len;
    ws->parked_nodes++;

    bool made_progress = false;
    int drain_rc = ws_async_park_drain(ws, &made_progress);
    if (drain_rc < 0) {
        ws_async_park_clear(ws);
        if (ws_async_write_armed(ws)) ws->terminate_pending = true;
        return -1;
    }
    if (drain_rc == 0) {
        ws->park_deadline_sec = 0;
        ws_async_touch(ws);
        return 0;
    }

    if (was_empty || made_progress || ws->park_deadline_sec == 0)
        ws->park_deadline_sec = ws_async_park_deadline();
    bool want_out = (drain_rc == 1);
    if (ws_async_write_armed_for(ws, want_out) ||
        (want_out ? ws->write_want_out : ws->write_want_read)) {
        return 0;
    }
    if (want_out)
        ws->write_want_read = false;
    else
        ws->write_want_out = false;
    if (!ws_async_arm_write(ws, ws->fd, drain_rc)) {
        ws_async_park_clear(ws);
        if (ws_async_write_armed(ws)) ws->terminate_pending = true;
        return -1;
    }
    return 0;
}

/**
 * @brief POLLOUT (or TLS WANT_READ POLLIN) callback: resume parked frames.
 *
 * Send progress resets the parked-write deadline. When the queue drains, a
 * pending termination is performed or the read side is re-armed.
 */
static void ws_async_write_ready(int fd, void *ctx) {
    ws_async_slot_t *slot = (ws_async_slot_t *)ctx;
    cwist_websocket_async *ws = slot->ws;
    if (slot->out)
        ws->write_out_armed = false;
    else
        ws->write_in_armed = false;

    if (ws->closing) {
        /* The read slot/post or an opposite-direction write slot, when still
         * armed, wakes too and tears down. */
        if (!ws->read_armed && !ws->read_post_armed && !ws_async_write_armed(ws))
            ws_async_teardown(ws);
        return;
    }
    if (ws_async_idle_reap(ws)) return;

    bool made_progress = false;
    int drain_rc = ws_async_park_drain(ws, &made_progress);
    if (made_progress) {
        ws->park_deadline_sec = ws_async_park_deadline();
        ws_async_touch(ws);
    }
    if (drain_rc > 0 && cwist_fast_monotonic_sec() <= ws->park_deadline_sec &&
        ws_async_arm_write(ws, fd, drain_rc)) {
        return;
    }
    if (drain_rc != 0) {
        ws_async_terminate(ws);
        return;
    }
    ws->park_deadline_sec = 0;

    /* The queue drained: a Close we sent is now on the wire, so the
     * connection ends here instead of waiting for the peer (#1586). */
    if (ws->terminate_pending || ws->closed) {
        ws_async_terminate(ws);
        return;
    }
    if (!ws->read_armed && !ws->read_post_armed && !cwist_reactor_timer_armed(&ws->read_timer)) {
        if (ws->tls_read_pending) {
            ws->tls_read_pending = false;
            if (cwist_reactor_timer_arm(ws->reactor, &ws->read_timer, 0)) return;
        }
        bool want_out = ws->read_want_write;
        if (!cwist_reactor_is_single_slot(ws->reactor) && ws_async_write_armed_for(ws, want_out)) {
            return;
        }
        ws->read_want_write = false;
        ws_async_slot_t rslot = {.ws = ws, .out = want_out};
        bool ok = want_out ? cwist_reactor_add_out(ws->reactor, fd, ws_async_read_ready, &rslot,
                                                   sizeof(rslot))
                           : cwist_reactor_add(ws->reactor, fd, ws_async_read_ready, &rslot,
                                               sizeof(rslot));
        if (ok) {
            ws->read_armed = true;
            ws->read_armed_out = want_out;
        } else {
            ws_async_terminate(ws);
        }
    }
}

/**
 * @brief Send one complete WebSocket message frame on an async connection.
 *
 * May be called from the reactor thread (e.g. inside the on_message
 * callback); partial writes are parked and resumed by a POLLOUT slot.
 *
 * @param ws Async connection.
 * @param opcode Frame opcode (text, binary, PING, ...).
 * @param data Payload bytes; may be NULL when len is 0.
 * @param len Payload length in bytes.
 * @retval 0 The frame was sent or parked.
 * @retval 1 The frame was rejected because the parked-byte limit is full.
 * @retval -1 Invalid arguments, the connection is already closing/closed, or
 *         queueing failed (the connection is torn down).
 */
int cwist_websocket_async_send(cwist_websocket_async *ws, cwist_ws_opcode_t opcode,
                               const uint8_t *data, size_t len) {
    if (!ws || ws->closed || (!data && len > 0)) return -1;
    return ws_async_queue_frame(ws, opcode, data, len);
}

/**
 * @brief Initiate the WebSocket close handshake with an empty CLOSE frame.
 *
 * Idempotent: calling again on a connection already closing is a no-op.
 * The connection is torn down once the CLOSE frame has drained or, on
 * queueing failure, via a deferred termination.
 *
 * @param ws Async connection to close. Safe to call with NULL.
 */
/* Queue a sweep pass on the reactor now, so a Close sent outside a read turn
 * tears the connection down promptly instead of at the next idle sweep
 * (#1586). The posted pass runs after the current callback returns; inside
 * a read turn the turn itself has already torn the connection down by then
 * and the pass finds nothing. */
static void ws_async_sweep_kick(cwist_websocket_async *ws) {
    ws_async_sweep_t *sweep = ws->sweep;
    if (!sweep) return;
    pthread_mutex_lock(&sweep->lock);
    bool post = !sweep->dead && sweep->posts == 0;
    if (post) sweep->posts++;
    pthread_mutex_unlock(&sweep->lock);
    if (post && !cwist_reactor_post(sweep->reactor, &sweep->node)) {
        pthread_mutex_lock(&sweep->lock);
        sweep->posts--;
        pthread_mutex_unlock(&sweep->lock);
    }
}

/* Timer callback: the Close went out outside a read turn and nothing else
 * will end the connection (#1586 follow-up). A teardown already handed to
 * a pending slot (closing) finishes there. */
static void ws_async_close_timer_cb(void *ctx) {
    cwist_websocket_async *ws = (cwist_websocket_async *)ctx;
    if (ws->closing) return;
    ws_async_terminate(ws);
}

/* Our Close is on the wire. Inside a read turn or the attach, the running
 * code tears the connection down when it unwinds. Otherwise (a timer, a
 * posted task, an on_close) a zero-delay reactor timer does, so the
 * connection ends at once whether or not the idle sweep runs. The timer is
 * canceled at teardown, so it never fires into freed state. If it cannot be
 * armed, a sweep pass is the fallback. */
static void ws_async_schedule_close(cwist_websocket_async *ws) {
    ws->terminate_pending = true;
    if (ws->in_turn) return;
    if (!cwist_reactor_timer_arm(ws->reactor, &ws->close_timer, 0)) ws_async_sweep_kick(ws);
}

static void ws_async_schedule_close_deadline(cwist_websocket_async *ws) {
    uint32_t now = cwist_fast_monotonic_sec();
    uint64_t delay_sec = WS_ASYNC_PARK_DEADLINE_SEC;
    if (ws->park_deadline_sec > now)
        delay_sec = (uint64_t)(ws->park_deadline_sec - now) + 1u;
    else if (ws->park_deadline_sec > 0)
        delay_sec = 0;
    if (!cwist_reactor_timer_arm(ws->reactor, &ws->close_timer, delay_sec * 1000000ull))
        ws_async_sweep_kick(ws);
}

static void ws_async_close_finish(cwist_websocket_async *ws, int queue_rc) {
    if (queue_rc != 0) {
        if (!ws_async_write_armed(ws))
            ws_async_schedule_close(ws);
        else
            ws->terminate_pending = true;
        return;
    }
    if (ws->parked_bytes == 0) {
        /* Nothing parked: the CLOSE frame is on the wire; tear down now.  The
         * enclosing read turn (we run on the reactor thread) performs the
         * actual free via terminate_pending; outside a read turn the close
         * timer does. */
        ws_async_schedule_close(ws);
        return;
    }
    /* On multi-slot TLS, a parked write that returned WANT_READ/WANT_WRITE
     * may piggyback on the armed read slot without setting write_in_armed /
     * write_out_armed (#2171). Ensure readiness is armed and bound the close
     * wait with close_timer so teardown cannot stall indefinitely. */
    if (!ws_async_write_armed(ws) && !ws->read_armed && !ws->read_post_armed &&
        !cwist_reactor_timer_armed(&ws->read_timer)) {
        int drain_rc = ws->write_want_out ? 1 : 2;
        if (!ws_async_arm_write(ws, ws->fd, drain_rc)) {
            ws_async_schedule_close(ws);
            return;
        }
    }
    ws_async_schedule_close_deadline(ws);
}

void cwist_websocket_async_close(cwist_websocket_async *ws) {
    if (!ws || ws->closed) return;
    ws->closed = true;
    /* Best-effort CLOSE frame; failure still tears the connection down. */
    int rc = ws_async_queue_frame(ws, CWIST_WS_FRAME_CLOSE, NULL, 0);
    ws_async_close_finish(ws, rc);
}

/**
 * @brief Initiate the WebSocket close handshake with a CLOSE frame carrying
 * a status code.
 *
 * The 2-byte big-endian status code is echoed to the peer.  Idempotent:
 * calling again on a connection already closing is a no-op.  The connection
 * is torn down once the CLOSE frame has drained or, on queueing failure, via
 * a deferred termination.
 *
 * @param ws Async connection to close. Safe to call with NULL.
 * @param code RFC 6455 close status code (big-endian on the wire).
 */
cwist_reactor_t *cwist_ws_internal_async_reactor(const cwist_websocket_async *ws) {
    return ws ? ws->reactor : NULL;
}

void cwist_ws_internal_async_set_protocol_data(cwist_websocket_async *ws, void *data) {
    if (ws) ws->protocol_data = data;
}

void *cwist_ws_internal_async_protocol_data(const cwist_websocket_async *ws) {
    return ws ? ws->protocol_data : NULL;
}

void cwist_websocket_async_close_code(cwist_websocket_async *ws, uint16_t code) {
    if (!ws || ws->closed || !cwist_ws_internal_close_code_valid(code)) return;
    ws->closed = true;
    uint8_t body[2] = {(uint8_t)(code >> 8), (uint8_t)(code & 0xFF)};
    int rc = ws_async_queue_frame(ws, CWIST_WS_FRAME_CLOSE, body, sizeof(body));
    ws_async_close_finish(ws, rc);
}

/* ------------------------------------------------------------------ */
/* Incremental frame parsing (mirrors cwist_websocket_receive)         */
/* ------------------------------------------------------------------ */

/**
 * @brief Append bytes to the connection's read stash, growing by doubling.
 *
 * @param ws Connection whose stash buffer is grown.
 * @param src Bytes to append; may be NULL when len is 0.
 * @param len Number of bytes to append.
 * @retval true The bytes were appended.
 * @retval false Allocation failure; the stash is unchanged.
 */
static bool ws_async_stash_append(cwist_websocket_async *ws, const uint8_t *src, size_t len) {
    if (len == 0) return true;
    if (len > WS_ASYNC_MAX_STASH_BYTES || ws->stash_len > WS_ASYNC_MAX_STASH_BYTES - len) {
        return false;
    }
    size_t need = ws->stash_len + len;
    if (need > ws->stash_cap) {
        size_t new_cap = 4096u;
        if (ws->stash_cap) {
            new_cap = ws->stash_cap > WS_ASYNC_MAX_STASH_BYTES / 2u
                          ? WS_ASYNC_MAX_STASH_BYTES
                          : ws->stash_cap * 2u;
        }
        if (new_cap < need) new_cap = need;
        if (new_cap > WS_ASYNC_MAX_STASH_BYTES) new_cap = WS_ASYNC_MAX_STASH_BYTES;
        uint8_t *nb = (uint8_t *)cwist_alloc(new_cap);
        if (!nb) return false;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
        if (ws->stash_len) memcpy(nb, ws->stash, ws->stash_len);
        cwist_free(ws->stash);
        ws->stash = nb;
        ws->stash_cap = new_cap;
    }
    memcpy(ws->stash + ws->stash_len, src, len);
    ws->stash_len += len;
    return true;
}

/**
 * @brief Append bytes to the fragmented-message reassembly buffer, growing
 * by doubling.
 *
 * @param ws Connection whose reassembly buffer is grown.
 * @param src Fragment bytes to append; may be NULL when len is 0.
 * @param len Number of bytes to append.
 * @retval true The bytes were appended.
 * @retval false Allocation failure, or the reassembled message would exceed
 *         the connection's message limit.
 */
static bool ws_async_frag_append(cwist_websocket_async *ws, const uint8_t *src, size_t len) {
    if (ws->frag_len > ws->max_message_bytes ||
        len > ws->max_message_bytes - ws->frag_len)
        return false;
    size_t need = ws->frag_len + len + 1; /* +1 for null terminator */
    if (need > ws->frag_cap) {
        size_t new_cap = ws->frag_cap ? ws->frag_cap * 2 : 4096;
        if (new_cap < need) new_cap = need;
        uint8_t *nb = (uint8_t *)cwist_alloc(new_cap);
        if (!nb) return false;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
        if (ws->frag_len) memcpy(nb, ws->frag_buf, ws->frag_len);
        cwist_free(ws->frag_buf);
        ws->frag_buf = nb;
        ws->frag_cap = new_cap;
    }
    if (len > 0) memcpy(ws->frag_buf + ws->frag_len, src, len);
    ws->frag_len += len;
    return true;
}

/* Fail the connection with @p code (RFC 6455 section 7.1.7): queue the Close
 * before the caller tears the transport down, so the peer learns why
 * (#1510). cwist_websocket_async_close_code() is a no-op once a Close went
 * out, so the first reason wins. */
static int ws_async_fail(cwist_websocket_async *ws, uint16_t code) {
    cwist_websocket_async_close_code(ws, code);
    return -1;
}

/**
 * @brief Handle one complete, unmasked frame.
 *
 * Performs fragmented-message reassembly, answers CLOSE (echoing the status
 * code) and PING (PONG with the same payload) per RFC 6455, and delivers
 * data frames through the on_message callback, which takes ownership of the
 * delivered frame and its payload.
 *
 * @param ws Connection receiving the frame.
 * @param fin FIN flag of the frame.
 * @param opcode Frame opcode.
 * @param payload Allocated, unmasked payload; ownership is consumed (freed
 *        or handed to the on_message callback).
 * @param payload_len Payload length in bytes.
 * @retval 0 The frame was handled.
 * @retval -1 Protocol violation or allocation failure (the connection must
 *         fail).
 */
static size_t ws_async_max_compressed_bytes(const cwist_websocket_async *ws) {
    size_t limit = ws_deflate_max_inflated_bytes();
    if (ws->max_message_bytes > 0 && ws->max_message_bytes < limit)
        limit = ws->max_message_bytes;
    size_t overhead = limit / 16u + 1024u;
    return limit > SIZE_MAX - overhead ? SIZE_MAX : limit + overhead;
}

static int ws_async_process_frame(cwist_websocket_async *ws, bool fin, bool rsv1,
                                  cwist_ws_opcode_t opcode, uint8_t *payload,
                                  size_t payload_len) {
    bool is_control = (opcode >= 0x8);
    bool frame_compressed =
        rsv1 || (opcode == CWIST_WS_FRAME_CONTINUATION && ws->frag_compressed);
    bool was_compressed = rsv1;
    bool utf8_validated = false;

    /* --- Fragmented-message reassembly (RFC 6455 section 5.4) -------------- */
    if (!is_control) {
        if (opcode == CWIST_WS_FRAME_CONTINUATION) {
            if (!ws->frag_active) {
                cwist_free(payload);
                return ws_async_fail(ws, 1002);
            }
        } else {
            if (ws->frag_active) {
                cwist_free(payload);
                return ws_async_fail(ws, 1002);
            }
            if (!fin) {
                ws->frag_active = true;
                ws->frag_opcode = opcode;
                ws->frag_compressed = rsv1;
            }
        }

        if (ws->frag_active) {
            if (frame_compressed) {
                size_t max_comp = ws_async_max_compressed_bytes(ws);
                if (ws->frag_len > max_comp || payload_len > max_comp - ws->frag_len) {
                    cwist_free(payload);
                    cwist_free(ws->frag_buf);
                    ws->frag_buf = NULL;
                    ws->frag_len = ws->frag_cap = 0;
                    ws->frag_compressed = false;
                    ws->frag_active = false;
                    return ws_async_fail(ws, 1009);
                }
            }
            size_t old_len = ws->frag_len;
            if (!ws_async_frag_append(ws, payload, payload_len)) {
                cwist_free(payload);
                cwist_free(ws->frag_buf);
                ws->frag_buf = NULL;
                ws->frag_len = ws->frag_cap = 0;
                ws->frag_compressed = false;
                ws->frag_active = false;
                return ws_async_fail(ws, 1009);
            }
            cwist_free(payload);
            /* Fail fast on invalid UTF-8 in a text message instead of
             * waiting for the final fragment (RFC 6455 section 8.1).
             * On the final fragment, validate only from the last sequence
             * boundary before old_len so earlier chunks are not re-scanned. */
            if (!frame_compressed && ws->frag_opcode == CWIST_WS_FRAME_TEXT) {
                bool ok;
                if (fin) {
                    size_t start = old_len >= 3 ? old_len - 3 : 0;
                    while (start < old_len && (ws->frag_buf[start] & 0xC0) == 0x80) start++;
                    ok = cwist_ws_internal_utf8_valid(ws->frag_buf + start, ws->frag_len - start);
                    utf8_validated = ok;
                } else {
                    ok = cwist_ws_internal_utf8_append_valid(ws->frag_buf, old_len, ws->frag_len);
                }
                if (!ok) {
                    cwist_free(ws->frag_buf);
                    ws->frag_buf = NULL;
                    ws->frag_len = ws->frag_cap = 0;
                    ws->frag_active = false;
                    cwist_websocket_async_close_code(ws, 1007);
                    return -1;
                }
            }
            if (!fin) return 0;

            payload = ws->frag_buf;
            payload_len = ws->frag_len;
            payload[payload_len] = '\0';
            opcode = ws->frag_opcode;
            was_compressed = ws->frag_compressed;

            ws->frag_buf = NULL;
            ws->frag_len = ws->frag_cap = 0;
            ws->frag_compressed = false;
            ws->frag_active = false;
        }
    }

    /* --- Decompress a complete RFC 7692 message ----------------------- */
    if (!is_control && was_compressed) {
        size_t decompressed_len = 0;
        bool too_big = false;
        /* Bounded by the smaller of the route limit and
         * CWIST_WS_MAX_INFLATED_BYTES (default 4 MiB), which also bounds the
         * time this inflate holds the reactor thread (#1506). */
        uint8_t *decompressed =
            ws_deflate_decompress(ws->deflate, payload, payload_len, ws->max_message_bytes,
                                  &decompressed_len, &too_big);
        if (!decompressed) {
            cwist_free(payload);
            return ws_async_fail(ws, too_big ? 1009 : 1002);
        }
        cwist_free(payload);
        payload = decompressed;
        payload_len = decompressed_len;
        utf8_validated = false;
    }

    /* --- Deliver the complete frame ---------------------------------- */
    if (opcode == CWIST_WS_FRAME_TEXT && !utf8_validated &&
        !cwist_ws_internal_utf8_valid(payload, payload_len)) {
        cwist_websocket_async_close_code(ws, 1007);
        cwist_free(payload);
        return -1;
    }
    if (opcode == CWIST_WS_FRAME_CLOSE) {
        int close_error = cwist_ws_internal_close_error(payload, payload_len);
        if (close_error) {
            cwist_websocket_async_close_code(ws, (uint16_t)close_error);
            cwist_free(payload);
            return -1;
        }
        /* Echo the status code (first 2 bytes) back before closing, unless
         * this Close answers one we sent: RFC 6455 section 5.5.1 asks for a
         * Close in response only when none was sent before (#1586). When the
         * echo or preceding outbound frames remain parked for write readiness,
         * defer teardown until ws_async_write_ready() drains the queue. */
        int close_rc = 0;
        if (!ws->closed) {
            close_rc = ws_async_queue_frame(ws, CWIST_WS_FRAME_CLOSE, payload,
                                            (payload_len >= 2) ? 2 : 0);
        }
        cwist_free(payload);
        ws->closed = true;
        if (close_rc != 0 || !ws_async_write_armed(ws)) ws->terminate_pending = true;
        return 0;
    }
    if (opcode == CWIST_WS_FRAME_PING && !ws->closed) {
        /* RFC 6455 section 5.5.3: respond to every PING with a PONG carrying
         * the same payload (up to 125 bytes per section 5.5). After our Close
         * nothing else is sent (section 5.5.1). Close on queue overflow to
         * prevent heap amplification via empty PING floods (#2170). */
        int pong_rc = ws_async_queue_frame(ws, CWIST_WS_FRAME_PONG, payload, payload_len);
        if (pong_rc != 0) {
            cwist_free(payload);
            return ws_async_fail(ws, pong_rc == 1 ? 1008 : 1011);
        }
    }
    if (opcode == CWIST_WS_FRAME_PONG && payload_len == CWIST_WS_KEEPALIVE_PAYLOAD_LEN &&
        memcmp(payload, CWIST_WS_KEEPALIVE_PAYLOAD, CWIST_WS_KEEPALIVE_PAYLOAD_LEN) == 0) {
        /* The answer to our keepalive Ping: on_message never sees it, as on
         * the blocking path. Receiving it already counted as activity. */
        cwist_free(payload);
        return 0;
    }

    if (ws->closed || ws->terminate_pending) {
        cwist_free(payload);
        return 0;
    }

    cwist_ws_frame *frame = (cwist_ws_frame *)cwist_alloc(sizeof(cwist_ws_frame));
    if (!frame) {
        cwist_free(payload);
        return -1;
    }
    frame->fin = fin;
    frame->opcode = opcode;
    frame->payload = payload;
    frame->payload_len = payload_len;
    /* Ownership moves to the callback; it must destroy the frame. */
    ws->on_message(ws, frame, ws->user_data);
    return 0;
}

/**
 * @brief Parse as many complete frames as the stash holds.
 *
 * Partial frame bytes stay in the stash for the next read.  Enforces the
 * same RFC 6455 rules as cwist_websocket_receive() (masking, RSV bits,
 * payload caps, control-frame constraints, fragmentation sequence).
 *
 * @param ws Connection whose stash is parsed.
 * @retval 0 All complete frames were consumed.
 * @retval -1 Protocol violation or allocation failure.
 */
static int ws_async_check_partial_text(cwist_websocket_async *ws, const uint8_t *base,
                                       size_t avail, size_t hdr, cwist_ws_opcode_t opcode) {
    bool compressed = (base[0] & 0x40) != 0 ||
                      (opcode == CWIST_WS_FRAME_CONTINUATION && ws->frag_compressed);
    bool text = !compressed &&
                (opcode == CWIST_WS_FRAME_TEXT ||
                 (opcode == CWIST_WS_FRAME_CONTINUATION && ws->frag_active &&
                  ws->frag_opcode == CWIST_WS_FRAME_TEXT));
    if (!text || avail <= hdr + 4) return 0;
    size_t have = avail - hdr - 4;
    if (have <= ws->part_checked) return 0;
    if (ws->part_checked == 0) {
        ws->part_utf8.pend_len = 0;
        if (opcode == CWIST_WS_FRAME_CONTINUATION)
            cwist_ws_internal_utf8_stream_seed(&ws->part_utf8, ws->frag_buf, ws->frag_len);
    }
    const uint8_t *mask = base + hdr;
    const uint8_t *src = base + hdr + 4;
    uint8_t chunk[256];
    for (size_t i = ws->part_checked; i < have;) {
        size_t n = have - i < sizeof(chunk) ? have - i : sizeof(chunk);
        cwist_ws_unmask_copy(chunk, src + i, n, mask, i);
        if (!cwist_ws_internal_utf8_stream_feed(&ws->part_utf8, chunk, n)) {
            cwist_websocket_async_close_code(ws, 1007);
            return -1;
        }
        i += n;
    }
    ws->part_checked = have;
    return 0;
}

static int ws_async_feed(cwist_websocket_async *ws) {
    size_t off = 0;

    while (ws->stash_len - off >= 2) {
        if (ws->closed || ws->terminate_pending) break;
        const uint8_t *base = ws->stash + off;
        bool fin = (base[0] & 0x80) != 0;
        cwist_ws_opcode_t opcode = base[0] & 0x0F;
        if (opcode != CWIST_WS_FRAME_CONTINUATION && opcode != CWIST_WS_FRAME_TEXT &&
            opcode != CWIST_WS_FRAME_BINARY && opcode != CWIST_WS_FRAME_CLOSE &&
            opcode != CWIST_WS_FRAME_PING && opcode != CWIST_WS_FRAME_PONG)
            return ws_async_fail(ws, 1002);

        /* RFC 6455 section 5.2: RSV1..RSV3 are 0 unless an extension defines
         * them.  permessage-deflate (RFC 7692) uses RSV1 on the first frame of
         * a compressed data message; RSV2/RSV3 stay reserved. */
        bool rsv1 = (base[0] & 0x40) != 0;
        if (base[0] & 0x30) return ws_async_fail(ws, 1002);
        if (rsv1 && (!ws->deflate ||
                     (opcode != CWIST_WS_FRAME_TEXT && opcode != CWIST_WS_FRAME_BINARY)))
            return ws_async_fail(ws, 1002);

        /* Client-to-server frames must be masked per RFC 6455 section 5.3. */
        if (!(base[1] & 0x80)) return ws_async_fail(ws, 1002);

        uint64_t payload_len = base[1] & 0x7F;
        size_t hdr = 2;
        if (payload_len == 126) {
            if (ws->stash_len - off < 4) break;
            payload_len = ((uint64_t)base[2] << 8) | (uint64_t)base[3];
            if (payload_len < 126) return ws_async_fail(ws, 1002);
            hdr = 4;
        } else if (payload_len == 127) {
            if (ws->stash_len - off < 10) break;
            const uint8_t *e = base + 2;
            payload_len = ((uint64_t)e[0] << 56) | ((uint64_t)e[1] << 48) | ((uint64_t)e[2] << 40) |
                          ((uint64_t)e[3] << 32) | ((uint64_t)e[4] << 24) | ((uint64_t)e[5] << 16) |
                          ((uint64_t)e[6] << 8) | (uint64_t)e[7];
            /* RFC 6455 section 5.2: the most significant bit MUST be 0. */
            if (payload_len < 65536 || (payload_len >> 63)) return ws_async_fail(ws, 1002);
            hdr = 10;
        }

        /* Reject frames that would force a huge allocation before any
         * payload is read (OOM DoS vector). Also bound compressed input
         * before buffering/inflating to prevent empty-block CPU DoS (#2175). */
        bool is_control_early = (opcode >= 0x8);
        if (!is_control_early) {
            if (payload_len > WS_ASYNC_MAX_PAYLOAD_BYTES || payload_len > ws->max_message_bytes)
                return ws_async_fail(ws, 1009);
            bool compressed_early =
                rsv1 || (opcode == CWIST_WS_FRAME_CONTINUATION && ws->frag_active &&
                         ws->frag_compressed);
            if (compressed_early) {
                size_t max_comp = ws_async_max_compressed_bytes(ws);
                if (payload_len > max_comp ||
                    (opcode == CWIST_WS_FRAME_CONTINUATION &&
                     ws->frag_len > max_comp - payload_len))
                    return ws_async_fail(ws, 1009);
            }
        }

        /* RFC 6455 section 5.5: control frames MUST NOT carry more than 125
         * bytes and MUST NOT be fragmented. */
        if (is_control_early && (payload_len > 125 || !fin)) return ws_async_fail(ws, 1002);

        size_t total = hdr + 4 + (size_t)payload_len;
        if (ws->stash_len - off < total) {
            /* Partial frame: wait for more, but check the text bytes that
             * are already here so invalid UTF-8 fails at once. */
            if (ws_async_check_partial_text(ws, base, ws->stash_len - off, hdr, opcode) != 0)
                return -1;
            break;
        }
        ws->part_checked = 0;

        const uint8_t *mask = base + hdr;
        const uint8_t *src = base + hdr + 4;
        uint8_t *payload = NULL;
        if (payload_len > 0) {
            payload = (uint8_t *)cwist_alloc((size_t)payload_len + 1);
            if (!payload) return ws_async_fail(ws, 1011);
            cwist_ws_unmask_copy(payload, src, (size_t)payload_len, mask, 0);
            payload[payload_len] = '\0';
        }

        off += total;
        if (ws_async_process_frame(ws, fin, rsv1, opcode, payload, (size_t)payload_len) != 0)
            return -1;
        /* The CLOSE handler or callback close marks the connection closed /
         * for teardown; keep parsing nothing further. */
        if (ws->closed || ws->terminate_pending) break;
    }

    if (off > 0) {
        memmove(ws->stash, ws->stash + off, ws->stash_len - off);
        ws->stash_len -= off;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Reactor integration                                                 */
/* ------------------------------------------------------------------ */

/**
 * @brief Read-event callback: drain the socket, feed the incremental parser,
 * and re-arm the one-shot read slot.
 *
 * Handles deferred termination (closing flag) first, then the lazy idle
 * reaper, then drains everything the kernel has without blocking.  EOF,
 * recv errors, protocol violations from the parser, and a CLOSE requested
 * from the on_message callback all converge on ws_async_terminate().  Runs
 * on the reactor thread.
 *
 * @param fd The connection's socket fd.
 * @param ctx Reactor slot payload (ws_async_slot_t holding the connection).
 */
static void ws_async_read_post_cb(void *ctx) {
    cwist_websocket_async *ws = (cwist_websocket_async *)ctx;
    ws->read_post_armed = false;
    if (ws->closing) {
        if (!ws->read_armed && !ws_async_write_armed(ws)) ws_async_teardown(ws);
        return;
    }
    if (ws->read_armed) return;
    ws_async_slot_t slot = {.ws = ws};
    ws_async_read_ready(ws->fd, &slot);
}

static void ws_async_read_timer_cb(void *ctx) {
    cwist_websocket_async *ws = (cwist_websocket_async *)ctx;
    if (ws->closing || ws->read_armed) return;
    ws_async_slot_t slot = {.ws = ws};
    ws_async_read_ready(ws->fd, &slot);
}

static void ws_async_read_ready(int fd, void *ctx) {
    ws_async_slot_t *slot = (ws_async_slot_t *)ctx;
    cwist_websocket_async *ws = slot->ws;
    uint8_t buf[WS_ASYNC_READ_CHUNK];
    bool eof = false, err = false, got_bytes = false, read_want_write = false;

    ws->read_armed = false;
    ws->read_armed_out = false;

    /* Deferred termination (sweep reap / async_close with slots pending):
     * shutdown() already signalled the peer. The last woken slot performs
     * the real teardown; with a write slot or read post still armed, that one does. */
    if (ws->closing) {
        if (!ws_async_write_armed(ws) && !ws->read_post_armed) ws_async_teardown(ws);
        return;
    }

    /* Lazy idle reaper (mirrors http_async_event_cb): checked before any
     * work so an event arriving after the deadline closes the connection
     * without touching the stash. */
    if (ws_async_idle_reap(ws)) return;

    /* Multi-slot: a parked TLS write may have piggybacked on our armed slot. */
    if (ws->write_want_read || ws->write_want_out) {
        ws->write_want_read = false;
        ws->write_want_out = false;
        bool made_progress = false;
        int drain_rc = ws_async_park_drain(ws, &made_progress);
        if (made_progress) {
            ws->park_deadline_sec = ws_async_park_deadline();
            ws_async_touch(ws);
        }
        if (drain_rc < 0) {
            ws_async_terminate(ws);
            return;
        }
        if (drain_rc > 0) {
            if (cwist_fast_monotonic_sec() > ws->park_deadline_sec ||
                !ws_async_arm_write(ws, fd, drain_rc)) {
                ws_async_terminate(ws);
                return;
            }
            if (drain_rc == 2) return; /* write slot now owns POLLIN */
        } else {
            ws->park_deadline_sec = 0;
            if (ws->terminate_pending || ws->closed) {
                ws_async_terminate(ws);
                return;
            }
        }
    }

    /* A Close sent from on_message is handled by this turn below. */
    ws->in_turn = true;

    /* Drain up to WS_ASYNC_READ_BUDGET per reactor turn so a single
     * continuously readable client cannot starve other connections on this
     * worker. Feed after each chunk so invalid or oversized frames are
     * rejected immediately instead of growing the stash until EAGAIN. */
    size_t drained = 0;
    while (!ws->closed && !ws->terminate_pending && drained < WS_ASYNC_READ_BUDGET) {
        if (ws->stash_len >= WS_ASYNC_MAX_STASH_BYTES) {
            cwist_websocket_async_close_code(ws, 1009);
            break;
        }
        size_t want = sizeof(buf);
        size_t budget_left = WS_ASYNC_READ_BUDGET - drained;
        size_t stash_room = WS_ASYNC_MAX_STASH_BYTES - ws->stash_len;
        if (want > budget_left) want = budget_left;
        if (want > stash_room) want = stash_room;
        ssize_t n = ws_async_io_recv(ws, buf, want);
        if (n > 0) {
            got_bytes = true;
            drained += (size_t)n;
            if (!ws_async_stash_append(ws, (const uint8_t *)buf, (size_t)n)) {
                cwist_websocket_async_close_code(ws, 1011);
                break;
            }
            if (ws_async_feed(ws) != 0) {
                if (!ws->closed) err = true;
                break;
            }
            if (ws->closed || ws->terminate_pending) break;
            continue;
        }
        if (n == 0) {
            eof = true;
            break;
        }
        if (n == WS_TLS_NB_WANT_READ) break;
        if (n == WS_TLS_NB_WANT_WRITE) {
            read_want_write = true;
            break;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        err = true;
        break;
    }

    /* Bytes on the wire (and therefore every complete frame, PING/PONG
     * included) count as activity for the idle reaper. */
    if (got_bytes && !err && !eof) ws_async_touch(ws);
    ws->in_turn = false;

    /* CLOSE-from-peer, async_close() from the callback, EOF and errors all
     * converge here: tear the connection down exactly once. */
    if (err || eof || ws->terminate_pending) {
        ws_async_terminate(ws);
        return;
    }
    if (ws->closed) {
        if (!ws_async_write_armed(ws)) ws_async_terminate(ws);
        return;
    }

    /* On TLS, hitting the turn budget may leave decrypted bytes inside the
     * TLS record buffer that epoll/poll will not report: resume via a zero-ms
     * reactor timer instead of waiting on fd readiness. */
    if (drained >= WS_ASYNC_READ_BUDGET && ws->tls) {
        if (cwist_reactor_timer_arm(ws->reactor, &ws->read_timer, 0)) return;
    }

    /* One-shot slot consumed: preserve any active write slot on single-slot
     * epoll (or matching-direction write slot on multi-slot) and arm the
     * direction requested by TLS/socket readiness. */
    if (read_want_write) {
        if ((cwist_reactor_is_single_slot(ws->reactor) && ws_async_write_armed(ws)) ||
            (!cwist_reactor_is_single_slot(ws->reactor) && ws->write_out_armed)) {
            ws->read_want_write = true;
        } else {
            ws_async_slot_t rslot = {.ws = ws, .out = true};
            if (!cwist_reactor_add_out(ws->reactor, fd, ws_async_read_ready, &rslot,
                                       sizeof(rslot))) {
                ws_async_terminate(ws);
                return;
            }
            ws->read_armed = true;
            ws->read_armed_out = true;
        }
    } else {
        if ((!cwist_reactor_is_single_slot(ws->reactor) || !ws_async_write_armed(ws)) &&
            !ws->write_in_armed) {
            ws_async_slot_t rslot = {.ws = ws, .out = false};
            if (!cwist_reactor_add(ws->reactor, fd, ws_async_read_ready, &rslot, sizeof(rslot))) {
                ws_async_terminate(ws);
                return;
            }
            ws->read_armed = true;
            ws->read_armed_out = false;
        }
    }
}

/**
 * @brief Attach an upgraded, HTTP-connection-owned fd to the reactor as an
 * async WebSocket connection.
 *
 * Sets the fd non-blocking, feeds any bytes already read past the upgrade
 * request through the parser (delivery can happen inline here, including a
 * close from the on_message callback), arms the one-shot read slot, and
 * joins the reactor's idle sweep. On any failure the fd is closed and all
 * state is freed. If on_open ran, on_close balances it before this returns.
 *
 * @param fd Upgraded socket fd (owned by the new connection on success).
 * @param reactor Reactor to register the fd with.
 * @param on_message Callback invoked per complete message; takes ownership
 *        of the delivered frame. Must not be NULL.
 * @param on_close Optional callback invoked exactly once during teardown.
 * @param user_data Opaque pointer passed back to both callbacks.
 * @param initial Bytes already read past the upgrade request; may be NULL.
 * @param initial_len Number of bytes in initial.
 * @return The new async connection, or NULL on invalid arguments or failure
 *         (fd is closed in the latter case).
 */
static cwist_websocket_async *ws_async_attach_common(
    int fd, void *tls, const cwist_ws_async_tls_ops *tls_ops, cwist_reactor_t *reactor,
    cwist_ws_on_message_t on_message, cwist_ws_on_open_t on_open, cwist_ws_on_close_t on_close,
    void *user_data, const uint8_t *initial, size_t initial_len, size_t max_message_bytes,
    const cwist_http_request *req) {
    /* Take the permessage-deflate decision the upgrade response parked for
     * this fd first, so no failure path below can leave it behind (#1507). */
    ws_deflate_negotiation neg;
    bool have_neg = ws_deflate_pending_take(fd, &neg);
    if (fd < 0 || !reactor || !on_message) {
        ws_async_close_transport(fd, tls, tls_ops);
        return NULL;
    }

    cwist_websocket_async *ws = (cwist_websocket_async *)cwist_alloc(sizeof(*ws));
    if (!ws) {
        ws_async_close_transport(fd, tls, tls_ops);
        return NULL;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(ws);
    ws->fd = fd;
    ws->tls = tls;
    ws->tls_ops = tls_ops;
    ws->deflate = NULL;
    ws->reactor = reactor;
    ws->on_message = on_message;
    ws->on_close = on_close;
    ws->user_data = user_data;
    ws->protocol_data = NULL;
    ws->stash = NULL;
    ws->stash_len = ws->stash_cap = 0;
    ws->max_message_bytes = max_message_bytes ? max_message_bytes : WS_ASYNC_MAX_MESSAGE_BYTES;
    ws->frag_buf = NULL;
    ws->frag_len = ws->frag_cap = 0;
    ws->frag_opcode = CWIST_WS_FRAME_CONTINUATION;
    ws->frag_active = false;
    ws->frag_compressed = false;
    ws->part_checked = 0;
    ws->part_utf8.pend_len = 0;
    ws->park_head = ws->park_tail = NULL;
    ws->parked_bytes = 0;
    ws->parked_nodes = 0;
    ws->park_deadline_sec = 0;
    ws->last_active_sec = cwist_fast_monotonic_sec();
    ws->last_ping_sec = 0;
    ws->request = NULL;
    cwist_reactor_timer_init(&ws->close_timer, ws_async_close_timer_cb, ws);
    cwist_reactor_timer_init(&ws->read_timer, ws_async_read_timer_cb, ws);
    ws->read_post.cb = ws_async_read_post_cb;
    ws->read_post.ctx = ws;
    ws->in_turn = true; /* until attach returns */
    ws->ping_failed = false;
    ws->sweep = NULL;
    ws->sweep_next = NULL;
    ws->closed = false;
    ws->closing = false;
    ws->terminate_pending = false;
    ws->read_armed = false;
    ws->read_armed_out = false;
    ws->write_in_armed = false;
    ws->write_out_armed = false;
    ws->read_post_armed = false;
    ws->read_want_write = false;
    ws->write_want_read = false;
    ws->write_want_out = false;
    ws->tls_read_pending = false;

    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);

    /* Build the codec for the decision taken above, and keep the upgrade
     * request, before any callback can run. */
    if (have_neg && neg.enabled) {
        ws->deflate = ws_deflate_create(&neg);
        if (!ws->deflate) {
            ws_async_close_transport(fd, tls, tls_ops);
            cwist_free(ws);
            return NULL;
        }
    }
    if (req) {
        ws->request = cwist_ws_internal_request_copy(req);
        if (!ws->request) {
            ws_async_close_transport(fd, tls, tls_ops);
            ws_async_free(ws);
            return NULL;
        }
    }

    bool opened = on_open != NULL;
    if (on_open) on_open(ws, user_data);
    bool fail = false;
    if (initial_len > 0 && !ws->closed && !ws->terminate_pending) {
        if (!ws_async_stash_append(ws, initial, initial_len)) fail = true;
        if (!fail && ws_async_feed(ws) != 0 && !ws->closed) fail = true;
    }
    /* TLS may already hold decrypted records that no fd event will report:
     * read them before the first reactor wait, capped at WS_ASYNC_READ_BUDGET
     * so a pipelining client cannot starve the reactor worker (#1862). */
    size_t tls_drained = 0;
    bool tls_read_want_write = false;
    while (tls && !fail && !ws->closed && !ws->terminate_pending &&
           tls_drained < WS_ASYNC_READ_BUDGET) {
        if (ws->stash_len >= WS_ASYNC_MAX_STASH_BYTES) {
            cwist_websocket_async_close_code(ws, 1009);
            break;
        }
        uint8_t buf[WS_ASYNC_READ_CHUNK];
        size_t want = sizeof(buf);
        size_t budget_left = WS_ASYNC_READ_BUDGET - tls_drained;
        size_t stash_room = WS_ASYNC_MAX_STASH_BYTES - ws->stash_len;
        if (want > budget_left) want = budget_left;
        if (want > stash_room) want = stash_room;
        ssize_t n = ws_async_io_recv(ws, buf, want);
        if (n > 0) {
            tls_drained += (size_t)n;
            if (!ws_async_stash_append(ws, buf, (size_t)n)) {
                cwist_websocket_async_close_code(ws, 1011);
                break;
            }
            if (ws_async_feed(ws) != 0) {
                if (!ws->closed) fail = true;
                break;
            }
            continue;
        }
        if (n == WS_TLS_NB_WANT_READ) break;
        if (n == WS_TLS_NB_WANT_WRITE) {
            tls_read_want_write = true;
            break;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        fail = true;
    }
    if (fail || ws->terminate_pending || (ws->closed && !ws_async_write_armed(ws))) {
        if (opened && on_close) on_close(ws, user_data);
        if (ws_async_write_armed(ws)) {
            /* The armed write slot still fires, even after a cancel that
             * its readiness beat, so it must find the connection: hand it
             * the teardown. on_close already ran above. */
            ws->on_close = NULL;
            ws->closing = true;
            shutdown(fd, SHUT_RDWR);
            return NULL;
        }
        /* Ownership of a TLS connection moved here, on failure too. */
        if (tls)
            tls_ops->close(tls);
        else
            close(fd);
        ws_async_free(ws);
        return NULL;
    }

    /* No callback runs from here until the slot is armed. Clear in_turn
     * before the sweep can see ws: once it is linked and the slot is added,
     * only the reactor thread may touch ws, and attach may run on another
     * thread. */
    ws->in_turn = false;
    ws_attach_arm_t arm_mode = WS_ATTACH_ARM_READ;
    if (ws->closed && ws_async_write_armed(ws)) {
        /* A Close frame from on_open or an inline callback is parked: do not
         * arm reads; ws_async_write_ready will terminate once it drains. */
        arm_mode = WS_ATTACH_ARM_NONE;
    } else if (cwist_reactor_is_single_slot(reactor) && ws_async_write_armed(ws)) {
        /* Preserve the already-armed single-slot epoll write registration
         * (e.g. from on_open or inline initial frame send); ws_async_write_ready
         * will drain queued frames and then arm read (#1862). */
        arm_mode = WS_ATTACH_ARM_NONE;
        if (tls && tls_drained >= WS_ASYNC_READ_BUDGET)
            ws->tls_read_pending = true;
        else if (tls_read_want_write)
            ws->read_want_write = true;
    } else if (tls && tls_drained >= WS_ASYNC_READ_BUDGET) {
        arm_mode = WS_ATTACH_ARM_POST;
    } else if (tls_read_want_write) {
        if (ws->write_out_armed) {
            ws->read_want_write = true;
            arm_mode = WS_ATTACH_ARM_NONE;
        } else {
            arm_mode = WS_ATTACH_ARM_READ_OUT;
        }
    } else if (ws->write_in_armed) {
        /* Multi-slot: write slot already owns POLLIN for TLS WANT_READ. */
        arm_mode = WS_ATTACH_ARM_NONE;
    }

    ws_async_slot_t slot = {.ws = ws};
    if (!ws_async_sweep_link_and_add(ws, reactor, fd, &slot, arm_mode)) {
        /* A Close from on_close must not arm the timer: ws is freed below. */
        ws->in_turn = true;
        if (opened && on_close) on_close(ws, user_data);
        if (ws_async_write_armed(ws)) {
            /* The armed write slot still fires: hand it the teardown.
             * on_close already ran above. */
            ws->on_close = NULL;
            ws->closing = true;
            shutdown(fd, SHUT_RDWR);
            return NULL;
        }
        ws_async_close_transport(fd, tls, tls_ops);
        ws_async_free(ws);
        return NULL;
    }
    return ws;
}

cwist_websocket_async *cwist_websocket_async_attach_full(
    int fd, cwist_reactor_t *reactor, cwist_ws_on_message_t on_message,
    cwist_ws_on_open_t on_open, cwist_ws_on_close_t on_close, void *user_data,
    const uint8_t *initial, size_t initial_len, size_t max_message_bytes,
    const cwist_http_request *req) {
    return ws_async_attach_common(fd, NULL, NULL, reactor, on_message, on_open, on_close,
                                  user_data, initial, initial_len, max_message_bytes, req);
}

cwist_websocket_async *cwist_websocket_async_attach_tls(
    int fd, void *tls, const cwist_ws_async_tls_ops *tls_ops, cwist_reactor_t *reactor,
    cwist_ws_on_message_t on_message, cwist_ws_on_open_t on_open, cwist_ws_on_close_t on_close,
    void *user_data, const uint8_t *initial, size_t initial_len, size_t max_message_bytes,
    const cwist_http_request *req) {
    return ws_async_attach_common(fd, tls, tls_ops, reactor, on_message, on_open, on_close,
                                  user_data, initial, initial_len, max_message_bytes, req);
}

const cwist_http_request *cwist_websocket_async_request(const cwist_websocket_async *ws) {
    return ws ? ws->request : NULL;
}

cwist_websocket_async *cwist_websocket_async_attach_ex(int fd, cwist_reactor_t *reactor,
                                                       cwist_ws_on_message_t on_message,
                                                       cwist_ws_on_close_t on_close,
                                                       void *user_data, const uint8_t *initial,
                                                       size_t initial_len) {
    return cwist_websocket_async_attach_full(fd, reactor, on_message, NULL, on_close, user_data,
                                             initial, initial_len, 0, NULL);
}

void cwist_websocket_async_debug_sweeps(FILE *out) {
    uint32_t now = cwist_fast_monotonic_sec();
    pthread_mutex_lock(&g_ws_sweeps_lock);
    for (ws_async_sweep_t *s = g_ws_sweeps; s; s = s->next) {
        pthread_mutex_lock(&s->lock);
        size_t n = 0;
        uint32_t oldest = 0;
        for (cwist_websocket_async *ws = s->head; ws; ws = ws->sweep_next) {
            n++;
            if (oldest == 0 || ws->last_active_sec < oldest) oldest = ws->last_active_sec;
        }
        fprintf(out, "sweep %p: dead=%d posts=%u interval=%us conns=%zu oldest=%u now=%u\n",
                (void *)s, (int)s->dead, s->posts, s->interval_sec, n, oldest, now);
        pthread_mutex_unlock(&s->lock);
    }
    pthread_mutex_unlock(&g_ws_sweeps_lock);
}

size_t cwist_websocket_async_buffered_amount(const cwist_websocket_async *ws) {
    return ws ? ws->parked_bytes : 0;
}

/**
 * @brief Attach an upgraded fd to the reactor as an async WebSocket
 * connection (no on_close callback variant).
 *
 * Thin boolean wrapper around cwist_websocket_async_attach_ex().
 *
 * @param fd Upgraded socket fd (owned by the new connection on success).
 * @param reactor Reactor to register the fd with.
 * @param on_message Callback invoked per complete message. Must not be NULL.
 * @param user_data Opaque pointer passed back to the callback.
 * @param initial Bytes already read past the upgrade request; may be NULL.
 * @param initial_len Number of bytes in initial.
 * @retval true The connection was attached and the read slot armed.
 * @retval false Invalid arguments or failure (fd is closed).
 */
bool cwist_websocket_async_attach(int fd, cwist_reactor_t *reactor,
                                  cwist_ws_on_message_t on_message, void *user_data,
                                  const uint8_t *initial, size_t initial_len) {
    return cwist_websocket_async_attach_ex(fd, reactor, on_message, NULL, user_data, initial,
                                           initial_len) != NULL;
}
