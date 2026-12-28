#define _POSIX_C_SOURCE 200809L
#include <cwist/net/grpc/grpc_client.h>
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    int fd;
    int over_limit;
    int push;
    int compressed;
} server_ctx;

static void read_all(int fd, void *buf, size_t len) {
    unsigned char *p = buf;
    while (len) {
        ssize_t n = recv(fd, p, len, 0);
        assert(n > 0);
        p += n;
        len -= (size_t)n;
    }
}

static void write_all(int fd, const void *buf, size_t len) {
    const unsigned char *p = buf;
    while (len) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0) {
            /* The rejecting cases expect the client to close the connection
             * while this fake server is still writing; under load it often
             * does so before the last frames go out.  run_case() checks the
             * client's verdict, so a closed peer just ends the write. */
            assert(n < 0 && (errno == EPIPE || errno == ECONNRESET));
            return;
        }
        p += n;
        len -= (size_t)n;
    }
}

static void send_frame(int fd, int type, int flags, uint32_t stream, const void *payload,
                       uint32_t len) {
    unsigned char h[9] = {
        (unsigned char)(len >> 16),    (unsigned char)(len >> 8),    (unsigned char)len,
        (unsigned char)type,           (unsigned char)flags,         (unsigned char)(stream >> 24),
        (unsigned char)(stream >> 16), (unsigned char)(stream >> 8), (unsigned char)stream};
    write_all(fd, h, sizeof(h));
    if (len) write_all(fd, payload, len);
}

static void read_frame(int fd, int *type, uint32_t *stream) {
    unsigned char h[9];
    read_all(fd, h, sizeof(h));
    uint32_t len = ((uint32_t)h[0] << 16) | ((uint32_t)h[1] << 8) | h[2];
    *type = h[3];
    *stream =
        ((uint32_t)(h[5] & 0x7f) << 24) | ((uint32_t)h[6] << 16) | ((uint32_t)h[7] << 8) | h[8];
    unsigned char buf[4096];
    while (len) {
        size_t take = len > sizeof(buf) ? sizeof(buf) : len;
        read_all(fd, buf, take);
        len -= (uint32_t)take;
    }
}

static void *serve(void *arg) {
    server_ctx *ctx = arg;
    int fd = accept(ctx->fd, NULL, NULL);
    assert(fd >= 0);
    char preface[24];
    read_all(fd, preface, sizeof(preface));
    int type;
    uint32_t stream;
    do {
        read_frame(fd, &type, &stream);
    } while (type != 4);
    static const unsigned char no_streams[] = {0, 3, 0, 0, 0, 0};
    if (ctx->over_limit == -2)
        send_frame(fd, 4, 0, 0, no_streams, sizeof(no_streams));
    else
        send_frame(fd, 4, 0, ctx->over_limit == -1 ? 1 : 0, NULL, 0);
    send_frame(fd, 4, 1, 0, NULL, 0);
    if (ctx->over_limit == -1) {
        close(fd);
        close(ctx->fd);
        free(ctx);
        return NULL;
    }
    for (;;) {
        read_frame(fd, &type, &stream);
        if (type == 0) break;
        if (type == 7) {
            close(fd);
            close(ctx->fd);
            free(ctx);
            return NULL;
        }
    }

    static const unsigned char status_ok[] = {0x88};
    if (ctx->push == 1) {
        static const unsigned char other_stream_headers[] = {0x40, 1, 'x', 1, 'y'};
        send_frame(fd, 1, 4, 2, other_stream_headers, sizeof(other_stream_headers));
    } else if (ctx->push == 2) {
        static const unsigned char push_promise[] = {0, 0, 0, 4};
        send_frame(fd, 5, 4, stream, push_promise, sizeof(push_promise));
    } else if (ctx->push == 3) {
        send_frame(fd, 4, 0, stream, NULL, 0);
    } else if (ctx->push == 4) {
        static const unsigned char ping[8] = {0};
        send_frame(fd, 6, 0, stream, ping, sizeof(ping));
    } else if (ctx->push == 5) {
        static const unsigned char ping[1] = {0};
        send_frame(fd, 6, 0, 0, ping, sizeof(ping));
    } else if (ctx->push == 6) {
        static const unsigned char goaway[8] = {0};
        send_frame(fd, 7, 0, stream, goaway, sizeof(goaway));
    } else if (ctx->push == 7) {
        send_frame(fd, 3, 0, stream, NULL, 0);
    } else if (ctx->push == 8) {
        static const unsigned char rst[4] = {0, 0, 0, 0};
        send_frame(fd, 3, 0, stream + 2, rst, sizeof(rst));
    } else if (ctx->push == 9) {
        static const unsigned char extra_data[1] = {'z'};
        send_frame(fd, 0, 0, stream + 2, extra_data, sizeof(extra_data));
    } else if (ctx->push == 10) {
        static const unsigned char bad_hpack[1] = {0x80}; /* indexed header field, index 0 */
        send_frame(fd, 1, 4, stream, bad_hpack, sizeof(bad_hpack));
    }
    if (ctx->over_limit > 0) {
        send_frame(fd, 1, 0, stream, status_ok, sizeof(status_ok));
        unsigned char zeros[4096] = {0};
        for (int i = 0; i < 16; i++) send_frame(fd, 9, 0, stream, zeros, sizeof(zeros));
        send_frame(fd, 9, 4, stream, zeros, 1);
    } else {
        send_frame(fd, 1, 0, stream, NULL, 0);
        send_frame(fd, 9, 4, stream, status_ok, sizeof(status_ok));
        unsigned char data[] = {0, 0, 0, 0, 1, 'x'};
        if (ctx->compressed) data[0] = 1;
        send_frame(fd, 0, 1, stream, data, sizeof(data));
    }
    struct timespec delay = {0, 100000000L};
    nanosleep(&delay, NULL);
    close(fd);
    close(ctx->fd);
    free(ctx);
    return NULL;
}

static uint16_t start_server(int over_limit, int push, int compressed, pthread_t *tid) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(fd, 1) == 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    server_ctx *ctx = malloc(sizeof(*ctx));
    assert(ctx != NULL);
    ctx->fd = fd;
    ctx->over_limit = over_limit;
    ctx->push = push;
    ctx->compressed = compressed;
    assert(pthread_create(tid, NULL, serve, ctx) == 0);
    return ntohs(addr.sin_port);
}

static void run_case(int over_limit, int push, int compressed) {
    pthread_t tid;
    uint16_t port = start_server(over_limit, push, compressed, &tid);
    cwist_grpc_client *client = cwist_grpc_client_connect("127.0.0.1", port, NULL);
    assert(client != NULL);
    cwist_grpc_call *call = cwist_grpc_call_start(client, "/test.Test/Call", NULL, 0, 2000);
    assert(call != NULL);
    cwist_grpc_message msg;
    int rc = cwist_grpc_call_recv(call, &msg);
    if (over_limit || push || compressed) {
        assert(rc != 1);
        if (push) assert(cwist_grpc_client_dead(client));
        if (compressed) {
            const char *status_message = NULL;
            assert(cwist_grpc_call_finish(call, &status_message) == CWIST_GRPC_INTERNAL);
        }
    } else {
        assert(rc == 1 && msg.len == 1 && msg.data[0] == 'x');
    }
    cwist_grpc_call_destroy(call);
    cwist_grpc_client_close(client);
    pthread_join(tid, NULL);
}

static void run_initial_settings_case(void) {
    pthread_t tid;
    uint16_t port = start_server(-1, 0, 0, &tid);
    cwist_grpc_client *client = cwist_grpc_client_connect("127.0.0.1", port, NULL);
    assert(client == NULL);
    if (client) cwist_grpc_client_close(client);
    pthread_join(tid, NULL);
}

static void run_max_streams_zero_case(void) {
    pthread_t tid;
    uint16_t port = start_server(-2, 0, 0, &tid);
    cwist_grpc_client *client = cwist_grpc_client_connect("127.0.0.1", port, NULL);
    assert(client != NULL);
    cwist_grpc_call *call = cwist_grpc_call_start(client, "/test.Test/Call", NULL, 0, 2000);
    assert(call == NULL);
    if (call) cwist_grpc_call_destroy(call);
    cwist_grpc_client_close(client);
    pthread_join(tid, NULL);
}

/* --- #1919 regression tests --- */

static size_t enc_hpack_str(unsigned char *dst, const char *s, size_t len) {
    size_t pos = 0;
    if (len < 127) {
        dst[pos++] = (unsigned char)len;
    } else {
        dst[pos++] = 127;
        size_t rem = len - 127;
        while (rem >= 128) {
            dst[pos++] = (unsigned char)((rem & 0x7f) | 0x80);
            rem >>= 7;
        }
        dst[pos++] = (unsigned char)rem;
    }
    memcpy(dst + pos, s, len);
    return pos + len;
}

typedef struct {
    int fd;
    int mode; /* 0 = hpack oversize evict, 1 = hpack cap evict, 2 = pollhup,
               * 3 = inbound queue cap, 4 = goaway len, 5 = concurrent cancel,
               * 6 = non-200 with grpc-status, 7 = non-200 without grpc-status,
               * 8 = malformed DATA sends RST_STREAM(PROTOCOL_ERROR) */
    int goaway_len;
    unsigned char goaway_payload[8];
    int saw_rst;
    uint32_t rst_code;
} r10_server_ctx;

static void *r10_serve(void *arg) {
    r10_server_ctx *ctx = arg;
    int fd = accept(ctx->fd, NULL, NULL);
    assert(fd >= 0);
    char preface[24];
    read_all(fd, preface, sizeof(preface));
    int type;
    uint32_t stream;
    do {
        read_frame(fd, &type, &stream);
    } while (type != 4);
    send_frame(fd, 4, 0, 0, NULL, 0);
    send_frame(fd, 4, 1, 0, NULL, 0);

    if (ctx->mode == 4) {
        /* Read SETTINGS ACK, then wait for client GOAWAY on close. */
        for (;;) {
            unsigned char h[9];
            ssize_t n = recv(fd, h, sizeof(h), MSG_WAITALL);
            if (n <= 0) break;
            uint32_t len = ((uint32_t)h[0] << 16) | ((uint32_t)h[1] << 8) | h[2];
            int ftype = h[3];
            unsigned char p[64];
            assert(len <= sizeof(p));
            if (len) read_all(fd, p, len);
            if (ftype == 7) {
                ctx->goaway_len = (int)len;
                if (len == 8) memcpy(ctx->goaway_payload, p, 8);
                break;
            }
        }
        close(fd);
        close(ctx->fd);
        return NULL;
    }

    for (;;) {
        read_frame(fd, &type, &stream);
        if (type == 0) break;
    }

    if (ctx->mode == 0 || ctx->mode == 1) {
        unsigned char hdr[8192];
        size_t pos = 0;
        hdr[pos++] = 0x88; /* :status: 200 */
        /* Insert "grpc-message": "seed" at dynamic index 62. */
        hdr[pos++] = 0x40;
        pos += enc_hpack_str(hdr + pos, "grpc-message", 12);
        pos += enc_hpack_str(hdr + pos, "seed", 4);
        if (ctx->mode == 0) {
            /* Literal incremental indexing referencing name_index=62 (0x40|62=0x7e)
             * with a 4100-byte value (> 4096 cap) that evicts index 62 before cb(). */
            hdr[pos++] = 0x7e;
            char big[4100];
            memset(big, 'a', sizeof(big));
            pos += enc_hpack_str(hdr + pos, big, sizeof(big));
        } else {
            /* Insert 3000-byte x-pad at index 62, pushing grpc-message to index 63. */
            hdr[pos++] = 0x40;
            pos += enc_hpack_str(hdr + pos, "x-pad", 5);
            char pad[3000];
            memset(pad, 'p', sizeof(pad));
            pos += enc_hpack_str(hdr + pos, pad, sizeof(pad));
            /* Literal incremental indexing with name_index=63 (0x7f, 0x00) and
             * 2000-byte value: fits table cap (<=4096) but evicts index 63! */
            hdr[pos++] = 0x7f;
            hdr[pos++] = 0x00;
            char val[2000];
            memset(val, 'b', sizeof(val));
            pos += enc_hpack_str(hdr + pos, val, sizeof(val));
        }
        /* grpc-status: 0 (END_STREAM | END_HEADERS) */
        hdr[pos++] = 0x00;
        pos += enc_hpack_str(hdr + pos, "grpc-status", 11);
        pos += enc_hpack_str(hdr + pos, "0", 1);
        send_frame(fd, 1, 5, stream, hdr, (uint32_t)pos);
    } else if (ctx->mode == 2) {
        /* Delay briefly so client blocks in poll(), then send full response
         * and immediately close TCP so Linux poll() delivers POLLIN | POLLHUP. */
        struct timespec delay = {0, 20000000L};
        nanosleep(&delay, NULL);
        static const unsigned char status_ok[] = {0x88};
        send_frame(fd, 1, 4, stream, status_ok, sizeof(status_ok));
        static const unsigned char data[] = {0, 0, 0, 0, 2, 'o', 'k'};
        send_frame(fd, 0, 0, stream, data, sizeof(data));
        unsigned char trl[64];
        size_t tpos = 0;
        trl[tpos++] = 0x00;
        tpos += enc_hpack_str(trl + tpos, "grpc-status", 11);
        tpos += enc_hpack_str(trl + tpos, "0", 1);
        send_frame(fd, 1, 5, stream, trl, (uint32_t)tpos);
        shutdown(fd, SHUT_WR);
        close(fd);
        close(ctx->fd);
        return NULL;
    } else if (ctx->mode == 3) {
        /* Blast > 4096 empty 5-byte gRPC messages in two DATA frames. */
        static const unsigned char status_ok[] = {0x88};
        send_frame(fd, 1, 4, stream, status_ok, sizeof(status_ok));
        unsigned char empty_msgs[2100 * 5];
        memset(empty_msgs, 0, sizeof(empty_msgs));
        send_frame(fd, 0, 0, stream, empty_msgs, sizeof(empty_msgs));
        send_frame(fd, 0, 0, stream, empty_msgs, sizeof(empty_msgs));
        for (;;) {
            unsigned char h[9];
            ssize_t n = recv(fd, h, sizeof(h), MSG_WAITALL);
            if (n <= 0) break;
            uint32_t len = ((uint32_t)h[0] << 16) | ((uint32_t)h[1] << 8) | h[2];
            int ftype = h[3];
            unsigned char p[64];
            if (len && len <= sizeof(p)) read_all(fd, p, len);
            if (ftype == 3) {
                ctx->saw_rst = 1;
                break;
            }
        }
    } else if (ctx->mode == 5) {
        /* Never send DATA; wait for client RST_STREAM from concurrent cancel. */
        for (;;) {
            unsigned char h[9];
            ssize_t n = recv(fd, h, sizeof(h), MSG_WAITALL);
            if (n <= 0) break;
            uint32_t len = ((uint32_t)h[0] << 16) | ((uint32_t)h[1] << 8) | h[2];
            int ftype = h[3];
            unsigned char p[64];
            if (len && len <= sizeof(p)) read_all(fd, p, len);
            if (ftype == 3) {
                ctx->saw_rst = 1;
                break;
            }
        }
    } else if (ctx->mode == 6) {
        /* Trailers-Only HTTP 401 with grpc-status 16 (UNAUTHENTICATED). */
        unsigned char hdr[256];
        size_t pos = 0;
        hdr[pos++] = 0x00;
        pos += enc_hpack_str(hdr + pos, ":status", 7);
        pos += enc_hpack_str(hdr + pos, "401", 3);
        hdr[pos++] = 0x00;
        pos += enc_hpack_str(hdr + pos, "grpc-status", 11);
        pos += enc_hpack_str(hdr + pos, "16", 2);
        hdr[pos++] = 0x00;
        pos += enc_hpack_str(hdr + pos, "grpc-message", 12);
        pos += enc_hpack_str(hdr + pos, "bad token", 9);
        send_frame(fd, 1, 5, stream, hdr, (uint32_t)pos);
    } else if (ctx->mode == 7) {
        /* HTTP 503 with no grpc-status trailer. */
        unsigned char hdr[128];
        size_t pos = 0;
        hdr[pos++] = 0x00;
        pos += enc_hpack_str(hdr + pos, ":status", 7);
        pos += enc_hpack_str(hdr + pos, "503", 3);
        send_frame(fd, 1, 5, stream, hdr, (uint32_t)pos);
    } else if (ctx->mode == 8) {
        /* Send 200 HEADERS + malformed DATA (compressed flag=1); expect RST_STREAM(PROTOCOL_ERROR). */
        static const unsigned char status_ok[] = {0x88};
        send_frame(fd, 1, 4, stream, status_ok, sizeof(status_ok));
        static const unsigned char bad_data[] = {1, 0, 0, 0, 1, 'x'};
        send_frame(fd, 0, 0, stream, bad_data, sizeof(bad_data));
        for (;;) {
            unsigned char h[9];
            ssize_t n = recv(fd, h, sizeof(h), MSG_WAITALL);
            if (n <= 0) break;
            uint32_t len = ((uint32_t)h[0] << 16) | ((uint32_t)h[1] << 8) | h[2];
            int ftype = h[3];
            unsigned char p[64];
            if (len && len <= sizeof(p)) read_all(fd, p, len);
            if (ftype == 3) {
                ctx->saw_rst = 1;
                if (len == 4) {
                    ctx->rst_code = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                                    ((uint32_t)p[2] << 8) | p[3];
                }
                break;
            }
        }
    }

    struct timespec delay = {0, 100000000L};
    nanosleep(&delay, NULL);
    close(fd);
    close(ctx->fd);
    return NULL;
}

static uint16_t start_r10_server(r10_server_ctx *ctx, int mode, pthread_t *tid) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->mode = mode;
    ctx->goaway_len = -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(fd, 1) == 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    ctx->fd = fd;
    assert(pthread_create(tid, NULL, r10_serve, ctx) == 0);
    return ntohs(addr.sin_port);
}

static void *delayed_cancel_thread(void *arg) {
    cwist_grpc_call *call = arg;
    struct timespec delay = {0, 30000000L};
    nanosleep(&delay, NULL);
    cwist_grpc_call_cancel(call);
    return NULL;
}

static void run_r10_regressions(void) {
    /* 1. HPACK dynamic-table incremental indexing eviction UAF (both paths). */
    for (int mode = 0; mode <= 1; mode++) {
        r10_server_ctx ctx;
        pthread_t tid;
        uint16_t port = start_r10_server(&ctx, mode, &tid);
        cwist_grpc_client *client = cwist_grpc_client_connect("127.0.0.1", port, NULL);
        assert(client != NULL);
        cwist_grpc_call *call = cwist_grpc_call_start(client, "/test.Test/Hpack", NULL, 0, 2000);
        assert(call != NULL);
        const char *status_msg = NULL;
        assert(cwist_grpc_call_finish(call, &status_msg) == CWIST_GRPC_OK);
        assert(status_msg != NULL);
        assert(strlen(status_msg) == (size_t)(mode == 0 ? 4100 : 2000));
        assert(status_msg[0] == (mode == 0 ? 'a' : 'b'));
        cwist_grpc_call_destroy(call);
        cwist_grpc_client_close(client);
        pthread_join(tid, NULL);
    }

    /* 2. POLLHUP with unread buffered response data must drain cleanly. */
    {
        r10_server_ctx ctx;
        pthread_t tid;
        uint16_t port = start_r10_server(&ctx, 2, &tid);
        cwist_grpc_client *client = cwist_grpc_client_connect("127.0.0.1", port, NULL);
        assert(client != NULL);
        cwist_grpc_call *call = cwist_grpc_call_start(client, "/test.Test/Pollhup", NULL, 0, 2000);
        assert(call != NULL);
        cwist_grpc_message msg;
        assert(cwist_grpc_call_recv(call, &msg) == 1);
        assert(msg.len == 2 && memcmp(msg.data, "ok", 2) == 0);
        assert(cwist_grpc_call_recv(call, &msg) == 0);
        assert(cwist_grpc_call_finish(call, NULL) == CWIST_GRPC_OK);
        cwist_grpc_call_destroy(call);
        cwist_grpc_client_close(client);
        pthread_join(tid, NULL);
    }

    /* 3. Unbounded inbound queue cap during cwist_grpc_call_finish(). */
    {
        r10_server_ctx ctx;
        pthread_t tid;
        uint16_t port = start_r10_server(&ctx, 3, &tid);
        cwist_grpc_client *client = cwist_grpc_client_connect("127.0.0.1", port, NULL);
        assert(client != NULL);
        cwist_grpc_call *call = cwist_grpc_call_start(client, "/test.Test/Queue", NULL, 0, 2000);
        assert(call != NULL);
        const char *status_msg = NULL;
        assert(cwist_grpc_call_finish(call, &status_msg) == CWIST_GRPC_RESOURCE_EXHAUSTED);
        cwist_grpc_call_destroy(call);
        cwist_grpc_client_close(client);
        pthread_join(tid, NULL);
        assert(ctx.saw_rst == 1);
    }

    /* 4. Client close sends valid 8-byte GOAWAY payload (RFC 9113 section 6.8). */
    {
        r10_server_ctx ctx;
        pthread_t tid;
        uint16_t port = start_r10_server(&ctx, 4, &tid);
        cwist_grpc_client *client = cwist_grpc_client_connect("127.0.0.1", port, NULL);
        assert(client != NULL);
        cwist_grpc_client_close(client);
        pthread_join(tid, NULL);
        assert(ctx.goaway_len == 8);
        unsigned char zeros[8] = {0};
        assert(memcmp(ctx.goaway_payload, zeros, 8) == 0);
    }

    /* 5. Concurrent cwist_grpc_call_cancel() wakes blocked recv() safely. */
    {
        r10_server_ctx ctx;
        pthread_t tid, cancel_tid;
        uint16_t port = start_r10_server(&ctx, 5, &tid);
        cwist_grpc_client *client = cwist_grpc_client_connect("127.0.0.1", port, NULL);
        assert(client != NULL);
        cwist_grpc_call *call = cwist_grpc_call_start(client, "/test.Test/Cancel", NULL, 0, 5000);
        assert(call != NULL);
        assert(pthread_create(&cancel_tid, NULL, delayed_cancel_thread, call) == 0);
        cwist_grpc_message msg;
        assert(cwist_grpc_call_recv(call, &msg) == -1);
        assert(cwist_grpc_call_finish(call, NULL) == CWIST_GRPC_CANCELLED);
        pthread_join(cancel_tid, NULL);
        cwist_grpc_call_destroy(call);
        cwist_grpc_client_close(client);
        pthread_join(tid, NULL);
        assert(ctx.saw_rst == 1);
    }

    /* 6. Non-200 HTTP response with grpc-status preserves grpc-status and grpc-message (#2006). */
    {
        r10_server_ctx ctx;
        pthread_t tid;
        uint16_t port = start_r10_server(&ctx, 6, &tid);
        cwist_grpc_client *client = cwist_grpc_client_connect("127.0.0.1", port, NULL);
        assert(client != NULL);
        cwist_grpc_call *call = cwist_grpc_call_start(client, "/test.Test/Auth", NULL, 0, 2000);
        assert(call != NULL);
        const char *msg = NULL;
        assert(cwist_grpc_call_finish(call, &msg) == CWIST_GRPC_UNAUTHENTICATED);
        assert(msg != NULL && strcmp(msg, "bad token") == 0);
        cwist_grpc_call_destroy(call);
        cwist_grpc_client_close(client);
        pthread_join(tid, NULL);
    }

    /* 7. Non-200 HTTP response without grpc-status still maps to UNAVAILABLE (#2006). */
    {
        r10_server_ctx ctx;
        pthread_t tid;
        uint16_t port = start_r10_server(&ctx, 7, &tid);
        cwist_grpc_client *client = cwist_grpc_client_connect("127.0.0.1", port, NULL);
        assert(client != NULL);
        cwist_grpc_call *call = cwist_grpc_call_start(client, "/test.Test/Down", NULL, 0, 2000);
        assert(call != NULL);
        const char *msg = NULL;
        assert(cwist_grpc_call_finish(call, &msg) == CWIST_GRPC_UNAVAILABLE);
        assert(msg != NULL && strcmp(msg, "HTTP status 503") == 0);
        cwist_grpc_call_destroy(call);
        cwist_grpc_client_close(client);
        pthread_join(tid, NULL);
    }

    /* 8. Malformed gRPC DATA frame sends RST_STREAM(PROTOCOL_ERROR) (#2006). */
    {
        r10_server_ctx ctx;
        pthread_t tid;
        uint16_t port = start_r10_server(&ctx, 8, &tid);
        cwist_grpc_client *client = cwist_grpc_client_connect("127.0.0.1", port, NULL);
        assert(client != NULL);
        cwist_grpc_call *call = cwist_grpc_call_start(client, "/test.Test/BadData", NULL, 0, 2000);
        assert(call != NULL);
        assert(cwist_grpc_call_finish(call, NULL) == CWIST_GRPC_INTERNAL);
        cwist_grpc_call_destroy(call);
        cwist_grpc_client_close(client);
        pthread_join(tid, NULL);
        assert(ctx.saw_rst == 1);
        assert(ctx.rst_code == 0x01); /* PROTOCOL_ERROR */
    }
}

int main(void) {
    run_max_streams_zero_case();
    run_initial_settings_case();
    run_case(0, 0, 0);
    run_case(1, 0, 0);
    run_case(0, 1, 0);
    run_case(0, 2, 0);
    run_case(0, 3, 0);
    run_case(0, 4, 0);
    run_case(0, 5, 0);
    run_case(0, 6, 0);
    run_case(0, 7, 0);
    run_case(0, 8, 0);
    run_case(0, 9, 0);
    run_case(0, 10, 0);
    run_case(0, 0, 1);
    run_r10_regressions();
    puts("test_grpc_client_headers: all passed");
    return 0;
}
