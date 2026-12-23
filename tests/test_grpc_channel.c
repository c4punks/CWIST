#define _POSIX_C_SOURCE 200809L
/* gRPC channel tests: resolver, pick_first/round_robin load balancing, and
 * the gRFC A6 retry engine (retryable codes, backoff, pushback, throttling,
 * deadlines, transparent retries) over real h2c loopback connections. */
#include <cwist/sys/app/app.h>
#include <cwist/net/grpc/grpc.h>
#include <cwist/net/grpc/grpc_channel.h>
#include <cwist/net/http/http2.h>
#include <cwist/net/http/https.h>
#include <cwist/core/mem/alloc.h>
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifdef CWIST_TEST_WRAP
static atomic_int fail_alloc;
void *__real_cwist_alloc(size_t size);
void *__wrap_cwist_alloc(size_t size) {
    if (atomic_load_explicit(&fail_alloc, memory_order_acquire)) return NULL;
    return __real_cwist_alloc(size);
}
#endif

/* --- backends: two loopback h2c servers, one thread per connection --- */

#define MAX_CONN_THREADS 32

typedef struct {
    char id;                        /* 'A' or 'B', embedded in responses */
    atomic_int calls;               /* total unary calls seen */
    atomic_int flaky_failures;      /* UNAVAILABLEs left before succeeding */
    atomic_int pushback_failures;   /* UNAVAILABLE+pushback left before succeeding */
    int pushback_ms;                /* grpc-retry-pushback-ms value */
} backend_state;

typedef struct {
    cwist_app *app;
    backend_state state;
    int listen_fd;
    pthread_t accept_tid;
    pthread_t conn_tids[MAX_CONN_THREADS];
    int conn_count;
    pthread_mutex_t conn_mu;
} test_backend;

static void bk_success(cwist_http_request *req, cwist_http_response *res, backend_state *bs) {
    const char *pa = cwist_grpc_metadata_get(req, "grpc-previous-rpc-attempts");
    char text[64];
    snprintf(text, sizeof(text), "%c:%s", bs->id, pa ? pa : "0");
    cwist_pb_writer w;
    cwist_pb_writer_init(&w);
    assert(cwist_pb_write_string_field(&w, 1, text) == 0);
    cwist_grpc_set_response(res, CWIST_GRPC_OK, NULL, w.data, w.len);
    cwist_pb_writer_free(&w);
}

static void bk_who(cwist_http_request *req, cwist_http_response *res,
                   const cwist_grpc_message *message, void *user_ctx) {
    (void)message;
    backend_state *bs = user_ctx;
    atomic_fetch_add(&bs->calls, 1);
    bk_success(req, res, bs);
}

static void bk_flaky(cwist_http_request *req, cwist_http_response *res,
                     const cwist_grpc_message *message, void *user_ctx) {
    (void)message;
    backend_state *bs = user_ctx;
    atomic_fetch_add(&bs->calls, 1);
    if (atomic_fetch_sub(&bs->flaky_failures, 1) > 0) {
        cwist_grpc_set_error(res, CWIST_GRPC_UNAVAILABLE, "try again");
        return;
    }
    bk_success(req, res, bs);
}

static void bk_fail(cwist_http_request *req, cwist_http_response *res,
                    const cwist_grpc_message *message, void *user_ctx) {
    (void)req;
    (void)message;
    (void)user_ctx;
    cwist_grpc_set_error(res, CWIST_GRPC_INVALID_ARGUMENT, "bad input");
}

static void bk_always(cwist_http_request *req, cwist_http_response *res,
                      const cwist_grpc_message *message, void *user_ctx) {
    (void)req;
    (void)message;
    backend_state *bs = user_ctx;
    atomic_fetch_add(&bs->calls, 1);
    cwist_grpc_set_error(res, CWIST_GRPC_UNAVAILABLE, "always down");
}

static void bk_pushback(cwist_http_request *req, cwist_http_response *res,
                        const cwist_grpc_message *message, void *user_ctx) {
    (void)message;
    backend_state *bs = user_ctx;
    atomic_fetch_add(&bs->calls, 1);
    if (atomic_fetch_sub(&bs->pushback_failures, 1) > 0) {
        char pb[16];
        snprintf(pb, sizeof(pb), "%d", bs->pushback_ms);
        cwist_http_header_add(&res->headers, "grpc-retry-pushback-ms", pb);
        cwist_grpc_set_error(res, CWIST_GRPC_UNAVAILABLE, "pushback");
        return;
    }
    bk_success(req, res, bs);
}

static void bk_stream_empty(cwist_grpc_stream *stream, void *user_ctx) {
    (void)user_ctx;
    cwist_grpc_message msg;
    while (cwist_grpc_stream_recv(stream, &msg) == 1);
    cwist_grpc_stream_close(stream, CWIST_GRPC_OK, NULL);
}

static void bk_stream_multi(cwist_grpc_stream *stream, void *user_ctx) {
    (void)user_ctx;
    cwist_grpc_message msg;
    while (cwist_grpc_stream_recv(stream, &msg) == 1);
    assert(cwist_grpc_stream_send(stream, "first", 5) == 0);
    assert(cwist_grpc_stream_send(stream, "second", 6) == 0);
    cwist_grpc_stream_close(stream, CWIST_GRPC_OK, NULL);
}

static void bk_stream_multi_empty(cwist_grpc_stream *stream, void *user_ctx) {
    (void)user_ctx;
    cwist_grpc_message msg;
    while (cwist_grpc_stream_recv(stream, &msg) == 1);
    assert(cwist_grpc_stream_send(stream, "first", 5) == 0);
    assert(cwist_grpc_stream_send(stream, NULL, 0) == 0);
    cwist_grpc_stream_close(stream, CWIST_GRPC_OK, NULL);
}

static void bk_bridge(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    cwist_app *app = user_ctx;
    req->app = app;
    cwist_app_dispatch(app, req, res);
}

typedef struct {
    test_backend *bk;
    int fd;
} bk_conn_arg;

static void *bk_conn_thread(void *arg) {
    bk_conn_arg *ca = arg;
    test_backend *bk = ca->bk;
    int fd = ca->fd;
    cwist_free(ca);
    cwist_https_connection conn = {.fd = fd,
                                   .ssl = NULL,
                                   .read_buf = NULL,
                                   .buf_len = 0,
                                   .negotiated_http2 = true,
                                   .negotiated_protocol = CWIST_HTTPS_PROTOCOL_HTTP2,
                                   .http2_sequenced_data = false};
    cwist_http2_serve_connection_ex(&conn, bk->app, bk_bridge, cwist_grpc_http2_hooks());
    close(fd);
    return NULL;
}

static void *bk_accept_loop(void *arg) {
    test_backend *bk = arg;
    for (;;) {
        int cfd = accept(bk->listen_fd, NULL, NULL);
        if (cfd < 0) break;
        bk_conn_arg *ca = cwist_alloc(sizeof(*ca));
        assert(ca != NULL);
        ca->bk = bk;
        ca->fd = cfd;
        pthread_t tid;
        assert(pthread_create(&tid, NULL, bk_conn_thread, ca) == 0);
        pthread_mutex_lock(&bk->conn_mu);
        assert(bk->conn_count < MAX_CONN_THREADS);
        bk->conn_tids[bk->conn_count++] = tid;
        pthread_mutex_unlock(&bk->conn_mu);
    }
    return NULL;
}

static uint16_t start_backend(test_backend *bk, char id) {
    memset(bk, 0, sizeof(*bk));
    bk->state.id = id;
    bk->state.pushback_ms = -1;
    pthread_mutex_init(&bk->conn_mu, NULL);
    bk->app = cwist_app_create();
    assert(bk->app != NULL);
    assert(cwist_app_grpc_unary(bk->app, "cwist.test.Bk", "Who", bk_who, &bk->state) == 0);
    assert(cwist_app_grpc_unary(bk->app, "cwist.test.Bk", "Flaky", bk_flaky, &bk->state) == 0);
    assert(cwist_app_grpc_unary(bk->app, "cwist.test.Bk", "Fail", bk_fail, &bk->state) == 0);
    assert(cwist_app_grpc_unary(bk->app, "cwist.test.Bk", "Always", bk_always, &bk->state) == 0);
    assert(cwist_app_grpc_unary(bk->app, "cwist.test.Bk", "Pushback", bk_pushback, &bk->state) ==
           0);
    assert(cwist_app_grpc_stream(bk->app, "cwist.test.Bk", "Empty", bk_stream_empty, NULL) == 0);
    assert(cwist_app_grpc_stream(bk->app, "cwist.test.Bk", "Multi", bk_stream_multi, NULL) == 0);
    assert(cwist_app_grpc_stream(bk->app, "cwist.test.Bk", "MultiEmpty", bk_stream_multi_empty,
                                 NULL) == 0);

    bk->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(bk->listen_fd >= 0);
    int one = 1;
    setsockopt(bk->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(bk->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(bk->listen_fd, 16) == 0);
    socklen_t alen = sizeof(addr);
    assert(getsockname(bk->listen_fd, (struct sockaddr *)&addr, &alen) == 0);
    assert(pthread_create(&bk->accept_tid, NULL, bk_accept_loop, bk) == 0);
    return ntohs(addr.sin_port);
}

static void stop_backend(test_backend *bk) {
    shutdown(bk->listen_fd, SHUT_RDWR);
    close(bk->listen_fd);
    pthread_join(bk->accept_tid, NULL);
    pthread_mutex_lock(&bk->conn_mu);
    for (int i = 0; i < bk->conn_count; i++) pthread_join(bk->conn_tids[i], NULL);
    bk->conn_count = 0;
    pthread_mutex_unlock(&bk->conn_mu);
    cwist_app_destroy(bk->app);
    pthread_mutex_destroy(&bk->conn_mu);
}

/* Reserve a port that is guaranteed closed afterwards (connect refuses). */
static uint16_t closed_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t alen = sizeof(addr);
    assert(getsockname(fd, (struct sockaddr *)&addr, &alen) == 0);
    uint16_t port = ntohs(addr.sin_port);
    close(fd);
    return port;
}

/* --- raw GOAWAY fakes: one refuses stream 1 for gRFC A6 transparent retry;
 * the other accepts stream 1 and completes it after a graceful GOAWAY. --- */

typedef struct {
    int listen_fd;
    pthread_t tid;
    atomic_int served;
    int graceful;
} goaway_fake;

static int fake_read_all(int fd, void *buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, (uint8_t *)buf + got, len - got);
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

static int fake_write_all(int fd, const void *buf, size_t len) {
    size_t put = 0;
    while (put < len) {
        ssize_t n = write(fd, (const uint8_t *)buf + put, len - put);
        if (n <= 0) return -1;
        put += (size_t)n;
    }
    return 0;
}

static void fake_send_frame(int fd, uint8_t type, uint8_t flags, uint32_t stream_id,
                            const void *payload, uint32_t len) {
    uint8_t hdr[9] = {(uint8_t)((len >> 16) & 0xff),
                      (uint8_t)((len >> 8) & 0xff),
                      (uint8_t)(len & 0xff),
                      type,
                      flags,
                      (uint8_t)((stream_id >> 24) & 0x7f),
                      (uint8_t)((stream_id >> 16) & 0xff),
                      (uint8_t)((stream_id >> 8) & 0xff),
                      (uint8_t)(stream_id & 0xff)};
    fake_write_all(fd, hdr, sizeof(hdr));
    if (len) fake_write_all(fd, payload, len);
}

static void *goaway_fake_thread(void *arg) {
    goaway_fake *fake = arg;
    int fd = accept(fake->listen_fd, NULL, NULL);
    if (fd < 0) return NULL;
    struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    atomic_fetch_add(&fake->served, 1);

    uint8_t preface[24];
    if (fake_read_all(fd, preface, sizeof(preface)) != 0) goto out;
    int saw_headers = 0, saw_end_stream = 0;
    for (;;) {
        uint8_t hdr[9];
        if (fake_read_all(fd, hdr, sizeof(hdr)) != 0) goto out;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint8_t type = hdr[3];
        uint8_t flags = hdr[4];
        uint8_t payload[16384];
        if (len > sizeof(payload)) goto out;
        if (len && fake_read_all(fd, payload, len) != 0) goto out;
        if (type == 0x04 && !(flags & 0x01)) {
            /* Answer client SETTINGS: our SETTINGS plus the ACK of theirs. */
            fake_send_frame(fd, 0x04, 0, 0, NULL, 0);
            fake_send_frame(fd, 0x04, 0x01, 0, NULL, 0);
        } else if (type == 0x01) {
            saw_headers = 1;
            if (flags & 0x01) saw_end_stream = 1;
        } else if (type == 0x00 && (flags & 0x01)) {
            saw_end_stream = 1;
        }
        if (saw_headers && saw_end_stream) {
            uint8_t goaway[8] = {0};
            if (fake->graceful) goaway[3] = 1;
            fake_send_frame(fd, 0x07, 0, 0, goaway, sizeof(goaway));
            if (fake->graceful) {
                static const uint8_t trailers[] = {0x88, 0x00, 0x0b, 'g', 'r', 'p', 'c', '-', 's',
                                                   't',  'a',  't',  'u', 's', 0x01, '0'};
                fake_send_frame(fd, 0x01, 0x05, 1, trailers, sizeof(trailers));
            }
            struct timespec ts = {0, 100000000L};
            nanosleep(&ts, NULL);
            goto out;
        }
    }
out:
    close(fd);
    return NULL;
}

static uint16_t start_goaway_fake_ex(goaway_fake *fake, int graceful) {
    memset(fake, 0, sizeof(*fake));
    fake->graceful = graceful;
    fake->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fake->listen_fd >= 0);
    int one = 1;
    setsockopt(fake->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(fake->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(fake->listen_fd, 4) == 0);
    socklen_t alen = sizeof(addr);
    assert(getsockname(fake->listen_fd, (struct sockaddr *)&addr, &alen) == 0);
    assert(pthread_create(&fake->tid, NULL, goaway_fake_thread, fake) == 0);
    return ntohs(addr.sin_port);
}

static uint16_t start_goaway_fake(goaway_fake *fake) {
    return start_goaway_fake_ex(fake, 0);
}

static void stop_goaway_fake(goaway_fake *fake) {
    shutdown(fake->listen_fd, SHUT_RDWR);
    close(fake->listen_fd);
    pthread_join(fake->tid, NULL);
}

/* --- client helpers --- */

static uint64_t test_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static uint8_t *build_request(const char *text, size_t *out_len) {
    cwist_pb_writer w;
    cwist_pb_writer_init(&w);
    assert(cwist_pb_write_string_field(&w, 1, text) == 0);
    uint8_t *copy = cwist_alloc(w.len);
    assert(copy != NULL);
    memcpy(copy, w.data, w.len);
    *out_len = w.len;
    cwist_pb_writer_free(&w);
    return copy;
}

/* Unary Who/Flaky-style call; decodes the "X:N" payload into buf. */
static cwist_grpc_status_t channel_who(cwist_grpc_channel *ch, const char *method, char *buf,
                                       size_t buf_cap, uint32_t *attempts) {
    size_t req_len;
    uint8_t *req = build_request("hi", &req_len);
    cwist_grpc_channel_call *cc = cwist_grpc_channel_call_start(ch, method, req, req_len, 0);
    assert(cc != NULL);
    if (attempts) *attempts = cwist_grpc_channel_call_attempts(cc);
    cwist_grpc_message msg;
    buf[0] = '\0';
    if (cwist_grpc_channel_call_recv(cc, &msg) == 1) {
        cwist_pb_reader r;
        cwist_pb_reader_init(&r, msg.data, msg.len);
        cwist_pb_field field;
        assert(cwist_pb_read_field(&r, &field) > 0);
        assert(field.number == 1 && field.wire_type == CWIST_PB_LEN);
        assert(field.len < buf_cap);
        memcpy(buf, field.bytes, field.len);
        buf[field.len] = '\0';
    }
    cwist_grpc_status_t status = cwist_grpc_channel_call_finish(cc, NULL);
    cwist_grpc_channel_call_destroy(cc);
    cwist_free(req);
    return status;
}

static const cwist_grpc_retry_policy RETRY_UNAVAIL = {
    .max_attempts = 3,
    .initial_backoff_ms = 10,
    .max_backoff_ms = 50,
    .backoff_multiplier = 2.0,
    .retryable_status_mask = CWIST_GRPC_STATUS_BIT(CWIST_GRPC_UNAVAILABLE),
};

/* --- tests --- */

static void test_pick_first_basic(uint16_t port_a, uint16_t port_b) {
    printf("  pick_first: sticky backend, channel state...\n");
    char target[128];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u,127.0.0.1:%u", (unsigned)port_a,
             (unsigned)port_b);
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, NULL);
    assert(ch != NULL);
    assert(cwist_grpc_channel_get_state(ch) == CWIST_GRPC_CHANNEL_IDLE);

    char buf[64];
    for (int i = 0; i < 3; i++) {
        assert(channel_who(ch, "/cwist.test.Bk/Who", buf, sizeof(buf), NULL) == CWIST_GRPC_OK);
        assert(strcmp(buf, "A:0") == 0); /* sticky on the first address */
    }
    assert(cwist_grpc_channel_get_state(ch) == CWIST_GRPC_CHANNEL_READY);
    cwist_grpc_channel_close(ch);
}

static void test_pick_first_failover(uint16_t port_b) {
    printf("  pick_first: failover to the next address...\n");
    uint16_t dead = closed_port();
    char target[128];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u,127.0.0.1:%u", (unsigned)dead,
             (unsigned)port_b);
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, NULL);
    assert(ch != NULL);

    char buf[64];
    assert(channel_who(ch, "/cwist.test.Bk/Who", buf, sizeof(buf), NULL) == CWIST_GRPC_OK);
    assert(strcmp(buf, "B:0") == 0);
    /* and it stays on B */
    assert(channel_who(ch, "/cwist.test.Bk/Who", buf, sizeof(buf), NULL) == CWIST_GRPC_OK);
    assert(strcmp(buf, "B:0") == 0);
    cwist_grpc_channel_close(ch);
}

static void test_round_robin(uint16_t port_a, uint16_t port_b) {
    printf("  round_robin: successive calls rotate over READY backends...\n");
    char target[128];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u,127.0.0.1:%u", (unsigned)port_a,
             (unsigned)port_b);
    cwist_grpc_channel_options opts = {0};
    opts.lb_policy = CWIST_GRPC_LB_ROUND_ROBIN;
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);
    assert(cwist_grpc_channel_get_state(ch) == CWIST_GRPC_CHANNEL_READY);

    const char *expect[] = {"A:0", "B:0", "A:0", "B:0", "A:0", "B:0"};
    for (int i = 0; i < 6; i++) {
        char buf[64];
        assert(channel_who(ch, "/cwist.test.Bk/Who", buf, sizeof(buf), NULL) == CWIST_GRPC_OK);
        assert(strcmp(buf, expect[i]) == 0);
    }
    cwist_grpc_channel_close(ch);
}

static void test_retry_on_unavailable(test_backend *a, uint16_t port_a) {
    printf("  retry: UNAVAILABLE trailers-only is retried to success...\n");
    atomic_store(&a->state.flaky_failures, 2);
    int before = atomic_load(&a->state.calls);
    char target[96];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u", (unsigned)port_a);
    cwist_grpc_channel_options opts = {0};
    opts.retry_policy = &RETRY_UNAVAIL;
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);

    char buf[64];
    uint32_t attempts = 0;
    assert(channel_who(ch, "/cwist.test.Bk/Flaky", buf, sizeof(buf), &attempts) == CWIST_GRPC_OK);
    assert(attempts == 3);
    /* the winning attempt carried grpc-previous-rpc-attempts = 2 */
    assert(strcmp(buf, "A:2") == 0);
    assert(atomic_load(&a->state.calls) - before == 3);
    cwist_grpc_channel_close(ch);
}

static void test_non_retryable(uint16_t port_a) {
    printf("  retry: status outside retryableStatusCodes is not retried...\n");
    char target[96];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u", (unsigned)port_a);
    cwist_grpc_channel_options opts = {0};
    opts.retry_policy = &RETRY_UNAVAIL;
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);

    char buf[64];
    uint32_t attempts = 0;
    assert(channel_who(ch, "/cwist.test.Bk/Fail", buf, sizeof(buf), &attempts) ==
           CWIST_GRPC_INVALID_ARGUMENT);
    assert(attempts == 1);
    cwist_grpc_channel_close(ch);
}

static void test_retry_exhaustion(test_backend *a, uint16_t port_a) {
    printf("  retry: maxAttempts bounds the attempts...\n");
    int before = atomic_load(&a->state.calls);
    char target[96];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u", (unsigned)port_a);
    cwist_grpc_channel_options opts = {0};
    opts.retry_policy = &RETRY_UNAVAIL; /* max_attempts = 3 */
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);

    char buf[64];
    uint32_t attempts = 0;
    assert(channel_who(ch, "/cwist.test.Bk/Always", buf, sizeof(buf), &attempts) ==
           CWIST_GRPC_UNAVAILABLE);
    assert(attempts == 3);
    assert(atomic_load(&a->state.calls) - before == 3);
    cwist_grpc_channel_close(ch);
}

static void test_pushback_no_retry(test_backend *a, uint16_t port_a) {
    printf("  retry: negative grpc-retry-pushback-ms stops retries...\n");
    atomic_store(&a->state.pushback_failures, 5);
    a->state.pushback_ms = -1;
    char target[96];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u", (unsigned)port_a);
    cwist_grpc_channel_options opts = {0};
    opts.retry_policy = &RETRY_UNAVAIL;
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);

    char buf[64];
    uint32_t attempts = 0;
    assert(channel_who(ch, "/cwist.test.Bk/Pushback", buf, sizeof(buf), &attempts) ==
           CWIST_GRPC_UNAVAILABLE);
    assert(attempts == 1); /* server asked not to retry (gRFC A6) */
    cwist_grpc_channel_close(ch);
}

static void test_pushback_delay(test_backend *a, uint16_t port_a) {
    printf("  retry: positive grpc-retry-pushback-ms sets the delay...\n");
    atomic_store(&a->state.pushback_failures, 1);
    a->state.pushback_ms = 100;
    char target[96];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u", (unsigned)port_a);
    cwist_grpc_channel_options opts = {0};
    opts.retry_policy = &RETRY_UNAVAIL;
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);

    char buf[64];
    uint32_t attempts = 0;
    uint64_t start = test_now_ms();
    assert(channel_who(ch, "/cwist.test.Bk/Pushback", buf, sizeof(buf), &attempts) ==
           CWIST_GRPC_OK);
    uint64_t elapsed = test_now_ms() - start;
    assert(attempts == 2);
    assert(strcmp(buf, "A:1") == 0);
    assert(elapsed >= 50); /* exactly the pushback delay, no jitter (A6) */
    cwist_grpc_channel_close(ch);
}

static void test_throttle(test_backend *a, uint16_t port_a) {
    printf("  retry: throttling cancels retries under the threshold...\n");
    int before = atomic_load(&a->state.calls);
    char target[96];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u", (unsigned)port_a);
    static const cwist_grpc_retry_policy policy5 = {
        .max_attempts = 5,
        .initial_backoff_ms = 5,
        .max_backoff_ms = 20,
        .backoff_multiplier = 2.0,
        .retryable_status_mask = CWIST_GRPC_STATUS_BIT(CWIST_GRPC_UNAVAILABLE),
    };
    static const cwist_grpc_retry_throttle throttle = {
        .max_tokens = 3,
        .token_ratio = 0.1,
    };
    cwist_grpc_channel_options opts = {0};
    opts.retry_policy = &policy5;
    opts.retry_throttle = &throttle;
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);

    char buf[64];
    uint32_t attempts = 0;
    assert(channel_who(ch, "/cwist.test.Bk/Always", buf, sizeof(buf), &attempts) ==
           CWIST_GRPC_UNAVAILABLE);
    /* tokens start at 3 (maxTokens): attempt 1 -> 2 > 1.5 retry allowed,
     * attempt 2 -> 1 <= 1.5 (maxTokens/2) throttled (gRFC A6). */
    assert(attempts == 2);
    assert(atomic_load(&a->state.calls) - before == 2);
    cwist_grpc_channel_close(ch);
}

static void test_deadline_across_attempts(uint16_t port_a) {
    printf("  retry: the call deadline spans every attempt...\n");
    char target[96];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u", (unsigned)port_a);
    static const cwist_grpc_retry_policy slow = {
        .max_attempts = 5,
        .initial_backoff_ms = 5000,
        .max_backoff_ms = 5000,
        .backoff_multiplier = 1.0,
        .retryable_status_mask = CWIST_GRPC_STATUS_BIT(CWIST_GRPC_UNAVAILABLE),
    };
    cwist_grpc_channel_options opts = {0};
    opts.retry_policy = &slow;
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);

    size_t req_len;
    uint8_t *req = build_request("hi", &req_len);
    uint8_t *resp = NULL;
    size_t resp_len = 0;
    uint64_t start = test_now_ms();
    cwist_grpc_status_t status = cwist_grpc_channel_unary(ch, "/cwist.test.Bk/Always", req, req_len,
                                                          150, &resp, &resp_len, NULL);
    uint64_t elapsed = test_now_ms() - start;
    assert(status == CWIST_GRPC_DEADLINE_EXCEEDED);
    assert(resp == NULL);
    assert(elapsed < 2000); /* bounded by the 150ms deadline, not the 5s backoff */
    cwist_free(req);
    cwist_grpc_channel_close(ch);
}

static void test_json_service_config(test_backend *a, test_backend *b, uint16_t port_a,
                                     uint16_t port_b) {
    printf("  service config JSON: retryPolicy + loadBalancingConfig...\n");
    char target[128];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u,127.0.0.1:%u", (unsigned)port_a,
             (unsigned)port_b);
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, NULL);
    assert(ch != NULL);

    static const char config[] =
        "{"
        "  \"loadBalancingConfig\": [{\"round_robin\": {}}],"
        "  \"retryThrottling\": {\"maxTokens\": 10, \"tokenRatio\": 0.1},"
        "  \"methodConfig\": [{"
        "    \"name\": [{\"service\": \"cwist.test.Bk\", \"method\": \"Flaky\"}],"
        "    \"retryPolicy\": {"
        "      \"maxAttempts\": 3,"
        "      \"initialBackoff\": \"0.010s\","
        "      \"maxBackoff\": \"0.050s\","
        "      \"backoffMultiplier\": 2,"
        "      \"retryableStatusCodes\": [\"UNAVAILABLE\"]"
        "    }"
        "  }]"
        "}";
    assert(cwist_grpc_channel_apply_service_config_json(ch, config) == 0);

    /* A fails once, B fails once: the retry must rotate A -> B -> A and
     * succeed on the third attempt. */
    atomic_store(&a->state.flaky_failures, 1);
    atomic_store(&b->state.flaky_failures, 1);
    char buf[64];
    uint32_t attempts = 0;
    assert(channel_who(ch, "/cwist.test.Bk/Flaky", buf, sizeof(buf), &attempts) == CWIST_GRPC_OK);
    assert(attempts == 3);
    assert(strcmp(buf, "A:2") == 0);

    /* Methods without a matching methodConfig name get no retry policy. */
    atomic_store(&a->state.flaky_failures, 1);
    attempts = 0;
    assert(channel_who(ch, "/cwist.test.Bk/Always", buf, sizeof(buf), &attempts) ==
           CWIST_GRPC_UNAVAILABLE);
    assert(attempts == 1);

    /* A6 validation: maxAttempts must be an integer greater than 1. */
    static const char bad1[] = "{\"methodConfig\":[{\"name\":[{\"service\":\"s\"}],"
                               "\"retryPolicy\":{\"maxAttempts\":1,\"initialBackoff\":\"0.1s\","
                               "\"maxBackoff\":\"1s\",\"backoffMultiplier\":2,"
                               "\"retryableStatusCodes\":[\"UNAVAILABLE\"]}}]}";
    assert(cwist_grpc_channel_apply_service_config_json(ch, bad1) == -1);
    /* Empty retryableStatusCodes is a validation error. */
    static const char bad2[] = "{\"methodConfig\":[{\"name\":[{\"service\":\"s\"}],"
                               "\"retryPolicy\":{\"maxAttempts\":2,\"initialBackoff\":\"0.1s\","
                               "\"maxBackoff\":\"1s\",\"backoffMultiplier\":2,"
                               "\"retryableStatusCodes\":[]}}]}";
    assert(cwist_grpc_channel_apply_service_config_json(ch, bad2) == -1);
    /* Malformed duration. */
    static const char bad3[] = "{\"methodConfig\":[{\"name\":[{\"service\":\"s\"}],"
                               "\"retryPolicy\":{\"maxAttempts\":2,\"initialBackoff\":\"100ms\","
                               "\"maxBackoff\":\"1s\",\"backoffMultiplier\":2,"
                               "\"retryableStatusCodes\":[\"UNAVAILABLE\"]}}]}";
    assert(cwist_grpc_channel_apply_service_config_json(ch, bad3) == -1);
    /* Durations use the proto3 JSON form only: no inf/nan, exponents, hex,
     * signs, more than 9 fraction digits, or values past the Duration range
     * (each of these used to reach an out-of-range float conversion). */
    static const char *const bad_durations[] = {"infs", "nans", "1e300s", "0x10s", "+1s", "-1s",
                                                "1.0000000001s", "315576000001s", "0s", ".5s",
                                                "1.s", "1"};
    for (size_t i = 0; i < sizeof(bad_durations) / sizeof(bad_durations[0]); i++) {
        char bad[512];
        snprintf(bad, sizeof(bad),
                 "{\"methodConfig\":[{\"name\":[{\"service\":\"s\"}],"
                 "\"retryPolicy\":{\"maxAttempts\":2,\"initialBackoff\":\"%s\","
                 "\"maxBackoff\":\"1s\",\"backoffMultiplier\":2,"
                 "\"retryableStatusCodes\":[\"UNAVAILABLE\"]}}]}",
                 bad_durations[i]);
        assert(cwist_grpc_channel_apply_service_config_json(ch, bad) == -1);
    }
    static const char edge_ok[] = "{\"methodConfig\":[{\"name\":[{\"service\":\"s\"}],"
                                  "\"retryPolicy\":{\"maxAttempts\":2,"
                                  "\"initialBackoff\":\"0.000000001s\","
                                  "\"maxBackoff\":\"315576000000s\",\"backoffMultiplier\":2,"
                                  "\"retryableStatusCodes\":[\"UNAVAILABLE\"]}}]}";
    assert(cwist_grpc_channel_apply_service_config_json(ch, edge_ok) == 0);
    /* A non-integral or huge numeric status code is rejected, not truncated. */
    static const char bad_code[] = "{\"methodConfig\":[{\"name\":[{\"service\":\"s\"}],"
                                   "\"retryPolicy\":{\"maxAttempts\":2,\"initialBackoff\":\"0.1s\","
                                   "\"maxBackoff\":\"1s\",\"backoffMultiplier\":2,"
                                   "\"retryableStatusCodes\":[1e300]}}]}";
    assert(cwist_grpc_channel_apply_service_config_json(ch, bad_code) == -1);
    static const char huge_attempts[] = "{\"methodConfig\":[{\"name\":[{\"service\":\"s\"}],"
                                        "\"retryPolicy\":{\"maxAttempts\":1e300,"
                                        "\"initialBackoff\":\"0.1s\",\"maxBackoff\":\"1s\","
                                        "\"backoffMultiplier\":2,"
                                        "\"retryableStatusCodes\":[\"UNAVAILABLE\"]}}]}";
    assert(cwist_grpc_channel_apply_service_config_json(ch, huge_attempts) == -1);
    static const char huge_ratio[] = "{\"retryThrottling\":{\"maxTokens\":10,\"tokenRatio\":1e300}}";
    assert(cwist_grpc_channel_apply_service_config_json(ch, huge_ratio) == -1);
    /* #1863: tokenRatio in (0, 0.001) must be rejected instead of truncating to 0.0. */
    static const char tiny_ratio1[] = "{\"retryThrottling\":{\"maxTokens\":10,\"tokenRatio\":0.0005}}";
    static const char tiny_ratio2[] = "{\"retryThrottling\":{\"maxTokens\":10,\"tokenRatio\":0.000999}}";
    static const char min_ratio[] = "{\"retryThrottling\":{\"maxTokens\":10,\"tokenRatio\":0.001}}";
    assert(cwist_grpc_channel_apply_service_config_json(ch, tiny_ratio1) == -1);
    assert(cwist_grpc_channel_apply_service_config_json(ch, tiny_ratio2) == -1);
    assert(cwist_grpc_channel_apply_service_config_json(ch, min_ratio) == 0);
    assert(cwist_grpc_channel_apply_service_config_json(ch, "{} trailing") == -1);

    cwist_grpc_channel_close(ch);
}

#ifdef CWIST_TEST_WRAP
static void test_unary_allocation_failure(uint16_t port_a) {
    char target[96];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u", (unsigned)port_a);
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, NULL);
    assert(ch != NULL);
    size_t req_len = 0;
    uint8_t *req = build_request("hi", &req_len);
    uint8_t *response = NULL;
    size_t response_len = 0;
    atomic_store_explicit(&fail_alloc, 1, memory_order_release);
    cwist_grpc_status_t status = cwist_grpc_channel_unary(ch, "/cwist.test.Bk/Who", req, req_len,
                                                          1000, &response, &response_len, NULL);
    atomic_store_explicit(&fail_alloc, 0, memory_order_release);
    assert(status == CWIST_GRPC_INTERNAL);
    assert(response == NULL && response_len == 0);
    cwist_free(req);
    cwist_grpc_channel_close(ch);
}
#endif

static void test_unary_response_cardinality(uint16_t port_a) {
    char target[96];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u", (unsigned)port_a);
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, NULL);
    assert(ch != NULL);
    size_t req_len = 0;
    uint8_t *req = build_request("hi", &req_len);
    static const char *const methods[] = {"Empty", "Multi", "MultiEmpty"};
    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
        char method[64];
        snprintf(method, sizeof(method), "/cwist.test.Bk/%s", methods[i]);
        uint8_t *response = NULL;
        size_t response_len = 0;
        cwist_grpc_status_t status =
            cwist_grpc_channel_unary(ch, method, req, req_len, 1000, &response, &response_len, NULL);
        assert(status == CWIST_GRPC_INTERNAL);
        assert(response == NULL && response_len == 0);
    }
    cwist_free(req);
    cwist_grpc_channel_close(ch);
}

static void test_transparent_retry_goaway(uint16_t port_b) {
    printf("  retry: GOAWAY last_stream_id < stream id retries transparently...\n");
    goaway_fake fake;
    uint16_t fake_port = start_goaway_fake(&fake);

    char target[128];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u,127.0.0.1:%u", (unsigned)fake_port,
             (unsigned)port_b);
    cwist_grpc_channel_options opts = {0};
    opts.retry_policy = &RETRY_UNAVAIL;
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);

    char buf[64];
    uint32_t attempts = 0;
    assert(channel_who(ch, "/cwist.test.Bk/Who", buf, sizeof(buf), &attempts) == CWIST_GRPC_OK);
    /* The fake refused the first wire attempt before server application
     * logic: one transparent retry (not counted against maxAttempts, gRFC
     * A6) lands on backend B, which reports grpc-previous-rpc-attempts = 1. */
    assert(atomic_load(&fake.served) == 1);
    assert(attempts == 1);
    assert(strcmp(buf, "B:1") == 0);

    stop_goaway_fake(&fake);
    cwist_grpc_channel_close(ch);
}

static void test_graceful_goaway(void) {
    printf("  retry: graceful GOAWAY keeps an accepted in-flight call...\n");
    goaway_fake fake;
    uint16_t fake_port = start_goaway_fake_ex(&fake, 1);

    char target[96];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u", (unsigned)fake_port);
    cwist_grpc_channel_options opts = {0};
    opts.retry_policy = &RETRY_UNAVAIL;
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);

    char buf[64];
    uint32_t attempts = 0;
    assert(channel_who(ch, "/cwist.test.Bk/Who", buf, sizeof(buf), &attempts) == CWIST_GRPC_OK);
    assert(atomic_load(&fake.served) == 1);
    assert(attempts == 1);

    stop_goaway_fake(&fake);
    cwist_grpc_channel_close(ch);
}

static void test_target_schemes(uint16_t port_a) {
    printf("  resolver: dns/ipv4/default-port and unsupported schemes...\n");
    char target[128];

    /* no scheme = dns */
    snprintf(target, sizeof(target), "localhost:%u", (unsigned)port_a);
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, NULL);
    assert(ch != NULL);
    char buf[64];
    assert(channel_who(ch, "/cwist.test.Bk/Who", buf, sizeof(buf), NULL) == CWIST_GRPC_OK);
    cwist_grpc_channel_close(ch);

    /* explicit dns:/// form */
    snprintf(target, sizeof(target), "dns:///localhost:%u", (unsigned)port_a);
    ch = cwist_grpc_channel_connect(target, NULL);
    assert(ch != NULL);
    cwist_grpc_channel_close(ch);

    /* unsupported transports fail cleanly */
    assert(cwist_grpc_channel_connect("unix:///tmp/cwist-test.sock", NULL) == NULL);
    assert(cwist_grpc_channel_connect("vsock:2:1234", NULL) == NULL);
    assert(cwist_grpc_channel_connect("ipv4:999.999.999.999:1", NULL) == NULL);
    assert(cwist_grpc_channel_connect("ipv4:127.0.0.1:8080junk", NULL) == NULL);
    assert(cwist_grpc_channel_connect("ipv6:[::1]:443junk", NULL) == NULL);
}

/* cwist_grpc_channel_connect() applies the same gRFC A6 validation to a
 * retry policy and throttle given in the options as the JSON service config
 * does: an invalid one fails the connect instead of being used as is. */
static void test_connect_rejects_invalid_retry_options(void) {
    printf("  retry: connect rejects an invalid policy or throttle...\n");
    const char *target = "ipv4:127.0.0.1:1";
    /* Built from its bit pattern: the tests are compiled with -Ofast. */
    const uint64_t nan_bits = 0x7ff8000000000000ULL;
    double not_a_number;
    memcpy(&not_a_number, &nan_bits, sizeof(not_a_number));
    cwist_grpc_retry_policy bad[8];
    for (size_t i = 0; i < 8; i++) bad[i] = RETRY_UNAVAIL;
    bad[0].max_attempts = 0;
    bad[1].max_attempts = 1;
    bad[2].initial_backoff_ms = 0;
    bad[3].max_backoff_ms = 0;
    bad[4].backoff_multiplier = 0.0;
    bad[5].backoff_multiplier = not_a_number;
    bad[6].retryable_status_mask = 0;
    bad[7].retryable_status_mask = CWIST_GRPC_STATUS_BIT(17);
    for (size_t i = 0; i < 8; i++) {
        cwist_grpc_channel_options opts = {0};
        opts.retry_policy = &bad[i];
        assert(cwist_grpc_channel_connect(target, &opts) == NULL);
    }

    cwist_grpc_retry_throttle bad_throttle[5] = {
        {.max_tokens = 0.0, .token_ratio = 0.1},
        {.max_tokens = 1000.5, .token_ratio = 0.1},
        {.max_tokens = not_a_number, .token_ratio = 0.1},
        {.max_tokens = 10.0, .token_ratio = 0.0},
        {.max_tokens = 10.0, .token_ratio = not_a_number},
    };
    for (size_t i = 0; i < 5; i++) {
        cwist_grpc_channel_options opts = {0};
        opts.retry_policy = &RETRY_UNAVAIL;
        opts.retry_throttle = &bad_throttle[i];
        assert(cwist_grpc_channel_connect(target, &opts) == NULL);
    }

    /* Valid values still connect; max_attempts above 5 is clamped, not refused. */
    cwist_grpc_retry_policy many = RETRY_UNAVAIL;
    many.max_attempts = 9;
    cwist_grpc_retry_throttle throttle = {.max_tokens = 1000.0, .token_ratio = 0.1};
    cwist_grpc_channel_options opts = {0};
    opts.retry_policy = &many;
    opts.retry_throttle = &throttle;
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);
    cwist_grpc_channel_close(ch);
}

typedef struct {
    int listen_fd;
    pthread_t tid;
    atomic_int accepted;
    atomic_int goaway_sent;
    atomic_int allow_finish;
    int mode; /* 0 = silent/stall, 1 = max_streams=0, 2 = early reject >64KiB,
               * 3 = graceful GOAWAY mid-RPC, 4 = remote grpc-status: 46 */
} special_fake;

static void *special_fake_thread(void *arg) {
    special_fake *sf = (special_fake *)arg;
    for (;;) {
        int fd = accept(sf->listen_fd, NULL, NULL);
        if (fd < 0) break;
        atomic_fetch_add(&sf->accepted, 1);
        struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        if (sf->mode == 0) {
            /* Silent peer: hold connection open past connect_timeout_ms. */
            struct timespec ts = {0, 450 * 1000 * 1000L};
            nanosleep(&ts, NULL);
            close(fd);
            break;
        }
        uint8_t preface[24];
        if (fake_read_all(fd, preface, sizeof(preface)) != 0) {
            close(fd);
            continue;
        }
        uint8_t hdr[9];
        if (fake_read_all(fd, hdr, sizeof(hdr)) != 0) {
            close(fd);
            continue;
        }
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint8_t payload[16384];
        if (len > sizeof(payload) || (len && fake_read_all(fd, payload, len) != 0)) {
            close(fd);
            continue;
        }
        if (sf->mode == 1) {
            /* Advertise SETTINGS_MAX_CONCURRENT_STREAMS = 0 + SETTINGS ACK. */
            static const uint8_t s0[] = {0, 3, 0, 0, 0, 0};
            fake_send_frame(fd, 0x04, 0, 0, s0, sizeof(s0));
            fake_send_frame(fd, 0x04, 0x01, 0, NULL, 0);
            struct timespec ts = {0, 300 * 1000 * 1000L};
            nanosleep(&ts, NULL);
            close(fd);
            break;
        }
        /* mode == 2: normal SETTINGS, then on HEADERS immediately send
         * Trailers-Only UNAUTHENTICATED without sending WINDOW_UPDATE. */
        fake_send_frame(fd, 0x04, 0, 0, NULL, 0);
        fake_send_frame(fd, 0x04, 0x01, 0, NULL, 0);
        for (;;) {
            if (fake_read_all(fd, hdr, sizeof(hdr)) != 0) break;
            len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
            uint8_t type = hdr[3];
            uint32_t sid = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                           ((uint32_t)hdr[7] << 8) | hdr[8];
            if (len > sizeof(payload) || (len && fake_read_all(fd, payload, len) != 0)) break;
            if (type == 0x01) {
                if (sf->mode == 3) {
                    /* Send Response-Headers + graceful GOAWAY(last_stream_id=sid),
                     * wait for test to apply round_robin service config, then finish. */
                    static const uint8_t resp_hdrs[] = {0x88};
                    fake_send_frame(fd, 0x01, 0x04, sid, resp_hdrs, sizeof(resp_hdrs));
                    uint8_t ga[8] = {
                        (uint8_t)((sid >> 24) & 0x7f), (uint8_t)(sid >> 16),
                        (uint8_t)(sid >> 8),           (uint8_t)sid,
                        0,                             0,
                        0,                             0,
                    };
                    fake_send_frame(fd, 0x07, 0x00, 0, ga, sizeof(ga));
                    atomic_store(&sf->goaway_sent, 1);
                    for (int i = 0; i < 400 && !atomic_load(&sf->allow_finish); i++) {
                        struct timespec ts = {0, 5 * 1000 * 1000L};
                        nanosleep(&ts, NULL);
                    }
                    static const uint8_t data[] = {0, 0, 0, 0, 2, 'o', 'k'};
                    fake_send_frame(fd, 0x00, 0x00, sid, data, sizeof(data));
                    static const uint8_t trl[] = {
                        0x00, 0x0b, 'g', 'r', 'p', 'c', '-', 's', 't', 'a', 't', 'u', 's',
                        0x01, '0',
                    };
                    fake_send_frame(fd, 0x01, 0x05, sid, trl, sizeof(trl));
                    struct timespec ts = {0, 150 * 1000 * 1000L};
                    nanosleep(&ts, NULL);
                    break;
                }
                if (sf->mode == 4) {
                    /* Trailers-Only grpc-status: 46 (46 % 32 == 14 == UNAVAILABLE). */
                    static const uint8_t trl46[] = {
                        0x88,
                        0x00, 0x0b, 'g', 'r', 'p', 'c', '-', 's', 't', 'a', 't', 'u', 's',
                        0x02, '4',  '6',
                    };
                    fake_send_frame(fd, 0x01, 0x05, sid, trl46, sizeof(trl46));
                    struct timespec ts = {0, 150 * 1000 * 1000L};
                    nanosleep(&ts, NULL);
                    break;
                }
                /* :status: 200, grpc-status: 16 (UNAUTHENTICATED), grpc-message: bad token */
                static const uint8_t trailers[] = {
                    0x88,
                    0x00, 0x0b, 'g', 'r', 'p', 'c', '-', 's', 't', 'a', 't', 'u', 's',
                    0x02, '1', '6',
                    0x00, 0x0c, 'g', 'r', 'p', 'c', '-', 'm', 'e', 's', 's', 'a', 'g', 'e',
                    0x09, 'b', 'a', 'd', ' ', 't', 'o', 'k', 'e', 'n',
                };
                fake_send_frame(fd, 0x01, 0x05, sid, trailers, sizeof(trailers));
                /* Keep socket open briefly so client receives trailers cleanly. */
                struct timespec ts = {0, 150 * 1000 * 1000L};
                nanosleep(&ts, NULL);
                break;
            }
        }
        close(fd);
    }
    return NULL;
}

static uint16_t start_special_fake(special_fake *sf, int mode) {
    memset(sf, 0, sizeof(*sf));
    sf->mode = mode;
    sf->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(sf->listen_fd >= 0);
    int one = 1;
    setsockopt(sf->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(sf->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(sf->listen_fd, 4) == 0);
    socklen_t alen = sizeof(addr);
    assert(getsockname(sf->listen_fd, (struct sockaddr *)&addr, &alen) == 0);
    assert(pthread_create(&sf->tid, NULL, special_fake_thread, sf) == 0);
    return ntohs(addr.sin_port);
}

static void stop_special_fake(special_fake *sf) {
    shutdown(sf->listen_fd, SHUT_RDWR);
    close(sf->listen_fd);
    pthread_join(sf->tid, NULL);
}

typedef struct {
    cwist_grpc_channel *ch;
    uint64_t elapsed_ms;
    cwist_grpc_status_t status;
} slow_dial_arg;

static void *slow_dial_rpc_thread(void *arg) {
    slow_dial_arg *a = (slow_dial_arg *)arg;
    uint64_t t0 = test_now_ms();
    char buf[64];
    a->status = channel_who(a->ch, "/cwist.test.Bk/Who", buf, sizeof(buf), NULL);
    a->elapsed_ms = test_now_ms() - t0;
    return NULL;
}

/* #1863 Finding 1: channel_acquire() must release ch->mu across slow connect
 * so concurrent calls on ready subchannels or state queries are not stalled. */
static void test_connect_does_not_hold_channel_mutex(uint16_t port_a) {
    printf("  connect: ch->mu unlocked during slow dial + connect_timeout_ms enforced...\n");
    special_fake silent;
    uint16_t silent_port = start_special_fake(&silent, 0);

    char target[128];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u,127.0.0.1:%u", (unsigned)silent_port,
             (unsigned)port_a);
    cwist_grpc_channel_options opts = {0};
    opts.lb_policy = CWIST_GRPC_LB_PICK_FIRST;
    opts.connect_timeout_ms = 250;
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);

    /* Thread 1 starts an RPC: pick_first dials silent_port first (~250ms), then
     * fails over to port_a. While Thread 1 is dialing silent_port, calling
     * cwist_grpc_channel_get_state() from main must NOT block on ch->mu! */
    slow_dial_arg arg = {.ch = ch, .elapsed_ms = 0, .status = CWIST_GRPC_UNKNOWN};
    pthread_t th;
    assert(pthread_create(&th, NULL, slow_dial_rpc_thread, &arg) == 0);
    while (atomic_load(&silent.accepted) == 0) {
        struct timespec ts = {0, 5 * 1000 * 1000L};
        nanosleep(&ts, NULL);
    }
    uint64_t t0 = test_now_ms();
    cwist_grpc_channel_state st = cwist_grpc_channel_get_state(ch);
    uint64_t lock_ms = test_now_ms() - t0;
    assert(st == CWIST_GRPC_CHANNEL_CONNECTING || st == CWIST_GRPC_CHANNEL_READY);
    assert(lock_ms < 80); /* would have blocked ~250ms if ch->mu were held */

    pthread_join(th, NULL);
    assert(arg.status == CWIST_GRPC_OK);
    assert(arg.elapsed_ms >= 200 && arg.elapsed_ms < 1500);

    cwist_grpc_channel_close(ch);
    stop_special_fake(&silent);
}

/* #1863 Finding 2A: peer_max_streams == 0 and header block overflow must fail
 * promptly with timeout_ms == 0 instead of spinning at 100% CPU forever. */
static void test_local_start_error_no_spin(uint16_t port_a) {
    printf("  retry: local start error (max_streams=0 / header overflow) does not spin...\n");
    special_fake ms0;
    uint16_t ms0_port = start_special_fake(&ms0, 1);

    char target[96];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u", (unsigned)ms0_port);
    cwist_grpc_channel_options opts = {0};
    opts.retry_policy = &RETRY_UNAVAIL;
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);

    uint64_t t0 = test_now_ms();
    uint8_t *resp = NULL;
    size_t resp_len = 0;
    cwist_grpc_status_t status =
        cwist_grpc_channel_unary(ch, "/svc/M", "x", 1, 0, &resp, &resp_len, NULL);
    uint64_t elapsed = test_now_ms() - t0;
    assert(status == CWIST_GRPC_INTERNAL);
    assert(resp == NULL && elapsed < 1000);
    cwist_grpc_channel_close(ch);
    stop_special_fake(&ms0);

    /* Header block overflow (> 4096 bytes) against healthy backend with timeout_ms == 0. */
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u", (unsigned)port_a);
    ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);
    char huge_method[4300];
    huge_method[0] = '/';
    memset(huge_method + 1, 'a', sizeof(huge_method) - 4);
    huge_method[sizeof(huge_method) - 3] = '/';
    huge_method[sizeof(huge_method) - 2] = 'M';
    huge_method[sizeof(huge_method) - 1] = '\0';

    t0 = test_now_ms();
    status = cwist_grpc_channel_unary(ch, huge_method, "x", 1, 0, &resp, &resp_len, NULL);
    elapsed = test_now_ms() - t0;
    assert(status == CWIST_GRPC_INTERNAL);
    assert(resp == NULL && elapsed < 1000);
    cwist_grpc_channel_close(ch);
}

/* #1863 Finding 2B: >64 KiB request rejected early with Trailers-Only
 * UNAUTHENTICATED must propagate UNAUTHENTICATED in 1 attempt (not retry). */
static void test_early_reject_large_request_no_retry(void) {
    printf("  retry: >64 KiB early Trailers-Only UNAUTHENTICATED is not retried...\n");
    special_fake rej;
    uint16_t rej_port = start_special_fake(&rej, 2);

    char target[96];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u", (unsigned)rej_port);
    cwist_grpc_channel_options opts = {0};
    opts.retry_policy = &RETRY_UNAVAIL;
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);

    size_t big_len = 100 * 1024; /* > 65535 initial HTTP/2 flow-control window */
    uint8_t *big_req = cwist_alloc(big_len);
    assert(big_req != NULL);
    memset(big_req, 'A', big_len);

    uint8_t *resp = NULL;
    size_t resp_len = 0;
    char *msg = NULL;
    cwist_grpc_channel_call *cc =
        cwist_grpc_channel_call_start(ch, "/cwist.test.Bk/Auth", big_req, big_len, 0);
    assert(cc != NULL);
    uint32_t attempts = cwist_grpc_channel_call_attempts(cc);
    const char *sm = NULL;
    cwist_grpc_status_t status = cwist_grpc_channel_call_finish(cc, &sm);
    assert(status == CWIST_GRPC_UNAUTHENTICATED);
    assert(sm != NULL && strcmp(sm, "bad token") == 0);
    assert(attempts == 1);
    assert(atomic_load(&rej.accepted) == 1);
    cwist_grpc_channel_call_destroy(cc);
    (void)resp;
    (void)resp_len;
    (void)msg;

    cwist_free(big_req);
    cwist_grpc_channel_close(ch);
    stop_special_fake(&rej);
}

/* #1919: applying round_robin service config while an active RPC is reading
 * on a subchannel that received graceful GOAWAY must NOT recycle/free it. */
static void test_service_config_recycle_inflight_goaway(void) {
    printf("  service config JSON: round_robin does not recycle active GOAWAY subchannel...\n");
    special_fake sf;
    uint16_t port = start_special_fake(&sf, 3);
    char target[96];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u", (unsigned)port);
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, NULL);
    assert(ch != NULL);

    cwist_grpc_channel_call *cc =
        cwist_grpc_channel_call_start(ch, "/cwist.test.Bk/Live", "x", 1, 3000);
    assert(cc != NULL);
    for (int i = 0; i < 400 && !atomic_load(&sf.goaway_sent); i++) {
        struct timespec ts = {0, 5 * 1000 * 1000L};
        nanosleep(&ts, NULL);
    }
    assert(atomic_load(&sf.goaway_sent) == 1);

    /* Apply round_robin while cc is active and sub->client has goaway=1. */
    assert(cwist_grpc_channel_apply_service_config_json(
               ch, "{\"loadBalancingConfig\":[{\"round_robin\":{}}]}") == 0);

    atomic_store(&sf.allow_finish, 1);
    cwist_grpc_message msg;
    assert(cwist_grpc_channel_call_recv(cc, &msg) == 1);
    assert(msg.len == 2 && memcmp(msg.data, "ok", 2) == 0);
    assert(cwist_grpc_channel_call_finish(cc, NULL) == CWIST_GRPC_OK);
    cwist_grpc_channel_call_destroy(cc);
    cwist_grpc_channel_close(ch);
    stop_special_fake(&sf);
}

/* #1919: CWIST_GRPC_STATUS_BIT(>=32) must not shift-UB or wrap into UNAVAILABLE. */
static void test_remote_status_ge_32_no_ub_or_retry(void) {
    printf("  retry: grpc-status >= 32 has no shift UB and does not trigger retry...\n");
    assert(CWIST_GRPC_STATUS_BIT(32) == 0u);
    assert(CWIST_GRPC_STATUS_BIT(46) == 0u);
    assert(CWIST_GRPC_STATUS_BIT(-1) == 0u);
    assert(CWIST_GRPC_STATUS_BIT(CWIST_GRPC_UNAVAILABLE) == (1u << 14));

    special_fake sf;
    uint16_t port = start_special_fake(&sf, 4);
    char target[96];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u", (unsigned)port);
    cwist_grpc_channel_options opts = {0};
    opts.retry_policy = &RETRY_UNAVAIL;
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);

    cwist_grpc_channel_call *cc =
        cwist_grpc_channel_call_start(ch, "/cwist.test.Bk/BadStatus", "x", 1, 2000);
    assert(cc != NULL);
    assert(cwist_grpc_channel_call_attempts(cc) == 1);
    assert(cwist_grpc_channel_call_finish(cc, NULL) == CWIST_GRPC_UNKNOWN);
    cwist_grpc_channel_call_destroy(cc);
    cwist_grpc_channel_close(ch);
    stop_special_fake(&sf);
}

/* #1919: lowering retryThrottling.maxTokens via service config clamps ch->tokens. */
static void test_throttle_lower_max_tokens_clamps(test_backend *a, uint16_t port_a) {
    printf("  service config JSON: lowering retryThrottling.maxTokens clamps tokens...\n");
    char target[96];
    snprintf(target, sizeof(target), "ipv4:127.0.0.1:%u", (unsigned)port_a);
    static const cwist_grpc_retry_policy policy5 = {
        .max_attempts = 5,
        .initial_backoff_ms = 5,
        .max_backoff_ms = 20,
        .backoff_multiplier = 2.0,
        .retryable_status_mask = CWIST_GRPC_STATUS_BIT(CWIST_GRPC_UNAVAILABLE),
    };
    static const cwist_grpc_retry_throttle big_throttle = {
        .max_tokens = 100,
        .token_ratio = 0.1,
    };
    cwist_grpc_channel_options opts = {0};
    opts.retry_policy = &policy5;
    opts.retry_throttle = &big_throttle;
    cwist_grpc_channel *ch = cwist_grpc_channel_connect(target, &opts);
    assert(ch != NULL);

    /* Lower maxTokens from 100 to 3; existing tokens=100 must clamp to 3 so
     * throttling triggers after 2 failed attempts (3 -> 2 -> 1 <= 1.5). */
    assert(cwist_grpc_channel_apply_service_config_json(
               ch, "{\"retryThrottling\":{\"maxTokens\":3,\"tokenRatio\":0.1}}") == 0);
    int before = atomic_load(&a->state.calls);
    char buf[64];
    uint32_t attempts = 0;
    assert(channel_who(ch, "/cwist.test.Bk/Always", buf, sizeof(buf), &attempts) ==
           CWIST_GRPC_UNAVAILABLE);
    assert(attempts == 2);
    assert(atomic_load(&a->state.calls) - before == 2);
    cwist_grpc_channel_close(ch);
}

int main(void) {
    printf("Testing gRPC channel (LB + retry)...\n");

    static test_backend a, b;
    uint16_t port_a = start_backend(&a, 'A');
    uint16_t port_b = start_backend(&b, 'B');

    test_pick_first_basic(port_a, port_b);
    test_pick_first_failover(port_b);
    test_round_robin(port_a, port_b);
    test_retry_on_unavailable(&a, port_a);
    test_non_retryable(port_a);
    test_retry_exhaustion(&a, port_a);
    test_pushback_no_retry(&a, port_a);
    test_pushback_delay(&a, port_a);
    test_throttle(&a, port_a);
    test_deadline_across_attempts(port_a);
#ifdef CWIST_TEST_WRAP
    test_unary_allocation_failure(port_a);
#endif
    test_unary_response_cardinality(port_a);
    test_json_service_config(&a, &b, port_a, port_b);
    test_transparent_retry_goaway(port_b);
    test_graceful_goaway();
    test_target_schemes(port_a);
    test_connect_rejects_invalid_retry_options();
    test_connect_does_not_hold_channel_mutex(port_a);
    test_local_start_error_no_spin(port_a);
    test_early_reject_large_request_no_retry();
    test_service_config_recycle_inflight_goaway();
    test_remote_status_ge_32_no_ub_or_retry();
    test_throttle_lower_max_tokens_clamps(&a, port_a);

    stop_backend(&a);
    stop_backend(&b);
    printf("test_grpc_channel: OK\n");
    return 0;
}
