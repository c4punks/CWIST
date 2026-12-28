#define _POSIX_C_SOURCE 200809L
/* Wire-level gRPC-over-HTTP/2 (h2c) tests: incremental DATA delivery,
 * real trailer frames, grpc-timeout enforcement, cancellation, gzip. */
#include <cwist/sys/app/app.h>
#include <cwist/net/grpc/grpc.h>
#include <cwist/net/http/http2.h>
#include <cwist/net/http/https.h>
#include <cwist/core/mem/alloc.h>
#include <assert.h>
#include <pthread.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <zlib.h>

#ifdef CWIST_TEST_WRAP
void *__real_cwist_alloc(size_t size);

static _Atomic int fail_health_watch_copy;

/* test_deadline_outcome: hold the transport thread between cancelling the
 * call and sending its DEADLINE_EXCEEDED trailers, at the allocation that
 * encodes "deadline exceeded" (17 bytes * 3 + 1), until the handler has
 * closed the stream. */
#define DEADLINE_MESSAGE_ENCODE_SIZE 52
static _Atomic int hold_deadline_trailers;
static pthread_t hold_thread;
static atomic_int ok_handler_closed;

void *__wrap_cwist_alloc(size_t size) {
    if (atomic_load(&fail_health_watch_copy) && size == 64) return NULL;
    if (size == DEADLINE_MESSAGE_ENCODE_SIZE && atomic_load(&hold_deadline_trailers) &&
        pthread_equal(pthread_self(), hold_thread) &&
        atomic_exchange(&hold_deadline_trailers, 0)) {
        for (int i = 0; i < 300 && !atomic_load(&ok_handler_closed); i++) {
            struct timespec ts = {0, 10000000};
            nanosleep(&ts, NULL);
        }
    }
    return __real_cwist_alloc(size);
}
#endif

/* --- tiny HPACK literal encoder (without indexing, no huffman) --- */

static size_t te_int(uint8_t *dst, uint32_t value, uint8_t prefix_bits) {
    uint8_t mask = (uint8_t)((1u << prefix_bits) - 1u);
    if (value < mask) {
        dst[0] |= (uint8_t)value;
        return 1;
    }
    dst[0] |= mask;
    value -= mask;
    size_t i = 1;
    while (value >= 128) {
        dst[i++] = (uint8_t)((value & 0x7f) | 0x80);
        value >>= 7;
    }
    dst[i++] = (uint8_t)value;
    return i;
}

static size_t te_str(uint8_t *dst, const char *s) {
    size_t len = strlen(s);
    dst[0] = 0;
    size_t n = te_int(dst, (uint32_t)len, 7);
    memcpy(dst + n, s, len);
    return n + len;
}

/* Append "literal without indexing, new name". */
static size_t te_header(uint8_t *dst, const char *name, const char *value) {
    dst[0] = 0x00;
    size_t pos = te_int(dst, 0, 4);
    pos += te_str(dst + pos, name);
    pos += te_str(dst + pos, value);
    return pos;
}

/* --- socket helpers --- */

static void fd_write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len) {
        ssize_t n = write(fd, p, len);
        assert(n > 0);
        p += (size_t)n;
        len -= (size_t)n;
    }
}

static void fd_send_frame(int fd, uint8_t type, uint8_t flags, uint32_t stream_id,
                          const void *payload, uint32_t len) {
    uint8_t hdr[9];
    hdr[0] = (uint8_t)((len >> 16) & 0xff);
    hdr[1] = (uint8_t)((len >> 8) & 0xff);
    hdr[2] = (uint8_t)(len & 0xff);
    hdr[3] = type;
    hdr[4] = flags;
    hdr[5] = (uint8_t)((stream_id >> 24) & 0x7f);
    hdr[6] = (uint8_t)((stream_id >> 16) & 0xff);
    hdr[7] = (uint8_t)((stream_id >> 8) & 0xff);
    hdr[8] = (uint8_t)(stream_id & 0xff);
    fd_write_all(fd, hdr, 9);
    if (len) fd_write_all(fd, payload, len);
}

typedef struct {
    uint8_t type;
    uint8_t flags;
    uint32_t stream_id;
    uint32_t len;
    uint8_t payload[65536];
} test_frame;

/* Read one frame; returns 0 on success, -1 on timeout/EOF. */
static int fd_read_frame(int fd, test_frame *f, int timeout_ms) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr <= 0) return -1;
    uint8_t hdr[9];
    size_t got = 0;
    while (got < 9) {
        ssize_t n = read(fd, hdr + got, 9 - got);
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    f->len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
    f->type = hdr[3];
    f->flags = hdr[4];
    f->stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                   ((uint32_t)hdr[7] << 8) | hdr[8];
    assert(f->len <= sizeof(f->payload));
    got = 0;
    while (got < f->len) {
        ssize_t n = read(fd, f->payload + got, f->len - got);
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

static int frame_payload_contains(const test_frame *f, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || f->len < nlen) return 0;
    for (uint32_t i = 0; i + nlen <= f->len; i++)
        if (memcmp(f->payload + i, needle, nlen) == 0) return 1;
    return 0;
}

/* Read until a frame matching type+stream arrives (skipping connection
 * frames); NULL type filter reads anything. */
static int fd_read_stream_frame(int fd, test_frame *f, uint8_t want_type, uint32_t stream_id,
                                int timeout_ms) {
    for (;;) {
        if (fd_read_frame(fd, f, timeout_ms) != 0) return -1;
        if (f->type == 0x06 && !(f->flags & 0x01)) {
            /* answer server PINGs so the connection stays calm */
            fd_send_frame(fd, 0x06, 0x01, 0, f->payload, 8);
            continue;
        }
        if (f->type == want_type && f->stream_id == stream_id) return 0;
        if (f->type == 0x07) return -1; /* GOAWAY */
    }
}

/* --- test app & handlers --- */

typedef struct {
    atomic_int cancelled_seen;
    atomic_int messages_seen;
    int check_metadata;
} live_state;

static void wire_unary(cwist_http_request *req, cwist_http_response *res,
                       const cwist_grpc_message *message, void *user_ctx) {
    (void)req;
    (void)user_ctx;
    cwist_grpc_set_response(res, CWIST_GRPC_OK, NULL, message->data, message->len);
}

static void wire_live(cwist_grpc_stream *stream, void *user_ctx) {
    live_state *st = user_ctx;
    if (st->check_metadata) {
        const char *meta = cwist_grpc_metadata_get(stream->req, "x-meta-echo");
        assert(meta && strcmp(meta, "live-meta") == 0);
        uint8_t bin[8];
        size_t bin_len = 0;
        assert(cwist_grpc_metadata_get_binary(stream->req, "trace-bin", bin, sizeof(bin),
                                              &bin_len) == 0);
        assert(bin_len == 2 && bin[0] == 0xaa && bin[1] == 0xbb);
    }
    cwist_grpc_message msg;
    while (cwist_grpc_stream_recv(stream, &msg) == 1) {
        atomic_fetch_add(&st->messages_seen, 1);
        assert(cwist_grpc_stream_send(stream, msg.data, msg.len) == 0);
    }
    if (cwist_grpc_stream_cancelled(stream)) atomic_store(&st->cancelled_seen, 1);
    cwist_grpc_stream_close(stream, stream->status, stream->status_message);
}

static void wire_block(cwist_grpc_stream *stream, void *user_ctx) {
    live_state *st = user_ctx;
    cwist_grpc_message msg;
    while (cwist_grpc_stream_recv(stream, &msg) == 1);
    if (cwist_grpc_stream_cancelled(stream)) atomic_store(&st->cancelled_seen, 1);
    cwist_grpc_stream_close(stream, stream->status, stream->status_message);
}

static void h2_test_bridge(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    cwist_app *app = user_ctx;
    req->app = app;
    cwist_app_dispatch(app, req, res);
}

typedef struct {
    int fd;
    cwist_app *app;
    cwist_error_t result;
} server_ctx;

static void *h2_test_server(void *arg) {
    server_ctx *ctx = arg;
    cwist_https_connection conn = {.fd = ctx->fd,
                                   .ssl = NULL,
                                   .read_buf = NULL,
                                   .buf_len = 0,
                                   .negotiated_http2 = true,
                                   .negotiated_protocol = CWIST_HTTPS_PROTOCOL_HTTP2,
                                   .http2_sequenced_data = false};
    ctx->result =
        cwist_http2_serve_connection_ex(&conn, ctx->app, h2_test_bridge, cwist_grpc_http2_hooks());
    close(ctx->fd);
    return NULL;
}

/* Start an h2c server on a socketpair; returns the client fd. */
static int start_server(cwist_app *app, server_ctx *ctx, pthread_t *tid) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    ctx->fd = sv[0];
    ctx->app = app;
    ctx->result = make_error(CWIST_ERR_INT16);
    assert(pthread_create(tid, NULL, h2_test_server, ctx) == 0);
    int cfd = sv[1];
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    fd_write_all(cfd, preface, sizeof(preface) - 1);
    fd_send_frame(cfd, 0x04, 0, 0, NULL, 0); /* empty SETTINGS */
    /* drain server SETTINGS / WINDOW_UPDATE / PING up to our SETTINGS ACK */
    test_frame f;
    for (;;) {
        assert(fd_read_frame(cfd, &f, 5000) == 0);
        if (f.type == 0x06 && !(f.flags & 0x01)) fd_send_frame(cfd, 0x06, 0x01, 0, f.payload, 8);
        if (f.type == 0x04 && (f.flags & 0x01)) break; /* SETTINGS ACK */
    }
    return cfd;
}

static void stop_server(int cfd, server_ctx *ctx, pthread_t tid) {
    close(cfd);
    pthread_join(tid, NULL);
    assert(ctx->result.errtype == CWIST_ERR_INT16);
    assert(ctx->result.error.err_i16 == 0);
}

/* Build a request header block; extra headers appended as literal pairs. */
static size_t build_request_block(uint8_t *dst, const char *path, const char *extra[][2],
                                  size_t extra_count) {
    size_t pos = 0;
    dst[pos++] = 0x83; /* :method POST */
    dst[pos++] = 0x86; /* :scheme http */
    pos += te_header(dst + pos, ":path", path);
    pos += te_header(dst + pos, ":authority", "localhost");
    pos += te_header(dst + pos, "content-type", "application/grpc");
    pos += te_header(dst + pos, "te", "trailers");
    for (size_t i = 0; i < extra_count; i++) pos += te_header(dst + pos, extra[i][0], extra[i][1]);
    return pos;
}

static void make_pb_frame(uint8_t *out, size_t *out_len, const char *text, int compressed,
                          const uint8_t *payload, size_t payload_len) {
    (void)text;
    out[0] = compressed ? 1 : 0;
    out[1] = (uint8_t)((payload_len >> 24) & 0xff);
    out[2] = (uint8_t)((payload_len >> 16) & 0xff);
    out[3] = (uint8_t)((payload_len >> 8) & 0xff);
    out[4] = (uint8_t)(payload_len & 0xff);
    memcpy(out + 5, payload, payload_len);
    *out_len = payload_len + 5;
}

/* Extract the single response DATA payload (a gRPC framed message). */
static void decode_echo_payload(const test_frame *data_frame, const uint8_t **msg,
                                uint32_t *msg_len) {
    assert(data_frame->len >= 5);
    uint32_t len = ((uint32_t)data_frame->payload[1] << 24) |
                   ((uint32_t)data_frame->payload[2] << 16) |
                   ((uint32_t)data_frame->payload[3] << 8) | data_frame->payload[4];
    assert((uint32_t)(len + 5) <= data_frame->len);
    *msg = data_frame->payload + 5;
    *msg_len = len;
}

/* --- 1. unary call over the wire: real trailer HEADERS --- */
static void test_unary_trailers(cwist_app *app) {
    printf("  unary response trailers...\n");
    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(app, &ctx, &tid);

    uint8_t block[4096];
    size_t blen = build_request_block(block, "/cwist.test.Wire/Say", NULL, 0);
    fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen); /* HEADERS */

    uint8_t frame[512];
    size_t frame_len;
    const char *payload = "\x0a\x04ping";
    make_pb_frame(frame, &frame_len, NULL, 0, (const uint8_t *)payload, strlen(payload));
    fd_send_frame(cfd, 0x00, 0x01, 1, frame, (uint32_t)frame_len); /* DATA END_STREAM */

    test_frame f;
    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0); /* response HEADERS */
    assert(!(f.flags & 0x01)); /* not END_STREAM */
    assert(frame_payload_contains(&f, "application/grpc"));
    assert(!frame_payload_contains(&f, "grpc-status")); /* status must be in trailers */

    assert(fd_read_stream_frame(cfd, &f, 0x00, 1, 5000) == 0); /* DATA */
    assert(!(f.flags & 0x01));
    const uint8_t *msg;
    uint32_t msg_len;
    decode_echo_payload(&f, &msg, &msg_len);
    assert(msg_len == strlen(payload));
    assert(memcmp(msg, payload, msg_len) == 0);

    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0); /* trailer HEADERS */
    assert(f.flags & 0x01); /* END_STREAM */
    assert(frame_payload_contains(&f, "grpc-status"));
    assert(frame_payload_contains(&f, "0"));

    stop_server(cfd, &ctx, tid);
}

/* --- 2. streaming: split DATA frames delivered incrementally --- */
static void test_streaming_incremental(cwist_app *app, live_state *st) {
    printf("  incremental DATA delivery...\n");
    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(app, &ctx, &tid);

    const char *extra[][2] = {
        {"x-meta-echo", "live-meta"},
        {"trace-bin", "qrs="},        /* base64 of 0xaa 0xbb */
    };
    uint8_t block[4096];
    size_t blen = build_request_block(block, "/cwist.test.Wire/Live", extra, 2);
    fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);

    test_frame f;
    /* Message 1, split across two DATA frames, no END_STREAM yet. */
    const char *p1 = "\x0a\x03one";
    uint8_t frame1[64];
    size_t frame1_len;
    make_pb_frame(frame1, &frame1_len, NULL, 0, (const uint8_t *)p1, strlen(p1));
    fd_send_frame(cfd, 0x00, 0, 1, frame1, 3);               /* split mid-header */
    fd_send_frame(cfd, 0x00, 0, 1, frame1 + 3, (uint32_t)(frame1_len - 3));

    /* Response-Headers are delayed until the first response message
     * (gRFC A6); they precede the echo DATA. */
    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0);
    assert(!(f.flags & 0x01));
    assert(frame_payload_contains(&f, "application/grpc"));
    assert(!frame_payload_contains(&f, "grpc-status"));

    /* The echo must come back before the client half-closes: proof the
     * handler saw the message as it arrived, not from a buffered body. */
    assert(fd_read_stream_frame(cfd, &f, 0x00, 1, 5000) == 0);
    const uint8_t *msg;
    uint32_t msg_len;
    decode_echo_payload(&f, &msg, &msg_len);
    assert(msg_len == strlen(p1) && memcmp(msg, p1, msg_len) == 0);

    /* Message 2 in a single DATA frame. */
    const char *p2 = "\x0a\x03two";
    uint8_t frame2[64];
    size_t frame2_len;
    make_pb_frame(frame2, &frame2_len, NULL, 0, (const uint8_t *)p2, strlen(p2));
    fd_send_frame(cfd, 0x00, 0, 1, frame2, (uint32_t)frame2_len);
    assert(fd_read_stream_frame(cfd, &f, 0x00, 1, 5000) == 0);
    decode_echo_payload(&f, &msg, &msg_len);
    assert(msg_len == strlen(p2) && memcmp(msg, p2, msg_len) == 0);

    /* Half-close; expect trailer HEADERS with grpc-status 0. */
    fd_send_frame(cfd, 0x00, 0x01, 1, NULL, 0);
    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0);
    assert(f.flags & 0x01);
    assert(frame_payload_contains(&f, "grpc-status"));
    assert(frame_payload_contains(&f, "0"));

    stop_server(cfd, &ctx, tid);
    assert(atomic_load(&st->messages_seen) == 2);
    assert(atomic_load(&st->cancelled_seen) == 0);
}

/* --- 3. grpc-timeout -> DEADLINE_EXCEEDED trailers --- */
static void test_deadline(cwist_app *app, live_state *st) {
    printf("  grpc-timeout enforcement...\n");
    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(app, &ctx, &tid);

    const char *extra[][2] = {{"grpc-timeout", "80m"}};
    uint8_t block[4096];
    size_t blen = build_request_block(block, "/cwist.test.Wire/Block", extra, 1);
    fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);

    test_frame f;
    /* No messages are sent; the deadline fires on its own with a
     * Trailers-Only HEADERS frame (END_STREAM, grpc-status 4). */
    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0);
    assert(f.flags & 0x01);
    assert(frame_payload_contains(&f, "grpc-status"));
    assert(frame_payload_contains(&f, "4")); /* DEADLINE_EXCEEDED */

    stop_server(cfd, &ctx, tid);
    /* The transport sends the trailers when the deadline fires; the handler
     * thread sees the cancellation on its own schedule. */
    for (int i = 0; i < 200 && !atomic_load(&st->cancelled_seen); i++) {
        struct timespec ts = {0, 10000000};
        nanosleep(&ts, NULL);
    }
    assert(atomic_load(&st->cancelled_seen) == 1);
}

/* Ends the call a little after the client is done with it, so the transport
 * is already waiting for the call's deadline by then. */
static void wire_late(cwist_grpc_stream *stream, void *user_ctx) {
    (void)user_ctx;
    cwist_grpc_message msg;
    while (cwist_grpc_stream_recv(stream, &msg) == 1);
    struct timespec ts = {0, 40000000};
    nanosleep(&ts, NULL);
    cwist_grpc_stream_close(stream, CWIST_GRPC_OK, NULL);
}

/* --- 3c. a call that ended before its deadline must not take the connection
 * down when that deadline passes: neither other live calls nor later calls on
 * the connection are affected. --- */
static void test_deadline_after_call_end(cwist_app *app, int cancel) {
    printf("  connection outlives the deadline of a %s call...\n",
           cancel ? "cancelled" : "finished");
    static live_state other_st;
    atomic_store(&other_st.cancelled_seen, 0);
    assert(cwist_app_grpc_stream(app, "cwist.test.Wire", "Other", wire_block, &other_st) == 0);
    assert(cwist_app_grpc_stream(app, "cwist.test.Wire", "Late", wire_late, NULL) == 0);
    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(app, &ctx, &tid);

    /* Stream 1 stays open and has no deadline. */
    uint8_t block[4096];
    size_t blen = build_request_block(block, "/cwist.test.Wire/Other", NULL, 0);
    fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);

    const char *extra[][2] = {{"grpc-timeout", "200m"}};
    blen = build_request_block(block, "/cwist.test.Wire/Late", extra, 1);
    fd_send_frame(cfd, 0x01, cancel ? 0x04 : 0x05, 3, block, (uint32_t)blen);
    test_frame f;
    if (cancel) {
        uint8_t rst[4] = {0, 0, 0, 0x08}; /* CANCEL */
        fd_send_frame(cfd, 0x03, 0, 3, rst, 4);
    } else {
        do assert(fd_read_stream_frame(cfd, &f, 0x01, 3, 5000) == 0);
        while (!(f.flags & 0x01)); /* trailers */
    }
    struct timespec ts = {0, 400000000};
    nanosleep(&ts, NULL); /* the deadline of stream 3 passes */

    assert(atomic_load(&other_st.cancelled_seen) == 0);
    blen = build_request_block(block, "/cwist.test.Wire/Say", NULL, 0);
    fd_send_frame(cfd, 0x01, 0x04, 5, block, (uint32_t)blen);
    uint8_t frame[64];
    size_t frame_len;
    const char *payload = "\x0a\x04ping";
    make_pb_frame(frame, &frame_len, NULL, 0, (const uint8_t *)payload, strlen(payload));
    fd_send_frame(cfd, 0x00, 0x01, 5, frame, (uint32_t)frame_len);
    assert(fd_read_stream_frame(cfd, &f, 0x01, 5, 5000) == 0);

    stop_server(cfd, &ctx, tid);
    for (int i = 0; i < 200 && !atomic_load(&other_st.cancelled_seen); i++) {
        struct timespec step = {0, 10000000};
        nanosleep(&step, NULL);
    }
    assert(atomic_load(&other_st.cancelled_seen) == 1);
}

#ifdef CWIST_TEST_WRAP
/* Closes with OK once it sees the cancellation, ignoring stream->status. */
static void wire_close_ok(cwist_grpc_stream *stream, void *user_ctx) {
    (void)user_ctx;
    for (int i = 0; i < 500 && !cwist_grpc_stream_cancelled(stream); i++) {
        struct timespec ts = {0, 10000000};
        nanosleep(&ts, NULL);
    }
    cwist_grpc_stream_close(stream, CWIST_GRPC_OK, NULL);
    atomic_store(&ok_handler_closed, 1);
}

/* --- 3b. the deadline outcome does not depend on which thread ends the
 * call. The transport cancels the call at the deadline and then sends
 * DEADLINE_EXCEEDED trailers; a handler that closes in between must not
 * turn the call into an OK response (two writers for the end of one
 * stream). The transport is held at that point, so the handler always
 * gets there first. --- */
static void test_deadline_outcome(cwist_app *app) {
    printf("  deadline outcome when the handler closes first...\n");
    atomic_store(&ok_handler_closed, 0);
    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(app, &ctx, &tid);
    hold_thread = tid;
    atomic_store(&hold_deadline_trailers, 1);

    const char *extra[][2] = {{"grpc-timeout", "80m"}};
    uint8_t block[4096];
    size_t blen = build_request_block(block, "/cwist.test.Wire/CloseOk", extra, 1);
    fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);

    test_frame f;
    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0);
    assert(f.flags & 0x01); /* Trailers-Only: one HEADERS with END_STREAM */
    assert(frame_payload_contains(&f, "grpc-status"));
    assert(frame_payload_contains(&f, "4")); /* DEADLINE_EXCEEDED */

    stop_server(cfd, &ctx, tid);
    assert(atomic_load(&ok_handler_closed) == 1);
    assert(atomic_load(&hold_deadline_trailers) == 0); /* the hold was hit */
}
#endif

/* --- 4. client RST_STREAM cancels the handler --- */
static void test_cancellation(cwist_app *app, live_state *st) {
    printf("  cancellation propagation...\n");
    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(app, &ctx, &tid);

    uint8_t block[4096];
    size_t blen = build_request_block(block, "/cwist.test.Wire/Block", NULL, 0);
    fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);

    /* The server stays silent until the handler speaks; cancel immediately. */
    uint8_t rst[4] = {0, 0, 0, 0x08}; /* CANCEL */
    fd_send_frame(cfd, 0x03, 0, 1, rst, 4); /* RST_STREAM */

    /* The handler thread must observe cancellation; give it a moment. */
    for (int i = 0; i < 200 && !atomic_load(&st->cancelled_seen); i++) {
        struct timespec ts = {0, 10000000};
        nanosleep(&ts, NULL);
    }
    assert(atomic_load(&st->cancelled_seen) == 1);

    stop_server(cfd, &ctx, tid);
}

/* --- 5. gzip request messages + unsupported encoding --- */
static void test_gzip(cwist_app *app, live_state *st) {
    printf("  gzip compression negotiation...\n");
    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(app, &ctx, &tid);

    const char *extra[][2] = {{"grpc-encoding", "gzip"}};
    uint8_t block[4096];
    size_t blen = build_request_block(block, "/cwist.test.Wire/Live", extra, 1);
    fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);

    const char *p1 = "\x0a\x07zipped!";
    uint8_t zipped[256];
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    assert(deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8,
                        Z_DEFAULT_STRATEGY) == Z_OK);
    zs.next_in = (Bytef *)p1;
    zs.avail_in = (uInt)strlen(p1);
    zs.next_out = zipped;
    zs.avail_out = sizeof(zipped);
    assert(deflate(&zs, Z_FINISH) == Z_STREAM_END);
    size_t zipped_len = sizeof(zipped) - zs.avail_out;
    deflateEnd(&zs);

    /* Split the compressed frame across two DATA frames for good measure. */
    uint8_t zframe[300];
    size_t zframe_len;
    make_pb_frame(zframe, &zframe_len, NULL, 1, zipped, zipped_len);
    fd_send_frame(cfd, 0x00, 0, 1, zframe, 4);
    fd_send_frame(cfd, 0x00, 0x01, 1, zframe + 4, (uint32_t)(zframe_len - 4));

    test_frame f;
    /* Delayed response HEADERS (gRFC A6) precede the echo. */
    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0);
    assert(frame_payload_contains(&f, "grpc-accept-encoding"));

    /* The echo comes back decompressed. */
    assert(fd_read_stream_frame(cfd, &f, 0x00, 1, 5000) == 0);
    const uint8_t *msg;
    uint32_t msg_len;
    decode_echo_payload(&f, &msg, &msg_len);
    assert(msg_len == strlen(p1) && memcmp(msg, p1, msg_len) == 0);

    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0); /* trailers */
    assert(frame_payload_contains(&f, "grpc-status"));
    assert(frame_payload_contains(&f, "0"));

    stop_server(cfd, &ctx, tid);
    assert(atomic_load(&st->messages_seen) == 1);
}

/* --- 6. grpc-accept-encoding: gzip triggers compressed response frames --- */
static void test_response_gzip(cwist_app *app, live_state *st) {
    printf("  server response gzip compression...\n");
    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(app, &ctx, &tid);

    const char *extra[][2] = {{"grpc-accept-encoding", "gzip, identity"}};
    uint8_t block[4096];
    size_t blen = build_request_block(block, "/cwist.test.Wire/Live", extra, 1);
    fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);

    const char *p1 = "\x0a\x0funcompressed-in";
    uint8_t frame1[64];
    size_t frame1_len;
    make_pb_frame(frame1, &frame1_len, NULL, 0, (const uint8_t *)p1, strlen(p1));
    fd_send_frame(cfd, 0x00, 0x01, 1, frame1, (uint32_t)frame1_len);

    test_frame f;
    /* Delayed response HEADERS (gRFC A6) precede the compressed DATA. */
    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0);
    assert(frame_payload_contains(&f, "grpc-encoding"));
    assert(frame_payload_contains(&f, "gzip"));

    /* Response DATA frame must have compressed flag = 1 */
    assert(fd_read_stream_frame(cfd, &f, 0x00, 1, 5000) == 0);
    assert(f.len >= 5);
    assert(f.payload[0] == 1); /* compressed flag */
    uint32_t clen = ((uint32_t)f.payload[1] << 24) | ((uint32_t)f.payload[2] << 16) |
                    ((uint32_t)f.payload[3] << 8) | f.payload[4];
    assert((uint32_t)(clen + 5) <= f.len);

    /* Inflate response payload and check matches p1 */
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    assert(inflateInit2(&zs, 16 + MAX_WBITS) == Z_OK);
    uint8_t inflated[256];
    zs.next_in = (Bytef *)(f.payload + 5);
    zs.avail_in = (uInt)clen;
    zs.next_out = inflated;
    zs.avail_out = sizeof(inflated);
    assert(inflate(&zs, Z_FINISH) == Z_STREAM_END);
    size_t inflated_len = sizeof(inflated) - zs.avail_out;
    inflateEnd(&zs);

    assert(inflated_len == strlen(p1) && memcmp(inflated, p1, inflated_len) == 0);

    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0); /* trailers */
    assert(frame_payload_contains(&f, "grpc-status"));
    assert(frame_payload_contains(&f, "0"));

    stop_server(cfd, &ctx, tid);
    assert(atomic_load(&st->messages_seen) == 1);
}

static void test_unsupported_encoding(cwist_app *app) {
    printf("  unsupported grpc-encoding rejection...\n");
    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(app, &ctx, &tid);

    const char *extra[][2] = {{"grpc-encoding", "snappy"}};
    uint8_t block[4096];
    size_t blen = build_request_block(block, "/cwist.test.Wire/Live", extra, 1);
    fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);

    const char *p1 = "\x0a\x03one";
    uint8_t frame1[64];
    size_t frame1_len;
    make_pb_frame(frame1, &frame1_len, NULL, 0, (const uint8_t *)p1, strlen(p1));
    fd_send_frame(cfd, 0x00, 0x01, 1, frame1, (uint32_t)frame1_len);

    test_frame f;
    /* UNIMPLEMENTED travels as a Trailers-Only response (gRFC A6): one
     * HEADERS frame with END_STREAM instead of headers-then-trailers. */
    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0);
    assert(f.flags & 0x01);
    assert(frame_payload_contains(&f, "grpc-status"));
    assert(frame_payload_contains(&f, "12")); /* UNIMPLEMENTED */

    stop_server(cfd, &ctx, tid);
}

/* Decode the status field of a HealthCheckResponse payload. */
static int decode_health_status(const uint8_t *msg, uint32_t msg_len) {
    cwist_pb_reader r;
    cwist_pb_reader_init(&r, msg, msg_len);
    cwist_pb_field field;
    while (cwist_pb_read_field(&r, &field) > 0)
        if (field.number == 1 && field.wire_type == CWIST_PB_VARINT) return (int)field.varint;
    return -1;
}

/* --- 7. grpc.health.v1.Health/Watch streams status changes live --- */
static void test_health_watch(cwist_app *app) {
    printf("  health Watch streaming...\n");
    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(app, &ctx, &tid);

    uint8_t block[4096];
    size_t blen = build_request_block(block, "/grpc.health.v1.Health/Watch", NULL, 0);
    fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);

    /* HealthCheckRequest { service = "cwist.test.Wire" }, then half-close. */
    cwist_pb_writer pb;
    cwist_pb_writer_init(&pb);
    assert(cwist_pb_write_string_field(&pb, 1, "cwist.test.Wire") == 0);
    uint8_t frame1[256];
    size_t frame1_len;
    make_pb_frame(frame1, &frame1_len, NULL, 0, pb.data, pb.len);
    cwist_pb_writer_free(&pb);
    fd_send_frame(cfd, 0x00, 0x01, 1, frame1, (uint32_t)frame1_len);

    test_frame f;
    /* Delayed response HEADERS (gRFC A6) precede the first status. */
    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0);
    assert(frame_payload_contains(&f, "application/grpc"));
    assert(!frame_payload_contains(&f, "grpc-status"));

    /* The current status must arrive immediately: SERVING. */
    assert(fd_read_stream_frame(cfd, &f, 0x00, 1, 5000) == 0);
    const uint8_t *msg;
    uint32_t msg_len;
    decode_echo_payload(&f, &msg, &msg_len);
    assert(decode_health_status(msg, msg_len) == 1);

    /* The watcher registered itself. */
    int i;
    for (i = 0; i < 200 && cwist_app_grpc_health_watchers(app) != 1; i++) {
        struct timespec ts = {0, 10000000};
        nanosleep(&ts, NULL);
    }
    assert(cwist_app_grpc_health_watchers(app) == 1);

    /* A status change is pushed with no further client message. */
    assert(cwist_app_grpc_health_set_status(app, "cwist.test.Wire", 0) == 0);
    assert(fd_read_stream_frame(cfd, &f, 0x00, 1, 5000) == 0);
    decode_echo_payload(&f, &msg, &msg_len);
    assert(decode_health_status(msg, msg_len) == 2); /* NOT_SERVING */

    /* RST_STREAM cancels the watch; the watcher must be reaped. */
    uint8_t rst[4] = {0, 0, 0, 0x08}; /* CANCEL */
    fd_send_frame(cfd, 0x03, 0, 1, rst, 4);
    for (i = 0; i < 200 && cwist_app_grpc_health_watchers(app) != 0; i++) {
        struct timespec ts = {0, 10000000};
        nanosleep(&ts, NULL);
    }
    assert(cwist_app_grpc_health_watchers(app) == 0);

    assert(cwist_app_grpc_health_set_status(app, "cwist.test.Wire", 1) == 0);
    stop_server(cfd, &ctx, tid);
}

#ifdef CWIST_TEST_WRAP
static void test_health_watch_alloc_failure(cwist_app *app) {
    printf("  health Watch allocation failure...\n");
    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(app, &ctx, &tid);

    uint8_t block[4096];
    size_t blen = build_request_block(block, "/grpc.health.v1.Health/Watch", NULL, 0);
    fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);

    char service[64];
    memset(service, 'x', sizeof(service) - 1);
    service[sizeof(service) - 1] = '\0';
    cwist_pb_writer pb;
    cwist_pb_writer_init(&pb);
    assert(cwist_pb_write_string_field(&pb, 1, service) == 0);
    uint8_t frame[256];
    size_t frame_len;
    make_pb_frame(frame, &frame_len, NULL, 0, pb.data, pb.len);
    cwist_pb_writer_free(&pb);

    atomic_store(&fail_health_watch_copy, 1);
    fd_send_frame(cfd, 0x00, 0x01, 1, frame, (uint32_t)frame_len);

    test_frame f;
    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0);
    atomic_store(&fail_health_watch_copy, 0);
    assert(f.flags & 0x01);
    assert(frame_payload_contains(&f, "grpc-status"));
    assert(frame_payload_contains(&f, "13"));
    assert(cwist_app_grpc_health_watchers(app) == 0);
    stop_server(cfd, &ctx, tid);
}
#endif

static void test_health_watch_missing_request(cwist_app *app) {
    printf("  health Watch missing request...\n");
    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(app, &ctx, &tid);
    uint8_t block[4096];
    size_t blen = build_request_block(block, "/grpc.health.v1.Health/Watch", NULL, 0);
    fd_send_frame(cfd, 0x01, 0x05, 1, block, (uint32_t)blen);
    test_frame f;
    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0);
    assert(f.flags & 0x01);
    assert(frame_payload_contains(&f, "grpc-status"));
    assert(frame_payload_contains(&f, "3"));
    assert(cwist_app_grpc_health_watchers(app) == 0);
    stop_server(cfd, &ctx, tid);
}

/* --- #1503: bounded inbound queue for streaming calls --- */
static atomic_int g_stall_entered;
static atomic_int g_stall_release;

/* Never reads: every client message stays queued. */
static void wire_stall(cwist_grpc_stream *stream, void *user_ctx) {
    (void)user_ctx;
    atomic_store(&g_stall_entered, 1);
    while (!atomic_load(&g_stall_release) && !cwist_grpc_stream_cancelled(stream)) {
        struct timespec ts = {0, 5000000};
        nanosleep(&ts, NULL);
    }
    cwist_grpc_stream_close(stream, stream->status, stream->status_message);
}

/* gzip a run of @p n zero bytes into a fresh gRPC frame (compressed flag set). */
static uint8_t *gzip_zero_frame(size_t n, size_t *frame_len) {
    uint8_t *plain = calloc(1, n);
    uint8_t *zipped = malloc(65536);
    assert(plain && zipped);
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    assert(deflateInit2(&zs, Z_BEST_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8,
                        Z_DEFAULT_STRATEGY) == Z_OK);
    zs.next_in = plain;
    zs.avail_in = (uInt)n;
    zs.next_out = zipped;
    zs.avail_out = 65536;
    assert(deflate(&zs, Z_FINISH) == Z_STREAM_END);
    size_t zlen = 65536 - zs.avail_out;
    deflateEnd(&zs);
    free(plain);
    uint8_t *frame = malloc(zlen + 5);
    assert(frame);
    make_pb_frame(frame, frame_len, NULL, 1, zipped, zlen);
    free(zipped);
    return frame;
}

static void test_stream_queue_bound(cwist_app *app) {
    printf("  streaming queue bound (gzip)...\n");
    atomic_store(&g_stall_entered, 0);
    atomic_store(&g_stall_release, 0);
    assert(cwist_app_grpc_stream(app, "cwist.test.Wire", "Stall", wire_stall, NULL) == 0);
    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(app, &ctx, &tid);

    const char *extra[][2] = {{"grpc-encoding", "gzip"}};
    uint8_t block[4096];
    size_t blen = build_request_block(block, "/cwist.test.Wire/Stall", extra, 1);
    fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);
    for (int i = 0; i < 500 && !atomic_load(&g_stall_entered); i++) {
        struct timespec ts = {0, 10000000};
        nanosleep(&ts, NULL);
    }
    assert(atomic_load(&g_stall_entered));

    /* Each ~6 KB message inflates to 6 MiB. Two fit the 16 MiB default
     * queue, the third does not: the call must fail with
     * RESOURCE_EXHAUSTED instead of queueing without limit. */
    size_t frame_len = 0;
    uint8_t *frame = gzip_zero_frame((size_t)6 * 1024 * 1024, &frame_len);
    assert(frame_len < 16384);
    for (int i = 0; i < 3; i++) fd_send_frame(cfd, 0x00, 0, 1, frame, (uint32_t)frame_len);
    free(frame);

    test_frame f;
    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0);
    assert(f.flags & 0x01);
    assert(frame_payload_contains(&f, "grpc-status"));
    assert(frame_payload_contains(&f, "8")); /* RESOURCE_EXHAUSTED */
    assert(frame_payload_contains(&f, "too large") || frame_payload_contains(&f, "unread"));

    atomic_store(&g_stall_release, 1);
    stop_server(cfd, &ctx, tid);
}

/* Health Watch takes exactly one request; a second one fails the call
 * instead of sitting queued for the life of the watch. */
static void test_health_watch_extra_message(cwist_app *app) {
    printf("  health Watch extra request message...\n");
    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(app, &ctx, &tid);
    uint8_t block[4096];
    size_t blen = build_request_block(block, "/grpc.health.v1.Health/Watch", NULL, 0);
    fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);
    cwist_pb_writer pb;
    cwist_pb_writer_init(&pb);
    assert(cwist_pb_write_string_field(&pb, 1, "cwist.test.Wire") == 0);
    uint8_t frame[256];
    size_t frame_len;
    make_pb_frame(frame, &frame_len, NULL, 0, pb.data, pb.len);
    cwist_pb_writer_free(&pb);
    fd_send_frame(cfd, 0x00, 0, 1, frame, (uint32_t)frame_len); /* no half-close */

    test_frame f;
    assert(fd_read_stream_frame(cfd, &f, 0x00, 1, 5000) == 0); /* first status */
    fd_send_frame(cfd, 0x00, 0, 1, frame, (uint32_t)frame_len);  /* second request */
    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0);
    assert(f.flags & 0x01);
    assert(frame_payload_contains(&f, "grpc-status"));
    assert(frame_payload_contains(&f, "3")); /* INVALID_ARGUMENT */
    assert(frame_payload_contains(&f, "unexpected extra"));
    for (int i = 0; i < 500 && cwist_app_grpc_health_watchers(app) != 0; i++) {
        struct timespec ts = {0, 10000000};
        nanosleep(&ts, NULL);
    }
    assert(cwist_app_grpc_health_watchers(app) == 0);
    stop_server(cfd, &ctx, tid);
}

/* --- 8. unregistering methods with calls still in flight (#602) --- */
typedef struct {
    atomic_int entered;
    atomic_int released;
} hold_state;

static void wire_hold(cwist_grpc_stream *stream, void *user_ctx) {
    hold_state *st = user_ctx;
    atomic_store(&st->entered, 1);
    cwist_grpc_message msg;
    while (cwist_grpc_stream_recv(stream, &msg) == 1);
    cwist_grpc_stream_close(stream, stream->status, stream->status_message);
}

static void hold_release(void *user_ctx) {
    hold_state *st = user_ctx;
    atomic_fetch_add(&st->released, 1);
}

static void wait_for(atomic_int *value, int want) {
    for (int i = 0; i < 500 && atomic_load(value) != want; i++) {
        struct timespec ts = {0, 10000000};
        nanosleep(&ts, NULL);
    }
    assert(atomic_load(value) == want);
}

static void test_unregister_in_flight(cwist_app *app) {
    printf("  unregister with calls in flight...\n");
    static hold_state st;
    atomic_store(&st.entered, 0);
    atomic_store(&st.released, 0);
    assert(cwist_app_grpc_stream(app, "cwist.test.Wire", "Hold", wire_hold, &st) == 0);

    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(app, &ctx, &tid);
    uint8_t block[4096];
    size_t blen = build_request_block(block, "/cwist.test.Wire/Hold", NULL, 0);
    fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen); /* stream 1 stays open */
    wait_for(&st.entered, 1);

    /* The open call pins the method: release waits for it. */
    assert(cwist_app_grpc_unregister(app, "cwist.test.Wire", "Hold", hold_release) == 0);
    assert(atomic_load(&st.released) == 0);

    /* A new call is refused with UNIMPLEMENTED while the old one keeps running. */
    fd_send_frame(cfd, 0x01, 0x04, 3, block, (uint32_t)blen);
    uint8_t frame[64];
    size_t frame_len;
    make_pb_frame(frame, &frame_len, NULL, 0, (const uint8_t *)"x", 1);
    fd_send_frame(cfd, 0x00, 0x01, 3, frame, (uint32_t)frame_len);
    test_frame f;
    assert(fd_read_stream_frame(cfd, &f, 0x01, 3, 5000) == 0);
    assert(f.flags & 0x01);
    assert(frame_payload_contains(&f, "grpc-status"));
    assert(frame_payload_contains(&f, "12"));
    assert(atomic_load(&st.released) == 0);

    /* Ending the old call runs the release callback exactly once. */
    uint8_t rst[4] = {0, 0, 0, 0x08}; /* CANCEL */
    fd_send_frame(cfd, 0x03, 0, 1, rst, 4);
    wait_for(&st.released, 1);

    /* Removing the health service ends an active Watch with UNAVAILABLE. */
    blen = build_request_block(block, "/grpc.health.v1.Health/Watch", NULL, 0);
    fd_send_frame(cfd, 0x01, 0x04, 5, block, (uint32_t)blen);
    cwist_pb_writer pb;
    cwist_pb_writer_init(&pb);
    assert(cwist_pb_write_string_field(&pb, 1, "cwist.test.Wire") == 0);
    uint8_t watch_frame[256];
    size_t watch_frame_len;
    make_pb_frame(watch_frame, &watch_frame_len, NULL, 0, pb.data, pb.len);
    cwist_pb_writer_free(&pb);
    fd_send_frame(cfd, 0x00, 0x01, 5, watch_frame, (uint32_t)watch_frame_len);
    assert(fd_read_stream_frame(cfd, &f, 0x00, 5, 5000) == 0); /* first status */
    for (int i = 0; i < 500 && cwist_app_grpc_health_watchers(app) != 1; i++) {
        struct timespec ts = {0, 10000000};
        nanosleep(&ts, NULL);
    }
    assert(cwist_app_grpc_health_watchers(app) == 1);
    assert(cwist_app_grpc_unregister(app, "grpc.health.v1.Health", "Check", NULL) == 0);
    assert(fd_read_stream_frame(cfd, &f, 0x01, 5, 5000) == 0);
    assert(f.flags & 0x01);
    assert(frame_payload_contains(&f, "14"));
    assert(cwist_app_grpc_health_watchers(app) == -1);
    assert(cwist_app_grpc_health_set_status(app, "cwist.test.Wire", 1) == -1);

    stop_server(cfd, &ctx, tid);
}

/* #1694: an oversized gRPC frame split across multiple DATA frames must not
 * dereference NULL payload on subsequent DATA frames and must emit an error
 * Trailers-Only response. */
static void test_oversized_frame_split_data(cwist_app *app) {
    printf("  oversized frame split across DATA frames...\n");
    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(app, &ctx, &tid);

    uint8_t block[4096];
    size_t blen = build_request_block(block, "/cwist.test.Wire/Live", NULL, 0);
    fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);

    /* Declare a 64 MiB frame (> default 16 MiB max_message_size), then send
     * a second DATA frame with more payload bytes. */
    static const uint8_t huge_hdr[5] = {0, 0x04, 0x00, 0x00, 0x00};
    static const uint8_t follow_up[16] = "0123456789abcdef";
    static const uint8_t ping_data[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    fd_send_frame(cfd, 0x00, 0x00, 1, huge_hdr, sizeof(huge_hdr));
    fd_send_frame(cfd, 0x00, 0x01, 1, follow_up, sizeof(follow_up));
    fd_send_frame(cfd, 0x06, 0x00, 0, ping_data, sizeof(ping_data));

    test_frame f;
    int got_trailers = 0;
    int got_ping_ack = 0;
    while (!got_trailers || !got_ping_ack) {
        assert(fd_read_frame(cfd, &f, 5000) == 0);
        if (f.type == 0x01 && f.stream_id == 1) {
            assert(f.flags & 0x01);
            assert(frame_payload_contains(&f, "grpc-status"));
            got_trailers = 1;
        } else if (f.type == 0x06 && (f.flags & 0x01)) {
            assert(f.len == 8 && memcmp(f.payload, ping_data, 8) == 0);
            got_ping_ack = 1;
        }
    }

    stop_server(cfd, &ctx, tid);
}

/* --- 11. malformed compressed flag & oversized frame status codes (#1863) --- */
static void test_decoder_error_statuses(cwist_app *app) {
    printf("  streaming decoder error status codes (INVALID_ARGUMENT vs RESOURCE_EXHAUSTED)...\n");
    /* 1) compressed flag == 2 without grpc-encoding: gzip must be INVALID_ARGUMENT (3),
     * not UNIMPLEMENTED (12). */
    {
        server_ctx ctx;
        pthread_t tid;
        int cfd = start_server(app, &ctx, &tid);

        uint8_t block[4096];
        size_t blen = build_request_block(block, "/cwist.test.Wire/Live", NULL, 0);
        fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);

        static const uint8_t bad_comp[9] = {2, 0, 0, 0, 4, 't', 'e', 's', 't'};
        fd_send_frame(cfd, 0x00, 0x01, 1, bad_comp, sizeof(bad_comp));

        test_frame f;
        assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0);
        assert(f.flags & 0x01);
        assert(frame_payload_contains(&f, "grpc-status"));
        assert(frame_payload_contains(&f, "3")); /* INVALID_ARGUMENT */

        stop_server(cfd, &ctx, tid);
    }
    /* 2) payload_len > 16 MiB without grpc-encoding: gzip must be RESOURCE_EXHAUSTED (8),
     * not UNIMPLEMENTED (12). */
    {
        server_ctx ctx;
        pthread_t tid;
        int cfd = start_server(app, &ctx, &tid);

        uint8_t block[4096];
        size_t blen = build_request_block(block, "/cwist.test.Wire/Live", NULL, 0);
        fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);

        static const uint8_t huge_hdr[5] = {0, 0x01, 0x00, 0x00, 0x01}; /* 16 MiB + 1 */
        fd_send_frame(cfd, 0x00, 0x01, 1, huge_hdr, sizeof(huge_hdr));

        test_frame f;
        assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0);
        assert(f.flags & 0x01);
        assert(frame_payload_contains(&f, "grpc-status"));
        assert(frame_payload_contains(&f, "8")); /* RESOURCE_EXHAUSTED */

        stop_server(cfd, &ctx, tid);
    }
}

/* #2004: truncated gRPC message frames at END_STREAM must fail with
 * INVALID_ARGUMENT rather than reporting clean EOF. */
static void test_truncated_frame_end_stream(cwist_app *app) {
    printf("  truncated frame at END_STREAM...\n");
    /* 1) Partial header (3 bytes) with END_STREAM. */
    {
        server_ctx ctx;
        pthread_t tid;
        int cfd = start_server(app, &ctx, &tid);

        uint8_t block[4096];
        size_t blen = build_request_block(block, "/cwist.test.Wire/Live", NULL, 0);
        fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);

        static const uint8_t partial_hdr[3] = {0, 0, 0};
        fd_send_frame(cfd, 0x00, 0x01, 1, partial_hdr, sizeof(partial_hdr));

        test_frame f;
        assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0);
        assert(f.flags & 0x01);
        assert(frame_payload_contains(&f, "grpc-status"));
        assert(frame_payload_contains(&f, "3")); /* INVALID_ARGUMENT */
        assert(frame_payload_contains(&f, "truncated"));

        stop_server(cfd, &ctx, tid);
    }
    /* 2) Full header declaring 100 payload bytes, only 50 sent with END_STREAM. */
    {
        server_ctx ctx;
        pthread_t tid;
        int cfd = start_server(app, &ctx, &tid);

        uint8_t block[4096];
        size_t blen = build_request_block(block, "/cwist.test.Wire/Live", NULL, 0);
        fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);

        uint8_t partial_msg[55];
        memset(partial_msg, 'p', sizeof(partial_msg));
        partial_msg[0] = 0;
        partial_msg[1] = 0;
        partial_msg[2] = 0;
        partial_msg[3] = 0;
        partial_msg[4] = 100;
        fd_send_frame(cfd, 0x00, 0x01, 1, partial_msg, sizeof(partial_msg));

        test_frame f;
        assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 5000) == 0);
        assert(f.flags & 0x01);
        assert(frame_payload_contains(&f, "grpc-status"));
        assert(frame_payload_contains(&f, "3")); /* INVALID_ARGUMENT */
        assert(frame_payload_contains(&f, "truncated"));

        stop_server(cfd, &ctx, tid);
    }
}

/* #1919: cwist_grpc_routes_destroy() must set reg->shutdown and wake active
 * Health/Watch waiters promptly, matching cwist_app_grpc_unregister(). */
static void test_health_watch_routes_destroy(void) {
    printf("  health Watch wakes promptly on cwist_grpc_routes_destroy()...\n");
    cwist_app *tmp = cwist_app_create();
    assert(tmp != NULL);
    assert(cwist_app_grpc_health(tmp) == 0);
    assert(cwist_app_grpc_health_set_status(tmp, "cwist.test.Destroy", 1) == 0);

    server_ctx ctx;
    pthread_t tid;
    int cfd = start_server(tmp, &ctx, &tid);
    const char *extra[][2] = {{"grpc-timeout", "10S"}};
    uint8_t block[4096];
    size_t blen = build_request_block(block, "/grpc.health.v1.Health/Watch", extra, 1);
    fd_send_frame(cfd, 0x01, 0x04, 1, block, (uint32_t)blen);

    cwist_pb_writer pb;
    cwist_pb_writer_init(&pb);
    assert(cwist_pb_write_string_field(&pb, 1, "cwist.test.Destroy") == 0);
    uint8_t frame[256];
    size_t frame_len;
    make_pb_frame(frame, &frame_len, NULL, 0, pb.data, pb.len);
    cwist_pb_writer_free(&pb);
    fd_send_frame(cfd, 0x00, 0x01, 1, frame, (uint32_t)frame_len);

    test_frame f;
    assert(fd_read_stream_frame(cfd, &f, 0x00, 1, 5000) == 0); /* initial SERVING */
    for (int i = 0; i < 500 && cwist_app_grpc_health_watchers(tmp) != 1; i++) {
        struct timespec ts = {0, 5000000L};
        nanosleep(&ts, NULL);
    }
    assert(cwist_app_grpc_health_watchers(tmp) == 1);

    cwist_grpc_routes_destroy(tmp);
    assert(fd_read_stream_frame(cfd, &f, 0x01, 1, 2000) == 0);
    assert(f.flags & 0x01);
    assert(frame_payload_contains(&f, "grpc-status"));
    assert(frame_payload_contains(&f, "14")); /* UNAVAILABLE */

    stop_server(cfd, &ctx, tid);
    cwist_app_destroy(tmp);
}

int main(void) {
    printf("Testing gRPC HTTP/2 streaming...\n");

    cwist_app *app = cwist_app_create();
    assert(app != NULL);

    static live_state live_st, deadline_st, cancel_st, gzip_st;
    atomic_store(&live_st.cancelled_seen, 0);
    atomic_store(&live_st.messages_seen, 0);
    live_st.check_metadata = 1;
    atomic_store(&deadline_st.cancelled_seen, 0);
    atomic_store(&deadline_st.messages_seen, 0);
    deadline_st.check_metadata = 0;
    atomic_store(&cancel_st.cancelled_seen, 0);
    atomic_store(&cancel_st.messages_seen, 0);
    cancel_st.check_metadata = 0;
    atomic_store(&gzip_st.cancelled_seen, 0);
    atomic_store(&gzip_st.messages_seen, 0);
    gzip_st.check_metadata = 0;

    assert(cwist_app_grpc_unary(app, "cwist.test.Wire", "Say", wire_unary, NULL) == 0);
    assert(cwist_app_grpc_stream(app, "cwist.test.Wire", "Live", wire_live, &live_st) == 0);
    assert(cwist_app_grpc_stream(app, "cwist.test.Wire", "Block", wire_block, &deadline_st) == 0);
    assert(cwist_app_grpc_health(app) == 0);
    assert(cwist_app_grpc_health_set_status(app, "cwist.test.Wire", 1) == 0);

    test_unary_trailers(app);
    test_streaming_incremental(app, &live_st);
    test_deadline(app, &deadline_st);
    test_deadline_after_call_end(app, 0);
    test_deadline_after_call_end(app, 1);
#ifdef CWIST_TEST_WRAP
    assert(cwist_app_grpc_stream(app, "cwist.test.Wire", "CloseOk", wire_close_ok, NULL) == 0);
    test_deadline_outcome(app);
#endif
    test_health_watch(app);
#ifdef CWIST_TEST_WRAP
    test_health_watch_alloc_failure(app);
#endif
    test_health_watch_missing_request(app);

    /* Cancellation uses the Block handler; swap in the cancel flag state. */
    assert(cwist_app_grpc_stream(app, "cwist.test.Wire", "Block", wire_block, &cancel_st) == 0);
    test_cancellation(app, &cancel_st);

    assert(cwist_app_grpc_stream(app, "cwist.test.Wire", "Live", wire_live, &gzip_st) == 0);
    gzip_st.check_metadata = 0;
    test_gzip(app, &gzip_st);
    atomic_store(&gzip_st.messages_seen, 0);
    test_response_gzip(app, &gzip_st);
    test_unsupported_encoding(app);
    test_oversized_frame_split_data(app);
    test_decoder_error_statuses(app);
    test_truncated_frame_end_stream(app);
    test_stream_queue_bound(app);
    test_health_watch_extra_message(app);
    test_unregister_in_flight(app);
    test_health_watch_routes_destroy();

    cwist_app_destroy(app);
    printf("test_grpc_stream: OK\n");
    return 0;
}
