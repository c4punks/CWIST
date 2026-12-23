#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <cwist/sys/app/app.h>
#include <cwist/sys/io/reactor.h>
#include <cwist/net/http/http.h>
#include <cwist/net/http/https.h>
#include <cwist/net/http/http2.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/sys/app/shutdown.h>
#include "../../sys/io/reactor_rx.h"
#include "async_internal.h"
#include "sockopts.h"
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netinet/tcp.h>
#if defined(__linux__)
#include <cwist/sys/io/uring_sqpoll.h>
#endif

static cwist_reactor_t *g_reactor = NULL;

#define ASYNC_ACCEPT_REARM_MAX_ATTEMPTS 1000
#define ASYNC_ACCEPT_REARM_DELAY_US 10000
/* Pause before accepting again after EMFILE/ENFILE/ENOBUFS/ENOMEM. */
#define ASYNC_ACCEPT_BACKOFF_US 100000

static cwist_reactor_timer_t g_accept_rearm_timer;
static unsigned int g_accept_rearm_attempt;
static bool g_accept_rearm_pending;
/* One log line per exhaustion episode; cleared by the next accepted socket. */
static bool g_accept_backoff_logged;

static void async_accept_cb(int fd, void *ctx);

/**
 * @brief Report whether an accept error means the process ran out of a
 *        resource (descriptors, socket buffers, memory).
 */
static bool async_accept_error_is_exhaustion(int err) {
    return err == EMFILE || err == ENFILE || err == ENOBUFS || err == ENOMEM;
}

/**
 * @brief Pause accepting after a resource-exhaustion accept error.
 *
 * The connection that could not be accepted stays in the backlog, so the
 * listener is still readable: re-arming it at once fires again in the same
 * reactor round and the acceptor spins at 100% CPU. Leave the listener
 * disarmed and let the re-arm timer put it back after
 * ASYNC_ACCEPT_BACKOFF_US. Run thread only.
 * @return true when the backoff timer is armed (or already pending); false
 *         when the timer could not be armed and the caller must re-arm.
 */
static bool async_accept_backoff(cwist_app *app, int err) {
    if (g_accept_rearm_pending) return true;
    g_accept_rearm_pending = true;
    g_accept_rearm_timer.ctx = app;
    if (!cwist_reactor_timer_arm(g_reactor, &g_accept_rearm_timer, ASYNC_ACCEPT_BACKOFF_US)) {
        g_accept_rearm_pending = false;
        return false;
    }
    if (!g_accept_backoff_logged) {
        g_accept_backoff_logged = true;
        fprintf(stderr, "[async] accept() failed: %s; pausing accept for %d ms at a time\n",
                strerror(err), ASYNC_ACCEPT_BACKOFF_US / 1000);
    }
    return true;
}

static void async_accept_rearm_schedule(cwist_app *app) {
    if (g_accept_rearm_pending) return;
    if (g_accept_rearm_attempt >= ASYNC_ACCEPT_REARM_MAX_ATTEMPTS) {
        fprintf(stderr, "[async] FATAL: listen socket re-arm failed 1000x; this worker stopped accepting\n");
        return;
    }
    g_accept_rearm_attempt++;
    g_accept_rearm_pending = true;
    g_accept_rearm_timer.ctx = app;
    if (!cwist_reactor_timer_arm(g_reactor, &g_accept_rearm_timer, ASYNC_ACCEPT_REARM_DELAY_US)) {
        g_accept_rearm_pending = false;
        fprintf(stderr, "[async] FATAL: listen socket re-arm timer failed; this worker stopped accepting\n");
    }
}

static void async_accept_rearm_cb(void *ctx) {
    cwist_app *app = ctx;
    g_accept_rearm_pending = false;
    if (!g_reactor) return;
    if (!atomic_load(&g_cwist_running)) {
        cwist_reactor_stop(g_reactor);
        return;
    }
    if (cwist_reactor_add(g_reactor, __atomic_load_n(&g_cwist_listen_fd, __ATOMIC_SEQ_CST),
                          async_accept_cb, &app, sizeof(app))) {
        g_accept_rearm_attempt = 0;
        return;
    }
    async_accept_rearm_schedule(app);
}

/**
 * @brief Decide whether the app is fully configured for HTTPS serving.
 *
 * Checks that the app pointer is non-NULL and that SSL mode, an SSL context,
 * and an HTTPS request handler are all present. No side effects; read-only.
 *
 * @param app Application object, may be NULL.
 * @return true if HTTPS dispatch can be used for accepted connections.
 */
static bool app_use_https(const cwist_app *app) {
    return app && app->use_ssl && app->ssl_ctx && app->https_request_handler;
}

/**
 * @brief Hand one accepted socket to the HTTPS dispatcher or the HTTP pool.
 *
 * Shared by the one-shot POLL accept loop and the io_uring multishot accept
 * path; the socket is already non-blocking. Connections accepted while SSL is
 * requested but not fully configured are closed with a warning.
 */
static void async_accept_dispatch(cwist_app *app, int client_fd) {
    /* The fd number may have been a closed socket's: reset its epoll
     * registration hint before the first arm. */
    cwist_reactor_fd_forget(client_fd);
    int nodelay = 1;
    setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
#if defined(__linux__) && defined(TCP_QUICKACK)
    int quickack = 1;
    setsockopt(client_fd, IPPROTO_TCP, TCP_QUICKACK, &quickack, sizeof(quickack));
#endif

    if (app_use_https(app)) {
        cwist_https_dispatch(client_fd, app->ssl_ctx, app->https_request_handler, app);
    } else if (app && !app->use_ssl) {
        if (!cwist_http_pool_submit_async(client_fd, cwist_app_http_handler_async, app)) {
            /* http_pool_submit_async_common() closes client_fd or schedules reap on failure. */
        }
    } else {
        fprintf(
            stderr,
            "[async] SSL request accepted but HTTPS not ready (use_ssl=%d ssl_ctx=%p handler=%p), closing fd=%d\n",
            app ? app->use_ssl : -1, app ? (void *)app->ssl_ctx : NULL,
            app ? (void *)app->https_request_handler : NULL, client_fd);
        close(client_fd);
    }
}

#if defined(__linux__)
/* Multishot-accept arm context: outlives the registration, so it is static
 * (one async server loop per process, like g_reactor). */
typedef struct {
    cwist_app *app;
    int listen_fd;
} async_accept_ctx_t;
static async_accept_ctx_t g_accept_ctx;

static void async_accept_cb(int fd, void *ctx);

/**
 * @brief io_uring multishot-accept completion; one call per accepted fd.
 *
 * A negative fd is a terminal status (-errno): the multishot accept ended
 * (e.g. IORING_ACCEPT_MULTISHOT unsupported on this kernel), so the proven
 * one-shot POLL + accept4 loop takes over the listener. Runs on the reactor
 * thread; the reactor has already released the accept slot when this returns.
 */
static void async_accept_uring_cb(void *ctx, int fd) {
    async_accept_ctx_t *ac = (async_accept_ctx_t *)ctx;
    if (fd < 0) {
        if (g_reactor && atomic_load(&g_cwist_running)) {
            /* EMFILE and friends end the multishot accept too; resume on
             * the one-shot path only after the backoff. */
            if (async_accept_error_is_exhaustion(-fd) && async_accept_backoff(ac->app, -fd)) {
                return;
            }
            if (cwist_reactor_add(g_reactor, ac->listen_fd, async_accept_cb, &ac->app,
                                  sizeof(ac->app))) {
                return;
            }
            /* Same bounded asynchronous backoff as the normal listener
             * re-arm path: never drop the listener silently on a transient
             * submission/allocation failure. */
            async_accept_rearm_schedule(ac->app);
        }
        return;
    }
    g_accept_backoff_logged = false;
    async_accept_dispatch(ac->app, fd);
}
#endif

/**
 * @brief Reactor callback: accept pending connections on a listening socket.
 *
 * Accepts all currently queued connections in a loop (non-blocking), then
 * hands each to async_accept_dispatch().
 *
 * After the accept loop drains, the listening socket is re-armed so the worker
 * keeps accepting: transient reactor re-add failures (e.g. a full io_uring SQ)
 * are retried by a reactor timer up to 1000 times with a 10 ms backoff before
 * giving up with a fatal message, never by sleeping in this callback. When
 * accept failed with EMFILE/ENFILE/ENOBUFS/ENOMEM the listener is left
 * disarmed for ASYNC_ACCEPT_BACKOFF_US instead (see async_accept_backoff()). If the
 * process is shutting down (@c g_cwist_running cleared),
 * the reactor is stopped instead. Runs on a reactor worker thread; the
 * accepted sockets are owned by the HTTP/HTTPS pools once dispatched.
 *
 * @param fd    Listening socket fd that became readable.
 * @param ctx   Reactor slot payload holding the `cwist_app *` pointer.
 */
static void async_accept_cb(int fd, void *ctx) {
    /* ctx is the reactor slot's inline payload holding the app pointer. */
    cwist_app *app = *(cwist_app **)ctx;
    int client_fd;
#if defined(__linux__)
    while ((client_fd = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK)) >= 0) {
#else
    /* The peer address is not used. Passing a buffer here was a stack
     * overflow: the listener is dual-stack (AF_INET6), so accept() set len
     * to sizeof(struct sockaddr_in6), and the next accept() of the same
     * burst wrote that many bytes into a struct sockaddr_in. */
    while ((client_fd = accept(fd, NULL, NULL)) >= 0) {
        int fd_fl = fcntl(client_fd, F_GETFD, 0);
        if (fd_fl >= 0) fcntl(client_fd, F_SETFD, fd_fl | FD_CLOEXEC);
#endif
        g_accept_backoff_logged = false;
        async_accept_dispatch(app, client_fd);
    }
    int accept_err = errno;

    /* Re-arm through the reactor timer so submission backoff never blocks
     * this worker's other connections. */
    if (g_reactor) {
        if (atomic_load(&g_cwist_running)) {
            if (async_accept_error_is_exhaustion(accept_err) &&
                async_accept_backoff(app, accept_err)) {
                return;
            }
            if (cwist_reactor_add(g_reactor, fd, async_accept_cb, &app, sizeof(app))) {
                g_accept_rearm_attempt = 0;
                return;
            }
            async_accept_rearm_schedule(app);
        } else {
            cwist_reactor_stop(g_reactor);
        }
    }
}

/**
 * @brief Run the async (reactor-based) HTTP/HTTPS server loop for C1M scale.
 *
 * Initializes the HTTP reactor workers and, for HTTPS, the handshake pool.
 * The mode is explicit rather than re-reading CWIST_C1M_MODE, which
 * cwist_app_listen_ex() may have overridden. Sets the server socket
 * non-blocking, enables SO_REUSEPORT when available, creates the reactor, and
 * registers the accept callback on @p server_fd. Blocks in cwist_reactor_run()
 * until the reactor is stopped (e.g. on shutdown), then tears down the reactor
 * and the thread pool that was initialized.
 *
 * @param server_fd Listening socket to serve; set non-blocking on entry.
 * @param app       Application object; NULL or partially configured apps fall
 *                  back to plain HTTP.
 * @return cwist_error_t with @c err_i16 set to 0 on orderly shutdown, or -1 if
 *         setup failed (pool init, fcntl, or reactor creation); on the -1 path
 *         any initialized resources are cleaned up first and a message is
 *         printed to stderr.
 */
/**
 * @brief Wait for in-flight C1M connections before the pools are destroyed.
 *
 * The acceptor has stopped; the worker reactors keep running through the
 * drain (they ignore g_cwist_running), the sweep closes connections between
 * requests at once, and responses marked Connection: close finish on their
 * own. Returns as soon as nothing is left or the drain timeout passes.
 * Runs on the acceptor thread; #1522.
 */
static void async_server_drain(void) {
    if (g_cwist_drain_timeout_sec <= 0) return;
    if (cwist_http_inflight_count() <= 0) return;
    printf("[CWIST] Draining connections for %d seconds...\n", g_cwist_drain_timeout_sec);
    for (int i = 0; i < g_cwist_drain_timeout_sec * 10; i++) {
        if (cwist_http_inflight_count() <= 0) return;
        usleep(100 * 1000);
    }
}

cwist_error_t cwist_async_server_loop(int server_fd, cwist_app *app) {
    cwist_error_t err;
    memset(&err, 0, sizeof(err));
    err.errtype = CWIST_ERR_INT16;
    err.error.err_i16 = -1;

    /* The HTTPS pool also serves cleartext HTTP/2 (h2c) sessions (#1584). */
    bool use_https_pool = app_use_https(app) || (app && !app->use_ssl && app->use_http2);
    if (use_https_pool && https_pool_init() != 0) {
        fprintf(stderr, "[async] Failed to init HTTPS thread pool\n");
        return err;
    }
    /* This loop only drives reactor workers: do not re-read CWIST_C1M_MODE,
     * which cwist_app_listen_ex() may have overridden. HTTPS uses these same
     * workers after the handshake pool establishes HTTP/1.1 TLS sessions. */
    if (cwist_http_pool_init_mode(true) != 0) {
        fprintf(stderr, "[async] Failed to init HTTP thread pool\n");
        if (use_https_pool) https_pool_destroy();
        return err;
    }

    int flags = fcntl(server_fd, F_GETFL, 0);
    if (flags < 0 || fcntl(server_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        perror("[async] Failed to set server socket non-blocking");
        if (use_https_pool) https_pool_destroy();
        cwist_http_pool_destroy();
        return err;
    }

#if defined(SO_REUSEPORT)
    if (cwist_reuseport_enabled()) {
        int reuseport = 1;
        setsockopt(server_fd, SOL_SOCKET, SO_REUSEPORT, &reuseport, sizeof(reuseport));
    }
#endif

    g_reactor = cwist_reactor_create();
    if (!g_reactor) {
        fprintf(stderr, "[async] Failed to create reactor\n");
        if (use_https_pool) https_pool_destroy();
        cwist_http_pool_destroy();
        return err;
    }

    g_accept_rearm_attempt = 0;
    g_accept_rearm_pending = false;
    cwist_reactor_timer_init(&g_accept_rearm_timer, async_accept_rearm_cb, app);

#if defined(__linux__)
    /* io_uring reactors: one multishot ACCEPT SQE replaces the one-shot
     * POLL + accept4 drain loop. Arm failure (no ring, knob off) and a
     * terminal completion both land on the legacy path. */
    g_accept_ctx = (async_accept_ctx_t){.app = app, .listen_fd = server_fd};
    if (!cwist_reactor_accept_arm(g_reactor, server_fd, async_accept_uring_cb, &g_accept_ctx))
#endif
        if (!cwist_reactor_add(g_reactor, server_fd, async_accept_cb, &app, sizeof(app))) {
            fprintf(stderr, "[async] Failed to register listener\n");
            cwist_reactor_destroy(g_reactor);
            g_reactor = NULL;
            if (use_https_pool) https_pool_destroy();
            cwist_http_pool_destroy();
            return err;
        }

    int prev_listen_fd = __atomic_exchange_n(&g_cwist_listen_fd, server_fd, __ATOMIC_SEQ_CST);
#if defined(__linux__)
    cwist_sqpoll_ring_t sq_probe;
    if (cwist_io_uring_init_sqpoll(&sq_probe, 64, 1000) == 0) {
        printf("[io_uring/SQPOLL] Kernel submission poller verified (0-syscall I/O enabled).\n");
        cwist_io_uring_destroy_sqpoll(&sq_probe);
    }
#endif
    printf("[io_uring/kqueue/epoll] Reactor started for C1M scale.\n");

    cwist_reactor_run(g_reactor);

    if (prev_listen_fd != server_fd) {
        int expected = server_fd;
        __atomic_compare_exchange_n(&g_cwist_listen_fd, &expected, -1, false, __ATOMIC_SEQ_CST,
                                    __ATOMIC_SEQ_CST);
    }

    cwist_reactor_destroy(g_reactor);
    g_reactor = NULL;

    async_server_drain();

    if (use_https_pool) https_pool_destroy();
    cwist_http_pool_destroy();

    err.error.err_i16 = 0;
    return err;
}
