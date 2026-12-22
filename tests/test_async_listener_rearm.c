#define _POSIX_C_SOURCE 200809L
#define cwist_reactor_add test_reactor_add
#define cwist_reactor_timer_arm test_reactor_timer_arm
#define cwist_reactor_stop test_reactor_stop
#define cwist_reactor_create test_reactor_create
#define cwist_reactor_destroy test_reactor_destroy
#define cwist_reactor_run test_reactor_run
#define cwist_reactor_accept_arm test_reactor_accept_arm
#define cwist_http_pool_init_mode test_http_pool_init_mode
#define cwist_http_pool_destroy test_http_pool_destroy
#include "../src/net/http/async_server.c"
#undef cwist_reactor_add
#undef cwist_reactor_timer_arm
#undef cwist_reactor_stop
#undef cwist_reactor_create
#undef cwist_reactor_destroy
#undef cwist_reactor_run
#undef cwist_reactor_accept_arm
#undef cwist_http_pool_init_mode
#undef cwist_http_pool_destroy

#include <assert.h>
#include <stdio.h>
#include <sys/resource.h>

static int add_calls;
static int timer_calls;
static int stop_calls;
static int add_sequence;
static int run_calls;
static int reactor_destroy_calls;
static int pool_destroy_calls;
static bool fail_reactor_create;
static uint64_t last_timer_delay_us;

bool test_reactor_add(cwist_reactor_t *reactor, int fd, cwist_reactor_cb_t cb, const void *payload,
                      size_t payload_size) {
    (void)reactor;
    (void)fd;
    (void)cb;
    (void)payload;
    (void)payload_size;
    add_calls++;
    return add_sequence++ >= 2;
}

bool test_reactor_timer_arm(cwist_reactor_t *reactor, cwist_reactor_timer_t *timer,
                            uint64_t delay_us) {
    (void)reactor;
    (void)timer;
    last_timer_delay_us = delay_us;
    timer_calls++;
    return true;
}

void test_reactor_stop(cwist_reactor_t *reactor) {
    (void)reactor;
    stop_calls++;
}

cwist_reactor_t *test_reactor_create(void) {
    return fail_reactor_create ? NULL : (cwist_reactor_t *)0x1;
}

void test_reactor_destroy(cwist_reactor_t *reactor) {
    (void)reactor;
    reactor_destroy_calls++;
}

void test_reactor_run(cwist_reactor_t *reactor) {
    (void)reactor;
    run_calls++;
}

bool test_reactor_accept_arm(cwist_reactor_t *reactor, int listen_fd, cwist_accept_cb_t cb,
                             void *ctx) {
    (void)reactor;
    (void)listen_fd;
    (void)cb;
    (void)ctx;
    return false;
}

int test_http_pool_init_mode(bool reactor_mode) {
    (void)reactor_mode;
    return 0;
}

void test_http_pool_destroy(void) {
    pool_destroy_calls++;
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void reset_case(cwist_app *app) {
    add_calls = timer_calls = stop_calls = add_sequence = 0;
    run_calls = reactor_destroy_calls = pool_destroy_calls = 0;
    g_reactor = (cwist_reactor_t *)0x1;
    g_accept_rearm_attempt = 0;
    g_accept_rearm_pending = false;
    g_accept_rearm_timer.cb = async_accept_rearm_cb;
    g_accept_rearm_timer.ctx = app;
    g_cwist_listen_fd = -1;
    atomic_store(&g_cwist_running, 1);
}

int main(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    g_cwist_listen_fd = fd;

    reset_case(app);
    uint64_t started = now_ns();
    async_accept_cb(fd, &app);
    assert(now_ns() - started < 100000000ull);
    assert(add_calls == 1 && timer_calls == 1 && stop_calls == 0);
    assert(g_accept_rearm_pending && g_accept_rearm_attempt == 1);

    g_accept_rearm_timer.cb(app);
    assert(add_calls == 2 && timer_calls == 2);
    assert(g_accept_rearm_pending && g_accept_rearm_attempt == 2);
    g_accept_rearm_timer.cb(app);
    assert(add_calls == 3 && timer_calls == 2);
    assert(!g_accept_rearm_pending && g_accept_rearm_attempt == 0);

    reset_case(app);
    async_accept_cb(fd, &app);
    assert(g_accept_rearm_pending);
    atomic_store(&g_cwist_running, 0);
    g_accept_rearm_timer.cb(app);
    assert(stop_calls == 1 && !g_accept_rearm_pending);
    assert(add_calls == 1);

    /* Multishot -> one-shot fallback (issue #523): a failed fallback re-arm
     * must enter the same bounded timer retry as the normal path instead of
     * silently dropping the listener. */
    reset_case(app);
    g_accept_ctx.app = app;
    g_accept_ctx.listen_fd = fd;
    async_accept_uring_cb(&g_accept_ctx, -1);
    assert(add_calls == 1 && timer_calls == 1 && stop_calls == 0);
    assert(g_accept_rearm_pending && g_accept_rearm_attempt == 1);

    g_accept_rearm_timer.cb(app);
    assert(add_calls == 2 && timer_calls == 2);
    assert(g_accept_rearm_pending && g_accept_rearm_attempt == 2);
    g_accept_rearm_timer.cb(app);
    assert(add_calls == 3 && !g_accept_rearm_pending);
    assert(g_accept_rearm_attempt == 0);

    /* Shutdown must not leave a pending fallback retry behind. */
    reset_case(app);
    async_accept_uring_cb(&g_accept_ctx, -1);
    assert(g_accept_rearm_pending);
    atomic_store(&g_cwist_running, 0);
    g_accept_rearm_timer.cb(app);
    assert(stop_calls == 1 && !g_accept_rearm_pending);

    /* Issue #1519: accept failing with EMFILE leaves the connection in the
     * backlog, so re-arming the listener at once fires again immediately and
     * the acceptor spins. It must stay disarmed behind the backoff timer. */
    {
        int lfd = socket(AF_INET, SOCK_STREAM, 0);
        assert(lfd >= 0);
        struct sockaddr_in sa = {.sin_family = AF_INET,
                                 .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        socklen_t sl = sizeof(sa);
        assert(bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
        assert(listen(lfd, 8) == 0);
        assert(getsockname(lfd, (struct sockaddr *)&sa, &sl) == 0);
        assert(fcntl(lfd, F_SETFL, fcntl(lfd, F_GETFL, 0) | O_NONBLOCK) == 0);
        int cfd = socket(AF_INET, SOCK_STREAM, 0);
        assert(cfd >= 0);
        assert(connect(cfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);

        struct rlimit saved;
        assert(getrlimit(RLIMIT_NOFILE, &saved) == 0);
        struct rlimit low = saved;
        low.rlim_cur = 64;
        assert(setrlimit(RLIMIT_NOFILE, &low) == 0);
        int fillers[64];
        int nfill = 0;
        for (;;) {
            int d = dup(0);
            if (d < 0) {
                assert(errno == EMFILE);
                break;
            }
            assert(nfill < 64);
            fillers[nfill++] = d;
        }

        reset_case(app);
        add_sequence = 2; /* listener re-adds succeed */
        async_accept_cb(lfd, &app);
        assert(add_calls == 0 && timer_calls == 1 && stop_calls == 0);
        assert(last_timer_delay_us == ASYNC_ACCEPT_BACKOFF_US);
        assert(g_accept_rearm_pending && g_accept_rearm_attempt == 0);
        /* A second wake while paused must not re-arm or stack timers. */
        async_accept_cb(lfd, &app);
        assert(add_calls == 0 && timer_calls == 1);

        /* Descriptors are back: the timer re-arms the listener and the
         * pending connection is accepted. */
        for (int i = 0; i < nfill; i++) close(fillers[i]);
        assert(setrlimit(RLIMIT_NOFILE, &saved) == 0);
        g_cwist_listen_fd = lfd;
        g_accept_rearm_timer.cb(app);
        assert(add_calls == 1 && !g_accept_rearm_pending);
        int accepted_before = add_calls;
        async_accept_cb(lfd, &app);
        assert(add_calls == accepted_before + 1 && timer_calls == 1);
        assert(accept4(lfd, NULL, NULL, SOCK_NONBLOCK) < 0 && errno == EAGAIN);

#if defined(__linux__)
        /* Multishot accept ending with -EMFILE takes the same pause. */
        reset_case(app);
        add_sequence = 2;
        g_accept_ctx.app = app;
        g_accept_ctx.listen_fd = lfd;
        async_accept_uring_cb(&g_accept_ctx, -EMFILE);
        assert(add_calls == 0 && timer_calls == 1);
        assert(last_timer_delay_us == ASYNC_ACCEPT_BACKOFF_US && g_accept_rearm_pending);
#endif
        close(cfd);
        close(lfd);
    }

    reset_case(app);
    fail_reactor_create = false;
    cwist_error_t startup_err = cwist_async_server_loop(fd, app);
    assert(startup_err.error.err_i16 == -1);
    assert(add_calls == 1 && run_calls == 0);
    assert(reactor_destroy_calls == 1 && pool_destroy_calls == 1);
    assert(__atomic_load_n(&g_cwist_listen_fd, __ATOMIC_SEQ_CST) == -1);

    /* Issue #1928: reactor creation failure must not publish g_cwist_listen_fd. */
    reset_case(app);
    fail_reactor_create = true;
    startup_err = cwist_async_server_loop(fd, app);
    assert(startup_err.error.err_i16 == -1);
    assert(run_calls == 0 && pool_destroy_calls == 1);
    assert(__atomic_load_n(&g_cwist_listen_fd, __ATOMIC_SEQ_CST) == -1);
    fail_reactor_create = false;

    close(fd);
    cwist_app_destroy(app);
    puts("test_async_listener_rearm: all passed");
    return 0;
}
