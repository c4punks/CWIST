#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* CQ grace order (#1643): re-arms parked by a dispatch batch must reach the
 * kernel before cwist_reactor_run() spins on the completion ring. Otherwise
 * an event on a re-armed descriptor cannot end the spin and waits it out.
 *
 * The grace is set to GRACE_MS, far above its default, so the wrong order
 * shows up as a wait of most of GRACE_MS. Includes the implementation, like
 * test_reactor_wake.c, to tell the io_uring backend from the epoll one. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "../src/sys/io/reactor.c"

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

#ifdef __linux__
enum { GRACE_MS = 900, LIMIT_MS = 500 };

static cwist_reactor_t *loop;
static int fds[2];
static atomic_int events;
static struct timespec second_at;

static void on_readable(int fd, void *ctx) {
    (void)ctx;
    char c;
    assert(read(fd, &c, 1) == 1);
    if (atomic_load(&events) == 1) {
        assert(clock_gettime(CLOCK_MONOTONIC, &second_at) == 0);
        cwist_reactor_stop(loop);
    } else {
        int unused = 0;
        assert(cwist_reactor_add(loop, fd, on_readable, &unused, sizeof(unused)));
    }
    atomic_fetch_add(&events, 1);
}

static void *writer(void *arg) {
    struct timespec *sent = arg;
    assert(write(fds[1], "a", 1) == 1);
    while (atomic_load(&events) < 1) usleep(1000);
    usleep(50000); /* the reactor is in its grace spin by now */
    assert(clock_gettime(CLOCK_MONOTONIC, sent) == 0);
    assert(write(fds[1], "b", 1) == 1);
    return NULL;
}

int main(void) {
    assert(setenv("CWIST_REACTOR_CQ_GRACE_NS", "900000000", 1) == 0);
    loop = cwist_reactor_create();
    assert(loop);
    if (loop->impl.use_epoll) {
        cwist_reactor_destroy(loop);
        printf("[SKIP] CQ grace order: io_uring backend unavailable\n");
        return 0;
    }
    assert(pipe(fds) == 0);
    int unused = 0;
    assert(cwist_reactor_add(loop, fds[0], on_readable, &unused, sizeof(unused)));
    struct timespec sent;
    pthread_t thread;
    assert(pthread_create(&thread, NULL, writer, &sent) == 0);
    cwist_reactor_run(loop);
    assert(pthread_join(thread, NULL) == 0);
    assert(atomic_load(&events) == 2);
    double ms =
        (second_at.tv_sec - sent.tv_sec) * 1000.0 + (second_at.tv_nsec - sent.tv_nsec) / 1e6;
    cwist_reactor_destroy(loop);
    close(fds[0]);
    close(fds[1]);
    if (ms >= LIMIT_MS) {
        fprintf(stderr, "[FAIL] re-armed event waited %.1f ms of a %d ms grace spin\n", ms,
                GRACE_MS);
        return 1;
    }
    printf("[PASS] re-armed event ended the grace spin after %.1f ms\n", ms);
    return 0;
}
#else
int main(void) {
    printf("[SKIP] CQ grace order: io_uring only\n");
    return 0;
}
#endif
