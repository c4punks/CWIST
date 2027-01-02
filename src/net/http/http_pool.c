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
#include <cwist/sys/app/shutdown.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/log.h>
#include <cwist/sys/metrics/metrics.h>
#include <ttak/mols_control.h>
#include <ttak/net/lattice.h>
#include <ttak/priority/scheduler.h>
#include "async_internal.h"
#include "cond_clock.h"
#include "http_live.h"
#include "../../sys/io/reactor_rx.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#if defined(CWIST_PLATFORM_HOSTED) && !defined(CWIST_PLATFORM_NO_PROC)
#include <sys/mman.h>
#endif
#ifndef CWIST_PLATFORM_NO_PROC
#include <sys/resource.h>
#endif
#ifndef CWIST_BAREMETAL
#include <sys/socket.h>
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

size_t cwist_http_priv_rr_index = 0;
long cwist_http_priv_thread_count = 0;
cwist_http_priv_worker_t *cwist_http_priv_workers = NULL;
_Atomic uint32_t *cwist_http_priv_worker_loads = NULL;

_Atomic long cwist_http_priv_inflight = 0;
_Atomic bool cwist_http_priv_pool_stopping = false;
/* Shared across forked workers, like the TLS counters (#1672). */
static _Atomic long g_http_continuation_shed_local = 0;
_Atomic long *cwist_http_priv_continuation_shed_ptr = &g_http_continuation_shed_local;
#if defined(CWIST_PLATFORM_HOSTED) && !defined(CWIST_PLATFORM_NO_PROC)
__attribute__((constructor)) static void http_shed_counter_share(void) {
    void *shared =
        mmap(NULL, sizeof(_Atomic long), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared != MAP_FAILED) cwist_http_priv_continuation_shed_ptr = (_Atomic long *)shared;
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
    return atomic_load_explicit(cwist_http_priv_continuation_shed_ptr, memory_order_relaxed);
}

/** Live C1M connections (accepted, not yet closed). The shutdown drain in
 * cwist_app_listen_ex polls this to exit early once nothing is left.
 * Acquire pairs with the handlers' release decrement, so once the drain sees
 * zero, everything those handlers did happens before cwist_app_destroy(). */
long cwist_http_inflight_count(void) {
    return atomic_load_explicit(&cwist_http_priv_inflight, memory_order_acquire);
}

void cwist_http_inflight_release(void) {
    /* Clamp at zero: a stray or double release (the DETACH_HELD handoff owns
     * one slot for a whole thread lifetime, #1523) must never wrap the
     * counter the shutdown drain trusts to reach zero. */
    long prev = atomic_load_explicit(&cwist_http_priv_inflight, memory_order_relaxed);
    while (prev > 0) {
        if (atomic_compare_exchange_weak_explicit(&cwist_http_priv_inflight, &prev, prev - 1,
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
long cwist_http_priv_inflight_limit(void) {
    long base = cwist_http_priv_thread_count > 0 ? cwist_http_priv_thread_count : get_optimal_thread_count();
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

const char cwist_http_priv_http_503[] =
    "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
const size_t cwist_http_priv_http_503_len = sizeof(cwist_http_priv_http_503) - 1;

static _Thread_local cwist_http_priv_worker_t *t_current_worker = NULL;

/**
 * @brief Reactor worker main loop for the C1M pool.
 * @param arg cwist_http_priv_worker_t for this thread.
 * @return NULL when the reactor stops.
 */
static void *http_pool_worker(void *arg) {
    cwist_http_priv_worker_t *w = (cwist_http_priv_worker_t *)arg;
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
    if (atomic_load(&cwist_http_priv_pool_stopping)) {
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
                if (current > cwist_http_priv_thread_count) {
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
            atomic_fetch_sub_explicit(&cwist_http_priv_inflight, 1, memory_order_release);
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
    atomic_store(&cwist_http_priv_pool_stopping, false);
    cwist_http_priv_thread_count = get_optimal_thread_count();

    if (use_c1m) {
        /* Pre-allocate reactor workers for async path (CWIST_C1M_MODE=1) */
        cwist_http_priv_workers = cwist_alloc(cwist_http_priv_thread_count * sizeof(cwist_http_priv_worker_t));
        if (!cwist_http_priv_workers) return -1;
        cwist_http_priv_worker_loads = cwist_alloc(cwist_http_priv_thread_count * sizeof(_Atomic uint32_t));
        if (!cwist_http_priv_worker_loads) {
            cwist_free(cwist_http_priv_workers);
            cwist_http_priv_workers = NULL;
            return -1;
        }
        if (cwist_full_gc_enabled()) {
            cwist_gc_scope_disown(cwist_http_priv_workers);
            cwist_gc_scope_disown(cwist_http_priv_worker_loads);
        }
        for (int i = 0; i < cwist_http_priv_thread_count; i++) atomic_init(&cwist_http_priv_worker_loads[i], 0);
        cwist_http_priv_rr_index = 0;
        memset(cwist_http_priv_workers, 0, cwist_http_priv_thread_count * sizeof(cwist_http_priv_worker_t));

        for (int i = 0; i < cwist_http_priv_thread_count; i++) {
            cwist_http_priv_workers[i].reactor = cwist_reactor_create();
            if (!cwist_http_priv_workers[i].reactor) {
                for (int j = 0; j < i; j++) {
                    cwist_reactor_stop(cwist_http_priv_workers[j].reactor);
                    pthread_join(cwist_http_priv_workers[j].thread, NULL);
                    cwist_reactor_destroy(cwist_http_priv_workers[j].reactor);
                }
                cwist_free(cwist_http_priv_workers);
                cwist_free(cwist_http_priv_worker_loads);
                cwist_http_priv_workers = NULL;
                cwist_http_priv_worker_loads = NULL;
                return -1;
            }
            /* RX-uring receive path: route tagged RECV completions into the
             * HTTP connection state machine (no-op where unsupported). */
            cwist_reactor_set_rx_cb(cwist_http_priv_workers[i].reactor, cwist_http_priv_rx_recv_cb);
            cwist_reactor_set_rx_pbuf_cb(cwist_http_priv_workers[i].reactor, cwist_http_priv_rx_pbuf_cb);
            cwist_reactor_set_rx_pbuf_multishot_cb(cwist_http_priv_workers[i].reactor, cwist_http_priv_rx_pbuf_mshot_cb);
            cwist_http_priv_workers[i].worker_id = (uint32_t)i;
            atomic_init(&cwist_http_priv_workers[i].reap_incoming, NULL);
            /* Armed before the reactor runs, which the timer API allows. */
            cwist_reactor_timer_init(&cwist_http_priv_workers[i].reap_timer, cwist_http_priv_reap_sweep_cb, &cwist_http_priv_workers[i]);
            cwist_reactor_timer_arm(cwist_http_priv_workers[i].reactor, &cwist_http_priv_workers[i].reap_timer,
                                    cwist_http_priv_reap_interval_us());
            if (pthread_create(&cwist_http_priv_workers[i].thread, NULL, http_pool_worker, &cwist_http_priv_workers[i]) != 0) {
                cwist_reactor_destroy(cwist_http_priv_workers[i].reactor);
                for (int j = 0; j < i; j++) {
                    cwist_reactor_stop(cwist_http_priv_workers[j].reactor);
                    pthread_join(cwist_http_priv_workers[j].thread, NULL);
                    cwist_reactor_destroy(cwist_http_priv_workers[j].reactor);
                }
                cwist_free(cwist_http_priv_workers);
                cwist_free(cwist_http_priv_worker_loads);
                cwist_http_priv_workers = NULL;
                cwist_http_priv_worker_loads = NULL;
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
        long prewarm = cwist_http_priv_thread_count;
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
    long limit = cwist_http_priv_inflight_limit();
    long inflight = atomic_fetch_add_explicit(&cwist_http_priv_inflight, 1, memory_order_acq_rel) + 1;
    if (inflight > limit) {
        atomic_fetch_sub_explicit(&cwist_http_priv_inflight, 1, memory_order_release);
#ifdef MSG_NOSIGNAL
        send(client_fd, cwist_http_priv_http_503, cwist_http_priv_http_503_len, MSG_NOSIGNAL | MSG_DONTWAIT);
#endif
        close(client_fd);
        http_pool_drop_task_ctx(handler, ctx);
        return false;
    }

    if (!atomic_load_explicit(&g_dyn_pool.running, memory_order_acquire) ||
        !g_dyn_pool.primitives_live) {
        atomic_fetch_sub_explicit(&cwist_http_priv_inflight, 1, memory_order_release);
        close(client_fd);
        http_pool_drop_task_ctx(handler, ctx);
        return false;
    }

    http_pool_task_t *node = cwist_alloc(sizeof(*node));
    if (!node) {
        atomic_fetch_sub_explicit(&cwist_http_priv_inflight, 1, memory_order_release);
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
        atomic_fetch_sub_explicit(&cwist_http_priv_inflight, 1, memory_order_release);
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
    atomic_store(&cwist_http_priv_pool_stopping, true);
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
            atomic_fetch_sub_explicit(&cwist_http_priv_inflight, 1, memory_order_release);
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

    if (cwist_http_priv_workers) {
        for (int i = 0; i < cwist_http_priv_thread_count; i++) {
            if (cwist_http_priv_workers[i].reactor) {
                cwist_reactor_stop(cwist_http_priv_workers[i].reactor);
            }
        }
        for (int i = 0; i < cwist_http_priv_thread_count; i++) {
            pthread_join(cwist_http_priv_workers[i].thread, NULL);
        }
        /* Teardown reap lists while reactors are still alive so rx_release()
         * never compares a dangling pointer and surviving deferred conns have
         * c->reactor cleared before reactor_destroy() drains posts. */
        for (int i = 0; i < cwist_http_priv_thread_count; i++) {
            cwist_http_priv_reap_teardown(&cwist_http_priv_workers[i]);
        }
        for (int i = 0; i < cwist_http_priv_thread_count; i++) {
            if (cwist_http_priv_workers[i].reactor) {
                cwist_reactor_destroy(cwist_http_priv_workers[i].reactor);
                cwist_http_priv_workers[i].reactor = NULL;
            }
        }
        cwist_free(cwist_http_priv_workers);
        cwist_http_priv_workers = NULL;
        if (cwist_http_priv_worker_loads) {
            cwist_free(cwist_http_priv_worker_loads);
            cwist_http_priv_worker_loads = NULL;
        }
    }
}
/* --- End Thread Pool --- */
#endif /* !CWIST_PLATFORM_NO_SOCKETS (socket worker runtime) */
