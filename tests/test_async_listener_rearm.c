#define _POSIX_C_SOURCE 200809L
#define cwist_reactor_add test_reactor_add
#define cwist_reactor_timer_arm test_reactor_timer_arm
#define cwist_reactor_stop test_reactor_stop
#define cwist_http_pool_submit_async test_http_pool_submit_async
#include "../src/net/http/async_server.c"
#undef cwist_reactor_add
#undef cwist_reactor_timer_arm
#undef cwist_reactor_stop
#undef cwist_http_pool_submit_async

#include <assert.h>
#include <stdio.h>
#include <sys/resource.h>

static int add_calls;
static int timer_calls;
static int stop_calls;
static int add_sequence;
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

/* No pool runs in this test: an accepted socket is just closed. */
static int submit_calls;
bool test_http_pool_submit_async(int client_fd, cwist_async_handler_t handler, void *ctx) {
    (void)handler;
    (void)ctx;
    submit_calls++;
    close(client_fd);
    return true;
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void reset_case(cwist_app *app) {
    add_calls = timer_calls = stop_calls = add_sequence = 0;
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
        assert(submit_calls == 1);
        assert(accept4(lfd, NULL, NULL, SOCK_NONBLOCK) < 0 && errno == EAGAIN);

        close(cfd);
        close(lfd);
    }

    close(fd);
    cwist_app_destroy(app);
    puts("test_async_listener_rearm: all passed");
    return 0;
}
