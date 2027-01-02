/* Internal RX-uring receive path (issue #179).
 *
 * The C1M async HTTP server normally waits for readability with a one-shot
 * POLL_ADD and then drains the fd with recv().  When the reactor runs a real
 * io_uring ring, the receive wait can instead be an IORING_OP_RECV whose
 * completion IS the readiness signal: one SQE replaces the POLL+recv pair
 * and rides the existing deferred-SQE batch, so no extra io_uring_enter is
 * paid beyond what the run loop already spends.
 *
 * SQE namespace: the run loop dispatches on cqe->user_data, historically an
 * ev_ctx pointer.  RECV SQEs tag the low bit of user_data and carry the
 * connection pointer in the remaining bits:
 *
 *     user_data = (uint64_t)conn | 1
 *
 * ev_ctx pointers come from cwist_alloc (malloc-backed, so at least
 * max_align_t aligned) and can never carry the tag bit; reactor.c asserts
 * this when arming.  Multishot-accept slots (see the bottom of this header)
 * tag bit 1 instead, so the run loop can tell all three apart.
 *
 * RX-epoll: on an epoll reactor (no io_uring ring, e.g. under a seccomp
 * profile that blocks it) the same contract is served without SQEs.  The fd
 * stays registered edge-triggered (no EPOLLONESHOT) with user_data
 * fd << 1 | 1, and on readiness the reactor itself recv()s into the armed
 * buffer and reports the result through the same completion handler.  A
 * steady keep-alive request then costs one recv and one send, where the
 * one-shot path also paid an epoll_ctl re-arm.  Epoll arms are accepted on
 * the run thread only; elsewhere cwist_reactor_recv_arm returns false and the
 * caller's POLL fallback re-arms from the run thread.  Any cwist_reactor_add,
 * _mod or _del of the fd takes it back to the one-shot path.  -EAGAIN is
 * never reported: the receive stays armed until bytes, EOF or an error.
 *
 * This header is private to the build (src/sys/io); it is not installed.
 * Everything compiles to no-ops on non-Linux so callers need no ifdefs
 * beyond cheap inline checks. */
#ifndef CWIST_SYS_IO_REACTOR_RX_H
#define CWIST_SYS_IO_REACTOR_RX_H

#include <cwist/sys/io/reactor.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Called at the start of cwist_reactor_destroy(), on the destroying thread,
 * before pending posts are drained. One hook per process: the async
 * WebSocket layer sets it so that its watchdog threads stop posting to a
 * reactor that is going away. */
typedef void (*cwist_reactor_destroy_hook_fn)(cwist_reactor_t *reactor);
void cwist_reactor_internal_set_destroy_hook(cwist_reactor_destroy_hook_fn hook);

#ifdef __linux__

/* CWIST_RX_URING env gate: unset = auto (enabled), "1" = force attempt,
 * "0" = force off (legacy POLL path).  Cached after the first read.  This is
 * only the knob; per-reactor usability still requires an io_uring ring (see
 * cwist_reactor_rx_supported). */
bool cwist_rx_uring_env_enabled(void);

/* True iff this reactor can take the RX path: an io_uring reactor with
 * CWIST_RX_URING allowing it, or an epoll reactor with CWIST_RX_EPOLL
 * allowing it. */
bool cwist_reactor_rx_supported(const cwist_reactor_t *reactor);

/* Drop the epoll registration state recorded for fd.  Call on a freshly
 * accepted fd: its number may have belonged to a closed socket, and the
 * stale state would otherwise cost the first re-arm a failed epoll_ctl (and
 * must never let an RX arm for a new connection skip registration). */
void cwist_reactor_fd_forget(int fd);

/* Give up reactor's RX ownership of fd.  Call on the reactor's run thread
 * when the connection on fd closes, before control returns to the event
 * loop, so a stale event for the closed socket is not handled against the
 * slot of a new connection that reuses the fd number (issue #950). */
void cwist_reactor_rx_release(cwist_reactor_t *reactor, int fd);

/* Completion handler for tagged RECV SQEs.  conn is the untagged connection
 * pointer; res is the CQE result: byte count, 0 (EOF), -EAGAIN, or another
 * negative errno.  Invoked on the reactor owner thread while dispatching. */
typedef void (*cwist_rx_cb_t)(void *conn, int res);

/* Register the completion handler (idempotent; http.c sets it once per
 * worker reactor right after cwist_reactor_create). */
void cwist_reactor_set_rx_cb(cwist_reactor_t *reactor, cwist_rx_cb_t cb);

/* --- Pooled receive buffers (io_uring provided buffer rings, issue #1955) ---
 * Each io_uring reactor registers a provided buffer ring
 * (IORING_REGISTER_PBUF_RING, Linux 5.19+) of 4 KiB slots.  One-shot RECV
 * SQEs armed with IOSQE_BUFFER_SELECT let the kernel pick a buffer only when
 * bytes arrive, so idle keep-alive connections need no per-connection rbuf
 * stash.  Each slot exposes CWIST_RX_PBUF_SIZE - 1 bytes to the kernel so the
 * completion handler can NUL-terminate in place before parsing. */
#define CWIST_RX_PBUF_SIZE 4096u

/* True iff this reactor has an active io_uring provided buffer ring
 * (Linux 5.19+, CWIST_RX_URING enabled, CWIST_RX_PBUF not "0"). */
bool cwist_reactor_rx_pbuf_supported(const cwist_reactor_t *reactor);

/* Completion handler for RX SQEs when pooled buffers are enabled.  If has_buf
 * is true, buf points to a CWIST_RX_PBUF_SIZE-byte pool slot (bid) owned by
 * the callback until it calls cwist_reactor_rx_pbuf_return(reactor, bid).
 * Non-pooled RECV completions (if any) arrive with has_buf=false, buf=NULL. */
typedef void (*cwist_rx_pbuf_cb_t)(void *conn, int res, char *buf, uint16_t bid, bool has_buf);

void cwist_reactor_set_rx_pbuf_cb(cwist_reactor_t *reactor, cwist_rx_pbuf_cb_t cb);

/* Arm one one-shot IORING_OP_RECV with IOSQE_BUFFER_SELECT on the reactor's
 * provided buffer ring.  At most one buffer (CWIST_RX_PBUF_SIZE - 1 bytes)
 * is consumed per arm, preserving the read-ahead bound.  Returns false when
 * unsupported or on submission failure. */
bool cwist_reactor_recv_pbuf_arm(cwist_reactor_t *reactor, int fd, void *conn, uint64_t *armed_ns);

/* Return buffer @p bid back to the reactor's provided buffer ring.  Must be
 * called on the reactor's run thread, at most once per completion that had
 * has_buf=true. */
void cwist_reactor_rx_pbuf_return(cwist_reactor_t *reactor, uint16_t bid);

/* Grow the reactor's provided buffer ring by registering a larger buffer group
 * (up to an internal cap) after -ENOBUFS.  Run thread only.  Returns true if a
 * new group was registered. */
bool cwist_reactor_rx_pbuf_grow(cwist_reactor_t *reactor);

/* --- Bounded multishot receive (IORING_RECV_MULTISHOT + sqe->optlen, #1955 Step 2) ---
 * Linux 6.17+ supports bounding multishot IORING_OP_RECV with a cumulative byte
 * cap in sqe->optlen; once delivered bytes reach or exceed the cap the kernel
 * terminates the multishot op by clearing IORING_CQE_F_MORE.  Opt-in via
 * CWIST_RX_MULTISHOT=1, optional cap via CWIST_RX_MULTISHOT_LIMIT (default
 * 1 MiB, clamped to [4096, 16*1024*1024]). */
#define CWIST_RX_MULTISHOT_LIMIT_DEFAULT (1024u * 1024u)
#define CWIST_RX_MULTISHOT_LIMIT_MIN     4096u
#define CWIST_RX_MULTISHOT_LIMIT_MAX     (16u * 1024u * 1024u)

/* Completion handler with explicit IORING_CQE_F_MORE status.  While has_more
 * is true the multishot SQE remains active and may emit additional CQEs for
 * @p conn, so the caller MUST keep @p conn alive until a completion arrives
 * with has_more=false.  When has_buf is true, the caller must return @p bid
 * via cwist_reactor_rx_pbuf_return(reactor, bid) before returning. */
typedef void (*cwist_rx_pbuf_multishot_cb_t)(void *conn, int res, char *buf, uint16_t bid,
                                             bool has_buf, bool has_more);

void cwist_reactor_set_rx_pbuf_multishot_cb(cwist_reactor_t *reactor,
                                            cwist_rx_pbuf_multishot_cb_t cb);

/* True iff bounded multishot pbuf RECV is compiled in, CWIST_RX_MULTISHOT=1,
 * the reactor has an active pbuf ring, and the kernel has not disabled it via
 * runtime -EINVAL/-EOPNOTSUPP fallback. */
bool cwist_reactor_rx_pbuf_multishot_supported(const cwist_reactor_t *reactor);

/* Effective sqe->optlen byte cap (CWIST_RX_MULTISHOT_LIMIT clamped to
 * [4096, 16*1024*1024], default 1 MiB). */
uint32_t cwist_reactor_rx_pbuf_multishot_limit(void);

/* Disable bounded multishot on @p reactor (called after kernel -EINVAL or
 * -EOPNOTSUPP so subsequent arms use Step 1 one-shot pbuf RECV). */
void cwist_reactor_rx_pbuf_multishot_disable(cwist_reactor_t *reactor);

/* Arm one bounded multishot IORING_OP_RECV with IOSQE_BUFFER_SELECT and
 * sqe->optlen set to cwist_reactor_rx_pbuf_multishot_limit().  Returns false
 * when unsupported or on submission failure (caller falls back to Step 1
 * cwist_reactor_recv_pbuf_arm). */
bool cwist_reactor_recv_pbuf_multishot_arm(cwist_reactor_t *reactor, int fd, void *conn,
                                           uint64_t *armed_ns);

/* Cancel an armed RX SQE on @p fd.  Returns true if the SQE was NOT dropped
 * locally from the deferred queue (i.e., an in-kernel cancel was attempted or
 * the SQE may still produce a terminal CQE with has_more=false).  Returns
 * false if a pending unsubmitted RX SQE was dropped locally before reaching
 * the kernel, so no further CQE will arrive for it. */
bool cwist_reactor_rx_cancel(cwist_reactor_t *reactor, int fd);

/* Arm one IORING_OP_RECV on the reactor ring.  The SQE references
 * [buf, buf+len) and must stay valid until the completion arrives, so the
 * caller must not move or consume that buffer while the SQE is in flight.
 * At most one RECV per connection at a time.  When the latency probe is
 * enabled, *armed_ns (if non-NULL) receives the arm timestamp so the caller
 * can compute queue delay.  Run-thread calls during dispatch defer into the
 * existing SQE batch; other threads submit immediately so parked workers
 * wake.  Returns false when unsupported or on submission failure; the caller
 * then falls back to the legacy POLL path. */
bool cwist_reactor_recv_arm(cwist_reactor_t *reactor, int fd, void *buf, unsigned len, void *conn,
                            uint64_t *armed_ns);

/* Record one latency-probe sample (queue=true for queue_delay, false for
 * svc) on the reactor's probe histograms.  No-op unless the probe is
 * enabled; used by the RX path, whose dispatch bypasses the ev_ctx probe
 * wrapper in cwist_reactor_run. */
void cwist_reactor_probe_record(cwist_reactor_t *reactor, bool queue, uint64_t sample_us);

/* --- Multishot accept (issue #406) -----------------------------------------
 * The listen socket's accept can ride one IORING_OP_ACCEPT with
 * IORING_ACCEPT_MULTISHOT instead of a one-shot POLL + accept4 drain loop:
 * each completion IS an accepted connection (SOCK_CLOEXEC|SOCK_NONBLOCK
 * already set).  Accept slots tag bit 1 of user_data (the RX path uses bit
 * 0); both live outside the ev_ctx namespace, whose slots are malloc-aligned.
 *
 * The slot is persistent, unlike the one-shot ev_ctx slots: it survives
 * across completions until the multishot accept terminates (completion
 * without IORING_CQE_F_MORE) or the reactor is destroyed. */

/* Completion handler for multishot accepts.  fd >= 0 is a freshly accepted
 * socket (CLOEXEC+NONBLOCK set).  A negative fd is -errno and is delivered
 * exactly once, when the accept terminates: unsupported opcode on an old
 * kernel (-EINVAL), listener error, or teardown.  The caller should resume
 * the one-shot POLL accept loop; the reactor has already freed the slot when
 * the callback returns.  Runs on the reactor owner thread while dispatching. */
typedef void (*cwist_accept_cb_t)(void *ctx, int fd);

/* Arm one multishot accept on the reactor ring.  At most one per listen fd.
 * Returns false when this reactor has no io_uring ring (epoll fallback) or
 * CWIST_ACCEPT_URING=0; the caller then uses the one-shot POLL path.  Arm
 * before cwist_reactor_run() or from the run thread. */
bool cwist_reactor_accept_arm(cwist_reactor_t *reactor, int listen_fd, cwist_accept_cb_t cb,
                              void *ctx);

#else /* !__linux__ */

static inline bool cwist_rx_uring_env_enabled(void) {
    return false;
}
static inline bool cwist_reactor_rx_supported(const cwist_reactor_t *reactor) {
    (void)reactor;
    return false;
}
static inline void cwist_reactor_fd_forget(int fd) {
    (void)fd;
}
static inline void cwist_reactor_rx_release(cwist_reactor_t *reactor, int fd) {
    (void)reactor;
    (void)fd;
}
typedef void (*cwist_rx_cb_t)(void *conn, int res);
static inline void cwist_reactor_set_rx_cb(cwist_reactor_t *reactor, cwist_rx_cb_t cb) {
    (void)reactor;
    (void)cb;
}
#define CWIST_RX_PBUF_SIZE 4096u
static inline bool cwist_reactor_rx_pbuf_supported(const cwist_reactor_t *reactor) {
    (void)reactor;
    return false;
}
typedef void (*cwist_rx_pbuf_cb_t)(void *conn, int res, char *buf, uint16_t bid, bool has_buf);
static inline void cwist_reactor_set_rx_pbuf_cb(cwist_reactor_t *reactor, cwist_rx_pbuf_cb_t cb) {
    (void)reactor;
    (void)cb;
}
static inline bool cwist_reactor_recv_pbuf_arm(cwist_reactor_t *reactor, int fd, void *conn,
                                               uint64_t *armed_ns) {
    (void)reactor;
    (void)fd;
    (void)conn;
    (void)armed_ns;
    return false;
}
static inline void cwist_reactor_rx_pbuf_return(cwist_reactor_t *reactor, uint16_t bid) {
    (void)reactor;
    (void)bid;
}
static inline bool cwist_reactor_rx_pbuf_grow(cwist_reactor_t *reactor) {
    (void)reactor;
    return false;
}
#define CWIST_RX_MULTISHOT_LIMIT_DEFAULT (1024u * 1024u)
#define CWIST_RX_MULTISHOT_LIMIT_MIN     4096u
#define CWIST_RX_MULTISHOT_LIMIT_MAX     (16u * 1024u * 1024u)
typedef void (*cwist_rx_pbuf_multishot_cb_t)(void *conn, int res, char *buf, uint16_t bid,
                                             bool has_buf, bool has_more);
static inline void cwist_reactor_set_rx_pbuf_multishot_cb(cwist_reactor_t *reactor,
                                                          cwist_rx_pbuf_multishot_cb_t cb) {
    (void)reactor;
    (void)cb;
}
static inline bool cwist_reactor_rx_pbuf_multishot_supported(const cwist_reactor_t *reactor) {
    (void)reactor;
    return false;
}
static inline uint32_t cwist_reactor_rx_pbuf_multishot_limit(void) {
    return CWIST_RX_MULTISHOT_LIMIT_DEFAULT;
}
static inline void cwist_reactor_rx_pbuf_multishot_disable(cwist_reactor_t *reactor) {
    (void)reactor;
}
static inline bool cwist_reactor_recv_pbuf_multishot_arm(cwist_reactor_t *reactor, int fd,
                                                         void *conn, uint64_t *armed_ns) {
    (void)reactor;
    (void)fd;
    (void)conn;
    (void)armed_ns;
    return false;
}
static inline bool cwist_reactor_rx_cancel(cwist_reactor_t *reactor, int fd) {
    (void)reactor;
    (void)fd;
    return false;
}
static inline bool cwist_reactor_recv_arm(cwist_reactor_t *reactor, int fd, void *buf, unsigned len,
                                          void *conn, uint64_t *armed_ns) {
    (void)reactor;
    (void)fd;
    (void)buf;
    (void)len;
    (void)conn;
    (void)armed_ns;
    return false;
}
static inline void cwist_reactor_probe_record(cwist_reactor_t *reactor, bool queue,
                                              uint64_t sample_us) {
    (void)reactor;
    (void)queue;
    (void)sample_us;
}
typedef void (*cwist_accept_cb_t)(void *ctx, int fd);
static inline bool cwist_reactor_accept_arm(cwist_reactor_t *reactor, int listen_fd,
                                            cwist_accept_cb_t cb, void *ctx) {
    (void)reactor;
    (void)listen_fd;
    (void)cb;
    (void)ctx;
    return false;
}

#endif /* __linux__ */

#ifdef __cplusplus
}
#endif

#endif /* CWIST_SYS_IO_REACTOR_RX_H */
