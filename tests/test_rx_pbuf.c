#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* Provided-buffer-ring RX path (issue #1955) on an io_uring reactor.
 *
 * Covers:
 *   1. 64 sequential messages on a 16-buffer ring (recycling + in-place NUL).
 *   2. Read-ahead bound: a 16 KiB burst delivers at most CWIST_RX_PBUF_SIZE - 1
 *      bytes for one arm; nothing further is read until re-armed.
 *   3. Pool exhaustion (-ENOBUFS) + dynamic growth (cwist_reactor_rx_pbuf_grow)
 *      without closing or stalling the connection.
 *   4. cwist_reactor_del() cancelling an armed pooled RECV cleanly.
 *
 * On kernels/environments without io_uring provided buffer rings (non-Linux,
 * seccomp blocking io_uring, or kernel < 5.19), verifies graceful fallback
 * and skips the io_uring-specific assertions.
 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/socket.h>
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
_Atomic int g_cwist_running = 1;

typedef struct {
    int id;
    int fd;
    int peer;
    int got_res;
    bool got_buf;
    uint16_t got_bid;
    char sample[32];
    bool hold_buf;
    int count;
} pbuf_conn_t;

static cwist_reactor_t *g_loop;
static int g_phase;
static int g_seq_done;
static int g_enobufs_seen;
static int g_grown_ok;
static int g_cancel_seen;
static pbuf_conn_t g_hold[16];
static int g_held_n;
static pbuf_conn_t g_extra;
static pbuf_conn_t g_bound_conn;
static pbuf_conn_t g_cancel_conn;
static cwist_reactor_timer_t g_timer;
static cwist_reactor_timer_t g_fail_timer;

static void make_pair(int sv[2]) {
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) == 0);
}

static void write_all(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        assert(n > 0);
        p += n;
        len -= (size_t)n;
    }
}

static void fail_timeout_cb(void *ctx) {
    (void)ctx;
    fprintf(stderr, "test_rx_pbuf: timed out in phase %d\n", g_phase);
    abort();
}

static void phase4_do_cancel(void *ctx) {
    (void)ctx;
    assert(cwist_reactor_del(g_loop, g_cancel_conn.fd));
    /* Deferring the stop briefly lets any -ECANCELED CQE drain cleanly. */
    cwist_reactor_timer_init(&g_timer, (void (*)(void *))cwist_reactor_stop, g_loop);
    assert(cwist_reactor_timer_arm(g_loop, &g_timer, 50000));
}

static void start_phase4_cancel(void *ctx) {
    (void)ctx;
    g_phase = 4;
    int sv[2];
    make_pair(sv);
    memset(&g_cancel_conn, 0, sizeof(g_cancel_conn));
    g_cancel_conn.id = 400;
    g_cancel_conn.fd = sv[0];
    g_cancel_conn.peer = sv[1];
    assert(cwist_reactor_recv_pbuf_arm(g_loop, sv[0], &g_cancel_conn, NULL));
    /* Cancel in a subsequent timer turn so the deferred RECV SQE has been
     * submitted to io_uring first. */
    cwist_reactor_timer_init(&g_timer, phase4_do_cancel, NULL);
    assert(cwist_reactor_timer_arm(g_loop, &g_timer, 5000));
}

static void start_phase3_exhaust(void *ctx) {
    (void)ctx;
    g_phase = 3;
    g_held_n = 0;
    for (int i = 0; i < 16; i++) {
        int sv[2];
        make_pair(sv);
        memset(&g_hold[i], 0, sizeof(g_hold[i]));
        g_hold[i].id = 300 + i;
        g_hold[i].fd = sv[0];
        g_hold[i].peer = sv[1];
        g_hold[i].hold_buf = true;
        assert(cwist_reactor_recv_pbuf_arm(g_loop, sv[0], &g_hold[i], NULL));
        write_all(sv[1], "H", 1);
    }
}

static void bound_check_cb(void *ctx) {
    (void)ctx;
    /* Only ONE buffer should have been delivered despite 16 KiB written. */
    assert(g_bound_conn.count == 1);
    assert(g_bound_conn.got_res > 0);
    assert((unsigned)g_bound_conn.got_res <= CWIST_RX_PBUF_SIZE - 1u);
    close(g_bound_conn.fd);
    close(g_bound_conn.peer);
    start_phase3_exhaust(NULL);
}

static void start_phase2_bound(void *ctx) {
    (void)ctx;
    g_phase = 2;
    int sv[2];
    make_pair(sv);
    memset(&g_bound_conn, 0, sizeof(g_bound_conn));
    g_bound_conn.id = 200;
    g_bound_conn.fd = sv[0];
    g_bound_conn.peer = sv[1];
    assert(cwist_reactor_recv_pbuf_arm(g_loop, sv[0], &g_bound_conn, NULL));
    char burst[16384];
    memset(burst, 'B', sizeof(burst));
    write_all(sv[1], burst, sizeof(burst));
    cwist_reactor_timer_init(&g_timer, bound_check_cb, NULL);
    assert(cwist_reactor_timer_arm(g_loop, &g_timer, 30000));
}

static void pbuf_rx_cb(void *conn_ptr, int res, char *buf, uint16_t bid, bool has_buf) {
    pbuf_conn_t *c = (pbuf_conn_t *)conn_ptr;
    c->got_res = res;
    c->got_buf = has_buf;
    c->got_bid = bid;

    if (c->id == 100) {
        assert(has_buf && buf != NULL);
        assert(res == 5);
        buf[res] = '\0';
        assert(strcmp(buf, "hello") == 0);
        cwist_reactor_rx_pbuf_return(g_loop, bid);
        g_seq_done++;
        if (g_seq_done < 64) {
            assert(cwist_reactor_recv_pbuf_arm(g_loop, c->fd, c, NULL));
            write_all(c->peer, "hello", 5);
        } else {
            close(c->fd);
            close(c->peer);
            start_phase2_bound(NULL);
        }
        return;
    }

    if (c->id == 200) {
        assert(has_buf && buf != NULL);
        assert(res > 0 && (unsigned)res <= CWIST_RX_PBUF_SIZE - 1u);
        buf[res] = '\0';
        assert(buf[0] == 'B');
        c->count++;
        cwist_reactor_rx_pbuf_return(g_loop, bid);
        /* Deliberately do NOT re-arm: bound_check_cb verifies no read-ahead. */
        return;
    }

    if (c->id >= 300 && c->id < 316) {
        assert(has_buf && buf != NULL && res == 1 && buf[0] == 'H');
        g_held_n++;
        if (g_held_n == 16) {
            /* All 16 slots of group 0 are now held: arm a 17th connection. */
            int sv[2];
            make_pair(sv);
            memset(&g_extra, 0, sizeof(g_extra));
            g_extra.id = 399;
            g_extra.fd = sv[0];
            g_extra.peer = sv[1];
            assert(cwist_reactor_recv_pbuf_arm(g_loop, sv[0], &g_extra, NULL));
            write_all(sv[1], "GROW", 4);
        }
        return;
    }

    if (c->id == 399) {
        if (res == -ENOBUFS) {
            assert(!has_buf);
            g_enobufs_seen++;
            assert(cwist_reactor_rx_pbuf_grow(g_loop));
            /* Burst rate-limit: a second grow in the same dispatch round must
             * be a no-op so one burst cannot burn all 4 groups at once. */
            assert(!cwist_reactor_rx_pbuf_grow(g_loop));
#ifdef REACTOR_HAS_PBUF_RING
            assert(g_loop->pbuf_group_n == 2);
#endif
            /* Re-arm on the newly registered larger buffer group. */
            assert(cwist_reactor_recv_pbuf_arm(g_loop, c->fd, c, NULL));
            return;
        }
        assert(has_buf && buf != NULL && res == 4);
        buf[res] = '\0';
        assert(strcmp(buf, "GROW") == 0);
        cwist_reactor_rx_pbuf_return(g_loop, bid);
        g_grown_ok = 1;
        /* Return all 16 held buffers and close the phase-3 sockets. */
        for (int i = 0; i < 16; i++) {
            cwist_reactor_rx_pbuf_return(g_loop, g_hold[i].got_bid);
            close(g_hold[i].fd);
            close(g_hold[i].peer);
        }
        close(c->fd);
        close(c->peer);
        start_phase4_cancel(NULL);
        return;
    }

    if (c->id == 400) {
        if (has_buf) cwist_reactor_rx_pbuf_return(g_loop, bid);
        g_cancel_seen++;
        return;
    }
}

static pbuf_conn_t g_seq_conn;

static void start_phase1_seq(void *ctx) {
    (void)ctx;
    g_phase = 1;
    int sv[2];
    make_pair(sv);
    memset(&g_seq_conn, 0, sizeof(g_seq_conn));
    g_seq_conn.id = 100;
    g_seq_conn.fd = sv[0];
    g_seq_conn.peer = sv[1];
    assert(cwist_reactor_recv_pbuf_arm(g_loop, sv[0], &g_seq_conn, NULL));
    write_all(sv[1], "hello", 5);
}

int main(void) {
    setenv("CWIST_RX_PBUF", "1", 1);
    setenv("CWIST_RX_PBUF_COUNT", "16", 1);

    g_loop = cwist_reactor_create();
    assert(g_loop != NULL);
    if (!cwist_reactor_rx_pbuf_supported(g_loop)) {
        printf("SKIP test_rx_pbuf: io_uring provided buffer rings unavailable\n");
        cwist_reactor_destroy(g_loop);
        return 0;
    }

    cwist_reactor_set_rx_pbuf_cb(g_loop, pbuf_rx_cb);
    cwist_reactor_timer_init(&g_fail_timer, fail_timeout_cb, NULL);
    assert(cwist_reactor_timer_arm(g_loop, &g_fail_timer, 5000000));
    cwist_reactor_timer_init(&g_timer, start_phase1_seq, NULL);
    assert(cwist_reactor_timer_arm(g_loop, &g_timer, 0));

    cwist_reactor_run(g_loop);

    assert(g_seq_done == 64);
    assert(g_enobufs_seen == 1);
    assert(g_grown_ok == 1);
    close(g_cancel_conn.fd);
    close(g_cancel_conn.peer);

    cwist_reactor_destroy(g_loop);
    printf("PASS test_rx_pbuf (seq=%d enobufs=%d grown=%d cancel=%d)\n", g_seq_done, g_enobufs_seen,
           g_grown_ok, g_cancel_seen);
    return 0;
}
#else
int main(void) {
    printf("SKIP test_rx_pbuf: non-Linux platform\n");
    return 0;
}
#endif
