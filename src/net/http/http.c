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
#include <cwist/net/http/http.h>
#include <cwist/net/http/https.h>
#include <cwist/core/mem/gc.h>
#include <cwist/sys/wasi.h>
#include <cwist/net/http/session.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/sys/err/cwist_err.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/arena.h>
#include <cwist/sys/app/shutdown.h>
#include <cwist/sys/io/reactor.h>
#include "../../sys/io/reactor_rx.h"
#include "../../sys/io/async_debug.h"
#include <cwist/net/http/writer_fast.h>
#include <cwist/core/log.h>
#include <cwist/sys/metrics/metrics.h>
#include <ttak/mols_control.h>
#include <ttak/net/lattice.h>
#include <ttak/priority/scheduler.h>
#include "simd_parser.h"
#include "async_internal.h"
#include "http_header_internal.h"
#include "cond_clock.h"
#include "http_live.h"
#include "sockopts.h"
#ifdef CWIST_HTTP3
#include "http3_global.h"
#endif

#include <limits.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <strings.h>
#include <errno.h>
#include <cwist/sys/platform.h>
#if defined(CWIST_PLATFORM_HOSTED) && !defined(CWIST_PLATFORM_NO_PROC)
#include <sys/mman.h>
#endif
#include "http_date_internal.h"
#ifndef CWIST_BAREMETAL /* newlib ships no poll/socket/inet headers */
#include <poll.h>
#endif
#ifndef CWIST_PLATFORM_NO_PROC
#include <signal.h>
#endif
#include <time.h>
#ifdef CWIST_BAREMETAL
time_t timegm(struct tm *tm); /* newlib has none: src/sys/port/baremetal.c */
#endif

#include <sys/types.h>
#include <unistd.h>
#if defined(CWIST_PLATFORM_HOSTED)
#include <sys/wait.h>
#endif
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#ifndef CWIST_BAREMETAL
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#endif
#include <sys/stat.h>
#ifndef CWIST_PLATFORM_NO_PROC
#include <sys/resource.h>
#endif
#include <fcntl.h>
#ifdef __linux__
#include <sys/epoll.h>
#endif
#if defined(__linux__)
#include <sys/sendfile.h>
#endif
#if defined(__APPLE__) || defined(__FreeBSD__)
#include <sys/uio.h>
#endif
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
#include <sys/event.h>
#endif

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
#include <sys/types.h>
#include <sys/sysctl.h>
#else
#include <unistd.h>
#endif

/**
 * @brief Return the number of CPUs available to this process.
 *
 * Honors the process CPU affinity mask where the platform supports it
 * (sched_getaffinity on Linux); falls back to sysconf(3)/sysctl and
 * ultimately 1 when the count cannot be determined.
 * @return Number of usable CPUs, at least 1.
 */
long get_cpu_cores(void) {
#if defined(_WIN32) || defined(_WIN64)
    SYSTEM_INFO sysinfo;
    GetSystemInfo(&sysinfo);
    return (long)sysinfo.dwNumberOfProcessors;
#elif defined(__linux__)
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    if (sched_getaffinity(0, sizeof(cpuset), &cpuset) == 0) {
        int count = CPU_COUNT(&cpuset);
        if (count > 0) return (long)count;
    }
#if defined(_SC_NPROCESSORS_ONLN)
    long nproc = sysconf(_SC_NPROCESSORS_ONLN);
    if (nproc > 0) return nproc;
#endif
    return 1;
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
    int mib[2];
    int nproc = 0;
    size_t len = sizeof(nproc);
    mib[0] = CTL_HW;
#if defined(HW_NCPUONLINE)
    mib[1] = HW_NCPUONLINE;
#else
    mib[1] = HW_NCPU;
#endif
    if (sysctl(mib, 2, &nproc, &len, NULL, 0) == 0) {
        return (long)nproc;
    }
    return 4;
#elif defined(_SC_NPROCESSORS_ONLN)
    long nproc = sysconf(_SC_NPROCESSORS_ONLN);
    if (nproc > 0) return nproc;
    return 1;
#else
    return 1;
#endif
}

static unsigned int g_http_pool_core_limit = 0;

/**
 * @brief Fix the HTTP pool worker count to a specific value.
 * @param limit Fixed thread count; 0 restores automatic sizing.
 */
void cwist_http_pool_limit_core(unsigned int limit) {
    g_http_pool_core_limit = limit;
}

/**
 * @brief Compute the HTTP worker/event-loop thread count.
 *
 * Resolution order: a value fixed with cwist_http_pool_limit_core(), then the
 * CWIST_WORKER_THREADS environment override, then CPU-core based sizing
 * modified by CWIST_WORKERS (worker-process count) and CWIST_C1M_MODE.
 * C1M mode divides the core budget across worker processes (one event loop
 * per CPU); classic mode multiplies it to cover blocking keep-alive handlers.
 * @return Computed thread count, clamped to the mode-specific range.
 */
long get_optimal_thread_count(void) {
    if (g_http_pool_core_limit > 0) {
        return (long)g_http_pool_core_limit;
    }
    const char *env = getenv("CWIST_WORKER_THREADS");
    if (env && env[0]) {
        char *end = NULL;
        long override = strtol(env, &end, 10);
        if (end != env && *end == '\0' && override > 0) return override;
    }

    long cores = get_cpu_cores();
    if (cores < 1) cores = 1;

    long workers = cores;
    const char *w_env = getenv("CWIST_WORKERS");
    if (w_env && w_env[0]) {
        if (strcmp(w_env, "auto") != 0) {
            char *end = NULL;
            long parsed = strtol(w_env, &end, 10);
            if (end != w_env && *end == '\0' && parsed > 0) workers = parsed;
        }
    }

    const char *c1m = getenv("CWIST_C1M_MODE");
    bool is_c1m = !c1m || (c1m[0] != '0' && strcmp(c1m, "false") != 0);

    if (is_c1m) {
        /* In event-driven C1M mode each reactor thread multiplexes I/O
         * asynchronously. Target one event loop per CPU across the whole
         * deployment: extra loops on the same CPU add no parallelism, only
         * scheduler queueing, and the queueing lands on the tail. The CI
         * benchmark matrix tracks this configuration on every run.
         *
         * `cores` is this process's own CPU budget, not the machine's:
         * get_cpu_cores() reads sched_getaffinity(), and with workers > 1
         * every worker has already been pinned to a single CPU by
         * cwist_app_pin_worker() before the pool is built. So in the
         * default pinned deployment cores is 1 here and the division
         * below yields 0, clamped to 1 -- one loop per process. Unpinned
         * (e.g. the CI benchmark, which deliberately sees the whole
         * runner), cores is the machine count and the worker processes
         * share it, so the division spreads the loops evenly across them.
         *
         * A higher floor would protect synchronous handoffs (h2c) and
         * blocking handlers, but extra loops on a shared CPU cannot run
         * concurrently there either: a blocking handler stalls its own
         * worker's connections until it yields, while the other workers
         * (other CPUs, shared listener) keep serving. */
        long count = workers > 0 ? cores / workers : cores;
        if (count < 1) count = 1;
        if (count > 64) count = 64;
        return count;
    }

    if (workers == 1) {
        /* Keep-alive handlers park on their connection, so the pool must
         * cover many more concurrent connections than there are cores.
         * Blocked threads are nearly free (futex sleep); undersizing the
         * pool caps throughput at threads x per-conn rate. */
        long count = cores * 8;
        if (count < 32) count = 32;
        if (count > 256) count = 256;
        return count;
    }

    /* Dynamic thread downscaling: distribute thread budget proportionally across forked worker
     * processes */
    long threads_per_worker = (cores * 8) / workers;
    if (threads_per_worker < 8) threads_per_worker = 8;
    if (threads_per_worker > 64) threads_per_worker = 64;
    return threads_per_worker;
}

#ifndef CWIST_PLATFORM_NO_SOCKETS /* socket worker runtime: thread pool, live-connection registry, \
                                     async connections */
#define HTTP_TASKS_PER_THREAD 32768

typedef struct {
    pthread_t thread;
    cwist_reactor_t *reactor;
    uint32_t worker_id;
    /* Idle keep-alive sweep: the timer and the list run on the reactor
     * thread; reap_incoming is the lock-free handoff stack the acceptor
     * pushes new connections onto before their first arm. */
    cwist_reactor_timer_t reap_timer;
    cwist_http_async_conn_t *reap_head;
    _Atomic(cwist_http_async_conn_t *) reap_incoming;
} http_thread_worker_t;

/* Idle keep-alive sweep, defined with the async connection path below. */
static void http_reap_sweep_cb(void *ctx);
static uint64_t http_reap_interval_us(void);
static void http_reap_teardown(http_thread_worker_t *w);
static void http_reap_unlink(cwist_http_async_conn_t *conn);

static size_t g_rr_index = 0;
static long g_http_thread_count = 0;
static http_thread_worker_t *g_workers = NULL;
static _Atomic uint32_t *g_worker_loads = NULL;

static _Atomic long g_http_inflight = 0;
static _Atomic bool g_http_pool_stopping = false;
/* Shared across forked workers, like the TLS counters (#1672). */
static _Atomic long g_http_continuation_shed_local = 0;
static _Atomic long *g_http_continuation_shed_ptr = &g_http_continuation_shed_local;
#if defined(CWIST_PLATFORM_HOSTED) && !defined(CWIST_PLATFORM_NO_PROC)
__attribute__((constructor)) static void http_shed_counter_share(void) {
    void *shared =
        mmap(NULL, sizeof(_Atomic long), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared != MAP_FAILED) g_http_continuation_shed_ptr = (_Atomic long *)shared;
}
#endif

/* Generation of the C1M worker reactors. cwist_http_pool_destroy() bumps it
 * before it stops and frees them, so a deferred completion that still holds
 * a reactor from an earlier generation (cwist_async outlives the server)
 * closes its connection instead of posting into freed memory. Posters count
 * themselves in g_reactor_posters around the check and the post; destroy
 * waits for that count to drain after the bump, so every post that saw the
 * old generation lands before the reactors' final drain. Both sides use
 * sequentially consistent atomics, so one of them always sees the other. */
static _Atomic uint64_t g_reactor_gen = 0;
static _Atomic long g_reactor_posters = 0;

/**
 * @brief Return the current reactor generation counter.
 *
 * Deferred completions capture the generation so they can detect pool
 * teardown; see g_reactor_gen for the protocol.
 */
uint64_t cwist_http_reactor_generation(void) {
    return atomic_load(&g_reactor_gen);
}

/**
 * @brief Post a reactor node only while the captured generation is current.
 *
 * Counts the caller in g_reactor_posters around the generation check and the
 * post so cwist_http_pool_destroy() cannot free the reactor in between.
 * @param reactor Reactor to post into.
 * @param gen Generation the completion was created under.
 * @param node Post node to enqueue.
 * @return true when the node was posted; false when the generation moved or
 *         the post failed (the caller must close instead).
 */
bool cwist_http_reactor_post_live(cwist_reactor_t *reactor, uint64_t gen,
                                  cwist_reactor_post_t *node) {
    atomic_fetch_add(&g_reactor_posters, 1);
    bool posted = atomic_load(&g_reactor_gen) == gen && cwist_reactor_post(reactor, node);
    atomic_fetch_sub(&g_reactor_posters, 1);
    return posted;
}

/** Continuations dropped because the reactor post queue was full; each one
 * closed its connection. Exported for metrics/observability. */
long cwist_http_continuation_shed_count(void) {
    return atomic_load_explicit(g_http_continuation_shed_ptr, memory_order_relaxed);
}

/** Live C1M connections (accepted, not yet closed). The shutdown drain in
 * cwist_app_listen_ex polls this to exit early once nothing is left.
 * Acquire pairs with the handlers' release decrement, so once the drain sees
 * zero, everything those handlers did happens before cwist_app_destroy(). */
long cwist_http_inflight_count(void) {
    return atomic_load_explicit(&g_http_inflight, memory_order_acquire);
}

void cwist_http_inflight_release(void) {
    /* Clamp at zero: a stray or double release (the DETACH_HELD handoff owns
     * one slot for a whole thread lifetime, #1523) must never wrap the
     * counter the shutdown drain trusts to reach zero. */
    long prev = atomic_load_explicit(&g_http_inflight, memory_order_relaxed);
    while (prev > 0) {
        if (atomic_compare_exchange_weak_explicit(&g_http_inflight, &prev, prev - 1,
                                                  memory_order_acq_rel, memory_order_relaxed))
            break;
    }
}
#define CWIST_HTTP_INFLIGHT_PER_THREAD 32
#define CWIST_HTTP_INFLIGHT_FD_RESERVE 4096

/**
 * @brief Compute the per-process cap on concurrently served connections.
 *
 * Base is the thread count times CWIST_HTTP_INFLIGHT_PER_THREAD; on POSIX
 * systems the RLIMIT_NOFILE budget minus a reserve raises it when higher.
 * @return Inflight connection limit (always >= the thread-count floor).
 */
static long cwist_http_inflight_limit(void) {
    long base = g_http_thread_count > 0 ? g_http_thread_count : get_optimal_thread_count();
    long floor = base * CWIST_HTTP_INFLIGHT_PER_THREAD;
#ifndef CWIST_PLATFORM_NO_PROC
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) return floor;
    long budget = (rl.rlim_cur == RLIM_INFINITY)
                      ? (1024L * 1024L)
                      : (long)rl.rlim_cur - CWIST_HTTP_INFLIGHT_FD_RESERVE;
    return budget > floor ? budget : floor;
#else
    /* WASI preview1 has no rlimit; the thread-count floor is enough. */
    return floor;
#endif
}

static const char CWIST_HTTP_503[] =
    "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";

static _Thread_local http_thread_worker_t *t_current_worker = NULL;

/**
 * @brief Reactor worker main loop for the C1M pool.
 * @param arg http_thread_worker_t for this thread.
 * @return NULL when the reactor stops.
 */
static void *http_pool_worker(void *arg) {
    http_thread_worker_t *w = (http_thread_worker_t *)arg;
    t_current_worker = w;
    ttak_net_lattice_set_worker_id(w->worker_id);

    /* Keep serving through the shutdown drain (#1522): only
     * cwist_http_pool_destroy() stops this reactor, so in-flight responses
     * finish and the idle sweep can close keep-alive connections while
     * g_cwist_running is already clear. */
    cwist_reactor_ignore_global_shutdown(w->reactor);
    cwist_reactor_run(w->reactor);
    return NULL;
}

/* Dynamic Thread Pool for Classic Mode
 * Combines pre-allocated idle worker threads with fast job queue and
 * on-demand scaling to eliminate starvation on compute/keepalive workloads
 * while avoiding per-connection pthread_create overhead. */
#define CWIST_POOL_STACK_SIZE (256 * 1024)

typedef struct http_pool_task {
    int client_fd;
    void (*handler_func)(int, void *);
    void *ctx;
    struct http_pool_task *next;
} http_pool_task_t;

typedef struct {
    http_pool_task_t *head;
    http_pool_task_t *tail;
    atomic_long pending_tasks;
    atomic_long active_workers;
    atomic_long idle_workers;
    atomic_long max_workers;
    atomic_bool running;
    /* Worker threads that have not returned yet, counted across pool
     * generations. Workers are detached, so destroy waits on this before it
     * tears down lock/cond (#351). Never reset by init. */
    atomic_long live_workers;
    atomic_long busy_workers; /* Live workers currently inside a handler. */
    bool primitives_live; /* lock/cond initialised and not destroyed. */
    pthread_mutex_t lock;
    pthread_cond_t cond;
} http_dynamic_pool_t;

static http_dynamic_pool_t g_dyn_pool;

/* RX-uring RECV completion entry for the async connection path; defined
 * with the async helpers below.  Registered as the reactor's rx_cb in
 * cwist_http_pool_init. */
static void http_rx_recv_cb(void *conn_ptr, int res);
static void http_rx_pbuf_cb(void *conn_ptr, int res, char *pbuf, uint16_t bid, bool has_buf);
static void http_rx_pbuf_mshot_cb(void *conn_ptr, int res, char *pbuf, uint16_t bid, bool has_buf,
                                  bool has_more);

#define CWIST_RX_PBUF_BORROWED  (1u << 0)
#define CWIST_RX_PBUF_SKIP_ONCE (1u << 1)
#define CWIST_RX_PBUF_MULTISHOT (1u << 2)
#define CWIST_RX_PBUF_MSHOT_ST_SHIFT 3u
#define CWIST_RX_PBUF_MSHOT_ST_MASK  (0x7u << CWIST_RX_PBUF_MSHOT_ST_SHIFT)
#define CWIST_RX_PBUF_MSHOT_ST_NONE        0u
#define CWIST_RX_PBUF_MSHOT_ST_CLOSING     1u
#define CWIST_RX_PBUF_MSHOT_ST_DETACH      2u
#define CWIST_RX_PBUF_MSHOT_ST_DETACH_HELD 3u
#define CWIST_RX_PBUF_MSHOT_ST_DEFER       4u
#define CWIST_RX_PBUF_MSHOT_ST_RESUME      5u
/* Reuse tls_wait on cleartext connections (!conn->https_conn) to preserve
 * cwist_http_async_conn_t ABI layout unchanged. */
#define HTTP_CONN_PBUF_IS_BORROWED(c)                                                              \
    (!(c)->https_conn && (((c)->tls_wait & CWIST_RX_PBUF_BORROWED) != 0))
#define HTTP_CONN_PBUF_SET_BORROWED(c)                                                             \
    do {                                                                                           \
        if (!(c)->https_conn) (c)->tls_wait |= CWIST_RX_PBUF_BORROWED;                             \
    } while (0)
#define HTTP_CONN_PBUF_CLR_BORROWED(c)                                                             \
    do {                                                                                           \
        if (!(c)->https_conn) (c)->tls_wait &= (uint8_t)~CWIST_RX_PBUF_BORROWED;                   \
    } while (0)
#define HTTP_CONN_PBUF_IS_SKIP_ONCE(c)                                                             \
    (!(c)->https_conn && (((c)->tls_wait & CWIST_RX_PBUF_SKIP_ONCE) != 0))
#define HTTP_CONN_PBUF_SET_SKIP_ONCE(c)                                                            \
    do {                                                                                           \
        if (!(c)->https_conn) (c)->tls_wait |= CWIST_RX_PBUF_SKIP_ONCE;                            \
    } while (0)
#define HTTP_CONN_PBUF_CLR_SKIP_ONCE(c)                                                            \
    do {                                                                                           \
        if (!(c)->https_conn) (c)->tls_wait &= (uint8_t)~CWIST_RX_PBUF_SKIP_ONCE;                  \
    } while (0)
#define HTTP_CONN_PBUF_IS_MULTISHOT(c)                                                             \
    (!(c)->https_conn && (((c)->tls_wait & CWIST_RX_PBUF_MULTISHOT) != 0))
#define HTTP_CONN_PBUF_SET_MULTISHOT(c)                                                            \
    do {                                                                                           \
        if (!(c)->https_conn) (c)->tls_wait |= CWIST_RX_PBUF_MULTISHOT;                            \
    } while (0)
#define HTTP_CONN_PBUF_CLR_MULTISHOT(c)                                                            \
    do {                                                                                           \
        if (!(c)->https_conn) (c)->tls_wait &= (uint8_t)~CWIST_RX_PBUF_MULTISHOT;                  \
    } while (0)
#define HTTP_CONN_PBUF_MSHOT_ST(c)                                                                 \
    ((c)->https_conn ? CWIST_RX_PBUF_MSHOT_ST_NONE                                                 \
                     : (uint8_t)(((c)->tls_wait & CWIST_RX_PBUF_MSHOT_ST_MASK) >>                  \
                                 CWIST_RX_PBUF_MSHOT_ST_SHIFT))
#define HTTP_CONN_PBUF_SET_MSHOT_ST(c, st)                                                         \
    do {                                                                                           \
        if (!(c)->https_conn) {                                                                    \
            (c)->tls_wait = (uint8_t)(((c)->tls_wait & (uint8_t)~CWIST_RX_PBUF_MSHOT_ST_MASK) |    \
                                      (((uint8_t)(st) << CWIST_RX_PBUF_MSHOT_ST_SHIFT) &           \
                                       CWIST_RX_PBUF_MSHOT_ST_MASK));                              \
        }                                                                                          \
    } while (0)

/* --- Classic connection registry (shutdown) -------------------------------
 * Detached workers register active connections so cwist_http_pool_destroy()
 * can close idle sockets immediately, wait up to the drain timeout for
 * in-flight requests, and then force-close remaining sockets before freeing
 * the app. Handlers operate on a dup() of the socket while the registry keeps
 * the original fd until unlinked, preventing fd reuse races during shutdown().
 */
typedef struct http_live_conn {
    int fd;           /* Pool descriptor; handler serves a dup. */
    _Atomic int idle; /* Handler is waiting for the next request. */
    struct http_live_conn *prev, *next;
} http_live_conn_t;

#ifndef CWIST_PLATFORM_NO_PROC
static pthread_mutex_t g_live_lock = PTHREAD_MUTEX_INITIALIZER;
static http_live_conn_t *g_live_head;
static _Atomic bool g_draining = false;
static pthread_mutex_t g_drain_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_drain_cond;
static pthread_once_t g_drain_cond_once = PTHREAD_ONCE_INIT;
static void http_drain_cond_init(void) {
    cwist_cond_init_clock(&g_drain_cond);
}
#endif
static _Atomic long g_live_count;
static __thread http_live_conn_t *t_live_conn;

#ifndef CWIST_PLATFORM_NO_PROC
static void http_live_dec(void) {
    long prev = atomic_fetch_sub_explicit(&g_live_count, 1, memory_order_seq_cst);
    if (prev == 1 && atomic_load_explicit(&g_draining, memory_order_seq_cst)) {
        pthread_mutex_lock(&g_drain_lock);
        pthread_cond_broadcast(&g_drain_cond);
        pthread_mutex_unlock(&g_drain_lock);
    }
}
#endif

bool cwist_http_live_idle_enter(void) {
    http_live_conn_t *c = t_live_conn;
    if (!c) return true;
    atomic_store(&c->idle, 1);
    if (atomic_load(&g_http_pool_stopping)) {
        atomic_store(&c->idle, 0);
        return false;
    }
    return true;
}

void cwist_http_live_idle_leave(void) {
    if (t_live_conn) atomic_store(&t_live_conn->idle, 0);
}

/** Run @p handler on a dup of @p fd with the connection registered. */
static void http_live_serve(int fd, void (*handler)(int, void *), void *ctx) {
#ifdef CWIST_PLATFORM_NO_PROC
    handler(fd, ctx);
#else
    int hfd = fd >= 0 ? dup(fd) : -1;
    if (hfd < 0) {
        handler(fd, ctx);
        return;
    }
    http_live_conn_t live = {.fd = fd};
    pthread_mutex_lock(&g_live_lock);
    live.next = g_live_head;
    if (g_live_head) g_live_head->prev = &live;
    g_live_head = &live;
    atomic_fetch_add_explicit(&g_live_count, 1, memory_order_relaxed);
    pthread_mutex_unlock(&g_live_lock);

    t_live_conn = &live;
    handler(hfd, ctx);
    t_live_conn = NULL;

    pthread_mutex_lock(&g_live_lock);
    if (live.prev)
        live.prev->next = live.next;
    else
        g_live_head = live.next;
    if (live.next) live.next->prev = live.prev;
    pthread_mutex_unlock(&g_live_lock);
    close(fd);
    http_live_dec();
#endif
}

/** shutdown(@p how) every registered connection, or only the idle ones. */
static void http_live_kick(int how, bool idle_only) {
#ifdef CWIST_PLATFORM_NO_PROC
    (void)how;
    (void)idle_only;
#else
    pthread_mutex_lock(&g_live_lock);
    for (http_live_conn_t *c = g_live_head; c; c = c->next) {
        if (!idle_only || atomic_load(&c->idle)) shutdown(c->fd, how);
    }
    pthread_mutex_unlock(&g_live_lock);
#endif
}

/** Wait until no handler is serving a classic connection. */
static void http_live_drain(void) {
#ifdef CWIST_PLATFORM_NO_PROC
    return;
#else
    if (atomic_load_explicit(&g_live_count, memory_order_seq_cst) == 0) return;
    pthread_once(&g_drain_cond_once, http_drain_cond_init);

    pthread_mutex_lock(&g_drain_lock);
    atomic_store_explicit(&g_draining, true, memory_order_seq_cst);
    http_live_kick(SHUT_RD, true);

    struct timespec ts;
    clock_gettime(cwist_cond_clockid(), &ts);
    ts.tv_sec += g_cwist_drain_timeout_sec;

    while (atomic_load_explicit(&g_live_count, memory_order_seq_cst) > 0) {
        int rc = pthread_cond_timedwait(&g_drain_cond, &g_drain_lock, &ts);
        if (rc == ETIMEDOUT) break;
    }

    long left = atomic_load_explicit(&g_live_count, memory_order_seq_cst);
    if (left == 0) {
        atomic_store_explicit(&g_draining, false, memory_order_seq_cst);
        pthread_mutex_unlock(&g_drain_lock);
        return;
    }

    CWIST_LOG_WARN("[http] %ld classic connection(s) still busy after the %d s drain; "
                   "shutting them down",
                   left, g_cwist_drain_timeout_sec);
    http_live_kick(SHUT_RDWR, false);

    /* Wait for handlers stuck in route code before tearing down the app. */
    long waited_sec = 0;
    while ((left = atomic_load_explicit(&g_live_count, memory_order_seq_cst)) > 0) {
        clock_gettime(cwist_cond_clockid(), &ts);
        ts.tv_sec += 5;
        int rc = pthread_cond_timedwait(&g_drain_cond, &g_drain_lock, &ts);
        if (rc == ETIMEDOUT &&
            (left = atomic_load_explicit(&g_live_count, memory_order_seq_cst)) > 0) {
            waited_sec += 5;
            CWIST_LOG_WARN("[http] still waiting for %ld classic handler(s) to return (%ld s)",
                           left, waited_sec);
        }
    }
    atomic_store_explicit(&g_draining, false, memory_order_seq_cst);
    pthread_mutex_unlock(&g_drain_lock);
#endif
}

/**
 * @brief Main loop of a classic-mode dynamic pool worker thread.
 *
 * Pops tasks from the shared queue, runs their handler, and exits after an
 * idle timeout when the pool is above its base size (scale-down).
 * @return NULL when the pool stops or the worker scales down.
 */
static void *http_dynamic_worker_loop(void) {
    while (atomic_load_explicit(&g_dyn_pool.running, memory_order_acquire)) {
        http_pool_task_t *task = NULL;

        pthread_mutex_lock(&g_dyn_pool.lock);
        while (atomic_load_explicit(&g_dyn_pool.running, memory_order_acquire) &&
               !g_dyn_pool.head) {
            /* Scale-down idle timeout: CWIST_POOL_IDLE_TIMEOUT_MS overrides
             * the 2s default; 0 parks surplus threads forever (use with
             * CWIST_POOL_PREWARM to eliminate spawn churn entirely). */
            static _Atomic long idle_timeout_ms = -1;
            long ms = atomic_load_explicit(&idle_timeout_ms, memory_order_relaxed);
            if (ms < 0) {
                const char *env = getenv("CWIST_POOL_IDLE_TIMEOUT_MS");
                if (env && *env) {
                    char *end = NULL;
                    long v = strtol(env, &end, 10);
                    ms = (end != env && *end == '\0') ? v : 2000;
                } else {
                    ms = 2000;
                }
                if (ms < 0) ms = 2000;
                atomic_store_explicit(&idle_timeout_ms, ms, memory_order_relaxed);
            }
            atomic_fetch_add_explicit(&g_dyn_pool.idle_workers, 1, memory_order_relaxed);
            int rc;
            if (ms == 0) {
                rc = pthread_cond_wait(&g_dyn_pool.cond, &g_dyn_pool.lock);
            } else {
                struct timespec ts;
                clock_gettime(cwist_cond_clockid(), &ts);
                ts.tv_sec += ms / 1000;
                ts.tv_nsec += (ms % 1000) * 1000000L;
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec++;
                    ts.tv_nsec -= 1000000000L;
                }
                rc = pthread_cond_timedwait(&g_dyn_pool.cond, &g_dyn_pool.lock, &ts);
            }
            atomic_fetch_sub_explicit(&g_dyn_pool.idle_workers, 1, memory_order_relaxed);
            if (rc == ETIMEDOUT && !g_dyn_pool.head) {
                /* Scale down if idle and above base worker threshold */
                long current =
                    atomic_load_explicit(&g_dyn_pool.active_workers, memory_order_relaxed);
                if (current > g_http_thread_count) {
                    atomic_fetch_sub_explicit(&g_dyn_pool.active_workers, 1, memory_order_relaxed);
                    pthread_mutex_unlock(&g_dyn_pool.lock);
                    return NULL;
                }
            }
        }

        if (!atomic_load_explicit(&g_dyn_pool.running, memory_order_acquire)) {
            pthread_mutex_unlock(&g_dyn_pool.lock);
            break;
        }

        task = g_dyn_pool.head;
        if (task) {
            g_dyn_pool.head = task->next;
            if (!g_dyn_pool.head) g_dyn_pool.tail = NULL;
            atomic_fetch_sub_explicit(&g_dyn_pool.pending_tasks, 1, memory_order_release);
        }
        pthread_mutex_unlock(&g_dyn_pool.lock);

        if (task) {
            int fd = task->client_fd;
            void (*handler)(int, void *) = task->handler_func;
            void *ctx = task->ctx;
            cwist_free(task);

            ttak_net_lattice_set_worker_id((uint32_t)(uintptr_t)pthread_self());
            atomic_fetch_add_explicit(&g_dyn_pool.busy_workers, 1, memory_order_relaxed);
            if (handler) http_live_serve(fd, handler, ctx);
            atomic_fetch_sub_explicit(&g_dyn_pool.busy_workers, 1, memory_order_release);
            atomic_fetch_sub_explicit(&g_http_inflight, 1, memory_order_release);
        }
    }
    return NULL;
}

/** @brief Thread entry: run the worker loop, then drop the live count last. */
static void *http_dynamic_worker_thread(void *arg) {
    (void)arg;
    http_dynamic_worker_loop();
    /* Last access to the pool: after this, destroy may free lock/cond. */
    atomic_fetch_sub_explicit(&g_dyn_pool.live_workers, 1, memory_order_release);
    return NULL;
}

/**
 * @brief Spawn one detached dynamic-pool worker thread.
 *
 * Uses a reduced stack size (CWIST_POOL_STACK_SIZE), retrying with the
 * default stack when the pthread implementation rejects it.
 * @return true when the worker was created; false otherwise (the
 *         active-worker count is rolled back).
 */
static bool http_spawn_worker(void) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    /* Cap worker stack reservation: the default 8MB dwarfs the worker's real
     * worst case (16KB read_buf + 8KB header_buf + 64KB file-stream fallback
     * buffer plus call-chain slack).  Note glibc rejects sizes smaller than
     * the process' static TLS footprint (allocatestack.c), which is why the
     * HTTP/3 batch scratch buffers must stay out of TLS. */
    if (pthread_attr_setstacksize(&attr, CWIST_POOL_STACK_SIZE) != 0) {
        CWIST_LOG_WARN("[http] pthread_attr_setstacksize(%d) failed; using default stack",
                       CWIST_POOL_STACK_SIZE);
    }
    pthread_t tid;
    atomic_fetch_add_explicit(&g_dyn_pool.active_workers, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_dyn_pool.live_workers, 1, memory_order_relaxed);
    int rc = pthread_create(&tid, &attr, http_dynamic_worker_thread, NULL);
    if (rc != 0) {
        /* Retry with the default stack rather than losing the worker. */
        pthread_attr_destroy(&attr);
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        rc = pthread_create(&tid, &attr, http_dynamic_worker_thread, NULL);
    }
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        atomic_fetch_sub_explicit(&g_dyn_pool.active_workers, 1, memory_order_relaxed);
        atomic_fetch_sub_explicit(&g_dyn_pool.live_workers, 1, memory_order_relaxed);
        return false;
    }
    return true;
}

/**
 * @brief Initialize the HTTP connection pool using CWIST_C1M_MODE.
 * @return 0 on success, -1 on failure.
 */
int cwist_http_pool_init(void) {
    const char *c1m = getenv("CWIST_C1M_MODE");
    bool use_c1m = true;
    if (c1m) {
        if (c1m[0] == '0' || strcmp(c1m, "false") == 0) {
            use_c1m = false;
        }
    }
    return cwist_http_pool_init_mode(use_c1m);
}

/**
 * @brief Initialize the HTTP connection pool in the requested mode.
 * @param use_c1m true for the event-driven reactor (C1M) pool, false for
 *        the classic dynamic thread pool.
 * @return 0 on success, -1 on failure (partially created state is cleaned up
 *         by cwist_http_pool_destroy()).
 */
int cwist_http_pool_init_mode(bool use_c1m) {
    atomic_store(&g_http_pool_stopping, false);
    g_http_thread_count = get_optimal_thread_count();

    if (use_c1m) {
        /* Pre-allocate reactor workers for async path (CWIST_C1M_MODE=1) */
        g_workers = cwist_alloc(g_http_thread_count * sizeof(http_thread_worker_t));
        if (!g_workers) return -1;
        g_worker_loads = cwist_alloc(g_http_thread_count * sizeof(_Atomic uint32_t));
        if (!g_worker_loads) {
            cwist_free(g_workers);
            g_workers = NULL;
            return -1;
        }
        if (cwist_full_gc_enabled()) {
            cwist_gc_scope_disown(g_workers);
            cwist_gc_scope_disown(g_worker_loads);
        }
        for (int i = 0; i < g_http_thread_count; i++) atomic_init(&g_worker_loads[i], 0);
        g_rr_index = 0;
        memset(g_workers, 0, g_http_thread_count * sizeof(http_thread_worker_t));

        for (int i = 0; i < g_http_thread_count; i++) {
            g_workers[i].reactor = cwist_reactor_create();
            if (!g_workers[i].reactor) {
                for (int j = 0; j < i; j++) {
                    cwist_reactor_stop(g_workers[j].reactor);
                    pthread_join(g_workers[j].thread, NULL);
                    cwist_reactor_destroy(g_workers[j].reactor);
                }
                cwist_free(g_workers);
                cwist_free(g_worker_loads);
                g_workers = NULL;
                g_worker_loads = NULL;
                return -1;
            }
            /* RX-uring receive path: route tagged RECV completions into the
             * HTTP connection state machine (no-op where unsupported). */
            cwist_reactor_set_rx_cb(g_workers[i].reactor, http_rx_recv_cb);
            cwist_reactor_set_rx_pbuf_cb(g_workers[i].reactor, http_rx_pbuf_cb);
            cwist_reactor_set_rx_pbuf_multishot_cb(g_workers[i].reactor, http_rx_pbuf_mshot_cb);
            g_workers[i].worker_id = (uint32_t)i;
            atomic_init(&g_workers[i].reap_incoming, NULL);
            /* Armed before the reactor runs, which the timer API allows. */
            cwist_reactor_timer_init(&g_workers[i].reap_timer, http_reap_sweep_cb, &g_workers[i]);
            cwist_reactor_timer_arm(g_workers[i].reactor, &g_workers[i].reap_timer,
                                    http_reap_interval_us());
            if (pthread_create(&g_workers[i].thread, NULL, http_pool_worker, &g_workers[i]) != 0) {
                cwist_reactor_destroy(g_workers[i].reactor);
                for (int j = 0; j < i; j++) {
                    cwist_reactor_stop(g_workers[j].reactor);
                    pthread_join(g_workers[j].thread, NULL);
                    cwist_reactor_destroy(g_workers[j].reactor);
                }
                cwist_free(g_workers);
                cwist_free(g_worker_loads);
                g_workers = NULL;
                g_worker_loads = NULL;
                return -1;
            }
        }
    } else {
        /* Initialize dynamic worker pool for classic path (CWIST_C1M_MODE=0) */
        g_dyn_pool.head = NULL;
        g_dyn_pool.tail = NULL;
        atomic_init(&g_dyn_pool.pending_tasks, 0);
        atomic_init(&g_dyn_pool.active_workers, 0);
        atomic_init(&g_dyn_pool.idle_workers, 0);
        atomic_init(&g_dyn_pool.max_workers, 65536);

        /* A previous destroy that gave up waiting for its workers left
         * lock/cond alive for them; keep using those. */
        if (!g_dyn_pool.primitives_live) {
            pthread_mutex_init(&g_dyn_pool.lock, NULL);
            cwist_cond_init_clock(&g_dyn_pool.cond);
            g_dyn_pool.primitives_live = true;
        }
        atomic_store_explicit(&g_dyn_pool.running, true, memory_order_release);

        /* Pre-warm worker threads. CWIST_POOL_PREWARM extends the spawn count
         * beyond the base pool when the expected concurrency is known, so the
         * acceptor does not serialize pthread_create + stack mmap during a
         * connection ramp. */
        long prewarm = g_http_thread_count;
        const char *pw = getenv("CWIST_POOL_PREWARM");
        if (pw && *pw) {
            char *end = NULL;
            long parsed = strtol(pw, &end, 10);
            if (end == pw || *end != '\0') parsed = 0;
            if (parsed > prewarm) prewarm = parsed;
        }
        long max_w = atomic_load_explicit(&g_dyn_pool.max_workers, memory_order_relaxed);
        if (prewarm > max_w) prewarm = max_w;
        for (long i = 0; i < prewarm; i++) {
            if (!http_spawn_worker()) {
                atomic_store_explicit(&g_dyn_pool.running, false, memory_order_release);
                pthread_mutex_lock(&g_dyn_pool.lock);
                pthread_cond_broadcast(&g_dyn_pool.cond);
                pthread_mutex_unlock(&g_dyn_pool.lock);
                return -1;
            }
        }
    }
    return 0;
}

static void http_pool_drop_task_ctx(void (*handler)(int, void *), void *ctx) {
    if (handler == cwist_app_http_handler_resume) free(ctx);
}

static bool http_pool_submit_impl(int client_fd, void (*handler)(int, void *), void *ctx) {
    long limit = cwist_http_inflight_limit();
    long inflight = atomic_fetch_add_explicit(&g_http_inflight, 1, memory_order_acq_rel) + 1;
    if (inflight > limit) {
        atomic_fetch_sub_explicit(&g_http_inflight, 1, memory_order_release);
#ifdef MSG_NOSIGNAL
        send(client_fd, CWIST_HTTP_503, sizeof(CWIST_HTTP_503) - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
#endif
        close(client_fd);
        http_pool_drop_task_ctx(handler, ctx);
        return false;
    }

    if (!atomic_load_explicit(&g_dyn_pool.running, memory_order_acquire) ||
        !g_dyn_pool.primitives_live) {
        atomic_fetch_sub_explicit(&g_http_inflight, 1, memory_order_release);
        close(client_fd);
        http_pool_drop_task_ctx(handler, ctx);
        return false;
    }

    http_pool_task_t *node = cwist_alloc(sizeof(*node));
    if (!node) {
        atomic_fetch_sub_explicit(&g_http_inflight, 1, memory_order_release);
        close(client_fd);
        http_pool_drop_task_ctx(handler, ctx);
        return false;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(node);
    node->client_fd = client_fd;
    node->handler_func = handler;
    node->ctx = ctx;
    node->next = NULL;

    pthread_mutex_lock(&g_dyn_pool.lock);
    if (!atomic_load_explicit(&g_dyn_pool.running, memory_order_acquire)) {
        pthread_mutex_unlock(&g_dyn_pool.lock);
        atomic_fetch_sub_explicit(&g_http_inflight, 1, memory_order_release);
        close(client_fd);
        http_pool_drop_task_ctx(handler, ctx);
        cwist_free(node);
        return false;
    }
    if (!g_dyn_pool.tail) {
        g_dyn_pool.head = node;
        g_dyn_pool.tail = node;
    } else {
        g_dyn_pool.tail->next = node;
        g_dyn_pool.tail = node;
    }
    long pending =
        atomic_fetch_add_explicit(&g_dyn_pool.pending_tasks, 1, memory_order_release) + 1;

    /* Signalled sleepers remain counted idle until they reacquire this lock.
     * Compare queued demand with that capacity, not merely idle == 0: a
     * burst can otherwise strand connections behind busy keep-alive handlers.
     * Keep the cap check and the spawn reservation in this critical section. */
    long current = atomic_load_explicit(&g_dyn_pool.active_workers, memory_order_relaxed);
    long idle = atomic_load_explicit(&g_dyn_pool.idle_workers, memory_order_relaxed);
    long max_w = atomic_load_explicit(&g_dyn_pool.max_workers, memory_order_relaxed);
    if (pending > idle && current < max_w) {
        http_spawn_worker();
    }
    pthread_cond_signal(&g_dyn_pool.cond);
    pthread_mutex_unlock(&g_dyn_pool.lock);
    return true;
}

/**
 * @brief Queue a connection for handling on the classic dynamic pool.
 *
 * Enforces the inflight limit (over-limit connections get a bare 503 and are
 * closed) and spawns an extra worker when queued demand exceeds idle capacity.
 */
void cwist_http_pool_submit(int client_fd, void (*handler)(int, void *), void *ctx) {
    (void)http_pool_submit_impl(client_fd, handler, ctx);
}

/**
 * @brief Requeue the current connection's next handler turn on the pool.
 * @return false for invalid arguments (fd < 0 or NULL handler) or when the pool
 *         rejected/dropped the task (fd closed and carry freed).
 */
bool cwist_http_pool_rearm_current(int client_fd, void (*handler)(int, void *), void *ctx) {
    if (client_fd < 0 || !handler) return false;
    return http_pool_submit_impl(client_fd, handler, ctx);
}

/**
 * @brief Tear down both pool variants.
 *
 * Stops new work, drains queued tasks, retires the reactor generation and
 * waits for in-flight posters, then stops, joins, and frees the C1M reactors.
 */
void cwist_http_pool_destroy(void) {
    /* Queued continuations must release, not repost into a dying reactor. */
    atomic_store(&g_http_pool_stopping, true);
    atomic_store_explicit(&g_dyn_pool.running, false, memory_order_release);
    /* The dynamic pool's lock/cond only exist after a classic-mode init; a
     * C1M-mode server, or one started after a previous destroy tore them
     * down, must not touch them (TSan: use of an invalid mutex). */
    if (g_dyn_pool.primitives_live) {
        pthread_mutex_lock(&g_dyn_pool.lock);
        pthread_cond_broadcast(&g_dyn_pool.cond);
        pthread_mutex_unlock(&g_dyn_pool.lock);

        /* Drain tasks */
        pthread_mutex_lock(&g_dyn_pool.lock);
        http_pool_task_t *node = g_dyn_pool.head;
        g_dyn_pool.head = NULL;
        g_dyn_pool.tail = NULL;
        while (node) {
            http_pool_task_t *next = node->next;
            if (node->client_fd >= 0) close(node->client_fd);
            http_pool_drop_task_ctx(node->handler_func, node->ctx);
            cwist_free(node);
            atomic_fetch_sub_explicit(&g_dyn_pool.pending_tasks, 1, memory_order_release);
            atomic_fetch_sub_explicit(&g_http_inflight, 1, memory_order_release);
            node = next;
        }
        pthread_mutex_unlock(&g_dyn_pool.lock);
    }

    /* No handler may still be serving a connection once this returns: the
     * caller destroys the app next. */
    http_live_drain();

    /* Workers are detached, so lock/cond may only be destroyed once every
     * worker has returned (#351). Idle workers wake on the broadcast and exit
     * at once; wait for those, briefly. A worker still inside a handler (a
     * keep-alive read, a slow route) is not waited for, so shutdown is not
     * held up: lock/cond then stay alive (static storage) for it, and the
     * next init reuses them instead of re-initialising under it. */
    if (g_dyn_pool.primitives_live) {
        struct timespec start, now;
        clock_gettime(CLOCK_MONOTONIC, &start);
        for (;;) {
            long live = atomic_load_explicit(&g_dyn_pool.live_workers, memory_order_acquire);
            long busy = atomic_load_explicit(&g_dyn_pool.busy_workers, memory_order_acquire);
            if (live <= busy) break;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if ((now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000 >=
                1000)
                break;
            pthread_mutex_lock(&g_dyn_pool.lock);
            pthread_cond_broadcast(&g_dyn_pool.cond);
            pthread_mutex_unlock(&g_dyn_pool.lock);
            struct timespec nap = {0, 1000000};
            nanosleep(&nap, NULL);
        }
        if (atomic_load_explicit(&g_dyn_pool.live_workers, memory_order_acquire) == 0) {
            pthread_cond_destroy(&g_dyn_pool.cond);
            pthread_mutex_destroy(&g_dyn_pool.lock);
            g_dyn_pool.primitives_live = false;
        }
    }

    /* Retire this generation of reactors before they go; see g_reactor_gen. */
    atomic_fetch_add(&g_reactor_gen, 1);
    while (atomic_load(&g_reactor_posters) > 0) sched_yield();

    if (g_workers) {
        for (int i = 0; i < g_http_thread_count; i++) {
            if (g_workers[i].reactor) {
                cwist_reactor_stop(g_workers[i].reactor);
            }
        }
        for (int i = 0; i < g_http_thread_count; i++) {
            pthread_join(g_workers[i].thread, NULL);
            if (g_workers[i].reactor) {
                cwist_reactor_destroy(g_workers[i].reactor);
                g_workers[i].reactor = NULL;
            }
        }
        for (int i = 0; i < g_http_thread_count; i++) http_reap_teardown(&g_workers[i]);
        cwist_free(g_workers);
        g_workers = NULL;
        if (g_worker_loads) {
            cwist_free(g_worker_loads);
            g_worker_loads = NULL;
        }
    }
}
/* --- End Thread Pool --- */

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
static bool http_async_stash_grow(cwist_http_async_conn_t *conn, size_t need);
static void http_async_close(int client_fd, cwist_http_async_conn_t *conn);

/**
 * @brief Keep-alive idle timeout in seconds.
 * @return The validated CWIST_HTTP_KEEP_ALIVE_TIMEOUT env override or the
 *         CWIST_HTTP_KEEP_ALIVE_TIMEOUT_SEC default; cached after first use.
 */
static uint32_t cwist_http_keep_alive_timeout_sec(void) {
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

static uint32_t cwist_http_keep_alive_timeout_sec(void);

/** Worker that owns @p conn's sweep list, or NULL once the pool is gone. */
static http_thread_worker_t *http_reap_owner(const cwist_http_async_conn_t *conn) {
    if (!g_workers || conn->worker_id >= (uint32_t)g_http_thread_count) return NULL;
    return &g_workers[conn->worker_id];
}

/** Acceptor side: publish @p conn to its worker before the first arm. */
static void http_reap_push(http_thread_worker_t *w, cwist_http_async_conn_t *conn) {
    conn->reap_state = CWIST_HTTP_REAP_ST_INCOMING;
    cwist_http_async_conn_t *head = atomic_load_explicit(&w->reap_incoming, memory_order_relaxed);
    do {
        conn->reap_in_next = head;
    } while (!atomic_compare_exchange_weak_explicit(&w->reap_incoming, &head, conn,
                                                    memory_order_release, memory_order_relaxed));
}

/** Owner thread: move every handed-off connection onto the sweep list. */
static void http_reap_drain_incoming(http_thread_worker_t *w) {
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
    http_thread_worker_t *w = http_reap_owner(conn);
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
static uint64_t http_reap_interval_us(void) {
    uint32_t sec = cwist_http_keep_alive_timeout_sec() / 2;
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
    return cwist_http_keep_alive_timeout_sec();
}

static int http_async_tls_pending(const cwist_https_connection *https) {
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
static void http_reap_sweep_cb(void *ctx) {
    http_thread_worker_t *w = (http_thread_worker_t *)ctx;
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
    if (!atomic_load(&g_http_pool_stopping))
        cwist_reactor_timer_arm(w->reactor, &w->reap_timer,
                                draining ? 100000ull : http_reap_interval_us());
}

/** Pool teardown, after every worker thread joined and its reactor was
 * destroyed: forget the lists so a connection released later (close_orphan)
 * never walks freed worker state. Release shells whose initial arm failed
 * (reap_dead) as well as connections still armed in the destroyed reactor
 * (reap_waiting, e.g. when shutdown skipped the drain sweep); any other
 * connection may still be owned by a deferred cwist_async, whose completion
 * closes its fd and releases it exactly once (#1522). */
static void http_reap_teardown(http_thread_worker_t *w) {
    http_reap_drain_incoming(w);
    cwist_http_async_conn_t *c = w->reap_head;
    while (c) {
        cwist_http_async_conn_t *next = c->reap_next;
        bool dead = __atomic_load_n(&c->reap_dead, __ATOMIC_ACQUIRE);
        bool waiting = __atomic_load_n(&c->reap_waiting, __ATOMIC_ACQUIRE);
        bool mshot_closing = HTTP_CONN_PBUF_MSHOT_ST(c) == CWIST_RX_PBUF_MSHOT_ST_CLOSING;
        if (dead || waiting || mshot_closing) {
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
            http_async_conn_release(c);
        } else {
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
typedef struct http_nb_state {
    const cwist_http_async_conn_t *conn;
    struct http_nb_state *next;
    cwist_http_request *req; /* Parsed header block; NULL while it is incomplete. */
    size_t header_len;       /* Bytes of the parsed header block at the stash head. */
    uint32_t start_sec;      /* Turn that first saw bytes of this request. */
    /* Unfinished header block (#1590): bytes [0, hdr_scanned) were already
     * searched for the terminator and bare LFs, and the empty lines before
     * the request-line end at hdr_lead, so the next turn resumes there. */
    size_t hdr_lead;
    size_t hdr_scanned;
    bool body_started;       /* Body progress window below is running. */
    uint32_t window_sec;     /* Start of the current body progress window. */
    uint64_t window_base;    /* Body bytes received when the window started. */
    uint64_t body_seen;      /* Chunked bytes already consumed out of the stash. */
    /* Chunked decode. */
    cwist_sstring *assembled;
    size_t rem; /* Data bytes left in the current chunk. */
    bool need_crlf;
    bool in_trailers;     /* Bytes after the 0-size line are trailers, not framing. */
    size_t trailer_bytes; /* Validated trailer bytes already compacted out. */
} http_nb_state_t;

#define HTTP_NB_STATE_BUCKETS 1024u

static pthread_mutex_t g_nb_state_mu = PTHREAD_MUTEX_INITIALIZER;
static http_nb_state_t *g_nb_state_tab[HTTP_NB_STATE_BUCKETS];
/* Entries in the table: zero lets complete single-turn requests skip the lock. */
static _Atomic size_t g_nb_state_count;

static size_t http_nb_state_bucket(const cwist_http_async_conn_t *conn) {
    uintptr_t p = (uintptr_t)conn;
    return (size_t)(((p >> 4) * 0x9E3779B97F4A7C15ull) >> 32) & (HTTP_NB_STATE_BUCKETS - 1);
}

static http_nb_state_t *http_nb_state_take(const cwist_http_async_conn_t *conn) {
    if (atomic_load_explicit(&g_nb_state_count, memory_order_acquire) == 0) return NULL;
    http_nb_state_t *found = NULL;
    pthread_mutex_lock(&g_nb_state_mu);
    http_nb_state_t **pp = &g_nb_state_tab[http_nb_state_bucket(conn)];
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

static void http_nb_state_put(http_nb_state_t *st) {
    if (!st) return;
    pthread_mutex_lock(&g_nb_state_mu);
    http_nb_state_t **head = &g_nb_state_tab[http_nb_state_bucket(st->conn)];
    st->next = *head;
    *head = st;
    atomic_fetch_add_explicit(&g_nb_state_count, 1, memory_order_release);
    pthread_mutex_unlock(&g_nb_state_mu);
}

static void http_nb_state_free(http_nb_state_t *st) {
    if (!st) return;
    cwist_http_request_destroy(st->req);
    cwist_sstring_destroy(st->assembled);
    cwist_free(st);
}

static void http_nb_state_discard(const cwist_http_async_conn_t *conn) {
    http_nb_state_free(http_nb_state_take(conn));
}

/** Fresh mid-request state stamped with @p now_sec (the header-budget start). */
static http_nb_state_t *http_nb_state_new(const cwist_http_async_conn_t *conn, uint32_t now_sec) {
    http_nb_state_t *st = (http_nb_state_t *)cwist_alloc(sizeof(*st));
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

static bool http_nb_body_progress(http_nb_state_t *st, uint64_t body_seen, uint32_t now_sec) {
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
static cwist_recv_status_t http_nb_receive_timeout(cwist_http_async_conn_t *conn,
                                                   http_nb_state_t *st,
                                                   cwist_http_parse_error_t *err_out) {
    (void)cwist_http_coalesce_error_response(conn, 408);
    http_nb_state_free(st);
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
    if (g_worker_loads && conn->worker_id < (uint32_t)g_http_thread_count) {
        atomic_fetch_sub_explicit(&g_worker_loads[conn->worker_id], 1, memory_order_relaxed);
    }
    if (!HTTP_CONN_PBUF_IS_BORROWED(conn)) {
        cwist_free(conn->rbuf);
    }
    cwist_free(conn->obuf);
    http_nb_state_discard(conn);
    cwist_free(conn);
    atomic_fetch_sub_explicit(&g_http_inflight, 1, memory_order_release);
}

/* Minimum free stash bytes required before arming a RECV SQE.  Below this
 * floor the legacy POLL + recv-drain path runs the stash growth instead. */
#define CWIST_RX_REARM_MIN_AVAIL 1024

/* Idle-keep-alive shrink floor for the rbuf/obuf stashes at rearm: an idle
 * connection holds ~KB, not 32 KB, while the grow-on-demand paths restore
 * capacity on the next busy turn. Must satisfy CWIST_RX_REARM_MIN_AVAIL so
 * the RECV-first arm stays available. */
#define CWIST_ASYNC_STASH_IDLE 4096
#define CWIST_ASYNC_TLS_STASH_IDLE 1024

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
    bool ok = http_async_stash_grow(conn, conn->len + n + 1);
    conn->rx_recv_inflight = saved_inflight;
    if (!ok) return false;
    memcpy(conn->rbuf + conn->len, pbuf, n);
    conn->len += n;
    conn->rbuf[conn->len] = '\0';
    return true;
}

static void http_async_detach_finish(cwist_http_async_conn_t *conn, bool held) {
    if (conn->fd >= 0 && conn->reactor) cwist_reactor_rx_release(conn->reactor, conn->fd);
    cwist_http_coalesce_clear_broken(conn);
    http_reap_unlink(conn);
    http_nb_state_discard(conn);
    if (g_worker_loads && conn->worker_id < (uint32_t)g_http_thread_count) {
        atomic_fetch_sub_explicit(&g_worker_loads[conn->worker_id], 1, memory_order_relaxed);
    }
    if (!HTTP_CONN_PBUF_IS_BORROWED(conn)) {
        cwist_free(conn->rbuf);
    }
    cwist_free(conn->obuf);
    cwist_free(conn);
    if (!held) {
        atomic_fetch_sub_explicit(&g_http_inflight, 1, memory_order_release);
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
             * http_async_stash_grow exactly as a regrown stash does today. */
            if (conn->cap == 0 && !http_async_stash_grow(conn, CWIST_ASYNC_STASH_IDLE)) {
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
 * (http_rx_recv_cb).  Takes over fd/conn ownership in every outcome. */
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
         * detach before http_rx_pbuf_cb returns the slot to the ring.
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
            if (cwist_reactor_rx_cancel(reactor, fd)) {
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
            if (cwist_reactor_rx_cancel(reactor, fd)) {
                HTTP_CONN_PBUF_SET_MSHOT_ST(conn, action == CWIST_ASYNC_DETACH_HELD
                                                      ? CWIST_RX_PBUF_MSHOT_ST_DETACH_HELD
                                                      : CWIST_RX_PBUF_MSHOT_ST_DETACH);
                return;
            }
            HTTP_CONN_PBUF_CLR_MULTISHOT(conn);
            conn->rx_recv_inflight = false;
        }
        http_async_detach_finish(conn, action == CWIST_ASYNC_DETACH_HELD);
        return;
    }
    if (action == CWIST_ASYNC_CLOSE) {
        if (HTTP_CONN_PBUF_IS_MULTISHOT(conn)) {
            http_async_close(fd, conn);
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
        if (!http_async_close_https(conn)) close(fd);
        http_async_conn_release(conn);
        return;
    }

    /* CWIST_ASYNC_REARM: keep the stashes allocated across keep-alive
     * requests to avoid per-request heap churn. Shrinking toward the idle
     * floor is gated by the stash_grown_sec hysteresis: a served keep-alive
     * connection otherwise holds 16 KiB rbuf + 16 KiB obuf whenever its
     * capacity was recently needed (~24 KB RSS per connection at C1M scale);
     * a quiet connection still converges to the small floor one
     * CWIST_ASYNC_STASH_IDLE_SEC window after its last growth. The
     * grow-on-demand paths (http_async_stash_grow, coalesce serialize)
     * restore capacity on the next busy turn. */
    http_async_stash_idle_shrink(conn);

    if (conn->https_conn &&
        http_async_tls_pending((cwist_https_connection *)conn->https_conn) > 0) {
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
static void http_rx_recv_cb(void *conn_ptr, int res) {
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
static void http_rx_pbuf_cb(void *conn_ptr, int res, char *pbuf, uint16_t bid, bool has_buf) {
    http_rx_pbuf_mshot_cb(conn_ptr, res, pbuf, bid, has_buf, false);
}

/** Bounded multishot provided-buffer RX completion entry (#1955 Step 2).
 *  Strictly tracks @p has_more (IORING_CQE_F_MORE): conn->rx_recv_inflight
 *  remains true while has_more is true, and conn is never freed while a
 *  multishot SQE can still deliver CQEs.  Provided buffers are always
 *  returned immediately on every completion. */
static void http_rx_pbuf_mshot_cb(void *conn_ptr, int res, char *pbuf, uint16_t bid, bool has_buf,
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
            http_async_detach_finish(conn, held);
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
                        http_async_close(conn->fd, conn);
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
        http_rx_recv_cb(conn_ptr, res);
        return;
    }

    if (res <= 0) {
        cwist_reactor_rx_pbuf_return(reactor, bid);
        if (has_more) {
            if (res == 0) conn->peer_eof = true;
            return;
        }
        http_rx_recv_cb(conn_ptr, res);
        return;
    }

    if (!pbuf) {
        cwist_reactor_rx_pbuf_return(reactor, bid);
        if (has_more) {
            http_async_close(conn->fd, conn);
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
            http_async_close(conn->fd, conn);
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
        http_async_close(fd, conn);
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
    if (atomic_load(&g_http_pool_stopping)) {
        http_async_close(next.client_fd, next.conn);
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
    if (atomic_load(&g_http_pool_stopping)) {
        http_async_close(client_fd, conn);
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
        http_async_close(client_fd, conn);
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
                          http_async_tls_pending((cwist_https_connection *)conn->https_conn) > 0)) {
        /* Pipelined plaintext and decrypted TLS records do not necessarily
         * have fd readiness, so resume them through a posted continuation. */
        http_async_continuation_t *continuation = cwist_alloc(sizeof(*continuation));
        if (!continuation) {
            http_async_close(client_fd, conn);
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
                atomic_fetch_add_explicit(g_http_continuation_shed_ptr, 1, memory_order_relaxed) +
                1;
            cwist_metric_inc(cwist_metrics_registry(), CWIST_METRIC_HTTP_CONTINUATION_SHED);
            if (cwist_async_debug_enabled() && (n <= 5 || n % 10000 == 0))
                fprintf(stderr, "[async] continuation shed fd=%d total=%ld\n", client_fd, n);
            cwist_free(continuation);
            http_async_close(client_fd, conn);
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
        http_async_close(client_fd, conn);
        return false;
    }
    return true;
}

/** Close an async connection: drain pending receive-queue bytes (so the
 * kernel answers with FIN instead of RST, mirroring
 * https_connection_teardown()), close the fd, and release the connection
 * shell.  Must run on the connection's reactor owner thread.
 */
static void http_async_close(int client_fd, cwist_http_async_conn_t *conn) {
    if (HTTP_CONN_PBUF_IS_MULTISHOT(conn)) {
        bool wait_cqe = (client_fd >= 0 && conn->reactor)
                            ? cwist_reactor_rx_cancel(conn->reactor, client_fd)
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
     * to a later pool by now: leave the load counters alone. */
    if (conn) conn->worker_id = UINT32_MAX;
    http_async_close(client_fd, conn);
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
    if (!g_workers || g_http_thread_count <= 0 || atomic_load(&g_http_pool_stopping)) {
        if (!https && client_fd >= 0) close(client_fd);
        return false;
    }
    long limit = cwist_http_inflight_limit();
    long inflight = atomic_fetch_add_explicit(&g_http_inflight, 1, memory_order_acq_rel) + 1;
    if (inflight > limit) {
        atomic_fetch_sub_explicit(&g_http_inflight, 1, memory_order_release);
        if (!https) {
#ifdef MSG_NOSIGNAL
            send(client_fd, CWIST_HTTP_503, sizeof(CWIST_HTTP_503) - 1,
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
        atomic_fetch_sub_explicit(&g_http_inflight, 1, memory_order_release);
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
        if (!http_async_stash_grow(conn, init_cap)) {
            cwist_free(conn);
            atomic_fetch_sub_explicit(&g_http_inflight, 1, memory_order_release);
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
    if (g_worker_loads && g_http_thread_count > 1) {
        worker_idx = cwist_sched_p2c_select_worker(g_worker_loads, (uint32_t)g_http_thread_count);
    } else {
        worker_idx = g_rr_index;
        g_rr_index = (g_rr_index + 1) % (size_t)g_http_thread_count;
    }
    http_thread_worker_t *w = &g_workers[worker_idx];

    conn->worker_id = (uint32_t)worker_idx;
    if (g_worker_loads) {
        atomic_fetch_add_explicit(&g_worker_loads[worker_idx], 1, memory_order_relaxed);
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
         * to the worker owner thread on reap_dead so http_reap_sweep_cb() can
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

static __thread const cwist_http_async_conn_t *t_broken_coalesce_conn = NULL;

void cwist_http_coalesce_clear_broken(const cwist_http_async_conn_t *conn) {
    if (!conn || t_broken_coalesce_conn == conn) {
        t_broken_coalesce_conn = NULL;
    }
}

bool cwist_http_coalesce_take_broken(const cwist_http_async_conn_t *conn) {
    if (conn && t_broken_coalesce_conn == conn) {
        t_broken_coalesce_conn = NULL;
        return true;
    }
    return false;
}

/**
 * @file http.c
 * @brief Core HTTP request/response allocation, serialization, socket, and server-loop helpers.
 */

const int CWIST_CREATE_SOCKET_FAILED = -1;
const int CWIST_HTTP_UNAVAILABLE_ADDRESS = -2;
const int CWIST_HTTP_BIND_FAILED = -3;
const int CWIST_HTTP_SETSOCKOPT_FAILED = -4;
const int CWIST_HTTP_LISTEN_FAILED = -5;

/* --- Helpers --- */

/**
 * @brief Convert a HTTP method enum into its wire-format token.
 * @param method HTTP method enum value.
 * @return Static string name for the method.
 */
const char *cwist_http_method_to_string(cwist_http_method_t method) {
    switch (method) {
        case CWIST_HTTP_GET: return "GET";
        case CWIST_HTTP_POST: return "POST";
        case CWIST_HTTP_PUT: return "PUT";
        case CWIST_HTTP_DELETE: return "DELETE";
        case CWIST_HTTP_PATCH: return "PATCH";
        case CWIST_HTTP_HEAD: return "HEAD";
        case CWIST_HTTP_OPTIONS: return "OPTIONS";
        case CWIST_HTTP_CONNECT: return "CONNECT";
        default: return "UNKNOWN";
    }
}

#define MAKE_MAGIC4(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

#define MAGIC_POST MAKE_MAGIC4('P', 'O', 'S', 'T')
#define MAGIC_DELE MAKE_MAGIC4('D', 'E', 'L', 'E')
#define MAGIC_HEAD MAKE_MAGIC4('H', 'E', 'A', 'D')

/**
 * @brief Parse a method token (with explicit length) into a method enum.
 *
 * Uses a SWAR 4-byte magic fast path for GET/POST/PUT/DELETE/HEAD, then
 * exact-length comparisons.
 * @return Matching method, or CWIST_HTTP_UNKNOWN.
 */
cwist_http_method_t cwist_http_string_to_method_len(const char *str, size_t len) {
    if (!str || len == 0) return CWIST_HTTP_UNKNOWN;

    /* Fast path: 4-byte magic lookup for POST, DELETE and HEAD.  The length
     * test keeps the match exact; GET and PUT are three bytes long and are
     * handled below. */
    if (len >= 4) {
        uint32_t m = 0;
        memcpy(&m, str, sizeof(uint32_t));
        switch (m) {
            case MAGIC_POST:
                if (len == 4) return CWIST_HTTP_POST;
                break;
            case MAGIC_DELE:
                if (len == 6 && str[4] == 'T' && str[5] == 'E') return CWIST_HTTP_DELETE;
                break;
            case MAGIC_HEAD:
                if (len == 4) return CWIST_HTTP_HEAD;
                break;
            default: break;
        }
    }

    if (len == 3) {
        uint32_t v = 0;
        memcpy(&v, str, 3);
        if ((v & 0x00FFFFFF) == 0x00544547) return CWIST_HTTP_GET;
        if ((v & 0x00FFFFFF) == 0x00545550) return CWIST_HTTP_PUT;
    } else if (len == 4) {
        uint32_t v = 0;
        memcpy(&v, str, 4);
        if (v == 0x54534F50) return CWIST_HTTP_POST;
        if (v == 0x44414548) return CWIST_HTTP_HEAD;
    } else if (len == 5) {
        if (memcmp(str, "PATCH", 5) == 0) return CWIST_HTTP_PATCH;
    } else if (len == 6) {
        if (memcmp(str, "DELETE", 6) == 0) return CWIST_HTTP_DELETE;
    } else if (len == 7) {
        if (memcmp(str, "OPTIONS", 7) == 0) return CWIST_HTTP_OPTIONS;
        if (memcmp(str, "CONNECT", 7) == 0) return CWIST_HTTP_CONNECT;
    }
    return CWIST_HTTP_UNKNOWN;
}

/**
 * @brief Parse a NUL-terminated method string into a method enum.
 * @return Matching method, or CWIST_HTTP_UNKNOWN for NULL/unrecognized input.
 */
cwist_http_method_t cwist_http_string_to_method(const char *method_str) {
    if (!method_str) return CWIST_HTTP_UNKNOWN;
    return cwist_http_string_to_method_len(method_str, strlen(method_str));
}

/* --- Header Manipulation --- */

/**
 * @brief Allocate a fixed-size struct from an arena, falling back to the heap.
 * @param arena Request/response arena, or NULL for plain heap allocation.
 * @param size Struct size in bytes.
 * @return Zeroed memory block, or NULL when both paths fail.
 */
static void *cwist_http_struct_alloc(cwist_arena_t *arena, size_t size) {
    void *p = arena ? cwist_arena_alloc(arena, size) : NULL;
    if (p) {
        memset(p, 0, size);
        return p;
    }
    return cwist_alloc(size);
}

/**
 * @brief Create an sstring whose struct lives in an arena when possible.
 *
 * The character buffer still comes from the heap (cwist_realloc); only the
 * fixed-size cwist_sstring struct is bump-allocated. Arena-owned structs get
 * owns_storage = false so cwist_sstring_destroy releases the buffer but
 * leaves the struct to the arena.
 */
static cwist_sstring *cwist_http_sstring_create(cwist_arena_t *arena) {
    bool from_arena = false;
    cwist_sstring *str = NULL;
    if (arena) {
        str = (cwist_sstring *)cwist_arena_alloc(arena, sizeof(cwist_sstring));
        if (str) from_arena = true;
    }
    if (!str) {
        str = (cwist_sstring *)cwist_alloc(sizeof(cwist_sstring));
    }
    if (!str) return NULL;

    memset(str, 0, sizeof(cwist_sstring));
    str->is_fixed = false;
    str->owns_storage = !from_arena;
    str->size = 0;
    str->data = NULL;
    str->get_size = cwist_sstring_get_size;
    str->compare = cwist_sstring_compare_sstring;
    str->copy = cwist_sstring_copy_sstring;
    str->append = cwist_sstring_append_sstring;

    return str;
}

/**
 * @brief Assign into an sstring, carving the character buffer from an arena.
 *
 * Arena-backed buffers are marked as borrowed so sstring teardown never
 * frees them individually (the arena releases everything in one shot) and a
 * later mutation transparently detaches to the heap. Falls back to a regular
 * heap assign when the arena is NULL or exhausted.
 */
static cwist_error_t cwist_http_sstring_assign_arena(cwist_sstring *str, cwist_arena_t *arena,
                                                     const char *data, size_t len) {
    if (arena) {
        if (len == SIZE_MAX) {
            cwist_error_t err = make_error(CWIST_ERR_INT8);
            err.error.err_i8 = ERR_SSTRING_OUTOFBOUND;
            return err;
        }
        char *buf = (char *)cwist_arena_alloc(arena, len + 1);
        if (buf) {
            if (str->data && !str->borrows_buffer) {
                cwist_free(str->base ? str->base : str->data);
            }
            if (data && len > 0) memcpy(buf, data, len);
            buf[len] = '\0';
            str->base = NULL;
            str->data = buf;
            str->size = len;
            str->capacity = 0; ///< arena capacity is unknown until detach
            str->borrows_buffer = true;
            cwist_error_t err = make_error(CWIST_ERR_INT8);
            err.error.err_i8 = ERR_SSTRING_OKAY;
            return err;
        }
    }
    return cwist_sstring_assign_len(str, data, len);
}

/**
 * @brief Prepend one header node with length, optionally bump-allocated from an arena.
 */
static cwist_error_t cwist_http_header_add_ex_len(cwist_http_header_node **head,
                                                  cwist_arena_t *arena, const char *key,
                                                  size_t key_len, const char *value,
                                                  size_t value_len) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);

    bool from_arena = false;
    cwist_http_header_node *node = NULL;
    if (arena) {
        node = (cwist_http_header_node *)cwist_arena_alloc(arena, sizeof(cwist_http_header_node));
        if (node) {
            memset(node, 0, sizeof(cwist_http_header_node));
            from_arena = true;
        }
    }
    if (!node) {
        node = (cwist_http_header_node *)cwist_alloc(sizeof(cwist_http_header_node));
    }
    if (!node) {
        err = make_error(CWIST_ERR_JSON);
        err.error.err_json = cJSON_CreateObject();
        cJSON_AddStringToObject(err.error.err_json, "http_error", "Failed to allocate header");
        return err;
    }
    node->arena_owned = from_arena;

    node->key = cwist_http_sstring_create(arena);
    node->value = cwist_http_sstring_create(arena);
    node->next = NULL;

    bool ok = node->key && node->value;
    if (ok) {
        cwist_error_t kerr = cwist_http_sstring_assign_arena(node->key, arena, key, key_len);
        ok = cwist_error_is_ok(&kerr);
        cwist_error_dispose(&kerr);
    }
    if (ok) {
        cwist_error_t verr = cwist_http_sstring_assign_arena(node->value, arena, value, value_len);
        ok = cwist_error_is_ok(&verr);
        cwist_error_dispose(&verr);
    }
    if (!ok) {
        /* A half-built node would serialize as an empty or missing header;
         * release it and report the failure instead. */
        cwist_http_header_free_all(node);
        err = make_error(CWIST_ERR_JSON);
        err.error.err_json = cJSON_CreateObject();
        cJSON_AddStringToObject(err.error.err_json, "http_error",
                                "Failed to allocate header strings");
        return err;
    }

    node->next = *head;
    *head = node;

    err.error.err_i16 = 0; // Success
    return err;
}

/**
 * @brief Prepend one header node, optionally bump-allocated from an arena.
 * @param head Header-list head pointer to update.
 * @param arena Arena to carve the node from, or NULL for heap allocation.
 * @param key Header name to store.
 * @param value Header value to store.
 * @return Tagged CWIST error describing success or allocation failure.
 */
static cwist_error_t cwist_http_header_add_ex(cwist_http_header_node **head, cwist_arena_t *arena,
                                              const char *key, const char *value) {
    return cwist_http_header_add_ex_len(head, arena, key, key ? strlen(key) : 0, value,
                                        value ? strlen(value) : 0);
}

/**
 * @brief Prepend a header whose key/value live in static storage (zero-copy).
 *
 * Used for compile-time constant headers such as the default security set:
 * the node and sstring structs come from the arena and the character bytes
 * are borrowed, so a default response pays no heap traffic for headers at
 * all. Key and value must outlive the header list.
 */
static cwist_error_t cwist_http_header_add_static(cwist_http_header_node **head,
                                                  cwist_arena_t *arena, const char *key,
                                                  const char *value) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);

    bool from_arena = false;
    cwist_http_header_node *node = NULL;
    if (arena) {
        node = (cwist_http_header_node *)cwist_arena_alloc(arena, sizeof(cwist_http_header_node));
        if (node) {
            memset(node, 0, sizeof(cwist_http_header_node));
            from_arena = true;
        }
    }
    if (!node) {
        node = (cwist_http_header_node *)cwist_alloc(sizeof(cwist_http_header_node));
    }
    if (!node) {
        err = make_error(CWIST_ERR_JSON);
        err.error.err_json = cJSON_CreateObject();
        cJSON_AddStringToObject(err.error.err_json, "http_error", "Failed to allocate header");
        return err;
    }
    node->arena_owned = from_arena;

    node->key = cwist_http_sstring_create(arena);
    node->value = cwist_http_sstring_create(arena);
    node->next = NULL;

    if (!node->key || !node->value) {
        /* Heap-allocated string structs would otherwise leak here. */
        cwist_sstring_destroy(node->key);
        cwist_sstring_destroy(node->value);
        if (!from_arena) cwist_free(node);
        err = make_error(CWIST_ERR_JSON);
        err.error.err_json = cJSON_CreateObject();
        cJSON_AddStringToObject(err.error.err_json, "http_error",
                                "Failed to allocate header strings");
        return err;
    }

    cwist_sstring_borrow(node->key, key, strlen(key));
    cwist_sstring_borrow(node->value, value, strlen(value));

    node->next = *head;
    *head = node;

    err.error.err_i16 = 0; // Success
    return err;
}

/* RFC 9110 tchar LUT: A-Z, a-z, 0-9, !#$%&'*+-.^_`|~ */
static const unsigned char cwist_http_tchar_lut[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 1, 0, 1, 1, 1, 1, 1, 0, 0, 1, 1, 0, 1, 1, 0,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0,
    0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 0, 1, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

/* RFC 9110 field-value LUT: allow 0x09, 0x20..0x7E, 0x80..0xFF; reject 0x00..0x08, 0x0A..0x1F, 0x7F. */
static const unsigned char cwist_http_field_val_lut[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
};

static const char http_digit_pairs[200] =
    "0001020304050607080910111213141516171819"
    "2021222324252627282930313233343536373839"
    "4041424344454647484950515253545556575859"
    "6061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

static inline bool http_ascii_ieq_len(const char *a, const char *b, size_t len) {
    for (size_t i = 0; i < len; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if ((unsigned int)(ca - 'A') <= (unsigned int)('Z' - 'A')) ca |= 0x20u;
        if ((unsigned int)(cb - 'A') <= (unsigned int)('Z' - 'A')) cb |= 0x20u;
        if (ca != cb) return false;
    }
    return true;
}

static inline char *http_format_u64_dec(uint64_t v, char buf[20], size_t *out_len) {
    char *p = buf + 20;
    while (v >= 100u) {
        uint64_t idx = (v % 100u) * 2u;
        v /= 100u;
        p -= 2;
        p[0] = http_digit_pairs[idx];
        p[1] = http_digit_pairs[idx + 1];
    }
    if (v < 10u) {
        *--p = (char)('0' + v);
    } else {
        uint64_t idx = v * 2u;
        p -= 2;
        p[0] = http_digit_pairs[idx];
        p[1] = http_digit_pairs[idx + 1];
    }
    *out_len = (size_t)((buf + 20) - p);
    return p;
}

static inline size_t http_format_chunk_hdr(size_t len, char out[24]) {
    static const char hex[16] = "0123456789abcdef";
    char tmp[16];
    char *p = tmp + sizeof(tmp);
    do {
        *--p = hex[len & 0x0Fu];
        len >>= 4;
    } while (len != 0);
    size_t hlen = (size_t)((tmp + sizeof(tmp)) - p);
    memcpy(out, p, hlen);
    out[hlen] = '\r';
    out[hlen + 1] = '\n';
    return hlen + 2;
}

/** @brief True when @p name is a non-empty RFC 9110 field-name token (no ':', whitespace, or CTLs).
 */
static bool cwist_http_header_name_is_safe_len(const char *name, size_t len) {
    if (!name || len == 0) return false;
    for (size_t i = 0; i < len; i++) {
        if (!cwist_http_tchar_lut[(unsigned char)name[i]]) return false;
    }
    return true;
}

static bool cwist_http_header_name_is_safe(const char *name) {
    return name && cwist_http_header_name_is_safe_len(name, strlen(name));
}

/** @brief True when a header value contains no CTL bytes (0x00..0x1f except HTAB, and 0x7f). */
static bool cwist_http_header_value_is_safe_len(const char *value, size_t len) {
    if (!value) return len == 0;
    for (size_t i = 0; i < len; i++) {
        if (!cwist_http_field_val_lut[(unsigned char)value[i]]) return false;
    }
    return true;
}

static bool cwist_http_header_value_is_safe(const char *value) {
    if (!value) return true;
    return cwist_http_header_value_is_safe_len(value, strlen(value));
}

/** @brief True when an Alt-Svc value contains no ASCII control bytes except HTAB. */
static bool cwist_http_alt_svc_is_safe(const char *text) {
    return cwist_http_header_value_is_safe(text);
}

/**
 * @brief Prepend one header node to the linked-list header collection.
 * @param head Header-list head pointer to update.
 * @param key Header name to store.
 * @param value Header value to store.
 * @return Tagged CWIST error: INT16 0 on success, INT16 -1 when head is NULL,
 *         key is not a valid field-name token, or value contains control bytes
 *         other than HTAB (nothing is added), or a JSON error on allocation failure.
 */
cwist_error_t cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                    const char *value) {
    /* Match serialize_headers() and cwist_http_response_header_add(): reject
     * invalid token names and CTL bytes (0x00..0x1f except HTAB, and 0x7f). */
    if (!head || !cwist_http_header_name_is_safe(key) || !cwist_http_header_value_is_safe(value)) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    return cwist_http_header_add_ex(head, NULL, key, value);
}

cwist_error_t cwist_http_header_add_pseudo(cwist_http_header_node **head, const char *key,
                                           const char *value) {
    if (!head || !key || key[0] != ':' || !cwist_http_header_name_is_safe(key + 1) ||
        !cwist_http_header_value_is_safe(value)) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    return cwist_http_header_add_ex(head, NULL, key, value);
}

cwist_error_t cwist_http_response_header_add_borrowed(cwist_http_response *res, const char *key,
                                                      const char *value) {
    if (!res || !key || !value || !cwist_http_header_name_is_safe(key) ||
        !cwist_http_header_value_is_safe(value)) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    return cwist_http_header_add_static(&res->headers, (cwist_arena_t *)res->arena, key, value);
}

cwist_error_t cwist_http_response_header_add(cwist_http_response *res, const char *key,
                                             const char *value) {
    if (!res || !cwist_http_header_name_is_safe(key) || !cwist_http_header_value_is_safe(value)) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    return cwist_http_header_add_ex(&res->headers, (cwist_arena_t *)res->arena, key, value);
}

/**
 * @brief Append a Cookie field value, joining multiple Cookie headers with "; ".
 * @param head Header-list head pointer to update.
 * @param value Cookie field value to append.
 * @return Tagged CWIST error: INT16 0 on success, or error without dropping
 *         existing cookie values on invalid input, overflow, or allocation failure.
 */
cwist_error_t cwist_http_header_add_cookie_field(cwist_http_header_node **head, const char *value) {
    if (!head || !value || !cwist_http_header_value_is_safe(value)) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    const char *existing = cwist_http_header_get(*head, "cookie");
    if (!existing) return cwist_http_header_add(head, "cookie", value);
    size_t a = strlen(existing), b = strlen(value);
    if (a > SIZE_MAX - 3 || b > SIZE_MAX - 3 - a) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    char *joined = cwist_alloc(a + 2 + b + 1);
    if (!joined) {
        cwist_error_t err = make_error(CWIST_ERR_INT16);
        err.error.err_i16 = -1;
        return err;
    }
    memcpy(joined, existing, a);
    memcpy(joined + a, "; ", 2);
    memcpy(joined + a + 2, value, b + 1);
    cwist_http_header_node *new_node = NULL;
    cwist_error_t err = cwist_http_header_add(&new_node, "cookie", joined);
    cwist_free(joined);
    if (!cwist_error_is_ok(&err) || !new_node) {
        if (cwist_error_is_ok(&err)) {
            err = make_error(CWIST_ERR_INT16);
            err.error.err_i16 = -1;
        }
        return err;
    }
    cwist_http_header_remove(head, "cookie");
    new_node->next = *head;
    *head = new_node;
    return err;
}

char *cwist_http_header_get(cwist_http_header_node *head, const char *key) {
    if (!head || !key) return NULL;
    size_t klen = strlen(key);
    cwist_http_header_node *curr = head;
    while (curr) {
        if (curr->key && curr->key->data && curr->key->size == klen) {
            if (http_ascii_ieq_len(curr->key->data, key, klen)) {
                return curr->value ? curr->value->data : NULL;
            }
        }
        curr = curr->next;
    }
    return NULL;
}

/**
 * @brief Unlink and release every header node matching a name.
 * @param head Pointer to the header-list head; updated as nodes are removed.
 * @param key Header name (case-insensitive) to remove; all duplicates go.
 * @return Number of nodes removed.
 *
 * Ownership is handled per node: heap-owned nodes are freed, arena-owned
 * nodes are left for the arena to reclaim, and borrowed key/value buffers
 * are never freed individually.  Applications should call this instead of
 * hand-rolling unlink loops, which have repeatedly gotten that bookkeeping
 * wrong.
 */
size_t cwist_http_header_remove(cwist_http_header_node **head, const char *key) {
    if (!head || !key) return 0;
    size_t removed = 0;
    while (*head) {
        cwist_http_header_node *node = *head;
        if (node->key && node->key->data && strcasecmp(node->key->data, key) == 0) {
            *head = node->next;
            cwist_sstring_destroy(node->key);
            cwist_sstring_destroy(node->value);
            if (!node->arena_owned) cwist_free(node);
            removed++;
        } else {
            head = &node->next;
        }
    }
    return removed;
}

/**
 * @brief Add default security headers to an HTTP response if not already present.
 *
 * Safe to call for both HTTP and HTTPS responses.  HSTS is intentionally
 * omitted here because RFC 6797 section 7.2 forbids sending it over plain HTTP;
 * browsers ignore it on non-TLS connections anyway.  Use
 * cwist_http_response_add_hsts() from your HTTPS handler to add it there.
 *
 * @param res Response object to populate.
 */
void cwist_http_response_add_security_headers(cwist_http_response *res) {
    if (!res) return;
    cwist_arena_t *arena = (cwist_arena_t *)res->arena;

    /* All key/value pairs are compile-time constants: borrow them instead of
     * heap-copying, so a default response performs zero heap allocations for
     * its security headers (arena carve only). */
    if (!cwist_http_header_get(res->headers, "X-Frame-Options")) {
        cwist_http_header_add_static(&res->headers, arena, "X-Frame-Options", "DENY");
    }
    if (!cwist_http_header_get(res->headers, "X-Content-Type-Options")) {
        cwist_http_header_add_static(&res->headers, arena, "X-Content-Type-Options", "nosniff");
    }
    if (!cwist_http_header_get(res->headers, "Referrer-Policy")) {
        cwist_http_header_add_static(&res->headers, arena, "Referrer-Policy",
                                     "strict-origin-when-cross-origin");
    }
    if (!cwist_http_header_get(res->headers, "Content-Security-Policy")) {
        cwist_http_header_add_static(
            &res->headers, arena, "Content-Security-Policy",
            "default-src 'self'; "
            "script-src 'self' https://cdnjs.cloudflare.com; "
            "style-src 'self' 'unsafe-inline' https://fonts.googleapis.com https://cdn.jsdelivr.net https://cdnjs.cloudflare.com; "
            "font-src 'self' https://fonts.gstatic.com https://cdn.jsdelivr.net; "
            "img-src 'self'; "
            "connect-src 'self'; "
            "frame-ancestors 'none'; "
            "base-uri 'self'; "
            "form-action 'self'; "
            "object-src 'none';");
    }
    if (!cwist_http_header_get(res->headers, "Cross-Origin-Resource-Policy")) {
        cwist_http_header_add_static(&res->headers, arena, "Cross-Origin-Resource-Policy",
                                     "same-origin");
    }
    /* Permissions-Policy (W3C Permissions Policy Level 2) — deny access to
     * sensitive browser APIs that CWIST apps almost never need.  Callers that
     * require a specific feature can set the header before calling this
     * function; the existing-header check below will skip the default. */
    if (!cwist_http_header_get(res->headers, "Permissions-Policy")) {
        cwist_http_header_add_static(&res->headers, arena, "Permissions-Policy",
                                     "camera=(), microphone=(), geolocation=(), payment=(), "
                                     "usb=(), interest-cohort=()");
    }
    if (!cwist_http_header_get(res->headers, "Cross-Origin-Opener-Policy")) {
        cwist_http_header_add_static(&res->headers, arena, "Cross-Origin-Opener-Policy",
                                     "same-origin");
    }
}

/**
 * @brief Add Strict-Transport-Security to a TLS response (HTTPS only).
 *
 * RFC 6797 section 7.2 prohibits HSTS over plain HTTP.  Call this only from an
 * HTTPS handler, after cwist_http_response_add_security_headers().
 * No-op when the header is already present.
 *
 * @param res Response object to populate.
 */
void cwist_http_response_add_hsts(cwist_http_response *res) {
    if (!res) return;
    cwist_arena_t *arena = (cwist_arena_t *)res->arena;
    if (!cwist_http_header_get(res->headers, "Strict-Transport-Security")) {
        cwist_http_header_add_static(&res->headers, arena, "Strict-Transport-Security",
                                     "max-age=31536000; includeSubDomains");
    }
}

/**
 * @brief Destroy every node in a request or response header list.
 * @param head Head of the header linked list.
 */
void cwist_http_header_free_all(cwist_http_header_node *head) {
    cwist_http_header_node *curr = head;
    while (curr) {
        cwist_http_header_node *next = curr->next;
        cwist_sstring_destroy(curr->key);
        cwist_sstring_destroy(curr->value);
        if (!curr->arena_owned) {
            cwist_free(curr);
        }
        curr = next;
    }
}

/**
 * @brief Copy the cached RFC 7231 IMF-fixdate string for the current second.
 * @param out_buf Destination buffer; receives 29 date bytes plus NUL.
 * @return false when the host has no wall clock (time() fails, e.g. a board
 *         without an RTC); the caller then omits Date, as RFC 9110 section
 *         6.6.1 requires of servers without a clock.
 * @note Each thread caches its own (second, string) pair, so the once-per-second
 *       recompute needs no lock: at a second boundary every worker recomputes
 *       its own copy once and concurrent one-time recomputes yield the same value.
 */
static const char *cwist_get_cached_date_ptr(void) {
    static _Thread_local time_t cached_sec = (time_t)-1;
    static _Thread_local char date_str[36];

    time_t now = time(NULL);
    if (now == (time_t)-1) return NULL;
    if (now != cached_sec) {
        struct tm gmt;
#if defined(_WIN32)
        gmtime_s(&gmt, &now);
#else
        gmtime_r(&now, &gmt);
#endif
        cwist_http_format_tm(&gmt, date_str, sizeof(date_str));
        cached_sec = now;
    }
    return date_str;
}

static inline bool cwist_copy_cached_date_header(char *dst) {
    const char *cached = cwist_get_cached_date_ptr();
    if (!cached) return false;
    memcpy(dst, cached, 29);
    return true;
}

bool cwist_get_cached_date_header(char out_buf[36]) {
    const char *cached = cwist_get_cached_date_ptr();
    if (!cached) return false;
    memcpy(out_buf, cached, 30);
    out_buf[29] = '\0';
    return true;
}

/* --- Request Lifecycle --- */

/**
 * @brief Allocate and initialize a default HTTP request object.
 * @return Newly allocated request, or NULL on allocation failure.
 */
cwist_http_request *cwist_http_request_create(void) {
    cwist_arena_t *arena = cwist_arena_create(0);
    cwist_http_request *req =
        (cwist_http_request *)cwist_http_struct_alloc(arena, sizeof(cwist_http_request));
    if (!req) {
        cwist_arena_destroy(arena);
        return NULL;
    }

    req->method = CWIST_HTTP_GET; // Default
    req->path = cwist_http_sstring_create(arena);
    req->query = cwist_http_sstring_create(arena);
    req->query_params = NULL;
    req->path_params = NULL;
    req->version = cwist_http_sstring_create(arena);
    req->headers = NULL;
    req->trailers = NULL;
    req->body = cwist_http_sstring_create(arena);
    req->keep_alive = true;
    req->client_fd = -1;
    req->app = NULL;
    req->db = NULL;
    req->flash = NULL;
    req->upgraded = false;
    req->content_length = 0;
    req->stream_id = 0;
    req->private_data = NULL;
    req->endpoint_opts = CWIST_ENDPOINT_DEFAULT;
    req->arena = arena;
    req->async_conn = NULL;
    req->https_conn = NULL;
    req->h2_queue = NULL;

    // Defaults (borrowed statics; parsing overwrites them via arena/heap assign)
    cwist_sstring_borrow(req->version, "HTTP/1.1", 8);
    cwist_sstring_borrow(req->path, "/", 1);

    return req;
}

/* --- Request Data Processing */

/**
 * @brief Resolve the peer IP address for a connected client socket.
 * @param fd Connected client socket descriptor.
 * @return Heap-allocated string containing the textual IP address.
 */
/**
 * @brief Format a time_t as an HTTP-date (RFC 7231).
 * @param t Unix timestamp.
 * @param buf Output buffer.
 * @param len Buffer capacity.
 */
void cwist_http_format_date(time_t t, char *buf, size_t len) {
    struct tm tm;
    gmtime_r(&t, &tm);
    cwist_http_format_tm(&tm, buf, len);
}

/** @brief Look up an English month abbreviation, ignoring case.
 * @return Month 0..11, or -1 when @p name is not a month. */
static int http_date_month(const char *name) {
    for (int i = 0; i < 12; i++)
        if (strcasecmp(name, cwist_http_month_names[i]) == 0) return i;
    return -1;
}

/** @brief Check that a parsed weekday name is one of the English names.
 * @param name Parsed name.
 * @param full true for RFC 850 full names ("Sunday"), false for "Sun".
 * @return true when @p name is a valid weekday name. */
static bool http_date_weekday(const char *name, bool full) {
    static const char *const full_names[] = {"Sunday",   "Monday", "Tuesday", "Wednesday",
                                             "Thursday", "Friday", "Saturday"};
    for (int i = 0; i < 7; i++)
        if (strcasecmp(name, full ? full_names[i] : cwist_http_day_names[i]) == 0) return true;
    return false;
}

/**
 * @brief Parse an HTTP-date string into a time_t.
 *
 * Accepts the three forms of RFC 9110 section 5.6.7 with English names,
 * independent of the process locale: IMF-fixdate
 * ("Sun, 06 Nov 1994 08:49:37 GMT"), RFC 850 ("Sunday, 06-Nov-94 08:49:37
 * GMT"), and asctime ("Sun Nov  6 08:49:37 1994").
 *
 * @param str HTTP-date string.
 * @return Parsed timestamp, or (time_t)-1 on failure.
 */
static inline bool http_parse_2digits(const char *p, int *out) {
    unsigned int d0 = (unsigned int)(unsigned char)p[0] - (unsigned int)'0';
    unsigned int d1 = (unsigned int)(unsigned char)p[1] - (unsigned int)'0';
    if (d0 > 9u || d1 > 9u) return false;
    *out = (int)(d0 * 10u + d1);
    return true;
}

static inline bool http_parse_4digits(const char *p, int *out) {
    unsigned int d0 = (unsigned int)(unsigned char)p[0] - (unsigned int)'0';
    unsigned int d1 = (unsigned int)(unsigned char)p[1] - (unsigned int)'0';
    unsigned int d2 = (unsigned int)(unsigned char)p[2] - (unsigned int)'0';
    unsigned int d3 = (unsigned int)(unsigned char)p[3] - (unsigned int)'0';
    if (d0 > 9u || d1 > 9u || d2 > 9u || d3 > 9u) return false;
    *out = (int)(d0 * 1000u + d1 * 100u + d2 * 10u + d3);
    return true;
}

static inline bool http_date_weekday3_exact(const char *p) {
    switch (p[0]) {
        case 'S': return (p[1] == 'u' && p[2] == 'n') || (p[1] == 'a' && p[2] == 't');
        case 'M': return p[1] == 'o' && p[2] == 'n';
        case 'T': return (p[1] == 'u' && p[2] == 'e') || (p[1] == 'h' && p[2] == 'u');
        case 'W': return p[1] == 'e' && p[2] == 'd';
        case 'F': return p[1] == 'r' && p[2] == 'i';
        default: return false;
    }
}

static inline int http_date_month3_exact(const char *p) {
    switch (p[0]) {
        case 'J':
            if (p[1] == 'a' && p[2] == 'n') return 0;
            if (p[1] == 'u' && p[2] == 'n') return 5;
            if (p[1] == 'u' && p[2] == 'l') return 6;
            return -1;
        case 'F': return (p[1] == 'e' && p[2] == 'b') ? 1 : -1;
        case 'M':
            if (p[1] == 'a' && p[2] == 'r') return 2;
            if (p[1] == 'a' && p[2] == 'y') return 4;
            return -1;
        case 'A':
            if (p[1] == 'p' && p[2] == 'r') return 3;
            if (p[1] == 'u' && p[2] == 'g') return 7;
            return -1;
        case 'S': return (p[1] == 'e' && p[2] == 'p') ? 8 : -1;
        case 'O': return (p[1] == 'c' && p[2] == 't') ? 9 : -1;
        case 'N': return (p[1] == 'o' && p[2] == 'v') ? 10 : -1;
        case 'D': return (p[1] == 'e' && p[2] == 'c') ? 11 : -1;
        default: return -1;
    }
}

time_t cwist_http_parse_date(const char *str) {
    if (!str) return (time_t)-1;
    int day = 0, year = 0, hh = 0, mm = 0, ss = 0, month = -1;
    bool parsed = false;
    /* Fast path: fixed-width 29-byte IMF-fixdate ("Sun, 06 Nov 1994 08:49:37 GMT"). */
    if (strnlen(str, 30) == 29 &&
        str[3] == ',' && str[4] == ' ' && str[7] == ' ' && str[11] == ' ' &&
        str[16] == ' ' && str[19] == ':' && str[22] == ':' && str[25] == ' ' &&
        str[26] == 'G' && str[27] == 'M' && str[28] == 'T' &&
        http_date_weekday3_exact(str) &&
        http_parse_2digits(str + 5, &day) &&
        http_parse_4digits(str + 12, &year) &&
        http_parse_2digits(str + 17, &hh) &&
        http_parse_2digits(str + 20, &mm) &&
        http_parse_2digits(str + 23, &ss)) {
        month = http_date_month3_exact(str + 8);
        if (month >= 0) parsed = true;
    }
    if (!parsed) {
        char wday[12], mon[4], zone[4];
        int used = -1;
        if (sscanf(str, "%11[A-Za-z], %2d %3[A-Za-z] %4d %2d:%2d:%2d %3[A-Z]%n", wday, &day, mon,
                   &year, &hh, &mm, &ss, zone, &used) == 8 &&
            str[used] == '\0' && strcmp(zone, "GMT") == 0 && http_date_weekday(wday, false)) {
            /* IMF-fixdate */
        } else if (used = -1, sscanf(str, "%11[A-Za-z], %2d-%3[A-Za-z]-%2d %2d:%2d:%2d %3[A-Z]%n",
                                     wday, &day, mon, &year, &hh, &mm, &ss, zone, &used) == 8 &&
                                  str[used] == '\0' && strcmp(zone, "GMT") == 0 &&
                                  http_date_weekday(wday, true)) {
            /* RFC 850: two-digit year; RFC 9110 reads years more than 50 years
             * ahead as the past, which with a 1970 epoch means < 70 is 20xx. */
            year += year < 70 ? 2000 : 1900;
        } else if (used = -1, sscanf(str, "%3[A-Za-z] %3[A-Za-z] %2d %2d:%2d:%2d %4d%n", wday, mon,
                                     &day, &hh, &mm, &ss, &year, &used) == 7 &&
                                  str[used] == '\0' && http_date_weekday(wday, false)) {
            /* asctime */
        } else {
            return (time_t)-1;
        }
        month = http_date_month(mon);
    }
    if (month < 0 || day < 1 || day > 31 || year < 1970 || hh > 23 || mm > 59 || ss > 60 ||
        hh < 0 || mm < 0 || ss < 0)
        return (time_t)-1;
    /* timegm() normalizes impossible dates ("31 Feb" becomes 3 March), so
     * check the day against the month first (#966). */
    static const int month_days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    if (day > month_days[month] + (month == 1 && leap ? 1 : 0)) return (time_t)-1;
    struct tm tm = {0};
    tm.tm_year = year - 1900;
    tm.tm_mon = month;
    tm.tm_mday = day;
    tm.tm_hour = hh;
    tm.tm_min = mm;
    tm.tm_sec = ss;
    return timegm(&tm);
}

cwist_sstring *cwist_http_client_ip_from_sockaddr(const struct sockaddr *addr) {
#ifndef CWIST_PLATFORM_NO_SOCKETS
    if (!addr) return NULL;
    char ip[INET6_ADDRSTRLEN];
    int family = addr->sa_family;
    const void *src = NULL;
    if (family == AF_INET) {
        src = &((const struct sockaddr_in *)addr)->sin_addr;
    } else if (family == AF_INET6) {
        const struct in6_addr *v6 = &((const struct sockaddr_in6 *)addr)->sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(v6)) {
            family = AF_INET;
            src = (const unsigned char *)v6 + 12;
        } else {
            src = v6;
        }
    } else {
        return NULL;
    }
    if (!inet_ntop(family, src, ip, sizeof(ip))) return NULL;
    cwist_sstring *s = cwist_sstring_create();
    if (s) cwist_sstring_assign(s, ip);
    return s;
#else
    (void)addr;
    return NULL;
#endif
}

cwist_sstring *cwist_get_client_ip_from_fd(int fd) {
#ifndef CWIST_PLATFORM_NO_SOCKETS
    if (fd >= 0) {
        struct sockaddr_storage addr;
        socklen_t len = sizeof(addr);
        if (getpeername(fd, (struct sockaddr *)&addr, &len) == 0)
            return cwist_http_client_ip_from_sockaddr((const struct sockaddr *)&addr);
    }
#else
    (void)fd;
#endif
    return NULL;
}

cwist_sstring *cwist_http_request_client_ip(const cwist_http_request *req) {
    if (!req) return NULL;
#ifdef CWIST_HTTP3
    if (req->version && req->version->data && strcmp(req->version->data, "HTTP/3") == 0)
        return cwist_http3_request_client_ip(req);
#endif
    return cwist_get_client_ip_from_fd(req->client_fd);
}

/**
 * @brief Destroy a parsed HTTP request and all nested allocations it owns.
 * @param req Request object to destroy.
 */
void cwist_http_request_destroy(cwist_http_request *req) {
    if (req) {
        cwist_arena_t *arena = (cwist_arena_t *)req->arena;
        cwist_sstring_destroy(req->path);
        cwist_sstring_destroy(req->query);
        cwist_query_map_destroy(req->query_params);
        cwist_query_map_destroy(req->path_params);
        cwist_sstring_destroy(req->version);
        cwist_sstring_destroy(req->body);
        cwist_query_map_destroy(req->flash);
        cwist_session_destroy(req->session);
        cwist_free(req->csrf_token);
        cwist_http_header_free_all(req->headers);
        cwist_http_header_free_all(req->trailers);
        if (!arena || !cwist_arena_owns(arena, req)) {
            cwist_free(req);
        }
        /* Releases every arena-carved struct (request, sstrings, header
         * nodes) in one shot; heap-owned buffers were freed above. */
        cwist_arena_destroy(arena);
    }
}

/* --- Response Lifecycle --- */

/**
 * @brief Release any file-stream state attached to a response.
 * @param res Response object whose streaming fields should be reset.
 */
static void cwist_http_response_release_file_stream(cwist_http_response *res) {
    if (!res || !res->use_file_stream) return;
    if (res->file_stream_auto_close && res->file_stream_fd >= 0) {
        close(res->file_stream_fd);
    }
    res->use_file_stream = false;
    res->file_stream_fd = -1;
    res->file_stream_len = 0;
    res->file_stream_offset = 0;
    res->file_stream_auto_close = false;
}

/**
 * @brief Release any zero-copy pointer-body cleanup hook attached to a response.
 * @param res Response object whose pointer-body state should be reset.
 */
static void cwist_http_response_release_ptr_body(cwist_http_response *res) {
    if (!res || !res->is_ptr_body) return;
    if (res->ptr_body_cleanup && res->ptr_body) {
        res->ptr_body_cleanup(res->ptr_body, res->ptr_body_len, res->ptr_body_cleanup_ctx);
    }
    res->is_ptr_body = false;
    res->ptr_body = NULL;
    res->ptr_body_len = 0;
    res->ptr_body_cleanup = NULL;
    res->ptr_body_cleanup_ctx = NULL;
}

/**
 * @brief Allocate and initialize a default HTTP response object.
 * @return Newly allocated response, or NULL on allocation failure.
 */
/**
 * @brief Shared allocator for cwist_http_response_create{,_in_arena}.
 * @param arena Arena to carve from (NULL allocates from the heap).
 * @param arena_borrowed true when the arena is owned by the caller.
 * @return Newly initialized response, or NULL on allocation failure.
 */
static cwist_http_response *cwist_http_response_create_impl(cwist_arena_t *arena,
                                                            bool arena_borrowed) {
    cwist_http_response *res =
        (cwist_http_response *)cwist_http_struct_alloc(arena, sizeof(cwist_http_response));
    if (!res) return NULL;

    res->version = cwist_http_sstring_create(arena);
    res->status_code = CWIST_HTTP_OK;
    res->status_text = cwist_http_sstring_create(arena);
    res->headers = NULL;
    res->body = cwist_http_sstring_create(arena);
    res->endpoint_opts = CWIST_ENDPOINT_DEFAULT;
    res->keep_alive = true;
    res->is_ptr_body = false;
    res->ptr_body = NULL;
    res->ptr_body_len = 0;
    res->ptr_body_cleanup = NULL;
    res->ptr_body_cleanup_ctx = NULL;
    res->use_file_stream = false;
    res->file_stream_fd = -1;
    res->file_stream_len = 0;
    res->file_stream_offset = 0;
    res->file_stream_auto_close = false;
    res->stream_mode = false;
    res->stream_ended = false;
    res->stream_failed = false;
    res->stream_buf = cwist_http_sstring_create(arena);
    res->stream_flushed = 0;
    res->stream_sink = NULL;
    res->stream_sink_ctx = NULL;
    res->stream_head_sent = false;
    res->arena = arena;
    res->arena_borrowed = arena_borrowed;

    // Defaults (borrowed statics; handlers may overwrite via regular assign)
    cwist_sstring_borrow(res->version, "HTTP/1.1", 8);
    cwist_sstring_borrow(res->status_text, "OK", 2);

    return res;
}

/**
 * @brief Allocate a response backed by its own arena.
 * @return Newly allocated response, or NULL on failure.
 */
cwist_http_response *cwist_http_response_create(void) {
    cwist_arena_t *arena = cwist_arena_create(0);
    cwist_http_response *res = cwist_http_response_create_impl(arena, false);
    if (!res) {
        cwist_arena_destroy(arena);
        return NULL;
    }
    return res;
}

/**
 * @brief Allocate a response carved from a caller-owned arena.
 * @param arena Arena to allocate from; NULL falls back to
 *        cwist_http_response_create().
 */
cwist_http_response *cwist_http_response_create_in_arena(void *arena) {
    if (!arena) return cwist_http_response_create();
    return cwist_http_response_create_impl((cwist_arena_t *)arena, true);
}

/**
 * @brief Destroy an HTTP response and release any attached body resources.
 * @param res Response object to destroy.
 */
void cwist_http_response_destroy(cwist_http_response *res) {
    if (res) {
        cwist_async_forget_response(res);
        cwist_arena_t *arena = (cwist_arena_t *)res->arena;
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        cwist_sstring_destroy(res->version);
        cwist_sstring_destroy(res->status_text);
        cwist_sstring_destroy(res->body);
        cwist_sstring_destroy(res->stream_buf);
        cwist_http_header_free_all(res->headers);
        cwist_free(res->alt_svc);
        /* Snapshot before the possible free: when the arena was full the
         * struct fell back to the heap, so res may be freed below and any
         * later field read is a use-after-free. */
        bool borrowed = res->arena_borrowed;
        if (!arena || !cwist_arena_owns(arena, res)) {
            cwist_free(res);
        }
        if (!borrowed) {
            cwist_arena_destroy(arena);
        }
    }
}

/**
 * @brief Attach an unmanaged zero-copy body pointer to a response.
 * @param res Response object to modify.
 * @param ptr External body pointer.
 * @param len Length of the external body in bytes.
 */
void cwist_http_response_set_body_ptr(cwist_http_response *res, const void *ptr, size_t len) {
    cwist_http_response_set_body_ptr_managed(res, ptr, len, NULL, NULL);
}

/**
 * @brief Attach a managed zero-copy body pointer and optional cleanup hook to a response.
 * @param res Response object to modify.
 * @param ptr External body pointer.
 * @param len Length of the external body in bytes.
 * @param cleanup Optional cleanup callback for the body pointer.
 * @param ctx Opaque context forwarded to the cleanup callback.
 */
void cwist_http_response_set_body_ptr_managed(cwist_http_response *res, const void *ptr, size_t len,
                                              cwist_http_body_cleanup_fn cleanup, void *ctx) {
    if (!res || (!ptr && len > 0)) return;
    cwist_http_response_release_file_stream(res);
    cwist_http_response_release_ptr_body(res);
    res->is_ptr_body = true;
    res->ptr_body = ptr;
    res->ptr_body_len = len;
    res->ptr_body_cleanup = cleanup;
    res->ptr_body_cleanup_ctx = ctx;
}

/* --- Field accessors (stable ABI surface for language bindings) --- */

static const char *http_sstring_view(const cwist_sstring *str, size_t *out_len) {
    if (!str || !str->data) {
        if (out_len) *out_len = 0;
        return NULL;
    }
    if (out_len) *out_len = str->size;
    return str->data;
}

cwist_http_method_t cwist_http_request_method(const cwist_http_request *req) {
    return req ? req->method : CWIST_HTTP_UNKNOWN;
}

const char *cwist_http_request_path(const cwist_http_request *req, size_t *out_len) {
    return http_sstring_view(req ? req->path : NULL, out_len);
}

const char *cwist_http_request_query(const cwist_http_request *req, size_t *out_len) {
    const char *q = http_sstring_view(req ? req->query : NULL, out_len);
    if (q && q[0] == '\0') q = NULL;
    return q;
}

const char *cwist_http_request_version(const cwist_http_request *req, size_t *out_len) {
    return http_sstring_view(req ? req->version : NULL, out_len);
}

const char *cwist_http_request_body(const cwist_http_request *req, size_t *out_len) {
    const char *b = http_sstring_view(req ? req->body : NULL, out_len);
    if (!b && req && req->body) b = "";
    return b;
}

const char *cwist_http_request_header(const cwist_http_request *req, const char *name) {
    if (!req || !name) return NULL;
    return cwist_http_header_get(req->headers, name);
}

size_t cwist_http_request_foreach_header(const cwist_http_request *req,
                                         cwist_http_header_visit_fn fn, void *ctx) {
    if (!req || !fn) return 0;
    size_t n = 0;
    for (const cwist_http_header_node *h = req->headers; h; h = h->next) {
        if (!h->key || !h->key->data) continue;
        const char *v = (h->value && h->value->data) ? h->value->data : "";
        size_t vlen = (h->value && h->value->data) ? h->value->size : 0;
        n++;
        if (fn(ctx, h->key->data, h->key->size, v, vlen) != 0) break;
    }
    return n;
}

const char *cwist_http_request_query_param(const cwist_http_request *req, const char *name) {
    if (!req || !name || !req->query_params) return NULL;
    return cwist_query_map_get(req->query_params, name);
}

const char *cwist_http_request_path_param(const cwist_http_request *req, const char *name) {
    if (!req || !name || !req->path_params) return NULL;
    return cwist_query_map_get(req->path_params, name);
}

struct cwist_app *cwist_http_request_app(const cwist_http_request *req) {
    return req ? req->app : NULL;
}

cwist_db *cwist_http_request_db(const cwist_http_request *req) {
    return req ? req->db : NULL;
}

cwist_http_status_t cwist_http_response_status(const cwist_http_response *res) {
    return res ? res->status_code : (cwist_http_status_t)0;
}

void cwist_http_response_set_status(cwist_http_response *res, cwist_http_status_t status) {
    if (res) res->status_code = status;
}

int cwist_http_response_set_body(cwist_http_response *res, const void *data, size_t len) {
    if (!res || !res->body || (!data && len > 0)) return -1;
    /* Copy first: data may point into the current (zero-copy) body. */
    cwist_error_t err = cwist_sstring_assign_len(res->body, data ? (const char *)data : "", len);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    if (!ok) return -1;
    cwist_http_response_release_file_stream(res);
    cwist_http_response_release_ptr_body(res);
    return 0;
}

const void *cwist_http_response_body(const cwist_http_response *res, size_t *out_len) {
    if (res && res->is_ptr_body) {
        if (out_len) *out_len = res->ptr_body_len;
        return res->ptr_body ? res->ptr_body : "";
    }
    return http_sstring_view(res ? res->body : NULL, out_len);
}

const char *cwist_http_response_header(const cwist_http_response *res, const char *name) {
    if (!res || !name) return NULL;
    return cwist_http_header_get(res->headers, name);
}

/**
 * @brief Set the Alt-Svc header value for HTTP/3 upgrade advertisement.
 * @param res Response object to modify.
 * @param alt_svc Alt-Svc header value (e.g., `h3=":443"; ma=86400`).
 *        Pass NULL to clear any previously set value.
 */
void cwist_http_response_set_alt_svc(cwist_http_response *res, const char *alt_svc) {
    if (!res || !cwist_http_alt_svc_is_safe(alt_svc)) return;
    if (res->alt_svc) {
        cwist_free(res->alt_svc);
        res->alt_svc = NULL;
    }
    if (alt_svc) {
        res->alt_svc = cwist_strdup(alt_svc);
    }
}

// ... (request parsing omitted) ...

/**
 * @brief Detect whether a header list already defines Content-Length.
 * @param headers Header linked list to scan.
 * @return 1 when a Content-Length header is present, otherwise 0.
 */
int headers_have_content_length(cwist_http_header_node *headers) {
    cwist_http_header_node *curr = headers;
    while (curr) {
        if (curr->key && curr->key->data && strcasecmp(curr->key->data, "Content-Length") == 0) {
            return 1;
        }
        curr = curr->next;
    }
    return 0;
}

/**
 * @brief Serialize the HTTP status line and headers into a caller-provided buffer.
 * @param res Response object to serialize.
 * @param buf Destination buffer for the header block.
 * @param buf_size Total capacity of @p buf in bytes.
 * @return Number of bytes written, or 0 when the complete block does not fit.
 */
/**
 * @brief Whether a status code may end an HTTP/1 exchange.
 *
 * RFC 9112 section 4 requires a three-digit status-code and RFC 9110 section
 * 15 keeps 1xx informational. 101 is accepted only for a protocol upgrade.
 */
static bool http1_final_status_valid(const cwist_http_response *res) {
    if (res->status_code >= 200 && res->status_code <= 999) return true;
    return res->status_code == CWIST_HTTP_SWITCHING_PROTOCOLS &&
           cwist_http_header_get(res->headers, "Upgrade") != NULL;
}

static size_t serialize_headers(cwist_http_response *res, char *buf, size_t buf_size) {
    /* The same final-status policy as HTTP/2 and HTTP/3. */
    bool status_coerced = false;
    if (!http1_final_status_valid(res)) {
        CWIST_LOG_WARN("[HTTP/1] invalid final status %d; coercing to 500", res->status_code);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        status_coerced = true;
    }
    /* HTTP/1.0 peers keep HTTP/1.0 framing (no chunked coding), but the
     * status-line names the highest version CWIST implements (RFC 9112
     * section 2.5). */
    const bool http10 = res->version && res->version->data && res->version->size == 8 &&
                        memcmp(res->version->data, "HTTP/1.0", 8) == 0;
    const bool bodyless = CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code);
    size_t body_len = 0;
    if (!bodyless) {
        if (res->use_file_stream) {
            body_len = res->file_stream_len;
        } else if (res->is_ptr_body) {
            body_len = res->ptr_body_len;
        } else if (res->body) {
            body_len = res->body->size;
        }
    }

    /* Fast path for default HTTP/1.1 200 OK responses and responses whose
     * only custom header is a common Content-Type. Streamed responses take
     * the general path: chunked mode needs Transfer-Encoding. */
    if (res->status_code == 200 && !res->alt_svc && !res->stream_mode && !http10 &&
        buf_size >= 160) {
        static const char status_prefix[] = "HTTP/1.1 200 OK\r\nContent-Length: ";
        static const char text_prefix[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: ";
        static const char json_prefix[] =
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ";
        const char *prefix = res->headers ? NULL : status_prefix;
        size_t prefix_len = sizeof(status_prefix) - 1;
        if (res->headers && !res->headers->next && res->headers->key && res->headers->value &&
            res->headers->key->size == 12 &&
            http_ascii_ieq_len(res->headers->key->data, "content-type", 12)) {
            const cwist_sstring *value = res->headers->value;
            if (value->size == 10 && memcmp(value->data, "text/plain", 10) == 0) {
                prefix = text_prefix;
                prefix_len = sizeof(text_prefix) - 1;
            } else if (value->size == 16 && memcmp(value->data, "application/json", 16) == 0) {
                prefix = json_prefix;
                prefix_len = sizeof(json_prefix) - 1;
            }
        }
        if (!prefix) goto general_headers;
        memcpy(buf, prefix, prefix_len);
        size_t offset = prefix_len;

        /* Fast integer to ascii without snprintf overhead */
        char num_buf[20];
        size_t num_len = 0;
        char *p = http_format_u64_dec((uint64_t)body_len, num_buf, &num_len);
        memcpy(buf + offset, p, num_len);
        offset += num_len;

        if (cwist_copy_cached_date_header(buf + offset + 8)) {
            memcpy(buf + offset, "\r\nDate: ", 8);
            offset += 37;
        }

        if (res->keep_alive) {
            static const char conn_ka[] = "\r\nConnection: keep-alive\r\n\r\n";
            memcpy(buf + offset, conn_ka, sizeof(conn_ka) - 1);
            offset += sizeof(conn_ka) - 1;
        } else {
            static const char conn_cl[] = "\r\nConnection: close\r\n\r\n";
            memcpy(buf + offset, conn_cl, sizeof(conn_cl) - 1);
            offset += sizeof(conn_cl) - 1;
        }
        return offset;
    }

general_headers:
    size_t offset = 0;

    // Status Line
    const char *status_txt =
        (res->status_text && res->status_text->data) ? res->status_text->data : NULL;
    /* Default status_text is the borrowed "OK"; when a handler only changed
     * the numeric code, emit the standard reason phrase for that code. */
    if (!status_txt || status_coerced ||
        (res->status_code != CWIST_HTTP_OK && strcmp(status_txt, "OK") == 0)) {
        const char *reason = cwist_http_status_reason(res->status_code);
        if (reason) status_txt = reason;
    }
    if (!status_txt) status_txt = "OK";
    /* Hand-rolled status line (version SP code SP reason CRLF): snprintf
     * here showed up hot because every non-fast-path response pays it. */
    {
        const char *version =
            (res->version && res->version->data && !http10) ? res->version->data : "HTTP/1.1";
        const size_t vlen = strlen(version);
        const size_t rlen = strlen(status_txt);
        char code_buf[20];
        size_t code_len = 0;
        char *cp = http_format_u64_dec((uint64_t)(unsigned int)res->status_code, code_buf,
                                       &code_len);
        if (offset + vlen + 1 + code_len + 1 + rlen + 2 > buf_size) return 0;
        memcpy(buf + offset, version, vlen);
        offset += vlen;
        buf[offset++] = ' ';
        memcpy(buf + offset, cp, code_len);
        offset += code_len;
        buf[offset++] = ' ';
        memcpy(buf + offset, status_txt, rlen);
        offset += rlen;
        buf[offset++] = '\r';
        buf[offset++] = '\n';
    }

    // Headers: memcpy with known sstring lengths (no snprintf/strlen overhead),
    // detecting Date/Content-Length/Connection in the same single pass with a
    // length + first-byte filter before falling back to strcasecmp.
    // RFC 9112 sections 6.1 & 6.3: never emit Transfer-Encoding for HTTP/1.0,
    // never emit both Transfer-Encoding and Content-Length, and always suppress
    // Content-Length on streamed responses (whose wire framing is chunked on
    // HTTP/1.1 or close-delimited on HTTP/1.0).
    bool list_has_te = false;
    if (!bodyless && !http10 && !res->stream_mode) {
        for (cwist_http_header_node *h = res->headers; h; h = h->next) {
            if (h->key && h->key->data && h->value && h->value->data && h->key->size == 17 &&
                (h->key->data[0] == 'T' || h->key->data[0] == 't') &&
                http_ascii_ieq_len(h->key->data, "transfer-encoding", 17) &&
                cwist_http_header_value_is_safe_len(h->value->data, h->value->size)) {
                list_has_te = true;
                break;
            }
        }
    }
    bool have_date = false, have_clen = false, have_conn = false, have_te = false;
    cwist_http_header_node *curr = res->headers;
    while (curr) {
        if (curr->key->data && curr->value->data) {
            size_t klen = curr->key->size;
            size_t vlen = curr->value->size;
            if (!cwist_http_header_name_is_safe_len(curr->key->data, klen) ||
                !cwist_http_header_value_is_safe_len(curr->value->data, vlen)) {
                curr = curr->next;
                continue;
            }
            char k0 = curr->key->data[0];
            bool is_cl = klen == 14 && (k0 == 'C' || k0 == 'c') &&
                         http_ascii_ieq_len(curr->key->data, "content-length", 14);
            bool is_te = klen == 17 && (k0 == 'T' || k0 == 't') &&
                         http_ascii_ieq_len(curr->key->data, "transfer-encoding", 17);
            bool suppress_cl = is_cl && ((bodyless && res->status_code != 304) ||
                                         (!bodyless && (res->stream_mode || list_has_te)));
            bool suppress_te = is_te && (bodyless || http10);
            if (suppress_cl || suppress_te) {
                curr = curr->next;
                continue;
            }
            if (offset + klen + 2 + vlen + 2 > buf_size) return 0;
            memcpy(buf + offset, curr->key->data, klen);
            buf[offset + klen] = ':';
            buf[offset + klen + 1] = ' ';
            memcpy(buf + offset + klen + 2, curr->value->data, vlen);
            buf[offset + klen + 2 + vlen] = '\r';
            buf[offset + klen + 2 + vlen + 1] = '\n';
            offset += klen + vlen + 4;
            if (klen == 4 && (k0 == 'D' || k0 == 'd')) {
                if (http_ascii_ieq_len(curr->key->data, "date", 4)) have_date = true;
            } else if (is_cl) {
                have_clen = true;
            } else if (klen == 10 && (k0 == 'C' || k0 == 'c')) {
                if (http_ascii_ieq_len(curr->key->data, "connection", 10)) have_conn = true;
            } else if (is_te) {
                have_te = true;
            }
        }
        curr = curr->next;
    }

    if (!have_date) {
        if (offset + 37 <= buf_size) {
            if (cwist_copy_cached_date_header(buf + offset + 6)) {
                memcpy(buf + offset, "Date: ", 6);
                buf[offset + 35] = '\r';
                buf[offset + 36] = '\n';
                offset += 37;
            }
        } else {
            char date_str[36];
            if (cwist_get_cached_date_header(date_str)) return 0;
        }
    }

    if (!bodyless && res->stream_mode && !http10 && !have_te) {
        static const char te_chunked[] = "Transfer-Encoding: chunked\r\n";
        if (offset + sizeof(te_chunked) - 1 > buf_size) return 0;
        memcpy(buf + offset, te_chunked, sizeof(te_chunked) - 1);
        offset += sizeof(te_chunked) - 1;
    }

    if (res->status_code == CWIST_HTTP_RESET_CONTENT) {
        /* RFC 9110 section 15.3.6: a 205 carries no content, and RFC 9112
         * section 6.3 exempts only 1xx, 204 and 304 from framing, so say
         * Content-Length: 0 or the client reads until the close. Any
         * handler-set Content-Length was dropped above. */
        static const char cl_zero[] = "Content-Length: 0\r\n";
        if (offset + sizeof(cl_zero) - 1 > buf_size) return 0;
        memcpy(buf + offset, cl_zero, sizeof(cl_zero) - 1);
        offset += sizeof(cl_zero) - 1;
    }

    if (!bodyless && !have_clen && !have_te && !res->stream_mode) {
        /* Fast integer to ascii without snprintf overhead */
        char num_buf[20];
        size_t num_len = 0;
        char *p = http_format_u64_dec((uint64_t)body_len, num_buf, &num_len);
        if (offset + 16 + num_len + 2 > buf_size) return 0;
        memcpy(buf + offset, "Content-Length: ", 16);
        memcpy(buf + offset + 16, p, num_len);
        buf[offset + 16 + num_len] = '\r';
        buf[offset + 16 + num_len + 1] = '\n';
        offset += 16 + num_len + 2;
    }

    if (!have_conn) {
        if (res->keep_alive) {
            static const char conn_ka[] = "Connection: keep-alive\r\n";
            if (offset + sizeof(conn_ka) - 1 > buf_size) return 0;
            memcpy(buf + offset, conn_ka, sizeof(conn_ka) - 1);
            offset += sizeof(conn_ka) - 1;
        } else {
            static const char conn_cl[] = "Connection: close\r\n";
            if (offset + sizeof(conn_cl) - 1 > buf_size) return 0;
            memcpy(buf + offset, conn_cl, sizeof(conn_cl) - 1);
            offset += sizeof(conn_cl) - 1;
        }
    }

    if (res->alt_svc) {
        if (!cwist_http_alt_svc_is_safe(res->alt_svc)) return 0;
        if (offset >= buf_size) return 0;
        int n = snprintf(buf + offset, buf_size - offset, "Alt-Svc: %s\r\n", res->alt_svc);
        if (n < 0 || (size_t)n >= buf_size - offset) return 0;
        offset += (size_t)n;
    }

    if (offset + 2 > buf_size) return 0;
    buf[offset++] = '\r';
    buf[offset++] = '\n';
    return offset;
}

/* Largest response header block the send paths build on the heap when it
 * does not fit the CWIST_HTTP_MAX_HEADER_SIZE stack buffer (#1585). */
#define HTTP_RESPONSE_HEADER_HEAP_MAX (256u * 1024u)

/**
 * @brief Header block that stands in for one that cannot be serialized.
 *
 * Status 500 with Content-Length: 0 and Connection: close. Clears/releases the
 * response body so a bare 500 fallback never transmits the original payload
 * after stripping Content-Type, CSP, Set-Cookie, or CORS headers (#1927).
 */
static size_t http_serialize_headers_overflow(cwist_http_response *res, char *buf,
                                              size_t buf_size) {
    cwist_http_response_release_ptr_body(res);
    cwist_http_response_release_file_stream(res);
    if (res->body) res->body->size = 0;
    if (res->stream_buf) {
        res->stream_buf->size = 0;
        res->stream_flushed = 0;
    }
    res->stream_mode = false;
    res->status_code = CWIST_HTTP_INTERNAL_ERROR;
    static const char k_500[] =
        "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    size_t len = sizeof(k_500) - 1;
    if (len > buf_size) return 0;
    memcpy(buf, k_500, len);
    res->keep_alive = false;
    return len;
}

size_t cwist_http_serialize_headers_alloc(cwist_http_response *res, char *buf, size_t buf_size,
                                          char **heap_out) {
    *heap_out = NULL;
    size_t n = serialize_headers(res, buf, buf_size);
    if (n) return n;
    /* Upper bound of the general path: status line, every header line, and
     * the Date, framing, Connection and Alt-Svc lines it may add. */
    size_t need = 512;
    if (res->status_text && res->status_text->data) need += res->status_text->size;
    if (res->alt_svc) need += strlen(res->alt_svc) + 16;
    for (cwist_http_header_node *h = res->headers; h && need <= HTTP_RESPONSE_HEADER_HEAP_MAX;
         h = h->next) {
        if (h->key && h->key->data && h->value && h->value->data)
            need += h->key->size + h->value->size + 4;
    }
    if (need <= HTTP_RESPONSE_HEADER_HEAP_MAX) {
        char *heap = cwist_alloc(need);
        if (heap) {
            n = serialize_headers(res, heap, need);
            if (n) {
                *heap_out = heap;
                return n;
            }
            cwist_free(heap);
        }
    }
    CWIST_LOG_WARN("[HTTP/1] response header block cannot be serialized; sending 500");
    return http_serialize_headers_overflow(res, buf, buf_size);
}

/**
 * @brief Serialize the status line and headers into a caller-provided buffer.
 *
 * Non-static wrapper around serialize_headers() so the TLS send path can
 * stream headers and body separately instead of materializing one blob.
 *
 * @param res Response object to serialize.
 * @param buf Destination buffer for the header block.
 * @param buf_size Total capacity of @p buf in bytes.
 * @return Number of bytes written, or 0 when the complete block does not fit.
 */
size_t cwist_http_serialize_headers(cwist_http_response *res, char *buf, size_t buf_size) {
    return serialize_headers(res, buf, buf_size);
}

#ifndef CWIST_PLATFORM_NO_SOCKETS /* socket send paths; in-memory dispatch serializes instead */
#include <sys/uio.h> // For writev and BSD sendfile

/* --- Optional TCP_CORK coalescing layer (cleartext HTTP/1.1) -------------
 * Enabled at runtime with CWIST_USE_TCP_CORK=1, no source changes needed.
 * While corked, headers + body + file bytes accumulate into full segments;
 * instead of flushing everything in one giant clump, the file path flushes
 * every CWIST_TCP_CORK_BURST bytes (default 256 KiB), which is what keeps
 * high-RTT links fed without head-of-queue clumping. TLS is unaffected
 * (records are sealed above the TCP layer, so cork buys nothing there). */
#if defined(__linux__) && defined(TCP_CORK)
#define CWIST_TCP_CORK_DEFAULT_BURST (256 * 1024)

/**
 * @brief Runtime toggle for the TCP_CORK coalescing layer (Linux only).
 * @return true when CWIST_USE_TCP_CORK is set to a positive value; always
 *         false on other platforms.
 */
bool cwist_tcp_cork_enabled(void) {
    static _Atomic int enabled = -1;
    int cached = atomic_load_explicit(&enabled, memory_order_relaxed);
    if (cached < 0) {
        const char *env = getenv("CWIST_USE_TCP_CORK");
        if (env && *env) {
            char *end = NULL;
            long v = strtol(env, &end, 10);
            cached = (end != env && *end == '\0' && v > 0) ? 1 : 0;
        } else {
            cached = 0;
        }
        atomic_store_explicit(&enabled, cached, memory_order_relaxed);
    }
    return cached == 1;
}

/**
 * @brief TCP_CORK flush burst size in bytes.
 * @return The CWIST_TCP_CORK_BURST env value (minimum 16 KiB) or the default.
 */
static size_t cwist_tcp_cork_burst(void) {
    static _Atomic size_t burst = 0;
    size_t cached = atomic_load_explicit(&burst, memory_order_relaxed);
    if (cached == 0) {
        const char *env = getenv("CWIST_TCP_CORK_BURST");
        long v = 0;
        if (env && *env) {
            char *end = NULL;
            long tmp = strtol(env, &end, 10);
            if (end != env && *end == '\0') v = tmp;
        }
        cached = (v >= 16384) ? (size_t)v : (size_t)CWIST_TCP_CORK_DEFAULT_BURST;
        atomic_store_explicit(&burst, cached, memory_order_relaxed);
    }
    return cached;
}

/**
 * @brief Set or clear TCP_CORK on a socket.
 * @return setsockopt(2) result (0 on success).
 */
static int cwist_tcp_cork_set(int fd, bool on) {
    int v = on ? 1 : 0;
    return setsockopt(fd, IPPROTO_TCP, TCP_CORK, &v, sizeof(v));
}

/** Flush pending corked bytes, then re-cork: a burst boundary. */
static void cwist_tcp_cork_flush(int fd) {
    cwist_tcp_cork_set(fd, false);
    cwist_tcp_cork_set(fd, true);
}
#else
/**
 * @brief TCP_CORK coalescing stub for platforms without TCP_CORK.
 * @return Always false.
 */
bool cwist_tcp_cork_enabled(void) {
    return false;
}
#endif

/**
 * @brief Send an entire iovec over a (possibly non-blocking) socket.
 * Handles EINTR, EAGAIN/EWOULDBLOCK with POLLOUT polling, and partial writes.
 * @return 0 on success, -1 on fatal error or timeout.
 */
static int cwist_http_sendmsg_all(int fd, struct iovec *iov, int iovcnt, int flags) {
#ifdef CWIST_WASI_SOCKETS
    /* wasi:sockets (0.2) has no sendmsg(2): coalesce the iov into a single
     * buffer and drive plain send(). Response iovs are small (headers + one
     * body segment), so the copy is cheap. */
    size_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].iov_len > SIZE_MAX - total) return -1;
        total += iov[i].iov_len;
    }
    char *buf = cwist_alloc(total ? total : 1);
    if (!buf) return -1;
    size_t off = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].iov_len > 0) {
            if (!iov[i].iov_base) {
                cwist_free(buf);
                return -1;
            }
            memcpy(buf + off, iov[i].iov_base, iov[i].iov_len);
            off += iov[i].iov_len;
        }
    }
    size_t sent = 0;
    int rc = -1;
    while (sent < total) {
        ssize_t n = send(fd, buf + sent, total - sent, flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = {.fd = fd, .events = POLLOUT};
                int pr = poll(&pfd, 1, CWIST_HTTP_TIMEOUT_MS);
                if (pr <= 0) goto wasi_done;
                if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) goto wasi_done;
                continue;
            }
            goto wasi_done;
        }
        if (n == 0) goto wasi_done;
        sent += (size_t)n;
    }
    rc = 0;
wasi_done:
    cwist_free(buf);
    return rc;
#elif !defined(CWIST_PLATFORM_NO_SOCKETS)
    /* Speculative zero-latency fast-path attempt:
     * Completes immediately for non-saturated sockets without entering poll() loops. */
    size_t fast_sent = 0;
    cwist_write_status_t fast_st =
        cwist_http_sendmsg_speculative(fd, iov, iovcnt, flags, &fast_sent);
    if (fast_st == CWIST_WRITE_DONE) {
        return 0;
    } else if (fast_st == CWIST_WRITE_ERR) {
        return -1;
    }

    struct iovec *cur = iov;
    int curcnt = iovcnt;

    /* Advance by bytes already sent in fast-path attempt */
    while (curcnt > 0 && fast_sent >= cur->iov_len) {
        fast_sent -= cur->iov_len;
        cur++;
        curcnt--;
    }
    if (curcnt > 0 && fast_sent > 0) {
        cur->iov_base = (char *)cur->iov_base + fast_sent;
        cur->iov_len -= fast_sent;
    }

    while (curcnt > 0) {
        struct msghdr msg = {0};
        msg.msg_iov = cur;
        msg.msg_iovlen = (size_t)curcnt;
        ssize_t n = sendmsg(fd, &msg, flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = {.fd = fd, .events = POLLOUT};
                int ret = poll(&pfd, 1, CWIST_HTTP_TIMEOUT_MS);
                if (ret <= 0) return -1;
                if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
                continue;
            }
            return -1;
        }
        if (n == 0) return -1;

        while (curcnt > 0 && (size_t)n >= cur->iov_len) {
            n -= (ssize_t)cur->iov_len;
            cur++;
            curcnt--;
        }
        if (curcnt > 0) {
            cur->iov_base = (char *)cur->iov_base + n;
            cur->iov_len -= (size_t)n;
        }
    }
    return 0;
#else
    /* WASI preview1 has no sockets; sending is impossible. Callers treat
     * this as a write error and tear the connection down. */
    (void)fd;
    (void)iov;
    (void)iovcnt;
    (void)flags;
    return -1;
#endif
}

/**
 * @brief Attempt an optimized file-stream send path using platform sendfile support.
 * @param client_fd Connected client socket descriptor.
 * @param res Response object configured for file streaming.
 * @return true when the file body and headers were transmitted successfully.
 */
static bool cwist_http_stream_file_fast(int client_fd, cwist_http_response *res) {
    if (!res || !res->use_file_stream || res->file_stream_fd < 0) return false;
    size_t remaining = res->file_stream_len;
    off_t offset = res->file_stream_offset;
#if defined(__linux__)
    const bool cork = cwist_tcp_cork_enabled();
    const size_t burst = cork ? cwist_tcp_cork_burst() : 0;
    size_t since_flush = 0;
#endif
    while (remaining > 0) {
#if defined(__linux__)
        /* Cap each sendfile at the remaining burst budget so flushes land on
         * moderate boundaries instead of one giant clump. */
        size_t quota = remaining;
        if (cork && burst - since_flush < quota) quota = burst - since_flush;
        ssize_t sent = sendfile(client_fd, res->file_stream_fd, &offset, quota);
        if (sent < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = {.fd = client_fd, .events = POLLOUT};
                int ret = poll(&pfd, 1, CWIST_HTTP_TIMEOUT_MS);
                if (ret <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
                continue;
            }
            return false;
        }
        if (sent == 0) break;
        remaining -= (size_t)sent;
        if (cork) {
            since_flush += (size_t)sent;
            if (since_flush >= burst && remaining > 0) {
                cwist_tcp_cork_flush(client_fd);
                since_flush = 0;
            }
        }
#else
        /* Portable read+write fallback for macOS, FreeBSD, and other platforms.
           lseek is used to handle the offset since pread avoids modifying the
           file descriptor's position across calls. */
        char buf[65536];
        size_t to_read = remaining < sizeof(buf) ? remaining : sizeof(buf);
        ssize_t n = pread(res->file_stream_fd, buf, to_read, offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) break;
        ssize_t nw = 0;
        while (nw < n) {
            ssize_t w = write(client_fd, buf + nw, (size_t)(n - nw));
            if (w < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    struct pollfd pfd = {.fd = client_fd, .events = POLLOUT};
                    int ret = poll(&pfd, 1, CWIST_HTTP_TIMEOUT_MS);
                    if (ret <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
                    continue;
                }
                return false;
            }
            nw += w;
        }
        offset += nw;
        remaining -= (size_t)nw;
#endif
    }
    res->file_stream_offset = offset;
    return remaining == 0;
}

static int cwist_http_send_all(int fd, const void *buf, size_t len, int flags) {
#if !defined(CWIST_PLATFORM_NO_SOCKETS)
    const char *p = (const char *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = {.fd = fd, .events = POLLOUT};
                int ret = poll(&pfd, 1, CWIST_HTTP_TIMEOUT_MS);
                if (ret <= 0) return -1;
                if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
                continue;
            }
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
#else
    (void)fd;
    (void)buf;
    (void)len;
    (void)flags;
    return -1;
#endif
}

/**
 * @brief Serialize and send an HTTP response to a connected client socket.
 * @param client_fd Connected client socket descriptor.
 * @param res Response object to send.
 * @return Tagged CWIST error describing success or transmission failure.
 */
cwist_error_t cwist_http_send_response(int client_fd, cwist_http_response *res) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);

    if (client_fd < 0 || !res) {
        err.error.err_i16 = -1;
        return err;
    }
    cwist_http_response_stream_finalize(res);

    // 1. Prepare Headers (on the stack; a larger block goes to the heap, #1585)
    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    char *header_heap = NULL;
    size_t header_len =
        cwist_http_serialize_headers_alloc(res, header_buf, sizeof(header_buf), &header_heap);
    if (header_len == 0) {
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        err.error.err_i16 = -1;
        return err;
    }

    const bool bodyless = CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code);
    const void *body_ptr = NULL;
    size_t body_len = 0;

    if (!bodyless) {
        cwist_http_response_body_view(res, &body_ptr, &body_len);
    }

    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif

#if defined(__linux__) && defined(TCP_CORK)
    const bool cork = cwist_tcp_cork_enabled();
    if (cork) {
        cwist_tcp_cork_set(client_fd, true);
#if defined(MSG_MORE)
        /* File body follows: let the headers merge with the first burst. */
        if (!bodyless && res->use_file_stream) flags |= MSG_MORE;
#endif
    }
#endif

    if (!header_heap && !bodyless && !res->use_file_stream && body_len > 0 && body_ptr &&
        body_len <= sizeof(header_buf) - header_len) {
        memcpy(header_buf + header_len, body_ptr, body_len);
        err.error.err_i16 =
            (cwist_http_send_all(client_fd, header_buf, header_len + body_len, flags) == 0) ? 0
                                                                                             : -1;
    } else {
        // 3. sendmsg (Scatter/Gather + Flags) - Zero Copy Send
        struct iovec iov[2];
        int iov_cnt = 1;

        iov[0].iov_base = header_heap ? header_heap : header_buf;
        iov[0].iov_len = header_len;

        if (!bodyless && !res->use_file_stream && body_len > 0 && body_ptr) {
            iov[1].iov_base = (void *)body_ptr;
            iov[1].iov_len = body_len;
            iov_cnt = 2;
        }

        if (cwist_http_sendmsg_all(client_fd, iov, iov_cnt, flags) != 0) {
            err.error.err_i16 = -1;
        } else {
            err.error.err_i16 = 0;
            if (!bodyless && res->use_file_stream) {
                if (!cwist_http_stream_file_fast(client_fd, res)) {
                    err.error.err_i16 = -1;
                }
            }
        }
    }

#if defined(__linux__) && defined(TCP_CORK)
    /* Uncorking flushes the final partial burst; runs on every outcome so a
     * failed send can never leave the socket corked. */
    if (cork) cwist_tcp_cork_set(client_fd, false);
#endif

    cwist_free(header_heap);
    cwist_http_response_release_ptr_body(res);
    cwist_http_response_release_file_stream(res);
    return err;
}

/**
 * @brief Send only the status line and headers of a response (RFC 9110 section 9.3.2
 * HEAD semantics): Content-Length reflects the would-be body, but no body
 * bytes are written. Body resources are released as in the full send path.
 */
cwist_error_t cwist_http_send_response_head(int client_fd, cwist_http_response *res) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (client_fd < 0 || !res) {
        err.error.err_i16 = -1;
        return err;
    }

    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    char *header_heap = NULL;
    size_t header_len =
        cwist_http_serialize_headers_alloc(res, header_buf, sizeof(header_buf), &header_heap);
    if (header_len == 0) {
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        err.error.err_i16 = -1;
        return err;
    }

    struct iovec iov = {.iov_base = header_heap ? header_heap : header_buf, .iov_len = header_len};
    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif

    err.error.err_i16 = (cwist_http_sendmsg_all(client_fd, &iov, 1, flags) == 0) ? 0 : -1;

    cwist_free(header_heap);
    cwist_http_response_release_ptr_body(res);
    cwist_http_response_release_file_stream(res);
    return err;
}

int cwist_http_write_raw(int client_fd, const void *buf, size_t len) {
    if (client_fd < 0) return -1;
    if (len == 0) return 0;
    if (!buf) return -1;
    struct iovec iov = {.iov_base = (void *)buf, .iov_len = len};
    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif
    return cwist_http_sendmsg_all(client_fd, &iov, 1, flags);
}

int cwist_http_write_chunk(int client_fd, const void *buf, size_t len) {
    if (client_fd < 0) return -1;
    if (len == 0) return 0;
    if (!buf) return -1;
    char hdr[24];
    size_t hlen = http_format_chunk_hdr(len, hdr);
    struct iovec iov[3] = {
        {.iov_base = hdr, .iov_len = hlen},
        {.iov_base = (void *)buf, .iov_len = len},
        {.iov_base = (void *)"\r\n", .iov_len = 2},
    };
    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif
    return cwist_http_sendmsg_all(client_fd, iov, 3, flags);
}

void cwist_http_async_finish_stream(int client_fd, cwist_reactor_t *reactor,
                                    cwist_http_async_conn_t *conn, bool keep_alive) {
    if (keep_alive && atomic_load(&g_cwist_running)) {
        cwist_http_async_rearm(client_fd, reactor, conn);
    } else {
        http_async_close(client_fd, conn);
    }
}

static cwist_error_t http_async_send_response(cwist_http_async_conn_t *conn, int client_fd,
                                              cwist_http_response *res) {
#ifndef CWIST_PLATFORM_NO_PROC
    if (conn->https_conn) {
        return cwist_https_send_response((cwist_https_connection *)conn->https_conn, res);
    }
#endif
    return cwist_http_send_response(client_fd, res);
}

static int http_async_write_raw(cwist_http_async_conn_t *conn, int client_fd, const void *data,
                                size_t len) {
#ifndef CWIST_PLATFORM_NO_PROC
    if (conn->https_conn) {
        return cwist_https_write_raw((cwist_https_connection *)conn->https_conn, data, len);
    }
#endif
    struct iovec iov = {.iov_base = (void *)data, .iov_len = len};
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
#ifdef MSG_DONTWAIT
    flags |= MSG_DONTWAIT;
#endif
    return cwist_http_sendmsg_all(client_fd, &iov, 1, flags);
}

static void http_async_prepare_response(cwist_http_async_conn_t *conn, cwist_http_response *res) {
    cwist_https_connection *https = (cwist_https_connection *)conn->https_conn;
    if (!https || !https->http3_enabled || cwist_http_header_get(res->headers, "Alt-Svc")) return;
    struct sockaddr_storage ss;
    socklen_t ss_len = sizeof(ss);
    int port = 443;
    if (getsockname(conn->fd, (struct sockaddr *)&ss, &ss_len) == 0) {
        if (ss.ss_family == AF_INET)
            port = ntohs(((struct sockaddr_in *)&ss)->sin_port);
        else if (ss.ss_family == AF_INET6)
            port = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
    }
    char alt_svc[64];
    snprintf(alt_svc, sizeof(alt_svc), "h3=\":%d\"; ma=86400", port);
    cwist_error_t err = cwist_http_header_add(&res->headers, "Alt-Svc", alt_svc);
    if (!cwist_error_is_ok(&err)) res->status_code = CWIST_HTTP_INTERNAL_ERROR;
    cwist_error_dispose(&err);
}

static cwist_write_status_t http_async_write_speculative(cwist_http_async_conn_t *conn,
                                                         struct iovec *iov, int iov_cnt, int flags,
                                                         size_t *sent) {
    if (!conn->https_conn) {
        return cwist_http_sendmsg_speculative(conn->fd, iov, iov_cnt, flags, sent);
    }

#ifndef CWIST_PLATFORM_NO_PROC
    cwist_https_connection *https = (cwist_https_connection *)conn->https_conn;
    if (!https->ssl) return CWIST_WRITE_ERR;
    if (iov_cnt > 1) {
        size_t total = 0;
        for (int i = 0; i < iov_cnt; i++) total += iov[i].iov_len;
        if (total <= 16384) {
            char compact[16384];
            size_t off = 0;
            for (int i = 0; i < iov_cnt; i++) {
                memcpy(compact + off, iov[i].iov_base, iov[i].iov_len);
                off += iov[i].iov_len;
            }
            struct iovec one = {.iov_base = compact, .iov_len = total};
            return http_async_write_speculative(conn, &one, 1, flags, sent);
        }
    }
    *sent = 0;
    for (int i = 0; i < iov_cnt; i++) {
        size_t off = 0;
        while (off < iov[i].iov_len) {
            size_t left = iov[i].iov_len - off;
            int chunk = left > 16384 ? 16384 : (int)left;
            ERR_clear_error();
            int n = SSL_write(https->ssl, (const char *)iov[i].iov_base + off, chunk);
            if (n > 0) {
                off += (size_t)n;
                *sent += (size_t)n;
                conn->tls_wait = 0;
                continue;
            }
            int ssl_err = SSL_get_error(https->ssl, n);
            if (ssl_err == SSL_ERROR_WANT_READ || ssl_err == SSL_ERROR_WANT_WRITE) {
                conn->tls_wait = ssl_err == SSL_ERROR_WANT_WRITE ? 1 : 0;
                return CWIST_WRITE_PENDING;
            }
            return CWIST_WRITE_ERR;
        }
    }
    return CWIST_WRITE_DONE;
#else
    return CWIST_WRITE_ERR;
#endif
}

/* --- Parked (POLLOUT-resumable) deferred-response writer --------------------
 * A deferred completion on the reactor path must never block the reactor
 * thread in the poll(POLLOUT) fallback of cwist_http_sendmsg_all.  When the
 * speculative sendmsg cannot drain the whole response, the unsent remainder
 * is deep-copied into an owned buffer (req/res/the arena are freed right
 * after the handoff) and parked on a one-shot write-readiness slot; each
 * POLLOUT event resumes the send, and the final event re-arms keep-alive or
 * closes exactly like the synchronous completion.  The slot payload carries
 * everything the callback needs, so no extra heap struct is required. */

typedef struct {
    int file_fd; /* sendfile source (Linux file mode). */
    off_t file_off;
    size_t file_left;
    bool close_file_fd; /* file_fd is our dup() and must be closed. */
    const char *body; /* Referenced pointer body (BODYREF mode). */
    size_t body_off;
    size_t body_left;
    cwist_http_body_cleanup_fn body_cleanup; /* Runs once at park finish. */
    void *body_cleanup_ctx;
} http_parked_write_state_t;

enum {
    HTTP_PARK_INLINE = 0, /* w.buf holds the full unsent remainder. */
    HTTP_PARK_FILE, /* w.buf holds unsent headers; state->file streams. */
    HTTP_PARK_BODYREF, /* w.buf holds unsent headers; state->body references. */
};

typedef struct {
    cwist_reactor_t *reactor;
    cwist_http_async_conn_t *conn;
    char *buf; /* Owned copy of the unsent header bytes (all modes). */
    size_t off;
    size_t len;
    http_parked_write_state_t *state; /* Heap state for FILE/BODYREF modes. */
    uint32_t deadline_sec; /* Absolute write deadline (monotonic sec). */
    uint8_t mode;
    bool keep_alive;
} http_parked_write_t;

_Static_assert(sizeof(http_parked_write_t) <= CWIST_REACTOR_PAYLOAD_SIZE,
               "parked write state must fit a reactor slot payload");

/**
 * @brief Absolute write deadline (monotonic seconds) for a parked write.
 */
static uint32_t http_parked_write_deadline(void) {
    return cwist_fast_monotonic_sec() + cwist_http_keep_alive_timeout_sec();
}

static void http_parked_write_cb(int fd, void *ctx);

/* Re-park on a fresh one-shot POLLOUT slot; the slot copies the payload and
 * ownership of buf/state moves with it. False means the caller must finish. */
/**
 * @brief Re-park a deferred write on a fresh one-shot POLLOUT slot.
 * @return false past the deadline or when the slot could not be armed; the
 *         caller must finish the write path itself.
 */
static bool http_parked_rearm(int fd, http_parked_write_t *w) {
    if (!w || !w->reactor || !w->conn) return false;
    if (cwist_fast_monotonic_sec() > w->deadline_sec) return false;
    if (cwist_full_gc_enabled()) {
        if (w->buf) cwist_gc_scope_disown(w->buf);
        if (w->state) cwist_gc_scope_disown(w->state);
    }
    /* Idle-sweep ownership while parked (#1521): reap_waiting marks the armed
     * POLLOUT slot so http_reap_sweep_cb may kick it, and the first park
     * stamps last_active. Progress refreshes last_active where the write
     * deadline is refreshed, so a reader that stops draining gets the same
     * deadline a firing POLLOUT would have enforced -- the sweep's shutdown()
     * makes POLLOUT fire, and the callback finishes with drained=false. */
    if (!__atomic_load_n(&w->conn->reap_waiting, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&w->conn->reap_waiting, true, __ATOMIC_RELEASE);
        __atomic_store_n(&w->conn->last_active_sec, cwist_fast_monotonic_sec(), __ATOMIC_RELEASE);
    }
    if (w->conn->https_conn && !w->conn->tls_wait) {
        return cwist_reactor_add(w->reactor, fd, http_parked_write_cb, w, sizeof(*w));
    }
    return cwist_reactor_add_out(w->reactor, fd, http_parked_write_cb, w, sizeof(*w));
}

/**
 * @brief Finish a parked write: release buffers and re-arm or close.
 *
 * Re-arms keep-alive only when the body drained fully and the app is still
 * running; otherwise closes the connection.
 */
static void http_parked_write_finish(int fd, http_parked_write_t *w, bool drained) {
    cwist_reactor_t *reactor = w->reactor;
    cwist_http_async_conn_t *conn = w->conn;
    if (conn) __atomic_store_n(&conn->reap_waiting, false, __ATOMIC_RELEASE);
    bool keep = w->keep_alive && drained && atomic_load(&g_cwist_running);
    cwist_free(w->buf);
    if (w->state) {
#if defined(__linux__)
        if (w->state->close_file_fd && w->state->file_fd >= 0) close(w->state->file_fd);
#endif
        if (w->state->body_cleanup && w->state->body) {
            size_t total = w->state->body_off + w->state->body_left;
            w->state->body_cleanup((void *)w->state->body, total, w->state->body_cleanup_ctx);
        }
        cwist_free(w->state);
    }
    if (keep) {
        cwist_http_async_rearm(fd, reactor, conn);
    } else {
        http_async_close(fd, conn);
    }
}

/**
 * @brief POLLOUT callback draining a parked (deferred) response write.
 *
 * Sends the buffered remainder, the sendfile body (FILE mode), or the
 * referenced pointer body (BODYREF mode); re-parks on EAGAIN until the
 * deadline. Frees the park state and re-arms or closes via
 * http_parked_write_finish().
 */
static int http_parked_drain(http_parked_write_t *w, const char *buf, size_t *off, size_t *left) {
    struct iovec iov = {.iov_base = (void *)(buf + *off), .iov_len = *left};
    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif
    size_t sent = 0;
    cwist_write_status_t st = http_async_write_speculative(w->conn, &iov, 1, flags, &sent);
    *off += sent;
    *left -= sent;
    if (sent > 0) {
        w->deadline_sec = http_parked_write_deadline();
        /* #1521: the sweep's idle clock must track parked progress too. */
        __atomic_store_n(&w->conn->last_active_sec, cwist_fast_monotonic_sec(), __ATOMIC_RELEASE);
    }
    if (st == CWIST_WRITE_PENDING) return http_parked_rearm(w->conn->fd, w) ? 0 : -1;
    return st == CWIST_WRITE_DONE ? 1 : -1;
}

static void http_parked_write_cb(int fd, void *ctx) {
    http_parked_write_t *w = (http_parked_write_t *)ctx;
    (void)fd;

    while (w->off < w->len) {
        size_t left = w->len - w->off;
        int rc = http_parked_drain(w, w->buf, &w->off, &left);
        if (rc == 0) return;
        if (rc < 0) {
            http_parked_write_finish(fd, w, false);
            return;
        }
    }
    cwist_free(w->buf);
    w->buf = NULL;

    if (w->mode == HTTP_PARK_FILE) {
#if defined(__linux__)
        http_parked_write_state_t *f = w->state;
        while (f && f->file_left > 0) {
            if (w->conn->https_conn) {
                char file_buf[16384];
                size_t want = f->file_left < sizeof(file_buf) ? f->file_left : sizeof(file_buf);
                ssize_t n = pread(f->file_fd, file_buf, want, f->file_off);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                w->buf = cwist_alloc((size_t)n);
                if (!w->buf) break;
                memcpy(w->buf, file_buf, (size_t)n);
                w->off = 0;
                w->len = (size_t)n;
                f->file_off += n;
                f->file_left -= (size_t)n;
                size_t left = (size_t)n;
                int rc = http_parked_drain(w, w->buf, &w->off, &left);
                if (rc == 0) return;
                cwist_free(w->buf);
                w->buf = NULL;
                if (rc < 0) break;
                continue;
            }
            ssize_t n = sendfile(fd, f->file_fd, &f->file_off, f->file_left);
            if (n > 0) {
                f->file_left -= (size_t)n;
                w->deadline_sec = http_parked_write_deadline();
                __atomic_store_n(&w->conn->last_active_sec, cwist_fast_monotonic_sec(),
                                 __ATOMIC_RELEASE);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && http_parked_rearm(fd, w)) {
                return;
            }
            break;
        }
        http_parked_write_finish(fd, w, f && f->file_left == 0);
#else
        http_parked_write_finish(fd, w, false);
#endif
        return;
    }

    if (w->mode == HTTP_PARK_BODYREF) {
        http_parked_write_state_t *s = w->state;
        while (s && s->body_left > 0) {
            int rc = http_parked_drain(w, s->body, &s->body_off, &s->body_left);
            if (rc == 0) return;
            if (rc < 0) break;
        }
        http_parked_write_finish(fd, w, s && s->body_left == 0);
        return;
    }

    http_parked_write_finish(fd, w, true);
}

/**
 * @brief Park a response whose body must not be deep-copied: a file stream
 * (FILE mode; body not resident in memory) or a pointer body (BODYREF mode;
 * often multi-MiB). The unsent header remainder is copied into the payload
 * and the body streams from heap state on resume.
 *
 * On success, BODYREF mode transfers pointer-body ownership (including the
 * cleanup hook) to the park state; the caller's release calls become no-ops.
 * On failure nothing is parked and body ownership stays with the caller so
 * fallback deep-copy paths can still read and release the body once (#1927).
 *
 * @return true when parked (conn handed to the reactor slot), false when
 *         nothing was parked and the caller must finish another way.
 */
static bool http_park_streamed_body(int client_fd, cwist_reactor_t *reactor,
                                    cwist_http_async_conn_t *conn, cwist_http_response *res,
                                    const char *header_buf, size_t header_len, size_t header_sent,
                                    const void *body_ptr, size_t body_len, bool keep_alive,
                                    bool file_mode) {
    http_parked_write_state_t *st = cwist_alloc(sizeof(*st));
    if (!st) return false;
    memset(st, 0, sizeof(*st));
    if (file_mode) {
#if defined(__linux__)
        st->file_fd = res->file_stream_fd;
        st->file_off = res->file_stream_offset;
        st->file_left = res->file_stream_len;
        if (res->file_stream_auto_close) {
            int dupfd = dup(res->file_stream_fd);
            if (dupfd < 0) {
                cwist_free(st);
                return false;
            }
            st->file_fd = dupfd;
            st->close_file_fd = true;
        }
#else
        cwist_free(st);
        return false;
#endif
    } else {
        size_t body_sent = header_sent > header_len ? header_sent - header_len : 0;
        if (body_sent > body_len) body_sent = body_len;
        st->body = (const char *)body_ptr;
        st->body_off = body_sent;
        st->body_left = body_len - body_sent;
        st->body_cleanup = res->ptr_body_cleanup;
        st->body_cleanup_ctx = res->ptr_body_cleanup_ctx;
    }

    http_parked_write_t w = {
        .reactor = reactor,
        .conn = conn,
        .buf = NULL,
        .off = 0,
        .len = 0,
        .state = st,
        .deadline_sec = http_parked_write_deadline(),
        .mode = file_mode ? HTTP_PARK_FILE : HTTP_PARK_BODYREF,
        .keep_alive = keep_alive,
    };
    size_t hd_left = header_sent < header_len ? header_len - header_sent : 0;
    if (hd_left > 0) {
        w.buf = cwist_alloc(hd_left);
        if (!w.buf) goto fail;
        memcpy(w.buf, header_buf + header_sent, hd_left);
        w.len = hd_left;
    }
    if (http_parked_rearm(client_fd, &w)) {
        if (!file_mode) {
            /* Ownership of the pointer body (and its cleanup hook) moved to the
             * park state; the caller's release becomes a no-op. */
            res->is_ptr_body = false;
            res->ptr_body = NULL;
            res->ptr_body_len = 0;
            res->ptr_body_cleanup = NULL;
            res->ptr_body_cleanup_ctx = NULL;
        }
        return true;
    }

fail:
    cwist_free(w.buf);
#if defined(__linux__)
    if (st->close_file_fd && st->file_fd >= 0) close(st->file_fd);
#endif
    cwist_free(st);
    return false;
}

typedef enum {
    CWIST_FILE_BEGIN_FALLBACK = 0, /* nothing sent; caller may use the legacy path */
    CWIST_FILE_BEGIN_HANDLED, /* finished, parked, or closed; conn handled */
} cwist_file_begin_result_t;

/**
 * @brief Begin an async file-stream response without blocking a reactor
 * thread: headers via the speculative fast path, the body through a
 * non-blocking sendfile burst, and any EAGAIN parks the remaining
 * {fd, offset} state on a one-shot POLLOUT slot.
 * @param defer When false, completion rearms/closes the connection inline;
 *              when true, the outcome is reported through status_out for the
 *              caller to handle.
 * @return CWIST_FILE_BEGIN_HANDLED when the response is fully handled here
 *         (finished, parked, or the connection closed);
 *         CWIST_FILE_BEGIN_FALLBACK when nothing was sent and the caller may
 *         still use the legacy bounded-blocking path.
 */
static cwist_file_begin_result_t cwist_http_file_begin(int client_fd, cwist_http_response *res,
                                                       cwist_reactor_t *reactor,
                                                       cwist_http_async_conn_t *conn,
                                                       bool keep_alive, bool defer,
                                                       cwist_async_send_status_t *status_out) {
#if !defined(__linux__)
    /* The non-blocking burst below relies on Linux sendfile(2) and dup(2).
     * Elsewhere (macOS/BSD sendfile has a different signature; Emscripten and
     * WASI have neither) nothing has been sent yet, so let the caller use the
     * bounded-blocking path, like http_park_streamed_body() does. */
    (void)client_fd;
    (void)res;
    (void)reactor;
    (void)conn;
    (void)keep_alive;
    (void)defer;
    (void)status_out;
    return CWIST_FILE_BEGIN_FALLBACK;
#else
    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    char *header_heap = NULL;
    size_t header_len =
        cwist_http_serialize_headers_alloc(res, header_buf, sizeof(header_buf), &header_heap);
    if (header_len == 0) {
        cwist_free(header_heap);
        return CWIST_FILE_BEGIN_FALLBACK;
    }
    const char *hdr_ptr = header_heap ? header_heap : header_buf;
    keep_alive = keep_alive && res->keep_alive;

    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif

    struct iovec iov = {.iov_base = (void *)hdr_ptr, .iov_len = header_len};
    size_t sent = 0;
    cwist_write_status_t hst = http_async_write_speculative(conn, &iov, 1, flags, &sent);

    if (!res->use_file_stream) {
        /* Header overflow stripped the file stream and emitted a bare 500 (#1927). */
        if (hst == CWIST_WRITE_PENDING) {
            size_t left = header_len - sent;
            http_parked_write_t w = {
                .reactor = reactor,
                .conn = conn,
                .buf = cwist_alloc(left),
                .off = 0,
                .len = left,
                .deadline_sec = http_parked_write_deadline(),
                .keep_alive = false,
            };
            if (w.buf) {
                memcpy(w.buf, hdr_ptr + sent, left);
                if (http_parked_rearm(client_fd, &w)) {
                    cwist_free(header_heap);
                    if (defer && status_out) *status_out = CWIST_ASYNC_SEND_DEFERRED;
                    return CWIST_FILE_BEGIN_HANDLED;
                }
                cwist_free(w.buf);
            }
        }
        cwist_free(header_heap);
        if (defer) {
            if (status_out) *status_out = CWIST_ASYNC_SEND_CLOSE;
        } else {
            http_async_close(client_fd, conn);
        }
        return CWIST_FILE_BEGIN_HANDLED;
    }

    if (hst == CWIST_WRITE_PENDING) {
        if (http_park_streamed_body(client_fd, reactor, conn, res, hdr_ptr, header_len, sent, NULL,
                                    0, keep_alive, true)) {
            cwist_free(header_heap);
            cwist_http_response_release_file_stream(res);
            if (defer && status_out) *status_out = CWIST_ASYNC_SEND_DEFERRED;
            return CWIST_FILE_BEGIN_HANDLED;
        }
        cwist_free(header_heap);
        if (sent > 0) {
            /* Partial headers already went out on the wire; falling back to
             * resend headers from byte 0 would corrupt the response stream. */
            cwist_http_response_release_file_stream(res);
            if (defer) {
                if (status_out) *status_out = CWIST_ASYNC_SEND_CLOSE;
            } else {
                http_async_close(client_fd, conn);
            }
            return CWIST_FILE_BEGIN_HANDLED;
        }
        return CWIST_FILE_BEGIN_FALLBACK;
    }
    cwist_free(header_heap);

    /* Headers are on the wire (or failed fatally): from here the legacy path
     * would resend them, so this function owns the outcome. */
    if (hst == CWIST_WRITE_ERR) {
        cwist_http_response_release_file_stream(res);
        if (defer) {
            if (status_out) *status_out = CWIST_ASYNC_SEND_CLOSE;
        } else {
            http_async_close(client_fd, conn);
        }
        return CWIST_FILE_BEGIN_HANDLED;
    }

    if (res->file_stream_len == 0) {
        cwist_http_response_release_file_stream(res);
        if (keep_alive && atomic_load(&g_cwist_running)) {
            if (defer && status_out) {
                *status_out = CWIST_ASYNC_SEND_KEEPALIVE;
            } else {
                cwist_http_async_rearm(client_fd, reactor, conn);
            }
        } else {
            if (defer && status_out) {
                *status_out = CWIST_ASYNC_SEND_CLOSE;
            } else {
                http_async_close(client_fd, conn);
            }
        }
        return CWIST_FILE_BEGIN_HANDLED;
    }

    http_parked_write_state_t *st = cwist_alloc(sizeof(*st));
    if (!st) {
        cwist_http_response_release_file_stream(res);
        if (defer) {
            if (status_out) *status_out = CWIST_ASYNC_SEND_CLOSE;
        } else {
            http_async_close(client_fd, conn);
        }
        return CWIST_FILE_BEGIN_HANDLED;
    }
    memset(st, 0, sizeof(*st));
    st->file_fd = res->file_stream_fd;
    st->file_off = res->file_stream_offset;
    st->file_left = res->file_stream_len;
    if (res->file_stream_auto_close) {
        int dupfd = dup(res->file_stream_fd);
        if (dupfd < 0) {
            cwist_free(st);
            cwist_http_response_release_file_stream(res);
            if (defer) {
                if (status_out) *status_out = CWIST_ASYNC_SEND_CLOSE;
            } else {
                http_async_close(client_fd, conn);
            }
            return CWIST_FILE_BEGIN_HANDLED;
        }
        st->file_fd = dupfd;
        st->close_file_fd = true;
    }
    cwist_http_response_release_file_stream(res);

    if (conn->https_conn) {
        http_parked_write_t w = {
            .reactor = reactor,
            .conn = conn,
            .state = st,
            .deadline_sec = http_parked_write_deadline(),
            .mode = HTTP_PARK_FILE,
            .keep_alive = keep_alive,
        };
        if (defer) {
            /* SSL_write of the headers cleared conn->tls_wait to 0; set it to 1
             * so http_parked_rearm() registers POLLOUT instead of POLLIN (#1911). */
            conn->tls_wait = 1;
            if (http_parked_rearm(client_fd, &w)) {
                if (status_out) *status_out = CWIST_ASYNC_SEND_DEFERRED;
            } else {
                conn->tls_wait = 0;
                if (st->close_file_fd && st->file_fd >= 0) close(st->file_fd);
                cwist_free(st);
                if (status_out) *status_out = CWIST_ASYNC_SEND_CLOSE;
            }
        } else {
            http_parked_write_cb(client_fd, &w);
        }
        return CWIST_FILE_BEGIN_HANDLED;
    }

    while (st->file_left > 0) {
        ssize_t n = sendfile(client_fd, st->file_fd, &st->file_off, st->file_left);
        if (n > 0) {
            st->file_left -= (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            http_parked_write_t w = {
                .reactor = reactor,
                .conn = conn,
                .buf = NULL,
                .off = 0,
                .len = 0,
                .state = st,
                .deadline_sec = http_parked_write_deadline(),
                .mode = HTTP_PARK_FILE,
                .keep_alive = keep_alive,
            };
            if (http_parked_rearm(client_fd, &w)) {
                if (defer && status_out) *status_out = CWIST_ASYNC_SEND_DEFERRED;
                return CWIST_FILE_BEGIN_HANDLED;
            }
            break;
        }
        break;
    }

    bool drained = st->file_left == 0;
    if (st->close_file_fd) close(st->file_fd);
    cwist_free(st);
    if (drained && keep_alive && atomic_load(&g_cwist_running)) {
        if (defer && status_out) {
            *status_out = CWIST_ASYNC_SEND_KEEPALIVE;
        } else {
            cwist_http_async_rearm(client_fd, reactor, conn);
        }
    } else {
        if (defer && status_out) {
            *status_out = CWIST_ASYNC_SEND_CLOSE;
        } else {
            http_async_close(client_fd, conn);
        }
    }
    return CWIST_FILE_BEGIN_HANDLED;
#endif
}

/**
 * @brief Send a response on the async path, parking the unsent remainder on
 * EAGAIN instead of blocking the reactor thread.
 *
 * Pointer bodies park by reference (ownership moves to the park state);
 * other bodies deep-copy the unsent remainder. File streams use the
 * non-blocking sendfile path. On completion the connection is re-armed for
 * keep-alive or closed.
 */
void cwist_http_async_send_response(int client_fd, cwist_http_response *res,
                                    cwist_reactor_t *reactor, cwist_http_async_conn_t *conn,
                                    bool keep_alive, bool head_only) {
    if (client_fd < 0 || !res || !reactor || !conn) {
        http_async_close(client_fd, conn);
        return;
    }
    http_async_prepare_response(conn, res);
    if (!cwist_http_response_stream_finalize(res)) keep_alive = false;

    /* File streams: headers via the speculative path, body via non-blocking
     * sendfile; EAGAIN parks {fd, offset} state instead of blocking a
     * reactor thread in poll(). Falls back to the bounded-blocking path
     * only when nothing has been sent yet. */
    if (!head_only && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code) && res->use_file_stream) {
#if defined(__linux__)
        if (cwist_http_file_begin(client_fd, res, reactor, conn, keep_alive, false, NULL) ==
            CWIST_FILE_BEGIN_HANDLED) {
            return;
        }
#endif
        cwist_error_t err = http_async_send_response(conn, client_fd, res);
        if (keep_alive && err.error.err_i16 == 0) {
            cwist_http_async_rearm(client_fd, reactor, conn);
        } else {
            http_async_close(client_fd, conn);
        }
        return;
    }

    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    char *header_heap = NULL;
    size_t header_len =
        cwist_http_serialize_headers_alloc(res, header_buf, sizeof(header_buf), &header_heap);
    if (header_len == 0) {
        cwist_free(header_heap);
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        http_async_close(client_fd, conn);
        return;
    }
    const char *hdr_ptr = header_heap ? header_heap : header_buf;
    keep_alive = keep_alive && res->keep_alive;

    const void *body_ptr = NULL;
    size_t body_len = 0;
    if (!head_only && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code)) {
        cwist_http_response_body_view(res, &body_ptr, &body_len);
    }

    struct iovec iov[2];
    int iov_cnt = 1;
    iov[0].iov_base = (void *)hdr_ptr;
    iov[0].iov_len = header_len;
    if (body_len > 0 && body_ptr) {
        iov[1].iov_base = (void *)body_ptr;
        iov[1].iov_len = body_len;
        iov_cnt = 2;
    }

    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif

    size_t sent = 0;
    cwist_write_status_t st = http_async_write_speculative(conn, iov, iov_cnt, flags, &sent);

    if (st == CWIST_WRITE_PENDING) {
        /* A pointer body parks by reference: ownership (and the cleanup
         * hook) moves to the park state instead of deep-copying the body.
         * Guard against BoringSSL SSL_R_BAD_WRITE_RETRY when speculative write
         * compacted header+body (<= 16 KiB) into one SSL_write (#1927). */
        bool tls_compacted_pending =
            conn->https_conn != NULL && sent == 0 && (header_len + body_len) <= 16384;
        if (!tls_compacted_pending && res->is_ptr_body && body_ptr && body_len > 0 &&
            http_park_streamed_body(client_fd, reactor, conn, res, hdr_ptr, header_len, sent,
                                    body_ptr, body_len, keep_alive, false)) {
            cwist_free(header_heap);
            cwist_http_response_release_ptr_body(res); /* no-op: ownership moved */
            cwist_http_response_release_file_stream(res);
            return;
        }
        /* Deep-copy the unsent remainder before releasing the body: the
         * completion frees req/res (and the arena) right after we return. */
        size_t total = header_len + body_len;
        size_t left = total - sent;
        http_parked_write_t w = {
            .reactor = reactor,
            .conn = conn,
            .buf = cwist_alloc(left),
            .off = 0,
            .len = left,
            .deadline_sec = http_parked_write_deadline(),
            .keep_alive = keep_alive,
        };
        if (w.buf) {
            size_t hd_off = sent < header_len ? sent : header_len;
            size_t hd_left = header_len - hd_off;
            memcpy(w.buf, hdr_ptr + hd_off, hd_left);
            if (left > hd_left) {
                size_t body_off = sent > header_len ? sent - header_len : 0;
                memcpy(w.buf + hd_left, (const char *)body_ptr + body_off, left - hd_left);
            }
        }
        cwist_free(header_heap);
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        if (w.buf && http_parked_rearm(client_fd, &w)) {
            return;
        }
        cwist_free(w.buf);
        http_async_close(client_fd, conn);
        return;
    }

    cwist_free(header_heap);
    cwist_http_response_release_ptr_body(res);
    cwist_http_response_release_file_stream(res);
    if (st == CWIST_WRITE_DONE && keep_alive && atomic_load(&g_cwist_running)) {
        cwist_http_async_rearm(client_fd, reactor, conn);
    } else {
        http_async_close(client_fd, conn);
    }
}

/**
 * @brief Async send variant that reports the outcome to the caller instead of
 * re-arming or closing the connection itself (deferred-completion handoff).
 * @return KEEPALIVE / DEFERRED / CLOSE describing the connection's fate.
 */
cwist_async_send_status_t cwist_http_send_response_async(int client_fd, cwist_http_response *res,
                                                         cwist_http_async_conn_t *conn,
                                                         bool keep_alive, bool head_only) {
    if (client_fd < 0 || !res || !conn) return CWIST_ASYNC_SEND_CLOSE;
    http_async_prepare_response(conn, res);
    if (!cwist_http_response_stream_finalize(res)) keep_alive = false;

    if (!head_only && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code) && res->use_file_stream) {
#if defined(__linux__)
        cwist_async_send_status_t fstatus = CWIST_ASYNC_SEND_CLOSE;
        if (cwist_http_file_begin(client_fd, res, conn->reactor, conn, keep_alive, true,
                                  &fstatus) == CWIST_FILE_BEGIN_HANDLED) {
            return fstatus;
        }
#endif
        cwist_error_t err = http_async_send_response(conn, client_fd, res);
        return (keep_alive && err.error.err_i16 == 0) ? CWIST_ASYNC_SEND_KEEPALIVE
                                                      : CWIST_ASYNC_SEND_CLOSE;
    }

    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    char *header_heap = NULL;
    size_t header_len =
        cwist_http_serialize_headers_alloc(res, header_buf, sizeof(header_buf), &header_heap);
    if (header_len == 0) {
        cwist_free(header_heap);
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        return CWIST_ASYNC_SEND_CLOSE;
    }
    const char *hdr_ptr = header_heap ? header_heap : header_buf;
    keep_alive = keep_alive && res->keep_alive;

    const bool bodyless = head_only || CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code);
    const void *body_ptr = NULL;
    size_t body_len = 0;
    if (!bodyless) {
        cwist_http_response_body_view(res, &body_ptr, &body_len);
    }

    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif

    size_t sent = 0;
    cwist_write_status_t st;
    if (!conn->https_conn && !header_heap && !bodyless && !res->use_file_stream &&
        !res->is_ptr_body && body_len > 0 && body_ptr &&
        body_len <= sizeof(header_buf) - header_len) {
        memcpy(header_buf + header_len, body_ptr, body_len);
        st = cwist_http_send_speculative(client_fd, header_buf, header_len + body_len, &sent);
    } else {
        struct iovec iov[2];
        int iov_cnt = 1;
        iov[0].iov_base = (void *)hdr_ptr;
        iov[0].iov_len = header_len;
        if (body_len > 0 && body_ptr) {
            iov[1].iov_base = (void *)body_ptr;
            iov[1].iov_len = body_len;
            iov_cnt = 2;
        }
        st = http_async_write_speculative(conn, iov, iov_cnt, flags, &sent);
    }

    if (st == CWIST_WRITE_PENDING) {
        /* Pointer bodies park by reference (ownership moves to the park
         * state); everything else keeps the deep-copy remainder path.
         * On C1M HTTPS, http_async_write_speculative() compacts header+body
         * when total <= 16384 into a single SSL_write(total). If that call
         * returned WANT_WRITE with sent == 0, BoringSSL requires the retry
         * length to remain total (not shrunk to header_len), so use the
         * combined deep-copy path below instead of splitting header/body. */
        bool tls_compacted_pending =
            conn->https_conn != NULL && sent == 0 && (header_len + body_len) <= 16384;
        if (!tls_compacted_pending && res->is_ptr_body && body_ptr && body_len > 0 &&
            http_park_streamed_body(client_fd, conn->reactor, conn, res, hdr_ptr, header_len, sent,
                                    body_ptr, body_len, keep_alive, false)) {
            cwist_free(header_heap);
            cwist_http_response_release_ptr_body(res); /* no-op: ownership moved */
            cwist_http_response_release_file_stream(res);
            return CWIST_ASYNC_SEND_DEFERRED;
        }
        size_t total = header_len + body_len;
        size_t left = total - sent;
        http_parked_write_t w = {
            .reactor = conn->reactor,
            .conn = conn,
            .buf = cwist_alloc(left),
            .off = 0,
            .len = left,
            .deadline_sec = http_parked_write_deadline(),
            .keep_alive = keep_alive,
        };
        if (w.buf) {
            size_t hd_off = sent < header_len ? sent : header_len;
            size_t hd_left = header_len - hd_off;
            memcpy(w.buf, hdr_ptr + hd_off, hd_left);
            if (left > hd_left) {
                size_t body_off = sent > header_len ? sent - header_len : 0;
                memcpy(w.buf + hd_left, (const char *)body_ptr + body_off, left - hd_left);
            }
            if (http_parked_rearm(client_fd, &w)) {
                cwist_free(header_heap);
                cwist_http_response_release_ptr_body(res);
                cwist_http_response_release_file_stream(res);
                return CWIST_ASYNC_SEND_DEFERRED;
            }
            cwist_free(w.buf);
        }
        cwist_free(header_heap);
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        return CWIST_ASYNC_SEND_CLOSE;
    }

    cwist_free(header_heap);
    cwist_http_response_release_ptr_body(res);
    cwist_http_response_release_file_stream(res);
    if (st == CWIST_WRITE_DONE) {
        return keep_alive ? CWIST_ASYNC_SEND_KEEPALIVE : CWIST_ASYNC_SEND_CLOSE;
    }
    return CWIST_ASYNC_SEND_CLOSE;
}

/* --- Response write coalescing (C1M async batch path) ----------------------
 * Responses served within one reactor batch turn append to conn->obuf and
 * flush with a single speculative write when the turn exits.  A partial
 * flush deep-copies the remainder into the parked-write mechanism (the
 * batch loop must stop there; the parked drain re-arms the connection and
 * its continuation resumes the pipeline).  Cap pressure, oversized bodies,
 * file streams, deferred completions, and 100 Continue drain the stash
 * through the bounded poll wait of cwist_http_sendmsg_all instead, keeping
 * byte order without unbounded buffering. */

/**
 * @brief Append bytes to a connection's coalesced-output stash.
 * @return 0 on success, -1 when the data would exceed the coalesce cap or
 *         the stash could not be grown.
 */
int cwist_http_coalesce_append(cwist_http_async_conn_t *conn, const void *data, size_t len) {
    if (len == 0) return 0;
    if (conn->olen > CWIST_HTTP_COALESCE_MAX || len > CWIST_HTTP_COALESCE_MAX - conn->olen)
        return -1;
    if (conn->olen + len > conn->ocap) {
        size_t ncap = conn->ocap ? conn->ocap : 16384;
        while (ncap < conn->olen + len) ncap *= 2;
        if (ncap > CWIST_HTTP_COALESCE_MAX) ncap = CWIST_HTTP_COALESCE_MAX;
        char *nb = cwist_alloc(ncap);
        if (!nb) return -1;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
        if (conn->olen > 0) memcpy(nb, conn->obuf, conn->olen);
        cwist_free(conn->obuf);
        conn->obuf = nb;
        conn->ocap = ncap;
        /* Hysteresis anchor for the idle shrink: capacity was just needed. */
        conn->stash_grown_sec = cwist_fast_monotonic_sec();
    }
    memcpy(conn->obuf + conn->olen, data, len);
    conn->olen += len;
    return 0;
}

/**
 * @brief Flush the coalesced-output stash with one speculative write.
 *
 * On a partial write the unsent remainder is deep-copied into the parked
 * writer, which re-arms or closes the connection when it drains.
 * @return DONE when fully written, PARKED when deferred, ERROR otherwise.
 */
cwist_coalesce_flush_status_t
cwist_http_coalesce_flush(int client_fd, cwist_http_async_conn_t *conn, bool keep_alive) {
    if (!conn || conn->olen == 0) return CWIST_COALESCE_FLUSH_DONE;

    struct iovec iov = {.iov_base = conn->obuf, .iov_len = conn->olen};
    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif

    if (atomic_load(&g_http_pool_stopping)) {
        /* The pool is tearing the reactor down: finish this already-built
         * batch here instead of parking bytes on a callback that cannot run.
         * A mere g_cwist_running clear keeps the workers alive for the
         * drain (#1522), so the parked-POLLOUT path stays correct there. */
        int rc = http_async_write_raw(conn, client_fd, conn->obuf, conn->olen);
        conn->olen = 0;
        return rc == 0 ? CWIST_COALESCE_FLUSH_DONE : CWIST_COALESCE_FLUSH_ERROR;
    }

    size_t sent = 0;
    cwist_write_status_t st = http_async_write_speculative(conn, &iov, 1, flags, &sent);
    if (st == CWIST_WRITE_DONE) {
        conn->olen = 0;
        return CWIST_COALESCE_FLUSH_DONE;
    }
    if (st == CWIST_WRITE_PENDING) {
        size_t left = conn->olen - sent;
        http_parked_write_t w = {
            .reactor = conn->reactor,
            .conn = conn,
            .buf = cwist_alloc(left),
            .off = 0,
            .len = left,
            .deadline_sec = http_parked_write_deadline(),
            .keep_alive = keep_alive,
        };
        if (w.buf) {
            memcpy(w.buf, conn->obuf + sent, left);
            if (http_parked_rearm(client_fd, &w)) {
                conn->olen = 0;
                return CWIST_COALESCE_FLUSH_PARKED;
            }
            cwist_free(w.buf);
        }
    }
    conn->olen = 0;
    return CWIST_COALESCE_FLUSH_ERROR;
}

cwist_async_send_status_t cwist_http_send_raw_async(int client_fd, cwist_http_async_conn_t *conn,
                                                    const void *data, size_t len, bool keep_alive) {
    if (client_fd < 0 || !conn || (!data && len > 0)) return CWIST_ASYNC_SEND_CLOSE;
    if (conn->olen == 0 && len == 0) {
        return keep_alive ? CWIST_ASYNC_SEND_KEEPALIVE : CWIST_ASYNC_SEND_CLOSE;
    }
    if (conn->olen > SIZE_MAX - len) {
        conn->olen = 0;
        return CWIST_ASYNC_SEND_CLOSE;
    }

    if (atomic_load(&g_http_pool_stopping)) {
        int rc = 0;
        if (conn->olen > 0) {
            rc = http_async_write_raw(conn, client_fd, conn->obuf, conn->olen);
            conn->olen = 0;
        }
        if (rc == 0 && len > 0) {
            rc = http_async_write_raw(conn, client_fd, data, len);
        }
        return (rc == 0 && keep_alive) ? CWIST_ASYNC_SEND_KEEPALIVE : CWIST_ASYNC_SEND_CLOSE;
    }

    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif

    size_t total = conn->olen + len;
    if (conn->https_conn) {
        /* Copy into a stable owned buffer before the first SSL_write so any
         * parked TLS retry passes the exact same buffer address and slice. */
        char *buf = cwist_alloc(total);
        if (!buf) {
            conn->olen = 0;
            return CWIST_ASYNC_SEND_CLOSE;
        }
        if (conn->olen > 0) memcpy(buf, conn->obuf, conn->olen);
        if (len > 0) memcpy(buf + conn->olen, data, len);
        conn->olen = 0;

        struct iovec iov = {.iov_base = buf, .iov_len = total};
        size_t sent = 0;
        cwist_write_status_t st = http_async_write_speculative(conn, &iov, 1, flags, &sent);
        if (st == CWIST_WRITE_DONE) {
            cwist_free(buf);
            return keep_alive ? CWIST_ASYNC_SEND_KEEPALIVE : CWIST_ASYNC_SEND_CLOSE;
        }
        if (st == CWIST_WRITE_PENDING) {
            http_parked_write_t w = {
                .reactor = conn->reactor,
                .conn = conn,
                .buf = buf,
                .off = sent,
                .len = total,
                .deadline_sec = http_parked_write_deadline(),
                .keep_alive = keep_alive,
            };
            if (http_parked_rearm(client_fd, &w)) return CWIST_ASYNC_SEND_DEFERRED;
        }
        cwist_free(buf);
        return CWIST_ASYNC_SEND_CLOSE;
    }

    struct iovec iov[2];
    int iov_cnt = 0;
    if (conn->olen > 0) {
        iov[iov_cnt].iov_base = conn->obuf;
        iov[iov_cnt].iov_len = conn->olen;
        iov_cnt++;
    }
    if (len > 0) {
        iov[iov_cnt].iov_base = (void *)data;
        iov[iov_cnt].iov_len = len;
        iov_cnt++;
    }

    size_t sent = 0;
    cwist_write_status_t st = http_async_write_speculative(conn, iov, iov_cnt, flags, &sent);
    if (st == CWIST_WRITE_DONE) {
        conn->olen = 0;
        return keep_alive ? CWIST_ASYNC_SEND_KEEPALIVE : CWIST_ASYNC_SEND_CLOSE;
    }
    if (st == CWIST_WRITE_PENDING) {
        size_t left = total - sent;
        char *buf = cwist_alloc(left);
        if (buf) {
            if (sent < conn->olen) {
                size_t ob_left = conn->olen - sent;
                memcpy(buf, conn->obuf + sent, ob_left);
                if (len > 0) memcpy(buf + ob_left, data, len);
            } else {
                size_t d_off = sent - conn->olen;
                memcpy(buf, (const char *)data + d_off, len - d_off);
            }
            conn->olen = 0;
            http_parked_write_t w = {
                .reactor = conn->reactor,
                .conn = conn,
                .buf = buf,
                .off = 0,
                .len = left,
                .deadline_sec = http_parked_write_deadline(),
                .keep_alive = keep_alive,
            };
            if (http_parked_rearm(client_fd, &w)) return CWIST_ASYNC_SEND_DEFERRED;
            cwist_free(buf);
            return CWIST_ASYNC_SEND_CLOSE;
        }
    }
    conn->olen = 0;
    return CWIST_ASYNC_SEND_CLOSE;
}

/**
 * @brief Flush the coalesced-output stash, blocking in poll() until drained.
 * @return 0 on success, -1 on send failure.
 */
int cwist_http_coalesce_flush_blocking(int client_fd, cwist_http_async_conn_t *conn) {
    if (!conn || conn->olen == 0) {
        cwist_http_coalesce_clear_broken(conn);
        return 0;
    }
    int rc = http_async_write_raw(conn, client_fd, conn->obuf, conn->olen);
    conn->olen = 0;
    t_broken_coalesce_conn = (rc != 0) ? conn : NULL;
    return rc;
}

/**
 * @brief Build a minimal text error response into the coalesce stash.
 * @return 0 on success, -1 when the response could not be appended.
 */
int cwist_http_coalesce_error_response(cwist_http_async_conn_t *conn, int status) {
    const char *reason = cwist_http_status_reason(status);
    if (!reason) reason = "Error";

    char buf[512];
    int n = snprintf(
        buf, sizeof(buf),
        "HTTP/1.1 %d %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
        status, reason, strlen(reason), reason);
    if (n <= 0) return -1;
    size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
    return cwist_http_coalesce_append(conn, buf, len);
}

/**
 * @brief Coalescing variant of the async send: serialize small responses
 * directly into the connection's output stash so one reactor turn flushes
 * many responses with a single write.
 *
 * Oversized responses, cap pressure, and file streams drain through the
 * bounded-blocking or parked paths instead of unbounded buffering.
 * @return KEEPALIVE / DEFERRED / CLOSE describing the connection's fate.
 */
cwist_async_send_status_t cwist_http_send_response_coalesced(int client_fd,
                                                             cwist_http_response *res,
                                                             cwist_http_async_conn_t *conn,
                                                             bool keep_alive, bool head_only) {
    if (client_fd < 0 || !res || !conn) return CWIST_ASYNC_SEND_CLOSE;
    http_async_prepare_response(conn, res);
    if (!cwist_http_response_stream_finalize(res)) keep_alive = false;

    /* File streams: drain any buffered responses ahead of the file without
     * blocking the reactor (the obuf remainder parks as the file park's
     * prefix bytes), then stream the file through the non-blocking path;
     * EAGAIN parks {fd, offset} state. */
    if (!head_only && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code) && res->use_file_stream) {
#if defined(__linux__)
        int flags = 0;
#if defined(MSG_NOSIGNAL)
        flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
        flags |= MSG_DONTWAIT;
#endif
        size_t sent = 0;
        cwist_write_status_t fst = CWIST_WRITE_DONE;
        if (conn->olen > 0) {
            struct iovec iov = {.iov_base = conn->obuf, .iov_len = conn->olen};
            fst = http_async_write_speculative(conn, &iov, 1, flags, &sent);
        }
        if (fst == CWIST_WRITE_PENDING) {
            /* The obuf remainder plus this response's serialized headers form
             * the park's prefix; the file body resumes behind them, preserving
             * byte order and HTTP/1.1 framing. */
            char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
            char *header_heap = NULL;
            size_t header_len = cwist_http_serialize_headers_alloc(res, header_buf,
                                                                   sizeof(header_buf), &header_heap);
            if (header_len == 0) {
                cwist_free(header_heap);
                conn->olen = 0;
                cwist_http_response_release_file_stream(res);
                return CWIST_ASYNC_SEND_CLOSE;
            }
            const char *hdr_ptr = header_heap ? header_heap : header_buf;
            keep_alive = keep_alive && res->keep_alive;
            size_t obuf_left = sent < conn->olen ? conn->olen - sent : 0;
            bool parked = false;
            if (obuf_left <= SIZE_MAX - header_len) {
                size_t prefix_len = obuf_left + header_len;
                char *prefix = cwist_alloc(prefix_len);
                if (prefix) {
                    if (obuf_left > 0) memcpy(prefix, conn->obuf + sent, obuf_left);
                    memcpy(prefix + obuf_left, hdr_ptr, header_len);
                    if (!res->use_file_stream) {
                        /* Overflow stripped the file stream and produced a bare 500. */
                        http_parked_write_t w = {
                            .reactor = conn->reactor,
                            .conn = conn,
                            .buf = prefix,
                            .off = 0,
                            .len = prefix_len,
                            .deadline_sec = http_parked_write_deadline(),
                            .keep_alive = false,
                        };
                        parked = http_parked_rearm(client_fd, &w);
                        if (!parked) cwist_free(prefix);
                    } else {
                        parked = http_park_streamed_body(client_fd, conn->reactor, conn, res, prefix,
                                                         prefix_len, 0, NULL, 0, keep_alive, true);
                        cwist_free(prefix);
                    }
                }
            }
            cwist_free(header_heap);
            conn->olen = 0;
            cwist_http_response_release_file_stream(res);
            return parked ? CWIST_ASYNC_SEND_DEFERRED : CWIST_ASYNC_SEND_CLOSE;
        }
        conn->olen = 0;
        if (fst == CWIST_WRITE_ERR) {
            cwist_http_response_release_file_stream(res);
            return CWIST_ASYNC_SEND_CLOSE;
        }
        cwist_async_send_status_t fstatus = CWIST_ASYNC_SEND_CLOSE;
        if (cwist_http_file_begin(client_fd, res, conn->reactor, conn, keep_alive, true,
                                  &fstatus) == CWIST_FILE_BEGIN_HANDLED) {
            return fstatus;
        }
#endif
        if (cwist_http_coalesce_flush_blocking(client_fd, conn) != 0) return CWIST_ASYNC_SEND_CLOSE;
        cwist_error_t err = http_async_send_response(conn, client_fd, res);
        return (keep_alive && err.error.err_i16 == 0) ? CWIST_ASYNC_SEND_KEEPALIVE
                                                      : CWIST_ASYNC_SEND_CLOSE;
    }

    const void *body_ptr = NULL;
    size_t body_len = 0;
    if (!head_only && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code)) {
        cwist_http_response_body_view(res, &body_ptr, &body_len);
    }

    /* Cap pressure is judged against the worst-case header size so the
     * header can be serialized directly into the coalesce buffer below,
     * skipping the stack-to-obuf copy on the common path. */
    size_t upper = (body_len > SIZE_MAX - CWIST_HTTP_MAX_HEADER_SIZE)
                       ? SIZE_MAX
                       : (CWIST_HTTP_MAX_HEADER_SIZE + body_len);
    if (conn->olen > 0 &&
        (upper > CWIST_HTTP_COALESCE_MAX || conn->olen > CWIST_HTTP_COALESCE_MAX - upper)) {
        if (conn->reactor && !atomic_load(&g_http_pool_stopping)) {
            /* Non-blocking C1M flush (#1927): never stall the worker reactor in
             * poll(POLLOUT, 30s). If the socket cannot drain obuf immediately,
             * serialize this response and park obuf_remainder + headers + body
             * on the reactor in wire order. */
            int flags = 0;
#if defined(MSG_NOSIGNAL)
            flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
            flags |= MSG_DONTWAIT;
#endif
            struct iovec ob_iov = {.iov_base = conn->obuf, .iov_len = conn->olen};
            size_t sent = 0;
            cwist_write_status_t fst = http_async_write_speculative(conn, &ob_iov, 1, flags, &sent);
            if (fst == CWIST_WRITE_DONE) {
                conn->olen = 0;
            } else if (fst == CWIST_WRITE_PENDING) {
                char hdr_stack[CWIST_HTTP_MAX_HEADER_SIZE];
                char *hdr_heap = NULL;
                size_t header_len = cwist_http_serialize_headers_alloc(res, hdr_stack,
                                                                       sizeof(hdr_stack), &hdr_heap);
                if (header_len == 0) {
                    cwist_free(hdr_heap);
                    conn->olen = 0;
                    cwist_http_response_release_ptr_body(res);
                    cwist_http_response_release_file_stream(res);
                    return CWIST_ASYNC_SEND_CLOSE;
                }
                const char *hdr_ptr = hdr_heap ? hdr_heap : hdr_stack;
                keep_alive = keep_alive && res->keep_alive;
                body_ptr = NULL;
                body_len = 0;
                if (!head_only && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code)) {
                    cwist_http_response_body_view(res, &body_ptr, &body_len);
                }
                size_t obuf_left = sent < conn->olen ? conn->olen - sent : 0;
                bool parked = false;
                if (res->is_ptr_body && body_ptr && body_len > 0 &&
                    obuf_left <= SIZE_MAX - header_len) {
                    size_t prefix_len = obuf_left + header_len;
                    char *prefix = cwist_alloc(prefix_len);
                    if (prefix) {
                        if (obuf_left > 0) memcpy(prefix, conn->obuf + sent, obuf_left);
                        memcpy(prefix + obuf_left, hdr_ptr, header_len);
                        parked = http_park_streamed_body(client_fd, conn->reactor, conn, res, prefix,
                                                         prefix_len, 0, body_ptr, body_len,
                                                         keep_alive, false);
                        cwist_free(prefix);
                    }
                }
                if (!parked && obuf_left <= SIZE_MAX - header_len &&
                    obuf_left + header_len <= SIZE_MAX - body_len) {
                    size_t total_left = obuf_left + header_len + body_len;
                    http_parked_write_t w = {
                        .reactor = conn->reactor,
                        .conn = conn,
                        .buf = cwist_alloc(total_left),
                        .off = 0,
                        .len = total_left,
                        .deadline_sec = http_parked_write_deadline(),
                        .keep_alive = keep_alive,
                    };
                    if (w.buf) {
                        if (obuf_left > 0) memcpy(w.buf, conn->obuf + sent, obuf_left);
                        memcpy(w.buf + obuf_left, hdr_ptr, header_len);
                        if (body_len > 0 && body_ptr) {
                            memcpy(w.buf + obuf_left + header_len, body_ptr, body_len);
                        }
                        parked = http_parked_rearm(client_fd, &w);
                        if (!parked) cwist_free(w.buf);
                    }
                }
                cwist_free(hdr_heap);
                conn->olen = 0;
                cwist_http_response_release_ptr_body(res);
                cwist_http_response_release_file_stream(res);
                return parked ? CWIST_ASYNC_SEND_DEFERRED : CWIST_ASYNC_SEND_CLOSE;
            } else {
                conn->olen = 0;
                cwist_http_response_release_ptr_body(res);
                cwist_http_response_release_file_stream(res);
                return CWIST_ASYNC_SEND_CLOSE;
            }
        } else if (cwist_http_coalesce_flush_blocking(client_fd, conn) != 0) {
            cwist_http_response_release_ptr_body(res);
            cwist_http_response_release_file_stream(res);
            return CWIST_ASYNC_SEND_CLOSE;
        }
    }

    /* Oversized single response: serialize into a stack/heap buffer and keep
     * the speculative send with a parked remainder rather than bouncing through
     * the capped stash. */
    if (upper > CWIST_HTTP_COALESCE_MAX) {
        char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
        char *header_heap = NULL;
        size_t header_len =
            cwist_http_serialize_headers_alloc(res, header_buf, sizeof(header_buf), &header_heap);
        if (header_len == 0) {
            cwist_free(header_heap);
            cwist_http_response_release_ptr_body(res);
            cwist_http_response_release_file_stream(res);
            return CWIST_ASYNC_SEND_CLOSE;
        }
        const char *hdr_ptr = header_heap ? header_heap : header_buf;
        keep_alive = keep_alive && res->keep_alive;
        body_ptr = NULL;
        body_len = 0;
        if (!head_only && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code)) {
            cwist_http_response_body_view(res, &body_ptr, &body_len);
        }
        size_t total = header_len + body_len;
        struct iovec iov[2];
        int iov_cnt = 1;
        iov[0].iov_base = (void *)hdr_ptr;
        iov[0].iov_len = header_len;
        if (body_len > 0 && body_ptr) {
            iov[1].iov_base = (void *)body_ptr;
            iov[1].iov_len = body_len;
            iov_cnt = 2;
        }

        int flags = 0;
#if defined(MSG_NOSIGNAL)
        flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
        flags |= MSG_DONTWAIT;
#endif

        size_t sent = 0;
        cwist_write_status_t st = http_async_write_speculative(conn, iov, iov_cnt, flags, &sent);
        if (st == CWIST_WRITE_PENDING) {
            /* Pointer bodies park by reference (ownership moves to the park
             * state); everything else keeps the deep-copy remainder path. */
            bool tls_compacted_pending =
                conn->https_conn != NULL && sent == 0 && (header_len + body_len) <= 16384;
            if (!tls_compacted_pending && res->is_ptr_body && body_ptr && body_len > 0 &&
                http_park_streamed_body(client_fd, conn->reactor, conn, res, hdr_ptr, header_len,
                                        sent, body_ptr, body_len, keep_alive, false)) {
                cwist_free(header_heap);
                cwist_http_response_release_ptr_body(res); /* no-op: ownership moved */
                cwist_http_response_release_file_stream(res);
                return CWIST_ASYNC_SEND_DEFERRED;
            }
            size_t left = total - sent;
            http_parked_write_t w = {
                .reactor = conn->reactor,
                .conn = conn,
                .buf = cwist_alloc(left),
                .off = 0,
                .len = left,
                .deadline_sec = http_parked_write_deadline(),
                .keep_alive = keep_alive,
            };
            if (w.buf) {
                size_t hd_off = sent < header_len ? sent : header_len;
                size_t hd_left = header_len - hd_off;
                memcpy(w.buf, hdr_ptr + hd_off, hd_left);
                if (left > hd_left) {
                    size_t body_off = sent > header_len ? sent - header_len : 0;
                    memcpy(w.buf + hd_left, (const char *)body_ptr + body_off, left - hd_left);
                }
                if (http_parked_rearm(client_fd, &w)) {
                    cwist_free(header_heap);
                    cwist_http_response_release_ptr_body(res);
                    cwist_http_response_release_file_stream(res);
                    return CWIST_ASYNC_SEND_DEFERRED;
                }
                cwist_free(w.buf);
            }
            cwist_free(header_heap);
            cwist_http_response_release_ptr_body(res);
            cwist_http_response_release_file_stream(res);
            return CWIST_ASYNC_SEND_CLOSE;
        }

        cwist_free(header_heap);
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        if (st == CWIST_WRITE_DONE) {
            return keep_alive ? CWIST_ASYNC_SEND_KEEPALIVE : CWIST_ASYNC_SEND_CLOSE;
        }
        return CWIST_ASYNC_SEND_CLOSE;
    }

    /* Common path: serialize the header straight into the stash buffer and
     * copy the body behind it.  The cap check above guarantees
     * olen + MAX_HEADER_SIZE + body_len fits CWIST_HTTP_COALESCE_MAX, so the
     * single growth step below replaces the old serialize-to-stack then
     * memcpy-into-obuf sequence with one direct serialization. */
    if (conn->olen + upper > conn->ocap) {
        size_t ncap = conn->ocap ? conn->ocap : 16384;
        while (ncap < conn->olen + upper) ncap *= 2;
        char *nb = cwist_alloc(ncap);
        if (!nb) {
            cwist_http_response_release_ptr_body(res);
            cwist_http_response_release_file_stream(res);
            return CWIST_ASYNC_SEND_CLOSE;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
        if (conn->olen > 0) memcpy(nb, conn->obuf, conn->olen);
        cwist_free(conn->obuf);
        conn->obuf = nb;
        conn->ocap = ncap;
        /* Hysteresis anchor for the idle shrink: capacity was just needed. */
        conn->stash_grown_sec = cwist_fast_monotonic_sec();
    }
    size_t header_len = serialize_headers(res, conn->obuf + conn->olen, CWIST_HTTP_MAX_HEADER_SIZE);
    if (header_len == 0) {
        /* #1585, #1911, #1927: a header block over CWIST_HTTP_MAX_HEADER_SIZE
         * (large CSP, several 4 KiB cookies) is built on the heap and written
         * through the TLS-aware path (speculative + reactor park when running
         * on a C1M worker; http_async_write_raw otherwise) so TLS sockets never
         * emit cleartext sendmsg() and reactors never stall in poll(POLLOUT). */
        char small[256];
        char *heap = NULL;
        header_len = cwist_http_serialize_headers_alloc(res, small, sizeof(small), &heap);
        const char *hdr = heap ? heap : small;
        bool is_101 = header_len >= 13 && memcmp(hdr, "HTTP/1.1 101 ", 13) == 0;
        body_ptr = NULL;
        body_len = 0;
        if (!head_only && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code)) {
            cwist_http_response_body_view(res, &body_ptr, &body_len);
        }
        cwist_async_send_status_t res_st = CWIST_ASYNC_SEND_CLOSE;
        if (header_len > 0) {
            bool done_keep = keep_alive && (res->keep_alive || is_101);
            bool park_keep = keep_alive && res->keep_alive;
            if (conn->reactor && !atomic_load(&g_http_pool_stopping)) {
                int flags = 0;
#if defined(MSG_NOSIGNAL)
                flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
                flags |= MSG_DONTWAIT;
#endif
                if (conn->olen <= SIZE_MAX - header_len &&
                    conn->olen + header_len <= SIZE_MAX - body_len) {
                    size_t total = conn->olen + header_len + body_len;
                    if (conn->https_conn) {
                        char *buf = cwist_alloc(total);
                        if (buf) {
                            if (conn->olen > 0) memcpy(buf, conn->obuf, conn->olen);
                            memcpy(buf + conn->olen, hdr, header_len);
                            if (body_len > 0 && body_ptr) {
                                memcpy(buf + conn->olen + header_len, body_ptr, body_len);
                            }
                            conn->olen = 0;
                            struct iovec iov = {.iov_base = buf, .iov_len = total};
                            size_t sent = 0;
                            cwist_write_status_t wst =
                                http_async_write_speculative(conn, &iov, 1, flags, &sent);
                            if (wst == CWIST_WRITE_DONE) {
                                cwist_free(buf);
                                res_st = done_keep ? CWIST_ASYNC_SEND_KEEPALIVE
                                                   : CWIST_ASYNC_SEND_CLOSE;
                            } else if (wst == CWIST_WRITE_PENDING) {
                                http_parked_write_t w = {
                                    .reactor = conn->reactor,
                                    .conn = conn,
                                    .buf = buf,
                                    .off = sent,
                                    .len = total,
                                    .deadline_sec = http_parked_write_deadline(),
                                    .keep_alive = park_keep,
                                };
                                if (http_parked_rearm(client_fd, &w)) {
                                    res_st = CWIST_ASYNC_SEND_DEFERRED;
                                } else {
                                    cwist_free(buf);
                                }
                            } else {
                                cwist_free(buf);
                            }
                        } else {
                            conn->olen = 0;
                        }
                    } else {
                        struct iovec iov[3];
                        int iov_cnt = 0;
                        if (conn->olen > 0) {
                            iov[iov_cnt].iov_base = conn->obuf;
                            iov[iov_cnt].iov_len = conn->olen;
                            iov_cnt++;
                        }
                        iov[iov_cnt].iov_base = (void *)hdr;
                        iov[iov_cnt].iov_len = header_len;
                        iov_cnt++;
                        if (body_len > 0 && body_ptr) {
                            iov[iov_cnt].iov_base = (void *)body_ptr;
                            iov[iov_cnt].iov_len = body_len;
                            iov_cnt++;
                        }
                        size_t sent = 0;
                        cwist_write_status_t wst =
                            http_async_write_speculative(conn, iov, iov_cnt, flags, &sent);
                        if (wst == CWIST_WRITE_DONE) {
                            conn->olen = 0;
                            res_st = done_keep ? CWIST_ASYNC_SEND_KEEPALIVE
                                               : CWIST_ASYNC_SEND_CLOSE;
                        } else if (wst == CWIST_WRITE_PENDING) {
                            size_t left = total - sent;
                            char *buf = cwist_alloc(left);
                            if (buf) {
                                size_t dst = 0;
                                size_t skip = sent;
                                for (int i = 0; i < iov_cnt; i++) {
                                    if (skip >= iov[i].iov_len) {
                                        skip -= iov[i].iov_len;
                                        continue;
                                    }
                                    size_t copy_len = iov[i].iov_len - skip;
                                    memcpy(buf + dst, (const char *)iov[i].iov_base + skip,
                                           copy_len);
                                    dst += copy_len;
                                    skip = 0;
                                }
                                conn->olen = 0;
                                http_parked_write_t w = {
                                    .reactor = conn->reactor,
                                    .conn = conn,
                                    .buf = buf,
                                    .off = 0,
                                    .len = left,
                                    .deadline_sec = http_parked_write_deadline(),
                                    .keep_alive = park_keep,
                                };
                                if (http_parked_rearm(client_fd, &w)) {
                                    res_st = CWIST_ASYNC_SEND_DEFERRED;
                                } else {
                                    cwist_free(buf);
                                }
                            } else {
                                conn->olen = 0;
                            }
                        } else {
                            conn->olen = 0;
                        }
                    }
                } else {
                    conn->olen = 0;
                }
            } else {
                bool ok = cwist_http_coalesce_flush_blocking(client_fd, conn) == 0 &&
                          http_async_write_raw(conn, client_fd, hdr, header_len) == 0 &&
                          (body_len == 0 || !body_ptr ||
                           http_async_write_raw(conn, client_fd, body_ptr, body_len) == 0);
                res_st = (ok && done_keep) ? CWIST_ASYNC_SEND_KEEPALIVE : CWIST_ASYNC_SEND_CLOSE;
            }
        } else {
            conn->olen = 0;
        }
        cwist_free(heap);
        cwist_http_response_release_ptr_body(res);
        cwist_http_response_release_file_stream(res);
        return res_st;
    }
    conn->olen += header_len;
    if (body_len > 0 && body_ptr) {
        memcpy(conn->obuf + conn->olen, body_ptr, body_len);
        conn->olen += body_len;
    }

    cwist_http_response_release_ptr_body(res);
    cwist_http_response_release_file_stream(res);
    return keep_alive ? CWIST_ASYNC_SEND_KEEPALIVE : CWIST_ASYNC_SEND_CLOSE;
}

#endif /* !CWIST_PLATFORM_NO_SOCKETS (socket send paths) */

/**
 * @brief Map an HTTP status code to its RFC reason phrase.
 * @return Static reason phrase, or NULL for unknown codes.
 */
const char *cwist_http_status_reason(int status) {
    switch (status) {
        case 100: return "Continue";
        case 101: return "Switching Protocols";
        case 102: return "Processing";
        case 103: return "Early Hints";
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 203: return "Non-Authoritative Information";
        case 204: return "No Content";
        case 205: return "Reset Content";
        case 206: return "Partial Content";
        case 207: return "Multi-Status";
        case 208: return "Already Reported";
        case 226: return "IM Used";
        case 300: return "Multiple Choices";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 303: return "See Other";
        case 304: return "Not Modified";
        case 305: return "Use Proxy";
        case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 402: return "Payment Required";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 406: return "Not Acceptable";
        case 407: return "Proxy Authentication Required";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 410: return "Gone";
        case 411: return "Length Required";
        case 412: return "Precondition Failed";
        case 413: return "Content Too Large";
        case 414: return "URI Too Long";
        case 415: return "Unsupported Media Type";
        case 416: return "Range Not Satisfiable";
        case 417: return "Expectation Failed";
        case 418: return "I'm a Teapot";
        case 421: return "Misdirected Request";
        case 422: return "Unprocessable Content";
        case 423: return "Locked";
        case 424: return "Failed Dependency";
        case 425: return "Too Early";
        case 426: return "Upgrade Required";
        case 428: return "Precondition Required";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 451: return "Unavailable For Legal Reasons";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        case 505: return "HTTP Version Not Supported";
        case 506: return "Variant Also Negotiates";
        case 507: return "Insufficient Storage";
        case 508: return "Loop Detected";
        case 510: return "Not Extended";
        case 511: return "Network Authentication Required";
        default: return NULL;
    }
}

#ifndef CWIST_PLATFORM_NO_SOCKETS /* direct socket writers */
/**
 * @brief Send a minimal error response with Connection: close, used to answer
 * malformed requests (400/413/417/431/501) before the connection is dropped.
 * @param fd Connected client socket descriptor.
 * @param status HTTP status code (reason phrase is derived from it).
 * @param msg Plain-text body; NULL falls back to the reason phrase.
 */
void cwist_http_send_error_response(int fd, int status, const char *msg) {
    if (fd < 0) return;

    const char *reason = cwist_http_status_reason(status);
    if (!reason) reason = "Error";
    if (!msg) msg = reason;

    /* The body goes out as its own iovec: formatting it into the fixed header
     * buffer truncated long messages while Content-Length still announced
     * strlen(msg), leaving the peer waiting for bytes that never came. */
    size_t msg_len = strlen(msg);
    char buf[256];
    int n = snprintf(
        buf, sizeof(buf),
        "HTTP/1.1 %d %s\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
        status, reason, msg_len);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return;

    struct iovec iov[2] = {
        {.iov_base = buf, .iov_len = (size_t)n},
        {.iov_base = (void *)msg, .iov_len = msg_len},
    };
    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
    flags |= MSG_DONTWAIT;
#endif
    (void)cwist_http_sendmsg_all(fd, iov, msg_len ? 2 : 1, flags);
}

/**
 * @brief Emit the interim 100 Continue response (RFC 9110 section 10.1.1) before the
 * request body is read. Best effort: a failed write surfaces on the next recv.
 */
static void http_send_100_continue(int fd) {
    static const char k_continue[] = "HTTP/1.1 100 Continue\r\n\r\n";
    struct iovec iov = {.iov_base = (void *)k_continue, .iov_len = sizeof(k_continue) - 1};
    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
    (void)cwist_http_sendmsg_all(fd, &iov, 1, flags);
}

#endif /* !CWIST_PLATFORM_NO_SOCKETS (direct socket writers) */

/**
 * @brief Materialize an HTTP response into a contiguous string for debugging or TLS writes.
 * @param res Response object to stringify.
 * @return Heap-allocated response string, or NULL on invalid input.
 */
cwist_sstring *cwist_http_stringify_response(cwist_http_response *res) {
    if (!res) return NULL;
    cwist_sstring *s = cwist_sstring_create();
    if (!s) return NULL;
    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    /* serialize_headers returns a byte span, not a NUL-terminated string. */
    size_t header_len = serialize_headers(res, header_buf, sizeof(header_buf));
    if (header_len == 0) {
        cwist_sstring_destroy(s);
        return NULL;
    }
    cwist_error_t err = cwist_sstring_assign_len(s, header_buf, header_len);
    if (!cwist_error_is_ok(&err)) {
        cwist_error_dispose(&err);
        cwist_sstring_destroy(s);
        return NULL;
    }
    if (!CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code) && res->is_ptr_body && res->ptr_body) {
        err = cwist_sstring_append_len(s, (char *)res->ptr_body, res->ptr_body_len);
        if (!cwist_error_is_ok(&err)) {
            cwist_error_dispose(&err);
            cwist_sstring_destroy(s);
            return NULL;
        }
    } else if (!CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code) && res->body) {
        err = cwist_sstring_append_len(s, res->body->data, res->body->size);
        if (!cwist_error_is_ok(&err)) {
            cwist_error_dispose(&err);
            cwist_sstring_destroy(s);
            return NULL;
        }
    }
    return s;
}

bool cwist_http_expect_continue_due(const cwist_http_request *req, size_t body_received) {
    if (!req || !req->expect_100_seen) return false;
    /* RFC 9110 section 10.1.1: the client is holding back content. */
    if ((size_t)req->content_length > body_received ||
        (req->te_chunked_seen && req->content_length == 0))
        return true;
    /* RFC 9110 section 7.8: with Upgrade and Expect: 100-continue, the 100
     * MUST precede a 101. Whether the upgrade is taken is only known once
     * the route runs, and section 10.1.1 lets a server send 100 even when
     * the framing shows no content, so send it whenever Upgrade is there. */
    return cwist_http_header_get(req->headers, "Upgrade") != NULL;
}

static bool http_is_token_char(unsigned char c) {
    return cwist_http_tchar_lut[c] != 0;
}

/* Longest method CWIST implements: "OPTIONS" and "CONNECT". Every other
 * method is answered 501 before routing (internal_route_handler). */
#define HTTP_MAX_METHOD_LEN 7

bool cwist_http_method_overlong(const char *buf, size_t len) {
    if (!buf) return false;
    size_t i = 0;
    while (i + 1 < len && buf[i] == '\r' && buf[i + 1] == '\n') i += 2;
    if (len - i <= HTTP_MAX_METHOD_LEN) return false;
    for (size_t n = 0; n <= HTTP_MAX_METHOD_LEN; n++) {
        if (!http_is_token_char((unsigned char)buf[i + n])) return false;
    }
    return true;
}

cwist_http_parse_error_t cwist_http_overflow_error(const char *buf, size_t len, size_t limit) {
    if (!buf) return CWIST_HTTP_PARSE_HEADER_OVERFLOW;
    size_t i = 0;
    while (i + 1 < len && buf[i] == '\r' && buf[i + 1] == '\n') i += 2;
    size_t end = len < i + limit ? len : i + limit;
    if (memchr(buf + i, '\n', end - i)) return CWIST_HTTP_PARSE_HEADER_OVERFLOW;
    return CWIST_HTTP_PARSE_URI_TOO_LONG;
}

static bool http_ipv4_is_valid(const char *s, size_t len) {
    size_t pos = 0;
    for (unsigned part = 0; part < 4; part++) {
        if (pos >= len || (part > 0 && s[pos++] != '.')) return false;
        size_t start = pos;
        unsigned value = 0;
        while (pos < len && s[pos] != '.') {
            unsigned char c = (unsigned char)s[pos];
            if (!isdigit(c) || pos - start == 3) return false;
            value = value * 10 + (unsigned)(c - '0');
            pos++;
        }
        if (pos == start || value > 255 || (pos - start > 1 && s[start] == '0')) return false;
    }
    return pos == len;
}

static bool http_ip_literal_is_valid(const char *s, size_t len) {
    if (!s || len == 0) return false;
    if (s[0] == 'v' || s[0] == 'V') {
        size_t pos = 1;
        while (pos < len && isxdigit((unsigned char)s[pos])) pos++;
        if (pos == 1 || pos >= len || s[pos++] != '.' || pos == len) return false;
        for (; pos < len; pos++) {
            unsigned char c = (unsigned char)s[pos];
            if (!isalnum(c) && c != '-' && c != '.' && c != '_' && c != '~' && c != ':' &&
                !strchr("!$&'()*+,;=", c))
                return false;
        }
        return true;
    }

    size_t pos = 0, groups = 0;
    bool compressed = false;
    if (len >= 2 && s[0] == ':' && s[1] == ':') {
        compressed = true;
        pos = 2;
        if (pos == len) return true;
    } else if (s[0] == ':') {
        return false;
    }
    while (pos < len) {
        if (groups >= 8) return false;
        size_t start = pos;
        while (pos < len && s[pos] != ':') pos++;
        size_t segment_len = pos - start;
        if (segment_len == 0) return false;
        if (memchr(s + start, '.', segment_len)) {
            if (pos != len || groups > 6 || !http_ipv4_is_valid(s + start, segment_len))
                return false;
            groups += 2;
            break;
        }
        if (segment_len > 4) return false;
        for (size_t i = start; i < pos; i++) {
            if (!isxdigit((unsigned char)s[i])) return false;
        }
        groups++;
        if (pos == len) break;
        if (pos + 1 < len && s[pos + 1] == ':') {
            if (compressed) return false;
            compressed = true;
            pos += 2;
            if (pos == len) break;
        } else {
            pos++;
            if (pos == len) return false;
        }
    }
    return compressed ? groups < 8 : groups == 8;
}

static bool http_host_is_valid(const char *host, size_t len) {
    if (!host || len == 0) return false;
    size_t pos = 0;
    if (host[0] == '[') {
        const char *close = memchr(host, ']', len);
        if (!close || !http_ip_literal_is_valid(host + 1, (size_t)(close - host - 1))) return false;
        pos = (size_t)(close - host) + 1;
    } else {
        while (pos < len && host[pos] != ':') {
            unsigned char c = (unsigned char)host[pos];
            if (isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~' || c == '!' ||
                c == '$' || c == '&' || c == '\'' || c == '(' || c == ')' || c == '*' || c == '+' ||
                c == ',' || c == ';' || c == '=') {
                pos++;
            } else if (c == '%' && pos + 2 < len && isxdigit((unsigned char)host[pos + 1]) &&
                       isxdigit((unsigned char)host[pos + 2])) {
                pos += 3;
            } else {
                return false;
            }
        }
        if (pos == 0) return false;
    }
    if (pos == len) return true;
    if (host[pos++] != ':') return false;
    /* RFC 3986 section 3.2.3: port = *DIGIT, so "host:" (an empty port) is
     * valid; section 6.2.3 treats it like the scheme's default port. */
    if (pos == len) return true;
    unsigned long port = 0;
    for (; pos < len; pos++) {
        unsigned char c = (unsigned char)host[pos];
        if (!isdigit(c) || port > 65535) return false;
        port = port * 10 + (unsigned long)(c - '0');
    }
    return port >= 1 && port <= 65535;
}

bool cwist_http_host_is_valid(const char *host, size_t len) {
    return http_host_is_valid(host, len);
}

static bool http_header_token_present(const char *value, size_t len, const char *wanted) {
    size_t wanted_len = strlen(wanted);
    size_t pos = 0;
    while (pos < len) {
        while (pos < len && (value[pos] == ' ' || value[pos] == '\t' || value[pos] == ',')) pos++;
        size_t start = pos;
        while (pos < len && value[pos] != ',') pos++;
        size_t end = pos;
        while (end > start && (value[end - 1] == ' ' || value[end - 1] == '\t')) end--;
        if (end - start == wanted_len && strncasecmp(value + start, wanted, wanted_len) == 0)
            return true;
    }
    return false;
}

static bool http_has_bare_lf(const char *buf, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (buf[i] == '\n' && (i == 0 || buf[i - 1] != '\r')) return true;
    }
    return false;
}

/**
 * @brief Validate the combined Transfer-Encoding header list (RFC 9112 section 6.1).
 * Headers are prepended during parsing, so the first TE node found is the
 * last one on the wire and carries the final coding.
 * @return 0 valid, 1 when the final coding is not chunked, 2 when an
 *         unsupported transfer coding is present.
 */
/* Empty Transfer-Encoding list elements tolerated across all TE fields. */
#define HTTP_TE_MAX_EMPTY_ELEMENTS 16

static int http_validate_transfer_encoding(cwist_http_header_node *headers) {
    size_t empty_elements = 0;
    bool seen = false;
    bool final_is_chunked = false;
    bool bad_coding = false;
    size_t chunked_count = 0;
    for (cwist_http_header_node *n = headers; n; n = n->next) {
        if (!n->key || !n->key->data || strcasecmp(n->key->data, "Transfer-Encoding") != 0)
            continue;
        const char *p = (n->value && n->value->data) ? n->value->data : "";
        bool any_token = false;
        bool last_chunked = false;
        while (*p) {
            while (*p == ' ' || *p == '\t') p++;
            const char *tok = p;
            while (*p && *p != ',') p++;
            const char *end = p;
            while (end > tok && (end[-1] == ' ' || end[-1] == '\t')) end--;
            if (end == tok) {
                /* RFC 9110 section 5.6.1.2: a recipient MUST parse and
                 * ignore a reasonable number of empty list elements. */
                if (++empty_elements > HTTP_TE_MAX_EMPTY_ELEMENTS) return 1;
            } else {
                any_token = true;
                /* A token with parameters (e.g. "chunked;x=1") is not chunked. */
                last_chunked = ((size_t)(end - tok) == 7 && strncasecmp(tok, "chunked", 7) == 0);
                if (last_chunked)
                    chunked_count++;
                else
                    bad_coding = true;
            }
            if (!*p) break;
            p++;
        }
        if (!seen) {
            final_is_chunked = any_token && last_chunked;
            seen = true;
        }
    }
    if (!seen) return 0;
    if (!final_is_chunked || chunked_count > 1) return 1;
    if (bad_coding) return 2;
    return 0;
}

/**
 * @brief Find the end of the request header block, skipping empty lines that
 *        precede the request-line (RFC 9112 section 2.2).
 * @return Pointer to the terminating CRLFCRLF, or NULL when it has not
 *         arrived yet.
 */
/* Request header fields accepted in one HTTP/1 header block (the same
 * default as Apache's LimitRequestFields). */
#define HTTP_MAX_REQUEST_HEADER_FIELDS 100

static const char *http_find_header_end(const char *buf, size_t len) {
    size_t start = 0;
    while (start + 1 < len && buf[start] == '\r' && buf[start + 1] == '\n') start += 2;
    if (start >= len) return NULL;
    return cwist_simd_find_crlfcrlf(buf + start, len - start);
}

/**
 * @brief http_find_header_end() resuming a search an earlier turn left off.
 *
 * @p lead holds where the leading empty lines ended and @p scanned how many
 * bytes were already searched; both are updated for the next call. The
 * bytes before @p scanned must be unchanged since that search.
 */
static const char *http_find_header_end_resume(const char *buf, size_t len, size_t *lead,
                                               size_t *scanned) {
    size_t start = *lead;
    while (start + 1 < len && buf[start] == '\r' && buf[start + 1] == '\n') start += 2;
    *lead = start;
    if (start >= len) return NULL;
    /* A terminator may straddle the old end: back up three bytes. */
    size_t from = *scanned > start + 3 ? *scanned - 3 : start;
    const char *end = cwist_simd_find_crlfcrlf(buf + from, len - from);
    *scanned = len;
    return end;
}

/* http_has_bare_lf() over [from, len); buf[from - 1] is still consulted. */
static bool http_has_bare_lf_from(const char *buf, size_t len, size_t from) {
    for (size_t i = from; i < len; i++) {
        if (buf[i] == '\n' && (i == 0 || buf[i - 1] != '\r')) return true;
    }
    return false;
}

static const char *http_find_crlf(const char *buf, size_t len) {
    size_t pos = 0;
    while (pos + 1 < len) {
        const char *cr = (const char *)memchr(buf + pos, '\r', len - pos - 1);
        if (!cr) return NULL;
        if (cr[1] == '\n') return cr;
        pos = (size_t)(cr - buf) + 1;
    }
    return NULL;
}

/**
 * @brief Parse one chunk-size line (hex digits plus optional chunk extensions).
 * @return 0 on success, -1 on syntax error, -2 when the size exceeds CWIST_HTTP_MAX_BODY_SIZE.
 */
static int http_parse_chunk_size(const char *line, size_t len, size_t *out_size) {
    size_t value = 0, pos = 0;
    bool overflow = false;
    while (pos < len && line[pos] != ';' && line[pos] != ' ' && line[pos] != '\t') {
        unsigned char c = (unsigned char)line[pos];
        unsigned int digit;
        if (c >= '0' && c <= '9')
            digit = c - '0';
        else if (c >= 'a' && c <= 'f')
            digit = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            digit = c - 'A' + 10;
        else
            return -1;
        if (overflow || value > (CWIST_HTTP_MAX_BODY_SIZE - digit) / 16)
            overflow = true;
        else
            value = value * 16 + digit;
        ++pos;
    }
    if (pos == 0) return -1;
    while (pos < len) {
        while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) pos++;
        if (pos >= len || line[pos++] != ';') return -1;
        while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) pos++;
        size_t name_start = pos;
        while (pos < len && http_is_token_char((unsigned char)line[pos])) pos++;
        if (pos == name_start) return -1;
        while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) pos++;
        if (pos < len && line[pos] == '=') {
            pos++;
            while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) pos++;
            if (pos < len && line[pos] == '"') {
                pos++;
                bool closed = false;
                while (pos < len) {
                    unsigned char c = (unsigned char)line[pos++];
                    if (c == '"') {
                        closed = true;
                        break;
                    }
                    if (c == '\\') {
                        if (pos >= len) return -1;
                        c = (unsigned char)line[pos++];
                    }
                    if ((c < 0x20 && c != '\t') || c == 0x7f) return -1;
                }
                if (!closed) return -1;
            } else {
                size_t value_start = pos;
                while (pos < len && http_is_token_char((unsigned char)line[pos])) pos++;
                if (pos == value_start) return -1;
            }
            while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) pos++;
        }
        if (pos < len && line[pos] != ';' && line[pos] != ' ' && line[pos] != '\t') return -1;
    }
    if (overflow) return -2;
    *out_size = value;
    return 0;
}

static bool http_trailer_line_is_valid(const char *line, size_t len) {
    if (!line || len == 0 || line[0] == ' ' || line[0] == '\t') return false;
    const char *colon = memchr(line, ':', len);
    if (!colon || colon == line) return false;
    for (const char *p = line; p < colon; p++) {
        if (!http_is_token_char((unsigned char)*p)) return false;
    }
    const char *value = colon + 1;
    const char *end = line + len;
    while (value < end && (*value == ' ' || *value == '\t')) value++;
    while (end > value && (end[-1] == ' ' || end[-1] == '\t')) end--;
    for (const char *p = value; p < end; p++) {
        unsigned char c = (unsigned char)*p;
        if ((c < 0x20 && c != '\t') || c == 0x7f) return false;
    }
    return true;
}

/**
 * @brief Append a decoded chunk to the body being assembled.
 *
 * cwist_sstring_append_len() reports a failed allocation on the JSON error
 * channel, where err_i8 stays 0, so the result is checked with
 * cwist_error_is_ok() and the error payload is released.
 */
static bool http_chunk_append(cwist_sstring *out, const char *data, size_t len) {
    cwist_error_t err = cwist_sstring_append_len(out, data, len);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    return ok;
}

/**
 * @brief Decode a complete Transfer-Encoding: chunked body from an in-memory slice.
 * @return 0 on success, -1 on syntax/truncation/allocation error, -2 on body size overflow.
 */
static int http_decode_chunked_body_mem(const char *src, size_t src_len, cwist_sstring *out) {
    size_t pos = 0;
    while (1) {
        if (pos >= src_len) return -1;
        const char *crlf = http_find_crlf(src + pos, src_len - pos);
        if (!crlf) return -1;
        size_t line_len = (size_t)(crlf - (src + pos));
        size_t chunk_size = 0;
        int parse_rc = http_parse_chunk_size(src + pos, line_len, &chunk_size);
        if (parse_rc != 0) return parse_rc;
        pos += line_len + 2;

        if (chunk_size == 0) {
            size_t trailer_bytes = 0;
            for (;;) {
                if (src_len - pos < 2) return -1;
                if (src[pos] == '\r' && src[pos + 1] == '\n') {
                    return 0;
                }
                const char *tcrlf = http_find_crlf(src + pos, src_len - pos);
                if (!tcrlf) return -1;
                size_t tlen = (size_t)(tcrlf - (src + pos));
                if (!http_trailer_line_is_valid(src + pos, tlen)) return -1;
                trailer_bytes += tlen + 2;
                if (trailer_bytes > CWIST_HTTP_READ_BUFFER_SIZE) return -1;
                pos += tlen + 2;
            }
        }

        if (chunk_size > CWIST_HTTP_MAX_BODY_SIZE ||
            out->size > CWIST_HTTP_MAX_BODY_SIZE - chunk_size) {
            return -2;
        }
        if (src_len - pos < chunk_size + 2) return -1;
        if (src[pos + chunk_size] != '\r' || src[pos + chunk_size + 1] != '\n') return -1;
        if (!http_chunk_append(out, src + pos, chunk_size)) return -1;
        pos += chunk_size + 2;
    }
}

/**
 * @brief Internal helper to parse request when header_end is already known.
 * On NULL return, *err_out (when given) says whether the client deserves a
 * 4xx/5xx response or a quiet close (CWIST_HTTP_PARSE_EOF).
 */
static cwist_http_request *
cwist_http_parse_request_with_header_end(const char *raw_request, size_t raw_len,
                                         const char *header_end, bool headers_only,
                                         cwist_http_parse_error_t *err_out) {
    if (!raw_request || !header_end) return NULL;

    const char *absolute_authority = NULL;
    size_t absolute_authority_len = 0;
    const char *line_start = raw_request;
    /* RFC 9112 section 2.2: ignore empty lines received before the
     * request-line (clients may send a stray CRLF after a request body). */
    while (line_start + 1 < header_end && line_start[0] == '\r' && line_start[1] == '\n')
        line_start += 2;
    const char *line_end = cwist_simd_find_crlf(line_start, (size_t)(header_end - line_start + 2));
    if (!line_end || line_end > header_end) {
        if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
        return NULL;
    }

    cwist_http_request *req = cwist_http_request_create();
    if (!req) {
        if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
        return NULL;
    }

    // Fast path for root GET / HTTP/1.1\r\n
    if (line_end - line_start == 14 && line_start[0] == 'G' && line_start[1] == 'E' &&
        line_start[2] == 'T' && line_start[3] == ' ' && line_start[4] == '/' &&
        line_start[5] == ' ' && line_start[6] == 'H' && line_start[7] == 'T' &&
        line_start[8] == 'T' && line_start[9] == 'P' && line_start[10] == '/' &&
        line_start[11] == '1' && line_start[12] == '.' && line_start[13] == '1') {
        req->method = CWIST_HTTP_GET;
        cwist_sstring_borrow(req->path, "/", 1);
        cwist_sstring_borrow(req->query, "", 0);
        cwist_sstring_borrow(req->version, "HTTP/1.1", 8);
        req->keep_alive = true;
    } else {
        // 1. Request Line (Optimized: SIMD space search)
        const char *sp1 = cwist_simd_find_char(line_start, (size_t)(line_end - line_start), ' ');
        if (!sp1 || sp1 > line_end) {
            cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
            return NULL;
        }
        const char *sp2 = cwist_simd_find_char(sp1 + 1, (size_t)(line_end - (sp1 + 1)), ' ');
        if (!sp2 || sp2 > line_end) {
            cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
            return NULL;
        }

        size_t method_len = (size_t)(sp1 - line_start);
        for (size_t i = 0; i < method_len; i++) {
            if (!http_is_token_char((unsigned char)line_start[i])) goto malformed_request;
        }
        req->method = cwist_http_string_to_method_len(line_start, method_len);

        const char *path_start = sp1 + 1;
        const char *path_end = sp2;
        size_t target_len = (size_t)(path_end - path_start);
        if (target_len == 0 || memchr(path_start, '#', target_len)) goto malformed_request;
        /* RFC 9112 section 3: an invalid request-line SHOULD get 400.
         * Octets above 0x7e and the backslash are outside the URI grammar
         * (RFC 3986 sections 2 and 3.3). Some servers read a backslash as
         * a path separator, and recipients differ on whether raw non-ASCII
         * octets are encoded, passed on or refused, so a request behind
         * the reverse proxy could be routed differently here and upstream.
         * Other printable octets outside the grammar ("|", "{", "^", ...)
         * are still accepted: common clients send them unencoded in
         * queries. A "%" must start a pct-encoded triplet (RFC 3986
         * section 2.1), as the HTTP/2 and HTTP/3 :path check requires. */
        for (size_t i = 0; i < target_len; i++) {
            unsigned char c = (unsigned char)path_start[i];
            if (c < 0x20 || c >= 0x7f || c == '\\') goto malformed_request;
            if (c == '%' && (i + 2 >= target_len || !isxdigit((unsigned char)path_start[i + 1]) ||
                             !isxdigit((unsigned char)path_start[i + 2])))
                goto malformed_request;
        }
        if (path_start[0] != '/' &&
            !(target_len == 1 && path_start[0] == '*' && req->method == CWIST_HTTP_OPTIONS) &&
            req->method != CWIST_HTTP_CONNECT) {
            const char *scheme = path_start;
            const char *scheme_end = NULL;
            for (size_t i = 0; i < target_len; i++) {
                if (path_start[i] == ':' && i + 2 < target_len && path_start[i + 1] == '/' &&
                    path_start[i + 2] == '/') {
                    scheme_end = path_start + i;
                    break;
                }
                unsigned char c = (unsigned char)path_start[i];
                if ((i == 0 && !isalpha(c)) ||
                    (i > 0 && !isalnum(c) && c != '+' && c != '-' && c != '.'))
                    goto malformed_request;
            }
            if (!scheme_end || scheme_end == scheme) goto malformed_request;
            absolute_authority = scheme_end + 3;
            const char *authority_end = absolute_authority;
            while (authority_end < path_end && *authority_end != '/' && *authority_end != '?')
                authority_end++;
            absolute_authority_len = (size_t)(authority_end - absolute_authority);
            if (!http_host_is_valid(absolute_authority, absolute_authority_len))
                goto malformed_request;
            path_start = authority_end;
        }

        if (req->method == CWIST_HTTP_CONNECT) {
            size_t authority_len = (size_t)(path_end - path_start);
            bool has_port = false;
            if (http_host_is_valid(path_start, authority_len)) {
                if (path_start[0] == '[') {
                    const char *close = memchr(path_start, ']', authority_len);
                    has_port = close && (size_t)(close - path_start) + 2 < authority_len &&
                               close[1] == ':';
                } else {
                    /* RFC 9110 section 9.3.6: CONNECT names the port; an
                     * empty one ("host:") is not enough here. */
                    const char *colon = memchr(path_start, ':', authority_len);
                    has_port = colon && colon + 1 < path_end;
                }
            }
            if (!has_port) goto malformed_request;
        }
        const char *query_sep =
            (const char *)memchr(path_start, '?', (size_t)(path_end - path_start));
        bool absolute_root = absolute_authority && path_start == path_end;
        if (query_sep) {
            bool absolute_query_root = absolute_authority && query_sep == path_start;
            cwist_http_sstring_assign_arena(
                req->path, (cwist_arena_t *)req->arena, absolute_query_root ? "/" : path_start,
                absolute_query_root ? 1 : (size_t)(query_sep - path_start));
            cwist_http_sstring_assign_arena(req->query, (cwist_arena_t *)req->arena, query_sep + 1,
                                            (size_t)(path_end - (query_sep + 1)));
            req->query_params = cwist_query_map_create_in_arena(req->arena);
            if (req->query_params) {
                /* Intended behavior (#753, #1590): any %00 in the query fails
                 * the whole request with 400, even in a parameter the handler
                 * never reads. Dropping or flagging only that pair would let
                 * this server and an upstream that receives the raw query
                 * (reverse proxy) disagree about what the request carries. */
                if (cwist_query_map_parse_checked(req->query_params, req->query->data) != 0) {
                    cwist_http_request_destroy(req);
                    if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
                    return NULL;
                }
            }
        } else {
            cwist_http_sstring_assign_arena(req->path, (cwist_arena_t *)req->arena,
                                            absolute_root ? "/" : path_start,
                                            absolute_root ? 1 : (size_t)(path_end - path_start));
            cwist_http_sstring_assign_arena(req->query, (cwist_arena_t *)req->arena, "", 0);
        }

        size_t ver_len = (size_t)(line_end - (sp2 + 1));
        const char *ver_start = sp2 + 1;
        /* HTTP-version = "HTTP/" DIGIT "." DIGIT (RFC 9112 section 2.3). */
        bool version_syntax = ver_len == 8 && memcmp(ver_start, "HTTP/", 5) == 0 &&
                              ver_start[5] >= '0' && ver_start[5] <= '9' && ver_start[6] == '.' &&
                              ver_start[7] >= '0' && ver_start[7] <= '9';
        if (!version_syntax) {
            cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
            return NULL;
        }
        if (ver_start[5] != '1') {
            cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_VERSION_UNSUPPORTED;
            return NULL;
        }
        if (ver_start[7] == '0') {
            req->keep_alive = false;
            cwist_sstring_borrow(req->version, "HTTP/1.0", 8);
        } else {
            /* RFC 9110 section 2.5: a higher minor version is processed as
             * the highest one implemented, HTTP/1.1. */
            req->keep_alive = true;
            cwist_sstring_borrow(req->version, "HTTP/1.1", 8);
        }
    }

    // 2. Headers (SIMD colon and CRLF scanning + SWAR)
    /* RFC 9110/9112 validation state tracked during the single header pass. */
    bool has_host = false, host_dup = false, host_empty = false, host_bad = false;
    bool cl_seen = false, cl_bad = false;
    size_t cl_value = 0;
    bool te_seen = false;
    bool expect_100 = false, expect_bad = false;
    bool connection_close = false, connection_keep_alive = false;
    const char *ctype_value = NULL; /* first Content-Type value, in raw_request */
    size_t ctype_len = 0;
    const bool is_http11 = req->version->data && req->version->size == 8 &&
                           memcmp(req->version->data, "HTTP/1.1", 8) == 0;

    line_start = line_end + 2;
    size_t field_count = 0;
    while (line_start < header_end) {
        line_end = cwist_simd_find_crlf(line_start, (size_t)(header_end + 2 - line_start));
        if (!line_end || line_end == line_start) break;
        /* Every field is a list node every lookup walks: bound the count
         * and answer 431 (RFC 6585 section 5) past it (#1590). */
        if (++field_count > HTTP_MAX_REQUEST_HEADER_FIELDS) {
            cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_HEADER_OVERFLOW;
            return NULL;
        }

        if (*line_start == ' ' || *line_start == '\t') goto malformed_request;
        const char *colon = cwist_simd_find_char(line_start, (size_t)(line_end - line_start), ':');
        if (!colon) goto malformed_request;
        if (colon) {
            size_t key_len = colon - line_start;
            bool valid_name = key_len > 0;
            for (size_t i = 0; i < key_len; i++) {
                if (!cwist_http_tchar_lut[(unsigned char)line_start[i]]) {
                    valid_name = false;
                    break;
                }
            }
            if (!valid_name) goto malformed_request;
            const char *val_start = colon + 1;
            while (val_start < line_end && (*val_start == ' ' || *val_start == '\t')) val_start++;
            size_t val_len = line_end - val_start;
            /* RFC 9110 section 5.5: trailing OWS is not part of the value. */
            while (val_len > 0 && (val_start[val_len - 1] == ' ' || val_start[val_len - 1] == '\t'))
                val_len--;
            for (size_t i = 0; i < val_len; i++) {
                if (!cwist_http_field_val_lut[(unsigned char)val_start[i]]) goto malformed_request;
            }

            cwist_error_t herr =
                cwist_http_header_add_ex_len(&req->headers, (cwist_arena_t *)req->arena, line_start,
                                             key_len, val_start, val_len);
            bool header_ok = cwist_error_is_ok(&herr);
            cwist_error_dispose(&herr);
            if (!header_ok) {
                /* Out of memory: dropping the header could hide Host or
                 * Content-Length from the checks below, so give up quietly as
                 * cwist_http_request_create() failure does. */
                cwist_http_request_destroy(req);
                if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                return NULL;
            }

            char k0 = line_start[0];
            if (key_len == 10 && (k0 == 'C' || k0 == 'c')) {
                if (strncasecmp(line_start, "Connection", 10) == 0) {
                    if (http_header_token_present(val_start, val_len, "close"))
                        connection_close = true;
                    if (http_header_token_present(val_start, val_len, "keep-alive"))
                        connection_keep_alive = true;
                }
            } else if (key_len == 14 && (k0 == 'C' || k0 == 'c')) {
                if (strncasecmp(line_start, "Content-Length", 14) == 0) {
                    /* RFC 9112 section 6.3: strict digits-only parse; duplicate CL is
                     * idempotent only when every value matches. */
                    size_t vlen = val_len;
                    while (vlen > 0 && (val_start[vlen - 1] == ' ' || val_start[vlen - 1] == '\t'))
                        vlen--;
                    if (vlen == 0) {
                        cl_bad = true;
                    } else {
                        size_t len = 0;
                        bool valid = true;
                        for (size_t i = 0; i < vlen; i++) {
                            if (val_start[i] >= '0' && val_start[i] <= '9') {
                                if (len > (SIZE_MAX - 9) / 10) {
                                    valid = false;
                                    break;
                                }
                                len = len * 10 + (size_t)(val_start[i] - '0');
                            } else {
                                valid = false;
                                break;
                            }
                        }
                        if (!valid) {
                            cl_bad = true;
                        } else {
                            if (cl_seen && cl_value != len) cl_bad = true;
                            cl_seen = true;
                            cl_value = len;
                            req->content_length = len;
                        }
                    }
                }
            } else if (key_len == 12 && (k0 == 'C' || k0 == 'c')) {
                if (strncasecmp(line_start, "Content-Type", 12) == 0) {
                    /* RFC 9110 sections 5.3 and 8.3: Content-Type is a
                     * singleton field. Two lines with different values give
                     * the application, and any upstream the request is
                     * forwarded to, two ways to read the content; identical
                     * repeats are harmless and still accepted. */
                    if (ctype_value &&
                        (ctype_len != val_len || memcmp(ctype_value, val_start, val_len) != 0))
                        goto malformed_request;
                    ctype_value = val_start;
                    ctype_len = val_len;
                }
            } else if (key_len == 4 && (k0 == 'H' || k0 == 'h')) {
                if (strncasecmp(line_start, "Host", 4) == 0) {
                    if (has_host) host_dup = true;
                    has_host = true;
                    size_t vlen = val_len;
                    while (vlen > 0 && (val_start[vlen - 1] == ' ' || val_start[vlen - 1] == '\t'))
                        vlen--;
                    if (vlen == 0) {
                        host_empty = true;
                    } else if (!http_host_is_valid(val_start, vlen)) {
                        host_bad = true;
                    }
                }
            } else if (key_len == 17 && (k0 == 'T' || k0 == 't')) {
                if (strncasecmp(line_start, "Transfer-Encoding", 17) == 0) te_seen = true;
            } else if (key_len == 6 && (k0 == 'E' || k0 == 'e')) {
                if (strncasecmp(line_start, "Expect", 6) == 0) {
                    /* RFC 9110 section 10.1.1: only the 100-continue expectation is
                     * supported; record it here so the receive paths need no
                     * second header walk. */
                    size_t vlen = val_len;
                    while (vlen > 0 && (val_start[vlen - 1] == ' ' || val_start[vlen - 1] == '\t'))
                        vlen--;
                    if (vlen == 12 && strncasecmp(val_start, "100-continue", 12) == 0) {
                        expect_100 = true;
                    } else {
                        expect_bad = true;
                    }
                }
            }
        }
        line_start = line_end + 2;
    }

    /* RFC 9112 section 3.2: HTTP/1.1 requests must carry exactly one valid Host.
     * An empty value is valid syntax (uri-host may be an empty reg-name); it
     * is refused for origin-form, which then has no authority, but with an
     * absolute-form target section 3.2.2 has the server ignore Host and use
     * the target's authority instead. */
    if ((is_http11 && !has_host) ||
        (has_host && (host_dup || (host_empty && !absolute_authority) || host_bad)))
        goto malformed_request;
    if (cl_bad) goto malformed_request;
    if (cl_seen && cl_value > CWIST_HTTP_MAX_BODY_SIZE) {
        cwist_http_request_destroy(req);
        if (err_out) *err_out = CWIST_HTTP_PARSE_BODY_TOO_LARGE;
        return NULL;
    }
    if (connection_close) {
        req->keep_alive = false;
    } else if (connection_keep_alive) {
        req->keep_alive = true;
    }
    if (te_seen) {
        /* RFC 9112 section 6.3: TE and CL together are a request-smuggling vector. */
        if (cl_seen || !is_http11) goto malformed_request;
        int tev = http_validate_transfer_encoding(req->headers);
        if (tev != 0) {
            cwist_http_request_destroy(req);
            if (err_out)
                *err_out =
                    (tev == 1) ? CWIST_HTTP_PARSE_MALFORMED : CWIST_HTTP_PARSE_TE_UNSUPPORTED;
            return NULL;
        }
    }
    /* RFC 9110 section 10.1.1: only the 100-continue expectation is supported. */
    if (expect_bad) {
        cwist_http_request_destroy(req);
        if (err_out) *err_out = CWIST_HTTP_PARSE_EXPECT_FAILED;
        return NULL;
    }
    req->te_chunked_seen = te_seen;
    /* RFC 9110 section 10.1.1: a 100-continue expectation in an HTTP/1.0
     * request is ignored, and section 15.2 forbids 1xx to HTTP/1.0 clients. */
    req->expect_100_seen = expect_100 && is_http11;
    if (absolute_authority) {
        /* RFC 9112 section 3.2.2: the target authority replaces Host, and
         * stands in for it when an HTTP/1.0 request sent none. */
        bool host_set = false;
        for (cwist_http_header_node *n = req->headers; n; n = n->next) {
            if (n->key && n->key->data && strcasecmp(n->key->data, "Host") == 0) {
                cwist_http_sstring_assign_arena(n->value, (cwist_arena_t *)req->arena,
                                                absolute_authority, absolute_authority_len);
                host_set = true;
                break;
            }
        }
        if (!host_set) {
            cwist_error_t herr =
                cwist_http_header_add_ex_len(&req->headers, (cwist_arena_t *)req->arena, "Host", 4,
                                             absolute_authority, absolute_authority_len);
            bool header_ok = cwist_error_is_ok(&herr);
            cwist_error_dispose(&herr);
            if (!header_ok) {
                cwist_http_request_destroy(req);
                if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                return NULL;
            }
        }
    }

    if (!headers_only) {
        const char *body_start = header_end + 4;
        size_t available = raw_len - (size_t)(body_start - raw_request);
        if (te_seen) {
            int crc = http_decode_chunked_body_mem(body_start, available, req->body);
            if (crc != 0) {
                cwist_http_request_destroy(req);
                if (err_out)
                    *err_out = (crc == -2) ? CWIST_HTTP_PARSE_BODY_TOO_LARGE
                                           : CWIST_HTTP_PARSE_MALFORMED;
                return NULL;
            }
            req->content_length = req->body->size;
        } else if (cl_seen) {
            if (req->content_length > CWIST_HTTP_MAX_BODY_SIZE) {
                cwist_http_request_destroy(req);
                if (err_out) *err_out = CWIST_HTTP_PARSE_BODY_TOO_LARGE;
                return NULL;
            }
            if (available < req->content_length) {
                cwist_http_request_destroy(req);
                if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
                return NULL;
            }
            if (req->content_length > 0) {
                cwist_error_t berr = cwist_http_sstring_assign_arena(
                    req->body, (cwist_arena_t *)req->arena, body_start, req->content_length);
                bool ok = cwist_error_is_ok(&berr);
                cwist_error_dispose(&berr);
                if (!ok) {
                    cwist_http_request_destroy(req);
                    if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                    return NULL;
                }
            }
        } else if (available > 0) {
            if (available > CWIST_HTTP_MAX_BODY_SIZE) {
                cwist_http_request_destroy(req);
                if (err_out) *err_out = CWIST_HTTP_PARSE_BODY_TOO_LARGE;
                return NULL;
            }
            cwist_error_t berr = cwist_http_sstring_assign_arena(
                req->body, (cwist_arena_t *)req->arena, body_start, available);
            bool ok = cwist_error_is_ok(&berr);
            cwist_error_dispose(&berr);
            if (!ok) {
                cwist_http_request_destroy(req);
                if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                return NULL;
            }
        }
    }

    if (err_out) *err_out = CWIST_HTTP_PARSE_OK;
    return req;

malformed_request:
    cwist_http_request_destroy(req);
    if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
    return NULL;
}

/**
 * @brief Parse a NUL-terminated raw HTTP request buffer.
 * @return Parsed request, or NULL when no header terminator exists.
 */
cwist_http_request *cwist_http_parse_request(const char *raw_request) {
    if (!raw_request) return NULL;
    size_t raw_len = strlen(raw_request);
    const char *header_end = http_find_header_end(raw_request, raw_len);
    if (!header_end) return NULL;
    return cwist_http_parse_request_with_header_end(raw_request, raw_len, header_end, false, NULL);
}

/**
 * @brief Parse a raw HTTP request buffer with an explicit length.
 * @return Parsed request, or NULL when no header terminator exists.
 */
cwist_http_request *cwist_http_parse_request_len(const char *buf, size_t len) {
    if (!buf || len == 0) return NULL;
    const char *header_end = http_find_header_end(buf, len);
    if (!header_end) return NULL;
    return cwist_http_parse_request_with_header_end(buf, len, header_end, false, NULL);
}

cwist_http_request *cwist_http_parse_request_block(const char *buf, size_t header_len,
                                                   const char *header_end,
                                                   cwist_http_parse_error_t *err_out) {
    return cwist_http_parse_request_with_header_end(buf, header_len, header_end, true, err_out);
}

/**
 * @brief Serialize a full response (headers + body) into a heap buffer.
 *
 * Streaming responses are auto-finalized so the chunked terminator is
 * present even when the handler skipped cwist_http_response_stream_end().
 * @return 0 with @p out and @p out_len set, or -1 (invalid input, a file-stream
 *         body whose status permits content, or allocation failure).
 */
int cwist_http_response_serialize(cwist_http_response *res, char **out, size_t *out_len) {
    if (!res || !out || !out_len) return -1;
    const bool bodyless = CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code);
    if (!bodyless && res->use_file_stream) return -1; /* streaming bodies need a socket */
    /* Chunked framing was appended at write time; auto-finalize so the
     * terminator is present even when the handler skipped end(). */
    cwist_http_response_stream_finalize(res);

    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    size_t header_len = serialize_headers(res, header_buf, sizeof(header_buf));
    if (header_len == 0) return -1;

    const void *body = NULL;
    size_t body_len = 0;
    if (!bodyless) {
        cwist_http_response_body_view(res, &body, &body_len);
        if (body_len > 0 && !body) return -1;
    }

    if (body_len > SIZE_MAX - header_len - 1) return -1;
    char *buf = (char *)cwist_alloc(header_len + body_len + 1);
    if (!buf) return -1;
    memcpy(buf, header_buf, header_len);
    if (body_len) memcpy(buf + header_len, body, body_len);
    buf[header_len + body_len] = '\0';
    *out = buf;
    *out_len = header_len + body_len;
    return 0;
}

/* --- Streaming producer (issue #201 Phase 1) ------------------------------ */

/**
 * @brief Body bytes a socket or TLS send path writes after the head.
 *
 * A producer stream (#1552) has its framed chunks in stream_buf, not in
 * body (stream_begin() emptied that): the view is whatever stream_buf
 * holds past stream_flushed. Otherwise it is the pointer body or body.
 */
void cwist_http_response_body_view(const cwist_http_response *res, const void **ptr, size_t *len) {
    *ptr = NULL;
    *len = 0;
    if (res->stream_mode) {
        if (res->stream_buf && res->stream_buf->data &&
            res->stream_buf->size > res->stream_flushed) {
            *ptr = res->stream_buf->data + res->stream_flushed;
            *len = res->stream_buf->size - res->stream_flushed;
        }
    } else if (res->is_ptr_body) {
        *ptr = res->ptr_body;
        *len = res->ptr_body_len;
    } else if (res->body && res->body->data) {
        *ptr = res->body->data;
        *len = res->body->size;
    }
}

/**
 * @brief Terminate a producer stream the handler left open, before a send
 *        path serializes the head.
 *
 * The socket and TLS servers send a stream as one buffered chunked body, so
 * the terminating chunk must be in stream_buf first. When it cannot be
 * appended, keep-alive is turned off so the truncated body is delimited by
 * the close instead of desynchronizing the next response.
 * @return false when the terminator could not be appended.
 */
bool cwist_http_response_stream_finalize(cwist_http_response *res) {
    if (!res || !res->stream_mode || res->stream_ended) return true;
    if (cwist_http_response_stream_end(res) == 0) return true;
    res->keep_alive = false;
    return false;
}

/** Push everything stream_buf holds past stream_flushed to the live sink,
 * serializing the head first (with Transfer-Encoding: chunked) on the first
 * call. Returns 0 on success, -1 when the sink rejects a write. */
static int cwist_response_stream_flush(cwist_http_response *res) {
    if (!res->stream_sink) return 0;
    if (!res->stream_head_sent) {
        char head_buf[CWIST_HTTP_MAX_HEADER_SIZE];
        char *head_heap = NULL;
        size_t head_len =
            cwist_http_serialize_headers_alloc(res, head_buf, sizeof(head_buf), &head_heap);
        int sink_rc = head_len == 0 ? -1
                                    : res->stream_sink(res->stream_sink_ctx,
                                                       head_heap ? head_heap : head_buf, head_len);
        cwist_free(head_heap);
        if (sink_rc != 0) return -1;
        res->stream_head_sent = true;
        if (!res->stream_mode) return -1;
    }
    size_t pending = res->stream_buf ? res->stream_buf->size - res->stream_flushed : 0;
    if (pending > 0) {
        if (res->stream_sink(res->stream_sink_ctx, res->stream_buf->data + res->stream_flushed,
                             pending) != 0)
            return -1;
        /* The sink owns those bytes now: compact so a long stream keeps
         * only its unsent tail in memory (#1552). The capacity is reused. */
        res->stream_buf->size = 0;
        if (res->stream_buf->data) res->stream_buf->data[0] = '\0';
        res->stream_flushed = 0;
    }
    return 0;
}

/**
 * @brief Switch a response to streaming mode.
 *
 * HTTP/1.1 uses chunked framing. HTTP/1.0 writes raw bytes and closes the
 * connection to delimit the body. Incompatible with pointer or file bodies.
 * @return 0 on success, -1 otherwise.
 */
int cwist_http_response_stream_begin(cwist_http_response *res) {
    if (!res || res->stream_mode || res->is_ptr_body || res->use_file_stream) return -1;
    res->stream_mode = true;
    if (res->version && res->version->data && res->version->size == 8 &&
        memcmp(res->version->data, "HTTP/1.0", 8) == 0)
        res->keep_alive = false;
    /* A body assigned before begin is discarded: streaming owns the
     * payload from here on. */
    if (res->body) res->body->size = 0; /* discard any body assigned before begin */
    return 0;
}

/**
 * @brief Append one data chunk to a streaming response.
 *
 * Frames the chunk (hex length prefix / CRLF suffix) and flushes through the
 * sink. A sink failure marks the stream failed.
 * @return 0 on success, -1 on error.
 */
int cwist_http_response_stream_write(cwist_http_response *res, const char *data, size_t len) {
    if (!res || !res->stream_mode || res->stream_ended) return -1;
    if (!data) return -1;
    if (CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code)) {
        if (cwist_response_stream_flush(res) != 0) {
            res->stream_failed = true;
            return -1;
        }
        return 0;
    }
    if (len == 0) return 0; /* an empty chunk is the terminator; never emit one mid-stream */
    if (!res->stream_buf) {
        res->stream_buf = cwist_http_sstring_create(res->arena);
        if (!res->stream_buf) {
            res->stream_failed = true;
            return -1;
        }
    }
    size_t saved_size = res->stream_buf->size;
    bool http10 = res->version && res->version->data && res->version->size == 8 &&
                  memcmp(res->version->data, "HTTP/1.0", 8) == 0;
    cwist_error_t append_err;
    if (http10) {
        append_err = cwist_sstring_append_len(res->stream_buf, data, len);
    } else {
        char frame_hdr[24];
        size_t frame_hdr_len = http_format_chunk_hdr(len, frame_hdr);
        append_err = cwist_sstring_append_len(res->stream_buf, frame_hdr, frame_hdr_len);
        if (cwist_error_is_ok(&append_err)) {
            cwist_error_dispose(&append_err);
            append_err = cwist_sstring_append_len(res->stream_buf, data, len);
        }
        if (cwist_error_is_ok(&append_err)) {
            cwist_error_dispose(&append_err);
            append_err = cwist_sstring_append_len(res->stream_buf, "\r\n", 2);
        }
    }
    if (!cwist_error_is_ok(&append_err)) {
        cwist_error_dispose(&append_err);
        res->stream_buf->size = saved_size;
        if (res->stream_buf->data) res->stream_buf->data[saved_size] = '\0';
        res->stream_failed = true;
        return -1;
    }
    cwist_error_dispose(&append_err);
    if (cwist_response_stream_flush(res) != 0) {
        res->stream_failed = true;
        return -1;
    }
    return 0;
}

/**
 * @brief Terminate a streaming response and flush.
 *
 * HTTP/1.1 writes the final zero-length chunk. HTTP/1.0 needs no trailer.
 * @return 0 on success, -1 on error.
 */
int cwist_http_response_stream_end(cwist_http_response *res) {
    if (!res || !res->stream_mode || res->stream_ended) return -1;
    if (CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code)) {
        res->stream_ended = true;
        if (cwist_response_stream_flush(res) != 0) {
            res->stream_failed = true;
            return -1;
        }
        return 0;
    }
    bool http10 = res->version && res->version->data && res->version->size == 8 &&
                  memcmp(res->version->data, "HTTP/1.0", 8) == 0;
    if (!http10) {
        if (!res->stream_buf) {
            res->stream_buf = cwist_http_sstring_create(res->arena);
            if (!res->stream_buf) {
                res->stream_failed = true;
                return -1;
            }
        }
        size_t saved_size = res->stream_buf->size;
        cwist_error_t end_err = cwist_sstring_append_len(res->stream_buf, "0\r\n\r\n", 5);
        if (!cwist_error_is_ok(&end_err)) {
            cwist_error_dispose(&end_err);
            res->stream_buf->size = saved_size;
            if (res->stream_buf->data) res->stream_buf->data[saved_size] = '\0';
            res->stream_failed = true;
            return -1;
        }
        cwist_error_dispose(&end_err);
    }
    if (cwist_response_stream_flush(res) != 0) {
        res->stream_failed = true;
        return -1;
    }
    res->stream_ended = true;
    return 0;
}

#ifndef CWIST_PLATFORM_NO_SOCKETS /* socket receive (blocking and reactor) */
/**
 * @brief Blocking read and reassembly of a chunked transfer-encoded body.
 *
 * Consumes the chunked message from buf (recv/poll as needed), compacts the
 * leftover bytes to the buffer head, and appends decoded chunks to @p out.
 * @return 0 on success, -1 on malformed framing, overflow, or I/O error.
 */
static long http_monotonic_elapsed_ms(const struct timespec *since) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - since->tv_sec) * 1000L + (now.tv_nsec - since->tv_nsec) / 1000000L;
}

#define HTTP_BODY_PROGRESS_MIN 4096u

#if defined(MSG_DONTWAIT)
#define HTTP_RECV_NB_FLAG MSG_DONTWAIT
#else
#define HTTP_RECV_NB_FLAG 0
#endif

typedef struct {
    struct timespec window_start;
    size_t window_bytes;
} http_body_progress_t;

static void http_body_progress_init(http_body_progress_t *p) {
    clock_gettime(CLOCK_MONOTONIC, &p->window_start);
    p->window_bytes = 0;
}

static long http_body_progress_remaining_ms(const http_body_progress_t *p) {
    return (long)CWIST_HTTP_BODY_IDLE_TIMEOUT_MS - http_monotonic_elapsed_ms(&p->window_start);
}

static void http_body_progress_note(http_body_progress_t *p, size_t bytes) {
    p->window_bytes += bytes;
    if (p->window_bytes >= HTTP_BODY_PROGRESS_MIN) {
        clock_gettime(CLOCK_MONOTONIC, &p->window_start);
        p->window_bytes = 0;
    }
}

static ssize_t http_chunked_fd_read(void *ctx, char *dst, size_t cap, int timeout_ms) {
    int client_fd = *(const int *)ctx;
    for (;;) {
        ssize_t bytes = recv(client_fd, dst, cap, HTTP_RECV_NB_FLAG);
        if (bytes < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = {.fd = client_fd, .events = POLLIN};
                int ret = poll(&pfd, 1, timeout_ms);
                if (ret <= 0) return -1;
                continue;
            }
            if (errno == EINTR) continue;
            return -1;
        }
        return bytes;
    }
}

static int http_chunked_fill_buf(cwist_http_chunk_read_fn read_fn, void *ctx, char *buf,
                                 size_t *avail, size_t buf_cap, size_t *offset,
                                 http_body_progress_t *progress) {
    if (*offset > 0) {
        size_t left = *avail - *offset;
        if (left > 0) memmove(buf, buf + *offset, left);
        *avail = left;
        *offset = 0;
        buf[*avail] = '\0';
    }
    if (*avail >= buf_cap - 1) return -1;
    long idle_left = http_body_progress_remaining_ms(progress);
    if (idle_left <= 0) return -1;
    int wait_ms = idle_left < (long)CWIST_HTTP_TIMEOUT_MS ? (int)idle_left : CWIST_HTTP_TIMEOUT_MS;
    ssize_t bytes = read_fn(ctx, buf + *avail, buf_cap - 1 - *avail, wait_ms);
    if (bytes <= 0) return -1;
    *avail += (size_t)bytes;
    buf[*avail] = '\0';
    http_body_progress_note(progress, (size_t)bytes);
    return 0;
}

int cwist_http_read_chunked_body_with(cwist_http_chunk_read_fn read_fn, void *ctx, char *buf,
                                      size_t *avail, size_t buf_cap, cwist_sstring *out) {
    if (!read_fn || !buf || !avail || buf_cap < 4 || !out) return -1;
    size_t offset = 0;
    http_body_progress_t progress;
    http_body_progress_init(&progress);

    while (1) {
        char *crlf = memmem(buf + offset, *avail - offset, "\r\n", 2);
        while (!crlf) {
            if (http_chunked_fill_buf(read_fn, ctx, buf, avail, buf_cap, &offset, &progress) != 0)
                return -1;
            crlf = memmem(buf + offset, *avail - offset, "\r\n", 2);
        }

        size_t line_len = (size_t)(crlf - (buf + offset)) + 2;
        size_t chunk_size = 0;
        /* Strict hexadecimal parsing prevents accepting contaminated framing
         * such as `4junk` or signed/overflowed chunk lengths. */
        int parse_rc = http_parse_chunk_size(buf + offset, line_len - 2, &chunk_size);
        if (parse_rc != 0) return parse_rc;
        offset += line_len;

        if (chunk_size == 0) {
            /* #1590: like the async reader (#1516), the trailer section is
             * held to the request header limit; fill_buf compacts consumed
             * lines away, so the buffer size alone never bounds it. */
            size_t trailer_bytes = 0;
            for (;;) {
                char *trailer_crlf = NULL;
                if (*avail - offset >= 2) {
                    if (buf[offset] == '\r' && buf[offset + 1] == '\n') {
                        offset += 2;
                        break;
                    }
                    trailer_crlf = memmem(buf + offset, *avail - offset, "\r\n", 2);
                }
                if (!trailer_crlf) {
                    if (http_chunked_fill_buf(read_fn, ctx, buf, avail, buf_cap, &offset,
                                              &progress) != 0)
                        return -1;
                    continue;
                }
                size_t trailer_len = (size_t)(trailer_crlf - (buf + offset));
                if (!http_trailer_line_is_valid(buf + offset, trailer_len)) return -1;
                trailer_bytes += trailer_len + 2;
                if (trailer_bytes > CWIST_HTTP_READ_BUFFER_SIZE) return -1;
                offset = (size_t)(trailer_crlf - buf) + 2;
            }
            break;
        }

        if (chunk_size > CWIST_HTTP_MAX_BODY_SIZE ||
            out->size + chunk_size > CWIST_HTTP_MAX_BODY_SIZE)
            return -2;

        /* Stream chunk payload directly into `out` so chunks >= buf_cap - 1 succeed. */
        size_t rem = chunk_size;
        while (rem > 0) {
            size_t have = *avail - offset;
            if (have == 0) {
                if (http_chunked_fill_buf(read_fn, ctx, buf, avail, buf_cap, &offset, &progress) !=
                    0)
                    return -1;
                have = *avail - offset;
            }
            size_t take = have < rem ? have : rem;
            if (!http_chunk_append(out, buf + offset, take)) return -1;
            offset += take;
            rem -= take;
        }

        while (*avail - offset < 2) {
            if (http_chunked_fill_buf(read_fn, ctx, buf, avail, buf_cap, &offset, &progress) != 0)
                return -1;
        }
        if (buf[offset] != '\r' || buf[offset + 1] != '\n') return -1;
        offset += 2;
    }

    size_t leftover = *avail - offset;
    if (leftover > 0) {
        memmove(buf, buf + offset, leftover);
    }
    *avail = leftover;
    return 0;
}

static int http_read_chunked_body(int client_fd, char *buf, size_t *avail, size_t buf_cap,
                                  cwist_sstring *out) {
    return cwist_http_read_chunked_body_with(http_chunked_fd_read, &client_fd, buf, avail, buf_cap,
                                             out);
}

/**
 * @brief Blocking read of one full request from a classic-pool connection.
 *
 * Bounds the header read by CWIST_HTTP_HEADERS_TIMEOUT_MS, answers a
 * validated Expect: 100-continue, then completes the body per Content-Length
 * or chunked framing. Leftover pipelined bytes are compacted into read_buf
 * and *buf_len is updated.
 * @return Parsed request, or NULL with *err_out set (defaults to
 *         CWIST_HTTP_PARSE_EOF).
 */
cwist_http_request *cwist_http_receive_request(int client_fd, char *read_buf, size_t buf_size,
                                               size_t *buf_len, cwist_http_parse_error_t *err_out) {
    if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
    size_t total_received = *buf_len;
    char *header_end = NULL;

    // 1. Read until headers are complete. The classic pool serves this
    // socket blocking, so a client dribbling the header byte-by-byte would
    // hold the thread forever; bound the whole header read by
    // CWIST_HTTP_HEADERS_TIMEOUT_MS (same budget the TLS path enforces).
    struct timespec header_start;
    clock_gettime(CLOCK_MONOTONIC, &header_start);
    while (!(header_end = (char *)http_find_header_end(read_buf, total_received))) {
        if (http_has_bare_lf(read_buf, total_received)) {
            if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
            return NULL;
        }
        /* RFC 9112 section 3: a method longer than any implemented gets
         * 501, without first reading up to the header limit. */
        if (cwist_http_method_overlong(read_buf, total_received)) {
            if (err_out) *err_out = CWIST_HTTP_PARSE_METHOD_NOT_IMPLEMENTED;
            return NULL;
        }
        if (total_received >= buf_size - 1) {
            /* Fat Cookie/Authorization combinations can legitimately push a
             * header block past the read buffer; without this trail the drop
             * is indistinguishable from a client vanish. */
            cwist_metric_inc(cwist_metrics_registry(), CWIST_METRIC_HTTP_HEADER_OVERFLOW);
            CWIST_LOG_WARN("[http] dropping connection: headers exceed %zu-byte read buffer",
                           buf_size);
            if (err_out)
                *err_out = cwist_http_overflow_error(read_buf, total_received, buf_size - 1);
            return NULL;
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed_ms = (now.tv_sec - header_start.tv_sec) * 1000L +
                          (now.tv_nsec - header_start.tv_nsec) / 1000000L;
        long remaining_ms = (long)CWIST_HTTP_HEADERS_TIMEOUT_MS - elapsed_ms;
        if (remaining_ms <= 0) {
            CWIST_LOG_WARN("[http] dropping connection: header read exceeded %d ms",
                           CWIST_HTTP_HEADERS_TIMEOUT_MS);
            if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
            return NULL;
        }
        /* Nothing of the next request yet: the connection is idle, and a
         * shutting-down pool closes it instead of waiting. */
        const bool idle = total_received == 0;
        if (idle && !cwist_http_live_idle_enter()) return NULL;
        struct pollfd pfd = {.fd = client_fd, .events = POLLIN};
        int pr = poll(&pfd, 1, (int)(remaining_ms > 1000 ? 1000 : remaining_ms));
        if (pr <= 0) {
            if (pr < 0 && errno == EINTR) continue;
            if (pr < 0) continue; /* transient errors retry within the budget */
            continue; /* timeout slice expired; re-check the budget */
        }

        ssize_t bytes =
            recv(client_fd, read_buf + total_received, buf_size - 1 - total_received, 0);
        if (idle) cwist_http_live_idle_leave();
        if (bytes <= 0) {
            if (bytes < 0 && errno == EINTR) continue;
            if (bytes < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            return NULL;
        }
        total_received += (size_t)bytes;
        read_buf[total_received] = '\0';
    }

    /* Like the nonblocking receiver, parse only this header block. Framing
     * below owns body assembly; subsequent pipelined requests are not a body. */
    size_t header_len = (size_t)(header_end + 4 - read_buf);
    cwist_http_request *req =
        cwist_http_parse_request_with_header_end(read_buf, header_len, header_end, true, err_out);
    if (!req) return NULL;

    size_t body_received = total_received - header_len;

    /* RFC 9110 section 10.1.1: the parser already validated that any Expect value is
     * exactly "100-continue"; answer it before waiting on the body. Flags were
     * recorded during the header pass — no second walk needed. */
    if (cwist_http_expect_continue_due(req, body_received)) http_send_100_continue(client_fd);

    // 2. Read body based on Content-Length or Transfer-Encoding
    if (req->content_length > 0) {
        if (req->content_length > CWIST_HTTP_MAX_BODY_SIZE) {
            cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_BODY_TOO_LARGE;
            return NULL;
        }

        // Allocate body
        char *body = cwist_alloc(req->content_length + 1);
        if (!body) {
            cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
            return NULL;
        }

        size_t to_copy = (body_received < (size_t)req->content_length)
                             ? body_received
                             : (size_t)req->content_length;
        memcpy(body, header_end + 4, to_copy);
        size_t current_body_len = to_copy;

        http_body_progress_t progress;
        http_body_progress_init(&progress);

        while (current_body_len < (size_t)req->content_length) {
            long idle_left = http_body_progress_remaining_ms(&progress);
            if (idle_left <= 0) {
                cwist_free(body);
                cwist_http_request_destroy(req);
                return NULL;
            }
            ssize_t bytes = recv(client_fd, body + current_body_len,
                                 (size_t)req->content_length - current_body_len, HTTP_RECV_NB_FLAG);
            if (bytes < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    int wait_ms = idle_left < (long)CWIST_HTTP_TIMEOUT_MS ? (int)idle_left
                                                                          : CWIST_HTTP_TIMEOUT_MS;
                    struct pollfd pfd = {.fd = client_fd, .events = POLLIN};
                    int ret = poll(&pfd, 1, wait_ms);
                    if (ret <= 0) {
                        cwist_free(body);
                        cwist_http_request_destroy(req);
                        return NULL;
                    }
                    continue;
                }
                if (errno == EINTR) continue;
                cwist_free(body);
                cwist_http_request_destroy(req);
                return NULL;
            }
            if (bytes == 0) {
                cwist_free(body);
                cwist_http_request_destroy(req);
                return NULL;
            }
            current_body_len += (size_t)bytes;
            http_body_progress_note(&progress, (size_t)bytes);
        }
        body[req->content_length] = '\0';
        /* Adopt the filled buffer: one allocation, zero copies. The partial
         * body the parser staged in the arena is simply superseded. */
        cwist_sstring_adopt_len(req->body, body, (size_t)req->content_length);

        // Calculate leftovers
        if (body_received > (size_t)req->content_length) {
            size_t leftover_len = body_received - (size_t)req->content_length;
            memmove(read_buf, header_end + 4 + req->content_length, leftover_len);
            *buf_len = leftover_len;
        } else {
            *buf_len = 0;
        }
    } else {
        /* A surviving Transfer-Encoding header was validated by the parser as
         * chunked-only with chunked final, so presence alone selects framing. */
        if (req->te_chunked_seen) {
            if (body_received > 0) {
                memmove(read_buf, header_end + 4, body_received);
            }
            *buf_len = body_received;
            read_buf[*buf_len] = '\0';

            cwist_sstring *chunked = cwist_sstring_create();
            if (!chunked) {
                cwist_http_request_destroy(req);
                return NULL;
            }
            int chunk_rc = http_read_chunked_body(client_fd, read_buf, buf_len, buf_size, chunked);
            if (chunk_rc != 0) {
                cwist_sstring_destroy(chunked);
                cwist_http_request_destroy(req);
                if (err_out)
                    *err_out = chunk_rc == -2 ? CWIST_HTTP_PARSE_BODY_TOO_LARGE
                                              : CWIST_HTTP_PARSE_MALFORMED;
                return NULL;
            }
            /* Move the assembled buffer into the request body instead of
             * copying it a second time. */
            char *chunked_data = chunked->data;
            size_t chunked_len = chunked->size;
            chunked->data = NULL;
            chunked->size = 0;
            cwist_sstring_destroy(chunked);
            cwist_sstring_adopt_len(req->body, chunked_data, chunked_len);
        } else {
            // No body, leftovers are everything after headers
            if (body_received > 0) {
                memmove(read_buf, header_end + 4, body_received);
                *buf_len = body_received;
            } else {
                *buf_len = 0;
            }
        }
    }
    read_buf[*buf_len] = '\0';

    if (err_out) *err_out = CWIST_HTTP_PARSE_OK;
    return req;
}

/* --- Non-blocking request assembly for the async (C1M) path --------------- */

#define CWIST_ASYNC_STASH_MAX (CWIST_HTTP_READ_BUFFER_SIZE + CWIST_HTTP_MAX_BODY_SIZE)

/* Bodies at least this large transfer stash-buffer ownership to the request
 * (zero-copy region view) instead of being copied out. Below the threshold
 * the copy is cheaper than allocating the connection a fresh stash. */
#define CWIST_HTTP_BODY_ZC_MIN (16 * 1024)

/** Grow the recv stash.  Returns false when the hard cap is reached. */
static bool http_async_stash_grow(cwist_http_async_conn_t *conn, size_t need) {
    /* RX-uring invariant: the stash buffer must not move while a RECV SQE
     * references it.  Growth only happens while serving (in-flight RECV
     * cleared), so this is defensive: fail closed rather than relocate the
     * buffer under the kernel's DMA. */
    if (conn->rx_recv_inflight) return false;
    if (need > CWIST_ASYNC_STASH_MAX) return false;
    if (conn->cap >= need) return true;
    /* Doubling base: a virgin stash starts at the protocol's idle floor,
     * not CWIST_HTTP_READ_BUFFER_SIZE. Above the floor the doubling ladder
     * is unchanged: need 16 KiB on a virgin stash ends at the same 16 KiB
     * cap as before. */
    size_t cap = conn->cap
                     ? conn->cap
                     : (conn->https_conn ? CWIST_ASYNC_TLS_STASH_IDLE : CWIST_ASYNC_STASH_IDLE);
    while (cap < need) {
        if (cap > CWIST_ASYNC_STASH_MAX / 2) {
            cap = CWIST_ASYNC_STASH_MAX;
            break;
        }
        cap *= 2;
    }
    if (cap > CWIST_ASYNC_STASH_MAX) cap = CWIST_ASYNC_STASH_MAX;
    if (HTTP_CONN_PBUF_IS_BORROWED(conn)) {
        char *nb = cwist_alloc(cap);
        if (!nb) return false;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
        if (conn->len > 0) {
            memcpy(nb, conn->rbuf, conn->len + 1);
        } else {
            nb[0] = '\0';
        }
        conn->rbuf = nb;
        conn->cap = cap;
        HTTP_CONN_PBUF_CLR_BORROWED(conn);
        conn->stash_grown_sec = cwist_fast_monotonic_sec();
        return true;
    }
    if (cap == conn->cap) return false;
    char *nb = cwist_realloc(conn->rbuf, cap);
    if (!nb) return false;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
    conn->rbuf = nb;
    conn->cap = cap;
    /* Hysteresis anchor for the idle shrink: capacity was just needed. */
    conn->stash_grown_sec = cwist_fast_monotonic_sec();
    return true;
}

/**
 * @brief Drain the socket into the connection stash.
 * Stops at EAGAIN, and also after a short read: poll is level-triggered, so
 * if bytes remain after a short recv the one-shot re-arm fires again
 * immediately.  This skips the guaranteed-EAGAIN second recv that otherwise
 * costs one wasted syscall per request on non-pipelined keep-alive traffic.
 * @return 0 on data, EAGAIN, or EOF (recorded in peer_eof); -1 on fatal error.
 */
int cwist_http_async_conn_fill(cwist_http_async_conn_t *conn) {
    if (conn->peer_eof) return 0;
    if (conn->rx_recv_inflight || conn->rx_data_ready) {
        /* RX-uring path: the in-flight RECV SQE owns the socket read (never
         * recv() on top of it), and a completed RECV already staged its bytes
         * (or recorded EOF) into the stash.  Nothing to drain here. */
        conn->rx_data_ready = false;
        return 0;
    }
#ifndef CWIST_PLATFORM_NO_PROC
    if (conn->https_conn) {
        cwist_https_connection *https = (cwist_https_connection *)conn->https_conn;
        for (;;) {
            /* #1515: no terminator yet and the header block has reached the
             * read-buffer limit: stop instead of growing toward
             * CWIST_ASYNC_STASH_MAX; the receive answers 431. */
            if (conn->len >= CWIST_HTTP_READ_BUFFER_SIZE - 1 &&
                !http_find_header_end(conn->rbuf, conn->len)) {
                return 0;
            }
            if (conn->len + 1 >= conn->cap && !http_async_stash_grow(conn, conn->len + 4096)) {
                return -1;
            }
            size_t avail = conn->cap - 1 - conn->len;
            int chunk = avail > 16384 ? 16384 : (int)avail;
            ERR_clear_error();
            int n = SSL_read(https->ssl, conn->rbuf + conn->len, chunk);
            if (n > 0) {
                conn->len += (size_t)n;
                conn->rbuf[conn->len] = '\0';
                conn->virgin = false;
                conn->tls_wait = 0;
                if ((size_t)n < avail && http_async_tls_pending(https) == 0) return 0;
                continue;
            }
            int ssl_err = SSL_get_error(https->ssl, n);
            if (ssl_err == SSL_ERROR_WANT_READ || ssl_err == SSL_ERROR_WANT_WRITE) {
                conn->tls_wait = ssl_err == SSL_ERROR_WANT_WRITE ? 1 : 0;
                return 0;
            }
            if (ssl_err == SSL_ERROR_ZERO_RETURN) {
                conn->peer_eof = true;
                return 0;
            }
            return -1;
        }
    }
#endif
    for (;;) {
        /* #1515: same header-limit stop as the TLS fill above. */
        if (conn->len >= CWIST_HTTP_READ_BUFFER_SIZE - 1 &&
            !http_find_header_end(conn->rbuf, conn->len)) {
            return 0;
        }
        if (conn->len + 1 >= conn->cap && !http_async_stash_grow(conn, conn->len + 4096)) {
            return -1;
        }
        size_t avail = conn->cap - 1 - conn->len;
        ssize_t n = recv(conn->fd, conn->rbuf + conn->len, avail, 0);
        if (n > 0) {
            conn->len += (size_t)n;
            conn->rbuf[conn->len] = '\0';
            conn->virgin = false;
            if ((size_t)n < avail) return 0; /* short read: drained for now */
            continue;
        }
        if (n == 0) {
            /* A half-close does not discard already buffered requests. */
            conn->peer_eof = true;
            return 0;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        return -1;
    }
}

/**
 * @brief Try to assemble one complete request from the stash without any
 * blocking IO.  On CWIST_RECV_OK the consumed bytes are removed from the
 * stash and *out holds a fully parsed request.
 *
 * Incomplete requests keep their progress in a per-connection side state:
 * the parsed header block (#1517), the header budget start (#1520) and the
 * chunked decoder position (#1516), so a trickle cannot re-parse, re-scan
 * or extend a request forever.
 */
#define HTTP_NB_CHUNK_LINE_MAX 4096u

cwist_recv_status_t cwist_http_receive_request_nb(cwist_http_async_conn_t *conn,
                                                  cwist_http_request **out,
                                                  cwist_http_parse_error_t *err_out) {
    *out = NULL;
    if (err_out) *err_out = CWIST_HTTP_PARSE_OK;
    if (!conn->rbuf || conn->len == 0) return CWIST_RECV_NEED_MORE;

    uint32_t now_sec = 0; /* coarse clock, read only when a deadline needs it */
    http_nb_state_t *st = http_nb_state_take(conn);
    cwist_http_request *req = NULL;
    size_t header_len = 0;

    if (st && st->req) {
        /* #1517: the header block was parsed on an earlier turn.  This stash
         * prefix is body bytes only; the parsed request must not be rebuilt
         * from bytes the test/app may overwrite or that compaction moves. */
        req = st->req;
        header_len = st->header_len;
    } else {
        /* #1520: an unfinished header block has one total budget from its
         * first byte, so a byte-by-byte trickle cannot hold the connection. */
        if (st) {
            now_sec = cwist_fast_monotonic_sec();
            if (now_sec - st->start_sec > CWIST_HTTP_HEADERS_TIMEOUT_MS / 1000u)
                return http_nb_receive_timeout(conn, st, err_out);
        }

        /* #1590: resume the search where the last turn stopped, so a head
         * that trickles in costs one pass over its bytes, not one per read. */
        size_t lead = st ? st->hdr_lead : 0;
        size_t scanned = st ? st->hdr_scanned : 0;
        size_t lf_from = scanned;
        char *header_end =
            (char *)http_find_header_end_resume(conn->rbuf, conn->len, &lead, &scanned);
        if (!header_end) {
            if (http_has_bare_lf_from(conn->rbuf, conn->len, lf_from)) {
                if (st) http_nb_state_free(st);
                if (err_out) *err_out = CWIST_HTTP_PARSE_MALFORMED;
                return CWIST_RECV_FATAL;
            }
            /* RFC 9112 section 3: 501 for a method longer than any
             * implemented, before the header limit is reached. */
            if (cwist_http_method_overlong(conn->rbuf + lead, conn->len - lead)) {
                if (st) http_nb_state_free(st);
                if (err_out) *err_out = CWIST_HTTP_PARSE_METHOD_NOT_IMPLEMENTED;
                return CWIST_RECV_FATAL;
            }
            if (conn->len >= CWIST_HTTP_READ_BUFFER_SIZE - 1) {
                cwist_metric_inc(cwist_metrics_registry(), CWIST_METRIC_HTTP_HEADER_OVERFLOW);
                CWIST_LOG_WARN(
                    "[http] dropping async connection: headers exceed %d-byte read buffer",
                    CWIST_HTTP_READ_BUFFER_SIZE);
                if (st) http_nb_state_free(st);
                if (err_out)
                    *err_out = cwist_http_overflow_error(conn->rbuf, conn->len,
                                                         CWIST_HTTP_READ_BUFFER_SIZE - 1);
                return CWIST_RECV_FATAL;
            }
            /* Remember when this request's header budget started. */
            if (!st) {
                if (!now_sec) now_sec = cwist_fast_monotonic_sec();
                st = http_nb_state_new(conn, now_sec);
            }
            if (!st) {
                if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                return CWIST_RECV_FATAL;
            }
            st->hdr_lead = lead;
            st->hdr_scanned = scanned;
            http_nb_state_put(st);
            return CWIST_RECV_NEED_MORE;
        }

        /* #1515: a header block that arrived in one burst is held to the
         * same limit as one that trickled in. */
        header_len = (size_t)(header_end + 4 - conn->rbuf);
        if (header_len > CWIST_HTTP_READ_BUFFER_SIZE - 1) {
            cwist_metric_inc(cwist_metrics_registry(), CWIST_METRIC_HTTP_HEADER_OVERFLOW);
            CWIST_LOG_WARN("[http] dropping async connection: headers exceed %d-byte read buffer",
                           CWIST_HTTP_READ_BUFFER_SIZE);
            if (st) http_nb_state_free(st);
            if (err_out)
                *err_out = cwist_http_overflow_error(conn->rbuf, header_len,
                                                     CWIST_HTTP_READ_BUFFER_SIZE - 1);
            return CWIST_RECV_FATAL;
        }
        req = cwist_http_parse_request_with_header_end(conn->rbuf, header_len, header_end, true,
                                                       err_out);
        if (!req) {
            if (st) http_nb_state_free(st);
            return CWIST_RECV_FATAL;
        }
        if (st) {
            st->req = req;
            st->header_len = header_len;
        }

        if (req->content_length > CWIST_HTTP_MAX_BODY_SIZE) {
            if (st)
                http_nb_state_free(st);
            else
                cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_BODY_TOO_LARGE;
            return CWIST_RECV_FATAL;
        }

        /* RFC 9110 section 10.1.1: answer a validated Expect: 100-continue once, before
         * the stash accumulates the full body. Flags come from the header pass. */
        size_t body_received = conn->len - header_len;
        if (!conn->expect_continue_sent && cwist_http_expect_continue_due(req, body_received)) {
            static const char k_continue[] = "HTTP/1.1 100 Continue\r\n\r\n";
            const size_t k_continue_len = sizeof(k_continue) - 1;
            if (conn->reactor && !atomic_load(&g_http_pool_stopping)) {
                /* Non-blocking C1M reactor path (#1927): never call blocking
                 * poll(POLLOUT, 30s) on the event loop. Stage 100 Continue after
                 * any coalesced obuf bytes and issue one speculative write; any
                 * unsent remainder stays in conn->obuf and is parked on POLLOUT
                 * by the turn-exit flush (cwist_http_coalesce_flush). */
                int flags = 0;
#if defined(MSG_NOSIGNAL)
                flags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
                flags |= MSG_DONTWAIT;
#endif
                if (cwist_http_coalesce_append(conn, k_continue, k_continue_len) != 0) {
                    /* obuf is at the 256 KiB cap: try draining first; if still
                     * full, allow a one-time +25-byte growth for the interim
                     * status line so turn-exit flush parks it in order. */
                    if (conn->olen > 0) {
                        struct iovec ob_iov = {.iov_base = conn->obuf, .iov_len = conn->olen};
                        size_t ob_sent = 0;
                        cwist_write_status_t obst =
                            http_async_write_speculative(conn, &ob_iov, 1, flags, &ob_sent);
                        if (obst == CWIST_WRITE_DONE) {
                            conn->olen = 0;
                        } else if (obst == CWIST_WRITE_PENDING && ob_sent > 0) {
                            memmove(conn->obuf, conn->obuf + ob_sent, conn->olen - ob_sent);
                            conn->olen -= ob_sent;
                        } else if (obst == CWIST_WRITE_ERR) {
                            conn->olen = 0;
                            if (st)
                                http_nb_state_free(st);
                            else
                                cwist_http_request_destroy(req);
                            if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                            return CWIST_RECV_FATAL;
                        }
                    }
                    if (cwist_http_coalesce_append(conn, k_continue, k_continue_len) != 0) {
                        size_t need = conn->olen + k_continue_len;
                        char *nb = cwist_alloc(need);
                        if (!nb) {
                            if (st)
                                http_nb_state_free(st);
                            else
                                cwist_http_request_destroy(req);
                            if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                            return CWIST_RECV_FATAL;
                        }
                        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
                        if (conn->olen > 0) memcpy(nb, conn->obuf, conn->olen);
                        memcpy(nb + conn->olen, k_continue, k_continue_len);
                        cwist_free(conn->obuf);
                        conn->obuf = nb;
                        conn->ocap = need;
                        conn->olen = need;
                    }
                }
                struct iovec c_iov = {.iov_base = conn->obuf, .iov_len = conn->olen};
                size_t c_sent = 0;
                cwist_write_status_t cst =
                    http_async_write_speculative(conn, &c_iov, 1, flags, &c_sent);
                if (cst == CWIST_WRITE_DONE) {
                    conn->olen = 0;
                } else if (cst == CWIST_WRITE_PENDING) {
                    if (c_sent > 0) {
                        memmove(conn->obuf, conn->obuf + c_sent, conn->olen - c_sent);
                        conn->olen -= c_sent;
                    }
                } else {
                    conn->olen = 0;
                    if (st)
                        http_nb_state_free(st);
                    else
                        cwist_http_request_destroy(req);
                    if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                    return CWIST_RECV_FATAL;
                }
            } else {
                /* Classic/unit-test path (no reactor) or pool shutdown. */
                cwist_http_coalesce_flush_blocking(conn->fd, conn);
                if (conn->https_conn) {
                    http_async_write_raw(conn, conn->fd, k_continue, k_continue_len);
                } else {
                    http_send_100_continue(conn->fd);
                }
            }
            conn->expect_continue_sent = true;
        }
    }

    const bool te = req->te_chunked_seen;
    size_t body_received = conn->len - header_len;
    size_t consumed = header_len;

    if (req->content_length > 0) {
        if (body_received < (size_t)req->content_length) {
            /* Not all here yet; the request stays open under a progress
             * window (#1520) and the stash is sized for the full message. */
            if (!st) {
                if (!now_sec) now_sec = cwist_fast_monotonic_sec();
                st = http_nb_state_new(conn, now_sec);
            }
            if (!st) {
                cwist_http_request_destroy(req);
                if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                return CWIST_RECV_FATAL;
            }
            st->req = req;
            st->header_len = header_len;
            if (!now_sec) now_sec = cwist_fast_monotonic_sec();
            if (!http_nb_body_progress(st, body_received, now_sec))
                return http_nb_receive_timeout(conn, st, err_out);
            if (!http_async_stash_grow(conn, header_len + (size_t)req->content_length + 1)) {
                http_nb_state_free(st);
                if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                return CWIST_RECV_FATAL;
            }
            http_nb_state_put(st);
            return CWIST_RECV_NEED_MORE;
        }
        /* Zero-copy handover: a large body ending exactly at the stash end
         * moves buffer ownership to the request as a region view over the
         * payload, and the connection starts on a fresh stash. Both fill
         * paths keep rbuf[len] NUL-terminated, which is the adopted region's
         * terminating slot. Pipelined leftovers and small bodies keep the
         * copy path below. */
        if (!HTTP_CONN_PBUF_IS_BORROWED(conn) &&
            header_len + (size_t)req->content_length == conn->len &&
            (size_t)req->content_length >= CWIST_HTTP_BODY_ZC_MIN) {
            char *fresh = cwist_alloc(CWIST_HTTP_READ_BUFFER_SIZE);
            if (fresh) {
                if (cwist_full_gc_enabled()) cwist_gc_scope_disown(fresh);
                fresh[0] = '\0';
                conn->rbuf[conn->len] = '\0'; /* defensive: region NUL slot */
                cwist_sstring_adopt_region(req->body, conn->rbuf, header_len,
                                           (size_t)req->content_length);
                conn->rbuf = fresh;
                conn->cap = CWIST_HTTP_READ_BUFFER_SIZE;
                conn->len = 0;
                consumed = 0; /* nothing left to shift */
                /* Capacity was just provisioned for a large-body turn. */
                conn->stash_grown_sec = cwist_fast_monotonic_sec();
            }
        }
        if (consumed > 0) {
            char *body = cwist_alloc((size_t)req->content_length + 1);
            if (!body) {
                if (st)
                    http_nb_state_free(st);
                else
                    cwist_http_request_destroy(req);
                if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                return CWIST_RECV_FATAL;
            }
            memcpy(body, conn->rbuf + header_len, (size_t)req->content_length);
            body[req->content_length] = '\0';
            cwist_sstring_adopt_len(req->body, body, (size_t)req->content_length);
            consumed += (size_t)req->content_length;
        }
    } else if (te) {
        /* Presence of TE implies parser-validated chunked framing.  Consume
         * incrementally into st->assembled and compact consumed chunk bytes
         * out of conn->rbuf so NEED_MORE turns are O(1) without altering
         * cwist_http_async_conn_t ABI layout. */
        if (!st) {
            if (!now_sec) now_sec = cwist_fast_monotonic_sec();
            st = http_nb_state_new(conn, now_sec);
        }
        if (!st) {
            cwist_http_request_destroy(req);
            if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
            return CWIST_RECV_FATAL;
        }
        st->req = req;
        st->header_len = header_len;
        if (!st->assembled) {
            st->assembled = cwist_sstring_create();
            if (!st->assembled) {
                http_nb_state_free(st);
                if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                return CWIST_RECV_FATAL;
            }
        }
        size_t pos = header_len;
        int scan = 0; /* 0 = need more, 1 = done, -1 = malformed, -2 = header overflow, -3 = body
                         too large */
        for (;;) {
            if (st->rem > 0) {
                size_t have = conn->len - pos;
                if (have == 0) {
                    scan = 0;
                    break;
                }
                size_t take = have < st->rem ? have : st->rem;
                if (st->assembled->size + take > CWIST_HTTP_MAX_BODY_SIZE) {
                    scan = -3;
                    break;
                }
                if (!http_chunk_append(st->assembled, conn->rbuf + pos, take)) {
                    scan = -1;
                    break;
                }
                pos += take;
                st->rem -= take;
                st->body_seen += take;
                if (st->rem == 0) st->need_crlf = true;
                continue;
            }
            if (st->need_crlf) {
                if (conn->len - pos < 2) {
                    scan = 0;
                    break;
                }
                if (conn->rbuf[pos] != '\r' || conn->rbuf[pos + 1] != '\n') {
                    scan = -1;
                    break;
                }
                pos += 2;
                st->need_crlf = false;
                continue;
            }
            if (st->in_trailers) {
                /* #1516: the trailer section is held to the request header
                 * limit.  Advance pos past each validated line so compaction
                 * drops it and later turns validate in O(n) total time. */
                size_t entry_pos = pos;
                size_t tpos = entry_pos;
                bool done = false;
                for (;;) {
                    if (conn->len - tpos < 2) break;
                    if (conn->rbuf[tpos] == '\r' && conn->rbuf[tpos + 1] == '\n') {
                        pos = tpos + 2;
                        done = true;
                        break;
                    }
                    char *tcrlf = memmem(conn->rbuf + tpos, conn->len - tpos, "\r\n", 2);
                    if (!tcrlf) break;
                    size_t trailer_len = (size_t)(tcrlf - (conn->rbuf + tpos));
                    if (!http_trailer_line_is_valid(conn->rbuf + tpos, trailer_len)) {
                        scan = -1;
                        break;
                    }
                    tpos = (size_t)(tcrlf - conn->rbuf) + 2;
                    size_t step = tpos - entry_pos;
                    if (step > CWIST_HTTP_READ_BUFFER_SIZE ||
                        st->trailer_bytes > CWIST_HTTP_READ_BUFFER_SIZE - step) {
                        scan = -2;
                        break;
                    }
                }
                if (scan < 0) break;
                if (done) {
                    size_t step = pos - entry_pos;
                    if (step > CWIST_HTTP_READ_BUFFER_SIZE ||
                        st->trailer_bytes > CWIST_HTTP_READ_BUFFER_SIZE - step) {
                        scan = -2;
                    } else {
                        st->trailer_bytes += step;
                        scan = 1;
                    }
                    break;
                }
                size_t step = tpos - entry_pos;
                if (step > CWIST_HTTP_READ_BUFFER_SIZE ||
                    st->trailer_bytes > CWIST_HTTP_READ_BUFFER_SIZE - step) {
                    scan = -2;
                    break;
                }
                st->trailer_bytes += step;
                pos = tpos;
                if (conn->len - pos > CWIST_HTTP_READ_BUFFER_SIZE - st->trailer_bytes) {
                    scan = -2;
                    break;
                }
                scan = 0;
                break;
            }
            /* #1516: a chunk-size line, extensions included, is bounded; the
             * scan resumes from the line start only (no rewind, no state). */
            char *crlf = memmem(conn->rbuf + pos, conn->len - pos, "\r\n", 2);
            if (!crlf) {
                if (conn->len - pos > HTTP_NB_CHUNK_LINE_MAX) {
                    scan = -1;
                    break;
                }
                scan = 0;
                break;
            }
            size_t line_len = (size_t)(crlf - (conn->rbuf + pos));
            if (line_len > HTTP_NB_CHUNK_LINE_MAX) {
                scan = -1;
                break;
            }
            size_t chunk_size = 0;
            int parse_rc = http_parse_chunk_size(conn->rbuf + pos, line_len, &chunk_size);
            if (parse_rc != 0) {
                scan = parse_rc == -2 ? -3 : -1;
                break;
            }
            pos += line_len + 2;
            if (chunk_size == 0) {
                st->in_trailers = true;
                continue;
            }
            if (chunk_size > CWIST_HTTP_MAX_BODY_SIZE ||
                st->assembled->size + chunk_size > CWIST_HTTP_MAX_BODY_SIZE) {
                scan = -3;
                break;
            }
            st->rem = chunk_size;
        }
        /* Compact the framing consumed out of this message so NEED_MORE
         * turns stay O(1); on the trailer path pos marks the section start,
         * which slides the validated trailers to the stash head. */
        if (pos > header_len) {
            size_t rem_bytes = conn->len - pos;
            if (rem_bytes > 0) memmove(conn->rbuf + header_len, conn->rbuf + pos, rem_bytes);
            conn->len = header_len + rem_bytes;
            conn->rbuf[conn->len] = '\0';
        }
        if (scan <= 0) {
            if (scan == 0) {
                if (!now_sec) now_sec = cwist_fast_monotonic_sec();
                if (!http_nb_body_progress(st, st->body_seen, now_sec))
                    return http_nb_receive_timeout(conn, st, err_out);
                if (!http_async_stash_grow(conn, conn->len + 4096)) {
                    http_nb_state_free(st);
                    if (err_out) *err_out = CWIST_HTTP_PARSE_EOF;
                    return CWIST_RECV_FATAL;
                }
                http_nb_state_put(st);
                return CWIST_RECV_NEED_MORE;
            }
            http_nb_state_free(st);
            if (err_out) {
                if (scan == -2)
                    *err_out = CWIST_HTTP_PARSE_HEADER_OVERFLOW;
                else if (scan == -3)
                    *err_out = CWIST_HTTP_PARSE_BODY_TOO_LARGE;
                else
                    *err_out = CWIST_HTTP_PARSE_MALFORMED;
            }
            return CWIST_RECV_FATAL;
        }
        /* Complete: hand the assembled body over to the request. */
        cwist_sstring *assembled = st->assembled;
        st->assembled = NULL;
        st->req = NULL;
        http_nb_state_free(st);
        st = NULL;
        char *data = assembled->data;
        size_t dlen = assembled->size;
        assembled->data = NULL;
        assembled->size = 0;
        cwist_sstring_destroy(assembled);
        cwist_sstring_adopt_len(req->body, data, dlen);
    }

    /* Shift the leftover (pipelined bytes) to the stash head. */
    size_t leftover = conn->len - consumed;
    if (leftover > 0) memmove(conn->rbuf, conn->rbuf + consumed, leftover);
    conn->len = leftover;
    conn->rbuf[leftover] = '\0';
    conn->expect_continue_sent = false;

    if (st) {
        st->req = NULL; /* ownership of req moves to the caller */
        http_nb_state_free(st);
    }
    req->client_fd = conn->fd;
    *out = req;
    return CWIST_RECV_OK;
}

/* --- End Non-blocking Request Assembly --- */
#endif /* !CWIST_PLATFORM_NO_SOCKETS (socket receive) */

typedef struct {
    const char *ext;
    const char *mime;
} cwist_mime_entry;

static const cwist_mime_entry CWIST_MIME_TABLE[] = {{".html", "text/html; charset=utf-8"},
                                                    {".htm", "text/html; charset=utf-8"},
                                                    {".css", "text/css; charset=utf-8"},
                                                    {".js", "application/javascript"},
                                                    {".mjs", "application/javascript"},
                                                    {".json", "application/json"},
                                                    {".wasm", "application/wasm"},
                                                    {".png", "image/png"},
                                                    {".jpg", "image/jpeg"},
                                                    {".jpeg", "image/jpeg"},
                                                    {".gif", "image/gif"},
                                                    {".svg", "image/svg+xml"},
                                                    {".txt", "text/plain; charset=utf-8"},
                                                    {".ico", "image/x-icon"}};

/**
 * @brief Guess a MIME type from a filename extension.
 * @return Static MIME string; "application/octet-stream" when unknown.
 */
static const char *cwist_guess_mime(const char *file_path) {
    if (!file_path) return "application/octet-stream";
    const char *dot = strrchr(file_path, '.');
    if (!dot) {
        return "application/octet-stream";
    }
    for (size_t i = 0; i < sizeof(CWIST_MIME_TABLE) / sizeof(CWIST_MIME_TABLE[0]); i++) {
        if (strcasecmp(dot, CWIST_MIME_TABLE[i].ext) == 0) {
            return CWIST_MIME_TABLE[i].mime;
        }
    }
    return "application/octet-stream";
}

/**
 * @brief Prepare a response to serve a file either by buffering or direct streaming.
 * @param res Response object to populate.
 * @param file_path Filesystem path to the file that should be served.
 * @param content_type_hint Optional MIME type override.
 * @param out_size Optional output pointer receiving the file size in bytes.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_http_response_send_file(cwist_http_response *res, const char *file_path,
                                            const char *content_type_hint, size_t *out_size) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!res || !file_path) {
        err.error.err_i16 = -EINVAL;
        return err;
    }

    cwist_http_response_release_file_stream(res);
    cwist_http_response_release_ptr_body(res);

#ifdef O_CLOEXEC
    int fd = open(file_path, O_RDONLY | O_CLOEXEC);
#else
    int fd = open(file_path, O_RDONLY);
#endif
    if (fd < 0) {
        err.error.err_i16 = -errno;
        return err;
    }

    struct stat st;
    if (fstat(fd, &st) < 0) {
        err.error.err_i16 = -errno;
        close(fd);
        return err;
    }

    if (!S_ISREG(st.st_mode)) {
        close(fd);
        err.error.err_i16 = -EISDIR;
        return err;
    }

    bool endpoint_file = cwist_endpoint_has(res->endpoint_opts, CWIST_ENDPOINT_FILE);

    if (!endpoint_file && (size_t)st.st_size > CWIST_HTTP_MAX_BODY_SIZE) {
        close(fd);
        err.error.err_i16 = -EFBIG;
        return err;
    }

    size_t file_size = (size_t)st.st_size;
    bool use_fast_stream = false;

    if (file_size > 0 && endpoint_file) {
#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__)
        res->use_file_stream = true;
        res->file_stream_fd = fd;
        res->file_stream_len = file_size;
        res->file_stream_offset = 0;
        res->file_stream_auto_close = true;
        use_fast_stream = true;
#endif
    }

    char *buffer = NULL;

    if (!use_fast_stream && file_size > 0) {
        buffer = (char *)cwist_alloc(file_size + 1);
        if (!buffer) {
            close(fd);
            err.error.err_i16 = -ENOMEM;
            return err;
        }
    }

    if (!use_fast_stream) {
        size_t total_read = 0;
        while (total_read < file_size) {
            ssize_t bytes = read(fd, buffer + total_read, file_size - total_read);
            if (bytes < 0) {
                if (errno == EINTR) continue;
                err.error.err_i16 = -errno;
                cwist_free(buffer);
                close(fd);
                return err;
            }
            if (bytes == 0) {
                err.error.err_i16 = -EIO;
                cwist_free(buffer);
                close(fd);
                return err;
            }
            total_read += (size_t)bytes;
        }
        close(fd);

        if (file_size > 0) {
            /* Adopt the read buffer as the body: no second file-size copy. */
            buffer[file_size] = '\0';
            cwist_sstring_adopt_len(res->body, buffer, file_size);
        } else {
            cwist_sstring_borrow(res->body, "", 0);
        }
    } else {
        cwist_sstring_borrow(res->body, "", 0);
    }

    const char *mime = content_type_hint ? content_type_hint : cwist_guess_mime(file_path);
    if (mime && !cwist_http_header_get(res->headers, "Content-Type")) {
        cwist_error_t hdr_err = cwist_http_header_add(&res->headers, "Content-Type", mime);
        if (!cwist_error_is_ok(&hdr_err)) {
            cwist_error_dispose(&hdr_err);
            cwist_http_response_release_file_stream(res);
            err.error.err_i16 = -ENOMEM;
            return err;
        }
        cwist_error_dispose(&hdr_err);
    }

    if (out_size) {
        *out_size = file_size;
    }

    res->status_code = CWIST_HTTP_OK;
    err.error.err_i16 = 0;
    return err;
}

/* --- Predefined Static Blobs --- */

const char CWIST_BLOB_200_OK[] =
    "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n";
const char CWIST_BLOB_404[] =
    "HTTP/1.1 404 Not Found\r\nContent-Length: 13\r\nConnection: keep-alive\r\n\r\n404 Not Found";
const char CWIST_BLOB_500[] =
    "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 21\r\nConnection: close\r\n\r\nInternal Server Error";

/* --- Socket Manipulation --- */
/* Everything from here on is the socket server runtime: WASI preview1 has
 * no sockets, so the whole section compiles out there. WASM hosts drive
 * requests through cwist_app_dispatch_memory() instead. */
#ifndef CWIST_PLATFORM_NO_SOCKETS

bool cwist_reuseport_enabled(void) {
    const char *env = getenv("CWIST_REUSEPORT");
    if (!env) return true;
    return !(env[0] == '0' || strcmp(env, "false") == 0);
}

/**
 * @brief Create, configure, bind, and listen on an IPv4 TCP socket.
 * @param sockv4 Output sockaddr structure populated for the bind call.
 * @param address IPv4 address string to bind.
 * @param port TCP port to listen on.
 * @param backlog Listen backlog passed to listen(2).
 * @return Listening socket fd on success, or a negative CWIST socket error code.
 */
int cwist_make_socket_ipv4(struct sockaddr_in *sockv4, const char *address, uint16_t port,
                           uint16_t backlog) {
    int server_fd = -1;
    int opt = 1;

    if (!address || inet_pton(AF_INET, address, &sockv4->sin_addr) != 1) {
        return CWIST_HTTP_UNAVAILABLE_ADDRESS;
    }

    if ((server_fd = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
        cJSON *err_json = cJSON_CreateObject();
        cJSON_AddStringToObject(err_json, "err", "Failed to create IPv4 socket");
        char *cjson_error_log = cJSON_Print(err_json);
        perror(cjson_error_log);
        cwist_free(cjson_error_log);
        cJSON_Delete(err_json);

        return CWIST_CREATE_SOCKET_FAILED;
    }

    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt))) {
        cJSON *err_json = cJSON_CreateObject();
        cJSON_AddStringToObject(err_json, "err", "Failed to set up IPv4 socket options");
        char *cjson_error_log = cJSON_Print(err_json);
        perror(cjson_error_log);
        cwist_free(cjson_error_log);
        cJSON_Delete(err_json);
        close(server_fd);
        return CWIST_HTTP_SETSOCKOPT_FAILED;
    }

#if defined(SO_REUSEPORT)
    if (cwist_reuseport_enabled()) {
        setsockopt(server_fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
    }
#endif

#if defined(__APPLE__) || defined(__FreeBSD__)
#ifdef SO_NOSIGPIPE
    int no_sig_pipe = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_NOSIGPIPE, &no_sig_pipe, sizeof(no_sig_pipe));
#endif
#endif

    sockv4->sin_family = AF_INET;
    sockv4->sin_port = htons(port);

    if (bind(server_fd, (struct sockaddr *)sockv4, sizeof(struct sockaddr_in)) < 0) {
        cJSON *err_json = cJSON_CreateObject();
        cJSON_AddStringToObject(err_json, "err", "Failed to bind IPv4 socket");
        char *cjson_error_log = cJSON_Print(err_json);
        perror(cjson_error_log);
        cwist_free(cjson_error_log);
        cJSON_Delete(err_json);
        close(server_fd);
        return CWIST_HTTP_BIND_FAILED;
    }

    if (listen(server_fd, backlog) < 0) {
        cJSON *err_json = cJSON_CreateObject();
        char err_msg[128];
        char err_format[128] = "Failed to listen at %s:%d";
        snprintf(err_msg, 127, err_format, address, port);

        cJSON_AddStringToObject(err_json, "err", err_msg);
        char *cjson_error_log = cJSON_Print(err_json);
        perror(cjson_error_log);
        cwist_free(cjson_error_log);
        cJSON_Delete(err_json);
        close(server_fd);
        return CWIST_HTTP_LISTEN_FAILED;
    }

    return server_fd;
}

/**
 * @brief Check that the IPv4 wildcard address is free on @p port.
 *
 * On Linux, binding [::] with IPV6_V6ONLY off conflicts with a listener on
 * 0.0.0.0 of the same port, so the dual-stack bind itself fails. On macOS and
 * the BSDs, [::] and 0.0.0.0 count as different addresses when both sockets
 * set SO_REUSEADDR, so the dual-stack bind succeeds while IPv4 clients keep
 * reaching the other listener. Binding a throwaway IPv4 socket with the same
 * options detects that case there.
 *
 * @param port Port in host byte order.
 * @return false when 0.0.0.0:port is in use, true otherwise (including when
 *         no IPv4 socket can be created, as on an IPv6-only host).
 */
static bool cwist_ipv4_wildcard_port_free(uint16_t port) {
#if defined(__linux__)
    (void)port;
    return true;
#else
    if (port == 0) return true;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return true;
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#if defined(SO_REUSEPORT)
    if (cwist_reuseport_enabled()) setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
#endif
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_ANY);
    sin.sin_port = htons(port);
    bool free_port = bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0 || errno != EADDRINUSE;
    close(fd);
    return free_port;
#endif
}

int cwist_make_socket_dual(struct sockaddr_in6 *sockv6, const char *address, uint16_t port,
                           uint16_t backlog) {
    if (!sockv6 || !address) return CWIST_HTTP_UNAVAILABLE_ADDRESS;
    memset(sockv6, 0, sizeof(*sockv6));
    sockv6->sin6_family = AF_INET6;
    sockv6->sin6_port = htons(port);
    if (strcmp(address, "0.0.0.0") == 0) {
        sockv6->sin6_addr = in6addr_any;
    } else if (inet_pton(AF_INET6, address, &sockv6->sin6_addr) != 1) {
        return CWIST_HTTP_UNAVAILABLE_ADDRESS;
    }

    int server_fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (server_fd < 0) return CWIST_CREATE_SOCKET_FAILED;
    int opt = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) != 0) {
        close(server_fd);
        return CWIST_HTTP_SETSOCKOPT_FAILED;
    }
    opt = 0;
    setsockopt(server_fd, IPPROTO_IPV6, IPV6_V6ONLY, &opt, sizeof(opt));
    opt = 1;
#if defined(SO_REUSEPORT)
    if (cwist_reuseport_enabled())
        setsockopt(server_fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
#endif
#if defined(__APPLE__) || defined(__FreeBSD__)
#ifdef SO_NOSIGPIPE
    setsockopt(server_fd, SOL_SOCKET, SO_NOSIGPIPE, &opt, sizeof(opt));
#endif
#endif

    if (IN6_IS_ADDR_UNSPECIFIED(&sockv6->sin6_addr) && !cwist_ipv4_wildcard_port_free(port)) {
        close(server_fd);
        return CWIST_HTTP_BIND_FAILED;
    }
    if (bind(server_fd, (struct sockaddr *)sockv6, sizeof(*sockv6)) != 0) {
        close(server_fd);
        return CWIST_HTTP_BIND_FAILED;
    }
    if (listen(server_fd, backlog) != 0) {
        close(server_fd);
        return CWIST_HTTP_LISTEN_FAILED;
    }
    return server_fd;
}

/**
 * @brief Decide whether an accept(2) error should be treated as transient.
 * @param err errno value returned by accept(2).
 * @return true when the caller should retry the accept loop.
 */
static bool cwist_accept_error_should_retry(int err) {
    switch (err) {
        case EINTR:
        case EAGAIN:
        case ECONNABORTED:
#ifdef ECONNRESET
        case ECONNRESET:
#endif
#ifdef EPROTO
        case EPROTO:
#endif
            return true;
        case EMFILE:
        case ENFILE:
        case ENOBUFS:
        case ENOMEM: return true;
        default: return false;
    }
}

/**
 * @brief Apply a small sleep when repeated accept failures suggest resource pressure.
 * @param err errno value returned by accept(2).
 */
static void cwist_accept_error_backoff(int err) {
    switch (err) {
        case EMFILE:
        case ENFILE:
        case ENOBUFS:
        case ENOMEM: {
            fprintf(stderr, "[CWIST] accept() backoff triggered: %s\n", strerror(err));
            struct timespec ts;
            ts.tv_sec = 0;
            ts.tv_nsec = 50 * 1000 * 1000; // 50ms
            nanosleep(&ts, NULL);
            break;
        }
        default: break;
    }
}

#if !defined(CWIST_PLATFORM_NO_PROC)
#if defined(__linux__)
/**
 * @brief Return the current process thread count from /proc/self/status, or -1 if unavailable.
 */
static long http_process_thread_count(void) {
    FILE *fp = fopen("/proc/self/status", "r");
    if (!fp) return -1;
    char line[128];
    long threads = -1;
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "Threads:", 8) == 0) {
            char *end = NULL;
            long v = strtol(line + 8, &end, 10);
            if (end != line + 8 && v > 0) threads = v;
            break;
        }
    }
    fclose(fp);
    return threads;
}
#endif

/**
 * @brief Service one accepted client in a forked child process.
 * @note Callers must ensure the parent process is single-threaded and has
 *       child reaping configured (e.g. SIGCHLD with SA_NOCLDWAIT).
 * @param server_fd Listening socket descriptor to close in the child.
 * @param client_fd Accepted client socket descriptor.
 * @param handler_func Request handler callback.
 * @param ctx Opaque callback context.
 */
static void handle_client_forking(int server_fd, int client_fd, void (*handler_func)(int, void *),
                                  void *ctx) {
    pid_t pid = fork();
    if (pid == 0) {
        if (server_fd >= 0) close(server_fd);
        handler_func(client_fd, ctx);
        close(client_fd);
        _exit(0);
    } else {
        close(client_fd);
    }
}
#endif /* __wasi__ (no fork) */

#if defined(__SANITIZE_THREAD__)
#define HTTP_ACCEPT_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define HTTP_ACCEPT_TSAN 1
#endif
#endif

#ifdef HTTP_ACCEPT_TSAN
#define HTTP_ACCEPT_WAIT_MS 100
#else
#define HTTP_ACCEPT_WAIT_MS (-1)
#endif

/**
 * @brief accept(2) for the blocking classic/forking server loops.
 *
 * Under ThreadSanitizer only, wait for the listener with a bounded poll()
 * first: TSan delivers an asynchronous signal only when the interrupted
 * thread leaves its blocking call, so a SIGTERM to a server parked in
 * accept() would never run the shutdown handler (#351). Other builds call
 * accept() directly, with no extra syscall.
 * @return accept()'s result; -1 with EINTR when the server stopped while
 *         waiting (TSan builds).
 */
static int http_accept_blocking(int server_fd) {
#ifdef HTTP_ACCEPT_TSAN
    struct pollfd pfd = {.fd = server_fd, .events = POLLIN};
    while (atomic_load(&g_cwist_running)) {
        int r = poll(&pfd, 1, HTTP_ACCEPT_WAIT_MS);
        if (r > 0 || (r < 0 && errno != EINTR)) break;
    }
    if (!atomic_load(&g_cwist_running)) {
        errno = EINTR;
        return -1;
    }
#endif
#if defined(__linux__) && defined(SOCK_CLOEXEC)
    return accept4(server_fd, NULL, NULL, SOCK_CLOEXEC);
#else
    int client_fd = accept(server_fd, NULL, NULL);
    if (client_fd >= 0) {
        int fd_fl = fcntl(client_fd, F_GETFD, 0);
        if (fd_fl >= 0) fcntl(client_fd, F_SETFD, fd_fl | FD_CLOEXEC);
    }
    return client_fd;
#endif
}

/**
 * @brief Accept one client connection and dispatch it according to the current server strategy.
 * @param server_fd Listening server socket.
 * @param sockv4 Scratch sockaddr buffer for accept(2).
 * @param handler_func Callback that handles one accepted client.
 * @param ctx Opaque callback context.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_accept_socket(int server_fd, struct sockaddr *sockv4,
                                  void (*handler_func)(int client_fd, void *), void *ctx) {
    int client_fd = -1;
    /* A dual-stack listener reports sockaddr_in6 peers.  accept(2) writes the
     * real address length back, so the length is reset for every call. */
    struct sockaddr_storage peer_addr;
    bool fatal = false;

    while (atomic_load(&g_cwist_running)) {
        socklen_t addrlen = sizeof(peer_addr);
#if defined(__linux__) && defined(SOCK_CLOEXEC)
        client_fd = accept4(server_fd, (struct sockaddr *)&peer_addr, &addrlen, SOCK_CLOEXEC);
#else
        client_fd = accept(server_fd, (struct sockaddr *)&peer_addr, &addrlen);
#endif
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            // ... (error handling)
            if (errno == EBADF || errno == EINVAL || errno == ENOTSOCK) {
                fprintf(stderr, "Fatal socket error %d. Exiting accept loop.\n", errno);
                fatal = true;
                break;
            }
            continue;
        }
#if !defined(__linux__) || !defined(SOCK_CLOEXEC)
        {
            int fd_fl = fcntl(client_fd, F_GETFD, 0);
            if (fd_fl >= 0) fcntl(client_fd, F_SETFD, fd_fl | FD_CLOEXEC);
        }
#endif

        if (sockv4) {
            memset(sockv4, 0, sizeof(struct sockaddr_in));
            if (addrlen <= sizeof(struct sockaddr_in)) {
                memcpy(sockv4, &peer_addr, (size_t)addrlen);
            } else {
                sockv4->sa_family = AF_UNSPEC;
            }
        }

        int nodelay = 1;
        setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        handler_func(client_fd, ctx);
    }

    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = fatal ? -1 : 0;
    return err;
}

/**
 * @brief Run the main HTTP accept loop using the configured concurrency strategy.
 * @param server_fd Listening server socket.
 * @param config Server concurrency configuration flags.
 * @param handler Callback that handles one accepted client.
 * @param ctx Opaque callback context.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_http_server_loop(int server_fd, cwist_server_config *config,
                                     void (*handler)(int, void *), void *ctx) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!config || server_fd < 0 || !handler) {
        err.error.err_i16 = -1;
        return err;
    }

#if !defined(CWIST_PLATFORM_NO_PROC)
    if (config->use_forking) {
        if (!atomic_load(&g_cwist_running)) {
            err.error.err_i16 = 0;
            return err;
        }
#if defined(__linux__)
        if (http_process_thread_count() > 1) {
            fprintf(stderr, "[CWIST] use_forking requires a single-threaded parent process\n");
            err.error.err_i16 = -1;
            return err;
        }
#endif
        struct sigaction old_sa;
        if (sigaction(SIGCHLD, NULL, &old_sa) == 0 && old_sa.sa_handler == SIG_DFL &&
            !(old_sa.sa_flags & SA_NOCLDWAIT)) {
            struct sigaction sa;
            memset(&sa, 0, sizeof(sa));
            sa.sa_handler = SIG_DFL;
            sa.sa_flags = SA_NOCLDWAIT | SA_RESTART;
            sigemptyset(&sa.sa_mask);
            (void)sigaction(SIGCHLD, &sa, NULL);
        }
        while (atomic_load(&g_cwist_running)) {
            int client_fd = http_accept_blocking(server_fd);
            if (client_fd < 0) {
                int accept_err = errno;
                if (accept_err == EINTR) continue;
                if (accept_err == EBADF || accept_err == EINVAL || accept_err == ENOTSOCK) break;
                if (cwist_accept_error_should_retry(accept_err)) {
                    cwist_accept_error_backoff(accept_err);
                    continue;
                }
                err.error.err_i16 = -1;
                return err;
            }
            int nodelay = 1;
            setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
            handle_client_forking(server_fd, client_fd, handler, ctx);
        }
        err.error.err_i16 = 0;
        return err;
    }
#endif /* __wasi__ (no fork) */

    if (config->use_threading) {
        /* This loop submits to the classic dynamic pool, so initialise that
         * pool whatever CWIST_C1M_MODE says (cwist_app_listen_ex() may have
         * overridden it). */
        if (cwist_http_pool_init_mode(false) != 0) {
            err.error.err_i16 = -1;
            return err;
        }
        while (atomic_load(&g_cwist_running)) {
            int client_fd = http_accept_blocking(server_fd);
            if (client_fd < 0) {
                int accept_err = errno;
                if (accept_err == EINTR) continue;
                if (accept_err == EBADF || accept_err == EINVAL || accept_err == ENOTSOCK) break;
                if (cwist_accept_error_should_retry(accept_err)) {
                    cwist_accept_error_backoff(accept_err);
                    continue;
                }
                continue;
            }
            int nodelay = 1;
            setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
            cwist_http_pool_submit(client_fd, handler, ctx);
        }
        cwist_http_pool_destroy();
        err.error.err_i16 = 0;
        return err;
    }

#ifdef __linux__
    if (config->use_epoll) {
        int flags = fcntl(server_fd, F_GETFL, 0);
        if (flags >= 0) fcntl(server_fd, F_SETFL, flags | O_NONBLOCK);

        int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
        if (epoll_fd < 0) {
            err.error.err_i16 = -1;
            return err;
        }
        struct epoll_event event;
        event.events = EPOLLIN | EPOLLET;
        event.data.fd = server_fd;
        if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, server_fd, &event) < 0) {
            close(epoll_fd);
            err.error.err_i16 = -1;
            return err;
        }

        while (atomic_load(&g_cwist_running)) {
            struct epoll_event events[1024];
            /* Bounded under TSan so a deferred SIGTERM gets to run; see
             * http_accept_blocking(). */
            int count = epoll_wait(epoll_fd, events, 1024, HTTP_ACCEPT_WAIT_MS);
            if (count < 0) {
                if (errno == EINTR) continue;
                if (errno == EBADF) break;
                break;
            }
            for (int i = 0; i < count; i++) {
                if (events[i].data.fd == server_fd) {
                    while (1) {
#if defined(SOCK_CLOEXEC)
                        int client_fd = accept4(server_fd, NULL, NULL, SOCK_CLOEXEC);
#else
                        int client_fd = accept(server_fd, NULL, NULL);
#endif
                        if (client_fd >= 0) {
                            int nodelay = 1;
                            setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay,
                                       sizeof(nodelay));
                            handler(client_fd, ctx);
                        } else {
                            int accept_err = errno;
                            if (accept_err == EAGAIN || accept_err == EWOULDBLOCK) break;
                            if (accept_err == EBADF || accept_err == EINVAL ||
                                accept_err == ENOTSOCK)
                                goto epoll_exit;
                            if (accept_err == EINTR) continue;
                            if (cwist_accept_error_should_retry(accept_err)) {
                                cwist_accept_error_backoff(accept_err);
                                continue;
                            }
                            err.error.err_i16 = -1;
                            close(epoll_fd);
                            return err;
                        }
                    }
                }
            }
        }
    epoll_exit:
        close(epoll_fd);
        err.error.err_i16 = 0;
        return err;
    }
#endif

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    if (config->use_epoll) {
        int flags = fcntl(server_fd, F_GETFL, 0);
        if (flags >= 0) fcntl(server_fd, F_SETFL, flags | O_NONBLOCK);

        int kqueue_fd = kqueue();
        if (kqueue_fd < 0) {
            err.error.err_i16 = -1;
            return err;
        }
        {
            int kq_fl = fcntl(kqueue_fd, F_GETFD, 0);
            if (kq_fl >= 0) fcntl(kqueue_fd, F_SETFD, kq_fl | FD_CLOEXEC);
        }
        struct kevent change;
        EV_SET(&change, server_fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NULL);
        if (kevent(kqueue_fd, &change, 1, NULL, 0, NULL) < 0) {
            close(kqueue_fd);
            err.error.err_i16 = -1;
            return err;
        }

        while (atomic_load(&g_cwist_running)) {
            struct kevent events[16];
            /* Bounded under TSan so a deferred SIGTERM gets to run; see
             * http_accept_blocking(). */
#ifdef HTTP_ACCEPT_TSAN
            const struct timespec wait_ts = {HTTP_ACCEPT_WAIT_MS / 1000,
                                             (HTTP_ACCEPT_WAIT_MS % 1000) * 1000000L};
            const struct timespec *wait_ptr = &wait_ts;
#else
            const struct timespec *wait_ptr = NULL;
#endif
            int count = kevent(kqueue_fd, NULL, 0, events, 16, wait_ptr);
            if (count < 0) {
                if (errno == EINTR) continue;
                if (errno == EBADF) break;
                break;
            }
            for (int i = 0; i < count; i++) {
                if ((int)events[i].ident == server_fd) {
                    while (1) {
                        int client_fd = accept(server_fd, NULL, NULL);
                        if (client_fd >= 0) {
                            int fd_fl = fcntl(client_fd, F_GETFD, 0);
                            if (fd_fl >= 0) fcntl(client_fd, F_SETFD, fd_fl | FD_CLOEXEC);
                            int nodelay = 1;
                            setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay,
                                       sizeof(nodelay));
                            handler(client_fd, ctx);
                        } else {
                            int accept_err = errno;
                            if (accept_err == EAGAIN || accept_err == EWOULDBLOCK) break;
                            if (accept_err == EBADF || accept_err == EINVAL ||
                                accept_err == ENOTSOCK)
                                goto kq_exit;
                            if (accept_err == EINTR) continue;
                            if (cwist_accept_error_should_retry(accept_err)) {
                                cwist_accept_error_backoff(accept_err);
                                continue;
                            }
                            err.error.err_i16 = -1;
                            close(kqueue_fd);
                            return err;
                        }
                    }
                }
            }
        }
    kq_exit:
        close(kqueue_fd);
        err.error.err_i16 = 0;
        return err;
    }
#endif

    return cwist_accept_socket(server_fd, NULL, handler, ctx);
}
#endif /* __wasi__ (socket server runtime) */
