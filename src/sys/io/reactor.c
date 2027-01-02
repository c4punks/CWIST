/**
 * @file reactor.c
 * @brief Readiness multiplexer (io_uring / epoll / kqueue) driving CWIST's
 * synchronous callback model.
 *
 * Design note - why readiness notification + synchronous completion is kept:
 * 1. No queues: a request passes through no queue at all; the woken worker
 *    finishes it immediately. This is the source of the 0.0x ms latency.
 *    A completion model pushes each request through a ring 3-4 times and
 *    binds progress to loop ticks, landing at 2-3ms (Axum/Tokio level).
 * 2. Structural backpressure: callbacks block, so unfinished work cannot
 *    pile up in kernel or userland. A single in-flight cap per thread
 *    (32 in http.c) is all the flow control the server needs.
 * 3. Cache locality: the whole request lifetime runs on one thread's
 *    contiguous stack, reusing L1/L2. A completion model splits the
 *    handler into fragments and lifts per-stage state onto the heap.
 * 4. No state machines: handlers are straight-line code; a stack trace
 *    is the request's execution history.
 * 5. Deterministic tail: with no queue waiting, p99/p999 converge on the
 *    mean.
 * The cost: per-connection concurrency is bounded by worker count
 * (cores*8), covered by multi-process scaling (fork + SO_REUSEPORT).
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <cwist/sys/io/reactor.h>
#include "reactor_rx.h"
#include "async_debug.h"
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/sys/app/shutdown.h>
#include <unistd.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <fcntl.h>
#include <limits.h>
#include <time.h>

#ifdef __linux__
#include <sys/syscall.h>
#include <linux/io_uring.h>
#if defined(__has_include)
#if __has_include(<linux/time_types.h>)
#include <linux/time_types.h>
#endif
#if __has_include(<linux/version.h>)
#include <linux/version.h>
#endif
#endif
#include <sys/mman.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/eventfd.h>
/* malloc_trim(3): glibc-only <malloc.h>. The weak declaration below lets the
 * binary link (and the trim degrade to a no-op) on Linux libcs without it,
 * e.g. musl. */
#include <malloc.h>

#ifndef IORING_ENTER_EXT_ARG
#define IORING_ENTER_EXT_ARG (1U << 3)
struct io_uring_getevents_arg {
    uint64_t sigmask;
    uint32_t sigmask_sz;
    uint32_t pad;
    uint64_t ts;
};
#endif

#ifndef IORING_ASYNC_CANCEL_ALL
#define IORING_ASYNC_CANCEL_ALL (1U << 0)
#endif

#ifndef IORING_ASYNC_CANCEL_FD
#define IORING_ASYNC_CANCEL_FD (1U << 1)
#endif

#ifndef IORING_ASYNC_CANCEL_ANY
#define IORING_ASYNC_CANCEL_ANY (1U << 2)
#endif

#ifndef IORING_ACCEPT_MULTISHOT
#define IORING_ACCEPT_MULTISHOT (1U << 0)
#endif

#ifndef IORING_CQE_F_MORE
#define IORING_CQE_F_MORE (1U << 1)
#endif

#if defined(IOSQE_BUFFER_SELECT) && defined(IORING_CQE_F_BUFFER) &&                                \
    defined(IORING_CQE_BUFFER_SHIFT) && defined(IORING_RECVSEND_POLL_FIRST)
#define REACTOR_HAS_PBUF_RING 1
#endif

/* struct io_uring_sqe::optlen (__u32, union with splice_fd_in/file_index) was
 * added in Linux 6.7 UAPI headers; Linux 6.17+ interprets it as a cumulative
 * byte cap for IORING_RECV_MULTISHOT.  Older running kernels reject it with
 * -EINVAL/-EOPNOTSUPP, triggering per-reactor runtime fallback to Step 1. */
#if defined(REACTOR_HAS_PBUF_RING) && defined(IORING_RECV_MULTISHOT) &&                             \
    defined(IORING_CQE_F_MORE) && defined(LINUX_VERSION_CODE) && defined(KERNEL_VERSION) &&        \
    (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 7, 0))
#define REACTOR_HAS_PBUF_MULTISHOT 1
#endif

/* accept4-style flags for the SQE; on Linux these equal the O_* values. */
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC O_CLOEXEC
#endif
#ifndef SOCK_NONBLOCK
#define SOCK_NONBLOCK O_NONBLOCK
#endif

struct __kernel_timespec;

/** @brief Raw io_uring_setup(2) syscall wrapper (no libc wrapper exists).
 *  @param entries Ring depth requested.
 *  @param p Out params/offsets filled by the kernel.
 *  @return Ring file descriptor on success, -1 with errno set on failure. */
static inline int sys_io_uring_setup(unsigned entries, struct io_uring_params *p) {
    return (int)syscall(__NR_io_uring_setup, entries, p);
}
static inline int sys_io_uring_register(int ring_fd, unsigned opcode, void *arg, unsigned nr_args) {
    return (int)syscall(__NR_io_uring_register, ring_fd, opcode, arg, nr_args);
}
/* The kernel orders an SQE's publication before its CQE, but ThreadSanitizer
 * cannot see through the io_uring rings, so a connection prepared by one
 * thread and completed on the reactor thread looks like a race. Tell it:
 * every SQ tail publication releases the ring, and the run thread acquires
 * it before dispatching CQEs. No code is generated outside TSan builds. */
#if defined(__SANITIZE_THREAD__)
#define REACTOR_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define REACTOR_TSAN 1
#endif
#endif
#ifdef REACTOR_TSAN
void __tsan_acquire(void *addr);
void __tsan_release(void *addr);
#define reactor_tsan_release(ring) __tsan_release((void *)(ring))
#define reactor_tsan_acquire(ring) __tsan_acquire((void *)(ring))
#else
#define reactor_tsan_release(ring) ((void)(ring))
#define reactor_tsan_acquire(ring) ((void)(ring))
#endif

/** @brief Raw io_uring_enter(2) syscall wrapper.
 *  @param ring_fd Ring file descriptor.
 *  @param to_submit Number of queued SQEs to submit.
 *  @param min_complete Minimum completions to wait for (with GETEVENTS).
 *  @param flags IORING_ENTER_* flags.
 *  @param sig Signal mask to apply during the wait, or NULL.
 *  @return 0 or number of completions on success, -1 with errno set on failure. */
static inline int sys_io_uring_enter(int ring_fd, unsigned to_submit, unsigned min_complete,
                                     unsigned flags, sigset_t *sig) {
    return (int)syscall(__NR_io_uring_enter, ring_fd, to_submit, min_complete, flags, sig);
}
/** @brief io_uring_enter with an absolute timeout, via IORING_ENTER_EXT_ARG.
 *  @param ring_fd Ring file descriptor.
 *  @param to_submit Number of queued SQEs to submit.
 *  @param min_complete Minimum completions to wait for.
 *  @param flags IORING_ENTER_* flags (EXT_ARG is OR-ed in here).
 *  @param ts Absolute timeout (CLOCK_MONOTONIC) as __kernel_timespec, or NULL.
 *  @return Completions/submit result on success, -1 with errno set (ETIME on
 *          timeout expiry) on failure. */
static inline int sys_io_uring_enter_timeout(int ring_fd, unsigned to_submit, unsigned min_complete,
                                             unsigned flags, const struct __kernel_timespec *ts) {
    struct io_uring_getevents_arg arg = {.ts = (uint64_t)(uintptr_t)ts};
    return (int)syscall(__NR_io_uring_enter, ring_fd, to_submit, min_complete,
                        flags | IORING_ENTER_EXT_ARG, &arg, sizeof(arg));
}

/** @brief Map one io_uring ring region (SQ ring, CQ ring, or SQE array).
 *
 * No MAP_POPULATE: with one ring per worker thread the pre-faulted pages
 * dominate idle RSS (~400 KiB per reactor) while a worker under real
 * load only ever touches the head of each ring.  On-demand paging keeps
 * RSS proportional to actual concurrency.
 *
 * @param fd Ring file descriptor.
 * @param sz Region size in bytes.
 * @param off Region selector (IORING_OFF_*).
 * @return Mapped pointer, or NULL on failure (caller munmaps and falls back). */
static void *mmap_ring(int fd, size_t sz, off_t off) {
    void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off);
    return (p == MAP_FAILED) ? NULL : p;
}

/** @brief Byte size of the mmap-ed SQ ring region for the given setup params.
 *  @param p Filled io_uring_params from io_uring_setup.
 *  @return Region size: sq_off.array offset plus the SQ index array. */
static size_t sq_ring_size(struct io_uring_params *p) {
    return p->sq_off.array + p->sq_entries * sizeof(uint32_t);
}

/** @brief Byte size of the mmap-ed CQ ring region for the given setup params.
 *  @param p Filled io_uring_params from io_uring_setup.
 *  @return Region size: cq_off.cqes offset plus the CQE array. */
static size_t cq_ring_size(struct io_uring_params *p) {
    return p->cq_off.cqes + p->cq_entries * sizeof(struct io_uring_cqe);
}

typedef struct {
    int ring_fd;
    /* Serializes SQ producers: the accept thread (reactor_add) and worker
     * threads (rearm/del) submit concurrently; without this the SQE memcpy
     * and tail advance race and one submission overwrites the other,
     * silently dropping the connection's POLL_ADD. */
    pthread_mutex_t sq_lock;
    struct io_uring_sqe *sqes;
    struct io_uring_cqe *cqes;
    uint32_t *sq_head, *sq_tail, *sq_ring_mask, *sq_array;
    uint32_t *cq_head, *cq_tail, *cq_ring_mask;
    uint32_t sq_entries;
    uint32_t cq_entries;
    size_t sq_ring_sz, cq_ring_sz, sqes_sz;
    bool active;

    // epoll fallback
    int epoll_fd;
    bool use_epoll;
} reactor_impl_t;

#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
#include <sys/event.h>

typedef struct {
    int kq_fd;
} reactor_impl_t;

#else
// Fallback
typedef struct {
} reactor_impl_t;
#endif

typedef enum {
    REACTOR_SLOT_FREE = 0,
    REACTOR_SLOT_ACTIVE = 1,
    REACTOR_SLOT_DISPATCHING = 2,
    REACTOR_SLOT_RETIRED = 3,
} reactor_slot_state_t;

typedef struct reactor_event_ctx {
    int fd;
    cwist_reactor_cb_t cb;
    void *ctx;
#ifdef __linux__
    /* CLOCK_MONOTONIC timestamp taken in reactor_add_common right before the
     * POLL_ADD submit/defer decision; approximates when the fd started
     * waiting for readiness. Only set when CWIST_LATENCY_PROBE is enabled;
     * zero means "armed before the probe was enabled" (defensive, see the
     * dispatch loop). */
    uint64_t armed_ns;
    /* io_uring: the fd's arm generation when this slot was armed (see
     * fd_arm_gen) and the poll mask, so a slot a stale cancel took can be
     * re-armed as it was. */
    uint32_t arm_gen;
    uint32_t poll_events;
#endif
    /* Active-slot tracking for epoll/kqueue so mod/del recycle displaced
     * slots instead of leaking them. Protected by reactor->pool_lock. */
    struct reactor_event_ctx *fd_next;
    uint64_t retire_epoch;
    uint8_t slot_state;
    bool for_write;
    /* Inline caller payload; ctx always points here. Zeroed on checkout so
     * reuse across events cannot leak stale fields (calloc semantics
     * without the heap).  While the slot sits on the free list, ctx is
     * borrowed as the next-free link. */
    _Alignas(max_align_t) unsigned char payload[CWIST_REACTOR_PAYLOAD_SIZE];
} reactor_event_ctx_t;

/* Slot chunks grow on demand (see struct cwist_reactor below); 512 slots per
 * chunk keeps a mostly-idle worker's footprint small (~40 KiB vs ~320 KiB at
 * 4096) while busy reactors simply chain more chunks. */
#define REACTOR_CHUNK_EVENTS 512

typedef struct reactor_slot_chunk {
    struct reactor_slot_chunk *next;
    /* Slots follow in the same allocation. */
    reactor_event_ctx_t slots[];
} reactor_slot_chunk_t;

#ifdef __linux__
/* Persistent multishot-accept registration (issue #406). Unlike the
 * one-shot ev_ctx slots this object lives across completions: one
 * IORING_OP_ACCEPT+MULTISHOT keeps producing CQEs until it terminates
 * (completion without IORING_CQE_F_MORE). Dispatched via bit 1 of
 * user_data (bit 0 is the RX-uring tag); cwist_alloc alignment keeps both
 * tag bits clear. */
typedef struct reactor_accept_slot {
    struct reactor_accept_slot *next;
    int listen_fd;
    cwist_accept_cb_t cb;
    void *ctx;
} reactor_accept_slot_t;
#endif

struct cwist_reactor {
    reactor_impl_t impl;
    bool running;
    /* Set by cwist_reactor_ignore_global_shutdown(): only
     * cwist_reactor_stop() ends the run loop, not g_cwist_running. */
    bool ignore_global_shutdown;
    /* Set by cwist_reactor_stop(); a run that starts after it exits at once. */
    bool stop_pending;
    /* Foreign-thread completion stack (Treiber MPSC) plus the self-pipe that
     * wakes a parked run thread: producers push a node and write a byte to
     * wake_wr; the run thread drains the stack on the wake event (and once
     * per loop iteration as a backstop). */
    _Atomic(cwist_reactor_post_t *) post_head;
    int wake_fd;   /* Read side registered with the poller. */
    _Atomic int wake_wr;   /* Write side (same fd as wake_fd for eventfd). */
    pthread_mutex_t wake_lock; /* Serializes wake_wr writes against close. */
    /* Dynamically grown slot chunks: a fixed pool (formerly 4096 slots)
     * capped every reactor at 4096 live connections, which is what shed
     * requests en masse past ~500k concurrent connections.  Chunks are never
     * freed until destroy because slot pointers sit in in-flight CQEs. */
    reactor_slot_chunk_t *chunks;
    reactor_event_ctx_t *free_head;  /* Free list threaded through slots. */
    pthread_mutex_t pool_lock;
    /* Active one-shot slot table and deferred-retire list for epoll/kqueue
     * (protected by pool_lock). */
    reactor_event_ctx_t **fd_buckets;
    size_t fd_bucket_cap;
    size_t fd_active_count;
    reactor_event_ctx_t *retire_head;
    uint64_t poll_epoch;
    bool in_poll_loop;
    /* Armed one-shot timers, min-heap on deadline_ns.  Run thread only. */
    cwist_reactor_timer_t **timer_heap;
    uint32_t timer_n;
    uint32_t timer_cap;
#ifdef __linux__
    /* Deferred SQE batching: submissions made by the reactor's own run thread
     * while it dispatches a CQE batch (overwhelmingly connection re-arms, one
     * per served request) are queued here and flushed with a single
     * io_uring_enter after the batch, instead of paying one enter syscall per
     * event.  Cross-thread submissions (accept thread -> worker reactor) keep
     * the immediate path so sleeping workers still wake. */
    struct io_uring_sqe deferred_sqes[1024];
    reactor_event_ctx_t *deferred_ctxs[1024];
    uint32_t deferred_gens[1024];
    uint32_t deferred_n;
    /* SQEs parked in the SQ by queue_deferred, covered by the next wait
     * enter's to_submit.  Only touched by the run thread. */
    uint32_t sq_unsubmitted;
    /* Owned by the run thread: read only after reactor_on_run_thread(), so
     * other threads never touch it. */
    bool dispatching;
    /* RX-uring completion handler for tagged (low-bit set) RECV SQEs;
     * registered by the HTTP layer once per worker reactor. */
    cwist_rx_cb_t rx_cb;
    cwist_rx_pbuf_cb_t rx_pbuf_cb;
    cwist_rx_pbuf_multishot_cb_t rx_pbuf_mshot_cb;
#ifdef REACTOR_HAS_PBUF_RING
#define CWIST_RX_PBUF_MAX_GROUPS 4
    struct {
        struct io_uring_buf_ring *ring;
        size_t ring_sz;
        char *slab;
        size_t slab_sz;
        uint32_t entries;
        uint16_t mask;
        uint16_t bid_base;
        uint16_t tail;
        uint16_t bgid;
        bool registered;
    } pbuf_groups[CWIST_RX_PBUF_MAX_GROUPS];
    uint16_t pbuf_group_n;
    _Atomic uint16_t pbuf_active_bgid;
    bool pbuf_active;
    bool pbuf_grew_this_round;
    uint32_t pbuf_next_bid;
#endif
#ifdef REACTOR_HAS_PBUF_MULTISHOT
    _Atomic bool rx_multishot_disabled;
#endif
    /* Pending RX cancel SQEs whose immediate submit failed (SQ full / enter
     * error). Protected by pool_lock; count is atomic for lock-free fast path. */
    struct {
        uint64_t key;
        bool by_fd;
    } *rx_cancel_retry;
    _Atomic uint32_t rx_cancel_retry_n;
    uint32_t rx_cancel_retry_cap;
    /* Persistent multishot-accept registrations (bit-1-tagged ACCEPT SQEs);
     * freed on terminal completion or at destroy. */
    reactor_accept_slot_t *accept_slots;
    /* RX-epoll: fds whose armed receive may already have bytes waiting (the
     * last recv filled the buffer, or an edge arrived while unarmed). An
     * edge-triggered registration will not report those again, so the run
     * loop receives them before its next wait. Run thread only. */
    int *rx_ready;
    uint32_t rx_ready_n;
    uint32_t rx_ready_cap;
    /* Per-request latency probe recorder (issue #166). Owner-thread only, so
     * plain counters suffice. Two histograms: time from (re-)arm to dispatch
     * (queue_delay) and callback runtime (svc). */
#define LATENCY_PROBE_BUCKETS 18
    struct {
        uint64_t buckets[LATENCY_PROBE_BUCKETS];
        uint64_t count;
        uint64_t sum_us;
        uint64_t max_us;
        uint64_t over_5ms; /* samples beyond 5000 us */
    } probe[2];
    /* CLOCK_MONOTONIC timestamp of the first event-free wake that started the
     * current idle streak (0 = not idle). Run thread only. Drives the idle
     * malloc_trim cadence; see reactor_idle_note_wake(). */
    uint64_t idle_since_ns;
#endif
};

/* The reactor this thread is running in cwist_reactor_run(), or NULL. A
 * thread-local instead of a pthread_t owner field in the reactor: other
 * threads would otherwise read that field while the run thread writes it. */
static __thread cwist_reactor_t *t_run_reactor;

static inline bool reactor_on_run_thread(const cwist_reactor_t *reactor) {
    return t_run_reactor == reactor;
}

/* Microsecond bucket boundaries for the latency probe histograms: 18 buckets
 * spanning [0,10) us up to [1e6,+inf) us. */
#ifdef __linux__
static const uint32_t latency_probe_bounds_us[LATENCY_PROBE_BUCKETS - 1] = {
    10,    25,    50,    100,    250,    500,    1000,    2500,   5000,
    10000, 25000, 50000, 100000, 250000, 500000, 1000000, 2500000};

/** @brief Whether the per-request latency probe is enabled (CWIST_LATENCY_PROBE=1).
 *
 * Cached after the first read like the other env knobs in this file -- the
 * racy recompute is benign (same result every time).
 * @return true when the probe is enabled. */
static bool latency_probe_enabled(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *s = getenv("CWIST_LATENCY_PROBE");
        v = (s && strcmp(s, "1") == 0) ? 1 : 0;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v == 1;
}

/** @brief Record one latency sample (microseconds) into a probe histogram.
 *
 * Binary-searches the bucket whose upper bound first exceeds the sample,
 * then updates the bucket, count, running sum, max, and over-5ms counters.
 * @param buckets Histogram bucket array (LATENCY_PROBE_BUCKETS entries).
 * @param count In/out total sample count.
 * @param sum_us In/out running sum of samples.
 * @param max_us In/out running maximum.
 * @param over_5ms In/out count of samples beyond 5000 us.
 * @param sample_us The sample value in microseconds. */
static void latency_probe_record(uint64_t *buckets, uint64_t *count, uint64_t *sum_us,
                                 uint64_t *max_us, uint64_t *over_5ms, uint64_t sample_us) {
    int lo = 0, hi = LATENCY_PROBE_BUCKETS - 1;
    while (lo < hi) { /* first bucket whose upper bound exceeds the sample */
        int mid = (lo + hi) / 2;
        if (sample_us < latency_probe_bounds_us[mid])
            hi = mid;
        else
            lo = mid + 1;
    }
    buckets[lo]++;
    (*count)++;
    *sum_us += sample_us;
    if (sample_us > *max_us) *max_us = sample_us;
    if (sample_us > 5000) (*over_5ms)++;
}

enum { LATENCY_PROBE_QUEUE = 0, LATENCY_PROBE_SVC = 1 };

/** @brief Approximate percentile from a histogram: smallest bucket upper
 *         bound whose cumulative count reaches pct (in per-mille) of total.
 *  @param buckets Histogram bucket array.
 *  @param count Total sample count.
 *  @param pct_mille Percentile in per-mille (500 = p50, 999 = p99.9).
 *  @return Bucket upper bound in microseconds, or UINT64_MAX for the
 *          open-ended top bucket. */
static uint64_t latency_probe_percentile(const uint64_t *buckets, uint64_t count,
                                         uint64_t pct_mille) {
    uint64_t target = (count * pct_mille + 999) / 1000;
    uint64_t cumulative = 0;
    for (int i = 0; i < LATENCY_PROBE_BUCKETS; i++) {
        cumulative += buckets[i];
        if (cumulative >= target)
            return i + 1 < LATENCY_PROBE_BUCKETS ? latency_probe_bounds_us[i] : UINT64_MAX;
    }
    return UINT64_MAX;
}

static void latency_probe_dump(const cwist_reactor_t *reactor) {
    if (!latency_probe_enabled()) return;
    for (int phase = 0; phase < 2; phase++) {
        const uint64_t *b = reactor->probe[phase].buckets;
        uint64_t count = reactor->probe[phase].count;
        if (count == 0) continue;
        const char *name = phase == LATENCY_PROBE_QUEUE ? "queue_delay" : "svc";
        fprintf(stderr, "[latency-probe] pid=%d %-12s count=%llu\n", (int)getpid(), name,
                (unsigned long long)count);
        fprintf(stderr,
                "[latency-probe] pid=%d %-12s p50=%llu p90=%llu p99=%llu p999=%llu max=%llu us\n",
                (int)getpid(), name, (unsigned long long)latency_probe_percentile(b, count, 500),
                (unsigned long long)latency_probe_percentile(b, count, 900),
                (unsigned long long)latency_probe_percentile(b, count, 990),
                (unsigned long long)latency_probe_percentile(b, count, 999),
                (unsigned long long)reactor->probe[phase].max_us);
        fprintf(stderr, "[latency-probe] pid=%d %-12s mean=%llu us over_5ms=%llu\n", (int)getpid(),
                name, (unsigned long long)(reactor->probe[phase].sum_us / count),
                (unsigned long long)reactor->probe[phase].over_5ms);
        for (int i = 0; i < LATENCY_PROBE_BUCKETS; i++) {
            if (!b[i]) continue;
            if (i + 1 < LATENCY_PROBE_BUCKETS)
                fprintf(stderr, "[latency-probe] pid=%d %-12s [%-8u,%-8u) us : %llu\n",
                        (int)getpid(), name, i == 0 ? 0u : latency_probe_bounds_us[i - 1],
                        latency_probe_bounds_us[i], (unsigned long long)b[i]);
            else
                fprintf(stderr, "[latency-probe] pid=%d %-12s [1000000, +inf) us : %llu\n",
                        (int)getpid(), name, (unsigned long long)b[i]);
        }
    }
}

/* --- RX-uring receive path (issue #179) ------------------------------------
 * CWIST_RX_URING: unset = auto (enabled whenever the reactor has a real
 * io_uring ring), "1" = force attempt, "0" = force off (legacy POLL path).
 * Cached after the first read like the other env knobs in this file. */
static bool uring_submit(cwist_reactor_t *reactor, struct io_uring_sqe *out_sqe);

bool cwist_rx_uring_env_enabled(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *s = getenv("CWIST_RX_URING");
        v = (s && strcmp(s, "0") == 0) ? 0 : 1;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v == 1;
}

/* CWIST_RX_EPOLL: unset = on, "0" = off (epoll reactors keep the one-shot
 * POLL + recv path). Cached like CWIST_RX_URING. */
static bool rx_epoll_env_enabled(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *s = getenv("CWIST_RX_EPOLL");
        v = (s && strcmp(s, "0") == 0) ? 0 : 1;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v == 1;
}

bool cwist_reactor_rx_supported(const cwist_reactor_t *reactor) {
    if (!reactor) return false;
    if (reactor->impl.use_epoll) return rx_epoll_env_enabled();
    return cwist_rx_uring_env_enabled();
}

/* Per-fd epoll registration state, process-wide (an fd belongs to one
 * reactor at a time). It serves two purposes:
 *
 *  - A hint for the one-shot path: a re-arm of an fd that is already
 *    registered goes straight to EPOLL_CTL_MOD instead of failing an ADD with
 *    EEXIST first, which used to cost two epoll_ctl calls per keep-alive
 *    request.
 *  - The RX-epoll receive path (reactor_rx.h): the fd stays registered
 *    edge-triggered, with no EPOLLONESHOT, and the reactor does the recv() into
 *    the armed buffer itself. A steady keep-alive request then costs a recv
 *    and a send, with no epoll_ctl.
 *
 * state is the only field touched off the run thread (by cwist_reactor_add,
 * _mod and _del, which take an fd out of RX mode); the rest belongs to the
 * run thread of the reactor that armed the fd. Every state value is only a
 * hint for epoll_ctl: a stale one costs one failed call (ENOENT/EEXIST) and
 * the fallback, never a lost registration, except RX, which recv_arm trusts
 * only for the same connection pointer (see cwist_reactor_fd_forget).
 *
 * The table is shared by every reactor, but an fd number moves between
 * reactors when one closes it and the kernel hands it to a connection that
 * another reactor serves. An epoll event already fetched for the closed
 * socket can then still be in the first reactor's batch. owner records the
 * reactor whose run thread may use the RX fields; only that reactor handles
 * RX events and queued receives for the slot. recv_arm takes ownership
 * before it writes any field, and cwist_reactor_rx_release() gives it up
 * on the closing connection's run thread before the fd number can be reused
 * (issue #950). */
enum { EPFD_UNKNOWN = 0, EPFD_ONESHOT = 1, EPFD_RX = 2 };

typedef struct {
    _Atomic uint8_t state;
    _Atomic(cwist_reactor_t *) owner; /* Reactor allowed to touch the fields below. */
    bool armed;      /* A receive is armed: the next readable edge recv()s. */
    bool queued;     /* On the owning reactor's rx_ready list. */
    bool maybe_more; /* Bytes may be waiting that no new edge will report. */
    _Atomic uint32_t arm_gen; /* io_uring mod/del generation, see fd_arm_gen(). */
    _Atomic uint32_t mod_gen; /* arm_gen of the fd's last cwist_reactor_mod. */
    unsigned len;
    void *buf;
    void *conn;
} epoll_fd_slot_t;

#define EPFD_CHUNK_BITS 10
#define EPFD_CHUNK (1u << EPFD_CHUNK_BITS)
#define EPFD_MAX_FDS (1u << 22)
static _Atomic(epoll_fd_slot_t *) g_epfd_chunks[EPFD_MAX_FDS / EPFD_CHUNK];

/** @brief Slot for @p fd, or NULL when out of range or (unless @p create) not allocated yet. */
static epoll_fd_slot_t *epfd_slot(int fd, bool create) {
    if (fd < 0 || (unsigned)fd >= EPFD_MAX_FDS) return NULL;
    _Atomic(epoll_fd_slot_t *) *chunk = &g_epfd_chunks[(unsigned)fd >> EPFD_CHUNK_BITS];
    epoll_fd_slot_t *c = atomic_load_explicit(chunk, memory_order_acquire);
    if (!c) {
        if (!create) return NULL;
        /* Chunks live as long as the process: reachable from the table and
         * reused by every later fd in their range. */
        epoll_fd_slot_t *fresh = cwist_alloc(EPFD_CHUNK * sizeof(*fresh));
        if (!fresh) return NULL;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(fresh);
        memset(fresh, 0, EPFD_CHUNK * sizeof(*fresh));
        if (atomic_compare_exchange_strong_explicit(chunk, &c, fresh, memory_order_acq_rel,
                                                    memory_order_acquire)) {
            c = fresh;
        } else {
            cwist_free(fresh); /* Another thread installed it first; c holds that one. */
        }
    }
    return &c[(unsigned)fd & (EPFD_CHUNK - 1)];
}

static void epfd_set_state(int fd, uint8_t state) {
    epoll_fd_slot_t *slot = epfd_slot(fd, state != EPFD_UNKNOWN);
    if (slot) atomic_store_explicit(&slot->state, state, memory_order_relaxed);
}

static uint8_t epfd_get_state(int fd) {
    epoll_fd_slot_t *slot = epfd_slot(fd, false);
    return slot ? atomic_load_explicit(&slot->state, memory_order_relaxed) : EPFD_UNKNOWN;
}

#ifdef __linux__
/* io_uring arm generations.  cwist_reactor_mod and cwist_reactor_del cancel
 * by fd (IORING_ASYNC_CANCEL_FD | ALL), and the kernel does not run those
 * cancels in submission order: a cancel from an earlier mod or del can run
 * after a later mod or add armed its poll and take it, leaving the fd with
 * no poll at all (a lost wakeup), or let an older mod's poll arm after the
 * newer one.  So every mod/del bumps the fd's generation and every slot
 * records the generation it was armed under.  At dispatch:
 *  - a slot armed before the fd's last mod was replaced by it, as an epoll
 *    MOD replaces the registration: it is dropped without its callback;
 *  - a slot of the current generation that comes back -ECANCELED was taken
 *    by such a late cancel, issued before it was armed: it is armed again;
 *  - a slot that only a del made older keeps the old behaviour (a readiness
 *    that beat the cancel is still delivered).
 * The table is only consulted once some fd was modified or deleted, so a
 * process that never calls either pays nothing. */
static _Atomic bool g_arm_gen_used;

static uint32_t fd_arm_gen(int fd) {
    if (!atomic_load_explicit(&g_arm_gen_used, memory_order_acquire)) return 0;
    epoll_fd_slot_t *slot = epfd_slot(fd, false);
    return slot ? atomic_load_explicit(&slot->arm_gen, memory_order_acquire) : 0;
}

static uint32_t fd_arm_gen_bump(int fd, bool is_mod) {
    epoll_fd_slot_t *slot = epfd_slot(fd, true);
    if (!slot) return 0;
    atomic_store_explicit(&g_arm_gen_used, true, memory_order_release);
    uint32_t gen = atomic_fetch_add_explicit(&slot->arm_gen, 1, memory_order_acq_rel) + 1;
    if (is_mod) atomic_store_explicit(&slot->mod_gen, gen, memory_order_release);
    return gen;
}

enum { ARM_CURRENT, ARM_REPLACED, ARM_OLDER };

/** Where a fired or cancelled slot stands against its fd's mod/del history. */
static int fd_arm_standing(const reactor_event_ctx_t *ev_ctx) {
    if (!atomic_load_explicit(&g_arm_gen_used, memory_order_acquire)) return ARM_CURRENT;
    epoll_fd_slot_t *slot = epfd_slot(ev_ctx->fd, false);
    if (!slot) return ARM_CURRENT;
    uint32_t gen = atomic_load_explicit(&slot->arm_gen, memory_order_acquire);
    if (ev_ctx->arm_gen == gen) return ARM_CURRENT;
    uint32_t mod_gen = atomic_load_explicit(&slot->mod_gen, memory_order_acquire);
    return (int32_t)(ev_ctx->arm_gen - mod_gen) < 0 ? ARM_REPLACED : ARM_OLDER;
}
#endif

void cwist_reactor_fd_forget(int fd) {
    epfd_set_state(fd, EPFD_UNKNOWN);
}

void cwist_reactor_rx_release(cwist_reactor_t *reactor, int fd) {
    epoll_fd_slot_t *slot = epfd_slot(fd, false);
    if (!slot || !reactor) return;
    /* Only the owner gives the slot up; if another reactor already took the
     * reused fd number, the CAS fails and its state is left alone. */
    cwist_reactor_t *expected = reactor;
    atomic_compare_exchange_strong_explicit(&slot->owner, &expected, NULL, memory_order_acq_rel,
                                            memory_order_relaxed);
}

/** @brief True when @p r owns @p slot's RX fields. */
static inline bool rx_slot_owned(const epoll_fd_slot_t *slot, const cwist_reactor_t *r) {
    return atomic_load_explicit(&((epoll_fd_slot_t *)slot)->owner, memory_order_acquire) == r;
}

/** @brief Point @p fd's registration on @p epfd at @p ev, trying MOD or ADD
 * first per @p hint (the state before this registration). */
static bool epoll_register_hinted(int epfd, int fd, struct epoll_event *ev, uint8_t hint) {
    if (hint != EPFD_UNKNOWN) {
        if (epoll_ctl(epfd, EPOLL_CTL_MOD, fd, ev) == 0) return true;
        return errno == ENOENT && epoll_ctl(epfd, EPOLL_CTL_ADD, fd, ev) == 0;
    }
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, ev) == 0) return true;
    return errno == EEXIST && epoll_ctl(epfd, EPOLL_CTL_MOD, fd, ev) == 0;
}

/** @brief Point @p fd's registration on @p epfd at @p ev, trying MOD or ADD first per the hint. */
static bool epoll_register(int epfd, int fd, struct epoll_event *ev) {
    return epoll_register_hinted(epfd, fd, ev, epfd_get_state(fd));
}

/** @brief Queue @p fd for a receive before the next wait. Run thread only. */
static bool rx_ready_push(cwist_reactor_t *r, int fd, epoll_fd_slot_t *slot) {
    if (slot->queued) return true;
    if (r->rx_ready_n == r->rx_ready_cap) {
        uint32_t cap = r->rx_ready_cap ? r->rx_ready_cap * 2 : 64;
        int *grown = cwist_alloc(cap * sizeof(*grown));
        if (!grown) return false;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(grown);
        if (r->rx_ready_n) memcpy(grown, r->rx_ready, r->rx_ready_n * sizeof(*grown));
        cwist_free(r->rx_ready);
        r->rx_ready = grown;
        r->rx_ready_cap = cap;
    }
    r->rx_ready[r->rx_ready_n++] = fd;
    slot->queued = true;
    return true;
}

/** @brief recv() into the armed buffer of @p fd and deliver the result to rx_cb.
 * EAGAIN keeps the receive armed for the next edge. Run thread only. */
static void rx_epoll_recv(cwist_reactor_t *r, int fd, epoll_fd_slot_t *slot) {
    ssize_t n;
    do {
        n = recv(fd, slot->buf, slot->len, MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        slot->maybe_more = false;
        return;
    }
    int res = n >= 0 ? (int)n : -errno;
    /* A full buffer may have left bytes behind; a short read drained the
     * socket, so anything newer raises a fresh edge. */
    slot->maybe_more = n > 0 && (size_t)n == slot->len;
    slot->armed = false;
    /* rx_cb may close and free the connection, or re-arm (possibly queueing
     * this fd again); the slot itself stays valid. */
    if (r->rx_cb) r->rx_cb(slot->conn, res);
}

/** @brief Handle one readiness event of an RX-mode fd. Run thread only. */
static void rx_epoll_event(cwist_reactor_t *r, int fd) {
    epoll_fd_slot_t *slot = epfd_slot(fd, false);
    /* An event for an fd another reactor now owns belongs to a socket this
     * reactor already closed: drop it without touching the slot. */
    if (!slot || !rx_slot_owned(slot, r) ||
        atomic_load_explicit(&slot->state, memory_order_relaxed) != EPFD_RX)
        return;
    if (!slot->armed) {
        /* The connection is between receives (serving, or parked on a
         * deferred response). Remember the edge for the next arm. */
        slot->maybe_more = true;
        return;
    }
    rx_epoll_recv(r, fd, slot);
}

/** @brief Receive for the fds queued by recv_arm. Arms made by these callbacks
 * queue behind them and run on the next pass. Run thread only. */
static void rx_epoll_drain_ready(cwist_reactor_t *r) {
    uint32_t n = r->rx_ready_n;
    for (uint32_t i = 0; i < n; i++) {
        int fd = r->rx_ready[i];
        epoll_fd_slot_t *slot = epfd_slot(fd, false);
        if (!slot || !rx_slot_owned(slot, r)) continue;
        slot->queued = false;
        if (atomic_load_explicit(&slot->state, memory_order_relaxed) != EPFD_RX || !slot->armed) {
            continue;
        }
        rx_epoll_recv(r, fd, slot);
    }
    /* Keep what the callbacks queued during this pass. */
    memmove(r->rx_ready, r->rx_ready + n, (r->rx_ready_n - n) * sizeof(*r->rx_ready));
    r->rx_ready_n -= n;
}

static reactor_event_ctx_t *fd_ctx_replace_locked(cwist_reactor_t *r, int fd, bool for_write,
                                                  reactor_event_ctx_t *new_ctx);
static void fd_ctx_retire_locked(cwist_reactor_t *r, reactor_event_ctx_t *old_ctx);

/** @brief RX-epoll arm: see cwist_reactor_recv_arm. */
static bool rx_epoll_arm(cwist_reactor_t *reactor, int fd, void *buf, unsigned len, void *conn) {
    /* Off the run thread the slot would race the run thread's receive; the
     * caller falls back to the one-shot POLL, whose callback arms from the
     * run thread. */
    if (!reactor_on_run_thread(reactor)) return false;
    epoll_fd_slot_t *slot = epfd_slot(fd, true);
    if (!slot) return false;
    /* Take the slot before writing any field; a previous owner has released
     * it (or never will touch it again: its socket is closed). */
    cwist_reactor_t *prev = atomic_exchange_explicit(&slot->owner, reactor, memory_order_acq_rel);
    if (prev != reactor) slot->queued = false; /* Any queue entry is the old owner's. */
    bool registered = prev == reactor &&
                      atomic_load_explicit(&slot->state, memory_order_relaxed) == EPFD_RX &&
                      slot->conn == conn;
    slot->buf = buf;
    slot->len = len;
    slot->conn = conn;
    if (!registered) {
        /* First arm, or the fd went through the one-shot path since. MOD and
         * ADD both report an fd that is already readable, so no edge is lost
         * across the switch. */
        struct epoll_event ev;
        ev.events = EPOLLIN | EPOLLRDHUP | EPOLLET;
        ev.data.u64 = ((uint64_t)(unsigned)fd << 1) | 1u;
        if (!epoll_register(reactor->impl.epoll_fd, fd, &ev)) return false;
        pthread_mutex_lock(&reactor->pool_lock);
        reactor_event_ctx_t *displaced = fd_ctx_replace_locked(reactor, fd, false, NULL);
        fd_ctx_retire_locked(reactor, displaced);
        pthread_mutex_unlock(&reactor->pool_lock);
        atomic_store_explicit(&slot->state, EPFD_RX, memory_order_relaxed);
        slot->maybe_more = false;
        slot->armed = true;
        return true;
    }
    slot->armed = true;
    if (slot->maybe_more && !rx_ready_push(reactor, fd, slot)) {
        slot->armed = false;
        return false;
    }
    return true;
}

void cwist_reactor_set_rx_cb(cwist_reactor_t *reactor, cwist_rx_cb_t cb) {
    if (reactor) reactor->rx_cb = cb;
}

void cwist_reactor_set_rx_pbuf_cb(cwist_reactor_t *reactor, cwist_rx_pbuf_cb_t cb) {
    if (reactor) reactor->rx_pbuf_cb = cb;
}

void cwist_reactor_set_rx_pbuf_multishot_cb(cwist_reactor_t *reactor,
                                            cwist_rx_pbuf_multishot_cb_t cb) {
    if (reactor) reactor->rx_pbuf_mshot_cb = cb;
}

#ifdef REACTOR_HAS_PBUF_RING
static bool cwist_rx_pbuf_env_enabled(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *s = getenv("CWIST_RX_PBUF");
        v = (s && strcmp(s, "0") == 0) ? 0 : 1;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v == 1;
}

static uint32_t cwist_rx_pbuf_initial_count(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        uint32_t cnt = 256u;
        const char *s = getenv("CWIST_RX_PBUF_COUNT");
        if (s && *s) {
            char *end = NULL;
            errno = 0;
            unsigned long parsed = strtoul(s, &end, 10);
            if (end != s && *end == '\0' && errno == 0 && parsed >= 16ul && parsed <= 16384ul) {
                /* Round down to a power of two (IORING_REGISTER_PBUF_RING requirement). */
                uint32_t p2 = 16u;
                while (p2 * 2u <= (uint32_t)parsed) p2 *= 2u;
                cnt = p2;
            }
        }
        v = (int)cnt;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (uint32_t)v;
}

static bool reactor_pbuf_add_group(cwist_reactor_t *r, uint32_t entries) {
    if (!r || r->impl.use_epoll || !r->impl.active) return false;
    if (r->pbuf_group_n >= CWIST_RX_PBUF_MAX_GROUPS) return false;
    if (entries < 16u || entries > 16384u || (entries & (entries - 1u)) != 0) return false;
    if (r->pbuf_next_bid + entries > 32768u) return false;

    size_t page_sz = (size_t)sysconf(_SC_PAGESIZE);
    if (page_sz < 4096u) page_sz = 4096u;
    size_t ring_sz = (size_t)entries * sizeof(struct io_uring_buf);
    ring_sz = (ring_sz + page_sz - 1u) & ~(page_sz - 1u);
    size_t slab_sz = (size_t)entries * CWIST_RX_PBUF_SIZE;

    void *ring_mem =
        mmap(NULL, ring_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ring_mem == MAP_FAILED) return false;
    void *slab_mem =
        mmap(NULL, slab_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (slab_mem == MAP_FAILED) {
        munmap(ring_mem, ring_sz);
        return false;
    }

    uint16_t bgid = r->pbuf_group_n;
    struct io_uring_buf_reg reg;
    memset(&reg, 0, sizeof(reg));
    reg.ring_addr = (uint64_t)(uintptr_t)ring_mem;
    reg.ring_entries = entries;
    reg.bgid = bgid;
    if (sys_io_uring_register(r->impl.ring_fd, IORING_REGISTER_PBUF_RING, &reg, 1) < 0) {
        munmap(slab_mem, slab_sz);
        munmap(ring_mem, ring_sz);
        return false;
    }

    struct io_uring_buf_ring *br = (struct io_uring_buf_ring *)ring_mem;
    uint16_t bid_base = (uint16_t)r->pbuf_next_bid;
    for (uint32_t i = 0; i < entries; i++) {
        br->bufs[i].addr = (uint64_t)(uintptr_t)((char *)slab_mem + (size_t)i * CWIST_RX_PBUF_SIZE);
        br->bufs[i].len = CWIST_RX_PBUF_SIZE - 1u;
        br->bufs[i].bid = (uint16_t)(bid_base + i);
    }
    __atomic_store_n(&br->tail, (uint16_t)entries, __ATOMIC_RELEASE);

    r->pbuf_groups[bgid].ring = br;
    r->pbuf_groups[bgid].ring_sz = ring_sz;
    r->pbuf_groups[bgid].slab = (char *)slab_mem;
    r->pbuf_groups[bgid].slab_sz = slab_sz;
    r->pbuf_groups[bgid].entries = entries;
    r->pbuf_groups[bgid].mask = (uint16_t)(entries - 1u);
    r->pbuf_groups[bgid].bid_base = bid_base;
    r->pbuf_groups[bgid].tail = (uint16_t)entries;
    r->pbuf_groups[bgid].bgid = bgid;
    r->pbuf_groups[bgid].registered = true;

    r->pbuf_next_bid += entries;
    r->pbuf_group_n++;
    atomic_store_explicit(&r->pbuf_active_bgid, bgid, memory_order_release);
    r->pbuf_active = true;
    return true;
}

static char *reactor_pbuf_lookup(cwist_reactor_t *r, uint16_t bid) {
    for (uint16_t i = 0; i < r->pbuf_group_n; i++) {
        uint16_t base = r->pbuf_groups[i].bid_base;
        if (bid >= base && (uint32_t)(bid - base) < r->pbuf_groups[i].entries) {
            return r->pbuf_groups[i].slab + (size_t)(bid - base) * CWIST_RX_PBUF_SIZE;
        }
    }
    return NULL;
}

static void reactor_pbuf_destroy_all(cwist_reactor_t *r) {
    if (!r || !r->pbuf_active) return;
    for (uint16_t i = 0; i < r->pbuf_group_n; i++) {
        bool unreg_ok = true;
        if (r->pbuf_groups[i].registered) {
            struct io_uring_buf_reg reg;
            memset(&reg, 0, sizeof(reg));
            reg.bgid = r->pbuf_groups[i].bgid;
            int rc = sys_io_uring_register(r->impl.ring_fd, IORING_UNREGISTER_PBUF_RING, &reg, 1);
            if (rc == 0) {
                r->pbuf_groups[i].registered = false;
            } else {
                unreg_ok = false;
            }
        }
        /* Keep mappings intact if unregister failed so the kernel never
         * references unmapped slab/ring pages. */
        if (!unreg_ok) continue;
        if (r->pbuf_groups[i].slab) {
            munmap(r->pbuf_groups[i].slab, r->pbuf_groups[i].slab_sz);
            r->pbuf_groups[i].slab = NULL;
        }
        if (r->pbuf_groups[i].ring) {
            munmap(r->pbuf_groups[i].ring, r->pbuf_groups[i].ring_sz);
            r->pbuf_groups[i].ring = NULL;
        }
    }
    r->pbuf_group_n = 0;
    r->pbuf_active = false;
}
#endif /* REACTOR_HAS_PBUF_RING */

bool cwist_reactor_rx_pbuf_supported(const cwist_reactor_t *reactor) {
#ifdef REACTOR_HAS_PBUF_RING
    return reactor && !reactor->impl.use_epoll && reactor->impl.active && reactor->pbuf_active &&
           cwist_rx_uring_env_enabled();
#else
    (void)reactor;
    return false;
#endif
}

bool cwist_reactor_recv_pbuf_arm(cwist_reactor_t *reactor, int fd, void *conn, uint64_t *armed_ns) {
#ifdef REACTOR_HAS_PBUF_RING
    if (!reactor || fd < 0 || !conn) return false;
    if (!cwist_reactor_rx_pbuf_supported(reactor)) return false;
    if (((uintptr_t)conn & 1u) != 0) return false;

    uint16_t bgid = atomic_load_explicit(&reactor->pbuf_active_bgid, memory_order_acquire);
    struct io_uring_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = IORING_OP_RECV;
    sqe.fd = fd;
    sqe.len = CWIST_RX_PBUF_SIZE - 1u;
    sqe.flags = IOSQE_BUFFER_SELECT;
    sqe.buf_group = bgid;
    sqe.ioprio = IORING_RECVSEND_POLL_FIRST;
    sqe.user_data = (uint64_t)(uintptr_t)conn | 1u;
    if (armed_ns && latency_probe_enabled()) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        *armed_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    }

    if (reactor_on_run_thread(reactor) && reactor->dispatching &&
        reactor->deferred_n <
            (uint32_t)(sizeof(reactor->deferred_sqes) / sizeof(reactor->deferred_sqes[0]))) {
        uint32_t slot = reactor->deferred_n++;
        reactor->deferred_sqes[slot] = sqe;
        reactor->deferred_ctxs[slot] = NULL;
        reactor->deferred_gens[slot] = fd_arm_gen(fd);
        return true;
    }
    return uring_submit(reactor, &sqe);
#else
    (void)reactor;
    (void)fd;
    (void)conn;
    (void)armed_ns;
    return false;
#endif
}

void cwist_reactor_rx_pbuf_return(cwist_reactor_t *reactor, uint16_t bid) {
#ifdef REACTOR_HAS_PBUF_RING
    if (!reactor || !reactor->pbuf_active) return;
    for (uint16_t i = 0; i < reactor->pbuf_group_n; i++) {
        uint16_t base = reactor->pbuf_groups[i].bid_base;
        if (bid >= base && (uint32_t)(bid - base) < reactor->pbuf_groups[i].entries) {
            uint16_t idx = reactor->pbuf_groups[i].tail & reactor->pbuf_groups[i].mask;
            struct io_uring_buf *b = &reactor->pbuf_groups[i].ring->bufs[idx];
            b->addr = (uint64_t)(uintptr_t)(reactor->pbuf_groups[i].slab +
                                            (size_t)(bid - base) * CWIST_RX_PBUF_SIZE);
            b->len = CWIST_RX_PBUF_SIZE - 1u;
            b->bid = bid;
            reactor->pbuf_groups[i].tail++;
            __atomic_store_n(&reactor->pbuf_groups[i].ring->tail, reactor->pbuf_groups[i].tail,
                             __ATOMIC_RELEASE);
            return;
        }
    }
#else
    (void)reactor;
    (void)bid;
#endif
}

bool cwist_reactor_rx_pbuf_grow(cwist_reactor_t *reactor) {
#ifdef REACTOR_HAS_PBUF_RING
    if (!reactor || !reactor->pbuf_active || !reactor_on_run_thread(reactor)) return false;
    if (reactor->pbuf_grew_this_round) return false;
    if (reactor->pbuf_group_n == 0 || reactor->pbuf_group_n >= CWIST_RX_PBUF_MAX_GROUPS) {
        return false;
    }
    uint32_t prev_entries = reactor->pbuf_groups[reactor->pbuf_group_n - 1].entries;
    uint32_t next_entries = prev_entries * 2u;
    if (next_entries > 16384u) next_entries = 16384u;
    /* Rate-limit attempts as well as successes so a burst of -ENOBUFS after
     * mmap/register failure does not retry on every completion in the round. */
    reactor->pbuf_grew_this_round = true;
    return reactor_pbuf_add_group(reactor, next_entries);
#else
    (void)reactor;
    return false;
#endif
}

#ifdef REACTOR_HAS_PBUF_MULTISHOT
static bool cwist_rx_multishot_env_enabled(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *s = getenv("CWIST_RX_MULTISHOT");
        v = (s && strcmp(s, "1") == 0) ? 1 : 0;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v == 1;
}
#endif

uint32_t cwist_reactor_rx_pbuf_multishot_limit(void) {
#ifdef REACTOR_HAS_PBUF_MULTISHOT
    static _Atomic int64_t cached = -1;
    int64_t v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        uint32_t limit = CWIST_RX_MULTISHOT_LIMIT_DEFAULT;
        const char *s = getenv("CWIST_RX_MULTISHOT_LIMIT");
        if (s && *s && s[0] >= '0' && s[0] <= '9') {
            char *end = NULL;
            errno = 0;
            unsigned long parsed = strtoul(s, &end, 10);
            if (end != s && *end == '\0' && errno == 0) {
                if (parsed < CWIST_RX_MULTISHOT_LIMIT_MIN) {
                    limit = CWIST_RX_MULTISHOT_LIMIT_MIN;
                } else if (parsed > CWIST_RX_MULTISHOT_LIMIT_MAX) {
                    limit = CWIST_RX_MULTISHOT_LIMIT_MAX;
                } else {
                    limit = (uint32_t)parsed;
                }
            }
        }
        v = (int64_t)limit;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (uint32_t)v;
#else
    return CWIST_RX_MULTISHOT_LIMIT_DEFAULT;
#endif
}

bool cwist_reactor_rx_pbuf_multishot_supported(const cwist_reactor_t *reactor) {
#ifdef REACTOR_HAS_PBUF_MULTISHOT
    return cwist_reactor_rx_pbuf_supported(reactor) && cwist_rx_multishot_env_enabled() &&
           !atomic_load_explicit(&reactor->rx_multishot_disabled, memory_order_relaxed);
#else
    (void)reactor;
    return false;
#endif
}

void cwist_reactor_rx_pbuf_multishot_disable(cwist_reactor_t *reactor) {
#ifdef REACTOR_HAS_PBUF_MULTISHOT
    if (reactor) atomic_store_explicit(&reactor->rx_multishot_disabled, true, memory_order_relaxed);
#else
    (void)reactor;
#endif
}

bool cwist_reactor_recv_pbuf_multishot_arm(cwist_reactor_t *reactor, int fd, void *conn,
                                           uint64_t *armed_ns) {
#ifdef REACTOR_HAS_PBUF_MULTISHOT
    if (!reactor || fd < 0 || !conn) return false;
    if (!cwist_reactor_rx_pbuf_multishot_supported(reactor)) return false;
    if (((uintptr_t)conn & 1u) != 0) return false;

    uint16_t bgid = atomic_load_explicit(&reactor->pbuf_active_bgid, memory_order_acquire);
    uint32_t limit = cwist_reactor_rx_pbuf_multishot_limit();
    struct io_uring_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = IORING_OP_RECV;
    sqe.fd = fd;
    sqe.len = 0;
    sqe.flags = IOSQE_BUFFER_SELECT;
    sqe.buf_group = bgid;
    /* Do not combine IORING_RECVSEND_POLL_FIRST with IORING_RECV_MULTISHOT:
     * on Linux 7.1.13 AF_UNIX stream sockets with data+FIN already queued
     * before submission, POLL_FIRST delivers data (MORE=1) and can stall
     * before reporting EOF (res=0, MORE=0).  Without POLL_FIRST, empty
     * sockets still arm internal poll silently without emitting -EAGAIN. */
    sqe.ioprio = IORING_RECV_MULTISHOT;
    sqe.optlen = limit;
    sqe.user_data = (uint64_t)(uintptr_t)conn | 1u;
    if (armed_ns && latency_probe_enabled()) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        *armed_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    }

    if (reactor_on_run_thread(reactor) && reactor->dispatching &&
        reactor->deferred_n <
            (uint32_t)(sizeof(reactor->deferred_sqes) / sizeof(reactor->deferred_sqes[0]))) {
        uint32_t slot = reactor->deferred_n++;
        reactor->deferred_sqes[slot] = sqe;
        reactor->deferred_ctxs[slot] = NULL;
        reactor->deferred_gens[slot] = fd_arm_gen(fd);
        return true;
    }
    return uring_submit(reactor, &sqe);
#else
    (void)reactor;
    (void)fd;
    (void)conn;
    (void)armed_ns;
    return false;
#endif
}

bool cwist_reactor_recv_arm(cwist_reactor_t *reactor, int fd, void *buf, unsigned len, void *conn,
                            uint64_t *armed_ns) {
    if (!reactor || fd < 0 || !buf || len == 0 || !conn) return false;
    if (!cwist_reactor_rx_supported(reactor)) return false;
    if (reactor->impl.use_epoll) {
        if (armed_ns && latency_probe_enabled()) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            *armed_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
        }
        return rx_epoll_arm(reactor, fd, buf, len, conn);
    }
    /* Tag-bit discipline: ev_ctx pointers come from cwist_alloc (malloc
     * backed, at least max_align_t aligned), so the low bit is always zero
     * there and one here.  Refuse a misaligned connection pointer rather
     * than aliasing into the ev_ctx namespace. */
    if (((uintptr_t)conn & 1u) != 0) return false;

    struct io_uring_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = IORING_OP_RECV;
    sqe.fd = fd;
    sqe.addr = (uint64_t)(uintptr_t)buf;
    sqe.len = len;
    sqe.user_data = (uint64_t)(uintptr_t)conn | 1u;
    if (armed_ns && latency_probe_enabled()) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        *armed_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    }

    /* Run-thread re-arms defer into the batch flush; everything else
     * submits immediately so remote workers wake.  Data SQEs carry no ev_ctx
     * slot, so deferred_ctxs[] holds NULL for them and flush_deferred knows
     * the connection pointer rides in the tagged user_data. */
    if (reactor_on_run_thread(reactor) && reactor->dispatching &&
        reactor->deferred_n <
            (uint32_t)(sizeof(reactor->deferred_sqes) / sizeof(reactor->deferred_sqes[0]))) {
        uint32_t slot = reactor->deferred_n++;
        reactor->deferred_sqes[slot] = sqe;
        reactor->deferred_ctxs[slot] = NULL;
        reactor->deferred_gens[slot] = fd_arm_gen(fd);
        return true;
    }
    return uring_submit(reactor, &sqe);
}

void cwist_reactor_probe_record(cwist_reactor_t *reactor, bool queue, uint64_t sample_us) {
    if (!reactor || !latency_probe_enabled()) return;
    int phase = queue ? LATENCY_PROBE_QUEUE : LATENCY_PROBE_SVC;
    latency_probe_record(reactor->probe[phase].buckets, &reactor->probe[phase].count,
                         &reactor->probe[phase].sum_us, &reactor->probe[phase].max_us,
                         &reactor->probe[phase].over_5ms, sample_us);
}

/* --- Multishot accept (issue #406) ------------------------------------------
 * CWIST_ACCEPT_URING: unset = auto (multishot accept whenever the reactor
 * has a real io_uring ring), "0" = force off (one-shot POLL + accept4 loop).
 * Cached after the first read like the other env knobs in this file. */
static bool accept_uring_env_enabled(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *s = getenv("CWIST_ACCEPT_URING");
        v = (s && strcmp(s, "0") == 0) ? 0 : 1;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v == 1;
}

static void reactor_accept_unlink_locked(cwist_reactor_t *reactor, reactor_accept_slot_t *slot) {
    reactor_accept_slot_t **pp = &reactor->accept_slots;
    while (*pp) {
        if (*pp == slot) {
            *pp = slot->next;
            return;
        }
        pp = &(*pp)->next;
    }
}

static void reactor_accept_unlink(cwist_reactor_t *reactor, reactor_accept_slot_t *slot) {
    pthread_mutex_lock(&reactor->pool_lock);
    reactor_accept_unlink_locked(reactor, slot);
    pthread_mutex_unlock(&reactor->pool_lock);
}

bool cwist_reactor_accept_arm(cwist_reactor_t *reactor, int listen_fd, cwist_accept_cb_t cb,
                              void *ctx) {
    if (!reactor || listen_fd < 0 || !cb) return false;
    if (reactor->impl.use_epoll || !reactor->impl.active) return false;
    if (!accept_uring_env_enabled()) return false;

    reactor_accept_slot_t *slot = cwist_alloc(sizeof(*slot));
    if (!slot) return false;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(slot);
    slot->listen_fd = listen_fd;
    slot->cb = cb;
    slot->ctx = ctx;

    struct io_uring_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = IORING_OP_ACCEPT;
    sqe.fd = listen_fd;
    sqe.accept_flags = SOCK_CLOEXEC | SOCK_NONBLOCK;
    sqe.ioprio = IORING_ACCEPT_MULTISHOT;
    sqe.user_data = (uint64_t)(uintptr_t)slot | 2u;

    /* Link before submitting: a fast completion can dispatch on the run
     * thread as soon as the SQE is visible, and destroy must find the slot. */
    pthread_mutex_lock(&reactor->pool_lock);
    slot->next = reactor->accept_slots;
    reactor->accept_slots = slot;
    pthread_mutex_unlock(&reactor->pool_lock);
    if (!uring_submit(reactor, &sqe)) {
        reactor_accept_unlink(reactor, slot);
        cwist_free(slot);
        return false;
    }
    return true;
}
#endif

static reactor_event_ctx_t *alloc_reactor_ctx(cwist_reactor_t *r, int fd, cwist_reactor_cb_t cb,
                                              const void *payload, size_t payload_size) {
    if (!r || payload_size > CWIST_REACTOR_PAYLOAD_SIZE) return NULL;
    pthread_mutex_lock(&r->pool_lock);
    reactor_event_ctx_t *ev_ctx = r->free_head;
    if (ev_ctx) r->free_head = (reactor_event_ctx_t *)ev_ctx->ctx;
    pthread_mutex_unlock(&r->pool_lock);

    if (!ev_ctx) {
        /* Free list empty: grow a chunk. Allocate and link it outside the
         * lock so the ~40 KiB setup does not serialize every other submitter
         * on this reactor; under the lock the chunk is pushed onto the free
         * list wholesale and one slot popped. Chunks are never freed until
         * destroy, so a race with another grower only means two chunks. */
        reactor_slot_chunk_t *chunk =
            cwist_alloc(sizeof(*chunk) + REACTOR_CHUNK_EVENTS * sizeof(reactor_event_ctx_t));
        if (!chunk) return NULL;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(chunk);
        for (uint32_t i = 0; i + 1 < REACTOR_CHUNK_EVENTS; i++) {
            chunk->slots[i].ctx = &chunk->slots[i + 1];
        }
        chunk->slots[REACTOR_CHUNK_EVENTS - 1].ctx = NULL;

        pthread_mutex_lock(&r->pool_lock);
        chunk->next = r->chunks;
        r->chunks = chunk;
        chunk->slots[REACTOR_CHUNK_EVENTS - 1].ctx = r->free_head;
        r->free_head = &chunk->slots[0];
        ev_ctx = r->free_head;
        r->free_head = (reactor_event_ctx_t *)ev_ctx->ctx;
        pthread_mutex_unlock(&r->pool_lock);
    }
    if (!ev_ctx) return NULL;

    memset(ev_ctx, 0, sizeof(*ev_ctx));
    ev_ctx->fd = fd;
    ev_ctx->ctx = ev_ctx->payload;
    if (payload && payload_size > 0) {
        memcpy(ev_ctx->payload, payload, payload_size);
    }
    __atomic_store_n(&ev_ctx->cb, cb, __ATOMIC_RELEASE);
    return ev_ctx;
}

static void free_reactor_ctx_locked(cwist_reactor_t *r, reactor_event_ctx_t *ev_ctx) {
    __atomic_store_n(&ev_ctx->cb, NULL, __ATOMIC_RELEASE);
    ev_ctx->slot_state = REACTOR_SLOT_FREE;
    ev_ctx->fd_next = NULL;
    ev_ctx->ctx = r->free_head;
    r->free_head = ev_ctx;
}

static void free_reactor_ctx(cwist_reactor_t *r, reactor_event_ctx_t *ev_ctx) {
    if (!r || !ev_ctx) return;
    pthread_mutex_lock(&r->pool_lock);
    free_reactor_ctx_locked(r, ev_ctx);
    pthread_mutex_unlock(&r->pool_lock);
}

#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__OpenBSD__)
static inline size_t fd_ctx_bucket_idx(int fd, bool for_write, size_t cap) {
#ifdef __linux__
    (void)for_write;
    size_t key = (size_t)(unsigned)fd;
#else
    size_t key = ((size_t)(unsigned)fd << 1) | (for_write ? 1u : 0u);
#endif
    return (key * 2654435761u) & (cap - 1u);
}

static inline bool fd_ctx_key_eq(const reactor_event_ctx_t *e, int fd, bool for_write) {
#ifdef __linux__
    (void)for_write;
    return e->fd == fd;
#else
    return e->fd == fd && e->for_write == for_write;
#endif
}

static bool fd_ctx_table_grow_locked(cwist_reactor_t *r) {
    size_t cap = r->fd_bucket_cap;
    if (cap > 0 && r->fd_active_count * 4 < cap * 3) return true;
    size_t new_cap = cap ? cap * 2 : 256;
    if (new_cap > SIZE_MAX / sizeof(reactor_event_ctx_t *)) return false;
    reactor_event_ctx_t **nb = cwist_alloc(new_cap * sizeof(*nb));
    if (!nb) return false;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
    memset(nb, 0, new_cap * sizeof(*nb));
    for (size_t i = 0; i < cap; i++) {
        reactor_event_ctx_t *cur = r->fd_buckets[i];
        while (cur) {
            reactor_event_ctx_t *next = cur->fd_next;
            size_t idx = fd_ctx_bucket_idx(cur->fd, cur->for_write, new_cap);
            cur->fd_next = nb[idx];
            nb[idx] = cur;
            cur = next;
        }
    }
    cwist_free(r->fd_buckets);
    r->fd_buckets = nb;
    r->fd_bucket_cap = new_cap;
    return true;
}

static reactor_event_ctx_t *fd_ctx_replace_locked(cwist_reactor_t *r, int fd, bool for_write,
                                                  reactor_event_ctx_t *new_ctx) {
    reactor_event_ctx_t *old_ctx = NULL;
    if (r->fd_bucket_cap > 0) {
        size_t idx = fd_ctx_bucket_idx(fd, for_write, r->fd_bucket_cap);
        reactor_event_ctx_t **pp = &r->fd_buckets[idx];
        while (*pp) {
            if (fd_ctx_key_eq(*pp, fd, for_write)) {
                old_ctx = *pp;
                *pp = old_ctx->fd_next;
                old_ctx->fd_next = NULL;
                old_ctx->slot_state = REACTOR_SLOT_RETIRED;
                r->fd_active_count--;
                break;
            }
            pp = &(*pp)->fd_next;
        }
    }
    if (new_ctx && fd_ctx_table_grow_locked(r)) {
        size_t idx = fd_ctx_bucket_idx(fd, for_write, r->fd_bucket_cap);
        new_ctx->for_write = for_write;
        new_ctx->slot_state = REACTOR_SLOT_ACTIVE;
        new_ctx->fd_next = r->fd_buckets[idx];
        r->fd_buckets[idx] = new_ctx;
        r->fd_active_count++;
    } else if (new_ctx) {
        /* OOM on bucket growth: still mark active so dispatch runs it. */
        new_ctx->for_write = for_write;
        new_ctx->slot_state = REACTOR_SLOT_ACTIVE;
        new_ctx->fd_next = NULL;
    }
    return old_ctx;
}

static bool fd_ctx_remove_ptr_locked(cwist_reactor_t *r, reactor_event_ctx_t *target) {
    if (!r->fd_bucket_cap || !target) return false;
    size_t idx = fd_ctx_bucket_idx(target->fd, target->for_write, r->fd_bucket_cap);
    reactor_event_ctx_t **pp = &r->fd_buckets[idx];
    while (*pp) {
        if (*pp == target) {
            *pp = target->fd_next;
            target->fd_next = NULL;
            r->fd_active_count--;
            return true;
        }
        pp = &(*pp)->fd_next;
    }
    return false;
}

static void fd_ctx_restore_locked(cwist_reactor_t *r, reactor_event_ctx_t *old_ctx) {
    if (!old_ctx) return;
    old_ctx->slot_state = REACTOR_SLOT_ACTIVE;
    if (fd_ctx_table_grow_locked(r)) {
        size_t idx = fd_ctx_bucket_idx(old_ctx->fd, old_ctx->for_write, r->fd_bucket_cap);
        old_ctx->fd_next = r->fd_buckets[idx];
        r->fd_buckets[idx] = old_ctx;
        r->fd_active_count++;
    } else {
        old_ctx->fd_next = NULL;
    }
}

static void fd_ctx_retire_locked(cwist_reactor_t *r, reactor_event_ctx_t *old_ctx) {
    if (!old_ctx) return;
    __atomic_store_n(&old_ctx->cb, NULL, __ATOMIC_RELEASE);
    old_ctx->slot_state = REACTOR_SLOT_RETIRED;
    if (!r->in_poll_loop) {
        free_reactor_ctx_locked(r, old_ctx);
        return;
    }
    old_ctx->retire_epoch = r->poll_epoch;
    old_ctx->fd_next = r->retire_head;
    r->retire_head = old_ctx;
}

static void fd_ctx_drain_retired_locked(cwist_reactor_t *r, uint64_t up_to_epoch, bool drain_all) {
    reactor_event_ctx_t **pp = &r->retire_head;
    while (*pp) {
        reactor_event_ctx_t *cur = *pp;
        if (drain_all || cur->retire_epoch <= up_to_epoch) {
            *pp = cur->fd_next;
            free_reactor_ctx_locked(r, cur);
            continue;
        }
        pp = &cur->fd_next;
    }
}
#endif

bool cwist_reactor_post(cwist_reactor_t *r, cwist_reactor_post_t *node) {
    if (!r || !node || !node->cb) return false;
    cwist_reactor_post_t *head = atomic_load_explicit(&r->post_head, memory_order_relaxed);
    do {
        node->next = head;
    } while (!atomic_compare_exchange_weak_explicit(&r->post_head, &head, node,
                                                    memory_order_release, memory_order_relaxed));
    /* Wake only on the first post of a pending batch. A non-empty stack
     * already has a wake pending; another write would be redundant. */
    if (head == NULL) {
        pthread_mutex_lock(&r->wake_lock);
        int wr = atomic_load_explicit(&r->wake_wr, memory_order_relaxed);
        if (wr >= 0) {
            uint64_t one = 1;
            ssize_t ign = write(wr, &one, sizeof(one));
            (void)ign; /* EAGAIN means the run thread is already awake. */
        }
        pthread_mutex_unlock(&r->wake_lock);
    }
    return true;
}

/* Pop the whole MPSC stack and run the callbacks oldest-first.  Only ever
 * called by the reactor's run thread (or destroy, after it has stopped). */
static void reactor_drain_posts(cwist_reactor_t *r) {
    cwist_reactor_post_t *list =
        atomic_exchange_explicit(&r->post_head, NULL, memory_order_acquire);
    cwist_reactor_post_t *rev = NULL;
    while (list) {
        cwist_reactor_post_t *next = list->next;
        list->next = rev;
        rev = list;
        list = next;
    }
    while (rev) {
        cwist_reactor_post_t *next = rev->next;
        rev->cb(rev->ctx);
        rev = next;
    }
}

/* run flag: cleared by cwist_reactor_stop() from any thread. */
static bool reactor_running(cwist_reactor_t *r) {
    return __atomic_load_n(&r->running, __ATOMIC_ACQUIRE) &&
           (r->ignore_global_shutdown || atomic_load(&g_cwist_running));
}

void cwist_reactor_ignore_global_shutdown(cwist_reactor_t *reactor) {
    if (reactor) reactor->ignore_global_shutdown = true;
}

/* ---- one-shot timers (min-heap, run thread only) ---- */

/* Upper bound on any poll wait, timers or not: the shutdown flags are only
 * re-checked between waits (see cwist_reactor_run). */
#define REACTOR_IDLE_WAIT_NS 100000000ull

static uint64_t reactor_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void timer_heap_place(cwist_reactor_t *r, uint32_t i, cwist_reactor_timer_t *t) {
    r->timer_heap[i] = t;
    t->heap_slot = i + 1;
}

static void timer_heap_up(cwist_reactor_t *r, uint32_t i) {
    cwist_reactor_timer_t *t = r->timer_heap[i];
    while (i > 0) {
        uint32_t parent = (i - 1) / 2;
        if (r->timer_heap[parent]->deadline_ns <= t->deadline_ns) break;
        timer_heap_place(r, i, r->timer_heap[parent]);
        i = parent;
    }
    timer_heap_place(r, i, t);
}

static void timer_heap_down(cwist_reactor_t *r, uint32_t i) {
    cwist_reactor_timer_t *t = r->timer_heap[i];
    for (;;) {
        uint32_t child = 2 * i + 1;
        if (child >= r->timer_n) break;
        if (child + 1 < r->timer_n &&
            r->timer_heap[child + 1]->deadline_ns < r->timer_heap[child]->deadline_ns)
            child++;
        if (t->deadline_ns <= r->timer_heap[child]->deadline_ns) break;
        timer_heap_place(r, i, r->timer_heap[child]);
        i = child;
    }
    timer_heap_place(r, i, t);
}

static void timer_heap_remove(cwist_reactor_t *r, cwist_reactor_timer_t *t) {
    uint32_t i = t->heap_slot - 1;
    t->heap_slot = 0;
    cwist_reactor_timer_t *last = r->timer_heap[--r->timer_n];
    if (i == r->timer_n) return;
    timer_heap_place(r, i, last);
    if (i > 0 && r->timer_heap[(i - 1) / 2]->deadline_ns > last->deadline_ns)
        timer_heap_up(r, i);
    else
        timer_heap_down(r, i);
}

void cwist_reactor_timer_init(cwist_reactor_timer_t *timer, void (*cb)(void *ctx), void *ctx) {
    if (!timer) return;
    timer->deadline_ns = 0;
    timer->heap_slot = 0;
    timer->cb = cb;
    timer->ctx = ctx;
}

bool cwist_reactor_timer_arm(cwist_reactor_t *r, cwist_reactor_timer_t *timer, uint64_t delay_us) {
    if (!r || !timer || !timer->cb) return false;
    if (r->timer_n == r->timer_cap) {
        if (r->timer_cap > UINT32_MAX / 2) return false;
        uint32_t cap = r->timer_cap ? r->timer_cap * 2 : 64;
#if SIZE_MAX <= UINT32_MAX
        if (cap > SIZE_MAX / sizeof(cwist_reactor_timer_t *)) return false;
#endif
        cwist_reactor_timer_t **heap = cwist_alloc(cap * sizeof(*heap));
        if (!heap) return false;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(heap);
        if (r->timer_n) memcpy(heap, r->timer_heap, r->timer_n * sizeof(*heap));
        cwist_free(r->timer_heap);
        r->timer_heap = heap;
        r->timer_cap = cap;
    }
    if (timer->heap_slot) timer_heap_remove(r, timer);
    uint64_t delay_ns = delay_us > UINT64_MAX / 1000ull ? UINT64_MAX : delay_us * 1000ull;
    uint64_t now = reactor_now_ns();
    timer->deadline_ns = delay_ns > UINT64_MAX - now ? UINT64_MAX : now + delay_ns;
    r->timer_n++;
    timer_heap_place(r, r->timer_n - 1, timer);
    timer_heap_up(r, r->timer_n - 1);
    return true;
}

void cwist_reactor_timer_cancel(cwist_reactor_t *r, cwist_reactor_timer_t *timer) {
    if (!r || !timer || !timer->heap_slot) return;
    timer_heap_remove(r, timer);
}

bool cwist_reactor_timer_armed(const cwist_reactor_timer_t *timer) {
    return timer && timer->heap_slot != 0;
}

/* Fire every timer whose deadline has passed.  At most the timers armed on
 * entry run, so a callback that re-arms itself with a zero delay waits for
 * the next round instead of spinning here. */
static void reactor_run_timers(cwist_reactor_t *r) {
    if (r->timer_n == 0) return;
    uint64_t now = reactor_now_ns();
    uint32_t budget = r->timer_n;
    while (budget-- > 0 && r->timer_n > 0 && r->timer_heap[0]->deadline_ns <= now) {
        cwist_reactor_timer_t *t = r->timer_heap[0];
        timer_heap_remove(r, t);
        t->cb(t->ctx);
    }
}

/* Poll wait for this round: the time to the earliest timer, capped at the
 * idle wait. */
static uint64_t reactor_wait_ns(const cwist_reactor_t *r) {
    if (r->timer_n == 0) return REACTOR_IDLE_WAIT_NS;
    uint64_t now = reactor_now_ns();
    uint64_t deadline = r->timer_heap[0]->deadline_ns;
    if (deadline <= now) return 0;
    uint64_t wait = deadline - now;
    return wait < REACTOR_IDLE_WAIT_NS ? wait : REACTOR_IDLE_WAIT_NS;
}

static void reactor_wake_cb(int fd, void *ctx) {
    cwist_reactor_t *r = *(cwist_reactor_t *const *)ctx;
    uint64_t buf[8];
    while (read(fd, buf, sizeof(buf)) > 0) {
    }
    reactor_drain_posts(r);
    /* One-shot slots are recycled after firing: re-arm for the next post. */
    if (!cwist_reactor_add(r, fd, reactor_wake_cb, &r, sizeof(r))) {
        pthread_mutex_lock(&r->wake_lock);
        int wr = atomic_exchange_explicit(&r->wake_wr, -1, memory_order_relaxed);
        r->wake_fd = -1;
        close(fd);
        if (wr >= 0 && wr != fd) close(wr);
        pthread_mutex_unlock(&r->wake_lock);
    }
}

cwist_reactor_t *cwist_reactor_create(void) {
    cwist_reactor_t *r = cwist_alloc(sizeof(cwist_reactor_t));
    if (!r) return NULL;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(r);
    memset(r, 0, sizeof(cwist_reactor_t));
    __atomic_store_n(&r->running, false, __ATOMIC_RELEASE);
    pthread_mutex_init(&r->pool_lock, NULL);
    pthread_mutex_init(&r->wake_lock, NULL);
#ifdef __linux__
    pthread_mutex_init(&r->impl.sq_lock, NULL);
#endif

#ifdef __linux__
    r->impl.use_epoll = false;
    /* CWIST_REACTOR_BACKEND=epoll forces the epoll path for A/B measurement;
     * any other value (or unset) keeps io_uring as the default. */
    {
        const char *backend = getenv("CWIST_REACTOR_BACKEND");
        if (backend && strcmp(backend, "epoll") == 0) r->impl.use_epoll = true;
    }
    struct io_uring_params p;
    memset(&p, 0, sizeof(p));
    int fd = r->impl.use_epoll ? -1 : sys_io_uring_setup(4096, &p);
    if (fd >= 0) {
        r->impl.ring_fd = fd;
        r->impl.sq_ring_sz = sq_ring_size(&p);
        r->impl.cq_ring_sz = cq_ring_size(&p);
        r->impl.sqes_sz = p.sq_entries * sizeof(struct io_uring_sqe);

        void *sq_ptr = mmap_ring(fd, r->impl.sq_ring_sz, IORING_OFF_SQ_RING);
        void *cq_ptr = mmap_ring(fd, r->impl.cq_ring_sz, IORING_OFF_CQ_RING);
        void *sqes_ptr = mmap_ring(fd, r->impl.sqes_sz, IORING_OFF_SQES);

        if (sq_ptr && cq_ptr && sqes_ptr) {
            r->impl.sq_head = (uint32_t *)((char *)sq_ptr + p.sq_off.head);
            r->impl.sq_tail = (uint32_t *)((char *)sq_ptr + p.sq_off.tail);
            r->impl.sq_ring_mask = (uint32_t *)((char *)sq_ptr + p.sq_off.ring_mask);
            r->impl.sq_array = (uint32_t *)((char *)sq_ptr + p.sq_off.array);
            r->impl.sqes = sqes_ptr;
            r->impl.sq_entries = p.sq_entries;

            r->impl.cq_head = (uint32_t *)((char *)cq_ptr + p.cq_off.head);
            r->impl.cq_tail = (uint32_t *)((char *)cq_ptr + p.cq_off.tail);
            r->impl.cq_ring_mask = (uint32_t *)((char *)cq_ptr + p.cq_off.ring_mask);
            r->impl.cqes = (struct io_uring_cqe *)((char *)cq_ptr + p.cq_off.cqes);
            r->impl.cq_entries = p.cq_entries;
            r->impl.active = true;

            /* Identity SQE mapping is fixed for the ring's lifetime; fill it
             * once here instead of rewriting sq_array on every submission. */
            for (uint32_t i = 0; i < p.sq_entries; i++) r->impl.sq_array[i] = i;

#ifdef REACTOR_HAS_PBUF_RING
            if (cwist_rx_uring_env_enabled() && cwist_rx_pbuf_env_enabled()) {
                (void)reactor_pbuf_add_group(r, cwist_rx_pbuf_initial_count());
            }
#endif
        } else {
            if (sq_ptr) munmap(sq_ptr, r->impl.sq_ring_sz);
            if (cq_ptr) munmap(cq_ptr, r->impl.cq_ring_sz);
            if (sqes_ptr) munmap(sqes_ptr, r->impl.sqes_sz);
            close(fd);
            r->impl.use_epoll = true;
        }
    } else {
        r->impl.use_epoll = true;
    }

    if (r->impl.use_epoll) {
        r->impl.epoll_fd = epoll_create1(EPOLL_CLOEXEC);
        if (r->impl.epoll_fd < 0) {
            pthread_mutex_destroy(&r->impl.sq_lock);
            pthread_mutex_destroy(&r->wake_lock);
            pthread_mutex_destroy(&r->pool_lock);
            cwist_free(r);
            return NULL;
        }
    }
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    r->impl.kq_fd = kqueue();
    if (r->impl.kq_fd < 0) {
        pthread_mutex_destroy(&r->wake_lock);
        pthread_mutex_destroy(&r->pool_lock);
        cwist_free(r);
        return NULL;
    }
    {
        int kq_fl = fcntl(r->impl.kq_fd, F_GETFD, 0);
        if (kq_fl >= 0) (void)fcntl(r->impl.kq_fd, F_SETFD, kq_fl | FD_CLOEXEC);
    }
#endif
    atomic_init(&r->post_head, NULL);
#ifdef __linux__
    r->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    atomic_init(&r->wake_wr, r->wake_fd);
#else
    r->wake_fd = -1;
    atomic_init(&r->wake_wr, -1);
    {
        int pfds[2];
        if (pipe(pfds) == 0) {
            for (int i = 0; i < 2; i++) {
                int fl = fcntl(pfds[i], F_GETFL, 0);
                if (fl >= 0) fcntl(pfds[i], F_SETFL, fl | O_NONBLOCK);
                int fd_fl = fcntl(pfds[i], F_GETFD, 0);
                if (fd_fl >= 0) (void)fcntl(pfds[i], F_SETFD, fd_fl | FD_CLOEXEC);
            }
            r->wake_fd = pfds[0];
            atomic_init(&r->wake_wr, pfds[1]);
        }
    }
#endif
    /* Poll the wake fd on every backend. IORING_REGISTER_EVENTFD notifies
     * an external eventfd when CQEs arrive; writes to it do not create CQEs
     * or interrupt io_uring_enter. The one-shot poll is re-armed by
     * reactor_wake_cb, including when posts arrive during a dispatch. */
    if (r->wake_fd >= 0 && !cwist_reactor_add(r, r->wake_fd, reactor_wake_cb, &r, sizeof(r))) {
        /* Wake best-effort: the run loop still drains the stack each round. */
        pthread_mutex_lock(&r->wake_lock);
        int wr = atomic_exchange_explicit(&r->wake_wr, -1, memory_order_relaxed);
        int rd = r->wake_fd;
        r->wake_fd = -1;
        close(rd);
        if (wr >= 0 && wr != rd) close(wr);
        pthread_mutex_unlock(&r->wake_lock);
    }
    return r;
}

static _Atomic(cwist_reactor_destroy_hook_fn) g_reactor_destroy_hook;

void cwist_reactor_internal_set_destroy_hook(cwist_reactor_destroy_hook_fn hook) {
    atomic_store(&g_reactor_destroy_hook, hook);
}

void cwist_reactor_destroy(cwist_reactor_t *reactor) {
    if (!reactor) return;
    cwist_reactor_destroy_hook_fn destroy_hook = atomic_load(&g_reactor_destroy_hook);
    if (destroy_hook) destroy_hook(reactor);
#ifdef __linux__
    latency_probe_dump(reactor);
#endif
    /* Run any completions posted after the run thread parked for good. */
    reactor_drain_posts(reactor);
    pthread_mutex_lock(&reactor->wake_lock);
    int wr = atomic_exchange_explicit(&reactor->wake_wr, -1, memory_order_relaxed);
    if (reactor->wake_fd >= 0) close(reactor->wake_fd);
    if (wr >= 0 && wr != reactor->wake_fd) close(wr);
    pthread_mutex_unlock(&reactor->wake_lock);
#ifdef __linux__
    if (!reactor->impl.use_epoll) {
#ifdef REACTOR_HAS_PBUF_RING
        reactor_pbuf_destroy_all(reactor);
#endif
        /* Teardown absorbed from io_uring_backend.c: unmap all three rings. */
        if (reactor->impl.sqes) munmap(reactor->impl.sqes, reactor->impl.sqes_sz);
        if (reactor->impl.cqes) {
            munmap((char *)reactor->impl.cqes -
                       (reactor->impl.cq_ring_sz -
                        reactor->impl.cq_entries * sizeof(struct io_uring_cqe)),
                   reactor->impl.cq_ring_sz);
        }
        if (reactor->impl.sq_array) {
            munmap((char *)reactor->impl.sq_array -
                       (reactor->impl.sq_ring_sz - reactor->impl.sq_entries * sizeof(uint32_t)),
                   reactor->impl.sq_ring_sz);
        }
        close(reactor->impl.ring_fd);
    } else {
        close(reactor->impl.epoll_fd);
        cwist_free(reactor->rx_ready);
    }
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    close(reactor->impl.kq_fd);
#endif
    pthread_mutex_destroy(&reactor->wake_lock);
    pthread_mutex_destroy(&reactor->pool_lock);
#ifdef __linux__
    pthread_mutex_destroy(&reactor->impl.sq_lock);
    /* Multishot accepts terminated with the ring; free their registrations. */
    reactor_accept_slot_t *as = reactor->accept_slots;
    while (as) {
        reactor_accept_slot_t *next = as->next;
        cwist_free(as);
        as = next;
    }
#endif
    cwist_free(reactor->fd_buckets);
    cwist_free(reactor->timer_heap);
#ifdef __linux__
    cwist_free(reactor->rx_cancel_retry);
#endif
    reactor_slot_chunk_t *chunk = reactor->chunks;
    while (chunk) {
        reactor_slot_chunk_t *next = chunk->next;
        cwist_free(chunk);
        chunk = next;
    }
    cwist_free(reactor);
}

#ifdef __linux__
/* Submit one SQE immediately: the reactor never batches or defers submission,
 * so a woken worker always sees the event on its next wait. */
static bool uring_submit(cwist_reactor_t *reactor, struct io_uring_sqe *out_sqe) {
    bool ok = false;
    pthread_mutex_lock(&reactor->impl.sq_lock);
    uint32_t tail = *reactor->impl.sq_tail;
    uint32_t head = __atomic_load_n(reactor->impl.sq_head, __ATOMIC_ACQUIRE);
    if (tail - head < reactor->impl.sq_entries) {
        uint32_t index = tail & *reactor->impl.sq_ring_mask;
        struct io_uring_sqe *sqe = &reactor->impl.sqes[index];
        memcpy(sqe, out_sqe, sizeof(*sqe));
        reactor_tsan_release(&reactor->impl);
        __atomic_store_n(reactor->impl.sq_tail, tail + 1, __ATOMIC_RELEASE);
        int sret = sys_io_uring_enter(reactor->impl.ring_fd, 1, 0, 0, NULL);
        if (sret >= 1) {
            ok = true;
        } else {
            if (cwist_async_debug_enabled()) {
                static _Atomic long dbg_enter_fail;
                long n = atomic_fetch_add(&dbg_enter_fail, 1) + 1;
                if (n <= 5 || n % 10000 == 0)
                    fprintf(stderr,
                            "[reactor] uring enter failed fd=%d sret=%d errno=%d(%s) sq=%u/%u total=%ld\n",
                            out_sqe->fd, sret, sret < 0 ? errno : 0,
                            sret < 0 ? strerror(errno) : "short submit", tail - head,
                            reactor->impl.sq_entries, n);
            }
            __atomic_store_n(reactor->impl.sq_tail, tail, __ATOMIC_RELEASE);
        }
    } else if (cwist_async_debug_enabled()) {
        static _Atomic long dbg_sq_full;
        long n = atomic_fetch_add(&dbg_sq_full, 1) + 1;
        if (n <= 5 || n % 10000 == 0)
            fprintf(stderr, "[reactor] SQ full fd=%d depth=%u/%u total=%ld\n", out_sqe->fd,
                    tail - head, reactor->impl.sq_entries, n);
    }
    pthread_mutex_unlock(&reactor->impl.sq_lock);
    return ok;
}
#endif

#ifdef __linux__
static bool rx_cancel_retry_push(cwist_reactor_t *r, uint64_t key, bool by_fd) {
    bool ok = false;
    pthread_mutex_lock(&r->pool_lock);
    uint32_t n = atomic_load_explicit(&r->rx_cancel_retry_n, memory_order_relaxed);
    for (uint32_t i = 0; i < n; i++) {
        if (r->rx_cancel_retry[i].key == key && r->rx_cancel_retry[i].by_fd == by_fd) {
            pthread_mutex_unlock(&r->pool_lock);
            return true;
        }
    }
    if (n == r->rx_cancel_retry_cap) {
        uint32_t cap = r->rx_cancel_retry_cap ? r->rx_cancel_retry_cap * 2u : 16u;
        void *nb = cwist_alloc((size_t)cap * sizeof(*r->rx_cancel_retry));
        if (!nb) {
            pthread_mutex_unlock(&r->pool_lock);
            return false;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
        if (n > 0) memcpy(nb, r->rx_cancel_retry, (size_t)n * sizeof(*r->rx_cancel_retry));
        cwist_free(r->rx_cancel_retry);
        r->rx_cancel_retry = nb;
        r->rx_cancel_retry_cap = cap;
    }
    r->rx_cancel_retry[n].key = key;
    r->rx_cancel_retry[n].by_fd = by_fd;
    atomic_store_explicit(&r->rx_cancel_retry_n, n + 1u, memory_order_release);
    ok = true;
    pthread_mutex_unlock(&r->pool_lock);
    return ok;
}

static void rx_cancel_retry_remove_ud(cwist_reactor_t *r, uint64_t target_ud) {
    if (atomic_load_explicit(&r->rx_cancel_retry_n, memory_order_acquire) == 0) return;
    pthread_mutex_lock(&r->pool_lock);
    uint32_t n = atomic_load_explicit(&r->rx_cancel_retry_n, memory_order_relaxed);
    for (uint32_t i = 0; i < n; ) {
        if (!r->rx_cancel_retry[i].by_fd && r->rx_cancel_retry[i].key == target_ud) {
            r->rx_cancel_retry[i] = r->rx_cancel_retry[--n];
            continue;
        }
        i++;
    }
    atomic_store_explicit(&r->rx_cancel_retry_n, n, memory_order_release);
    pthread_mutex_unlock(&r->pool_lock);
}

static void reactor_flush_rx_cancel_retries(cwist_reactor_t *r) {
    if (atomic_load_explicit(&r->rx_cancel_retry_n, memory_order_acquire) == 0) return;
    pthread_mutex_lock(&r->pool_lock);
    uint32_t n = atomic_load_explicit(&r->rx_cancel_retry_n, memory_order_relaxed);
    uint32_t cap = r->rx_cancel_retry_cap;
    void *entries_raw = r->rx_cancel_retry;
    r->rx_cancel_retry = NULL;
    r->rx_cancel_retry_cap = 0;
    atomic_store_explicit(&r->rx_cancel_retry_n, 0, memory_order_release);
    pthread_mutex_unlock(&r->pool_lock);

    if (!entries_raw || n == 0) {
        cwist_free(entries_raw);
        return;
    }
    struct {
        uint64_t key;
        bool by_fd;
    } *entries = entries_raw;
    uint32_t kept = 0;
    for (uint32_t i = 0; i < n; i++) {
        struct io_uring_sqe sqe;
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = IORING_OP_ASYNC_CANCEL;
        if (entries[i].by_fd) {
            sqe.fd = (int32_t)entries[i].key;
            sqe.cancel_flags = IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_ALL;
        } else {
            sqe.addr = entries[i].key;
        }
        sqe.user_data = 0;
        if (uring_submit(r, &sqe)) continue;
        entries[kept++] = entries[i];
    }
    if (kept == 0) {
        cwist_free(entries);
        return;
    }
    pthread_mutex_lock(&r->pool_lock);
    if (!r->rx_cancel_retry &&
        atomic_load_explicit(&r->rx_cancel_retry_n, memory_order_relaxed) == 0) {
        r->rx_cancel_retry = entries_raw;
        r->rx_cancel_retry_cap = cap;
        atomic_store_explicit(&r->rx_cancel_retry_n, kept, memory_order_release);
        pthread_mutex_unlock(&r->pool_lock);
        return;
    }
    pthread_mutex_unlock(&r->pool_lock);
    for (uint32_t i = 0; i < kept; i++) {
        (void)rx_cancel_retry_push(r, entries[i].key, entries[i].by_fd);
    }
    cwist_free(entries);
}

static void reactor_dispatch_dropped_rx(cwist_reactor_t *reactor, uint64_t user_data) {
    if (!(user_data & 1u)) return;
    rx_cancel_retry_remove_ud(reactor, user_data);
    void *conn = (void *)(uintptr_t)(user_data & ~(uint64_t)1u);
    if (reactor->rx_pbuf_mshot_cb) {
        reactor->rx_pbuf_mshot_cb(conn, -ECANCELED, NULL, 0, false, false);
    } else if (reactor->rx_pbuf_cb) {
        reactor->rx_pbuf_cb(conn, -ECANCELED, NULL, 0, false);
    } else if (reactor->rx_cb) {
        reactor->rx_cb(conn, -ECANCELED);
    }
}

/* Flush the deferred SQE queue with a single io_uring_enter for the whole
 * batch.  On batch failure (SQ momentarily full from concurrent cross-thread
 * submissions) fall back to per-SQE submits with a short retry; a final
 * failure closes the connection and recycles its slot, matching every
 * caller's add-failure path. */
static bool uring_submit_batch_checked(cwist_reactor_t *reactor, struct io_uring_sqe *batch,
                                       reactor_event_ctx_t **ctxs, uint32_t *gens, uint32_t n,
                                       uint32_t *out_kept_n) {
    bool ok = false;
    uint32_t valid_n = n;
    pthread_mutex_lock(&reactor->impl.sq_lock);
    if (gens && atomic_load_explicit(&g_arm_gen_used, memory_order_acquire)) {
        uint32_t keep = 0;
        for (uint32_t i = 0; i < n; i++) {
            reactor_event_ctx_t *ev_ctx = ctxs ? ctxs[i] : NULL;
            if ((int32_t)(gens[i] - fd_arm_gen(batch[i].fd)) < 0) {
                continue;
            }
            if (keep != i) {
                struct io_uring_sqe stale_sqe = batch[keep];
                uint32_t stale_gen = gens[keep];
                batch[keep] = batch[i];
                batch[i] = stale_sqe;
                gens[keep] = gens[i];
                gens[i] = stale_gen;
                if (ctxs) {
                    reactor_event_ctx_t *stale_ctx = ctxs[keep];
                    ctxs[keep] = ev_ctx;
                    ctxs[i] = stale_ctx;
                }
            }
            keep++;
        }
        valid_n = keep;
    }
    if (valid_n == 0) {
        ok = true;
    } else {
        uint32_t tail = *reactor->impl.sq_tail;
        uint32_t head = __atomic_load_n(reactor->impl.sq_head, __ATOMIC_ACQUIRE);
        if (tail - head + valid_n <= reactor->impl.sq_entries) {
            for (uint32_t i = 0; i < valid_n; i++) {
                uint32_t index = (tail + i) & *reactor->impl.sq_ring_mask;
                memcpy(&reactor->impl.sqes[index], &batch[i], sizeof(batch[i]));
            }
            reactor_tsan_release(&reactor->impl);
            __atomic_store_n(reactor->impl.sq_tail, tail + valid_n, __ATOMIC_RELEASE);
            uint32_t remaining = valid_n;
            while (remaining > 0) {
                int sret = sys_io_uring_enter(reactor->impl.ring_fd, remaining, 0, 0, NULL);
                if (sret <= 0) {
                    if (remaining == valid_n) {
                        __atomic_store_n(reactor->impl.sq_tail, tail, __ATOMIC_RELEASE);
                    } else {
                        /* Some SQEs were already consumed by the kernel: keep the
                         * rest queued in the SQ ring and do not duplicate them. */
                        reactor->sq_unsubmitted += remaining;
                        ok = true;
                    }
                    break;
                }
                if ((uint32_t)sret >= remaining) {
                    ok = true;
                    break;
                }
                remaining -= (uint32_t)sret;
            }
        }
    }
    pthread_mutex_unlock(&reactor->impl.sq_lock);
    if (out_kept_n) *out_kept_n = valid_n;
    return ok;
}

static bool uring_submit_batch(cwist_reactor_t *reactor, struct io_uring_sqe *batch, uint32_t n) {
    return uring_submit_batch_checked(reactor, batch, NULL, NULL, n, NULL);
}

static bool uring_submit_checked(cwist_reactor_t *reactor, struct io_uring_sqe *out_sqe,
                                 uint32_t arm_gen, bool *out_stale) {
    bool ok = false;
    bool stale = false;
    pthread_mutex_lock(&reactor->impl.sq_lock);
    if (atomic_load_explicit(&g_arm_gen_used, memory_order_acquire) &&
        (int32_t)(arm_gen - fd_arm_gen(out_sqe->fd)) < 0) {
        stale = true;
    } else {
        uint32_t tail = *reactor->impl.sq_tail;
        uint32_t head = __atomic_load_n(reactor->impl.sq_head, __ATOMIC_ACQUIRE);
        if (tail - head < reactor->impl.sq_entries) {
            uint32_t index = tail & *reactor->impl.sq_ring_mask;
            struct io_uring_sqe *sqe = &reactor->impl.sqes[index];
            memcpy(sqe, out_sqe, sizeof(*sqe));
            reactor_tsan_release(&reactor->impl);
            __atomic_store_n(reactor->impl.sq_tail, tail + 1, __ATOMIC_RELEASE);
            int sret = sys_io_uring_enter(reactor->impl.ring_fd, 1, 0, 0, NULL);
            if (sret >= 1) {
                ok = true;
            } else {
                __atomic_store_n(reactor->impl.sq_tail, tail, __ATOMIC_RELEASE);
            }
        }
    }
    pthread_mutex_unlock(&reactor->impl.sq_lock);
    if (out_stale) *out_stale = stale;
    return ok;
}

/* Submit the deferred SQEs now.  Revalidate each entry's arm_gen while
 * holding sq_lock (the same lock used for cancellation submission) so a
 * concurrent foreign cwist_reactor_del() cannot slip between check and SQ
 * publication (issue #1524, #1795). */
static void flush_deferred(cwist_reactor_t *reactor) {
    uint32_t n = reactor->deferred_n;
    if (n == 0) return;
    uint64_t dropped_rx[1024];
    uint32_t dropped_rx_n = 0;
    uint32_t kept_n = n;
    bool ok = uring_submit_batch_checked(reactor, reactor->deferred_sqes, reactor->deferred_ctxs,
                                         reactor->deferred_gens, n, &kept_n);
    for (uint32_t i = kept_n; i < n; i++) {
        if (reactor->deferred_ctxs[i]) {
            free_reactor_ctx(reactor, reactor->deferred_ctxs[i]);
        } else if (reactor->deferred_sqes[i].user_data & 1u) {
            dropped_rx[dropped_rx_n++] = reactor->deferred_sqes[i].user_data;
        }
    }
    if (ok) {
        reactor->deferred_n = 0;
        for (uint32_t i = 0; i < dropped_rx_n; i++) {
            reactor_dispatch_dropped_rx(reactor, dropped_rx[i]);
        }
        return;
    }
    uint32_t kept = 0;
    for (uint32_t i = 0; i < kept_n; i++) {
        reactor_event_ctx_t *ev_ctx = reactor->deferred_ctxs[i];
        uint32_t gen = reactor->deferred_gens[i];
        bool entry_stale = false;
        if (uring_submit_checked(reactor, &reactor->deferred_sqes[i], gen, &entry_stale)) {
            continue;
        }
        if (entry_stale) {
            if (ev_ctx) {
                free_reactor_ctx(reactor, ev_ctx);
            } else if (reactor->deferred_sqes[i].user_data & 1u) {
                dropped_rx[dropped_rx_n++] = reactor->deferred_sqes[i].user_data;
            }
            continue;
        }
        if (kept != i) {
            reactor->deferred_sqes[kept] = reactor->deferred_sqes[i];
            reactor->deferred_ctxs[kept] = ev_ctx;
            reactor->deferred_gens[kept] = gen;
        }
        kept++;
    }
    if (kept && cwist_async_debug_enabled()) {
        fprintf(stderr, "[reactor] %u deferred submits failed; retrying next round\n", kept);
    }
    reactor->deferred_n = kept;
    for (uint32_t i = 0; i < dropped_rx_n; i++) {
        reactor_dispatch_dropped_rx(reactor, dropped_rx[i]);
    }
}

/* Copy the deferred SQEs into the SQ without an io_uring_enter: the run
 * loop's next wait enter carries to_submit, so a dispatch round costs one
 * enter total instead of wait-enter + flush-enter.  On SQ contention fall
 * back to the immediate flush so re-arms never stall. */
static void queue_deferred(cwist_reactor_t *reactor) {
    uint32_t n = reactor->deferred_n;
    if (n == 0) return;
    uint32_t dropped_n = 0;
    uint64_t dropped_rx[1024];
    uint32_t dropped_rx_n = 0;
    pthread_mutex_lock(&reactor->impl.sq_lock);
    bool check_gen = atomic_load_explicit(&g_arm_gen_used, memory_order_acquire);
    uint32_t tail = *reactor->impl.sq_tail;
    uint32_t head = __atomic_load_n(reactor->impl.sq_head, __ATOMIC_ACQUIRE);
    if (tail - head + n <= reactor->impl.sq_entries) {
        uint32_t queued = 0;
        for (uint32_t i = 0; i < n; i++) {
            reactor_event_ctx_t *ev_ctx = reactor->deferred_ctxs[i];
            if (check_gen &&
                (int32_t)(reactor->deferred_gens[i] - fd_arm_gen(reactor->deferred_sqes[i].fd)) <
                    0) {
                if (ev_ctx) {
                    reactor->deferred_ctxs[dropped_n++] = ev_ctx;
                } else if (reactor->deferred_sqes[i].user_data & 1u) {
                    dropped_rx[dropped_rx_n++] = reactor->deferred_sqes[i].user_data;
                }
                continue;
            }
            uint32_t index = (tail + queued) & *reactor->impl.sq_ring_mask;
            memcpy(&reactor->impl.sqes[index], &reactor->deferred_sqes[i],
                   sizeof(reactor->deferred_sqes[i]));
            queued++;
        }
        if (queued > 0) {
            reactor_tsan_release(&reactor->impl);
            __atomic_store_n(reactor->impl.sq_tail, tail + queued, __ATOMIC_RELEASE);
            reactor->sq_unsubmitted += queued;
        }
        reactor->deferred_n = 0;
    }
    pthread_mutex_unlock(&reactor->impl.sq_lock);
    for (uint32_t i = 0; i < dropped_n; i++) {
        free_reactor_ctx(reactor, reactor->deferred_ctxs[i]);
    }
    for (uint32_t i = 0; i < dropped_rx_n; i++) {
        reactor_dispatch_dropped_rx(reactor, dropped_rx[i]);
    }
    if (reactor->deferred_n) flush_deferred(reactor);
}
#endif

static bool reactor_add_common(cwist_reactor_t *reactor, int fd, cwist_reactor_cb_t cb,
                               const void *payload, size_t payload_size, bool for_write) {
    if (!reactor || fd < 0) return false;
    reactor_event_ctx_t *ev_ctx = alloc_reactor_ctx(reactor, fd, cb, payload, payload_size);
    if (!ev_ctx) return false;

#ifdef __linux__
    if (latency_probe_enabled()) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ev_ctx->armed_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    }
    if (!reactor->impl.use_epoll) {
        /* One-shot POLL_ADD: multishot (IORING_POLL_ADD_MULTI) was rejected
         * because the slot is recycled after firing, so a persistent poll
         * would re-dispatch into a recycled slot. */
        struct io_uring_sqe sqe;
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = IORING_OP_POLL_ADD;
        sqe.fd = fd;
        sqe.poll_events = for_write ? POLLOUT : POLLIN;
        sqe.user_data = (uint64_t)ev_ctx;
        ev_ctx->poll_events = sqe.poll_events;
        ev_ctx->arm_gen = fd_arm_gen(fd);
        /* Run-thread re-arms defer to the batch flush; everything else
         * submits immediately so remote workers wake from their wait. */
        if (reactor_on_run_thread(reactor) && reactor->dispatching &&
            reactor->deferred_n <
                (uint32_t)(sizeof(reactor->deferred_sqes) / sizeof(reactor->deferred_sqes[0]))) {
            uint32_t slot = reactor->deferred_n++;
            reactor->deferred_sqes[slot] = sqe;
            reactor->deferred_ctxs[slot] = ev_ctx;
            reactor->deferred_gens[slot] = ev_ctx->arm_gen;
            return true;
        }
        if (uring_submit(reactor, &sqe)) {
            return true;
        }
        free_reactor_ctx(reactor, ev_ctx);
        return false;
    } else {
        struct epoll_event ev;
        ev.events = (for_write ? EPOLLOUT : EPOLLIN) | EPOLLET | EPOLLONESHOT;
        ev.data.ptr = ev_ctx;
        /* Also takes the fd out of RX mode: the one-shot registration
         * replaces the edge-triggered one. Stored before epoll_ctl (#1684):
         * once the registration is live, the run thread can fire it and arm
         * RX mode, and an ONESHOT stored after that, from this (possibly
         * acceptor) thread, would make the run thread drop every RX event of
         * the connection. */
        uint8_t hint = epfd_get_state(fd);
        epfd_set_state(fd, EPFD_ONESHOT);
        pthread_mutex_lock(&reactor->pool_lock);
        reactor_event_ctx_t *old_ctx = fd_ctx_replace_locked(reactor, fd, for_write, ev_ctx);
        pthread_mutex_unlock(&reactor->pool_lock);
        if (epoll_register_hinted(reactor->impl.epoll_fd, fd, &ev, hint)) {
            if (old_ctx) {
                pthread_mutex_lock(&reactor->pool_lock);
                fd_ctx_retire_locked(reactor, old_ctx);
                pthread_mutex_unlock(&reactor->pool_lock);
            }
            return true;
        }
        int err = errno;
        pthread_mutex_lock(&reactor->pool_lock);
        bool removed = fd_ctx_remove_ptr_locked(reactor, ev_ctx);
        if (old_ctx) {
            if (removed && err != ENOENT && err != EBADF) {
                fd_ctx_restore_locked(reactor, old_ctx);
            } else {
                fd_ctx_retire_locked(reactor, old_ctx);
            }
        }
        if (removed || ev_ctx->slot_state == REACTOR_SLOT_ACTIVE) {
            free_reactor_ctx_locked(reactor, ev_ctx);
        }
        pthread_mutex_unlock(&reactor->pool_lock);
        if (removed) {
            epfd_set_state(fd, (err == ENOENT || err == EBADF) ? EPFD_UNKNOWN : hint);
        }
        return false;
    }
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    struct kevent change;
    EV_SET(&change, fd, for_write ? EVFILT_WRITE : EVFILT_READ, EV_ADD | EV_CLEAR | EV_ONESHOT, 0,
           0, ev_ctx);
    pthread_mutex_lock(&reactor->pool_lock);
    reactor_event_ctx_t *old_ctx = fd_ctx_replace_locked(reactor, fd, for_write, ev_ctx);
    pthread_mutex_unlock(&reactor->pool_lock);
    if (kevent(reactor->impl.kq_fd, &change, 1, NULL, 0, NULL) == 0) {
        if (old_ctx) {
            pthread_mutex_lock(&reactor->pool_lock);
            fd_ctx_retire_locked(reactor, old_ctx);
            pthread_mutex_unlock(&reactor->pool_lock);
        }
        return true;
    }
    int err = errno;
    pthread_mutex_lock(&reactor->pool_lock);
    bool removed = fd_ctx_remove_ptr_locked(reactor, ev_ctx);
    if (old_ctx) {
        if (removed && err != ENOENT && err != EBADF) {
            fd_ctx_restore_locked(reactor, old_ctx);
        } else {
            fd_ctx_retire_locked(reactor, old_ctx);
        }
    }
    if (removed || ev_ctx->slot_state == REACTOR_SLOT_ACTIVE) {
        free_reactor_ctx_locked(reactor, ev_ctx);
    }
    pthread_mutex_unlock(&reactor->pool_lock);
    return false;
#endif
    free_reactor_ctx(reactor, ev_ctx);
    return false;
}

bool cwist_reactor_is_single_slot(const cwist_reactor_t *reactor) {
#ifdef __linux__
    return reactor && reactor->impl.use_epoll;
#else
    (void)reactor;
    return false;
#endif
}

bool cwist_reactor_add(cwist_reactor_t *reactor, int fd, cwist_reactor_cb_t cb, const void *payload,
                       size_t payload_size) {
    return reactor_add_common(reactor, fd, cb, payload, payload_size, false);
}

bool cwist_reactor_add_out(cwist_reactor_t *reactor, int fd, cwist_reactor_cb_t cb,
                           const void *payload, size_t payload_size) {
    return reactor_add_common(reactor, fd, cb, payload, payload_size, true);
}

bool cwist_reactor_mod(cwist_reactor_t *reactor, int fd, cwist_reactor_cb_t cb, const void *payload,
                       size_t payload_size) {
    if (!reactor || fd < 0) return false;
    reactor_event_ctx_t *ev_ctx = alloc_reactor_ctx(reactor, fd, cb, payload, payload_size);
    if (!ev_ctx) return false;

#ifdef __linux__
    if (!reactor->impl.use_epoll) {
        struct io_uring_sqe sqes[2];
        memset(sqes, 0, sizeof(sqes));
        sqes[0].opcode = IORING_OP_ASYNC_CANCEL;
        sqes[0].fd = fd;
        sqes[0].cancel_flags = IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_ALL;
        sqes[0].flags = IOSQE_IO_HARDLINK;
        sqes[1].opcode = IORING_OP_POLL_ADD;
        sqes[1].fd = fd;
        sqes[1].poll_events = POLLIN;
        sqes[1].user_data = (uint64_t)ev_ctx;
        ev_ctx->poll_events = POLLIN;
        ev_ctx->arm_gen = fd_arm_gen_bump(fd, true);
        if (uring_submit_batch(reactor, sqes, 2)) {
            return true;
        }
        free_reactor_ctx(reactor, ev_ctx);
        return false;
    } else {
        struct epoll_event ev;
        ev.events = EPOLLIN | EPOLLET | EPOLLONESHOT;
        ev.data.ptr = ev_ctx;
        /* Before epoll_ctl, for the reason given in the add path (#1684). */
        uint8_t prev_hint = epfd_get_state(fd);
        epfd_set_state(fd, EPFD_ONESHOT);
        pthread_mutex_lock(&reactor->pool_lock);
        reactor_event_ctx_t *old_ctx = fd_ctx_replace_locked(reactor, fd, false, ev_ctx);
        pthread_mutex_unlock(&reactor->pool_lock);
        if (epoll_ctl(reactor->impl.epoll_fd, EPOLL_CTL_MOD, fd, &ev) == 0) {
            if (old_ctx) {
                pthread_mutex_lock(&reactor->pool_lock);
                fd_ctx_retire_locked(reactor, old_ctx);
                pthread_mutex_unlock(&reactor->pool_lock);
            }
            return true;
        }
        int err = errno;
        pthread_mutex_lock(&reactor->pool_lock);
        bool removed = fd_ctx_remove_ptr_locked(reactor, ev_ctx);
        if (old_ctx) {
            if (removed && err != ENOENT && err != EBADF) {
                fd_ctx_restore_locked(reactor, old_ctx);
            } else {
                fd_ctx_retire_locked(reactor, old_ctx);
            }
        }
        if (removed || ev_ctx->slot_state == REACTOR_SLOT_ACTIVE) {
            free_reactor_ctx_locked(reactor, ev_ctx);
        }
        pthread_mutex_unlock(&reactor->pool_lock);
        if (removed) {
            epfd_set_state(fd, (err == ENOENT || err == EBADF) ? EPFD_UNKNOWN : prev_hint);
        }
        return false;
    }
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    struct kevent change;
    EV_SET(&change, fd, EVFILT_READ, EV_ADD | EV_CLEAR | EV_ONESHOT, 0, 0, ev_ctx);
    pthread_mutex_lock(&reactor->pool_lock);
    reactor_event_ctx_t *old_ctx = fd_ctx_replace_locked(reactor, fd, false, ev_ctx);
    pthread_mutex_unlock(&reactor->pool_lock);
    if (kevent(reactor->impl.kq_fd, &change, 1, NULL, 0, NULL) == 0) {
        if (old_ctx) {
            pthread_mutex_lock(&reactor->pool_lock);
            fd_ctx_retire_locked(reactor, old_ctx);
            pthread_mutex_unlock(&reactor->pool_lock);
        }
        return true;
    }
    int err = errno;
    pthread_mutex_lock(&reactor->pool_lock);
    bool removed = fd_ctx_remove_ptr_locked(reactor, ev_ctx);
    if (old_ctx) {
        if (removed && err != ENOENT && err != EBADF) {
            fd_ctx_restore_locked(reactor, old_ctx);
        } else {
            fd_ctx_retire_locked(reactor, old_ctx);
        }
    }
    if (removed || ev_ctx->slot_state == REACTOR_SLOT_ACTIVE) {
        free_reactor_ctx_locked(reactor, ev_ctx);
    }
    pthread_mutex_unlock(&reactor->pool_lock);
    return false;
#endif
    free_reactor_ctx(reactor, ev_ctx);
    return false;
}

static bool reactor_del_common(cwist_reactor_t *reactor, int fd, bool *out_dropped_rx) {
    if (out_dropped_rx) *out_dropped_rx = false;
    if (!reactor || fd < 0) return false;

#ifdef __linux__
    if (!reactor->impl.use_epoll) {
        /* A POLL or RECV still waiting in the deferred queue is not in the
         * kernel yet, so the cancel below cannot reach it; drop it here, or it
         * would be submitted after the caller closed the fd and freed buffers. */
        if (reactor_on_run_thread(reactor)) {
            uint32_t kept = 0;
            for (uint32_t i = 0; i < reactor->deferred_n; i++) {
                reactor_event_ctx_t *ev_ctx = reactor->deferred_ctxs[i];
                if (reactor->deferred_sqes[i].fd == fd) {
                    if (!ev_ctx && (reactor->deferred_sqes[i].user_data & 1u)) {
                        if (out_dropped_rx) *out_dropped_rx = true;
                    }
                    if (ev_ctx) free_reactor_ctx(reactor, ev_ctx);
                    continue;
                }
                reactor->deferred_sqes[kept] = reactor->deferred_sqes[i];
                reactor->deferred_ctxs[kept] = ev_ctx;
                reactor->deferred_gens[kept] = reactor->deferred_gens[i];
                kept++;
            }
            reactor->deferred_n = kept;
        }
        struct io_uring_sqe sqe;
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = IORING_OP_ASYNC_CANCEL;
        sqe.fd = fd;
        sqe.cancel_flags = IORING_ASYNC_CANCEL_FD | IORING_ASYNC_CANCEL_ALL;
        sqe.user_data = 0;
        fd_arm_gen_bump(fd, false);
        return uring_submit(reactor, &sqe);
    } else {
        struct epoll_event ev;
        epfd_set_state(fd, EPFD_UNKNOWN);
        bool ok = epoll_ctl(reactor->impl.epoll_fd, EPOLL_CTL_DEL, fd, &ev) == 0;
        pthread_mutex_lock(&reactor->pool_lock);
        reactor_event_ctx_t *old_ctx = fd_ctx_replace_locked(reactor, fd, false, NULL);
        fd_ctx_retire_locked(reactor, old_ctx);
        pthread_mutex_unlock(&reactor->pool_lock);
        return ok;
    }
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    struct kevent change;
    EV_SET(&change, fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    bool ok_rd = kevent(reactor->impl.kq_fd, &change, 1, NULL, 0, NULL) == 0;
    EV_SET(&change, fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
    bool ok_wr = kevent(reactor->impl.kq_fd, &change, 1, NULL, 0, NULL) == 0;
    pthread_mutex_lock(&reactor->pool_lock);
    reactor_event_ctx_t *old_rd = fd_ctx_replace_locked(reactor, fd, false, NULL);
    fd_ctx_retire_locked(reactor, old_rd);
    reactor_event_ctx_t *old_wr = fd_ctx_replace_locked(reactor, fd, true, NULL);
    fd_ctx_retire_locked(reactor, old_wr);
    pthread_mutex_unlock(&reactor->pool_lock);
    return ok_rd || ok_wr;
#else
    return false;
#endif
}

bool cwist_reactor_del(cwist_reactor_t *reactor, int fd) {
    return reactor_del_common(reactor, fd, NULL);
}

#ifdef __linux__
bool cwist_reactor_rx_cancel(cwist_reactor_t *reactor, int fd) {
    if (!reactor || fd < 0 || reactor->impl.use_epoll) return false;
    bool dropped_rx = false;
    bool submitted = reactor_del_common(reactor, fd, &dropped_rx);
    if (dropped_rx) return false;
    if (submitted) return true;
    /* Retry on submit failure so callers waiting for !has_more do not stall. */
    return rx_cancel_retry_push(reactor, (uint64_t)(unsigned)fd, true);
}

int cwist_reactor_rx_cancel_conn(cwist_reactor_t *reactor, void *conn) {
    if (!reactor || reactor->impl.use_epoll || !conn) return 0;
    if (((uintptr_t)conn & 1u) != 0) return 0;
    uint64_t target_ud = (uint64_t)(uintptr_t)conn | 1u;
    if (reactor_on_run_thread(reactor)) {
        uint32_t kept = 0;
        bool dropped = false;
        for (uint32_t i = 0; i < reactor->deferred_n; i++) {
            reactor_event_ctx_t *ev_ctx = reactor->deferred_ctxs[i];
            if (!ev_ctx && reactor->deferred_sqes[i].user_data == target_ud) {
                dropped = true;
                continue;
            }
            reactor->deferred_sqes[kept] = reactor->deferred_sqes[i];
            reactor->deferred_ctxs[kept] = ev_ctx;
            reactor->deferred_gens[kept] = reactor->deferred_gens[i];
            kept++;
        }
        reactor->deferred_n = kept;
        if (dropped) {
            rx_cancel_retry_remove_ud(reactor, target_ud);
            return 0;
        }
    }
    struct io_uring_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = IORING_OP_ASYNC_CANCEL;
    /* cancel_flags == 0 targets the single request matching user_data in addr
     * without canceling unrelated ops on a transferred or reused fd (#2126). */
    sqe.addr = target_ud;
    sqe.user_data = 0;
    if (uring_submit(reactor, &sqe)) return 1;
    if (rx_cancel_retry_push(reactor, target_ud, false)) return 2;
    return -1;
}
#endif

/* CWIST_REACTOR_DRAIN_CHUNK: cooperative-queuing knob (see the comments at
 * its call sites in cwist_reactor_run()). Values > 0 bound how many
 * connection callbacks run before foreign-thread posts are drained, on
 * every backend (io_uring CQE batch, epoll event array, kqueue event
 * array). 0 disables the mid-batch drain (legacy behavior). Unset or
 * invalid defaults to 64 so a foreign-thread completion does not queue
 * behind a full batch by default. Cached after the first read like the
 * other env knobs in this file -- the racy recompute is benign (same result
 * every time). */
static uint32_t reactor_drain_chunk(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *s = getenv("CWIST_REACTOR_DRAIN_CHUNK");
        v = 64;
        if (s) {
            /* Digits only: "abc" or "" must not read as 0, which would
             * silently disable the drain. */
            char *end = NULL;
            errno = 0;
            long parsed = strtol(s, &end, 10);
            if (end != s && *end == '\0' && errno == 0 && s[0] >= '0' && s[0] <= '9' &&
                parsed < INT_MAX) {
                v = (int)parsed;
            } else {
                fprintf(stderr,
                        "[CWIST] invalid CWIST_REACTOR_DRAIN_CHUNK value \"%s\"; using 64\n", s);
            }
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (uint32_t)v;
}

#if defined(__x86_64__) || defined(__i386__)
#define reactor_cpu_relax() __builtin_ia32_pause()
#elif defined(__aarch64__)
#define reactor_cpu_relax() __asm__ __volatile__("yield")
#else
#define reactor_cpu_relax() ((void)0)
#endif

#ifdef __linux__
/* CQ grace: how long a reactor loop peeks its completion ring (pure
 * userspace, no syscall) before committing to the kernel wait. Completions
 * that land while a dispatch batch is being processed -- the common shape
 * under keep-alive load, where the peer's next request often arrives within
 * microseconds of the response -- would otherwise force a fresh wake each;
 * the grace folds them into the current one. 0 disables the spin.
 * CWIST_REACTOR_CQ_GRACE_NS overrides the 20 us default. */
static uint64_t reactor_cq_grace_ns(void) {
    static _Atomic long cached = -1;
    long v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *s = getenv("CWIST_REACTOR_CQ_GRACE_NS");
        if (s && *s) {
            char *end = NULL;
            long parsed = strtol(s, &end, 10);
            v = (end != s && parsed >= 0 && parsed < 1000000000L) ? parsed : 20000;
        } else {
            v = 20000;
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (uint64_t)v;
}

/* Round budget: an io_uring dispatch round drains every CQE in the ring, and
 * a busy round can hold hundreds of connections' callbacks. Callbacks re-arm
 * their connections into the deferred SQE array, which only reaches the
 * kernel when the round ends -- so a request that arrived right after its
 * connection was re-armed waits out the whole batch, which is where the
 * arm-to-dispatch tail comes from (issue #166). The budget bounds that wait
 * without breaking the round: past it, parked re-arms are flushed to the
 * kernel at the next check instead of at round end (one extra enter per
 * check, only while a round is long). The round still runs to completion,
 * so the stop-at-round-boundary contract is unchanged. The check rides its
 * own cadence (every 64 callbacks), independent of CWIST_REACTOR_DRAIN_CHUNK.
 * 0 disables the bound. CWIST_REACTOR_ROUND_BUDGET_US overrides the 2000 us
 * default. */
static uint64_t reactor_round_budget_us(void) {
    static _Atomic long cached = -1;
    long v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *s = getenv("CWIST_REACTOR_ROUND_BUDGET_US");
        if (s && *s) {
            char *end = NULL;
            long parsed = strtol(s, &end, 10);
            v = (end != s && parsed >= 0 && parsed < 3600000000L) ? parsed : 2000;
        } else {
            v = 2000;
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (uint64_t)v;
}

/* Idle malloc trim (measured ~1.2 MiB median per worker returned to the OS on
 * an idle HTTPS worker after a load round): glibc never gives back the free
 * top of the main arena unless asked. CWIST_MALLOC_TRIM_IDLE_SEC bounds how
 * many seconds of cumulative event-free idleness a reactor may accumulate
 * before it calls malloc_trim(0) on a wake that saw zero events -- a mostly
 * idle deployment sheds arena top memory without any hot-path cost. The knob
 * is cached after the first read like the other env knobs in this file; 0
 * disables the trim. */
static uint32_t reactor_malloc_trim_idle_sec(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *s = getenv("CWIST_MALLOC_TRIM_IDLE_SEC");
        if (s && *s) {
            char *end = NULL;
            long parsed = strtol(s, &end, 10);
            v = (end != s && parsed >= 0 && parsed < 86400) ? (int)parsed : 30;
        } else {
            v = 30;
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (uint32_t)v;
}

/* Weak: musl and other non-glibc Linux libcs have no malloc_trim. */
extern int malloc_trim(size_t __pad) __attribute__((weak));

/* A wake that dispatched events (or ran posted work) ends the idle streak. */
static void reactor_idle_note_eventful(cwist_reactor_t *r) {
    r->idle_since_ns = 0;
}

/* Bookkeeping for a wake that saw zero events. Starts an idle streak on the
 * first such wake; once the streak has lasted CWIST_MALLOC_TRIM_IDLE_SEC
 * cumulative seconds, returns the arena top to the OS and re-anchors the
 * streak. Runs on the run thread only, after the wait returned empty. */
static void reactor_idle_note_wake(cwist_reactor_t *r) {
    uint32_t sec = reactor_malloc_trim_idle_sec();
    if (sec == 0 || &malloc_trim == NULL) {
        r->idle_since_ns = 0;
        return;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    if (r->idle_since_ns == 0) {
        r->idle_since_ns = now;
        return;
    }
    if (now - r->idle_since_ns >= (uint64_t)sec * 1000000000ull) {
        malloc_trim(0);
        r->idle_since_ns = now;
    }
}
#endif

#ifdef __linux__
/** Arm @p ev_ctx's poll again after a late mod/del cancel took it (see
 *  fd_arm_gen).  Run thread only, from dispatch: defer like any re-arm. */
static bool reactor_rearm_cancelled(cwist_reactor_t *reactor, reactor_event_ctx_t *ev_ctx) {
    struct io_uring_sqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = IORING_OP_POLL_ADD;
    sqe.fd = ev_ctx->fd;
    sqe.poll_events = ev_ctx->poll_events;
    sqe.user_data = (uint64_t)ev_ctx;
    if (reactor->deferred_n <
        (uint32_t)(sizeof(reactor->deferred_sqes) / sizeof(reactor->deferred_sqes[0]))) {
        uint32_t slot = reactor->deferred_n++;
        reactor->deferred_sqes[slot] = sqe;
        reactor->deferred_ctxs[slot] = ev_ctx;
        reactor->deferred_gens[slot] = ev_ctx->arm_gen;
        return true;
    }
    return uring_submit_checked(reactor, &sqe, ev_ctx->arm_gen, NULL);
}
#endif

static void reactor_ctx_invoke(reactor_event_ctx_t *ev_ctx) {
    cwist_reactor_cb_t cb;
    while (!(cb = __atomic_load_n(&ev_ctx->cb, __ATOMIC_ACQUIRE))) reactor_cpu_relax();
    cb(ev_ctx->fd, ev_ctx->ctx);
}

void cwist_reactor_run(cwist_reactor_t *reactor) {
    if (!reactor) return;
    __atomic_store_n(&reactor->running, true, __ATOMIC_RELEASE);
    /* A stop() that landed before this run started still counts; without
     * this a reactor that ignores g_cwist_running would run forever. */
    if (__atomic_exchange_n(&reactor->stop_pending, false, __ATOMIC_ACQ_REL))
        __atomic_store_n(&reactor->running, false, __ATOMIC_RELEASE);
    t_run_reactor = reactor;

#ifdef __linux__
    if (!reactor->impl.use_epoll) {
        const uint64_t cq_grace_ns = reactor_cq_grace_ns();
        while (reactor_running(reactor)) {
            reactor_drain_posts(reactor);
            reactor_run_timers(reactor);
            /* SQEs a failed flush kept back go out with this round's submit
             * enter; retry any failed RX cancel SQEs before waiting. */
            queue_deferred(reactor);
            reactor_flush_rx_cancel_retries(reactor);
            /* Submit the re-arms queued by the previous dispatch batch under
             * the SQ lock, then wait in a separate call.  The submit enter
             * MUST hold the lock: uring_submit/uring_submit_batch roll the
             * SQ tail back when their own enter fails, and a concurrent
             * unlocked enter here could consume that SQE first, leaving
             * sq_tail behind sq_head.  tail < head reads as a permanently
             * full SQ to every later submit (tail - head underflows past
             * sq_entries), so the reactor goes deaf: no re-arm, no accept,
             * no completions - the server stops answering while every thread
             * looks idle.  With all SQ consumers under the lock, a failed
             * enter means the SQE was definitely not consumed and the
             * rollback is exact.
             *
             * The wait is bounded (like the epoll path's 100 ms poll)
             * because the shutdown handler runs with SA_RESTART: an
             * unbounded enter would be restarted after SIGTERM and hang an
             * idle reactor forever.  It passes to_submit=0, so it consumes
             * nothing and needs no lock. */
            bool need_submit_retry = false;
            pthread_mutex_lock(&reactor->impl.sq_lock);
            uint32_t to_submit = reactor->sq_unsubmitted;
            reactor->sq_unsubmitted = 0;
            if (to_submit > 0) {
                int sret = sys_io_uring_enter(reactor->impl.ring_fd, to_submit, 0, 0, NULL);
                if (sret < 0) {
                    /* Submission state is unknown on EINTR; anything else
                     * failed before consuming.  Either way the SQEs are
                     * still in the SQ (the kernel caps resubmission at what
                     * is actually there), so restore the count and let the
                     * next round retry. */
                    reactor->sq_unsubmitted += to_submit;
                } else if ((uint32_t)sret < to_submit) {
                    reactor->sq_unsubmitted += to_submit - (uint32_t)sret;
                }
            }
            need_submit_retry = (reactor->sq_unsubmitted > 0) ||
                                (atomic_load_explicit(&reactor->rx_cancel_retry_n,
                                                      memory_order_relaxed) > 0);
            pthread_mutex_unlock(&reactor->impl.sq_lock);
            /* CQ grace: completions that land while the previous batch is
             * dispatching would otherwise force a fresh wake. After the
             * locked submit enter above, peek the CQ ring from userspace for
             * a bounded window; completions caught in time are dispatched in
             * the current round and the wait enter is skipped. Re-arms are
             * safe either way: the submit enter above already flushed them.
             * The deadline bounds the spin; on expiry (or when disabled) the
             * code falls through to the bounded wait below. */
            bool cq_pending = false;
            if (cq_grace_ns > 0) {
                uint32_t ph = __atomic_load_n(reactor->impl.cq_head, __ATOMIC_RELAXED);
                if (ph == __atomic_load_n(reactor->impl.cq_tail, __ATOMIC_ACQUIRE)) {
                    struct timespec gs;
                    clock_gettime(CLOCK_MONOTONIC, &gs);
                    uint64_t g_end =
                        (uint64_t)gs.tv_sec * 1000000000ull + (uint64_t)gs.tv_nsec + cq_grace_ns;
                    uint32_t spins = 0;
                    while (ph == __atomic_load_n(reactor->impl.cq_tail, __ATOMIC_ACQUIRE)) {
                        reactor_cpu_relax();
                        if (((++spins) & 31u) == 0) {
                            clock_gettime(CLOCK_MONOTONIC, &gs);
                            uint64_t now =
                                (uint64_t)gs.tv_sec * 1000000000ull + (uint64_t)gs.tv_nsec;
                            if (now >= g_end) break;
                        }
                        ph = __atomic_load_n(reactor->impl.cq_head, __ATOMIC_RELAXED);
                    }
                    cq_pending = (ph != __atomic_load_n(reactor->impl.cq_tail, __ATOMIC_ACQUIRE));
                }
            }

            /* Bounded by the idle wait, shortened to the next timer, and to
             * 1 ms while kept-back SQEs still wait for room in the SQ. */
            uint64_t wait_ns = reactor_wait_ns(reactor);
            if ((reactor->deferred_n || need_submit_retry) && wait_ns > 1000000ull)
                wait_ns = 1000000ull;
            const struct __kernel_timespec idle_ts = {
                .tv_sec = (long long)(wait_ns / 1000000000ull),
                .tv_nsec = (long long)(wait_ns % 1000000000ull)};
            if (!cq_pending) {
                int ret = sys_io_uring_enter_timeout(reactor->impl.ring_fd, 0, 1,
                                                     IORING_ENTER_GETEVENTS, &idle_ts);
                /* EINTR and ETIME both leave the CQ untouched, so the
                 * head/tail check below still decides eventfulness. */
                if (ret < 0 && errno != EINTR && errno != ETIME) break;
            }
            uint32_t head = __atomic_load_n(reactor->impl.cq_head, __ATOMIC_RELAXED);
            uint32_t tail = __atomic_load_n(reactor->impl.cq_tail, __ATOMIC_ACQUIRE);
            if (head == tail) {
                /* Zero-completion wake: pure idle. Feeds the idle malloc_trim
                 * cadence; see reactor_idle_note_wake(). */
                reactor_idle_note_wake(reactor);
                continue;
            }
            reactor_idle_note_eventful(reactor);
            reactor_tsan_acquire(&reactor->impl);
            reactor->dispatching = true;
#ifdef REACTOR_HAS_PBUF_RING
            reactor->pbuf_grew_this_round = false;
#endif
            const uint64_t round_budget_us = reactor_round_budget_us();
            uint64_t round_start_ns = 0;
            if (round_budget_us) {
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                round_start_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
            }
            /* Cooperative queuing: a busy round can carry hundreds of ready
             * connections in one CQE batch (the ring is 4096 deep). Foreign-
             * thread completions (cwist_async_defer, background jobs) queue
             * onto post_head via cwist_reactor_post() and used to wait for
             * reactor_drain_posts() at the *top* of the next round -- i.e.
             * behind this entire batch, even if the post arrived while we
             * were only a few callbacks in. CWIST_REACTOR_DRAIN_CHUNK bounds
             * how many connection callbacks run before posts are drained, so
             * a foreign-thread completion's own tail latency stops scaling
             * with how many *other* connections happened to be ready in the
             * same wake. The default (64) applies the bound out of the box;
             * 0 restores the legacy single-drain-at-end behavior. */
            uint32_t drain_chunk = reactor_drain_chunk();
            uint32_t since_drain = 0;
            uint32_t since_budget_check = 0;
            while (head != tail) {
                struct io_uring_cqe *cqe = &reactor->impl.cqes[head & *reactor->impl.cq_ring_mask];
                uint64_t user_data = cqe->user_data;
                if (user_data & 1u) {
                    /* Tagged data-path SQE (RX-uring RECV): the connection
                     * pointer rides in the remaining bits.  Dispatch on any
                     * res, including negative ones: -EAGAIN is the POLL
                     * fallback signal, -ENOBUFS is provided-buffer exhaustion,
                     * and 0 is EOF.  Latency probe samples are recorded by the
                     * handler itself (it owns the arm timestamp), not by the
                     * ev_ctx wrapper below. */
                    void *conn = (void *)(uintptr_t)(user_data & ~(uint64_t)1u);
#ifdef REACTOR_HAS_PBUF_RING
                    bool has_buf = (cqe->flags & IORING_CQE_F_BUFFER) != 0;
                    bool has_more = (cqe->flags & IORING_CQE_F_MORE) != 0;
                    uint16_t bid =
                        has_buf ? (uint16_t)(cqe->flags >> IORING_CQE_BUFFER_SHIFT) : 0;
                    if (!has_more) rx_cancel_retry_remove_ud(reactor, user_data);
                    if (reactor->rx_pbuf_mshot_cb) {
                        char *pbuf = has_buf ? reactor_pbuf_lookup(reactor, bid) : NULL;
                        reactor->rx_pbuf_mshot_cb(conn, cqe->res, pbuf, bid, has_buf, has_more);
                    } else if (reactor->rx_pbuf_cb) {
                        char *pbuf = has_buf ? reactor_pbuf_lookup(reactor, bid) : NULL;
                        reactor->rx_pbuf_cb(conn, cqe->res, pbuf, bid, has_buf);
                    } else if (reactor->rx_cb) {
                        if (has_buf) cwist_reactor_rx_pbuf_return(reactor, bid);
                        reactor->rx_cb(conn, cqe->res);
                    } else if (has_buf) {
                        cwist_reactor_rx_pbuf_return(reactor, bid);
                    }
#else
                    rx_cancel_retry_remove_ud(reactor, user_data);
                    if (reactor->rx_pbuf_mshot_cb) {
                        reactor->rx_pbuf_mshot_cb(conn, cqe->res, NULL, 0, false, false);
                    } else if (reactor->rx_pbuf_cb) {
                        reactor->rx_pbuf_cb(conn, cqe->res, NULL, 0, false);
                    } else if (reactor->rx_cb) {
                        reactor->rx_cb(conn, cqe->res);
                    }
#endif
                } else if (user_data & 2u) {
                    /* Multishot-accept slot (issue #406): cqe->res is the
                     * accepted fd, already CLOEXEC|NONBLOCK.  A completion
                     * without IORING_CQE_F_MORE ends the registration: notify
                     * once with the terminal status (-errno, or -ECANCELED on
                     * an error-free end) so the caller can resume the
                     * one-shot POLL accept loop, then free the slot. */
                    reactor_accept_slot_t *slot =
                        (reactor_accept_slot_t *)(uintptr_t)(user_data & ~(uint64_t)3u);
                    int res = cqe->res;
                    if (res >= 0) slot->cb(slot->ctx, res);
                    if (!(cqe->flags & IORING_CQE_F_MORE)) {
                        reactor_accept_unlink(reactor, slot);
                        slot->cb(slot->ctx, res < 0 ? res : -ECANCELED);
                        cwist_free(slot);
                    }
                } else {
                    reactor_event_ctx_t *ev_ctx = (reactor_event_ctx_t *)user_data;
                    int standing = ev_ctx ? fd_arm_standing(ev_ctx) : ARM_CURRENT;
                    if (ev_ctx && standing == ARM_CURRENT && cqe->res == -ECANCELED &&
                        atomic_load_explicit(&g_arm_gen_used, memory_order_acquire) &&
                        reactor_rearm_cancelled(reactor, ev_ctx)) {
                        ev_ctx = NULL; /* Taken by a late cancel; armed again. */
                    }
                    if (ev_ctx) {
                        if (cqe->res >= 0 && standing != ARM_REPLACED) {
                            if (latency_probe_enabled()) {
                                struct timespec ts;
                                clock_gettime(CLOCK_MONOTONIC, &ts);
                                uint64_t t0 =
                                    (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
                                /* armed_ns == 0 means the slot was armed before
                                 * the probe was enabled; fold it into the first
                                 * bucket rather than producing a garbage delay. */
                                uint64_t delay_ns = ev_ctx->armed_ns ? t0 - ev_ctx->armed_ns : 0;
                                reactor_ctx_invoke(ev_ctx);
                                clock_gettime(CLOCK_MONOTONIC, &ts);
                                uint64_t t1 =
                                    (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
                                latency_probe_record(reactor->probe[LATENCY_PROBE_QUEUE].buckets,
                                                     &reactor->probe[LATENCY_PROBE_QUEUE].count,
                                                     &reactor->probe[LATENCY_PROBE_QUEUE].sum_us,
                                                     &reactor->probe[LATENCY_PROBE_QUEUE].max_us,
                                                     &reactor->probe[LATENCY_PROBE_QUEUE].over_5ms,
                                                     delay_ns / 1000);
                                latency_probe_record(reactor->probe[LATENCY_PROBE_SVC].buckets,
                                                     &reactor->probe[LATENCY_PROBE_SVC].count,
                                                     &reactor->probe[LATENCY_PROBE_SVC].sum_us,
                                                     &reactor->probe[LATENCY_PROBE_SVC].max_us,
                                                     &reactor->probe[LATENCY_PROBE_SVC].over_5ms,
                                                     (t1 - t0) / 1000);
                            } else {
                                reactor_ctx_invoke(ev_ctx);
                            }
                        }
                        free_reactor_ctx(reactor, ev_ctx);
                    }
                }
                head++;
                if (drain_chunk && ++since_drain >= drain_chunk && head != tail) {
                    since_drain = 0;
                    __atomic_store_n(reactor->impl.cq_head, head, __ATOMIC_RELEASE);
                    reactor_drain_posts(reactor);
                }
                if (round_budget_us && head != tail && (++since_budget_check & 63u) == 0) {
                    /* The budget check rides its own cadence (every 64
                     * callbacks), independent of CWIST_REACTOR_DRAIN_CHUNK,
                     * so disabling the post drain does not disable the
                     * round bound. */
                    struct timespec ts;
                    clock_gettime(CLOCK_MONOTONIC, &ts);
                    uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
                    if (now_ns - round_start_ns >= round_budget_us * 1000ull) {
                        /* Long round: flush the re-arms parked so far instead
                         * of holding them to round end. The batch itself
                         * still runs to completion. */
                        flush_deferred(reactor);
                    }
                }
            }
            reactor->dispatching = false;
            __atomic_store_n(reactor->impl.cq_head, head, __ATOMIC_RELEASE);
            queue_deferred(reactor);
        }
    } else {
        struct epoll_event events[1024];
        pthread_mutex_lock(&reactor->pool_lock);
        reactor->in_poll_loop = true;
        pthread_mutex_unlock(&reactor->pool_lock);
        while (reactor_running(reactor)) {
            reactor_drain_posts(reactor);
            reactor_run_timers(reactor);
            /* Round to the nearest millisecond, with a 1 ms minimum so a
             * sub-millisecond remainder never degenerates into a busy poll:
             * the remainder is deliberately absorbed by that final 1 ms wait
             * instead of rounding every wait up (which let a timer land up to
             * ~1 ms late). An early epoll_wait return cannot dispatch a timer
             * early: reactor_run_timers() re-checks each deadline against the
             * clock, and the only armed timers (webrtc conn/SCTP ticks, see
             * src/net/webrtc/webrtc.c) re-check their own expiry or are
             * harmless when ticked slightly early. An already-due timer waits
             * at most this 1 ms before firing. */
            int wait_ms = (int)((reactor_wait_ns(reactor) + 500000ull) / 1000000ull);
            if (wait_ms < 1) wait_ms = 1;
            /* Queued RX receives must not wait behind a blocking poll. */
            if (reactor->rx_ready_n > 0) wait_ms = 0;
            pthread_mutex_lock(&reactor->pool_lock);
            uint64_t epoch = ++reactor->poll_epoch;
            if (reactor->retire_head) fd_ctx_drain_retired_locked(reactor, epoch - 1, false);
            pthread_mutex_unlock(&reactor->pool_lock);
            int n = epoll_wait(reactor->impl.epoll_fd, events, 1024, wait_ms);
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (n == 0) {
                /* Event-free idle wake: feeds the idle malloc_trim cadence;
                 * see reactor_idle_note_wake(). */
                reactor_idle_note_wake(reactor);
            } else {
                reactor_idle_note_eventful(reactor);
            }
            /* Cooperative queuing, same cadence as the io_uring branch (see
             * the comment there): epoll_wait hands back up to 1024 events in
             * one array, and this loop used to run them all with no drain
             * point in between -- so a foreign-thread completion posted via
             * cwist_reactor_post() mid-batch waited behind every remaining
             * event's handler, even though the post itself costs nothing.
             * CWIST_REACTOR_DRAIN_CHUNK bounds that wait to ~chunk callbacks
             * so a foreign-thread completion's tail latency stops scaling
             * with the same-wake batch size. 0 restores the legacy
             * single-drain-at-top-of-round behavior. Not drained after the
             * last event: the top-of-round drain covers it, mirroring the
             * io_uring branch's head != tail guard. */
            uint32_t drain_chunk = reactor_drain_chunk();
            uint32_t since_drain = 0;
            for (int i = 0; i < n; i++) {
                /* Low bit set: an RX-mode fd (fd << 1 | 1); ev_ctx slots are
                 * at least 8-byte aligned and never carry it. */
                if (events[i].data.u64 & 1u) {
                    rx_epoll_event(reactor, (int)(events[i].data.u64 >> 1));
                    if (drain_chunk && ++since_drain >= drain_chunk && i + 1 < n) {
                        since_drain = 0;
                        reactor_drain_posts(reactor);
                    }
                    continue;
                }
                reactor_event_ctx_t *ev_ctx = (reactor_event_ctx_t *)events[i].data.ptr;
                if (ev_ctx) {
                    bool should_invoke = false;
                    pthread_mutex_lock(&reactor->pool_lock);
                    if (ev_ctx->slot_state == REACTOR_SLOT_ACTIVE) {
                        fd_ctx_remove_ptr_locked(reactor, ev_ctx);
                        ev_ctx->slot_state = REACTOR_SLOT_DISPATCHING;
                        should_invoke = true;
                    }
                    pthread_mutex_unlock(&reactor->pool_lock);
                    if (should_invoke) {
                        reactor_ctx_invoke(ev_ctx);
                        free_reactor_ctx(reactor, ev_ctx);
                    }
                    if (drain_chunk && ++since_drain >= drain_chunk && i + 1 < n) {
                        since_drain = 0;
                        reactor_drain_posts(reactor);
                    }
                }
            }
            pthread_mutex_lock(&reactor->pool_lock);
            if (reactor->retire_head) fd_ctx_drain_retired_locked(reactor, epoch, false);
            pthread_mutex_unlock(&reactor->pool_lock);
            if (reactor->rx_ready_n > 0) rx_epoll_drain_ready(reactor);
        }
        pthread_mutex_lock(&reactor->pool_lock);
        reactor->in_poll_loop = false;
        if (reactor->retire_head) fd_ctx_drain_retired_locked(reactor, 0, true);
        pthread_mutex_unlock(&reactor->pool_lock);
    }
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    struct kevent events[1024];
    pthread_mutex_lock(&reactor->pool_lock);
    reactor->in_poll_loop = true;
    pthread_mutex_unlock(&reactor->pool_lock);
    /* Bounded like the epoll and io_uring waits: a shutdown requested
     * without a signal (cwist_shutdown_request() from another thread) only
     * clears g_cwist_running and closes the listen socket, which wakes
     * no kevent, so the flag must be re-checked periodically. */
    while (reactor_running(reactor)) {
        reactor_drain_posts(reactor);
        reactor_run_timers(reactor);
        const uint64_t wait_ns = reactor_wait_ns(reactor);
        const struct timespec idle_ts = {.tv_sec = (time_t)(wait_ns / 1000000000ull),
                                         .tv_nsec = (long)(wait_ns % 1000000000ull)};
        pthread_mutex_lock(&reactor->pool_lock);
        uint64_t epoch = ++reactor->poll_epoch;
        if (reactor->retire_head) fd_ctx_drain_retired_locked(reactor, epoch - 1, false);
        pthread_mutex_unlock(&reactor->pool_lock);
        int n = kevent(reactor->impl.kq_fd, NULL, 0, events, 1024, &idle_ts);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        /* Cooperative queuing, same cadence as the io_uring and epoll
         * branches: kevent hands back up to 1024 events in one array and a
         * foreign-thread completion posted via cwist_reactor_post() mid-batch
         * must not wait behind every remaining event's handler.
         * CWIST_REACTOR_DRAIN_CHUNK bounds that wait to ~chunk callbacks; 0
         * restores the legacy single-drain-at-top-of-round behavior. Not
         * drained after the last event: the top-of-round drain covers it. */
        uint32_t drain_chunk = reactor_drain_chunk();
        uint32_t since_drain = 0;
        for (int i = 0; i < n; i++) {
            reactor_event_ctx_t *ev_ctx = (reactor_event_ctx_t *)events[i].udata;
            if (ev_ctx) {
                bool should_invoke = false;
                pthread_mutex_lock(&reactor->pool_lock);
                if (ev_ctx->slot_state == REACTOR_SLOT_ACTIVE) {
                    fd_ctx_remove_ptr_locked(reactor, ev_ctx);
                    ev_ctx->slot_state = REACTOR_SLOT_DISPATCHING;
                    should_invoke = true;
                }
                pthread_mutex_unlock(&reactor->pool_lock);
                if (should_invoke) {
                    reactor_ctx_invoke(ev_ctx);
                    free_reactor_ctx(reactor, ev_ctx);
                }
                if (drain_chunk && ++since_drain >= drain_chunk && i + 1 < n) {
                    since_drain = 0;
                    reactor_drain_posts(reactor);
                }
            }
        }
        pthread_mutex_lock(&reactor->pool_lock);
        if (reactor->retire_head) fd_ctx_drain_retired_locked(reactor, epoch, false);
        pthread_mutex_unlock(&reactor->pool_lock);
    }
    pthread_mutex_lock(&reactor->pool_lock);
    reactor->in_poll_loop = false;
    if (reactor->retire_head) fd_ctx_drain_retired_locked(reactor, 0, true);
    pthread_mutex_unlock(&reactor->pool_lock);
#endif
    __atomic_store_n(&reactor->stop_pending, false, __ATOMIC_RELEASE);
    t_run_reactor = NULL;
}

void cwist_reactor_stop(cwist_reactor_t *reactor) {
    if (!reactor) return;
    /* Called from foreign threads (shutdown paths, embedders). */
    __atomic_store_n(&reactor->stop_pending, true, __ATOMIC_RELEASE);
    __atomic_store_n(&reactor->running, false, __ATOMIC_RELEASE);
    /* A run thread parked in io_uring_enter(GETEVENTS) on an idle SQPOLL
     * ring sleeps until a CQE arrives: the kernel ignores the enter
     * timeout for SQPOLL rings, so with no pending SQEs the wait never
     * returns and the pthread_join() in the pool destroy path hangs the
     * process (observed as a worker child surviving SIGTERM until SIGKILL,
     * wedging the supervisor's shutdown waitpid). Nudge the registered
     * wake fd so the run thread re-checks its shutdown flags. */
    pthread_mutex_lock(&reactor->wake_lock);
    int wr = atomic_load_explicit(&reactor->wake_wr, memory_order_relaxed);
    if (wr >= 0) {
        uint64_t one = 1;
        ssize_t ign = write(wr, &one, sizeof(one));
        (void)ign; /* EAGAIN: a wake is already pending, which is fine. */
    }
    pthread_mutex_unlock(&reactor->wake_lock);
}
