#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* Deferred SQE submit failure (issue #1524).  Includes the implementation like
 * test_reactor_wake.c, with io_uring_enter submissions failing on demand.
 *
 * Checks: when the deferred batch cannot be submitted, flush_deferred() leaves
 * the fd open and the wait armed (it used to close the fd behind its owner's
 * back after 100 x 1 ms sleeps), keeps the SQE for the next round, and the run
 * loop submits it once the ring accepts again, so the owner's callback runs.
 * cwist_reactor_del() also drops a deferred POLL the kernel never saw.
 *
 * Skips (exit 0) when the reactor has no io_uring ring, unless
 * CWIST_TEST_REQUIRE_IO_URING=1.
 */
#include <stdio.h>
#if !defined(__linux__)
int main(void) {
    printf("test_reactor_deferred_submit: SKIP (io_uring is Linux-only)\n");
    return 0;
}
#else
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>

static int fail_submits;

/* Fail io_uring_enter calls that submit SQEs while fail_submits is set. */
static long test_syscall(long nr, ...) {
    va_list ap;
    va_start(ap, nr);
    long a[6];
    for (int i = 0; i < 6; i++) a[i] = va_arg(ap, long);
    va_end(ap);
#ifdef __NR_io_uring_enter
    if (nr == __NR_io_uring_enter && fail_submits && (unsigned)a[1] > 0) {
        errno = EAGAIN;
        return -1;
    }
#endif
    return syscall(nr, a[0], a[1], a[2], a[3], a[4], a[5]);
}

#define syscall test_syscall
#include "../src/sys/io/reactor.c"
#undef syscall

void *cwist_alloc(size_t size) {
    return calloc(1, size);
}
bool cwist_full_gc_enabled(void) {
    return false;
}
bool cwist_gc_scope_disown(void *ptr) {
    (void)ptr;
    return false;
}
void cwist_free(void *ptr) {
    free(ptr);
}
atomic_int g_cwist_running = 1;

static cwist_reactor_t *loop;
static int fired;
static cwist_reactor_timer_t watchdog;
static bool watchdog_fired;

static void ready_cb(int fd, void *ctx) {
    (void)ctx;
    char c;
    assert(read(fd, &c, 1) == 1);
    fired++;
    cwist_reactor_stop(loop);
}

static void never_cb(int fd, void *ctx) {
    (void)fd;
    (void)ctx;
    assert(!"a cancelled deferred POLL must not fire");
}

static void never_rx_cb(void *conn, int res) {
    (void)conn;
    (void)res;
    assert(!"a cancelled deferred IORING_OP_RECV must not fire");
}

static void watchdog_cb(void *ctx) {
    (void)ctx;
    watchdog_fired = true;
    cwist_reactor_stop(loop);
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

int main(void) {
    loop = cwist_reactor_create();
    assert(loop);
    if (loop->impl.use_epoll) {
        const char *req = getenv("CWIST_TEST_REQUIRE_IO_URING");
        cwist_reactor_destroy(loop);
        if (req && req[0] == '1') {
            fprintf(stderr, "test_reactor_deferred_submit: io_uring unavailable\n");
            return 1;
        }
        printf("test_reactor_deferred_submit: SKIP (no io_uring ring)\n");
        return 0;
    }

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) == 0);

    /* Arm from the run thread mid-dispatch: the POLL lands in the deferred
     * batch instead of the ring. */
    t_run_reactor = loop;
    loop->dispatching = true;
    int marker = 0;
    assert(cwist_reactor_add(loop, sv[0], ready_cb, &marker, sizeof(marker)));
    assert(loop->deferred_n == 1);

    fail_submits = 1;
    uint64_t t0 = now_ms();
    flush_deferred(loop);
    uint64_t took = now_ms() - t0;
    assert(took < 50); /* no nanosleep retry loop on the run thread */
    assert(fcntl(sv[0], F_GETFD) != -1); /* the owner's fd is still open */
    assert(loop->deferred_n == 1);       /* kept for the next round */
    assert(fired == 0);

    /* A deferred POLL the kernel never saw is dropped by del. */
    int other[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, other) == 0);
    assert(cwist_reactor_add(loop, other[0], never_cb, &marker, sizeof(marker)));
    assert(loop->deferred_n == 2);
    fail_submits = 0;
    cwist_reactor_del(loop, other[0]);
    assert(loop->deferred_n == 1);
    assert(loop->deferred_sqes[0].fd == sv[0]);
    close(other[0]);
    close(other[1]);

    /* Issue #1923: a deferred IORING_OP_RECV (deferred_ctxs[slot] == NULL)
     * must also be dropped by run-thread cwist_reactor_del(), and stale
     * deferred IORING_OP_RECV entries invalidated by a foreign-thread del
     * (fd_arm_gen_bump) must be filtered out by queue_deferred() and
     * flush_deferred() instead of being submitted for a closed fd/freed buf. */
    cwist_reactor_set_rx_cb(loop, never_rx_cb);
    int rx_sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, rx_sv) == 0);
    char *rx_buf = (char *)malloc(64);
    void *rx_conn = malloc(64);
    assert(rx_buf && rx_conn);
    assert(cwist_reactor_recv_arm(loop, rx_sv[0], rx_buf, 64, rx_conn, NULL));
    assert(loop->deferred_n == 2);
    assert(loop->deferred_ctxs[1] == NULL);
    cwist_reactor_del(loop, rx_sv[0]);
    assert(loop->deferred_n == 1);
    assert(loop->deferred_sqes[0].fd == sv[0]);
    close(rx_sv[0]);
    close(rx_sv[1]);
    free(rx_buf);
    free(rx_conn);

    /* Foreign-thread del invalidation via arm_gen for deferred IORING_OP_RECV. */
    int rx_foreign[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, rx_foreign) == 0);
    char *rx_buf2 = (char *)malloc(64);
    void *rx_conn2 = malloc(64);
    assert(rx_buf2 && rx_conn2);
    assert(cwist_reactor_recv_arm(loop, rx_foreign[0], rx_buf2, 64, rx_conn2, NULL));
    assert(loop->deferred_n == 2);
    fd_arm_gen_bump(rx_foreign[0], false);
    uint32_t tail_before = *loop->impl.sq_tail;
    queue_deferred(loop);
    assert(loop->deferred_n == 0);
    /* Only sv[0]'s POLL_ADD was queued; rx_foreign[0]'s stale RECV was dropped. */
    assert(*loop->impl.sq_tail - tail_before == 1);
    assert(loop->sq_unsubmitted == 1);
    /* Also verify flush_deferred() drops a stale deferred IORING_OP_RECV. */
    assert(cwist_reactor_recv_arm(loop, rx_foreign[0], rx_buf2, 64, rx_conn2, NULL));
    assert(loop->deferred_n == 1);
    fd_arm_gen_bump(rx_foreign[0], false);
    tail_before = *loop->impl.sq_tail;
    flush_deferred(loop);
    assert(loop->deferred_n == 0);
    assert(*loop->impl.sq_tail == tail_before);
    close(rx_foreign[0]);
    close(rx_foreign[1]);
    free(rx_buf2);
    free(rx_conn2);

    /* The ring accepts again: the next round submits the kept POLL and the
     * owner sees its readiness. */
    loop->dispatching = false;
    t_run_reactor = NULL;
    assert(write(sv[1], "x", 1) == 1);
    cwist_reactor_timer_init(&watchdog, watchdog_cb, NULL);
    assert(cwist_reactor_timer_arm(loop, &watchdog, 2000000));
    cwist_reactor_run(loop);
    assert(!watchdog_fired);
    assert(fired == 1);
    assert(loop->deferred_n == 0);

    cwist_reactor_destroy(loop);
    close(sv[0]);
    close(sv[1]);
    printf("test_reactor_deferred_submit: OK\n");
    return 0;
}
#endif
