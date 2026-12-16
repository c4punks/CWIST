#ifndef __CWIST_SYS_IO_REACTOR_H__
#define __CWIST_SYS_IO_REACTOR_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*cwist_reactor_cb_t)(int fd, void *ctx);

typedef struct cwist_reactor cwist_reactor_t;

/* Per-event inline payload capacity. The reactor copies the caller's
 * payload into a pooled, zero-initialized slot at add/mod time, so the
 * callback never depends on caller stack or heap lifetime. */
#define CWIST_REACTOR_PAYLOAD_SIZE 64

cwist_reactor_t *cwist_reactor_create(void);
void cwist_reactor_destroy(cwist_reactor_t *reactor);

/* cb receives a pointer to the slot's inline payload (the copied bytes),
 * never NULL. Slots are zeroed on checkout, preserving calloc semantics. */
bool cwist_reactor_add(cwist_reactor_t *reactor, int fd, cwist_reactor_cb_t cb, const void *payload,
                       size_t payload_size);
/* Same one-shot slot model as cwist_reactor_add, but the callback fires on
 * write-readiness (POLLOUT/EPOLLOUT/EVFILT_WRITE) instead of read-readiness.
 * Used by the parked-response writer to resume a partial send. */
bool cwist_reactor_add_out(cwist_reactor_t *reactor, int fd, cwist_reactor_cb_t cb,
                           const void *payload, size_t payload_size);
bool cwist_reactor_mod(cwist_reactor_t *reactor, int fd, cwist_reactor_cb_t cb, const void *payload,
                       size_t payload_size);
bool cwist_reactor_del(cwist_reactor_t *reactor, int fd);

void cwist_reactor_run(cwist_reactor_t *reactor);
void cwist_reactor_stop(cwist_reactor_t *reactor);

/**
 * @brief Keep a reactor running when the process-wide shutdown flag clears.
 *
 * By default cwist_reactor_run() returns for either of two reasons:
 * cwist_reactor_stop() was called on the reactor, or the global running
 * flag (g_cwist_running in cwist/sys/app/shutdown.h, cleared by SIGTERM,
 * SIGINT and cwist_shutdown_request()) went to zero. The second is right
 * for a reactor that should die with the server and wrong for one that
 * still has work to finish: its run loop returns with connections attached
 * and their close callbacks never run.
 *
 * After this call the reactor ignores the global flag and
 * cwist_reactor_run() returns only on cwist_reactor_stop(). The C1M HTTP
 * workers use it to finish in-flight responses during the shutdown drain. A
 * reactor created by application or binding code needs it for the same
 * reason, to follow the teardown order below.
 *
 * Call it before cwist_reactor_run(), from the thread that sets the reactor
 * up: it writes a plain flag that the run loop reads without
 * synchronization. It cannot be undone. Nothing is owned or retained.
 *
 * Teardown order for a reactor with attached connections. A reactor only
 * maps descriptors to one-shot callbacks; it does not know which
 * connections are attached to it, so there is no call that closes them all,
 * and cwist_reactor_destroy() neither closes descriptors nor runs any
 * close callback. Whoever attaches connections (for example with
 * cwist_graphql_ws_attach()) tears them down, in this order:
 *
 * 1. Stop attaching new connections.
 * 2. End every attached connection while the reactor is still running, so
 *    that its close callback runs on the run thread and releases its
 *    state: close it from the run thread (a posted task or a timer may
 *    call cwist_websocket_async_close()), or let the peer close it.
 * 3. Once the last close callback has returned, call cwist_reactor_stop().
 *    It may be called from any thread; the run loop notices within one
 *    poll wait (100 ms at most).
 * 4. Join the thread that called cwist_reactor_run().
 * 5. Call cwist_reactor_destroy(), then release what the connections
 *    referred to (a cwist_graphql_ws_t with cwist_graphql_ws_destroy()).
 *
 * Destroying a reactor that still has connections attached leaks their
 * state and descriptors, and their close callbacks never run. For async
 * WebSocket connections it is also a use after free: unless both
 * CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC and CWIST_WS_PING_INTERVAL_SEC are 0, a
 * watchdog thread keeps posting the idle sweep to the reactor for as long
 * as one of its connections exists.
 *
 * @param reactor Reactor to configure; NULL is ignored.
 */
void cwist_reactor_ignore_global_shutdown(cwist_reactor_t *reactor);

/* Foreign-thread completion posting: cwist_reactor_post pushes a node onto a
 * Treiber MPSC stack and wakes the reactor's run thread through an internal
 * eventfd (Linux) / pipe (BSD/macOS).  The run thread drains the stack and
 * invokes each node's callback on the owner thread.  The node is caller-owned
 * (typically embedded in the completion object) and may be recycled once its
 * callback has run. */
typedef struct cwist_reactor_post {
    struct cwist_reactor_post *next;
    void (*cb)(void *ctx);
    void *ctx;
} cwist_reactor_post_t;

bool cwist_reactor_post(cwist_reactor_t *reactor, cwist_reactor_post_t *node);

/* One-shot timers run on the reactor's run thread.  The timer is caller-owned
 * (typically embedded in the object it belongs to); the reactor keeps a
 * min-heap of armed timers and shortens its poll wait to the earliest
 * deadline, so an idle reactor with no armed timers never wakes for them.
 *
 * Arm, cancel and the callback all run on the run thread (or before the
 * reactor starts running).  Re-arming from inside the callback is allowed.
 * Foreign threads reach a timer through cwist_reactor_post(). */
typedef struct cwist_reactor_timer {
    uint64_t deadline_ns; /* CLOCK_MONOTONIC */
    uint32_t heap_slot;   /* 0 when not armed, else heap index + 1 */
    void (*cb)(void *ctx);
    void *ctx;
} cwist_reactor_timer_t;

void cwist_reactor_timer_init(cwist_reactor_timer_t *timer, void (*cb)(void *ctx), void *ctx);
/* (Re-)arm @p timer to fire once after @p delay_us microseconds. */
bool cwist_reactor_timer_arm(cwist_reactor_t *reactor, cwist_reactor_timer_t *timer,
                             uint64_t delay_us);
void cwist_reactor_timer_cancel(cwist_reactor_t *reactor, cwist_reactor_timer_t *timer);
bool cwist_reactor_timer_armed(const cwist_reactor_timer_t *timer);

#ifdef __cplusplus
}
#endif

#endif
