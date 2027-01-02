#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* Regression test for issue #181: the C1M-mode WebSocket path must be
 * callback-shaped and reactor-driven.  A blocking receive on one connection
 * must never park the worker that other connections share.
 *
 * Technique: attach both ends of two socketpairs to one reactor running on a
 * pthread, drive the other ends from the main thread as a masked RFC 6455
 * client, and assert incremental parsing, fragmentation reassembly,
 * PING/PONG, CLOSE echo, and — the core regression — that a full message
 * exchange on connection B completes while connection A sits idle.
 */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include <cwist/net/websocket/websocket.h>
#include <cwist/net/websocket/websocket_async.h>
#include <cwist/sys/io/reactor.h>
#include "../src/net/websocket/ws_async_internal.h"
#include "../src/net/websocket/ws_tls.h"
#include <cwist/net/http/http.h>
#include <cwist/core/mem/alloc.h>
#include <zlib.h>

#define TIMEOUT_MS 5000

#ifdef CWIST_TEST_WRAP
static atomic_bool g_fail_next_stash_alloc;
void *__real_cwist_alloc(size_t size);
void *__wrap_cwist_alloc(size_t size) {
    if (size == 4096u && atomic_exchange(&g_fail_next_stash_alloc, false)) {
        return NULL;
    }
    return __real_cwist_alloc(size);
}
#endif

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;

typedef struct {
    cwist_ws_opcode_t opcode;
    uint8_t payload[512];
    size_t len;
} recorded_msg_t;

/* Every delivery is logged in order. A test thread that sends a frame and
 * then waits must not miss a message the reactor delivered before the wait
 * started (that race failed this test under CPU load), so waits consume
 * from the log instead of snapshotting the count after the send. */
#define MSG_LOG_LEN 64
static recorded_msg_t g_log[MSG_LOG_LEN];
static int g_messages_seen; /* Guarded by g_mu. */
static int g_consumed;      /* Guarded by g_mu. */
static cwist_websocket_async *g_last_ws;

static void on_message(cwist_websocket_async *ws, cwist_ws_frame *frame, void *user_data) {
    (void)user_data;
    pthread_mutex_lock(&g_mu);
    g_last_ws = ws;
    /* A slot is only reused after MSG_LOG_LEN newer deliveries; no test has
     * that many unconsumed messages in flight. */
    assert(g_messages_seen - g_consumed < MSG_LOG_LEN);
    recorded_msg_t *rec = &g_log[g_messages_seen % MSG_LOG_LEN];
    rec->opcode = frame->opcode;
    rec->len = frame->payload_len;
    if (frame->payload_len > 0) {
        assert(frame->payload_len <= sizeof(rec->payload));
        memcpy(rec->payload, frame->payload, frame->payload_len);
    }
    g_messages_seen++;
    pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_mu);
    /* Same ownership contract as the blocking API. */
    cwist_websocket_frame_destroy(frame);
}

static atomic_size_t g_burst_seen;

static void discard_on_message(cwist_websocket_async *ws, cwist_ws_frame *frame, void *user_data) {
    (void)ws;
    (void)user_data;
    atomic_fetch_add(&g_burst_seen, 1);
    cwist_websocket_frame_destroy(frame);
}

/* Number of messages delivered so far. Take it before sending the frames
 * whose delivery wait_for_seen() then waits for. */
static int messages_seen(void) {
    pthread_mutex_lock(&g_mu);
    int n = g_messages_seen;
    pthread_mutex_unlock(&g_mu);
    return n;
}

static void wait_deadline(struct timespec *deadline) {
    clock_gettime(CLOCK_REALTIME, deadline);
    deadline->tv_sec += TIMEOUT_MS / 1000;
}

/* Wait until more than `seen_before` messages have been delivered, return
 * the latest one in `out` and mark everything delivered so far consumed.
 * Returns the new count. */
static int wait_for_seen(recorded_msg_t *out, int seen_before) {
    struct timespec deadline;
    wait_deadline(&deadline);

    pthread_mutex_lock(&g_mu);
    while (g_messages_seen <= seen_before) {
        assert(pthread_cond_timedwait(&g_cv, &g_mu, &deadline) == 0);
    }
    *out = g_log[(g_messages_seen - 1) % MSG_LOG_LEN];
    g_consumed = g_messages_seen;
    int count = g_messages_seen;
    pthread_mutex_unlock(&g_mu);
    return count;
}

/* Take the next message not yet consumed, waiting for its delivery if it
 * has not arrived. Returns the number of messages consumed so far, which is
 * this message's 1-based position in the delivery order. */
static int wait_for_message(recorded_msg_t *out) {
    struct timespec deadline;
    wait_deadline(&deadline);

    pthread_mutex_lock(&g_mu);
    while (g_messages_seen <= g_consumed) {
        assert(pthread_cond_timedwait(&g_cv, &g_mu, &deadline) == 0);
    }
    *out = g_log[g_consumed % MSG_LOG_LEN];
    int position = ++g_consumed;
    pthread_mutex_unlock(&g_mu);
    return position;
}

static void write_masked_extended(int fd, uint8_t head0, const uint8_t *payload, size_t len,
                                  uint8_t length_code) {
    uint8_t frame[65536 + 14];
    size_t pos = 0;
    assert(length_code == 126 || length_code == 127);
    assert(length_code != 126 || len <= 65535);
    frame[pos++] = head0;
    frame[pos++] = 0x80 | length_code;
    size_t ext_len = length_code == 126 ? 2 : 8;
    for (size_t i = 0; i < ext_len; i++) frame[pos++] = (uint8_t)(len >> ((ext_len - i - 1) * 8));
    uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    memcpy(frame + pos, mask, 4);
    pos += 4;
    for (size_t i = 0; i < len; i++) frame[pos++] = payload[i] ^ mask[i % 4];
    assert(send(fd, frame, pos, MSG_NOSIGNAL) == (ssize_t)pos);
}

/* Build and write one masked client frame. */
static void write_masked_at(int line, int fd, uint8_t head0, const uint8_t *payload, size_t len) {
    if (len >= 126) {
        write_masked_extended(fd, head0, payload, len, 126);
        return;
    }
    uint8_t frame[140];
    size_t pos = 0;
    frame[pos++] = head0;
    frame[pos++] = (uint8_t)(0x80 | len);
    uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    memcpy(frame + pos, mask, 4);
    pos += 4;
    for (size_t i = 0; i < len; i++) frame[pos++] = payload[i] ^ mask[i % 4];
    /* MSG_NOSIGNAL: a frame can race a server-side reap (EOF observed in the
     * idle test), and SIGPIPE must not kill the test process. */
    ssize_t sent = send(fd, frame, pos, MSG_NOSIGNAL);
    if (sent != (ssize_t)pos) {
        fprintf(stderr, "write_masked: send of %zu bytes returned %zd (%s), called from line %d\n",
                pos, sent, strerror(errno), line);
        abort();
    }
}
#define write_masked(...) write_masked_at(__LINE__, __VA_ARGS__)

/* Read one server frame (never masked) with a poll timeout. */
static void read_server_frame(int fd, uint8_t *opcode, uint8_t *payload, size_t *out_len) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);

    uint8_t head[2];
    assert(read(fd, head, 2) == 2);
    *opcode = head[0] & 0x0F;
    assert((head[0] & 0x80) != 0);
    uint64_t len = head[1] & 0x7F;
    assert((head[1] & 0x80) == 0);
    if (len == 126) {
        uint8_t ext[2];
        assert(read(fd, ext, 2) == 2);
        len = ((uint64_t)ext[0] << 8) | ext[1];
    }
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, payload + got, len - got);
        assert(n > 0);
        got += (size_t)n;
    }
    *out_len = (size_t)len;
}

static void *reactor_thread(void *arg) {
    cwist_reactor_run((cwist_reactor_t *)arg);
    return NULL;
}

static void stop_cb(void *ctx) {
    cwist_reactor_stop((cwist_reactor_t *)ctx);
}

/* Idle-timeout scenarios in a forked child: the knob is cached once per
 * process, so the short timeout must be set before the first ws attach in
 * that process — the same fork pattern as tests/test_reactor_drain_chunk.c. */
static void run_idle_timeout_child(void) {
    setenv("CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC", "2", 1);

    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);
    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    /* Scenario 1: a totally silent connection is reaped by the periodic
     * sweep within roughly timeout + sweep interval (2s + 1s), well under
     * the 5s poll budget. */
    int idle_fd[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, idle_fd) == 0);
    assert(cwist_websocket_async_attach(idle_fd[0], reactor, on_message, NULL, NULL, 0));
    struct pollfd pfd = {.fd = idle_fd[1], .events = POLLIN};
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
    uint8_t b;
    assert(read(idle_fd[1], &b, 1) == 0); /* EOF: the server closed the fd */
    close(idle_fd[1]);
    printf("7. idle connection reaped: ok\n");

    enum { IDLE_BATCH = 128 };
    int idle_batch[IDLE_BATCH][2];
    struct pollfd batch_pfd[IDLE_BATCH];
    for (int i = 0; i < IDLE_BATCH; i++) {
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, idle_batch[i]) == 0);
        assert(cwist_websocket_async_attach(idle_batch[i][0], reactor, on_message, NULL, NULL, 0));
        batch_pfd[i].fd = idle_batch[i][1];
        batch_pfd[i].events = POLLIN;
        batch_pfd[i].revents = 0;
    }
    bool batch_reaped[IDLE_BATCH] = {false};
    int batch_reaped_count = 0;
    /* A time budget, not a count of poll() rounds: the sweep closes the
     * connections one by one and each close wakes poll(), so under CPU load
     * 60 rounds ran out in a few seconds while the sweep was still working
     * through the batch (stress gate, 1 run in about 20). */
    struct timespec batch_t0, batch_now;
    clock_gettime(CLOCK_MONOTONIC, &batch_t0);
    for (;;) {
        if (batch_reaped_count >= IDLE_BATCH) break;
        clock_gettime(CLOCK_MONOTONIC, &batch_now);
        if (batch_now.tv_sec - batch_t0.tv_sec >= 60) break;
        assert(poll(batch_pfd, IDLE_BATCH, 1000) >= 0);
        for (int i = 0; i < IDLE_BATCH; i++) {
            if (batch_reaped[i] || batch_pfd[i].revents == 0) continue;
            uint8_t b;
            assert(read(idle_batch[i][1], &b, 1) == 0);
            batch_reaped[i] = true;
            batch_reaped_count++;
            /* A reaped fd stays readable (EOF): drop it from the poll set, or
             * every later poll() returns at once and the 60 rounds are spent
             * in milliseconds while slower-attached connections still wait
             * for their sweep tick (seen under ASan and TSan). */
            batch_pfd[i].fd = -1;
        }
    }
    if (batch_reaped_count != IDLE_BATCH) {
        fprintf(stderr, "idle batch reaped %d/%d connections\n", batch_reaped_count, IDLE_BATCH);
        cwist_websocket_async_debug_sweeps(stderr);
    }
    assert(batch_reaped_count == IDLE_BATCH);
    for (int i = 0; i < IDLE_BATCH; i++) close(idle_batch[i][1]);
    printf("7a. simultaneous idle connections reaped together: ok\n");

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
}

/* Runs in its own child: the timeout is cached once per process. */
static void run_idle_reset_child(void) {
    setenv("CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC", "4", 1);

    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);
    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    /* Activity resets the clock. timeout=4s, sweep=2s. The clock counts
     * whole seconds, so a gap can read up to 1 s longer than it is.
     * t=0 frame A; t=2.5 frame B (reads at most 3 < 4: kept, clock reset);
     * t=5 frame C, 2.5 s after B: kept thanks to the reset. A stale clock
     * would read at least 5 > 4 from A and reap the connection. The reactor
     * may fall up to 1.5 s behind before a correct server reaps it (CI runs
     * this under CPU load). */
    int active_fd[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, active_fd) == 0);
    assert(cwist_websocket_async_attach(active_fd[0], reactor, on_message, NULL, NULL, 0));
    recorded_msg_t msg;
    write_masked(active_fd[1], 0x81, (const uint8_t *)"A", 1);
    wait_for_message(&msg);
    usleep(2500000);
    write_masked(active_fd[1], 0x81, (const uint8_t *)"B", 1);
    wait_for_message(&msg);
    usleep(2500000);
    write_masked(active_fd[1], 0x81, (const uint8_t *)"C", 1);
    wait_for_message(&msg);
    assert(msg.opcode == CWIST_WS_FRAME_TEXT);
    assert(msg.len == 1 && msg.payload[0] == 'C');
    printf("8. activity resets the idle clock: ok\n");

    /* Clean shutdown: close the active connection so its async state and the
     * sweep context are freed before the reactor goes away (ASan counts
     * anything still allocated at reactor_destroy as a leak). */
    uint8_t code[2] = {0x03, 0xE8}; /* 1000 */
    write_masked(active_fd[1], 0x88, code, 2);
    uint8_t opcode, payload[8];
    size_t len;
    read_server_frame(active_fd[1], &opcode, payload, &len);
    assert(opcode == CWIST_WS_FRAME_CLOSE);
    struct pollfd pfd = {.fd = active_fd[1], .events = POLLIN};
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
    assert(read(active_fd[1], payload, sizeof(payload)) == 0); /* EOF */
    close(active_fd[1]);

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
}

/* A reactor destroyed while a connection is still attached (a server that
 * stops with clients connected): the sweep watchdog must not post to the
 * freed reactor. Before the fix the post two sweep intervals later was a
 * use after free (caught by ASan; a plain build may survive it). */
static void run_destroy_with_open_conn_child(void) {
    setenv("CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC", "0", 1);
    setenv("CWIST_WS_PING_INTERVAL_SEC", "2", 1); /* sweep every second */

    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);
    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    int open_fd[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, open_fd) == 0);
    assert(cwist_websocket_async_attach(open_fd[0], reactor, on_message, NULL, NULL, 0));

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);

    struct timespec wait = {.tv_sec = 2, .tv_nsec = 500000000L};
    nanosleep(&wait, NULL);
    close(open_fd[1]);
    printf("reactor destroyed with a connection attached: ok\n");
}

static void run_in_child(void (*fn)(void)) {
    int fds[2];
    assert(pipe(fds) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(fds[0]);
        fn();
        ssize_t w = write(fds[1], "0", 1);
        (void)w;
        close(fds[1]);
        _exit(0);
    }
    close(fds[1]);
    char result = '?';
    ssize_t r = read(fds[0], &result, 1);
    close(fds[0]);
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(r == 1 && result == '0');
}

static void test_idle_timeout(void) {
    run_in_child(run_idle_timeout_child);
    run_in_child(run_idle_reset_child);
    printf("idle timeout (CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC) test passed\n");
}

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int done;
    int accepted;
    int terminal_rc;
    int repeat_rc;
} backpressure_ctx_t;

static void backpressure_on_message(cwist_websocket_async *ws, cwist_ws_frame *frame,
                                    void *user_data) {
    backpressure_ctx_t *ctx = user_data;
    uint8_t payload[1024] = {0};
    int rc = 0;
    int accepted = 0;
    for (int i = 0; i < 128; i++) {
        rc = cwist_websocket_async_send(ws, CWIST_WS_FRAME_BINARY, payload, sizeof(payload));
        if (rc != 0) break;
        accepted++;
    }
    pthread_mutex_lock(&ctx->lock);
    ctx->accepted = accepted;
    ctx->terminal_rc = rc;
    ctx->repeat_rc =
        rc == CWIST_WEBSOCKET_ASYNC_SEND_BACKPRESSURE
            ? cwist_websocket_async_send(ws, CWIST_WS_FRAME_BINARY, payload, sizeof(payload))
            : 0;
    ctx->done = 1;
    pthread_cond_signal(&ctx->cond);
    pthread_mutex_unlock(&ctx->lock);
    cwist_websocket_frame_destroy(frame);
}

static void run_backpressure_child(void) {
    setenv("CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC", "0", 1);
    setenv("CWIST_WS_ASYNC_MAX_PARKED_BYTES", "4096", 1);
    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);

    int slow[2], other[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, slow) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, other) == 0);
    int buffer_size = 1024;
    assert(setsockopt(slow[0], SOL_SOCKET, SO_SNDBUF, &buffer_size, sizeof(buffer_size)) == 0);
    assert(setsockopt(slow[1], SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof(buffer_size)) == 0);

    backpressure_ctx_t ctx = {.lock = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER};
    assert(cwist_websocket_async_attach(slow[0], reactor, backpressure_on_message, &ctx, NULL, 0));
    assert(cwist_websocket_async_attach(other[0], reactor, on_message, NULL, NULL, 0));
    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    write_masked(slow[1], 0x81, (const uint8_t *)"go", 2);
    pthread_mutex_lock(&ctx.lock);
    for (int i = 0; i < 500 && !ctx.done; i++) {
        pthread_mutex_unlock(&ctx.lock);
        usleep(10000);
        pthread_mutex_lock(&ctx.lock);
    }
    assert(ctx.done);
    assert(ctx.accepted > 0 && ctx.accepted < 128);
    assert(ctx.terminal_rc == CWIST_WEBSOCKET_ASYNC_SEND_BACKPRESSURE);
    assert(ctx.repeat_rc == CWIST_WEBSOCKET_ASYNC_SEND_BACKPRESSURE);
    pthread_mutex_unlock(&ctx.lock);

    recorded_msg_t msg;
    write_masked(other[1], 0x81, (const uint8_t *)"ok", 2);
    wait_for_message(&msg);
    assert(msg.opcode == CWIST_WS_FRAME_TEXT);
    assert(msg.len == 2 && memcmp(msg.payload, "ok", 2) == 0);

    uint8_t code[2] = {0x03, 0xE8};
    write_masked(other[1], 0x88, code, 2);
    uint8_t opcode, payload[8];
    size_t len;
    read_server_frame(other[1], &opcode, payload, &len);
    assert(opcode == CWIST_WS_FRAME_CLOSE);
    close(other[1]);
    close(slow[1]);
    usleep(100000);

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
    pthread_cond_destroy(&ctx.cond);
    pthread_mutex_destroy(&ctx.lock);
}

static void test_backpressure(void) {
    int fds[2];
    assert(pipe(fds) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(fds[0]);
        run_backpressure_child();
        ssize_t w = write(fds[1], "0", 1);
        (void)w;
        close(fds[1]);
        _exit(0);
    }
    close(fds[1]);
    char result = '?';
    ssize_t r = read(fds[0], &result, 1);
    close(fds[0]);
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(r == 1 && result == '0');
    printf("async WebSocket parked-output backpressure test passed\n");
}

static void test_oversized_outgoing_frame(cwist_websocket_async *ws) {
    uint8_t byte = 0;
    assert(cwist_websocket_async_send(ws, CWIST_WS_FRAME_BINARY, &byte, SIZE_MAX) == -1);
}

/* RFC 6455 section 8.1: invalid UTF-8 in a text message fails the
 * connection as soon as it arrives: in a non-final fragment, and inside a
 * frame whose remaining payload has not arrived yet. Valid sequences split
 * across fragments or reads still form one message. */
static void expect_close_1007(int fd) {
    uint8_t opcode, payload[8];
    size_t len;
    read_server_frame(fd, &opcode, payload, &len);
    assert(opcode == CWIST_WS_FRAME_CLOSE && len == 2);
    assert(payload[0] == 0x03 && payload[1] == 0xEF);
}

/* Read one server frame and require it to be a Close carrying @p code. */
static void expect_close_code(int fd, uint16_t code) {
    uint8_t opcode, payload[8];
    size_t len;
    read_server_frame(fd, &opcode, payload, &len);
    if (opcode != CWIST_WS_FRAME_CLOSE || len != 2 ||
        ((uint16_t)(payload[0] << 8) | payload[1]) != code) {
        fprintf(stderr, "expected Close %u, got opcode %u len %zu\n", code, opcode, len);
        abort();
    }
}

/* #1510: every protocol-error path sends a Close with the matching code
 * before the transport goes away, instead of a bare TCP close. */
static void test_protocol_errors_send_close(void) {
    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);
    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    struct {
        const char *name;
        uint8_t raw[16];
        size_t raw_len;
        uint16_t code;
    } cases[] = {
        /* 16 MiB + 1 data frame: only the header is needed. */
        {"oversize data frame", {0x82, 0xFF, 0, 0, 0, 0, 0x01, 0, 0, 0x01, 1, 2, 3, 4}, 14, 1009},
        /* RFC 6455 section 5.2: the most significant bit of a 64-bit length
         * MUST be 0; a protocol error (1002), not a size one. Ported from
         * websockets/ws receiver.test.js (payload length > 2^53 - 1). */
        {"64-bit length with the top bit set",
         {0x82, 0xFF, 0x80, 0, 0, 0, 0, 0, 0, 0x01, 1, 2, 3, 4}, 14, 1002},
        /* PING announcing 126 bytes (16-bit length form). */
        {"control frame 126B", {0x89, 0xFE, 0x00, 0x7E, 1, 2, 3, 4}, 8, 1002},
        {"fragmented PING", {0x09, 0x80, 1, 2, 3, 4}, 6, 1002},
        {"continuation without start", {0x80, 0x80, 1, 2, 3, 4}, 6, 1002},
        {"unmasked frame", {0x81, 0x00}, 2, 1002},
        {"RSV2 set", {0xA1, 0x80, 1, 2, 3, 4}, 6, 1002},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        assert(cwist_websocket_async_attach(sv[0], reactor, on_message, NULL, NULL, 0));
        assert(send(sv[1], cases[i].raw, cases[i].raw_len, MSG_NOSIGNAL) ==
               (ssize_t)cases[i].raw_len);
        expect_close_code(sv[1], cases[i].code);
        uint8_t tail[64];
        struct pollfd pfd = {.fd = sv[1], .events = POLLIN};
        assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
        assert(read(sv[1], tail, sizeof(tail)) == 0);
        close(sv[1]);
        printf("async %s -> Close %u: ok\n", cases[i].name, cases[i].code);
    }

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
}

/* Raw DEFLATE of @p len bytes of 'A' with the RFC 7692 tail stripped. */
static size_t deflate_as(size_t len, uint8_t *out, size_t cap) {
    uint8_t *plain = (uint8_t *)malloc(len);
    assert(plain);
    memset(plain, 'A', len);
    z_stream z;
    memset(&z, 0, sizeof(z));
    assert(deflateInit2(&z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    z.next_in = plain;
    z.avail_in = (uInt)len;
    z.next_out = out;
    z.avail_out = (uInt)cap;
    assert(deflate(&z, Z_SYNC_FLUSH) == Z_OK && z.avail_in == 0);
    size_t n = cap - z.avail_out;
    deflateEnd(&z);
    free(plain);
    assert(n >= 4);
    return n - 4;
}

/* Negotiate permessage-deflate for @p fd the way the app's reactor path does:
 * the upgrade response records the decision, attach picks it up. */
static void negotiate_deflate_for(int fd) {
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    assert(req && res);
    cwist_http_header_add(&req->headers, "Connection", "Upgrade");
    cwist_http_header_add(&req->headers, "Upgrade", "websocket");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Version", "13");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Extensions", "permessage-deflate");
    req->client_fd = fd;
    assert(cwist_websocket_upgrade_response(req, res));
    assert(cwist_http_header_get(res->headers, "Sec-WebSocket-Extensions") != NULL);
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
}

static atomic_size_t g_big_len;
static atomic_int g_big_count;

static void big_on_message(cwist_websocket_async *ws, cwist_ws_frame *frame, void *user_data) {
    (void)ws;
    (void)user_data;
    if (frame->opcode == CWIST_WS_FRAME_BINARY) {
        bool all_a = frame->payload_len > 0 && frame->payload[0] == 'A' &&
                     frame->payload[frame->payload_len - 1] == 'A';
        atomic_store(&g_big_len, all_a ? frame->payload_len : 0);
        atomic_fetch_add(&g_big_count, 1);
    }
    cwist_websocket_frame_destroy(frame);
}

/* #1506: a compressed message that inflates past CWIST_WS_MAX_INFLATED_BYTES
 * (default 4 MiB) closes with 1009 on the async path too, even though the
 * route's uncompressed limit is the 64 MiB default. */
static void test_inflate_cap(void) {
    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);
    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);
    static uint8_t cbuf[65536];
    const size_t cap = 4u * 1024u * 1024u;

    for (int over = 0; over <= 1; over++) {
        size_t clen = deflate_as(cap + (size_t)over, cbuf, sizeof(cbuf));
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        negotiate_deflate_for(sv[0]);
        assert(cwist_websocket_async_attach(sv[0], reactor, big_on_message, NULL, NULL, 0));
        int before = atomic_load(&g_big_count);
        write_masked_extended(sv[1], 0xC2, cbuf, clen, 126); /* FIN|RSV1|BINARY */
        if (!over) {
            for (int i = 0; i < 500 && atomic_load(&g_big_count) == before; i++) usleep(10000);
            assert(atomic_load(&g_big_count) == before + 1);
            assert(atomic_load(&g_big_len) == cap);
            uint8_t code[2] = {0x03, 0xE8};
            write_masked(sv[1], 0x88, code, 2);
            expect_close_code(sv[1], 1000);
        } else {
            expect_close_code(sv[1], 1009);
            assert(atomic_load(&g_big_count) == before);
        }
        uint8_t tail[64];
        struct pollfd pfd = {.fd = sv[1], .events = POLLIN};
        assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
        assert(read(sv[1], tail, sizeof(tail)) == 0);
        close(sv[1]);
        printf("async inflate %s cap: ok\n", over ? "over" : "at");
    }

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
}

static void test_utf8_fail_fast(void) {
    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);
    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);
    static const uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};

    /* 1. Invalid non-final fragment; the final fragment never comes. */
    int frag[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, frag) == 0);
    assert(cwist_websocket_async_attach(frag[0], reactor, on_message, NULL, NULL, 0));
    static const uint8_t kosme[] = {0xce, 0xba, 0xe1, 0xbd, 0xb9, 0xcf, 0x83, 0xce, 0xbc, 0xce, 0xb5};
    static const uint8_t bad_cont[] = {0xf4, 0x90, 0x80, 0x80}; /* above U+10FFFF */
    write_masked(frag[1], 0x01, kosme, sizeof(kosme));
    write_masked(frag[1], 0x00, bad_cont, sizeof(bad_cont));
    expect_close_1007(frag[1]);
    close(frag[1]);

    /* 2. Invalid byte inside a frame whose remaining payload never comes. */
    int part[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, part) == 0);
    assert(cwist_websocket_async_attach(part[0], reactor, on_message, NULL, NULL, 0));
    uint8_t partial[2 + 4 + 3];
    partial[0] = 0x81;
    partial[1] = 0x80 | 20; /* announces 20 payload bytes, sends 3 */
    memcpy(partial + 2, mask, 4);
    static const uint8_t head_bytes[3] = {'o', 'k', 0xff};
    for (size_t i = 0; i < 3; i++) partial[6 + i] = head_bytes[i] ^ mask[i % 4];
    assert(send(part[1], partial, sizeof(partial), MSG_NOSIGNAL) == (ssize_t)sizeof(partial));
    expect_close_1007(part[1]);
    close(part[1]);

    /* 3. Valid sequences split across fragments and across reads. */
    int ok[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, ok) == 0);
    assert(cwist_websocket_async_attach(ok[0], reactor, on_message, NULL, NULL, 0));
    static const uint8_t euro[3] = {0xe2, 0x82, 0xac};
    int before = messages_seen();
    write_masked(ok[1], 0x01, euro, 2);
    write_masked(ok[1], 0x80, euro + 2, 1);
    recorded_msg_t msg;
    wait_for_seen(&msg, before);
    assert(msg.opcode == CWIST_WS_FRAME_TEXT && msg.len == 3 && memcmp(msg.payload, euro, 3) == 0);

    uint8_t whole[2 + 4 + 3];
    whole[0] = 0x81;
    whole[1] = 0x80 | 3;
    memcpy(whole + 2, mask, 4);
    for (size_t i = 0; i < 3; i++) whole[6 + i] = euro[i] ^ mask[i % 4];
    before = messages_seen();
    assert(send(ok[1], whole, 7, MSG_NOSIGNAL) == 7); /* header, mask and 0xe2 */
    usleep(100000);                                   /* let the reactor see the partial frame */
    assert(send(ok[1], whole + 7, 2, MSG_NOSIGNAL) == 2);
    wait_for_seen(&msg, before);
    assert(msg.opcode == CWIST_WS_FRAME_TEXT && msg.len == 3 && memcmp(msg.payload, euro, 3) == 0);

    uint8_t code[2] = {0x03, 0xE8}; /* 1000 */
    write_masked(ok[1], 0x88, code, 2);
    uint8_t opcode, payload[8];
    size_t len;
    read_server_frame(ok[1], &opcode, payload, &len);
    assert(opcode == CWIST_WS_FRAME_CLOSE);
    close(ok[1]);

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
    printf("UTF-8 fail-fast: ok\n");
}

/* #1586: a server-initiated close sent outside a read turn (a timer or a
 * posted task, like the graphql-ws init timeout). */
typedef struct {
    cwist_websocket_async *ws;
    size_t big_len; /* queue this many bytes first, 0 for none */
    /* Client frame written to peer_fd just before the Close, so it is
     * already waiting on the server socket when our Close goes out. */
    int peer_fd; /* -1: none */
    uint8_t peer_head0;
    uint8_t peer_payload[2];
    size_t peer_len;
} close_task_t;

static void close_task_cb(void *ctx) {
    close_task_t *t = (close_task_t *)ctx;
    if (t->peer_fd >= 0) write_masked(t->peer_fd, t->peer_head0, t->peer_payload, t->peer_len);
    if (t->big_len) {
        uint8_t *big = (uint8_t *)cwist_alloc(t->big_len);
        assert(big);
        memset(big, 'B', t->big_len);
        assert(cwist_websocket_async_send(t->ws, CWIST_WS_FRAME_BINARY, big, t->big_len) == 0);
        cwist_free(big);
    }
    cwist_websocket_async_close_code(t->ws, 4408);
}

/* Post the close and read the server's Close 4408 on @p fd. With
 * @p peer_head0 set, the client frame (@p peer_payload, @p peer_len bytes)
 * reaches the server socket right before the Close is sent. */
static void read_exact_fd(int fd, uint8_t *dst, size_t n) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    size_t got = 0;
    while (got < n) {
        assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
        ssize_t r = read(fd, dst + got, n - got);
        assert(r > 0);
        got += (size_t)r;
    }
}

static void drain_big_binary_frame(int fd, size_t big_len) {
    uint8_t head[10];
    read_exact_fd(fd, head, 2);
    assert((head[0] & 0x0F) == CWIST_WS_FRAME_BINARY && (head[1] & 0x7F) == 127);
    read_exact_fd(fd, head + 2, 8);
    uint8_t *buf = (uint8_t *)cwist_alloc(65536);
    assert(buf);
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    size_t got = 0;
    while (got < big_len) {
        assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
        size_t want = big_len - got < 65536 ? big_len - got : 65536;
        ssize_t n = read(fd, buf, want);
        assert(n > 0);
        got += (size_t)n;
    }
    cwist_free(buf);
}

static void server_close_first_with(cwist_reactor_t *reactor, int fd, cwist_websocket_async *ws,
                                    size_t big_len, uint8_t peer_head0,
                                    const uint8_t *peer_payload, size_t peer_len) {
    static close_task_t task;
    static cwist_reactor_post_t node;
    task.ws = ws;
    task.big_len = big_len;
    task.peer_fd = peer_head0 ? fd : -1;
    task.peer_head0 = peer_head0;
    assert(peer_len <= sizeof(task.peer_payload));
    if (peer_len) memcpy(task.peer_payload, peer_payload, peer_len);
    task.peer_len = peer_len;
    node.cb = close_task_cb;
    node.ctx = &task;
    assert(cwist_reactor_post(reactor, &node));
    if (big_len) {
        /* Drain the queued message so the parked Close can follow it. */
        drain_big_binary_frame(fd, big_len);
    }
    expect_close_code(fd, 4408);
}

static void server_close_first(cwist_reactor_t *reactor, int fd, cwist_websocket_async *ws,
                               size_t big_len) {
    server_close_first_with(reactor, fd, ws, big_len, 0, NULL, 0);
}

/* Expect EOF next, with no frame before it, within the poll budget. */
static void expect_eof_only(int fd) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
    uint8_t b[16];
    ssize_t n = read(fd, b, sizeof(b));
    if (n != 0) {
        fprintf(stderr, "expected EOF, got %zd bytes (first opcode %u)\n", n,
                n > 0 ? (unsigned)(b[0] & 0x0F) : 0u);
        abort();
    }
}

/* The peer's Close or Ping is already on the server socket when our Close
 * goes out. RFC 6455 section 5.5.1: no Close in answer to the peer's Close
 * once we sent one, and nothing else (no Pong) after our Close. */
static void run_close_reply_child(void) {
    setenv("CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC", "0", 1);
    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);
    int a[2], b[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, a) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, b) == 0);
    cwist_websocket_async *wa =
        cwist_websocket_async_attach_ex(a[0], reactor, on_message, NULL, NULL, NULL, 0);
    cwist_websocket_async *wb =
        cwist_websocket_async_attach_ex(b[0], reactor, on_message, NULL, NULL, NULL, 0);
    assert(wa && wb);
    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    const uint8_t code[2] = {0x03, 0xE8};
    server_close_first_with(reactor, a[1], wa, 0, 0x88, code, 2);
    expect_eof_only(a[1]);
    close(a[1]);
    printf("peer Close after ours: no second Close: ok\n");

    server_close_first_with(reactor, b[1], wb, 0, 0x89, (const uint8_t *)"p", 1);
    expect_eof_only(b[1]);
    close(b[1]);
    printf("Ping after our Close: no Pong: ok\n");

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
}

/* Default sweep (300 s timeout): the connection ends once our Close is on
 * the wire, without waiting for the idle sweep or a peer reply. */
static void run_close_teardown_child(void) {
    setenv("CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC", "300", 1);
    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);
    int a[2], b[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, a) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, b) == 0);
    int small = 4096;
    assert(setsockopt(b[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) == 0);
    cwist_websocket_async *wa =
        cwist_websocket_async_attach_ex(a[0], reactor, on_message, NULL, NULL, NULL, 0);
    cwist_websocket_async *wb =
        cwist_websocket_async_attach_ex(b[0], reactor, on_message, NULL, NULL, NULL, 0);
    assert(wa && wb);
    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    server_close_first(reactor, a[1], wa, 0);
    expect_eof_only(a[1]);
    close(a[1]);
    printf("Close from a posted task tears down at once: ok\n");

    /* The Close waits behind a parked message; draining it ends the
     * connection too. */
    server_close_first(reactor, b[1], wb, 1024 * 1024);
    expect_eof_only(b[1]);
    close(b[1]);
    printf("parked Close tears down once drained: ok\n");

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
}

/* Idle sweep and keepalive both off, so no sweep exists: a Close sent
 * outside a read turn still ends the connection at once instead of waiting
 * for the peer's next bytes (#1586 follow-up). */
static void run_close_no_sweep_child(void) {
    setenv("CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC", "0", 1);
    setenv("CWIST_WS_PING_INTERVAL_SEC", "0", 1);
    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);
    int a[2], b[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, a) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, b) == 0);
    int small = 4096;
    assert(setsockopt(b[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) == 0);
    cwist_websocket_async *wa =
        cwist_websocket_async_attach_ex(a[0], reactor, on_message, NULL, NULL, NULL, 0);
    cwist_websocket_async *wb =
        cwist_websocket_async_attach_ex(b[0], reactor, on_message, NULL, NULL, NULL, 0);
    assert(wa && wb);
    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    server_close_first(reactor, a[1], wa, 0);
    expect_eof_only(a[1]);
    close(a[1]);
    printf("no sweep: Close from a posted task tears down at once: ok\n");

    server_close_first(reactor, b[1], wb, 1024 * 1024);
    expect_eof_only(b[1]);
    close(b[1]);
    printf("no sweep: parked Close tears down once drained: ok\n");

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
}

/* Read one server frame, or report EOF: 1 frame, 0 EOF. */
static int read_frame_or_eof(int fd, uint8_t *opcode, uint8_t *payload, size_t *len) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
    uint8_t b0;
    ssize_t n = read(fd, &b0, 1);
    if (n == 0) return 0;
    assert(n == 1);
    uint8_t b1;
    assert(read(fd, &b1, 1) == 1);
    assert((b1 & 0x80) == 0 && (b1 & 0x7F) < 126);
    *opcode = b0 & 0x0F;
    *len = b1 & 0x7F;
    size_t got = 0;
    while (got < *len) {
        ssize_t r = read(fd, payload + got, *len - got);
        assert(r > 0);
        got += (size_t)r;
    }
    return 1;
}

static double mono_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* Keepalive Ping on the async path (#1577 follow-up): CWIST_WS_PING_INTERVAL_SEC
 * applies as on the blocking path. A peer that answers stays connected past
 * the idle timeout and its Pong never reaches on_message; a peer that never
 * answers is still reaped, because our Ping is not activity. */
static void run_keepalive_child(void) {
    setenv("CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC", "4", 1);
    setenv("CWIST_WS_PING_INTERVAL_SEC", "1", 1);
    static const char ka[] = "cwist-keepalive";
    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);
    int a[2], b[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, a) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, b) == 0);
    assert(cwist_websocket_async_attach_ex(a[0], reactor, on_message, NULL, NULL, NULL, 0));
    assert(cwist_websocket_async_attach_ex(b[0], reactor, on_message, NULL, NULL, NULL, 0));
    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    /* Answer every Ping on A for 7 s, longer than the 4 s idle timeout. */
    uint8_t opcode, payload[128];
    size_t len;
    int pings = 0;
    double start = mono_sec();
    while (mono_sec() - start < 7.0) {
        if (read_frame_or_eof(a[1], &opcode, payload, &len) == 0) {
            fprintf(stderr, "keepalive: connection closed after %.1f s\n", mono_sec() - start);
            abort();
        }
        assert(opcode == CWIST_WS_FRAME_PING);
        assert(len == sizeof(ka) - 1 && memcmp(payload, ka, len) == 0);
        pings++;
        write_masked(a[1], 0x8A, payload, len);
    }
    assert(pings >= 3);
    /* The Pongs were consumed: the next delivery is this text message. */
    write_masked(a[1], 0x81, (const uint8_t *)"after", 5);
    recorded_msg_t msg;
    wait_for_message(&msg);
    assert(msg.opcode == CWIST_WS_FRAME_TEXT && msg.len == 5 && memcmp(msg.payload, "after", 5) == 0);
    printf("keepalive: %d Pings answered, connection kept, Pongs not delivered: ok\n", pings);

    /* B never answered: it got Pings and was reaped by the idle timeout. */
    int b_pings = 0;
    while (read_frame_or_eof(b[1], &opcode, payload, &len) == 1) {
        assert(opcode == CWIST_WS_FRAME_PING);
        b_pings++;
    }
    assert(b_pings >= 1);
    close(b[1]);
    printf("keepalive: silent peer pinged %d times and reaped: ok\n", b_pings);

    const uint8_t code[2] = {0x03, 0xE8};
    write_masked(a[1], 0x88, code, 2);
    while (read_frame_or_eof(a[1], &opcode, payload, &len) == 1) {
    }
    close(a[1]);

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
}

static void park_only_cb(void *ctx) {
    cwist_websocket_async *ws = (cwist_websocket_async *)ctx;
    size_t len = 1024 * 1024;
    uint8_t *big = (uint8_t *)cwist_alloc(len);
    assert(big);
    memset(big, 'B', len);
    assert(cwist_websocket_async_send(ws, CWIST_WS_FRAME_BINARY, big, len) == 0);
    cwist_free(big);
}

static atomic_int g_reap_closes;

static void reap_on_close(cwist_websocket_async *ws, void *user_data) {
    (void)ws;
    (void)user_data;
    atomic_fetch_add(&g_reap_closes, 1);
}

/* The idle sweep ends a connection whose read and write slots are both
 * armed. shutdown() wakes both; the connection must be torn down exactly
 * once: on_close runs once for each connection and nothing is freed twice. */
static void run_reap_both_slots_child(void) {
    setenv("CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC", "1", 1);
    setenv("CWIST_WS_PING_INTERVAL_SEC", "0", 1);
    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);
    enum { CONNS = 8 };
    int fds[CONNS][2];
    static cwist_reactor_post_t nodes[CONNS];
    int small = 4096;
    for (int i = 0; i < CONNS; i++) {
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds[i]) == 0);
        assert(setsockopt(fds[i][0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) == 0);
        cwist_websocket_async *ws =
            cwist_websocket_async_attach_ex(fds[i][0], reactor, on_message, reap_on_close, NULL,
                                            NULL, 0);
        assert(ws);
        nodes[i].cb = park_only_cb;
        nodes[i].ctx = ws;
    }
    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);
    /* The peers never read: each message stays parked with the write slot
     * armed next to the read slot. */
    for (int i = 0; i < CONNS; i++) assert(cwist_reactor_post(reactor, &nodes[i]));

    uint8_t *buf = (uint8_t *)cwist_alloc(65536);
    assert(buf);
    for (int i = 0; i < CONNS; i++) {
        struct timespec t0, now;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        /* No byte is read until the sweep had time to reap the connection,
         * so the queue stays parked until then. */
        struct timespec nap = {.tv_sec = i == 0 ? 3 : 0, .tv_nsec = 0};
        nanosleep(&nap, NULL);
        for (;;) {
            clock_gettime(CLOCK_MONOTONIC, &now);
            assert(now.tv_sec - t0.tv_sec < 30);
            struct pollfd pfd = {.fd = fds[i][1], .events = POLLIN};
            assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
            ssize_t n = read(fds[i][1], buf, 65536);
            if (n == 0) break;
            if (n < 0) {
                assert(errno == ECONNRESET);
                break;
            }
        }
        close(fds[i][1]);
    }
    cwist_free(buf);
    for (int tries = 0; atomic_load(&g_reap_closes) < CONNS && tries < 500; tries++) {
        struct timespec nap = {.tv_sec = 0, .tv_nsec = 10 * 1000 * 1000};
        nanosleep(&nap, NULL);
    }
    if (atomic_load(&g_reap_closes) != CONNS) {
        fprintf(stderr, "reaped connections torn down: %d of %d\n", atomic_load(&g_reap_closes),
                CONNS);
        abort();
    }
    printf("idle reap with both slots armed tears down once: ok\n");

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
}

static atomic_int g_attach_park_closed;

static void attach_park_on_open(cwist_websocket_async *ws, void *user_data) {
    (void)user_data;
    size_t len = 512 * 1024;
    uint8_t *big = (uint8_t *)cwist_alloc(len);
    assert(big);
    memset(big, 'P', len);
    assert(cwist_websocket_async_send(ws, CWIST_WS_FRAME_BINARY, big, len) == 0);
    cwist_free(big);
}

static void attach_park_on_close(cwist_websocket_async *ws, void *user_data) {
    (void)ws;
    (void)user_data;
    atomic_fetch_add(&g_attach_park_closed, 1);
}

/* Regression for #1862 finding 1: on single-slot epoll, if on_open() queues
 * a parked write (arming EPOLLOUT), ws_async_sweep_link_and_add() must NOT
 * overwrite EPOLLOUT with EPOLLIN. Queued frames must drain, read must
 * re-arm afterwards, and disconnect must fire on_close (no fd/struct leak). */
static void run_single_slot_attach_parked_write_child(void) {
    setenv("CWIST_REACTOR_BACKEND", "epoll", 1);
    setenv("CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC", "300", 1);
    setenv("CWIST_WS_PING_INTERVAL_SEC", "0", 1);
    atomic_store(&g_attach_park_closed, 0);

    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    int small = 4096;
    assert(setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) == 0);
    assert(setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &small, sizeof(small)) == 0);

    cwist_websocket_async *ws = cwist_websocket_async_attach_full(
        sv[0], reactor, on_message, attach_park_on_open, attach_park_on_close, NULL, NULL, 0, 0,
        NULL);
    assert(ws);
    assert(cwist_websocket_async_buffered_amount(ws) > 0);

    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    /* Read the entire 512 KiB parked binary frame from on_open(). */
    struct pollfd pfd = {.fd = sv[1], .events = POLLIN};
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
    uint8_t head[10];
    assert(read(sv[1], head, 2) == 2);
    assert((head[0] & 0x0F) == CWIST_WS_FRAME_BINARY);
    uint64_t expected_len = head[1] & 0x7F;
    if (expected_len == 126) {
        assert(read(sv[1], head + 2, 2) == 2);
        expected_len = ((uint64_t)head[2] << 8) | head[3];
    } else if (expected_len == 127) {
        size_t got_ext = 0;
        while (got_ext < 8) {
            ssize_t r = read(sv[1], head + 2 + got_ext, 8 - got_ext);
            assert(r > 0);
            got_ext += (size_t)r;
        }
        expected_len = 0;
        for (int i = 0; i < 8; i++) expected_len = (expected_len << 8) | head[2 + i];
    }
    assert(expected_len == 512 * 1024);
    uint8_t *buf = (uint8_t *)cwist_alloc(65536);
    assert(buf);
    uint64_t got = 0;
    while (got < expected_len) {
        assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
        size_t want = expected_len - got < 65536 ? (size_t)(expected_len - got) : 65536;
        ssize_t n = read(sv[1], buf, want);
        assert(n > 0);
        got += (uint64_t)n;
    }
    cwist_free(buf);

    /* Read side must have re-armed after write drained. */
    write_masked(sv[1], 0x81, (const uint8_t *)"after-park", 10);
    recorded_msg_t msg;
    wait_for_message(&msg);
    assert(msg.opcode == CWIST_WS_FRAME_TEXT && msg.len == 10 &&
           memcmp(msg.payload, "after-park", 10) == 0);

    /* Closing peer fd must tear down cleanly and invoke on_close once. */
    close(sv[1]);
    for (int i = 0; i < 500 && atomic_load(&g_attach_park_closed) == 0; i++) {
        struct timespec nap = {.tv_sec = 0, .tv_nsec = 10 * 1000 * 1000};
        nanosleep(&nap, NULL);
    }
    assert(atomic_load(&g_attach_park_closed) == 1);

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
    printf("single-slot epoll attach with parked write (#1862): ok\n");
}

/* Mock TLS transport for #1862 findings 2 & 3 (WANT_READ/WANT_WRITE and attach budget). */
typedef struct {
    int fd;
    int mode; /* 1 = send WANT_READ until peer sends 1 byte; 2 = recv WANT_WRITE once; 3 = pre-buffered burst */
    atomic_int send_calls;
    atomic_int recv_calls;
    atomic_size_t recv_bytes;
    uint8_t *burst;
    size_t burst_len;
    size_t burst_off;
    bool sent_want_write_frame;
} mock_tls_t;

static ssize_t mock_tls_recv(void *tls, void *buf, size_t len) {
    mock_tls_t *m = (mock_tls_t *)tls;
    int call = atomic_fetch_add(&m->recv_calls, 1);
    if (m->mode == 2) {
        if (call == 0) {
            errno = EAGAIN;
            return -3; /* WS_TLS_NB_WANT_WRITE */
        }
        if (!m->sent_want_write_frame) {
            m->sent_want_write_frame = true;
            /* Masked FIN text frame carrying "want-write-ok" (13 bytes). */
            static const char text[] = "want-write-ok";
            uint8_t frame[2 + 4 + 13];
            frame[0] = 0x81;
            frame[1] = 0x80 | 13;
            frame[2] = 0x11;
            frame[3] = 0x22;
            frame[4] = 0x33;
            frame[5] = 0x44;
            for (size_t i = 0; i < 13; i++) frame[6 + i] = (uint8_t)text[i] ^ frame[2 + (i % 4)];
            assert(len >= sizeof(frame));
            memcpy(buf, frame, sizeof(frame));
            return (ssize_t)sizeof(frame);
        }
        return recv(m->fd, buf, len, MSG_DONTWAIT);
    }
    if (m->mode == 3) {
        if (m->burst_off < m->burst_len) {
            size_t take = m->burst_len - m->burst_off;
            if (take > len) take = len;
            memcpy(buf, m->burst + m->burst_off, take);
            m->burst_off += take;
            atomic_fetch_add(&m->recv_bytes, take);
            return (ssize_t)take;
        }
        errno = EAGAIN;
        return -2; /* WS_TLS_NB_WANT_READ */
    }
    ssize_t n = recv(m->fd, buf, len, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return -2;
    return n;
}

static ssize_t mock_tls_send(void *tls, const void *buf, size_t len) {
    mock_tls_t *m = (mock_tls_t *)tls;
    atomic_fetch_add(&m->send_calls, 1);
    if (m->mode == 1) {
        /* Require 1 trigger byte from the peer before allowing write to succeed. */
        uint8_t trig;
        ssize_t r = recv(m->fd, &trig, 1, MSG_DONTWAIT);
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            errno = EAGAIN;
            return -2; /* WS_TLS_NB_WANT_READ */
        }
        if (r <= 0) return -1;
        m->mode = 0;
    }
    ssize_t n = send(m->fd, buf, len, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return -3;
    return n;
}

static void mock_tls_close(void *tls) {
    mock_tls_t *m = (mock_tls_t *)tls;
    close(m->fd);
    free(m->burst);
    free(m);
}

static const cwist_ws_async_tls_ops g_mock_tls_ops = {
    .recv = mock_tls_recv,
    .send = mock_tls_send,
    .close = mock_tls_close,
};

static void tls_send_hello_on_open(cwist_websocket_async *ws, void *user_data) {
    (void)user_data;
    assert(cwist_websocket_async_send(ws, CWIST_WS_FRAME_TEXT, (const uint8_t *)"hello-tls", 9) ==
           0);
}

static atomic_int g_burst_msgs;

static void burst_on_message(cwist_websocket_async *ws, cwist_ws_frame *frame, void *user_data) {
    (void)ws;
    (void)user_data;
    atomic_fetch_add(&g_burst_msgs, 1);
    cwist_websocket_frame_destroy(frame);
}

/* Regression for #1862 findings 2 & 3:
 * - SSL_write WANT_READ arms POLLIN (no POLLOUT busy-spin).
 * - SSL_read WANT_WRITE arms POLLOUT (no POLLIN stall).
 * - Initial TLS drain during attach is bounded by WS_ASYNC_READ_BUDGET (256 KiB)
 *   and remaining buffered bytes resume on the reactor without further fd events. */
static void run_tls_direction_and_budget_child(void) {
    setenv("CWIST_REACTOR_BACKEND", "epoll", 1);
    setenv("CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC", "0", 1);
    setenv("CWIST_WS_PING_INTERVAL_SEC", "0", 1);

    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);

    /* Part A: send WANT_READ waits on POLLIN without busy-spinning. */
    int sv_wr[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv_wr) == 0);
    mock_tls_t *m_wr = calloc(1, sizeof(*m_wr));
    assert(m_wr);
    m_wr->fd = sv_wr[0];
    m_wr->mode = 1;
    assert(cwist_websocket_async_attach_tls(sv_wr[0], m_wr, &g_mock_tls_ops, reactor, on_message,
                                            tls_send_hello_on_open, NULL, NULL, NULL, 0, 0,
                                            NULL) != NULL);

    /* Part B: recv WANT_WRITE wakes on POLLOUT without peer sending any byte. */
    int sv_rw[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv_rw) == 0);
    mock_tls_t *m_rw = calloc(1, sizeof(*m_rw));
    assert(m_rw);
    m_rw->fd = sv_rw[0];
    m_rw->mode = 2;
    assert(cwist_websocket_async_attach_tls(sv_rw[0], m_rw, &g_mock_tls_ops, reactor, on_message,
                                            NULL, NULL, NULL, NULL, 0, 0, NULL) != NULL);

    /* Part C: initial TLS drain capped at WS_ASYNC_READ_BUDGET (256 KiB). */
    int sv_b[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv_b) == 0);
    mock_tls_t *m_b = calloc(1, sizeof(*m_b));
    assert(m_b);
    m_b->fd = sv_b[0];
    m_b->mode = 3;
    /* 600 frames x 1000-byte payload (> 600 KiB > 256 KiB budget). */
    const int nframes = 600;
    const size_t plen = 1000;
    const size_t flen = 4 + 4 + plen; /* 2 hdr + 2 ext16 + 4 mask + payload */
    m_b->burst_len = (size_t)nframes * flen;
    m_b->burst = malloc(m_b->burst_len);
    assert(m_b->burst);
    for (int i = 0; i < nframes; i++) {
        uint8_t *f = m_b->burst + (size_t)i * flen;
        f[0] = 0x82; /* FIN binary */
        f[1] = 0x80 | 126;
        f[2] = (uint8_t)(plen >> 8);
        f[3] = (uint8_t)(plen & 0xFF);
        f[4] = 0x5A;
        f[5] = 0xA5;
        f[6] = 0x3C;
        f[7] = 0xC3;
        for (size_t j = 0; j < plen; j++) f[8 + j] = (uint8_t)('x' ^ f[4 + (j % 4)]);
    }
    atomic_store(&g_burst_msgs, 0);
    assert(cwist_websocket_async_attach_tls(sv_b[0], m_b, &g_mock_tls_ops, reactor,
                                            burst_on_message, NULL, NULL, NULL, NULL, 0, 0,
                                            NULL) != NULL);
    /* Attach must have yielded at WS_ASYNC_READ_BUDGET (256 KiB). */
    size_t drained_at_attach = atomic_load(&m_b->recv_bytes);
    assert(drained_at_attach > 0 && drained_at_attach <= 256u * 1024u);

    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    /* Part B succeeds immediately via POLLOUT without peer sending anything. */
    recorded_msg_t msg;
    wait_for_message(&msg);
    assert(msg.opcode == CWIST_WS_FRAME_TEXT && msg.len == 13 &&
           memcmp(msg.payload, "want-write-ok", 13) == 0);

    /* Part A: sleep 100ms before sending trigger byte; send() must NOT spin! */
    struct timespec nap = {.tv_sec = 0, .tv_nsec = 100 * 1000 * 1000};
    nanosleep(&nap, NULL);
    assert(atomic_load(&m_wr->send_calls) <= 2);
    uint8_t trig = '!';
    assert(send(sv_wr[1], &trig, 1, MSG_NOSIGNAL) == 1);
    uint8_t op, payload[64];
    size_t out_len;
    read_server_frame(sv_wr[1], &op, payload, &out_len);
    assert(op == CWIST_WS_FRAME_TEXT && out_len == 9 && memcmp(payload, "hello-tls", 9) == 0);

    /* Part C: remaining buffered frames finish draining on the reactor. */
    for (int i = 0; i < 500 && atomic_load(&g_burst_msgs) < nframes; i++) {
        struct timespec sl = {.tv_sec = 0, .tv_nsec = 10 * 1000 * 1000};
        nanosleep(&sl, NULL);
    }
    assert(atomic_load(&g_burst_msgs) == nframes);

    close(sv_wr[1]);
    close(sv_rw[1]);
    close(sv_b[1]);

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
    printf("TLS WANT_READ/WANT_WRITE direction & attach read budget (#1862): ok\n");
}

/* #1912 item 1 & 3 regression tests:
 * - Pipelined frames after on_open close (immediate and parked) must never reach on_message.
 * - Mock TLS write flipping WANT_READ -> WANT_WRITE -> OK must re-arm and drain without stalling. */
static atomic_int g_r10_open_reject_msgs;
static atomic_int g_r10_open_reject_closes;

static void r10_reject_on_open(cwist_websocket_async *ws, void *user_data) {
    (void)user_data;
    cwist_websocket_async_close_code(ws, 1008);
}

static void r10_reject_on_message(cwist_websocket_async *ws, cwist_ws_frame *frame,
                                  void *user_data) {
    (void)ws;
    (void)user_data;
    atomic_fetch_add(&g_r10_open_reject_msgs, 1);
    cwist_websocket_frame_destroy(frame);
}

static void r10_reject_on_close(cwist_websocket_async *ws, void *user_data) {
    (void)ws;
    (void)user_data;
    atomic_fetch_add(&g_r10_open_reject_closes, 1);
}

typedef struct {
    int fd;
    atomic_int phase; /* 0 = WANT_READ; 1 = WANT_WRITE once then send; 2 = normal send */
    atomic_int want_write_hits;
    atomic_int *external_hits;
} flip_tls_t;

static ssize_t flip_tls_recv(void *tls, void *buf, size_t len) {
    flip_tls_t *f = (flip_tls_t *)tls;
    ssize_t n = recv(f->fd, buf, len, MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return -2;
    return n;
}

static ssize_t flip_tls_send(void *tls, const void *buf, size_t len) {
    flip_tls_t *f = (flip_tls_t *)tls;
    int ph = atomic_load(&f->phase);
    if (ph == 0) {
        errno = EAGAIN;
        return -2; /* WS_TLS_NB_WANT_READ */
    }
    if (ph == 1) {
        atomic_fetch_add(&f->want_write_hits, 1);
        if (f->external_hits) atomic_fetch_add(f->external_hits, 1);
        atomic_store(&f->phase, 2);
        errno = EAGAIN;
        return -3; /* WS_TLS_NB_WANT_WRITE */
    }
    ssize_t n = send(f->fd, buf, len, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return -3;
    return n;
}

static void flip_tls_close(void *tls) {
    flip_tls_t *f = (flip_tls_t *)tls;
    close(f->fd);
    free(f);
}

static const cwist_ws_async_tls_ops g_flip_tls_ops = {
    .recv = flip_tls_recv,
    .send = flip_tls_send,
    .close = flip_tls_close,
};

static void flip_open_park_first(cwist_websocket_async *ws, void *user_data) {
    flip_tls_t *f = (flip_tls_t *)user_data;
    /* Queue frame 1 while send returns WANT_READ -> arms POLLIN. */
    assert(cwist_websocket_async_send(ws, CWIST_WS_FRAME_TEXT, (const uint8_t *)"first", 5) == 0);
    /* Flip TLS send to return WANT_WRITE, then queue frame 2 -> must re-arm POLLOUT. */
    atomic_store(&f->phase, 1);
    assert(cwist_websocket_async_send(ws, CWIST_WS_FRAME_TEXT, (const uint8_t *)"second", 6) == 0);
}

static void run_r10_open_close_and_tls_flip_child(void) {
    setenv("CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC", "0", 1);
    setenv("CWIST_WS_PING_INTERVAL_SEC", "0", 1);

    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);

    /* Build a masked pipelined TEXT frame ("secret"). */
    uint8_t pipelined[2 + 4 + 6];
    pipelined[0] = 0x81;
    pipelined[1] = 0x80 | 6;
    pipelined[2] = 0x11;
    pipelined[3] = 0x22;
    pipelined[4] = 0x33;
    pipelined[5] = 0x44;
    const char *secret = "secret";
    for (size_t i = 0; i < 6; i++) pipelined[6 + i] = (uint8_t)secret[i] ^ pipelined[2 + (i % 4)];

    /* Case A: immediate close in on_open drops pipelined initial bytes. */
    atomic_store(&g_r10_open_reject_msgs, 0);
    atomic_store(&g_r10_open_reject_closes, 0);
    int sv1[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv1) == 0);
    assert(cwist_websocket_async_attach_full(sv1[0], reactor, r10_reject_on_message,
                                             r10_reject_on_open, r10_reject_on_close, NULL,
                                             pipelined, sizeof(pipelined), 0, NULL) == NULL);
    assert(atomic_load(&g_r10_open_reject_msgs) == 0);
    assert(atomic_load(&g_r10_open_reject_closes) == 1);
    uint8_t op = 0, payload[32];
    size_t out_len = 0;
    read_server_frame(sv1[1], &op, payload, &out_len);
    assert(op == CWIST_WS_FRAME_CLOSE && out_len == 2 && payload[0] == 0x03 && payload[1] == 0xF0);
    close(sv1[1]);

    /* Case B: parked close in on_open (via WANT_WRITE TLS) must NOT deliver pipelined
     * initial frames or subsequent client frames to on_message. */
    atomic_store(&g_r10_open_reject_msgs, 0);
    atomic_store(&g_r10_open_reject_closes, 0);
    int sv2[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv2) == 0);
    flip_tls_t *f_close = calloc(1, sizeof(*f_close));
    assert(f_close);
    f_close->fd = sv2[0];
    atomic_store(&f_close->phase, 1); /* Close frame parks on WANT_WRITE, drains on POLLOUT */
    assert(cwist_websocket_async_attach_tls(sv2[0], f_close, &g_flip_tls_ops, reactor,
                                            r10_reject_on_message, r10_reject_on_open,
                                            r10_reject_on_close, NULL, pipelined, sizeof(pipelined),
                                            0, NULL) != NULL);
    assert(atomic_load(&g_r10_open_reject_msgs) == 0);
    /* Also push a frame from the peer before reactor drains the parked close. */
    assert(send(sv2[1], pipelined, sizeof(pipelined), MSG_NOSIGNAL) == (ssize_t)sizeof(pipelined));

    /* Case C: TLS WANT_READ -> WANT_WRITE flip re-arms POLLOUT without stalling. */
    int sv3[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv3) == 0);
    flip_tls_t *f_flip = calloc(1, sizeof(*f_flip));
    assert(f_flip);
    f_flip->fd = sv3[0];
    atomic_store(&f_flip->phase, 0);
    assert(cwist_websocket_async_attach_tls(sv3[0], f_flip, &g_flip_tls_ops, reactor, on_message,
                                            flip_open_park_first, NULL, f_flip, NULL, 0, 0,
                                            NULL) != NULL);

    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    /* Case B drains its parked close frame and tears down with 0 on_message calls. */
    read_server_frame(sv2[1], &op, payload, &out_len);
    assert(op == CWIST_WS_FRAME_CLOSE && out_len == 2 && payload[0] == 0x03 && payload[1] == 0xF0);
    for (int i = 0; i < 200 && atomic_load(&g_r10_open_reject_closes) == 0; i++) {
        struct timespec nap = {.tv_sec = 0, .tv_nsec = 10 * 1000 * 1000};
        nanosleep(&nap, NULL);
    }
    assert(atomic_load(&g_r10_open_reject_msgs) == 0);
    assert(atomic_load(&g_r10_open_reject_closes) == 1);
    close(sv2[1]);

    /* Case C receives both frames via POLLOUT without peer sending any POLLIN trigger! */
    read_server_frame(sv3[1], &op, payload, &out_len);
    assert(op == CWIST_WS_FRAME_TEXT && out_len == 5 && memcmp(payload, "first", 5) == 0);
    read_server_frame(sv3[1], &op, payload, &out_len);
    assert(op == CWIST_WS_FRAME_TEXT && out_len == 6 && memcmp(payload, "second", 6) == 0);
    assert(atomic_load(&f_flip->want_write_hits) == 1);
    close(sv3[1]);

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
    printf("on_open close pipelining & TLS WANT_READ->WANT_WRITE flip (#1912): ok\n");
}

static size_t encode_masked_frame(uint8_t *out, uint8_t head0, const uint8_t *payload,
                                  size_t len) {
    assert(len < 126);
    out[0] = head0;
    out[1] = (uint8_t)(0x80 | len);
    const uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    memcpy(out + 2, mask, 4);
    for (size_t i = 0; i < len; i++) out[6 + i] = payload[i] ^ mask[i % 4];
    return 6 + len;
}

static void park_big_message(cwist_websocket_async *ws) {
    const size_t big_len = 1024 * 1024;
    uint8_t *big = (uint8_t *)cwist_alloc(big_len);
    assert(big);
    memset(big, 'P', big_len);
    assert(cwist_websocket_async_send(ws, CWIST_WS_FRAME_BINARY, big, big_len) == 0);
    cwist_free(big);
    assert(cwist_websocket_async_buffered_amount(ws) > 0);
}

static void park_big_on_open(cwist_websocket_async *ws, void *user_data) {
    (void)user_data;
    park_big_message(ws);
}

typedef struct {
    cwist_reactor_t *reactor;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool ready;
    cwist_reactor_post_t notify_post;
} park_sync_t;

static void park_sync_notify_cb(void *ctx) {
    park_sync_t *s = (park_sync_t *)ctx;
    pthread_mutex_lock(&s->mu);
    s->ready = true;
    pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&s->mu);
}

static void park_sync_wait(park_sync_t *s) {
    struct timespec deadline;
    wait_deadline(&deadline);
    pthread_mutex_lock(&s->mu);
    while (!s->ready) {
        int rc = pthread_cond_timedwait(&s->cv, &s->mu, &deadline);
        if (rc != 0) abort();
    }
    pthread_mutex_unlock(&s->mu);
}

static void park_big_sync_on_message(cwist_websocket_async *ws, cwist_ws_frame *frame,
                                     void *user_data) {
    park_sync_t *s = (park_sync_t *)user_data;
    cwist_websocket_frame_destroy(frame);
    park_big_message(ws);
    s->notify_post.cb = park_sync_notify_cb;
    s->notify_post.ctx = s;
    assert(cwist_reactor_post(s->reactor, &s->notify_post));
}

typedef struct {
    park_sync_t *sync;
    atomic_int closes;
} park_sync_close_t;

static void count_park_sync_on_close(cwist_websocket_async *ws, void *user_data) {
    park_sync_close_t *st = (park_sync_close_t *)user_data;
    (void)ws;
    atomic_fetch_add(&st->closes, 1);
}

static void park_big_sync_msg_wrapper(cwist_websocket_async *ws, cwist_ws_frame *frame,
                                      void *user_data) {
    park_sync_close_t *st = (park_sync_close_t *)user_data;
    park_big_sync_on_message(ws, frame, st->sync);
}

static void count_on_close(cwist_websocket_async *ws, void *user_data) {
    (void)ws;
    atomic_fetch_add((atomic_int *)user_data, 1);
}

/* Peer CLOSE or protocol violation while outbound frames are parked (or when
 * the CLOSE frame itself parks) must finish draining the write queue before
 * tearing down the socket. */
static void run_parked_peer_and_error_close_child(void) {
    setenv("CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC", "0", 1);
    setenv("CWIST_WS_PING_INTERVAL_SEC", "0", 1);

    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);

    const size_t big_len = 1024 * 1024;
    const uint8_t close_1000[2] = {0x03, 0xE8};
    const uint8_t bad_utf8[2] = {0xC0, 0xAF};
    const int small = 4096;

    int c1[2], c2[2], c3[2], c4[2];
    park_sync_t sync1 = {
        .reactor = reactor,
        .mu = PTHREAD_MUTEX_INITIALIZER,
        .cv = PTHREAD_COND_INITIALIZER,
    };
    park_sync_t sync2 = {
        .reactor = reactor,
        .mu = PTHREAD_MUTEX_INITIALIZER,
        .cv = PTHREAD_COND_INITIALIZER,
    };
    park_sync_close_t st1 = {.sync = &sync1};
    park_sync_close_t st2 = {.sync = &sync2};
    atomic_init(&st1.closes, 0);
    atomic_init(&st2.closes, 0);
    atomic_int closes3 = 0, closes4 = 0, hits3 = 0, hits4 = 0;

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c1) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c2) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c3) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c4) == 0);
    assert(setsockopt(c1[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) == 0);
    assert(setsockopt(c2[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) == 0);

    flip_tls_t *f3 = calloc(1, sizeof(*f3));
    flip_tls_t *f4 = calloc(1, sizeof(*f4));
    assert(f3 && f4);
    f3->fd = c3[0];
    f3->external_hits = &hits3;
    f4->fd = c4[0];
    f4->external_hits = &hits4;
    atomic_store(&f3->phase, 1);
    atomic_store(&f4->phase, 1);

    assert(cwist_websocket_async_attach_full(c1[0], reactor, park_big_sync_msg_wrapper, NULL,
                                             count_park_sync_on_close, &st1, NULL, 0, 0, NULL) !=
           NULL);
    assert(cwist_websocket_async_attach_full(c2[0], reactor, park_big_sync_msg_wrapper, NULL,
                                             count_park_sync_on_close, &st2, NULL, 0, 0, NULL) !=
           NULL);
    assert(cwist_websocket_async_attach_tls(c3[0], f3, &g_flip_tls_ops, reactor, on_message, NULL,
                                            count_on_close, &closes3, NULL, 0, 0, NULL) != NULL);
    assert(cwist_websocket_async_attach_tls(c4[0], f4, &g_flip_tls_ops, reactor, on_message, NULL,
                                            count_on_close, &closes4, NULL, 0, 0, NULL) != NULL);

    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    /* 1. Trigger frame parks 1 MiB in on_message, pipelined with peer CLOSE(1000). Wait
     *    for the reactor to finish the read turn before draining so SO_SNDBUF fills cleanly. */
    uint8_t pipe1[32];
    size_t n1 = encode_masked_frame(pipe1, 0x81, (const uint8_t *)"go", 2);
    n1 += encode_masked_frame(pipe1 + n1, 0x88, close_1000, sizeof(close_1000));
    assert(send(c1[1], pipe1, n1, MSG_NOSIGNAL) == (ssize_t)n1);
    park_sync_wait(&sync1);
    drain_big_binary_frame(c1[1], big_len);
    expect_close_code(c1[1], 1000);
    expect_eof_only(c1[1]);
    assert(atomic_load(&st1.closes) == 1);
    close(c1[1]);

    /* 2. Trigger frame parks 1 MiB in on_message, pipelined with invalid UTF-8 (-> 1007). */
    uint8_t pipe2[32];
    size_t n2 = encode_masked_frame(pipe2, 0x81, (const uint8_t *)"go", 2);
    n2 += encode_masked_frame(pipe2 + n2, 0x81, bad_utf8, sizeof(bad_utf8));
    assert(send(c2[1], pipe2, n2, MSG_NOSIGNAL) == (ssize_t)n2);
    park_sync_wait(&sync2);
    drain_big_binary_frame(c2[1], big_len);
    expect_close_code(c2[1], 1007);
    expect_eof_only(c2[1]);
    assert(atomic_load(&st2.closes) == 1);
    close(c2[1]);

    /* 3. TLS WANT_WRITE parks the echoed CLOSE(1000) and error CLOSE(1007) frames themselves. */
    write_masked(c3[1], 0x88, close_1000, sizeof(close_1000));
    expect_close_code(c3[1], 1000);
    expect_eof_only(c3[1]);
    assert(atomic_load(&hits3) == 1);
    assert(atomic_load(&closes3) == 1);
    close(c3[1]);

    write_masked(c4[1], 0x81, bad_utf8, sizeof(bad_utf8));
    expect_close_code(c4[1], 1007);
    expect_eof_only(c4[1]);
    assert(atomic_load(&hits4) == 1);
    assert(atomic_load(&closes4) == 1);
    close(c4[1]);

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
    printf("parked peer CLOSE and protocol error CLOSE flush cleanly: ok\n");
}

/* Same flush guarantee during attach() when initial bytes contain peer
 * CLOSE or a protocol error while outbound frames (or the CLOSE itself) park. */
static void run_parked_attach_close_child(void) {
    setenv("CWIST_WS_ASYNC_IDLE_TIMEOUT_SEC", "0", 1);
    setenv("CWIST_WS_PING_INTERVAL_SEC", "0", 1);

    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);

    const size_t big_len = 1024 * 1024;
    const uint8_t close_1000[2] = {0x03, 0xE8};
    const uint8_t bad_utf8[2] = {0xC0, 0xAF};
    const int small = 4096;

    int c5[2], c6[2];
    atomic_int closes5 = 0, closes6 = 0, hits6 = 0;
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c5) == 0);
    assert(setsockopt(c5[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) == 0);
    uint8_t init_close[16];
    size_t n5 = encode_masked_frame(init_close, 0x88, close_1000, sizeof(close_1000));
    assert(cwist_websocket_async_attach_full(c5[0], reactor, on_message, park_big_on_open,
                                             count_on_close, &closes5, init_close, n5, 0,
                                             NULL) != NULL);

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, c6) == 0);
    flip_tls_t *f6 = calloc(1, sizeof(*f6));
    assert(f6);
    f6->fd = c6[0];
    f6->external_hits = &hits6;
    atomic_store(&f6->phase, 1);
    uint8_t init_bad[16];
    size_t n6 = encode_masked_frame(init_bad, 0x81, bad_utf8, sizeof(bad_utf8));
    assert(cwist_websocket_async_attach_tls(c6[0], f6, &g_flip_tls_ops, reactor, on_message, NULL,
                                            count_on_close, &closes6, init_bad, n6, 0,
                                            NULL) != NULL);

    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    drain_big_binary_frame(c5[1], big_len);
    expect_close_code(c5[1], 1000);
    expect_eof_only(c5[1]);
    assert(atomic_load(&closes5) == 1);
    close(c5[1]);

    expect_close_code(c6[1], 1007);
    expect_eof_only(c6[1]);
    assert(atomic_load(&hits6) == 1);
    assert(atomic_load(&closes6) == 1);
    close(c6[1]);

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
    printf("attach-time parked CLOSE and error CLOSE flush cleanly: ok\n");
}

static void test_server_close_first(void) {
    run_in_child(run_parked_peer_and_error_close_child);
    run_in_child(run_parked_attach_close_child);
    run_in_child(run_r10_open_close_and_tls_flip_child);
    run_in_child(run_single_slot_attach_parked_write_child);
    run_in_child(run_tls_direction_and_budget_child);
    run_in_child(run_reap_both_slots_child);
    run_in_child(run_close_reply_child);
    run_in_child(run_close_teardown_child);
    run_in_child(run_close_no_sweep_child);
    run_in_child(run_keepalive_child);
    printf("server-initiated close (#1586) test passed\n");
}

#ifdef CWIST_TEST_WRAP
static void arm_stash_oom_on_open(cwist_websocket_async *ws, void *user_data) {
    (void)ws;
    (void)user_data;
    atomic_store(&g_fail_next_stash_alloc, true);
}
#endif

int main(void) {
    /* Forked before anything in this process caches the idle timeout. */
    test_server_close_first();
    test_backpressure();
    /* Forked first: the child sets the 2s idle timeout, which is cached
     * once per process, before any WebSocket state exists. */
    test_idle_timeout();
    run_in_child(run_destroy_with_open_conn_child);
    test_utf8_fail_fast();
    test_protocol_errors_send_close();
    test_inflate_cap();

    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);

    int conn_a[2], conn_b[2], conn_c[2], conn_d[2], conn_e[2], conn_f[2], conn_g[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conn_a) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conn_b) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conn_c) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conn_d) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conn_e) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conn_f) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conn_g) == 0);

    cwist_websocket_async *ws_a = cwist_websocket_async_attach_ex(conn_a[0], reactor, on_message,
                                                                  NULL, NULL, NULL, 0);
    assert(ws_a);
    test_oversized_outgoing_frame(ws_a);
    static const uint16_t invalid_close_codes[] = {0, 999, 1004, 1005, 1006, 1015, 1016, 2999, 5000};
    for (size_t i = 0; i < sizeof(invalid_close_codes) / sizeof(invalid_close_codes[0]); i++) {
        cwist_websocket_async_close_code(ws_a, invalid_close_codes[i]);
    }
    assert(cwist_websocket_async_send(ws_a, CWIST_WS_FRAME_TEXT, (const uint8_t *)"x", 1) == 0);
    assert(cwist_websocket_async_attach(conn_b[0], reactor, on_message, NULL, NULL, 0));
    assert(cwist_websocket_async_attach(conn_c[0], reactor, on_message, NULL, NULL, 0));
    assert(cwist_websocket_async_attach(conn_d[0], reactor, on_message, NULL, NULL, 0));
    assert(cwist_websocket_async_attach(conn_e[0], reactor, on_message, NULL, NULL, 0));
    assert(cwist_websocket_async_attach(conn_f[0], reactor, on_message, NULL, NULL, 0));
    assert(cwist_websocket_async_attach(conn_g[0], reactor, on_message, NULL, NULL, 0));
    int conn_invalid[4][2];
    for (size_t i = 0; i < 4; i++) {
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conn_invalid[i]) == 0);
        assert(
            cwist_websocket_async_attach(conn_invalid[i][0], reactor, on_message, NULL, NULL, 0));
    }

    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    recorded_msg_t msg;
    uint8_t initial_opcode, initial_payload[8];
    size_t initial_len;
    read_server_frame(conn_a[1], &initial_opcode, initial_payload, &initial_len);
    assert(initial_opcode == CWIST_WS_FRAME_TEXT && initial_len == 1 && initial_payload[0] == 'x');

    /* 1. A complete text message arrives with correct payload and opcode. */
    write_masked(conn_a[1], 0x81, (const uint8_t *)"hello", 5);
    wait_for_message(&msg);
    assert(msg.opcode == CWIST_WS_FRAME_TEXT);
    assert(msg.len == 5);
    assert(memcmp(msg.payload, "hello", 5) == 0);
    printf("1. complete text message: ok\n");

    assert(g_last_ws != NULL);
    uint8_t oversized_control[126] = {0};
    assert(cwist_websocket_async_send(g_last_ws, 0x03, NULL, 0) == -1);
    assert(cwist_websocket_async_send(g_last_ws, 0x0B, NULL, 0) == -1);
    assert(cwist_websocket_async_send(g_last_ws, CWIST_WS_FRAME_PING, oversized_control,
                                      sizeof(oversized_control)) == -1);
    assert(cwist_websocket_async_send(g_last_ws, CWIST_WS_FRAME_PONG, oversized_control,
                                      sizeof(oversized_control)) == -1);
    assert(cwist_websocket_async_send(g_last_ws, CWIST_WS_FRAME_CLOSE, oversized_control,
                                      sizeof(oversized_control)) == -1);
    puts("outgoing frame validation: ok");

    /* 2. A fragmented message (FIN=0 text + FIN=1 continuation) is delivered
     *    as ONE reassembled frame with the original opcode. */
    int seen_before = messages_seen();
    write_masked(conn_a[1], 0x01, (const uint8_t *)"he", 2);
    usleep(50000); /* Let the first fragment arrive alone. */
    write_masked(conn_a[1], 0x80, (const uint8_t *)"llo", 3);
    int seen_after = wait_for_message(&msg);
    assert(seen_after == seen_before + 1); /* exactly one delivery */
    assert(msg.opcode == CWIST_WS_FRAME_TEXT);
    assert(msg.len == 5);
    assert(memcmp(msg.payload, "hello", 5) == 0);
    printf("2. fragmented reassembly: ok\n");

    /* Empty first, middle, and final fragments still form one message. */
    seen_before = messages_seen();
    write_masked(conn_a[1], 0x01, NULL, 0);
    write_masked(conn_a[1], 0x00, NULL, 0);
    write_masked(conn_a[1], 0x80, NULL, 0);
    wait_for_seen(&msg, seen_before);
    assert(msg.opcode == CWIST_WS_FRAME_TEXT);
    assert(msg.len == 0);
    printf("empty fragmented message: ok\n");

    /* Control frames may arrive between fragments without ending the message. */
    seen_before = messages_seen();
    write_masked(conn_a[1], 0x01, (const uint8_t *)"a", 1);
    write_masked(conn_a[1], 0x89, (const uint8_t *)"p", 1);
    uint8_t fragment_opcode, fragment_payload[8];
    size_t fragment_len;
    read_server_frame(conn_a[1], &fragment_opcode, fragment_payload, &fragment_len);
    assert(fragment_opcode == CWIST_WS_FRAME_PONG);
    assert(fragment_len == 1 && fragment_payload[0] == 'p');
    wait_for_seen(&msg, seen_before);
    assert(msg.opcode == CWIST_WS_FRAME_PING);
    write_masked(conn_a[1], 0x80, (const uint8_t *)"b", 1);
    wait_for_message(&msg);
    assert(msg.opcode == CWIST_WS_FRAME_TEXT);
    assert(msg.len == 2 && memcmp(msg.payload, "ab", 2) == 0);
    printf("control frame between fragments: ok\n");

    /* A second data opcode is invalid until the fragmented message finishes. */
    /* Protocol errors queue a 1002 Close before teardown (#1510). */
    int before_invalid = messages_seen();
    write_masked(conn_c[1], 0x01, (const uint8_t *)"x", 1);
    write_masked(conn_c[1], 0x82, (const uint8_t *)"y", 1);
    expect_close_code(conn_c[1], 1002);
    struct pollfd invalid_pfd = {.fd = conn_c[1], .events = POLLIN};
    assert(poll(&invalid_pfd, 1, TIMEOUT_MS) == 1);
    assert(read(conn_c[1], fragment_payload, sizeof(fragment_payload)) == 0);

    write_masked(conn_d[1], 0x02, (const uint8_t *)"x", 1);
    write_masked(conn_d[1], 0x81, (const uint8_t *)"y", 1);
    expect_close_code(conn_d[1], 1002);
    invalid_pfd.fd = conn_d[1];
    assert(poll(&invalid_pfd, 1, TIMEOUT_MS) == 1);
    assert(read(conn_d[1], fragment_payload, sizeof(fragment_payload)) == 0);
    assert(messages_seen() == before_invalid);
    printf("interleaved data opcodes rejected: ok\n");

    write_masked(conn_e[1], 0x83, NULL, 0);
    expect_close_code(conn_e[1], 1002);
    invalid_pfd.fd = conn_e[1];
    assert(poll(&invalid_pfd, 1, TIMEOUT_MS) == 1);
    assert(read(conn_e[1], fragment_payload, sizeof(fragment_payload)) == 0);
    assert(messages_seen() == before_invalid);
    close(conn_e[1]);
    printf("reserved opcodes rejected: ok\n");

    /* 5. A valid frame split across two TCP writes (partial header) is
     *    delivered after the second write (incremental stash parsing). */
    uint8_t split_frame[2 + 4 + 12];
    size_t pos = 0;
    split_frame[pos++] = 0x81;
    split_frame[pos++] = 0x80 | 12;
    uint8_t mask[4] = {0x9A, 0x78, 0x56, 0x34};
    memcpy(split_frame + pos, mask, 4);
    pos += 4;
    for (size_t i = 0; i < 12; i++)
        split_frame[pos++] = ((const uint8_t *)"split-header")[i] ^ mask[i % 4];
    assert(write(conn_a[1], split_frame, 3) == 3);
    usleep(50000);
    assert(write(conn_a[1], split_frame + 3, pos - 3) == (ssize_t)(pos - 3));
    wait_for_message(&msg);
    assert(msg.opcode == CWIST_WS_FRAME_TEXT);
    assert(msg.len == 12);
    assert(memcmp(msg.payload, "split-header", 12) == 0);
    printf("5. split-frame incremental parse: ok\n");

    /* 3. A PING elicits a PONG with the identical payload. */
    int before_ping = messages_seen();
    write_masked(conn_a[1], 0x89, (const uint8_t *)"pingdata", 8);
    uint8_t opcode, payload[64];
    size_t len;
    read_server_frame(conn_a[1], &opcode, payload, &len);
    assert(opcode == CWIST_WS_FRAME_PONG);
    assert(len == 8);
    assert(memcmp(payload, "pingdata", 8) == 0);
    /* The async path also DELIVERS the PING frame to on_message (same
     * contract as the blocking API) in addition to queueing the PONG.
     * That delivery can land on either side of the PONG read above, so
     * wait against the count taken before the ping; otherwise this PING
     * would be the "next" message a later wait_for_message sees. */
    wait_for_seen(&msg, before_ping);
    assert(msg.opcode == CWIST_WS_FRAME_PING);
    assert(msg.len == 8);
    assert(memcmp(msg.payload, "pingdata", 8) == 0);
    printf("3. ping -> pong echo: ok\n");

    /* 6. Core regression: while connection A sits idle, a full message
     *    exchange on connection B completes — the reactor thread was never
     *    parked by A. */
    write_masked(conn_b[1], 0x81, (const uint8_t *)"bravo", 5);
    wait_for_message(&msg);
    assert(msg.opcode == CWIST_WS_FRAME_TEXT);
    assert(msg.len == 5);
    assert(memcmp(msg.payload, "bravo", 5) == 0);
    printf("6. second connection progresses while first idle: ok\n");

    /* 4. A client CLOSE is echoed with the status code, then the connection
     *    is closed. */
    uint8_t code[2] = {0x03, 0xE8}; /* 1000 */
    write_masked(conn_a[1], 0x88, code, 2);
    read_server_frame(conn_a[1], &opcode, payload, &len);
    assert(opcode == CWIST_WS_FRAME_CLOSE);
    assert(len == 2);
    assert(payload[0] == code[0] && payload[1] == code[1]);
    struct pollfd pfd = {.fd = conn_a[1], .events = POLLIN};
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
    assert(read(conn_a[1], payload, sizeof(payload)) == 0); /* EOF */
    printf("4. close echo + connection closed: ok\n");

    /* Connection B is still attached; close it cleanly so its async state
     * (stash buffers) is freed before the reactor goes away. ASan counts
     * anything still allocated at reactor_destroy as a leak. */
    write_masked(conn_b[1], 0x88, code, 2);
    read_server_frame(conn_b[1], &opcode, payload, &len);
    assert(opcode == CWIST_WS_FRAME_CLOSE);
    pfd.fd = conn_b[1];
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
    assert(read(conn_b[1], payload, sizeof(payload)) == 0); /* EOF */

    const uint8_t bad_status[] = {0x03, 0xE7};
    write_masked(conn_f[1], 0x88, bad_status, sizeof(bad_status));
    read_server_frame(conn_f[1], &opcode, payload, &len);
    assert(opcode == CWIST_WS_FRAME_CLOSE && len == 2);
    assert(payload[0] == 0x03 && payload[1] == 0xEA); /* 1002 */
    pfd.fd = conn_f[1];
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
    assert(read(conn_f[1], payload, sizeof(payload)) == 0);

    const uint8_t bad_reason[] = {0x03, 0xE8, 0xC0, 0xAF};
    write_masked(conn_g[1], 0x88, bad_reason, sizeof(bad_reason));
    read_server_frame(conn_g[1], &opcode, payload, &len);
    assert(opcode == CWIST_WS_FRAME_CLOSE && len == 2);
    assert(payload[0] == 0x03 && payload[1] == 0xEF); /* 1007 */
    pfd.fd = conn_g[1];
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
    assert(read(conn_g[1], payload, sizeof(payload)) == 0);
    puts("invalid close status and UTF-8 rejection: ok");

    for (size_t i = 0; i < 2; i++) {
        write_masked_extended(conn_invalid[i][1], 0x81, (const uint8_t *)"x", 1,
                              i == 0 ? 126 : 127);
        read_server_frame(conn_invalid[i][1], &opcode, payload, &len);
        assert(opcode == CWIST_WS_FRAME_CLOSE && len == 2);
        assert(payload[0] == 0x03 && payload[1] == 0xEA);
        pfd.fd = conn_invalid[i][1];
        assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
        assert(read(conn_invalid[i][1], payload, sizeof(payload)) == 0);
        close(conn_invalid[i][1]);
    }

    const uint8_t bad_text[] = {0xC0, 0xAF};
    write_masked(conn_invalid[2][1], 0x81, bad_text, sizeof(bad_text));
    read_server_frame(conn_invalid[2][1], &opcode, payload, &len);
    assert(opcode == CWIST_WS_FRAME_CLOSE && len == 2);
    assert(payload[0] == 0x03 && payload[1] == 0xEF);
    pfd.fd = conn_invalid[2][1];
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
    assert(read(conn_invalid[2][1], payload, sizeof(payload)) == 0);
    close(conn_invalid[2][1]);

    /* Invalid only across the fragment boundary: E0 is a valid start, and
     * E0 80 is not (the byte after E0 must be A0..BF). A first fragment that
     * is invalid on its own would close the connection before the second is
     * sent (fail-fast, RFC 6455 section 8.1). */
    static const uint8_t split_bad[] = {0xE0, 0x80};
    write_masked(conn_invalid[3][1], 0x01, split_bad, 1);
    write_masked(conn_invalid[3][1], 0x80, split_bad + 1, 1);
    read_server_frame(conn_invalid[3][1], &opcode, payload, &len);
    assert(opcode == CWIST_WS_FRAME_CLOSE && len == 2);
    assert(payload[0] == 0x03 && payload[1] == 0xEF);
    pfd.fd = conn_invalid[3][1];
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
    assert(read(conn_invalid[3][1], payload, sizeof(payload)) == 0);
    close(conn_invalid[3][1]);
    puts("non-minimal lengths and invalid text UTF-8 rejected: ok");

    /* #1697: oversized 64-bit frame header must fail fast with 1009 before
     * draining past the first chunk. */
    int conn_huge[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conn_huge) == 0);
    assert(cwist_websocket_async_attach(conn_huge[0], reactor, on_message, NULL, NULL, 0));
    uint8_t huge_hdr[14] = {0x82, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x02,
                            0x00, 0x00, 0x00, 0x11, 0x22, 0x33, 0x44};
    assert(send(conn_huge[1], huge_hdr, sizeof(huge_hdr), MSG_NOSIGNAL) == (ssize_t)sizeof(huge_hdr));
    read_server_frame(conn_huge[1], &opcode, payload, &len);
    assert(opcode == CWIST_WS_FRAME_CLOSE && len == 2);
    assert(payload[0] == 0x03 && payload[1] == 0xF1); /* 1009 */
    pfd.fd = conn_huge[1];
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
    assert(read(conn_huge[1], payload, sizeof(payload)) == 0);
    close(conn_huge[1]);
    puts("oversized frame header rejected immediately with 1009: ok");

    /* #1697: burst exceeding WS_ASYNC_READ_BUDGET (256 KiB) re-arms cleanly
     * and delivers all frames without stalling the reactor. */
    atomic_store(&g_burst_seen, 0);
    int conn_burst[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conn_burst) == 0);
    int rcvbuf = 1024 * 1024;
    (void)setsockopt(conn_burst[0], SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    (void)setsockopt(conn_burst[1], SOL_SOCKET, SO_SNDBUF, &rcvbuf, sizeof(rcvbuf));
    assert(cwist_websocket_async_attach(conn_burst[0], reactor, discard_on_message, NULL, NULL, 0));
    const size_t burst_frames = 2500; /* 2500 * 120 bytes ~= 300 KiB > 256 KiB */
    uint8_t burst_payload[114];
    memset(burst_payload, 'p', sizeof(burst_payload));
    for (size_t i = 0; i < burst_frames; i++) {
        write_masked(conn_burst[1], 0x82, burst_payload, sizeof(burst_payload));
    }
    struct timespec burst_deadline;
    wait_deadline(&burst_deadline);
    while (atomic_load(&g_burst_seen) < burst_frames) {
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        assert(now.tv_sec < burst_deadline.tv_sec ||
               (now.tv_sec == burst_deadline.tv_sec && now.tv_nsec < burst_deadline.tv_nsec));
        usleep(1000);
    }
    close(conn_burst[1]);
    puts("read budget re-arm delivers full burst: ok");

#ifdef CWIST_TEST_WRAP
    /* Unexpected allocation failure when growing the read stash must close with
     * 1011 (Internal Error), keeping 1009 strictly for oversized data. */
    int conn_oom[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conn_oom) == 0);
    assert(cwist_websocket_async_attach(conn_oom[0], reactor, on_message, NULL, NULL, 0));
    atomic_store(&g_fail_next_stash_alloc, true);
    write_masked(conn_oom[1], 0x81, (const uint8_t *)"oom", 3);
    read_server_frame(conn_oom[1], &opcode, payload, &len);
    assert(opcode == CWIST_WS_FRAME_CLOSE && len == 2);
    assert(payload[0] == 0x03 && payload[1] == 0xF3); /* 1011 */
    pfd.fd = conn_oom[1];
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
    assert(read(conn_oom[1], payload, sizeof(payload)) == 0);
    close(conn_oom[1]);
    puts("stash allocation OOM closes with 1011: ok");

    int conn_tls_oom[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, conn_tls_oom) == 0);
    flip_tls_t *ft_oom = calloc(1, sizeof(*ft_oom));
    assert(ft_oom);
    ft_oom->fd = conn_tls_oom[0];
    atomic_store(&ft_oom->phase, 2);
    write_masked(conn_tls_oom[1], 0x81, (const uint8_t *)"oom", 3);
    assert(cwist_websocket_async_attach_tls(conn_tls_oom[0], ft_oom, &g_flip_tls_ops, reactor,
                                            on_message, arm_stash_oom_on_open, NULL, NULL, NULL, 0,
                                            0, NULL) == NULL);
    read_server_frame(conn_tls_oom[1], &opcode, payload, &len);
    assert(opcode == CWIST_WS_FRAME_CLOSE && len == 2);
    assert(payload[0] == 0x03 && payload[1] == 0xF3); /* 1011 */
    pfd.fd = conn_tls_oom[1];
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
    assert(read(conn_tls_oom[1], payload, sizeof(payload)) == 0);
    close(conn_tls_oom[1]);
    puts("TLS attach stash allocation OOM closes with 1011: ok");
#endif

    /* Stop the reactor thread via a posted callback (wakes the poller). */
    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);

    cwist_reactor_destroy(reactor);
    close(conn_a[1]);
    close(conn_b[1]);
    close(conn_c[1]);
    close(conn_d[1]);
    close(conn_f[1]);
    close(conn_g[1]);
    /* Server-side descriptors were owned and closed by the WS async layer. */

    printf("websocket async (C1M) test passed\n");
    return 0;
}
