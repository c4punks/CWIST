/**
 * @file shutdown.c
 * @brief Graceful shutdown implementation.
 */

#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/shutdown.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <pthread.h>
#include <errno.h>
#include <cwist/sys/platform.h>
#include "shutdown_internal.h"
#ifndef CWIST_PLATFORM_NO_PROC
#include <sys/socket.h>
#include <fcntl.h>
#include <stdint.h>
#ifdef __linux__
#include <sys/eventfd.h>
#endif
#endif

atomic_int g_cwist_running = 1;
int g_cwist_listen_fd = -1;
int g_cwist_udp_fd = -1;
/* Upper bound for the post-stop connection drain. Overridable with
 * CWIST_DRAIN_TIMEOUT (seconds; 0 skips the drain wait entirely). The drain
 * also exits early once no C1M connection is left, so an idle server no
 * longer sits out the full timeout on every shutdown. */
int g_cwist_drain_timeout_sec = 5;
int g_cwist_handle_signals = 1;

/**
 * @brief Constructor that initializes the drain timeout from the environment.
 *
 * Runs automatically before main(). If CWIST_DRAIN_TIMEOUT is set to a value
 * between 0 and 3600 (inclusive) it overrides g_cwist_drain_timeout_sec;
 * missing, empty, or malformed values leave the default in place, and an
 * invalid value is reported on stderr.
 */
static void __attribute__((constructor)) cwist_drain_timeout_init(void) {
    const char *env = getenv("CWIST_DRAIN_TIMEOUT");
    if (!env || !*env) return;
    char *end = NULL;
    long v = strtol(env, &end, 10);
    if (end && *end == '\0' && v >= 0 && v <= 3600) {
        g_cwist_drain_timeout_sec = (int)v;
    } else {
        fprintf(stderr, "[CWIST] Ignoring invalid CWIST_DRAIN_TIMEOUT=\"%s\" (using default %d)\n",
                env, g_cwist_drain_timeout_sec);
    }
}

#ifndef CWIST_PLATFORM_NO_PROC
/* Shutdown wake descriptor (see shutdown_internal.h): an eventfd on Linux,
 * else a pipe. Written from cwist_shutdown_request(), which may run in a
 * signal handler: write(2) is async-signal-safe and the descriptor is read
 * with one atomic load. */
static _Atomic int g_wake_rd = -1;
static _Atomic int g_wake_wr = -1;
static pthread_once_t g_wake_once = PTHREAD_ONCE_INIT;

static void cwist_shutdown_wake_signal(void) {
    int fd = atomic_load(&g_wake_wr);
    if (fd < 0) return;
    uint64_t one = 1;
    ssize_t w = write(fd, &one, sizeof(one)); /* EAGAIN: already readable */
    (void)w;
}

static void cwist_shutdown_wake_create(void) {
#ifdef __linux__
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0) return;
    atomic_store(&g_wake_wr, fd);
    atomic_store(&g_wake_rd, fd);
#else
    int p[2];
    if (pipe(p) != 0) return;
    for (int i = 0; i < 2; i++) {
        int fl = fcntl(p[i], F_GETFL, 0);
        if (fl >= 0) fcntl(p[i], F_SETFL, fl | O_NONBLOCK);
        fcntl(p[i], F_SETFD, FD_CLOEXEC);
    }
    atomic_store(&g_wake_wr, p[1]);
    atomic_store(&g_wake_rd, p[0]);
#endif
    /* A shutdown requested before the descriptor existed is reported too. */
    if (!atomic_load(&g_cwist_running)) cwist_shutdown_wake_signal();
}

int cwist_shutdown_wake_fd(void) {
    pthread_once(&g_wake_once, cwist_shutdown_wake_create);
    return atomic_load(&g_wake_rd);
}

/* Make the descriptor unreadable again (cwist_shutdown_reset). */
static void cwist_shutdown_wake_clear(void) {
    int fd = atomic_load(&g_wake_rd);
    if (fd < 0) return;
    uint64_t junk;
    while (read(fd, &junk, sizeof(junk)) > 0) {
    }
}
#else
int cwist_shutdown_wake_fd(void) {
    return -1;
}
#endif

/**
 * @brief Request a graceful shutdown of the server.
 *
 * Clears the g_cwist_running flag and releases the listening and UDP
 * descriptors (if open). Closing the listen descriptor also calls
 * shutdown(SHUT_RDWR) so accept() loops blocked in other threads wake up
 * with EINVAL. Safe to call more than once and from any thread: each
 * descriptor is claimed atomically, so a second call cannot close a
 * descriptor number that has been reused for an unrelated file.
 *
 * The UDP descriptor is only claimed, never closed here: the HTTP/3 loop
 * thread may be inside recvmmsg() on it, and closing under it both races
 * with the read and can later close a reused descriptor number. The loop
 * observes g_cwist_running within its poll timeout (<= 1s) and the owning
 * server path closes the descriptor after joining that thread.
 */
void cwist_shutdown_request(void) {
    atomic_store(&g_cwist_running, 0);
#ifndef CWIST_PLATFORM_NO_PROC
    /* Wake loops blocked in poll() (HTTP/2 sessions) so they send GOAWAY
     * now instead of at their next timeout (#1531). */
    cwist_shutdown_wake_signal();
#endif
    /* Take each descriptor atomically so a second request (another thread,
     * a signal, a repeated call) cannot close a number that has meanwhile
     * been reused for an unrelated file. */
    int fd = __atomic_exchange_n(&g_cwist_listen_fd, -1, __ATOMIC_SEQ_CST);
    if (fd >= 0) {
#ifndef CWIST_PLATFORM_NO_PROC
        /* close() alone does not interrupt an accept() already blocked in
         * another thread on Linux; shutdown() makes it return (EINVAL),
         * which the accept loops treat as the end of the server. */
        shutdown(fd, SHUT_RDWR);
#endif
        close(fd);
    }
    __atomic_exchange_n(&g_cwist_udp_fd, -1, __ATOMIC_SEQ_CST);
}

#ifndef CWIST_PLATFORM_NO_PROC
/**
 * @brief Signal handler for SIGTERM/SIGINT; forwards to cwist_shutdown_request().
 * @param sig Signal number (ignored).
 */
static void cwist_shutdown_handler(int sig) {
    (void)sig;
    int saved_errno = errno;
    cwist_shutdown_request();
    errno = saved_errno;
}
#endif

#ifndef CWIST_PLATFORM_NO_PROC
/* What SIGTERM/SIGINT did before CWIST installed its handlers, so
 * cwist_shutdown_restore_handlers() can put it back. Saved only on the first
 * install after a restore: a second install would otherwise record CWIST's
 * own handler as the previous one. */
static struct sigaction g_prev_sigterm;
static struct sigaction g_prev_sigint;
static bool g_prev_saved = false;
static pthread_mutex_t g_handler_lock = PTHREAD_MUTEX_INITIALIZER;

/**
 * @brief Install CWIST's SIGTERM/SIGINT handlers.
 *
 * Both signals are routed to cwist_shutdown_handler() with SA_RESTART. The
 * pre-existing handlers are saved on the first install after a restore so
 * cwist_shutdown_restore_handlers() can put them back; a second install
 * without a restore does not overwrite the saved handlers. The previous
 * handlers are only recorded when both sigaction() calls succeed. No-op while
 * g_cwist_handle_signals is 0, and on WASI hosts, which own the instance
 * lifecycle.
 */
void cwist_shutdown_install_handlers(void) {
    if (!g_cwist_handle_signals) return;
    struct sigaction sa, old_term, old_int;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sa.sa_handler = cwist_shutdown_handler;
    pthread_mutex_lock(&g_handler_lock);
    bool term_ok = sigaction(SIGTERM, &sa, &old_term) == 0;
    bool int_ok = sigaction(SIGINT, &sa, &old_int) == 0;
    if (!g_prev_saved && term_ok && int_ok) {
        g_prev_sigterm = old_term;
        g_prev_sigint = old_int;
        g_prev_saved = true;
    }
    pthread_mutex_unlock(&g_handler_lock);
}

/**
 * @brief Restore the SIGTERM/SIGINT handlers saved by the first
 * cwist_shutdown_install_handlers() call.
 *
 * Does nothing if no previous handlers were saved. After restoring, the saved
 * state is cleared so a later install records the handlers then in effect.
 * No-op on WASI hosts.
 */
void cwist_shutdown_restore_handlers(void) {
    pthread_mutex_lock(&g_handler_lock);
    if (g_prev_saved) {
        sigaction(SIGTERM, &g_prev_sigterm, NULL);
        sigaction(SIGINT, &g_prev_sigint, NULL);
        g_prev_saved = false;
    }
    pthread_mutex_unlock(&g_handler_lock);
}
#else
/**
 * @brief Install CWIST's SIGTERM/SIGINT handlers.
 *
 * Both signals are routed to cwist_shutdown_handler() with SA_RESTART. The
 * pre-existing handlers are saved on the first install after a restore so
 * cwist_shutdown_restore_handlers() can put them back; a second install
 * without a restore does not overwrite the saved handlers. The previous
 * handlers are only recorded when both sigaction() calls succeed. No-op on
 * WASI hosts, which own the instance lifecycle.
 */
void cwist_shutdown_install_handlers(void) {
    /* WASI hosts own the instance lifecycle; there are no signals to
     * install. Shutdown is driven by the host dropping the context. */
}

/**
 * @brief Restore the SIGTERM/SIGINT handlers saved by the first
 * cwist_shutdown_install_handlers() call.
 *
 * Does nothing if no previous handlers were saved. After restoring, the saved
 * state is cleared so a later install records the handlers then in effect.
 * No-op on WASI hosts.
 */
void cwist_shutdown_restore_handlers(void) {}
#endif

/**
 * @brief Reset shutdown state so the process can serve again.
 *
 * Sets g_cwist_running back to 1 and marks the listening and UDP descriptors
 * as closed (-1). Does not close any open descriptors or touch signal
 * handlers.
 */
void cwist_shutdown_reset(void) {
    atomic_store(&g_cwist_running, 1);
#ifndef CWIST_PLATFORM_NO_PROC
    cwist_shutdown_wake_clear();
#endif
    __atomic_store_n(&g_cwist_listen_fd, -1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_cwist_udp_fd, -1, __ATOMIC_SEQ_CST);
}
