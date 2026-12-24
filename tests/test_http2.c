#include <cwist/net/http/http2.h>
#include <cwist/net/http/https.h>
#include <cwist/net/http/async.h>
#include <cwist/net/http/sse.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/core/seq/seq.h>
#ifdef CWIST_WS
#include <cwist/sys/app/app.h>
#endif

#include <openssl/ssl.h>
#include <openssl/err.h>

#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifdef CWIST_TEST_WRAP
static _Atomic int fail_assign_len;
cwist_error_t __real_cwist_sstring_assign_len(cwist_sstring *str, const char *data, size_t len);
cwist_error_t __wrap_cwist_sstring_assign_len(cwist_sstring *str, const char *data, size_t len) {
    if (atomic_load(&fail_assign_len) && len == 6 && memcmp(data, "body{}", 6) == 0)
        return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_sstring_assign_len(str, data, len);
}

static _Atomic int fail_header;
cwist_error_t __real_cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                           const char *value);
cwist_error_t __wrap_cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                           const char *value) {
    if (atomic_load(&fail_header) && key && strcasecmp(key, "content-type") == 0)
        return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_http_header_add(head, key, value);
}

static _Atomic int partial_flush_arm;
static _Atomic int partial_flush_active;
static _Atomic int partial_flush_calls;
static _Atomic int partial_flush_initial;
static _Atomic int partial_flush_retry;
static _Atomic int partial_flush_error;
static _Atomic int partial_flush_want_write;
static _Atomic int partial_poll_timeouts;

#ifndef CWIST_TLS_MBEDTLS
int __real_SSL_write(SSL *ssl, const void *buf, int num);
int __wrap_SSL_write(SSL *ssl, const void *buf, int num) {
    if (atomic_load(&partial_flush_arm) && num >= 65536) {
        atomic_store(&partial_flush_arm, 0);
        atomic_store(&partial_flush_active, 1);
        atomic_store(&partial_flush_calls, 0);
        atomic_store(&partial_flush_initial, num);
        atomic_store(&partial_flush_retry, 0);
        atomic_store(&partial_flush_error, 0);
    }
    if (atomic_load(&partial_flush_active)) {
        int call = atomic_fetch_add(&partial_flush_calls, 1);
        if (call < 3) return 16384;
        if (call == 3) {
            atomic_store(&partial_flush_error, 1);
            return -1;
        }
        atomic_store(&partial_flush_retry, num);
        atomic_store(&partial_flush_error, 0);
        atomic_store(&partial_flush_active, 0);
        return num;
    }
    return __real_SSL_write(ssl, buf, num);
}

int __real_SSL_get_error(const SSL *ssl, int ret);
int __wrap_SSL_get_error(const SSL *ssl, int ret) {
    if (atomic_load(&partial_flush_active) && atomic_load(&partial_flush_error)) {
        return atomic_load(&partial_flush_want_write) ? SSL_ERROR_WANT_WRITE : SSL_ERROR_SSL;
    }
    return __real_SSL_get_error(ssl, ret);
}
#endif

int __real_poll(struct pollfd *fds, nfds_t nfds, int timeout);
int __wrap_poll(struct pollfd *fds, nfds_t nfds, int timeout) {
    if (atomic_load(&partial_flush_active) && atomic_load(&partial_poll_timeouts) > 0) {
        atomic_fetch_sub(&partial_poll_timeouts, 1);
        return 0;
    }
    return __real_poll(fds, nfds, timeout);
}
#endif

#define TEST_CERT "example/othello-web/server.crt"
#define TEST_KEY "example/othello-web/server.key"

typedef struct test_http2_server_ctx {
    int fd;
    cwist_error_t result;
    cwist_http2_request_handler_func handler;
    const cwist_http2_stream_hooks *hooks;
    void *handler_ctx;
    bool standard_data;
} test_http2_server_ctx;

static int ssl_read_exact(SSL *ssl, void *buf, size_t len) {
    unsigned char *p = buf;
    size_t off = 0;
    while (off < len) {
        int n = SSL_read(ssl, p + off, (int)(len - off));
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static int ssl_write_all(SSL *ssl, const void *buf, size_t len) {
    const unsigned char *p = buf;
    size_t off = 0;
    while (off < len) {
        int n = SSL_write(ssl, p + off, (int)(len - off));
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

/**
 * @brief Extract the body payload from a CWIST-sequenced HTTP/2 DATA frame.
 *
 * The server now wraps every DATA frame payload in an 8-byte sequence chunk.
 * Tests that inspect body content use this helper instead of reading the raw
 * frame bytes.
 */
static bool http2_read_seq_payload(const unsigned char *payload, uint32_t len, char *out_buf,
                                   size_t out_cap, size_t *out_len) {
    cwist_seq_chunk_t chunk;
    if (!cwist_seq_chunk_parse(payload, len, &chunk)) return false;
    if (chunk.payload_len >= out_cap) return false;
    memcpy(out_buf, chunk.payload, chunk.payload_len);
    out_buf[chunk.payload_len] = '\0';
    *out_len = chunk.payload_len;
    return true;
}

static void http2_test_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)user_ctx;
    assert(req != NULL);
    assert(strcmp(req->version->data, "HTTP/2") == 0);
    if (strcmp(req->path->data, "/") == 0) {
        cwist_http_header_add(&res->headers, "content-type", "text/plain");
        cwist_http_header_add(&res->headers, "x-custom", "test");
        cwist_sstring_assign(res->body, "h2 ok");
        return;
    }
    if (strcmp(req->path->data, "/two") == 0) {
        cwist_http_header_add(&res->headers, "content-type", "text/plain");
        cwist_sstring_assign(res->body, "h2 two");
        return;
    }
    cwist_http_header_add(&res->headers, "content-type", "text/plain");
    cwist_sstring_assign(res->body, "unexpected");
}

static void http2_big_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)user_ctx;
    size_t body_len = 40000;
    char fill = strcmp(req->path->data, "/big1") == 0 ? 'A' : 'B';
    char *buf = malloc(body_len + 1);
    assert(buf != NULL);
    memset(buf, fill, body_len);
    buf[body_len] = '\0';
    cwist_http_header_add(&res->headers, "content-type", "text/plain");
    cwist_sstring_assign_len(res->body, buf, body_len);
    free(buf);
}

static void http2_partial_flush_handler(void *user_ctx, cwist_http_request *req,
                                        cwist_http_response *res) {
    (void)user_ctx;
    (void)req;
    size_t body_len = 108732;
    char *buf = malloc(body_len);
    assert(buf != NULL);
    memset(buf, 'A', body_len);
    cwist_http_header_add(&res->headers, "content-type", "text/plain");
    cwist_sstring_assign_len(res->body, buf, body_len);
    free(buf);
}

static void http2_stall_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    if (strcmp(req->path->data, "/big1") == 0) {
        http2_big_handler(user_ctx, req, res);
        return;
    }
    (void)user_ctx;
    cwist_sstring_assign(res->body, "ok");
}

static void *http2_server_thread(void *arg) {
    test_http2_server_ctx *ctx = arg;
    SSL_CTX *ssl_ctx = SSL_CTX_new(TLS_server_method());
    assert(ssl_ctx != NULL);
    assert(SSL_CTX_use_certificate_file(ssl_ctx, TEST_CERT, SSL_FILETYPE_PEM) == 1);
    assert(SSL_CTX_use_PrivateKey_file(ssl_ctx, TEST_KEY, SSL_FILETYPE_PEM) == 1);

    SSL *ssl = SSL_new(ssl_ctx);
    assert(ssl != NULL);
    assert(SSL_set_fd(ssl, ctx->fd) == 1);
    assert(SSL_accept(ssl) == 1);

    cwist_https_connection conn = {.fd = ctx->fd,
                                   .ssl = ssl,
                                   .read_buf = NULL,
                                   .buf_len = 0,
                                   .negotiated_http2 = true,
                                   .negotiated_protocol = CWIST_HTTPS_PROTOCOL_HTTP2,
                                   .http2_sequenced_data = true};
    ctx->result = cwist_http2_serve_connection(&conn, NULL, http2_test_handler);

    SSL_shutdown(ssl);
    SSL_free(ssl);
    SSL_CTX_free(ssl_ctx);
    close(ctx->fd);
    return NULL;
}

static void *http2_handler_server_thread(void *arg) {
    test_http2_server_ctx *ctx = arg;
    assert(ctx->handler != NULL);
    SSL_CTX *ssl_ctx = SSL_CTX_new(TLS_server_method());
    assert(ssl_ctx != NULL);
    assert(SSL_CTX_use_certificate_file(ssl_ctx, TEST_CERT, SSL_FILETYPE_PEM) == 1);
    assert(SSL_CTX_use_PrivateKey_file(ssl_ctx, TEST_KEY, SSL_FILETYPE_PEM) == 1);

    SSL *ssl = SSL_new(ssl_ctx);
    assert(ssl != NULL);
    assert(SSL_set_fd(ssl, ctx->fd) == 1);
    assert(SSL_accept(ssl) == 1);

    cwist_https_connection conn = {.fd = ctx->fd,
                                   .ssl = ssl,
                                   .read_buf = NULL,
                                   .buf_len = 0,
                                   .negotiated_http2 = true,
                                   .negotiated_protocol = CWIST_HTTPS_PROTOCOL_HTTP2,
                                   .http2_sequenced_data = !ctx->standard_data};
    ctx->result = ctx->hooks ? cwist_http2_serve_connection_ex(&conn, ctx->handler_ctx, ctx->handler,
                                                               ctx->hooks)
                             : cwist_http2_serve_connection(&conn, ctx->handler_ctx, ctx->handler);

    SSL_shutdown(ssl);
    SSL_free(ssl);
    SSL_CTX_free(ssl_ctx);
    close(ctx->fd);
    return NULL;
}

static void *http2_big_server_thread(void *arg) {
    test_http2_server_ctx *ctx = arg;
    SSL_CTX *ssl_ctx = SSL_CTX_new(TLS_server_method());
    assert(ssl_ctx != NULL);
    assert(SSL_CTX_use_certificate_file(ssl_ctx, TEST_CERT, SSL_FILETYPE_PEM) == 1);
    assert(SSL_CTX_use_PrivateKey_file(ssl_ctx, TEST_KEY, SSL_FILETYPE_PEM) == 1);

    SSL *ssl = SSL_new(ssl_ctx);
    assert(ssl != NULL);
    assert(SSL_set_fd(ssl, ctx->fd) == 1);
    assert(SSL_accept(ssl) == 1);

    cwist_https_connection conn = {.fd = ctx->fd,
                                   .ssl = ssl,
                                   .read_buf = NULL,
                                   .buf_len = 0,
                                   .negotiated_http2 = true,
                                   .negotiated_protocol = CWIST_HTTPS_PROTOCOL_HTTP2,
                                   .http2_sequenced_data = true};
    ctx->result = cwist_http2_serve_connection(&conn, NULL, http2_big_handler);

    SSL_shutdown(ssl);
    SSL_free(ssl);
    SSL_CTX_free(ssl_ctx);
    close(ctx->fd);
    return NULL;
}

static void test_http2_roundtrip(void) {
    printf("Testing HTTP/2 roundtrip...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {.fd = sv[0], .result = make_error(CWIST_ERR_INT16)};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    static const unsigned char headers_frame1[] = {0x00, 0x00, 0x06, 0x01, 0x05, 0x00,
                                                   0x00, 0x00, 0x01, 0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    static const unsigned char headers_frame2[] = {0x00, 0x00, 0x0b, 0x01, 0x05, 0x00,
                                                   0x00, 0x00, 0x03, 0x82, 0x87, 0x04,
                                                   0x04, '/',  't',  'w',  'o', 0x01, 0x01, 'h'};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, headers_frame1, sizeof(headers_frame1)) == 0);
    assert(ssl_write_all(client, headers_frame2, sizeof(headers_frame2)) == 0);

    bool saw_stream1 = false;
    bool saw_stream3 = false;
    char data_buf1[64] = {0};
    char data_buf3[64] = {0};
    for (int i = 0; i < 10; ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        uint8_t type = hdr[3];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096] = {0};
        assert(len < sizeof(payload));
        if (len > 0) {
            assert(ssl_read_exact(client, payload, len) == 0);
        }
        if (type == 0x0) {
            size_t body_len = 0;
            if (stream_id == 1) {
                assert(
                    http2_read_seq_payload(payload, len, data_buf1, sizeof(data_buf1), &body_len));
                saw_stream1 = true;
            } else if (stream_id == 3) {
                assert(
                    http2_read_seq_payload(payload, len, data_buf3, sizeof(data_buf3), &body_len));
                saw_stream3 = true;
            }
        }
        if (saw_stream1 && saw_stream3) {
            break;
        }
    }

    assert(saw_stream1);
    assert(saw_stream3);
    assert(strcmp(data_buf1, "h2 ok") == 0);
    assert(strcmp(data_buf3, "h2 two") == 0);

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);

    pthread_join(tid, NULL);
    assert(server_ctx.result.errtype == CWIST_ERR_INT16);
    assert(server_ctx.result.error.err_i16 == 0);
    printf("Passed HTTP/2 roundtrip.\n");
}

static void test_http2_large_body_interleave(void) {
    printf("Testing HTTP/2 large-body interleave...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {.fd = sv[0], .result = make_error(CWIST_ERR_INT16)};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_big_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    static const unsigned char headers_big1[] = {0x00, 0x00, 0x0c, 0x01, 0x05, 0x00,
                                                 0x00, 0x00, 0x01, 0x82, 0x87, 0x04,
                                                 0x05, '/',  'b',  'i',  'g',  '1', 0x01, 0x01, 'h'};
    static const unsigned char headers_big2[] = {0x00, 0x00, 0x0c, 0x01, 0x05, 0x00,
                                                 0x00, 0x00, 0x03, 0x82, 0x87, 0x04,
                                                 0x05, '/',  'b',  'i',  'g',  '2', 0x01, 0x01, 'h'};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, headers_big1, sizeof(headers_big1)) == 0);
    assert(ssl_write_all(client, headers_big2, sizeof(headers_big2)) == 0);

    int first_data_stream = 0;
    int second_data_stream = 0;
    bool saw_both = false;
    size_t body1 = 0;
    size_t body3 = 0;

    for (int i = 0; i < 64; ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        uint8_t type = hdr[3];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[17000];
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);

        if (type == 0x0) {
            size_t chunk_len = 0;
            char chunk_body[17000];
            if (!http2_read_seq_payload(payload, len, chunk_body, sizeof(chunk_body), &chunk_len)) {
                /* Should not happen with the sequenced DATA extension. */
                assert(false);
            }
            if (first_data_stream == 0)
                first_data_stream = (int)stream_id;
            else if (second_data_stream == 0 && (int)stream_id != first_data_stream)
                second_data_stream = (int)stream_id;
            if (stream_id == 1) body1 += chunk_len;
            if (stream_id == 3) body3 += chunk_len;
            if (first_data_stream != 0 && second_data_stream != 0) saw_both = true;
        }
        if (saw_both && body1 > 0 && body3 > 0) break;
    }

    assert(saw_both);
    assert(first_data_stream != second_data_stream);
    assert(body1 > 0);
    assert(body3 > 0);

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);

    pthread_join(tid, NULL);
    printf("Passed HTTP/2 large-body interleave.\n");
}

static void test_http2_ping(void) {
    printf("Testing HTTP/2 PING...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {.fd = sv[0], .result = make_error(CWIST_ERR_INT16)};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    static const unsigned char ping_frame[] = {0x00, 0x00, 0x08, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00,
                                               0xDE, 0xAD, 0xBE, 0xEF, 0xCA, 0xFE, 0xBA, 0xBE};
    static const unsigned char headers_frame[] = {0x00, 0x00, 0x06, 0x01, 0x05, 0x00,
                                                  0x00, 0x00, 0x01, 0x82, 0x87, 0x84, 0x01, 0x01, 'h'};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, ping_frame, sizeof(ping_frame)) == 0);
    assert(ssl_write_all(client, headers_frame, sizeof(headers_frame)) == 0);

    bool saw_ping_ack = false;
    bool saw_data = false;
    unsigned char ping_payload[8] = {0};
    for (int i = 0; i < 10; ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        uint8_t type = hdr[3];
        uint8_t flags = hdr[4];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096] = {0};
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);

        if (type == 0x06 && stream_id == 0 && (flags & 0x01)) {
            assert(len == 8);
            memcpy(ping_payload, payload, 8);
            saw_ping_ack = true;
        }
        if (type == 0x0 && stream_id == 1) {
            char data_body[64];
            size_t body_len = 0;
            assert(http2_read_seq_payload(payload, len, data_body, sizeof(data_body), &body_len));
            assert(body_len == 5);
            assert(memcmp(data_body, "h2 ok", 5) == 0);
            saw_data = true;
        }
        if (saw_ping_ack && saw_data) break;
    }

    assert(saw_ping_ack);
    assert(memcmp(ping_payload, "\xDE\xAD\xBE\xEF\xCA\xFE\xBA\xBE", 8) == 0);
    assert(saw_data);

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);

    pthread_join(tid, NULL);
    printf("Passed HTTP/2 PING.\n");
}

static void test_http2_multi_stream_concurrent(void) {
    printf("Testing HTTP/2 concurrent multi-stream...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {.fd = sv[0], .result = make_error(CWIST_ERR_INT16)};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    /* Stream 1: HEADERS with END_HEADERS but NOT END_STREAM */
    static const unsigned char headers_s1[] = {0x00, 0x00, 0x06, 0x01, 0x04, 0x00,
                                               0x00, 0x00, 0x01, 0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    /* Stream 3: HEADERS + END_STREAM */
    static const unsigned char headers_s3[] = {0x00, 0x00, 0x0b, 0x01, 0x05, 0x00, 0x00, 0x00, 0x03,
                                               0x82, 0x87, 0x04, 0x04, '/',  't',  'w',  'o', 0x01, 0x01, 'h'};
    /* Stream 1: empty DATA with END_STREAM */
    static const unsigned char data_s1[] = {0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, headers_s1, sizeof(headers_s1)) == 0);
    assert(ssl_write_all(client, headers_s3, sizeof(headers_s3)) == 0);
    assert(ssl_write_all(client, data_s1, sizeof(data_s1)) == 0);

    bool saw_stream1 = false;
    bool saw_stream3 = false;
    for (int i = 0; i < 10; ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        uint8_t type = hdr[3];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096] = {0};
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);

        if (type == 0x0 && stream_id == 1) {
            char data_body[64];
            size_t body_len = 0;
            assert(http2_read_seq_payload(payload, len, data_body, sizeof(data_body), &body_len));
            assert(body_len == 5);
            assert(memcmp(data_body, "h2 ok", 5) == 0);
            saw_stream1 = true;
        }
        if (type == 0x0 && stream_id == 3) {
            char data_body[64];
            size_t body_len = 0;
            assert(http2_read_seq_payload(payload, len, data_body, sizeof(data_body), &body_len));
            assert(body_len == 6);
            assert(memcmp(data_body, "h2 two", 6) == 0);
            saw_stream3 = true;
        }
        if (saw_stream1 && saw_stream3) break;
    }

    assert(saw_stream1);
    assert(saw_stream3);

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);

    pthread_join(tid, NULL);
    printf("Passed HTTP/2 concurrent multi-stream.\n");
}

static void test_http2_continuation(void) {
    printf("Testing HTTP/2 CONTINUATION...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {.fd = sv[0], .result = make_error(CWIST_ERR_INT16)};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    /* HEADERS with END_STREAM but without END_HEADERS: only :method GET (0x82) */
    static const unsigned char headers_partial[] = {0x00, 0x00, 0x01, 0x01, 0x01,
                                                    0x00, 0x00, 0x00, 0x01, 0x82};
    /* Undefined END_STREAM on CONTINUATION is ignored; END_HEADERS remains set. */
    static const unsigned char continuation_frame[] = {0x00, 0x00, 0x05, 0x09, 0x05, 0x00,
                                                       0x00, 0x00, 0x01, 0x87, 0x84, 0x01, 0x01, 'h'};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, headers_partial, sizeof(headers_partial)) == 0);
    assert(ssl_write_all(client, continuation_frame, sizeof(continuation_frame)) == 0);

    bool saw_data = false;
    for (int i = 0; i < 10; ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        uint8_t type = hdr[3];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096] = {0};
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);

        if (type == 0x0 && stream_id == 1) {
            char data_body[64];
            size_t body_len = 0;
            assert(http2_read_seq_payload(payload, len, data_body, sizeof(data_body), &body_len));
            assert(body_len == 5);
            assert(memcmp(data_body, "h2 ok", 5) == 0);
            saw_data = true;
            break;
        }
    }

    assert(saw_data);

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);

    pthread_join(tid, NULL);
    printf("Passed HTTP/2 CONTINUATION.\n");
}

#if defined(CWIST_TEST_WRAP) && !defined(CWIST_TLS_MBEDTLS)
static void run_http2_partial_flush_case(int wait_timeout) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {.fd = sv[0],
                                        .result = make_error(CWIST_ERR_INT16),
                                        .handler = http2_partial_flush_handler,
                                        .standard_data = true};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    static const unsigned char headers_big1[] = {0x00, 0x00, 0x0c, 0x01, 0x05, 0x00,
                                                 0x00, 0x00, 0x01, 0x82, 0x87, 0x04,
                                                 0x05, '/',  'b',  'i',  'g',  '1', 0x01, 0x01, 'h'};
    atomic_store(&partial_flush_want_write, wait_timeout);
    atomic_store(&partial_poll_timeouts, wait_timeout);
    atomic_store(&partial_flush_arm, 1);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, headers_big1, sizeof(headers_big1)) == 0);

    int retry = 0;
    for (int i = 0; i < 500 && retry == 0; ++i) {
        usleep(10000);
        retry = atomic_load(&partial_flush_retry);
    }
    int initial = atomic_load(&partial_flush_initial);
    int calls = atomic_load(&partial_flush_calls);
    usleep(50000);
    int join_state = pthread_tryjoin_np(tid, NULL);

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    if (join_state != 0) pthread_join(tid, NULL);

    assert(initial > 3 * 16384);
    assert(calls >= 4);
    assert(retry == initial - 3 * 16384);
    if (wait_timeout) assert(join_state == EBUSY);
}

static void test_http2_partial_flush_retries_only_unsent_bytes(void) {
    printf("Testing HTTP/2 partial flush retry and wait timeout...\n");
    run_http2_partial_flush_case(0);
    run_http2_partial_flush_case(1);
    printf("Passed HTTP/2 partial flush retry and wait timeout.\n");
}
#endif

static void test_http2_flow_control(void) {
    printf("Testing HTTP/2 flow control...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {.fd = sv[0], .result = make_error(CWIST_ERR_INT16)};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_big_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    /* SETTINGS: INITIAL_WINDOW_SIZE = 100 */
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x06, 0x04, 0x00, 0x00, 0x00, 0x00,
                                                   0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x64};
    static const unsigned char headers_big1[] = {0x00, 0x00, 0x0c, 0x01, 0x05, 0x00,
                                                 0x00, 0x00, 0x01, 0x82, 0x87, 0x04,
                                                 0x05, '/',  'b',  'i',  'g',  '1', 0x01, 0x01, 'h'};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);

    /* Read frames until we see a SETTINGS ACK from the server.  The ACK we
     * send is a SETTINGS frame (type 0x4) with the ACK flag; this used to be
     * type 0x7 (GOAWAY), so the server closed the connection and the body
     * checks below passed without any DATA ever arriving. */
    static const unsigned char settings_ack[] = {0x00, 0x00, 0x00, 0x04, 0x01,
                                                 0x00, 0x00, 0x00, 0x00};
    bool saw_settings_ack = false;
    bool acked_server_settings = false;
    while (!saw_settings_ack) {
        unsigned char fh[9];
        assert(ssl_read_exact(client, fh, sizeof(fh)) == 0);
        uint32_t flen = ((uint32_t)fh[0] << 16) | ((uint32_t)fh[1] << 8) | (uint32_t)fh[2];
        uint8_t ftype = fh[3];
        uint8_t fflags = fh[4];
        if (flen > 0) {
            unsigned char *discard = (unsigned char *)malloc(flen);
            assert(discard);
            assert(ssl_read_exact(client, discard, flen) == 0);
            free(discard);
        }
        if (ftype == 0x04 && (fflags & 0x01)) {
            saw_settings_ack = true;
        } else if (ftype == 0x04 && !acked_server_settings) {
            /* Server sent non-ACK SETTINGS; acknowledge it */
            assert(ssl_write_all(client, settings_ack, sizeof(settings_ack)) == 0);
            acked_server_settings = true;
        }
    }
    assert(acked_server_settings);

    assert(ssl_write_all(client, headers_big1, sizeof(headers_big1)) == 0);

    size_t total_body = 0;
    bool got_end_stream = false;
    for (int i = 0; i < 128 && !got_end_stream; ++i) {
        unsigned char hdr[9];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
        uint32_t flen = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        uint8_t type = hdr[3];
        uint8_t flags = hdr[4];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[17000];
        assert(flen < sizeof(payload));
        if (flen > 0) assert(ssl_read_exact(client, payload, flen) == 0);

        if (type == 0x0 && stream_id == 1) {
            char chunk_body[17000];
            size_t chunk_len = 0;
            if (http2_read_seq_payload(payload, flen, chunk_body, sizeof(chunk_body), &chunk_len)) {
                total_body += chunk_len;
            }
            if (flags & 0x01) got_end_stream = true;
            if (total_body > 0) break;
        }
    }

    /* The server must send DATA, but only up to the 100-byte stream window
     * before flow control blocks it. */
    assert(total_body > 0);
    assert(total_body <= 100);
    assert(!got_end_stream);

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);

    pthread_join(tid, NULL);
    printf("Passed HTTP/2 flow control.\n");
}

static void test_http2_stalled_stream_does_not_block_other_streams(void) {
    printf("Testing HTTP/2 independent stream progress...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct timeval timeout = {.tv_sec = 5};
    assert(setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);

    test_http2_server_ctx server_ctx = {.fd = sv[0],
                                        .result = make_error(CWIST_ERR_INT16),
                                        .handler = http2_stall_handler,
                                        .standard_data = true};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char flight[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
                                          "\x00\x00\x06\x04\x00\x00\x00\x00\x00"
                                          "\x00\x04\x00\x00\x00\x64"
                                          "\x00\x00\x0c\x01\x05\x00\x00\x00\x01"
                                          "\x82\x87\x04\x05/big1\x41\x01h";
    static const unsigned char headers_small[] = {0x00, 0x00, 0x06, 0x01, 0x05, 0x00,
                                                  0x00, 0x00, 0x03, 0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    static const unsigned char window_update[] = {0x00, 0x00, 0x04, 0x08, 0x00, 0x00, 0x00,
                                                  0x00, 0x01, 0x00, 0x00, 0x9c, 0x40};
    assert(ssl_write_all(client, flight, sizeof(flight) - 1) == 0);

    size_t body1 = 0;
    bool stream1_end = false;
    for (int i = 0; i < 32 && body1 < 100; ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[17000];
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x00 && stream_id == 1) {
            for (uint32_t j = 0; j < len; ++j) assert(payload[j] == 'A');
            body1 += len;
            stream1_end = (hdr[4] & 0x01) != 0;
        }
    }
    assert(body1 == 100);
    assert(!stream1_end);

    assert(ssl_write_all(client, headers_small, sizeof(headers_small)) == 0);
    bool small_done = false;
    char small_body[8] = {0};
    size_t small_len = 0;
    for (int i = 0; i < 32 && !small_done; ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[17000];
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x00 && stream_id == 3) {
            assert(small_len + len < sizeof(small_body));
            memcpy(small_body + small_len, payload, len);
            small_len += len;
            small_done = (hdr[4] & 0x01) != 0;
        }
    }
    assert(small_done);
    assert(small_len == 2 && memcmp(small_body, "ok", 2) == 0);

    assert(ssl_write_all(client, window_update, sizeof(window_update)) == 0);
    for (int i = 0; i < 64 && !stream1_end; ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[17000];
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x00 && stream_id == 1) {
            for (uint32_t j = 0; j < len; ++j) assert(payload[j] == 'A');
            body1 += len;
            stream1_end = (hdr[4] & 0x01) != 0;
        }
    }
    assert(stream1_end);
    assert(body1 == 40000);

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    pthread_join(tid, NULL);
    assert(server_ctx.result.errtype == CWIST_ERR_INT16);
    assert(server_ctx.result.error.err_i16 == 0);
    printf("Passed HTTP/2 independent stream progress.\n");
}

static void test_http2_response_headers(void) {
    printf("Testing HTTP/2 response headers...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {.fd = sv[0], .result = make_error(CWIST_ERR_INT16)};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    static const unsigned char headers_frame[] = {0x00, 0x00, 0x06, 0x01, 0x05, 0x00,
                                                  0x00, 0x00, 0x01, 0x82, 0x87, 0x84, 0x01, 0x01, 'h'};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, headers_frame, sizeof(headers_frame)) == 0);

    bool saw_headers = false;
    bool saw_data = false;
    for (int i = 0; i < 10; ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        uint8_t type = hdr[3];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096] = {0};
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);

        if (type == 0x1 && stream_id == 1) {
            /* HEADERS frame should contain :status, content-length, date,
             * content-type, and x-custom. Old code sent only 1 byte (0x88). */
            assert(len > 1);
            assert(memmem(payload, len, "GMT", 3) != NULL);
            saw_headers = true;
        }
        if (type == 0x0 && stream_id == 1) {
            char data_body[64];
            size_t body_len = 0;
            assert(http2_read_seq_payload(payload, len, data_body, sizeof(data_body), &body_len));
            assert(body_len == 5);
            assert(memcmp(data_body, "h2 ok", 5) == 0);
            saw_data = true;
        }
        if (saw_headers && saw_data) break;
    }

    assert(saw_headers);
    assert(saw_data);

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);

    pthread_join(tid, NULL);
    printf("Passed HTTP/2 response headers.\n");
}

static SSL *test_http2_start_client(int sv[2], test_http2_server_ctx *server, pthread_t *tid) {
    assert(pthread_create(tid, NULL, http2_handler_server_thread, server) == 0);
    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);
    return client;
}

static void test_http2_stop_client(SSL *client, int fd, pthread_t tid) {
    SSL_CTX *client_ctx = SSL_get_SSL_CTX(client);
    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(fd);
    pthread_join(tid, NULL);
}

static void test_http2_write_frame(SSL *client, uint8_t type, uint8_t flags, uint32_t stream_id,
                                   const unsigned char *payload, size_t len) {
    unsigned char hdr[9] = {(unsigned char)(len >> 16),
                            (unsigned char)(len >> 8),
                            (unsigned char)len,
                            type,
                            flags,
                            (unsigned char)(stream_id >> 24),
                            (unsigned char)(stream_id >> 16),
                            (unsigned char)(stream_id >> 8),
                            (unsigned char)stream_id};
    hdr[5] &= 0x7f;
    assert(ssl_write_all(client, hdr, sizeof(hdr)) == 0);
    if (len) assert(ssl_write_all(client, payload, len) == 0);
}

typedef struct {
    _Atomic bool done;
} test_http2_frame_race_state;

typedef struct {
    cwist_h2_stream *stream;
    cwist_http_request *req;
    test_http2_frame_race_state *state;
    pthread_t thread;
    _Atomic bool stop;
} test_http2_frame_writer;

enum {
    H2_FRAME_RACE_WRITES = 200,
    H2_FRAME_RACE_CHUNK = 4096,
    H2_FRAME_RACE_BYTES = H2_FRAME_RACE_WRITES * H2_FRAME_RACE_CHUNK,
};

static void *test_http2_write_frames(void *arg) {
    test_http2_frame_writer *writer = arg;
    static const unsigned char payload[H2_FRAME_RACE_CHUNK] = {0x5a};
    for (int i = 0; i < H2_FRAME_RACE_WRITES && !atomic_load(&writer->stop); i++)
        (void)cwist_http2_stream_send_data(writer->stream, payload, sizeof(payload));
    atomic_store(&writer->state->done, true);
    return NULL;
}

static void *test_http2_start_frame_writer(void *conn_ctx, cwist_http_request *req,
                                           cwist_h2_stream *stream) {
    test_http2_frame_writer *writer = calloc(1, sizeof(*writer));
    assert(writer != NULL);
    writer->stream = stream;
    writer->req = req;
    writer->state = conn_ctx;
    assert(pthread_create(&writer->thread, NULL, test_http2_write_frames, writer) == 0);
    return writer;
}

static void test_http2_stop_frame_writer(void *conn_ctx, void *stream_ctx) {
    (void)conn_ctx;
    test_http2_frame_writer *writer = stream_ctx;
    atomic_store(&writer->stop, true);
    pthread_join(writer->thread, NULL);
    cwist_http_request_destroy(writer->req);
    free(writer);
}

static void test_http2_frame_write_atomicity(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char headers[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    static const unsigned char ping[] = {'1', '2', '3', '4', '5', '6', '7', '8'};
    /* Grant the whole download before the request. This client reads and
     * writes on one thread, so a blocking WINDOW_UPDATE write while the server
     * waits for socket space leaves both sides stuck. */
    static const unsigned char settings[] = {0x00,
                                             0x04,
                                             0x00,
                                             (unsigned char)(H2_FRAME_RACE_BYTES >> 16),
                                             (unsigned char)(H2_FRAME_RACE_BYTES >> 8),
                                             (unsigned char)H2_FRAME_RACE_BYTES};
    enum { CONN_CREDIT = H2_FRAME_RACE_BYTES - 65535 };
    static const unsigned char conn_credit[] = {0x00, (unsigned char)(CONN_CREDIT >> 16),
                                                (unsigned char)(CONN_CREDIT >> 8),
                                                (unsigned char)CONN_CREDIT};
    test_http2_frame_race_state state = {0};
    cwist_http2_stream_hooks hooks = {.on_headers = test_http2_start_frame_writer,
                                      .on_close = test_http2_stop_frame_writer};
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {.fd = sv[0],
                                    .handler = http2_test_handler,
                                    .handler_ctx = &state,
                                    .hooks = &hooks,
                                    .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, settings, sizeof(settings));
    test_http2_write_frame(client, 0x8, 0, 0, conn_credit, sizeof(conn_credit));
    test_http2_write_frame(client, 0x1, 0x5, 1, headers, sizeof(headers));
    for (int i = 0; i < 3; i++) test_http2_write_frame(client, 0x6, 0, 0, ping, sizeof(ping));

    int ping_acks = 0;
    int bad_acks = 0;
    size_t data_bytes = 0;
    bool invalid = false;
    for (int i = 0; i < 512 && (data_bytes < H2_FRAME_RACE_BYTES || ping_acks < 3); i++) {
        if (SSL_pending(client) == 0) {
            struct pollfd input = {.fd = sv[1], .events = POLLIN};
            int ready;
            do {
                ready = poll(&input, 1, 100);
            } while (ready < 0 && errno == EINTR);
            assert(ready >= 0);
            if (ready == 0) continue;
        }
        unsigned char hdr[9];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[16384];
        if (len > sizeof(payload)) {
            invalid = true;
            break;
        }
        if (len && ssl_read_exact(client, payload, len) != 0) {
            invalid = true;
            break;
        }
        if (hdr[3] == 0x6 && (hdr[4] & 0x1)) {
            ping_acks++;
            if (len != sizeof(ping) || memcmp(payload, ping, sizeof(ping)) != 0) bad_acks++;
        } else if (hdr[3] == 0x0 && stream_id == 1) {
            data_bytes += len;
        }
    }
    test_http2_stop_client(client, sv[1], tid);
    assert(!invalid);
    assert(atomic_load(&state.done));
    assert(data_bytes == H2_FRAME_RACE_BYTES);
    assert(ping_acks == 3);
    assert(bad_acks == 0);
}

typedef struct {
    const char *status;
    const char *message;
} test_http2_grpc_message_ctx;

static void http2_grpc_long_message_handler(void *user_ctx, cwist_http_request *req,
                                            cwist_http_response *res) {
    (void)req;
    test_http2_grpc_message_ctx *ctx = user_ctx;
    res->status_code = CWIST_HTTP_OK;
    cwist_http_header_add(&res->headers, "content-type", "application/grpc");
    cwist_http_header_add(&res->headers, "grpc-status", ctx->status);
    cwist_http_header_add(&res->headers, "grpc-message", ctx->message);
}

static void test_http2_grpc_long_messages(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char headers[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    static const char *statuses[] = {"13", "0"};
    enum { message_len = 2000 };
    char *message = malloc(message_len + 1);
    assert(message != NULL);
    memset(message, 'x', message_len);
    message[message_len] = '\0';

    for (size_t status_idx = 0; status_idx < sizeof(statuses) / sizeof(statuses[0]); status_idx++) {
        test_http2_grpc_message_ctx ctx = {.status = statuses[status_idx], .message = message};
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        test_http2_server_ctx server = {.fd = sv[0],
                                        .handler = http2_grpc_long_message_handler,
                                        .handler_ctx = &ctx,
                                        .standard_data = true};
        pthread_t tid;
        SSL *client = test_http2_start_client(sv, &server, &tid);
        assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
        test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
        test_http2_write_frame(client, 0x1, 0x5, 1, headers, sizeof(headers));

        bool saw_message = false;
        for (int i = 0; i < 20 && !saw_message; i++) {
            unsigned char hdr[9];
            assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
            uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
            uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                                 ((uint32_t)hdr[7] << 8) | hdr[8];
            unsigned char payload[16384];
            assert(len <= sizeof(payload));
            if (len) assert(ssl_read_exact(client, payload, len) == 0);
            if (hdr[3] != 0x1 || stream_id != 1) continue;
            for (size_t pos = 0; pos + sizeof("grpc-message") - 1 <= len; pos++) {
                if (memcmp(payload + pos, "grpc-message", sizeof("grpc-message") - 1) != 0)
                    continue;
                size_t value_pos = pos + sizeof("grpc-message") - 1;
                assert(value_pos < len && (payload[value_pos] & 0x80) == 0);
                uint32_t decoded_len = 0;
                assert(h2_decode_integer(payload, len, &value_pos, 7, &decoded_len) == 0);
                assert(decoded_len == message_len);
                assert(value_pos + decoded_len <= len);
                assert(memcmp(payload + value_pos, message, message_len) == 0);
                assert((hdr[4] & 0x5) == 0x5);
                saw_message = true;
                break;
            }
        }
        assert(saw_message);
        test_http2_stop_client(client, sv[1], tid);
    }
    free(message);
}

static void http2_cookie_handler(void *user_ctx, cwist_http_request *req,
                                 cwist_http_response *res) {
    (void)user_ctx;
    const char *cookie = cwist_http_header_get(req->headers, "cookie");
    assert(cookie != NULL);
    cwist_sstring_assign(res->body, cookie);
}

static void test_http2_split_cookie_fields(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char headers[] = {
        0x82, 0x87, 0x84, 0x01, 0x01, 'h',
        0x00, 0x06, 'c', 'o', 'o', 'k', 'i', 'e', 0x03, 'a', '=', '1',
        0x00, 0x06, 'c', 'o', 'o', 'k', 'i', 'e', 0x03, 'b', '=', '2',
    };
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_cookie_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    test_http2_write_frame(client, 0x1, 0x5, 1, headers, sizeof(headers));

    char body[64] = {0};
    for (int i = 0; i < 20 && !body[0]; i++) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = ((uint32_t)(hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x0 && stream_id == 1) {
            assert(len < sizeof(body));
            memcpy(body, payload, len);
            body[len] = '\0';
        }
    }
    assert(strcmp(body, "a=1; b=2") == 0);
    test_http2_stop_client(client, sv[1], tid);
}

static void http2_invalid_status_handler(void *user_ctx, cwist_http_request *req,
                                         cwist_http_response *res) {
    (void)req;
    const int *status = user_ctx;
    assert(status != NULL);
    res->status_code = (cwist_http_status_t)*status;
}

static void test_http2_invalid_final_status(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char initial[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    static const int statuses[] = {100, 99, 1000};

    for (size_t i = 0; i < sizeof(statuses) / sizeof(statuses[0]); i++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        test_http2_server_ctx server = {.fd = sv[0],
                                        .handler = http2_invalid_status_handler,
                                        .handler_ctx = (void *)&statuses[i],
                                        .standard_data = true};
        pthread_t tid;
        SSL *client = test_http2_start_client(sv, &server, &tid);
        assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
        test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
        test_http2_write_frame(client, 0x1, 0x5, 1, initial, sizeof(initial));

        bool saw_response = false;
        for (int j = 0; j < 20 && !saw_response; j++) {
            unsigned char hdr[9];
            assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
            uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
            uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                                 ((uint32_t)hdr[7] << 8) | hdr[8];
            unsigned char payload[4096];
            assert(len <= sizeof(payload));
            if (len) assert(ssl_read_exact(client, payload, len) == 0);
            if (hdr[3] == 0x1 && stream_id == 1) {
                assert((hdr[4] & 0x1) != 0);
                assert(len > 0 && payload[0] == 0x8e);
                saw_response = true;
            }
        }
        assert(saw_response);
        test_http2_stop_client(client, sv[1], tid);
    }
    printf("Passed HTTP/2 invalid final status normalization.\n");
}

static void http2_push_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)user_ctx;
    if (strcmp(req->path->data, "/bigpush") == 0) {
        static unsigned char big[100000];
        memset(big, 'P', sizeof(big));
        int rc = cwist_http2_push_resource(req, "/big.bin", NULL, big, sizeof(big));
        cwist_sstring_assign(res->body, rc == 0 ? "main" : "push failed");
        return;
    }
    if (strcmp(req->path->data, "/push") == 0) {
        /* The app router points private_data at its middleware executor
         * while a route handler runs; the push must find the connection
         * through https_conn instead (#1528). A decoy makes a read through
         * private_data crash. */
        static unsigned char decoy[256];
        memset(decoy, 0xa5, sizeof(decoy));
        void *saved = req->private_data;
        req->private_data = decoy;
        int rc = cwist_http2_push_resource(req, "/style.css", "text/css",
                                           (const unsigned char *)"body{}", 6);
        req->private_data = saved;
        if (rc != 0) {
            cwist_sstring_assign(res->body, "push disabled");
            return;
        }
    }
    cwist_sstring_assign(res->body, "main");
}

static void test_http2_server_push(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char initial[] = {0x82, 0x87, 0x04, 0x05, '/', 'p', 'u', 's', 'h',
                                            0x41, 0x10, 'o',  'r',  'i', 'g', 'i', 'n', 'a',
                                            'l',  '.',  'e',  'x',  'a', 'm', 'p', 'l', 'e'};
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_push_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    test_http2_write_frame(client, 0x1, 0x5, 1, initial, sizeof(initial));

    bool promised = false, pushed_body = false, main_body = false;
    for (int i = 0; i < 30 && !(promised && pushed_body && main_body); i++) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x5 && stream_id == 1) {
            assert(len >= 4 && payload[3] == 2);
            promised = true;
        } else if (hdr[3] == 0x0 && stream_id == 2) {
            assert(len == 6 && memcmp(payload, "body{}", 6) == 0);
            pushed_body = true;
        } else if (hdr[3] == 0x0 && stream_id == 1) {
            assert(len == 4 && memcmp(payload, "main", 4) == 0);
            main_body = true;
        }
    }
    assert(promised && pushed_body && main_body);
    test_http2_stop_client(client, sv[1], tid);

#ifdef CWIST_TEST_WRAP
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx failed = {
        .fd = sv[0], .handler = http2_push_handler, .standard_data = true};
    client = test_http2_start_client(sv, &failed, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    atomic_store(&fail_assign_len, 1);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    test_http2_write_frame(client, 0x1, 0x5, 1, initial, sizeof(initial));
    bool failed_body = false, failed_promise = false, failed_reset = false;
    for (int i = 0; i < 20 && !(failed_body && failed_reset); i++) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x5) failed_promise = true;
        if (hdr[3] == 0x3 && stream_id == 2) failed_reset = true;
        if (hdr[3] == 0x0 && stream_id == 1) {
            assert(len == 13 && memcmp(payload, "push disabled", 13) == 0);
            failed_body = true;
        }
    }
    atomic_store(&fail_assign_len, 0);
    assert(failed_body && failed_promise && failed_reset);
    test_http2_stop_client(client, sv[1], tid);
#endif

#ifdef CWIST_TEST_WRAP
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx failed_hdr = {
        .fd = sv[0], .handler = http2_push_handler, .standard_data = true};
    client = test_http2_start_client(sv, &failed_hdr, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    atomic_store(&fail_header, 1);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    test_http2_write_frame(client, 0x1, 0x5, 1, initial, sizeof(initial));
    bool failed_hdr_body = false, failed_hdr_promise = false, failed_hdr_reset = false;
    for (int i = 0; i < 20 && !(failed_hdr_body && failed_hdr_reset); i++) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x5) failed_hdr_promise = true;
        if (hdr[3] == 0x3 && stream_id == 2) failed_hdr_reset = true;
        if (hdr[3] == 0x0 && stream_id == 1) {
            assert(len == 13 && memcmp(payload, "push disabled", 13) == 0);
            failed_hdr_body = true;
        }
    }
    atomic_store(&fail_header, 0);
    assert(failed_hdr_body && failed_hdr_promise && failed_hdr_reset);
    test_http2_stop_client(client, sv[1], tid);
#endif

    static const unsigned char no_push[] = {0, 2, 0, 0, 0, 0};
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx disabled = {
        .fd = sv[0], .handler = http2_push_handler, .standard_data = true};
    client = test_http2_start_client(sv, &disabled, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, no_push, sizeof(no_push));
    test_http2_write_frame(client, 0x1, 0x5, 1, initial, sizeof(initial));
    bool saw_main = false, saw_promise = false;
    for (int i = 0; i < 20 && !saw_main; i++) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x5) saw_promise = true;
        if (hdr[3] == 0x0 && stream_id == 1) {
            assert(len == 13 && memcmp(payload, "push disabled", 13) == 0);
            saw_main = true;
        }
    }
    assert(saw_main && !saw_promise);
    test_http2_stop_client(client, sv[1], tid);
}

/* An authority that fills the PUSH_PROMISE header buffer makes the push fail;
 * the request itself is still answered. */
static void test_http2_server_push_long_authority(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char prefix[] = {0x82, 0x87, 0x04, 0x05, '/', 'p', 'u', 's', 'h', 0x01};
    static const size_t lengths[] = {4078, 4079, 4090};
    for (size_t c = 0; c < sizeof(lengths) / sizeof(lengths[0]); c++) {
        size_t authority_len = lengths[c];
        unsigned char block[sizeof(prefix) + 3 + 4090];
        size_t pos = sizeof(prefix);
        memcpy(block, prefix, sizeof(prefix));
        size_t rest = authority_len - 127; /* 7-bit prefix integer */
        block[pos++] = 0x7f;
        block[pos++] = (unsigned char)((rest & 0x7f) | 0x80);
        block[pos++] = (unsigned char)(rest >> 7);
        memset(block + pos, 'a', authority_len);
        pos += authority_len;

        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        test_http2_server_ctx server = {
            .fd = sv[0], .handler = http2_push_handler, .standard_data = true};
        pthread_t tid;
        SSL *client = test_http2_start_client(sv, &server, &tid);
        assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
        test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
        test_http2_write_frame(client, 0x1, 0x5, 1, block, pos);

        bool main_body = false;
        for (int i = 0; i < 30 && !main_body; i++) {
            unsigned char hdr[9];
            assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
            uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
            uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                                 ((uint32_t)hdr[7] << 8) | hdr[8];
            unsigned char payload[8192];
            assert(len <= sizeof(payload));
            if (len) assert(ssl_read_exact(client, payload, len) == 0);
            assert(hdr[3] != 0x5 && hdr[3] != 0x7); /* no PUSH_PROMISE, no GOAWAY */
            if (hdr[3] == 0x0 && stream_id == 1) {
                assert(len == 13 && memcmp(payload, "push disabled", 13) == 0);
                main_body = true;
            }
        }
        assert(main_body);
        test_http2_stop_client(client, sv[1], tid);
    }
}

static void test_http2_decoded_header_list_limit(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {.fd = sv[0], .handler = http2_test_handler};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);

    size_t block_len = 4013;
    unsigned char *block = malloc(block_len);
    assert(block != NULL);
    block[0] = 0x82;
    block[1] = 0x87;
    block[2] = 0x84;
    block[3] = 0x40;
    block[4] = 5;
    memcpy(block + 5, "x-big", 5);
    block[10] = 0x7f;
    block[11] = 0xa1;
    block[12] = 0x1e;
    memset(block + 13, 'a', 4000);
    test_http2_write_frame(client, 0x1, 0x5, 1, block, block_len);
    free(block);

    unsigned char amplified[23];
    amplified[0] = 0x82;
    amplified[1] = 0x87;
    amplified[2] = 0x84;
    memset(amplified + 3, 0xbe, 20);
    test_http2_write_frame(client, 0x1, 0x4, 3, amplified, sizeof(amplified));

    bool reset = false;
    for (int i = 0; i < 20 && !reset; i++) {
        unsigned char hdr[9];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[17000];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x3 && stream_id == 3) {
            assert(len == 4 && payload[3] == 0x1);
            reset = true;
        }
    }
    assert(reset);
    test_http2_stop_client(client, sv[1], tid);
}

typedef struct {
    cwist_http_request *req;
} test_http2_hook_stream;

static void *test_http2_take_stream(void *conn_ctx, cwist_http_request *req,
                                    cwist_h2_stream *stream) {
    (void)conn_ctx;
    (void)stream;
    test_http2_hook_stream *hook = malloc(sizeof(*hook));
    assert(hook != NULL);
    hook->req = req;
    return hook;
}

static void test_http2_close_stream(void *conn_ctx, void *stream_ctx) {
    (void)conn_ctx;
    test_http2_hook_stream *hook = stream_ctx;
    cwist_http_request_destroy(hook->req);
    free(hook);
}

static int test_http2_fail_data(void *conn_ctx, void *stream_ctx, const unsigned char *data,
                                size_t len, int end_stream) {
    (void)conn_ctx;
    (void)stream_ctx;
    (void)data;
    (void)len;
    (void)end_stream;
    return -1;
}

static void test_http2_hook_error_sends_reset(void) {
    cwist_http2_stream_hooks hooks = {0};
    hooks.on_headers = test_http2_take_stream;
    hooks.on_data = test_http2_fail_data;
    hooks.on_close = test_http2_close_stream;
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {.fd = sv[0], .handler = http2_test_handler, .hooks = &hooks};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char headers[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    static const unsigned char data[] = {'x'};
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    test_http2_write_frame(client, 0x1, 0x4, 1, headers, sizeof(headers));
    test_http2_write_frame(client, 0x0, 0, 1, data, sizeof(data));

    unsigned char hdr[9];
    unsigned char payload[4096];
    bool reset = false;
    for (int i = 0; i < 10 && !reset; i++) {
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x3 && stream_id == 1) {
            assert(len == 4 && payload[3] == 0x2);
            reset = true;
        }
    }
    assert(reset);
    test_http2_stop_client(client, sv[1], tid);
}

static int test_http2_accept_data(void *conn_ctx, void *stream_ctx, const unsigned char *data,
                                  size_t len, int end_stream) {
    (void)conn_ctx;
    (void)stream_ctx;
    (void)data;
    (void)len;
    (void)end_stream;
    return 0;
}

/* A hook that takes a stream owns the request object, so the DATA path must
 * check content-length without it.  The connection stays usable: the PING
 * after the DATA frame is answered. */
static void test_http2_hook_stream_content_length(void) {
    cwist_http2_stream_hooks hooks = {0};
    hooks.on_headers = test_http2_take_stream;
    hooks.on_data = test_http2_accept_data;
    hooks.on_close = test_http2_close_stream;
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {.fd = sv[0],
                                    .handler = http2_test_handler,
                                    .hooks = &hooks,
                                    .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    /* :method GET, :scheme https, :path /, :authority h, content-length: 5 */
    static const unsigned char headers[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h',
                                            0x0f, 0x0d, 0x01, '5'};
    static const unsigned char data[] = {'x'};
    static const unsigned char ping[8] = {'c', 'l', 'e', 'n', 'p', 'i', 'n', 'g'};
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    test_http2_write_frame(client, 0x1, 0x4, 1, headers, sizeof(headers));
    test_http2_write_frame(client, 0x0, 0, 1, data, sizeof(data));
    test_http2_write_frame(client, 0x6, 0, 0, ping, sizeof(ping));

    unsigned char hdr[9];
    unsigned char payload[4096];
    bool acked = false;
    for (int i = 0; i < 10 && !acked; i++) {
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        assert(hdr[3] != 0x3 && hdr[3] != 0x7); /* no RST_STREAM, no GOAWAY */
        if (hdr[3] == 0x6 && (hdr[4] & 0x1)) {
            assert(len == 8 && memcmp(payload, ping, 8) == 0);
            acked = true;
        }
    }
    assert(acked);

    /* More DATA than content-length announced is a stream error. */
    static const unsigned char excess[] = {'1', '2', '3', '4', '5'};
    test_http2_write_frame(client, 0x0, 0, 1, excess, sizeof(excess));
    bool reset = false;
    for (int i = 0; i < 10 && !reset; i++) {
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x3 && stream_id == 1) {
            assert(len == 4 && payload[3] == 0x1); /* PROTOCOL_ERROR */
            reset = true;
        }
    }
    assert(reset);
    test_http2_stop_client(client, sv[1], tid);
}

static void http2_long_header_handler(void *user_ctx, cwist_http_request *req,
                                      cwist_http_response *res) {
    (void)req;
    const char *long_name = user_ctx;
    cwist_http_header_add(&res->headers, long_name, "ok");
    cwist_sstring_assign(res->body, "ok");
}

static void *test_http2_take_long_header_stream(void *conn_ctx, cwist_http_request *req,
                                                cwist_h2_stream *stream) {
    test_http2_hook_stream *hook = malloc(sizeof(*hook));
    assert(hook != NULL);
    hook->req = req;
    const cwist_http2_header *pair = conn_ctx;
    assert(cwist_http2_stream_send_headers(stream, 200, pair, 1, 1) == 0);
    return hook;
}

static void test_http2_long_response_header_names(void) {
    printf("Testing HTTP/2 long (>=256 byte) response header names...\n");
    char long_name[261];
    char want_name[261];
    memset(long_name, 'A', 260);
    memcpy(long_name, "X-Long-", 7);
    long_name[259] = 'Z';
    long_name[260] = '\0';

    memset(want_name, 'a', 260);
    memcpy(want_name, "x-long-", 7);
    want_name[259] = 'z';
    want_name[260] = '\0';

    /* Expected HPACK encoding: length 260 (0x7f, 0x85, 0x01) + want_name + "ok" (0x02, 'o', 'k'). */
    unsigned char expected[3 + 260 + 3];
    expected[0] = 0x7f;
    expected[1] = 0x85;
    expected[2] = 0x01;
    memcpy(expected + 3, want_name, 260);
    expected[263] = 0x02;
    expected[264] = 'o';
    expected[265] = 'k';

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char req_headers[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h'};

    /* 1. Standard buffered response path (h2_encode_response_headers). */
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_long_header_handler, .handler_ctx = long_name};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    test_http2_write_frame(client, 0x1, 0x5, 1, req_headers, sizeof(req_headers));

    bool saw_headers = false;
    for (int i = 0; i < 20 && !saw_headers; ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x1 && stream_id == 1) {
            assert(memmem(payload, len, expected, sizeof(expected)) != NULL);
            saw_headers = true;
        }
    }
    assert(saw_headers);
    test_http2_stop_client(client, sv[1], tid);

    /* 2. Hook-taken stream path (h2_encode_header_pairs). */
    cwist_http2_header pair = {.name = long_name, .value = "ok"};
    cwist_http2_stream_hooks hooks = {0};
    hooks.on_headers = test_http2_take_long_header_stream;
    hooks.on_close = test_http2_close_stream;

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx hook_server = {.fd = sv[0],
                                         .handler = http2_test_handler,
                                         .handler_ctx = &pair,
                                         .hooks = &hooks,
                                         .standard_data = true};
    client = test_http2_start_client(sv, &hook_server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    test_http2_write_frame(client, 0x1, 0x5, 1, req_headers, sizeof(req_headers));

    saw_headers = false;
    for (int i = 0; i < 20 && !saw_headers; ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x1 && stream_id == 1) {
            assert(memmem(payload, len, expected, sizeof(expected)) != NULL);
            saw_headers = true;
        }
    }
    assert(saw_headers);
    test_http2_stop_client(client, sv[1], tid);
    printf("Passed HTTP/2 long response header names.\n");
}

static void http2_trailer_handler(void *user_ctx, cwist_http_request *req,
                                  cwist_http_response *res) {
    (void)user_ctx;
    assert(strcmp(cwist_http_header_get(req->headers, "host"), "original.example") == 0);
    assert(cwist_http_header_get(req->headers, "x-check") == NULL);
    assert(strcmp(cwist_http_header_get(req->trailers, "x-check"), "ok") == 0);
    cwist_sstring_assign(res->body, "trailers ok");
}

static void test_http2_request_trailers(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char initial[] = {0x82, 0x87, 0x84, 0x41, 0x10, 'o', 'r',
                                            'i',  'g',  'i',  'n',  'a',  'l', '.',
                                            'e',  'x',  'a',  'm',  'p',  'l', 'e'};
    static const unsigned char trailer[] = {0x00, 0x07, 'x', '-',  'c', 'h',
                                            'e',  'c',  'k', 0x02, 'o', 'k'};
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_trailer_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    test_http2_write_frame(client, 0x1, 0x4, 1, initial, sizeof(initial));
    test_http2_write_frame(client, 0x1, 0x5, 1, trailer, sizeof(trailer));

    bool saw_body = false;
    for (int i = 0; i < 20 && !saw_body; i++) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint8_t type = hdr[3];
        unsigned char payload[17000];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        if (type == 0x0 && len == 11 && memcmp(payload, "trailers ok", 11) == 0) saw_body = true;
    }
    assert(saw_body);
    test_http2_stop_client(client, sv[1], tid);

    static const unsigned char forbidden[] = {0x00, 0x04, 'h', 'o', 's', 't', 0x0c, 'e', 'v', 'i',
                                              'l',  '.',  'e', 'x', 'a', 'm', 'p',  'l', 'e'};
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx rejected = {.fd = sv[0], .handler = http2_test_handler};
    client = test_http2_start_client(sv, &rejected, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    test_http2_write_frame(client, 0x1, 0x4, 1, initial, sizeof(initial));
    test_http2_write_frame(client, 0x1, 0x5, 1, forbidden, sizeof(forbidden));

    /* host may not be a trailer: the field is dropped and the request is
     * answered, not reset (RFC 9110 section 6.5.1, #1588). */
    bool answered = false;
    for (int i = 0; i < 20 && !answered; i++) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        assert(!(hdr[3] == 0x3 && stream_id == 1));
        if (hdr[3] == 0x1 && stream_id == 1) answered = true;
    }
    assert(answered);
    test_http2_stop_client(client, sv[1], tid);
}

/* Handler for the HPACK incremental-indexing test: replies "h2 ok" only when
 * the request carried x-token: abc123 (delivered via the dynamic table on the
 * second request). */
static void http2_hpack_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)user_ctx;
    char *token = cwist_http_header_get(req->headers, "x-token");
    cwist_http_header_add(&res->headers, "content-type", "text/plain");
    if (token && strcmp(token, "abc123") == 0) {
        cwist_sstring_assign(res->body, "h2 ok");
    } else {
        cwist_sstring_assign(res->body, "unexpected");
    }
}

static void test_http2_hpack_incremental_indexing(void) {
    printf("Testing HTTP/2 HPACK incremental indexing...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {
        .fd = sv[0], .result = make_error(CWIST_ERR_INT16), .handler = http2_hpack_handler};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    /* Stream 1: :method GET, :scheme https, :path /, then literal-with-
     * incremental-indexing "x-token: abc123" (inserts dynamic index 62). */
    static const unsigned char headers_s1[] = {
        0x00, 0x00, 0x16, 0x01, 0x05, 0x00, 0x00, 0x00, 0x01, 0x82, 0x87, 0x84, 0x01, 0x01, 'h', 0x40, 0x07,
        'x',  '-',  't',  'o',  'k',  'e',  'n',  0x06, 'a',  'b',  'c',  '1',  '2',  '3'};
    /* Stream 3: same pseudo-headers plus indexed field 62 (0x80|62 = 0xBE),
     * resolving to x-token: abc123 from the dynamic table. */
    static const unsigned char headers_s3[] = {0x00, 0x00, 0x07, 0x01, 0x05, 0x00, 0x00,
                                               0x00, 0x03, 0x82, 0x87, 0x84, 0x01, 0x01, 'h', 0xBE};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, headers_s1, sizeof(headers_s1)) == 0);
    assert(ssl_write_all(client, headers_s3, sizeof(headers_s3)) == 0);

    bool saw_stream1 = false;
    bool saw_stream3 = false;
    for (int i = 0; i < 16 && !(saw_stream1 && saw_stream3); ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        uint8_t type = hdr[3];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096] = {0};
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);

        if (type == 0x0 && (stream_id == 1 || stream_id == 3)) {
            char data_body[64];
            size_t body_len = 0;
            assert(http2_read_seq_payload(payload, len, data_body, sizeof(data_body), &body_len));
            assert(strcmp(data_body, "h2 ok") == 0);
            if (stream_id == 1)
                saw_stream1 = true;
            else
                saw_stream3 = true;
        }
    }

    assert(saw_stream1);
    assert(saw_stream3);

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);

    pthread_join(tid, NULL);
    printf("Passed HTTP/2 HPACK incremental indexing.\n");
}

static void test_http2_missing_pseudo_header(void) {
    printf("Testing HTTP/2 missing pseudo-header rejection...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {
        .fd = sv[0], .result = make_error(CWIST_ERR_INT16), .handler = http2_test_handler};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    /* :method GET + :scheme https, but no :path: RFC 7540 section 8.1.2.3 violation. */
    static const unsigned char headers_bad[] = {0x00, 0x00, 0x02, 0x01, 0x05, 0x00,
                                                0x00, 0x00, 0x01, 0x82, 0x87};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, headers_bad, sizeof(headers_bad)) == 0);

    bool saw_rst = false;
    for (int i = 0; i < 10 && !saw_rst; ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        uint8_t type = hdr[3];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096] = {0};
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);

        if (type == 0x3 && stream_id == 1) {
            assert(len == 4);
            uint32_t err = ((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) |
                           ((uint32_t)payload[2] << 8) | (uint32_t)payload[3];
            assert(err == 0x1); /* PROTOCOL_ERROR */
            saw_rst = true;
        }
    }

    assert(saw_rst);

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);

    pthread_join(tid, NULL);
    printf("Passed HTTP/2 missing pseudo-header rejection.\n");
}

static void test_http2_max_concurrent_streams(void) {
    printf("Testing HTTP/2 max concurrent streams...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {
        .fd = sv[0], .result = make_error(CWIST_ERR_INT16), .handler = http2_test_handler};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    /* HEADERS, END_HEADERS but no END_STREAM: stream stays open. */
    static const unsigned char headers_open[] = {0x00, 0x00, 0x06, 0x01, 0x04, 0x00,
                                                 0x00, 0x00, 0x00, 0x82, 0x87, 0x84, 0x01, 0x01, 'h'};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);

    /* Open 101 streams (ids 1..201); the advertised/compiled limit is 100,
     * so stream 201 must be refused. */
    const uint32_t limit = 100;
    const uint32_t last_id = 2 * (limit + 1) - 1;
    for (uint32_t id = 1; id <= last_id; id += 2) {
        unsigned char frame[sizeof(headers_open)];
        memcpy(frame, headers_open, sizeof(frame));
        frame[5] = (unsigned char)((id >> 24) & 0x7f);
        frame[6] = (unsigned char)((id >> 16) & 0xff);
        frame[7] = (unsigned char)((id >> 8) & 0xff);
        frame[8] = (unsigned char)(id & 0xff);
        assert(ssl_write_all(client, frame, sizeof(frame)) == 0);
    }

    bool saw_refused = false;
    for (int i = 0; i < 64 && !saw_refused; ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        uint8_t type = hdr[3];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096] = {0};
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);

        if (type == 0x3 && stream_id == last_id) {
            assert(len == 4);
            uint32_t err = ((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) |
                           ((uint32_t)payload[2] << 8) | (uint32_t)payload[3];
            assert(err == 0x7); /* REFUSED_STREAM */
            saw_refused = true;
        }
    }

    assert(saw_refused);

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);

    pthread_join(tid, NULL);
    printf("Passed HTTP/2 max concurrent streams.\n");
}

static void test_http2_refused_stream_keeps_hpack_state(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_hpack_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char initial[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    static const unsigned char indexed_name[] = {0x40, 0x07, 'x', '-', 't', 'o', 'k', 'e',
                                                 'n',  0x06, 'a', 'b', 'c', '1', '2', '3'};
    static const unsigned char indexed[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h', 0xbe};
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    test_http2_write_frame(client, 0x1, 0x4, 1, initial, sizeof(initial));
    test_http2_write_frame(client, 0x1, 0, 3, initial, sizeof(initial));
    test_http2_write_frame(client, 0x9, 0x4, 3, indexed_name, sizeof(indexed_name));
    test_http2_write_frame(client, 0x1, 0x5, 5, indexed, sizeof(indexed));

    bool answered = false;
    for (int i = 0; i < 20 && !answered; i++) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x3 && stream_id == 3) {
            assert(len == 4 && payload[3] == 0x7);
        } else if (hdr[3] == 0x0 && stream_id == 5) {
            assert(len == 5 && memcmp(payload, "h2 ok", 5) == 0);
            answered = true;
        }
    }
    assert(answered);
    test_http2_stop_client(client, sv[1], tid);
}

/* A refused header block that continues in CONTINUATION frames is buffered
 * from its first fragment: the server answers afterwards (no endless loop on
 * a connection that never buffered a block before), and a table insertion
 * made in the HEADERS fragment is still known to a later request. */
static void test_http2_refused_stream_first_fragment(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_hpack_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char open_stream[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    /* Request fields plus "x-token: abc123" with incremental indexing. */
    static const unsigned char first_fragment[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h',  0x40, 0x07,
                                                   'x',  '-',  't',  'o',  'k',  'e',  'n',  0x06,
                                                   'a',  'b',  'c',  '1',  '2',  '3'};
    static const unsigned char second_fragment[] = {0x00, 0x01, 'a', 0x01, 'b'};
    static const unsigned char indexed[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h', 0xbe};
    static const unsigned char cancel[] = {0x00, 0x00, 0x00, 0x08};
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    const uint32_t limit = 100;
    for (uint32_t id = 1; id < 2 * limit; id += 2)
        test_http2_write_frame(client, 0x1, 0x4, id, open_stream, sizeof(open_stream));
    const uint32_t refused_id = 2 * limit + 1;
    test_http2_write_frame(client, 0x1, 0, refused_id, first_fragment, sizeof(first_fragment));
    test_http2_write_frame(client, 0x9, 0x4, refused_id, second_fragment, sizeof(second_fragment));
    test_http2_write_frame(client, 0x3, 0, 1, cancel, sizeof(cancel));
    test_http2_write_frame(client, 0x1, 0x5, refused_id + 2, indexed, sizeof(indexed));

    bool refused = false, answered = false;
    for (int i = 0; i < 64 && !answered; i++) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        assert(hdr[3] != 0x7); /* no GOAWAY */
        if (hdr[3] == 0x3 && stream_id == refused_id) {
            assert(len == 4 && payload[3] == 0x7);
            refused = true;
        } else if (hdr[3] == 0x0 && stream_id == refused_id + 2) {
            assert(len == 5 && memcmp(payload, "h2 ok", 5) == 0);
            answered = true;
        }
    }
    assert(refused && answered);
    test_http2_stop_client(client, sv[1], tid);
}

static void test_http2_rapid_reset(void) {
    printf("Testing HTTP/2 Rapid Reset defense (CVE-2023-44487)...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {
        .fd = sv[0], .result = make_error(CWIST_ERR_INT16), .handler = http2_test_handler};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);

    /* Send rapid reset attack: 150 consecutive HEADERS + RST_STREAM pairs */
    bool saw_goaway = false;
    uint32_t goaway_err = 0;
    for (uint32_t i = 1; i <= 150; i++) {
        uint32_t stream_id = 2 * i - 1;
        /* HEADERS frame on stream_id with END_HEADERS only (no END_STREAM) */
        unsigned char hframe[12] = {
            0x00,
            0x00,
            0x03,
            0x01,
            0x04,
            (unsigned char)((stream_id >> 24) & 0x7f),
            (unsigned char)((stream_id >> 16) & 0xff),
            (unsigned char)((stream_id >> 8) & 0xff),
            (unsigned char)(stream_id & 0xff),
            0x82,
            0x87,
            0x84 /* :method GET, :scheme https, :path / */
        };
        /* RST_STREAM frame on stream_id with CANCEL (0x8) */
        unsigned char rst_frame[13] = {0x00,
                                       0x00,
                                       0x04,
                                       0x03,
                                       0x00,
                                       (unsigned char)((stream_id >> 24) & 0x7f),
                                       (unsigned char)((stream_id >> 16) & 0xff),
                                       (unsigned char)((stream_id >> 8) & 0xff),
                                       (unsigned char)(stream_id & 0xff),
                                       0x00,
                                       0x00,
                                       0x00,
                                       0x08};
        if (ssl_write_all(client, hframe, sizeof(hframe)) != 0 ||
            ssl_write_all(client, rst_frame, sizeof(rst_frame)) != 0) {
            break;
        }
    }

    /* Read incoming frames to find the GOAWAY frame with ENHANCE_YOUR_CALM (0xb) */
    for (int i = 0; i < 200 && !saw_goaway; ++i) {
        unsigned char hdr[9];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint8_t type = hdr[3];
        unsigned char payload[4096] = {0};
        assert(len < sizeof(payload));
        if (len > 0 && ssl_read_exact(client, payload, len) != 0) break;

        if (type == 0x07) { /* GOAWAY */
            assert(len >= 8);
            goaway_err = ((uint32_t)payload[4] << 24) | ((uint32_t)payload[5] << 16) |
                         ((uint32_t)payload[6] << 8) | (uint32_t)payload[7];
            saw_goaway = true;
        }
    }

    assert(saw_goaway);
    assert(goaway_err == 0xb); /* ENHANCE_YOUR_CALM */

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);

    pthread_join(tid, NULL);
    printf("Passed HTTP/2 Rapid Reset defense (CVE-2023-44487).\n");
}

static void test_http2_idle_stream_rst(void) {
    printf("Testing HTTP/2 idle stream RST_STREAM rejection (RFC 7540 section 5.1)...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {
        .fd = sv[0], .result = make_error(CWIST_ERR_INT16), .handler = http2_test_handler};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);

    /* Send RST_STREAM on stream 99 (never opened, idle state) */
    uint32_t idle_stream_id = 99;
    unsigned char rst_frame[13] = {0x00,
                                   0x00,
                                   0x04,
                                   0x03,
                                   0x00,
                                   (unsigned char)((idle_stream_id >> 24) & 0x7f),
                                   (unsigned char)((idle_stream_id >> 16) & 0xff),
                                   (unsigned char)((idle_stream_id >> 8) & 0xff),
                                   (unsigned char)(idle_stream_id & 0xff),
                                   0x00,
                                   0x00,
                                   0x00,
                                   0x08};
    assert(ssl_write_all(client, rst_frame, sizeof(rst_frame)) == 0);

    bool saw_goaway = false;
    uint32_t goaway_err = 0;
    for (int i = 0; i < 32 && !saw_goaway; ++i) {
        unsigned char hdr[9];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint8_t type = hdr[3];
        unsigned char payload[4096] = {0};
        assert(len < sizeof(payload));
        if (len > 0 && ssl_read_exact(client, payload, len) != 0) break;

        if (type == 0x07) { /* GOAWAY */
            assert(len >= 8);
            goaway_err = ((uint32_t)payload[4] << 24) | ((uint32_t)payload[5] << 16) |
                         ((uint32_t)payload[6] << 8) | (uint32_t)payload[7];
            saw_goaway = true;
        }
    }

    assert(saw_goaway);
    assert(goaway_err == 0x1); /* PROTOCOL_ERROR per RFC 7540 section 5.1 */

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);

    pthread_join(tid, NULL);
    printf("Passed HTTP/2 idle stream RST_STREAM rejection (RFC 7540 section 5.1).\n");
}

static void test_http2_continuation_flood(void) {
    printf("Testing HTTP/2 CONTINUATION flood defense (CVE-2024-27983)...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {
        .fd = sv[0], .result = make_error(CWIST_ERR_INT16), .handler = http2_test_handler};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);

    /* HEADERS without END_HEADERS on stream 1 */
    static const unsigned char headers_start[] = {
        0x00, 0x00, 0x02, 0x01, 0x00, /* len=2, type=1 (HEADERS), flags=0 (no END_HEADERS) */
        0x00, 0x00, 0x00, 0x01, 0x82, 0x87};
    assert(ssl_write_all(client, headers_start, sizeof(headers_start)) == 0);

    /* Send 35 empty CONTINUATION frames (limit is 32) */
    static const unsigned char continuation[] = {0x00, 0x00, 0x00, 0x09,
                                                 0x00, /* len=0, type=9 (CONTINUATION), flags=0 */
                                                 0x00, 0x00, 0x00, 0x01};
    for (int i = 0; i < 35; i++) {
        if (ssl_write_all(client, continuation, sizeof(continuation)) != 0) break;
    }

    bool saw_goaway = false;
    uint32_t goaway_err = 0;
    for (int i = 0; i < 64 && !saw_goaway; ++i) {
        unsigned char hdr[9];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint8_t type = hdr[3];
        unsigned char payload[4096] = {0};
        assert(len < sizeof(payload));
        if (len > 0 && ssl_read_exact(client, payload, len) != 0) break;

        if (type == 0x07) { /* GOAWAY */
            assert(len >= 8);
            goaway_err = ((uint32_t)payload[4] << 24) | ((uint32_t)payload[5] << 16) |
                         ((uint32_t)payload[6] << 8) | (uint32_t)payload[7];
            saw_goaway = true;
        }
    }

    assert(saw_goaway);
    assert(goaway_err == 0xb); /* ENHANCE_YOUR_CALM */

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);

    pthread_join(tid, NULL);
    printf("Passed HTTP/2 CONTINUATION flood defense (CVE-2024-27983).\n");
}

/* Worker that completes a deferred exchange after a short delay. */
static void *http2_async_respond_thread(void *arg) {
    cwist_async *a = (cwist_async *)arg;
    struct timespec ts = {.tv_sec = 0, .tv_nsec = 50 * 1000 * 1000};
    nanosleep(&ts, NULL);
    assert(cwist_async_respond(a, CWIST_HTTP_OK, "text/plain", "slow ok", 7));
    return NULL;
}

/* Handler: /slow defers and is answered by a worker thread ~50ms later;
 * everything else is answered inline. */
static void http2_async_defer_handler(void *user_ctx, cwist_http_request *req,
                                      cwist_http_response *res) {
    (void)user_ctx;
    if (strcmp(req->path->data, "/slow") == 0) {
        cwist_async *a = cwist_async_defer(req, res);
        assert(a != NULL);
        pthread_t t;
        assert(pthread_create(&t, NULL, http2_async_respond_thread, a) == 0);
        pthread_detach(t);
        return;
    }
    cwist_http_header_add(&res->headers, "content-type", "text/plain");
    cwist_sstring_assign(res->body, "fast ok");
}

static void test_http2_async_defer(void) {
    printf("Testing HTTP/2 async defer...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {
        .fd = sv[0], .result = make_error(CWIST_ERR_INT16), .handler = http2_async_defer_handler};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    static const unsigned char headers_slow[] = {0x00, 0x00, 0x0c, 0x01, 0x05, 0x00,
                                                 0x00, 0x00, 0x01, 0x82, 0x87, 0x04,
                                                 0x05, '/',  's',  'l',  'o',  'w', 0x01, 0x01, 'h'};
    static const unsigned char headers_fast[] = {0x00, 0x00, 0x0c, 0x01, 0x05, 0x00,
                                                 0x00, 0x00, 0x03, 0x82, 0x87, 0x04,
                                                 0x05, '/',  'f',  'a',  's',  't', 0x01, 0x01, 'h'};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, headers_slow, sizeof(headers_slow)) == 0);
    assert(ssl_write_all(client, headers_fast, sizeof(headers_fast)) == 0);

    /* The deferred stream 1 must not stall the connection: stream 3's
     * response has to arrive first, then stream 1's deferred response. */
    int first_data_stream = 0;
    bool saw_stream1 = false;
    bool saw_stream3 = false;
    char data_buf1[64] = {0};
    char data_buf3[64] = {0};
    for (int i = 0; i < 20; ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        uint8_t type = hdr[3];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096] = {0};
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);

        if (type == 0x0) {
            size_t body_len = 0;
            if (stream_id == 1) {
                assert(
                    http2_read_seq_payload(payload, len, data_buf1, sizeof(data_buf1), &body_len));
                saw_stream1 = true;
            } else if (stream_id == 3) {
                assert(
                    http2_read_seq_payload(payload, len, data_buf3, sizeof(data_buf3), &body_len));
                saw_stream3 = true;
            }
            if (first_data_stream == 0) first_data_stream = (int)stream_id;
        }
        if (saw_stream1 && saw_stream3) break;
    }

    assert(saw_stream1);
    assert(saw_stream3);
    assert(first_data_stream == 3); /* fast stream answered before the deferred one */
    assert(strcmp(data_buf1, "slow ok") == 0);
    assert(strcmp(data_buf3, "fast ok") == 0);

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);

    pthread_join(tid, NULL);
    assert(server_ctx.result.errtype == CWIST_ERR_INT16);
    assert(server_ctx.result.error.err_i16 == 0);
    printf("Passed HTTP/2 async defer.\n");
}

/* RST_STREAM on a deferred stream: the late completion must be dropped
 * without sending frames or freeing the stream state twice. */
static void test_http2_async_defer_rst_drops(void) {
    printf("Testing HTTP/2 async defer RST drop...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {
        .fd = sv[0], .result = make_error(CWIST_ERR_INT16), .handler = http2_async_defer_handler};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    static const unsigned char headers_slow[] = {0x00, 0x00, 0x0c, 0x01, 0x05, 0x00,
                                                 0x00, 0x00, 0x01, 0x82, 0x87, 0x04,
                                                 0x05, '/',  's',  'l',  'o',  'w', 0x01, 0x01, 'h'};
    static const unsigned char rst_stream1[] = {
        0x00, 0x00, 0x04, 0x03, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x08 /* CANCEL */
    };
    static const unsigned char headers_fast[] = {0x00, 0x00, 0x0c, 0x01, 0x05, 0x00,
                                                 0x00, 0x00, 0x03, 0x82, 0x87, 0x04,
                                                 0x05, '/',  'f',  'a',  's',  't', 0x01, 0x01, 'h'};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, headers_slow, sizeof(headers_slow)) == 0);
    assert(ssl_write_all(client, rst_stream1, sizeof(rst_stream1)) == 0);
    assert(ssl_write_all(client, headers_fast, sizeof(headers_fast)) == 0);

    /* Read well past the worker's 50ms delay: no frame for stream 1 may
     * appear, the connection stays healthy, and stream 3 is answered. */
    bool saw_stream3 = false;
    char data_buf3[64] = {0};
    struct timeval tv = {.tv_sec = 0, .tv_usec = 500 * 1000};
    assert(setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);
    for (int i = 0; i < 64; ++i) {
        unsigned char hdr[9];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break; /* idle: timeout */
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        uint8_t type = hdr[3];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        assert(stream_id != 1); /* cancelled stream must never be answered */
        unsigned char payload[4096] = {0};
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);
        if (type == 0x0 && stream_id == 3) {
            size_t body_len = 0;
            assert(http2_read_seq_payload(payload, len, data_buf3, sizeof(data_buf3), &body_len));
            saw_stream3 = true;
        }
    }

    assert(saw_stream3);
    assert(strcmp(data_buf3, "fast ok") == 0);

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);

    pthread_join(tid, NULL);
    assert(server_ctx.result.errtype == CWIST_ERR_INT16);
    assert(server_ctx.result.error.err_i16 == 0);
    printf("Passed HTTP/2 async defer RST drop.\n");
}

/* Bumped on the handler pool threads, read on the test thread. */
static atomic_int http2_request_count;

static void http2_counting_handler(void *user_ctx, cwist_http_request *req,
                                   cwist_http_response *res) {
    http2_request_count++;
    http2_test_handler(user_ctx, req, res);
}

static void test_http2_request_validation(void) {
    static const unsigned char unknown_pseudo[] = {0, 6, ':', 'b', 'o', 'g', 'u', 's', 1, '1'};
    static const unsigned char uppercase[] = {0, 3, 'F', 'o', 'o', 1, 'x'};
    static const unsigned char connection[] = {0,   10,  'c', 'o', 'n', 'n', 'e', 'c', 't',
                                               'i', 'o', 'n', 5,   'c', 'l', 'o', 's', 'e'};
    static const unsigned char length_one[] = {0,   14,  'c', 'o', 'n', 't', 'e', 'n', 't',
                                               '-', 'l', 'e', 'n', 'g', 't', 'h', 1,   '1'};
    static const unsigned char length_zero[] = {0,   14,  'c', 'o', 'n', 't', 'e', 'n', 't',
                                                '-', 'l', 'e', 'n', 'g', 't', 'h', 1,   '0'};
    static const unsigned char negative_length[] = {
        0, 14, 'c', 'o', 'n', 't', 'e', 'n', 't', '-', 'l', 'e', 'n', 'g', 't', 'h', 2, '-', '1'};
    static const unsigned char valid_te[] = {0,   2,   't', 'e', 8,   't', 'r',
                                             'a', 'i', 'l', 'e', 'r', 's'};
    static const unsigned char duplicate_zero[sizeof(length_zero) * 2] = {
        0, 14, 'c', 'o', 'n', 't', 'e', 'n', 't', '-', 'l', 'e', 'n', 'g', 't', 'h', 1, '0',
        0, 14, 'c', 'o', 'n', 't', 'e', 'n', 't', '-', 'l', 'e', 'n', 'g', 't', 'h', 1, '0'};
    static const unsigned char duplicate_mismatch[sizeof(length_zero) + sizeof(length_one)] = {
        0, 14, 'c', 'o', 'n', 't', 'e', 'n', 't', '-', 'l', 'e', 'n', 'g', 't', 'h', 1, '0',
        0, 14, 'c', 'o', 'n', 't', 'e', 'n', 't', '-', 'l', 'e', 'n', 'g', 't', 'h', 1, '1'};
    static const struct {
        const unsigned char *extra;
        size_t extra_len;
        bool include_scheme;
        bool valid;
        const char *body;
    } cases[] = {
        {unknown_pseudo, sizeof(unknown_pseudo), true, false, NULL},
        {uppercase, sizeof(uppercase), true, false, NULL},
        {connection, sizeof(connection), true, false, NULL},
        {NULL, 0, false, false, NULL},
        {length_one, sizeof(length_one), true, false, NULL},
        {valid_te, sizeof(valid_te), true, true, NULL},
        {duplicate_zero, sizeof(duplicate_zero), true, true, NULL},
        {duplicate_mismatch, sizeof(duplicate_mismatch), true, false, NULL},
        {negative_length, sizeof(negative_length), true, false, NULL},
        {NULL, 0, true, true, NULL},
        {length_one, sizeof(length_one), true, true, "x"},
    };

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct timeval timeout = {.tv_sec = 3};
    assert(setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    http2_request_count = 0;
    test_http2_server_ctx server_ctx = {.fd = sv[0],
                                        .result = make_error(CWIST_ERR_INT16),
                                        .handler = http2_counting_handler,
                                        .standard_data = true};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings[] = {0, 0, 0, 4, 0, 0, 0, 0, 0};
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings, sizeof(settings)) == 0);

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        unsigned char frame[128] = {0};
        size_t body_len = (cases[i].include_scheme ? 3 : 2) + 3 + cases[i].extra_len;
        frame[0] = (unsigned char)(body_len >> 16);
        frame[1] = (unsigned char)(body_len >> 8);
        frame[2] = (unsigned char)body_len;
        frame[3] = 0x01;
        frame[4] = cases[i].body ? 0x04 : 0x05;
        uint32_t stream_id = (uint32_t)(i * 2 + 1);
        frame[7] = (unsigned char)(stream_id >> 8);
        frame[8] = (unsigned char)stream_id;
        size_t off = 9;
        frame[off++] = cases[i].body ? 0x83 : 0x82;
        if (cases[i].include_scheme) frame[off++] = 0x87;
        frame[off++] = 0x84;
        frame[off++] = 0x01;
        frame[off++] = 0x01;
        frame[off++] = 'h';
        if (cases[i].extra_len) {
            memcpy(frame + off, cases[i].extra, cases[i].extra_len);
            off += cases[i].extra_len;
        }
        assert(off == 9 + body_len);
        assert(ssl_write_all(client, frame, off) == 0);
        if (cases[i].body) {
            assert(strlen(cases[i].body) == 1);
            unsigned char data_frame[10] = {0,
                                            0,
                                            1,
                                            0,
                                            1,
                                            0,
                                            0,
                                            (unsigned char)(stream_id >> 8),
                                            (unsigned char)stream_id,
                                            cases[i].body[0]};
            assert(ssl_write_all(client, data_frame, sizeof(data_frame)) == 0);
        }

        bool completed = false;
        for (int j = 0; j < 32 && !completed; j++) {
            unsigned char hdr[9];
            assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
            uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
            unsigned char payload[4096];
            assert(len < sizeof(payload));
            if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);
            uint32_t id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                          ((uint32_t)hdr[7] << 8) | hdr[8];
            if (id != stream_id) continue;
            if (hdr[3] == 0x03) {
                assert(!cases[i].valid);
                assert(len == 4 && payload[3] == 0x01);
                completed = true;
            } else if (hdr[3] == 0x00) {
                assert(cases[i].valid);
                completed = true;
            }
        }
        assert(completed);
    }
    assert(http2_request_count == 4);
    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    pthread_join(tid, NULL);
}

static void test_http2_nul_query_rejected(void) {
    /* #1701: HTTP/2 must reject %00 in :path query with RST_STREAM
     * (PROTOCOL_ERROR), matching HTTP/1.1 and HTTP/3. */
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const char bad_path[] = "/items?role=user%00admin";
    unsigned char headers[64];
    size_t off = 0;
    headers[off++] = 0x82; /* :method GET */
    headers[off++] = 0x87; /* :scheme https */
    headers[off++] = 0x04; /* :path literal without indexing */
    headers[off++] = (unsigned char)strlen(bad_path);
    memcpy(headers + off, bad_path, strlen(bad_path));
    off += strlen(bad_path);
    headers[off++] = 0x01; /* :authority h */
    headers[off++] = 0x01;
    headers[off++] = 'h';

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    http2_request_count = 0;
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_counting_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    test_http2_write_frame(client, 0x1, 0x5, 1, headers, off);

    bool got_rst = false;
    for (int i = 0; i < 20 && !got_rst; i++) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = ((uint32_t)(hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x03 && stream_id == 1) {
            assert(len == 4 && payload[3] == 0x01); /* H2_ERR_PROTOCOL_ERROR */
            got_rst = true;
        }
    }
    assert(got_rst);
    assert(http2_request_count == 0);
    test_http2_stop_client(client, sv[1], tid);
}

static void test_http2_closed_stream_reuse(bool after_higher_stream) {
    printf("Testing HTTP/2 closed stream ID reuse rejection...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct timeval timeout = {.tv_sec = 3};
    assert(setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);

    http2_request_count = 0;
    test_http2_server_ctx server_ctx = {
        .fd = sv[0], .result = make_error(CWIST_ERR_INT16), .handler = http2_counting_handler};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    static const unsigned char headers_stream1[] = {0x00, 0x00, 0x06, 0x01, 0x05, 0x00,
                                                    0x00, 0x00, 0x01, 0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    static const unsigned char headers_stream3[] = {0x00, 0x00, 0x0b, 0x01, 0x05, 0x00,
                                                    0x00, 0x00, 0x03, 0x82, 0x87, 0x04,
                                                    0x04, '/',  't',  'w',  'o', 0x01, 0x01, 'h'};
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, headers_stream1, sizeof(headers_stream1)) == 0);
    if (after_higher_stream)
        assert(ssl_write_all(client, headers_stream3, sizeof(headers_stream3)) == 0);
    /* Handlers run on handler threads, so a stream stays half-closed
     * (remote) until its response is out; there a second HEADERS is a
     * STREAM_CLOSED stream error. Reuse the ID only once it is closed. */
    int open_streams = after_higher_stream ? 2 : 1;
    for (int i = 0; i < 32 && open_streams > 0; ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        unsigned char payload[4096];
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);
        uint32_t sid = ((uint32_t)(hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                       ((uint32_t)hdr[7] << 8) | hdr[8];
        if ((hdr[3] == 0x00 || hdr[3] == 0x01) && (hdr[4] & 0x01) && (sid == 1 || sid == 3))
            open_streams--;
    }
    assert(open_streams == 0);
    assert(ssl_write_all(client, headers_stream1, sizeof(headers_stream1)) == 0);

    bool saw_goaway = false;
    uint32_t goaway_err = 0;
    for (int i = 0; i < 32 && !saw_goaway; ++i) {
        unsigned char hdr[9];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        unsigned char payload[4096];
        assert(len < sizeof(payload));
        if (len > 0 && ssl_read_exact(client, payload, len) != 0) break;
        if (hdr[3] == 0x07) {
            assert(len >= 8);
            goaway_err = ((uint32_t)payload[4] << 24) | ((uint32_t)payload[5] << 16) |
                         ((uint32_t)payload[6] << 8) | payload[7];
            saw_goaway = true;
        }
    }

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    pthread_join(tid, NULL);

    assert(saw_goaway);
    assert(goaway_err == 0x1);
    assert(http2_request_count == (after_higher_stream ? 2 : 1));
    printf("Passed HTTP/2 closed stream ID reuse rejection.\n");
}

static void test_http2_lower_stream_trailers(void) {
    printf("Testing HTTP/2 trailers on an open lower stream...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct timeval timeout = {.tv_sec = 3};
    assert(setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);

    http2_request_count = 0;
    test_http2_server_ctx server_ctx = {
        .fd = sv[0], .result = make_error(CWIST_ERR_INT16), .handler = http2_counting_handler};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    static const unsigned char headers_stream1[] = {0x00, 0x00, 0x06, 0x01, 0x04, 0x00,
                                                    0x00, 0x00, 0x01, 0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    static const unsigned char headers_stream3[] = {0x00, 0x00, 0x0b, 0x01, 0x05, 0x00,
                                                    0x00, 0x00, 0x03, 0x82, 0x87, 0x04,
                                                    0x04, '/',  't',  'w',  'o', 0x01, 0x01, 'h'};
    static const unsigned char trailers_stream1[] = {0x00, 0x00, 0x05, 0x01, 0x05, 0x00, 0x00,
                                                     0x00, 0x01, 0x00, 0x01, 'x',  0x01, 'y'};
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, headers_stream1, sizeof(headers_stream1)) == 0);
    assert(ssl_write_all(client, headers_stream3, sizeof(headers_stream3)) == 0);
    assert(ssl_write_all(client, trailers_stream1, sizeof(trailers_stream1)) == 0);

    bool saw_stream1 = false;
    bool saw_stream3 = false;
    for (int i = 0; i < 32 && (!saw_stream1 || !saw_stream3); ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[4096];
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);
        assert(hdr[3] != 0x07);
        if (hdr[3] == 0x00 && stream_id == 1) saw_stream1 = true;
        if (hdr[3] == 0x00 && stream_id == 3) saw_stream3 = true;
    }

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    pthread_join(tid, NULL);

    assert(saw_stream1);
    assert(saw_stream3);
    assert(http2_request_count == 2);
    printf("Passed HTTP/2 trailers on an open lower stream.\n");
}

static void test_http2_continuation_interleave(const unsigned char *frame, size_t frame_len) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct timeval timeout = {.tv_sec = 3};
    assert(setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);

    http2_request_count = 0;
    test_http2_server_ctx server_ctx = {
        .fd = sv[0], .result = make_error(CWIST_ERR_INT16), .handler = http2_counting_handler};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    static const unsigned char partial_headers[] = {0x00, 0x00, 0x01, 0x01, 0x01,
                                                    0x00, 0x00, 0x00, 0x01, 0x82};
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, partial_headers, sizeof(partial_headers)) == 0);
    assert(ssl_write_all(client, frame, frame_len) == 0);

    bool saw_goaway = false;
    bool saw_ping_ack = false;
    uint32_t goaway_err = 0;
    for (int i = 0; i < 32 && !saw_goaway; ++i) {
        unsigned char hdr[9];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        unsigned char payload[4096];
        assert(len < sizeof(payload));
        if (len > 0 && ssl_read_exact(client, payload, len) != 0) break;
        if (hdr[3] == 0x06 && (hdr[4] & 0x01)) saw_ping_ack = true;
        if (hdr[3] == 0x07) {
            assert(len >= 8);
            goaway_err = ((uint32_t)payload[4] << 24) | ((uint32_t)payload[5] << 16) |
                         ((uint32_t)payload[6] << 8) | payload[7];
            saw_goaway = true;
        }
    }

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    pthread_join(tid, NULL);
    assert(saw_goaway && goaway_err == 0x1);
    assert(!saw_ping_ack);
    assert(http2_request_count == 0);
}

static size_t http2_request_body_size;
static unsigned char http2_request_body[32];

static void http2_body_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)user_ctx;
    http2_request_count++;
    http2_request_body_size = req->body->size;
    assert(http2_request_body_size <= sizeof(http2_request_body));
    if (http2_request_body_size > 0)
        memcpy(http2_request_body, req->body->data, http2_request_body_size);
    cwist_sstring_assign(res->body, "h2 ok");
}

static void test_http2_padded_data(const unsigned char *data, size_t data_len, uint8_t flags,
                                   bool final_empty, bool expect_goaway,
                                   const unsigned char *expected_body, size_t expected_len) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct timeval timeout = {.tv_sec = 3};
    assert(setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);

    http2_request_count = 0;
    http2_request_body_size = 0;
    test_http2_server_ctx server_ctx = {.fd = sv[0],
                                        .result = make_error(CWIST_ERR_INT16),
                                        .handler = http2_body_handler,
                                        .standard_data = true};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0, 0, 0, 4, 0, 0, 0, 0, 0};
    static const unsigned char headers_frame[] = {0, 0, 6, 1, 4, 0, 0, 0, 1, 0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    unsigned char data_header[] = {(unsigned char)(data_len >> 16),
                                   (unsigned char)(data_len >> 8),
                                   (unsigned char)data_len,
                                   0,
                                   flags,
                                   0,
                                   0,
                                   0,
                                   1};
    static const unsigned char empty_final[] = {0, 0, 0, 0, 1, 0, 0, 0, 1};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, headers_frame, sizeof(headers_frame)) == 0);
    assert(ssl_write_all(client, data_header, sizeof(data_header)) == 0);
    if (data_len > 0) assert(ssl_write_all(client, data, data_len) == 0);
    if (final_empty) assert(ssl_write_all(client, empty_final, sizeof(empty_final)) == 0);

    bool saw_data = false;
    bool saw_goaway = false;
    uint32_t goaway_err = 0;
    for (int i = 0; i < 32 && !saw_data && !saw_goaway; ++i) {
        unsigned char hdr[9];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        unsigned char payload[4096];
        assert(len < sizeof(payload));
        if (len > 0 && ssl_read_exact(client, payload, len) != 0) break;
        if (hdr[3] == 0) saw_data = true;
        if (hdr[3] == 0x07) {
            assert(len >= 8);
            goaway_err = ((uint32_t)payload[4] << 24) | ((uint32_t)payload[5] << 16) |
                         ((uint32_t)payload[6] << 8) | payload[7];
            saw_goaway = true;
        }
    }

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    pthread_join(tid, NULL);
    if (expect_goaway) {
        assert(saw_goaway && goaway_err == 1);
        assert(!saw_data && http2_request_count == 0);
    } else {
        assert(saw_data && !saw_goaway && http2_request_count == 1);
        assert(http2_request_body_size == expected_len);
        assert(memcmp(http2_request_body, expected_body, expected_len) == 0);
    }
}

static void test_http2_malformed_headers_padding(void) {
    static const unsigned char oversized_pad[] = {0, 0, 3, 1, 0x08, 0, 0, 0, 1, 4, 'h', 'i'};
    static const unsigned char short_priority[] = {0, 0, 2, 1, 0x20, 0, 0, 0, 1, 'h', 'i'};
    const unsigned char *frames[] = {oversized_pad, short_priority};
    const size_t frame_lens[] = {sizeof(oversized_pad), sizeof(short_priority)};

    for (size_t test = 0; test < 2; test++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        test_http2_server_ctx server_ctx = {
            .fd = sv[0], .result = make_error(CWIST_ERR_INT16), .handler = http2_test_handler};
        pthread_t tid;
        assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

        SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
        assert(client_ctx != NULL);
        SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
        SSL *client = SSL_new(client_ctx);
        assert(client != NULL);
        assert(SSL_set_fd(client, sv[1]) == 1);
        assert(SSL_connect(client) == 1);

        static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        static const unsigned char settings[] = {0, 0, 0, 4, 0, 0, 0, 0, 0};
        assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
        assert(ssl_write_all(client, settings, sizeof(settings)) == 0);
        assert(ssl_write_all(client, frames[test], frame_lens[test]) == 0);

        bool saw_goaway = false;
        for (int i = 0; i < 16 && !saw_goaway; ++i) {
            unsigned char hdr[9];
            if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
            uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
            unsigned char payload[4096];
            assert(len < sizeof(payload));
            if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);
            if (hdr[3] == 0x07) {
                assert(len >= 8);
                uint32_t err = ((uint32_t)payload[4] << 24) | ((uint32_t)payload[5] << 16) |
                               ((uint32_t)payload[6] << 8) | payload[7];
                assert(err == 0x1);
                saw_goaway = true;
            }
        }
        assert(saw_goaway);
        SSL_shutdown(client);
        SSL_free(client);
        SSL_CTX_free(client_ctx);
        close(sv[1]);
        pthread_join(tid, NULL);
    }
    printf("Passed HTTP/2 malformed HEADERS padding and priority rejection.\n");
}

static void http2_pacing_handler(void *user_ctx, cwist_http_request *req,
                                 cwist_http_response *res) {
    (void)user_ctx;
    if (strcmp(req->path->data, "/big1") == 0) {
        size_t body_len = 32 * 1024 * 1024;
        char *buf = malloc(body_len);
        assert(buf != NULL);
        memset(buf, 'A', body_len);
        cwist_sstring_assign_len(res->body, buf, body_len);
        free(buf);
        return;
    }
    cwist_sstring_assign(res->body, "ok");
}

static void test_http2_pacing_does_not_block_streams(void) {
    printf("Testing HTTP/2 independent pacing progress...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct timeval timeout = {.tv_sec = 60};
    assert(setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);

    test_http2_server_ctx server_ctx = {.fd = sv[0],
                                        .result = make_error(CWIST_ERR_INT16),
                                        .handler = http2_pacing_handler,
                                        .standard_data = true};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0, 0, 0, 4, 0, 0, 0, 0, 0};
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);

    unsigned char ping_ack[17] = {0, 0, 8, 6, 1, 0, 0, 0, 0};
    bool got_ping = false;
    for (int i = 0; i < 16 && !got_ping; ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        unsigned char payload[4096];
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 6 && !(hdr[4] & 1)) {
            assert(len == 8);
            memcpy(ping_ack + 9, payload, 8);
            got_ping = true;
        }
    }
    assert(got_ping);
    struct timespec rtt_delay = {.tv_sec = 0, .tv_nsec = 100000000};
    nanosleep(&rtt_delay, NULL);

    static const unsigned char large_settings[] = {0, 0, 6, 4,    0,    0,    0,   0,
                                                   0, 0, 4, 0x7f, 0xff, 0xff, 0xff};
    static const unsigned char large_window[] = {0, 0, 4, 8, 0, 0, 0, 0, 0, 0x7f, 0xff, 0, 0};
    static const unsigned char headers_big[] = {0,    0,    12,   1, 5,   0,   0,   0,   1,
                                                0x82, 0x87, 0x04, 5, '/', 'b', 'i', 'g', '1', 0x01, 0x01, 'h'};
    static const unsigned char headers_small[] = {0, 0, 6, 1, 5, 0, 0, 0, 3, 0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    assert(ssl_write_all(client, ping_ack, sizeof(ping_ack)) == 0);
    assert(ssl_write_all(client, large_settings, sizeof(large_settings)) == 0);
    assert(ssl_write_all(client, large_window, sizeof(large_window)) == 0);
    assert(ssl_write_all(client, headers_big, sizeof(headers_big)) == 0);
    assert(ssl_write_all(client, headers_small, sizeof(headers_small)) == 0);

    bool big_done = false;
    bool small_done = false;
    bool small_finished_first = false;
    size_t big_bytes = 0;
    for (int i = 0; i < 1000000 && (!big_done || !small_done); ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t stream_id = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                             ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[17000];
        assert(len < sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0 && stream_id == 1) {
            big_bytes += len;
            big_done = (hdr[4] & 1) != 0;
        }
        if (hdr[3] == 0 && stream_id == 3) {
            assert(len == 2 && memcmp(payload, "ok", 2) == 0);
            small_done = (hdr[4] & 1) != 0;
            if (small_done && !big_done) small_finished_first = true;
        }
    }

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    pthread_join(tid, NULL);
    assert(small_done && big_done);
    assert(small_finished_first);
    assert(big_bytes == 32 * 1024 * 1024);
    printf("Passed HTTP/2 independent pacing progress.\n");
}

static void test_http2_data_frame_size(size_t data_len, bool oversized) {
    printf("Testing HTTP/2 %zu-byte DATA frame...\n", data_len);
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct timeval timeout = {.tv_sec = 3};
    assert(setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);

    http2_request_count = 0;
    test_http2_server_ctx server_ctx = {
        .fd = sv[0], .result = make_error(CWIST_ERR_INT16), .handler = http2_counting_handler};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    static const unsigned char headers_frame[] = {0x00, 0x00, 0x06, 0x01, 0x04, 0x00,
                                                  0x00, 0x00, 0x01, 0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    unsigned char data_header[] = {(unsigned char)(data_len >> 16),
                                   (unsigned char)(data_len >> 8),
                                   (unsigned char)data_len,
                                   0x00,
                                   0x01,
                                   0x00,
                                   0x00,
                                   0x00,
                                   0x01};
    unsigned char *data = malloc(data_len);
    assert(data != NULL);
    memset(data, 'a', data_len);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, headers_frame, sizeof(headers_frame)) == 0);
    assert(ssl_write_all(client, data_header, sizeof(data_header)) == 0);
    /* An oversized frame is rejected at its header, so the server may close
     * before the payload is fully written. */
    int data_rc = ssl_write_all(client, data, data_len);
    assert(oversized || data_rc == 0);
    free(data);

    bool saw_data = false;
    bool saw_goaway = false;
    uint32_t goaway_err = 0;
    for (int i = 0; i < 32 && !saw_data && !saw_goaway; ++i) {
        unsigned char hdr[9];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        unsigned char payload[4096];
        assert(len < sizeof(payload));
        if (len > 0 && ssl_read_exact(client, payload, len) != 0) break;
        if (hdr[3] == 0x00) saw_data = true;
        if (hdr[3] == 0x07) {
            assert(len >= 8);
            goaway_err = ((uint32_t)payload[4] << 24) | ((uint32_t)payload[5] << 16) |
                         ((uint32_t)payload[6] << 8) | payload[7];
            saw_goaway = true;
        }
    }

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    pthread_join(tid, NULL);
    if (oversized) {
        assert(saw_goaway && goaway_err == 0x6);
        assert(!saw_data && http2_request_count == 0);
    } else {
        assert(saw_data && !saw_goaway);
        assert(http2_request_count == 1);
    }
    printf("Passed HTTP/2 %zu-byte DATA frame.\n", data_len);
}

/* Sends one 16,385-byte frame of @p type on stream 1, then a valid request on
 * stream 3. A peer SETTINGS_MAX_FRAME_SIZE only limits what CWIST sends, so
 * raising it must not let an oversized inbound frame through. */
static void test_http2_oversized_frame(uint8_t type, bool raise_peer_max) {
    printf("Testing HTTP/2 oversized frame type 0x%02x (peer max %s)...\n", type,
           raise_peer_max ? "raised" : "default");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct timeval timeout = {.tv_sec = 3};
    assert(setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);

    http2_request_count = 0;
    test_http2_server_ctx server_ctx = {
        .fd = sv[0], .result = make_error(CWIST_ERR_INT16), .handler = http2_counting_handler};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_default[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                     0x00, 0x00, 0x00, 0x00};
    /* SETTINGS_MAX_FRAME_SIZE = 1 MiB. */
    static const unsigned char settings_raised[] = {0x00, 0x00, 0x06, 0x04, 0x00, 0x00, 0x00, 0x00,
                                                    0x00, 0x00, 0x05, 0x00, 0x10, 0x00, 0x00};
    static const unsigned char headers_stream3[] = {0x00, 0x00, 0x06, 0x01, 0x05, 0x00,
                                                    0x00, 0x00, 0x03, 0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    const size_t frame_len = 16385;
    unsigned char *frame = calloc(1, 9 + frame_len);
    assert(frame != NULL);
    frame[0] = (unsigned char)(frame_len >> 16);
    frame[1] = (unsigned char)(frame_len >> 8);
    frame[2] = (unsigned char)frame_len;
    frame[3] = type;
    frame[8] = 0x01;
    if (type == 0x01) {
        /* END_STREAM|END_HEADERS GET / plus one literal header whose value
         * fills the rest of the frame, so the block decodes if accepted. */
        static const char name[] = "x-pad";
        frame[4] = 0x05;
        unsigned char *p = frame + 9;
        *p++ = 0x82;
        *p++ = 0x87;
        *p++ = 0x84;
        *p++ = 0x00;
        *p++ = (unsigned char)(sizeof(name) - 1);
        memcpy(p, name, sizeof(name) - 1);
        p += sizeof(name) - 1;
        size_t value_len = frame_len - (size_t)(p - (frame + 9)) - 3;
        size_t rest = value_len - 127;
        *p++ = 0x7f;
        *p++ = (unsigned char)((rest & 0x7f) | 0x80);
        *p++ = (unsigned char)(rest >> 7);
        assert(rest >> 7 < 0x80);
        memset(p, 'a', value_len);
        assert((size_t)(p + value_len - (frame + 9)) == frame_len);
    }

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    if (raise_peer_max)
        assert(ssl_write_all(client, settings_raised, sizeof(settings_raised)) == 0);
    else
        assert(ssl_write_all(client, settings_default, sizeof(settings_default)) == 0);
    /* The server may stop reading at the oversized frame header, so the rest
     * of the flight is allowed to fail; the verdict comes from what it sent. */
    (void)(ssl_write_all(client, frame, 9 + frame_len) == 0 &&
           ssl_write_all(client, headers_stream3, sizeof(headers_stream3)) == 0);
    free(frame);

    bool saw_response = false;
    bool saw_goaway = false;
    uint32_t goaway_err = 0;
    for (int i = 0; i < 32 && !saw_response && !saw_goaway; ++i) {
        unsigned char hdr[9];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        unsigned char payload[4096];
        assert(len < sizeof(payload));
        if (len > 0 && ssl_read_exact(client, payload, len) != 0) break;
        if (hdr[3] == 0x00 || hdr[3] == 0x01) saw_response = true;
        if (hdr[3] == 0x07) {
            assert(len >= 8);
            goaway_err = ((uint32_t)payload[4] << 24) | ((uint32_t)payload[5] << 16) |
                         ((uint32_t)payload[6] << 8) | payload[7];
            saw_goaway = true;
        }
    }

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    pthread_join(tid, NULL);
    assert(saw_goaway && goaway_err == 0x6);
    assert(!saw_response && http2_request_count == 0);
    printf("Passed HTTP/2 oversized frame type 0x%02x rejection.\n", type);
}

/**
 * @brief RFC 7540 section 6.5: a SETTINGS ack with a non-empty payload is a
 * connection error of type FRAME_SIZE_ERROR.
 *
 * The client completes the preface with a valid empty SETTINGS frame, then
 * sends an ACK carrying a 6-byte payload.  The server must answer with
 * GOAWAY(FRAME_SIZE_ERROR) instead of ignoring the ack.
 */
static void test_http2_settings_ack_payload(void) {
    printf("Testing HTTP/2 SETTINGS ACK with non-empty payload...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {.fd = sv[0], .result = make_error(CWIST_ERR_INT16)};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    /* SETTINGS ACK (flag 0x1) with a 6-byte payload: header + one entry. */
    static const unsigned char settings_ack_with_payload[] = {
        0x00, 0x00, 0x06, 0x04, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x64};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, settings_ack_with_payload, sizeof(settings_ack_with_payload)) ==
           0);

    bool saw_goaway = false;
    uint32_t goaway_err = 0xffffffffu;
    for (int i = 0; i < 16 && !saw_goaway; ++i) {
        unsigned char hdr[9];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        unsigned char payload[64];
        assert(len <= sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x07 && len >= 8) {
            goaway_err = ((uint32_t)payload[4] << 24) | ((uint32_t)payload[5] << 16) |
                         ((uint32_t)payload[6] << 8) | payload[7];
            saw_goaway = true;
        }
    }

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    pthread_join(tid, NULL);
    assert(saw_goaway && goaway_err == 0x6);
    printf("Passed HTTP/2 SETTINGS ACK payload rejection.\n");
}

/**
 * @brief RFC 9113 section 6.9.2: when SETTINGS_INITIAL_WINDOW_SIZE causes a
 * stream flow-control window to exceed 2^31 - 1, the sender MUST treat this
 * as a stream error or connection error of type FLOW_CONTROL_ERROR.
 */
static void test_http2_settings_initial_window_size_overflow(void) {
    printf("Testing HTTP/2 SETTINGS_INITIAL_WINDOW_SIZE window overflow...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {.fd = sv[0], .result = make_error(CWIST_ERR_INT16)};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    /* Open stream 1 with HEADERS (flag 0x04 END_HEADERS, stream remains open) */
    static const unsigned char headers_stream1[] = {0x00, 0x00, 0x06, 0x01, 0x04, 0x00,
                                                   0x00, 0x00, 0x01, 0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    /* WINDOW_UPDATE on stream 1: increment 2147418112 (0x7fff0000)
     * Initial window is 65535, so 65535 + 2147418112 = 2147483647 (CWIST_HTTP2_MAX_WINDOW) */
    static const unsigned char window_update_stream1[] = {
        0x00, 0x00, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00, 0x01, 0x7f, 0xff, 0x00, 0x00};
    /* SETTINGS: SETTINGS_INITIAL_WINDOW_SIZE = 65536 (delta = +1 relative to default 65535)
     * 2147483647 + 1 = 2147483648 > 2^31 - 1, which must trigger FLOW_CONTROL_ERROR */
    static const unsigned char settings_initial_window[] = {
        0x00, 0x00, 0x06, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x01, 0x00, 0x00};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, headers_stream1, sizeof(headers_stream1)) == 0);
    assert(ssl_write_all(client, window_update_stream1, sizeof(window_update_stream1)) == 0);
    assert(ssl_write_all(client, settings_initial_window, sizeof(settings_initial_window)) == 0);

    bool saw_goaway = false;
    uint32_t goaway_err = 0xffffffffu;
    for (int i = 0; i < 16 && !saw_goaway; ++i) {
        unsigned char hdr[9];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        unsigned char payload[64];
        assert(len <= sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x07 && len >= 8) {
            goaway_err = ((uint32_t)payload[4] << 24) | ((uint32_t)payload[5] << 16) |
                         ((uint32_t)payload[6] << 8) | payload[7];
            saw_goaway = true;
        }
    }

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    pthread_join(tid, NULL);
    assert(saw_goaway && goaway_err == 0x3);
    printf("Passed HTTP/2 SETTINGS_INITIAL_WINDOW_SIZE window overflow.\n");
}

static void test_http2_goaway_nonzero_stream(void) {
    printf("Testing HTTP/2 GOAWAY on a nonzero stream...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {.fd = sv[0], .result = make_error(CWIST_ERR_INT16)};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    static const unsigned char goaway_on_stream[] = {0x00, 0x00, 0x08, 0x07, 0x00, 0x00,
                                                     0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
                                                     0x00, 0x00, 0x00, 0x00, 0x00};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, goaway_on_stream, sizeof(goaway_on_stream)) == 0);

    bool saw_goaway = false;
    uint32_t goaway_err = 0xffffffffu;
    for (int i = 0; i < 16 && !saw_goaway; ++i) {
        unsigned char hdr[9];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        unsigned char payload[64];
        assert(len <= sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x07 && len >= 8) {
            goaway_err = ((uint32_t)payload[4] << 24) | ((uint32_t)payload[5] << 16) |
                         ((uint32_t)payload[6] << 8) | payload[7];
            saw_goaway = true;
        }
    }

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    pthread_join(tid, NULL);
    assert(saw_goaway && goaway_err == 0x1);
    printf("Passed HTTP/2 GOAWAY stream validation.\n");
}

static void test_http2_empty_headers_frame(void) {
    printf("Testing HTTP/2 empty HEADERS frame...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    test_http2_server_ctx server_ctx = {.fd = sv[0], .result = make_error(CWIST_ERR_INT16)};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL);
    assert(SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_connect(client) == 1);

    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_frame[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    static const unsigned char empty_headers[] = {0x00, 0x00, 0x00, 0x01, 0x04,
                                                  0x00, 0x00, 0x00, 0x01};

    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_frame, sizeof(settings_frame)) == 0);
    assert(ssl_write_all(client, empty_headers, sizeof(empty_headers)) == 0);

    unsigned char hdr[9];
    bool saw_reset = false;
    for (int i = 0; i < 16 && !saw_reset; ++i) {
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | (uint32_t)hdr[2];
        unsigned char payload[64];
        assert(len <= sizeof(payload));
        if (len > 0) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x03 && len == 4) saw_reset = true;
    }

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    pthread_join(tid, NULL);
    assert(saw_reset);
    printf("Passed HTTP/2 empty HEADERS handling.\n");
}

static void test_http2_control_frame_validation(void) {
    static const struct {
        uint8_t type;
        uint32_t stream_id;
        uint32_t len;
        uint32_t expected_error;
    } cases[] = {
        {0x03, 1, 3, 0x06}, /* short RST_STREAM: FRAME_SIZE_ERROR */
        {0x07, 0, 4, 0x06}, /* short GOAWAY: FRAME_SIZE_ERROR */
        {0x00, 2, 0, 0x01}, /* DATA on an idle even stream: PROTOCOL_ERROR */
        {0x08, 2, 4, 0x01}, /* WINDOW_UPDATE on an idle even stream */
    };
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings[] = {0, 0, 0, 4, 0, 0, 0, 0, 0};
    static const unsigned char payload[] = {0, 0, 0, 1};

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        test_http2_server_ctx server_ctx = {.fd = sv[0], .result = make_error(CWIST_ERR_INT16)};
        pthread_t tid;
        assert(pthread_create(&tid, NULL, http2_server_thread, &server_ctx) == 0);

        SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
        assert(client_ctx != NULL);
        SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
        SSL *client = SSL_new(client_ctx);
        assert(client != NULL);
        assert(SSL_set_fd(client, sv[1]) == 1);
        assert(SSL_connect(client) == 1);
        assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
        assert(ssl_write_all(client, settings, sizeof(settings)) == 0);

        unsigned char frame[13] = {0};
        frame[0] = (unsigned char)(cases[i].len >> 16);
        frame[1] = (unsigned char)(cases[i].len >> 8);
        frame[2] = (unsigned char)cases[i].len;
        frame[3] = cases[i].type;
        frame[7] = (unsigned char)(cases[i].stream_id >> 8);
        frame[8] = (unsigned char)cases[i].stream_id;
        memcpy(frame + 9, payload, cases[i].len);
        assert(ssl_write_all(client, frame, 9 + cases[i].len) == 0);

        bool saw_goaway = false;
        for (int j = 0; j < 16 && !saw_goaway; j++) {
            unsigned char hdr[9], body[64];
            assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
            uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
            assert(len <= sizeof(body));
            if (len) assert(ssl_read_exact(client, body, len) == 0);
            if (hdr[3] == 0x07 && len >= 8) {
                uint32_t error = ((uint32_t)body[4] << 24) | ((uint32_t)body[5] << 16) |
                                 ((uint32_t)body[6] << 8) | body[7];
                assert(error == cases[i].expected_error);
                saw_goaway = true;
            }
        }
        assert(saw_goaway);
        SSL_shutdown(client);
        SSL_free(client);
        SSL_CTX_free(client_ctx);
        close(sv[1]);
        pthread_join(tid, NULL);
    }
    printf("Passed HTTP/2 control-frame size and idle-stream validation.\n");
}

/* Read frames until a HEADERS frame for @p stream_id arrives; copy its
 * payload into @p out and return the length (0 when none arrived). */
static size_t test_http2_read_headers(SSL *client, uint32_t stream_id, unsigned char *out,
                                      size_t cap) {
    for (int i = 0; i < 32; i++) {
        unsigned char hdr[9], payload[16384];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) return 0;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t sid = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                       ((uint32_t)hdr[7] << 8) | hdr[8];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        if (hdr[3] == 0x1 && sid == stream_id) {
            assert(len <= cap);
            memcpy(out, payload, len);
            return len;
        }
    }
    return 0;
}

static void http2_head_length_handler(void *user_ctx, cwist_http_request *req,
                                      cwist_http_response *res) {
    (void)user_ctx;
    if (strcmp(req->path->data, "/304") == 0) res->status_code = 304;
    cwist_http_header_add(&res->headers, "Content-Length", "12345");
}

/* RFC 9110 section 9.3.2: a HEAD response keeps the Content-Length the
 * application set for the representation; the empty body must not turn it
 * into content-length: 0 (#1532). A 304 keeps it too. */
static void test_http2_head_content_length(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    /* :method HEAD, :scheme https, :path /x, :authority h */
    static const unsigned char head_req[] = {0x02, 0x04, 'H', 'E',  'A',  'D', 0x87,
                                             0x04, 0x02, '/', 'x',  0x01, 0x01, 'h'};
    /* GET /304 */
    static const unsigned char get_304[] = {0x82, 0x87, 0x04, 0x04, '/', '3',
                                            '0',  '4',  0x01, 0x01, 'h'};
    /* literal content-length (static index 28) "12345" */
    static const unsigned char want[] = {0x0f, 0x0d, 0x05, '1', '2', '3', '4', '5'};
    const struct {
        const unsigned char *req;
        size_t len;
    } cases[] = {{head_req, sizeof(head_req)}, {get_304, sizeof(get_304)}};
    for (size_t c = 0; c < 2; c++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        test_http2_server_ctx server = {
            .fd = sv[0], .handler = http2_head_length_handler, .standard_data = true};
        pthread_t tid;
        SSL *client = test_http2_start_client(sv, &server, &tid);
        assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
        test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
        test_http2_write_frame(client, 0x1, 0x5, 1, cases[c].req, cases[c].len);
        unsigned char block[16384];
        size_t n = test_http2_read_headers(client, 1, block, sizeof(block));
        assert(n > 0);
        assert(memmem(block, n, want, sizeof(want)) != NULL);
        test_http2_stop_client(client, sv[1], tid);
    }
    printf("Passed HTTP/2 HEAD/304 Content-Length passthrough.\n");
}

/* Read frames until GOAWAY; return its error code, or UINT32_MAX when the
 * connection ended without one. */
static uint32_t test_http2_read_goaway(SSL *client) {
    for (int i = 0; i < 64; i++) {
        unsigned char hdr[9], body[16384];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) return UINT32_MAX;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        assert(len <= sizeof(body));
        if (len && ssl_read_exact(client, body, len) != 0) return UINT32_MAX;
        if (hdr[3] == 0x07 && len >= 8)
            return ((uint32_t)body[4] << 24) | ((uint32_t)body[5] << 16) |
                   ((uint32_t)body[6] << 8) | body[7];
    }
    return UINT32_MAX;
}

/* RFC 9113 section 4.3: a header block that fails HPACK decoding is a
 * connection error of type COMPRESSION_ERROR, on every path (#1533). */
static void test_http2_hpack_errors_are_compression_errors(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char idx_empty_table[] = {0x82, 0x87, 0x84, 0xc6};
    static const unsigned char idx_zero[] = {0x82, 0x87, 0x84, 0x80};
    static const unsigned char truncated[] = {0x82, 0x00, 0x05, 'a', 'b'};
    static const unsigned char huff_eos[] = {0x82, 0x00, 0x81, 0xff, 0x01, 'x'};
    static const unsigned char int_overflow[] = {0x82, 0xff, 0x80, 0xff, 0xff, 0xff, 0xff, 0x0f};
    const struct {
        const unsigned char *block;
        size_t len;
        int mode; /* 0 HEADERS, 1 via CONTINUATION, 2 on a refused stream */
    } cases[] = {
        {idx_empty_table, sizeof(idx_empty_table), 0},
        {idx_zero, sizeof(idx_zero), 0},
        {truncated, sizeof(truncated), 0},
        {huff_eos, sizeof(huff_eos), 0},
        {int_overflow, sizeof(int_overflow), 0},
        {idx_empty_table, sizeof(idx_empty_table), 1},
        {idx_empty_table, sizeof(idx_empty_table), 2},
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        test_http2_server_ctx server = {
            .fd = sv[0], .handler = http2_test_handler, .standard_data = true};
        pthread_t tid;
        SSL *client = test_http2_start_client(sv, &server, &tid);
        assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
        test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
        if (cases[c].mode == 1) {
            test_http2_write_frame(client, 0x1, 0x1, 1, cases[c].block, 1);
            test_http2_write_frame(client, 0x9, 0x4, 1, cases[c].block + 1, cases[c].len - 1);
        } else if (cases[c].mode == 2) {
            /* Stream 1 reset by us (bad pseudo-headers), then a block for
             * stream 1 again lands on the refused/decode-only path. */
            static const unsigned char no_path[] = {0x82, 0x87, 0x01, 0x01, 'h'};
            test_http2_write_frame(client, 0x1, 0x5, 1, no_path, sizeof(no_path));
            test_http2_write_frame(client, 0x1, 0x5, 1, cases[c].block, cases[c].len);
        } else {
            test_http2_write_frame(client, 0x1, 0x5, 1, cases[c].block, cases[c].len);
        }
        uint32_t err = test_http2_read_goaway(client);
        if (err != 0x9) fprintf(stderr, "case %zu: GOAWAY error %u\n", c, err);
        assert(err == 0x9);
        test_http2_stop_client(client, sv[1], tid);
    }
    printf("Passed HTTP/2 HPACK COMPRESSION_ERROR mapping.\n");
}

/* A block of one-byte references to a ~4 KiB dynamic entry expands by
 * ~4000x. Past CWIST_HTTP2_MAX_DECODED_HEADER_BYTES the connection is closed
 * with ENHANCE_YOUR_CALM instead of decoding (and resetting) frame after
 * frame, also when the block belongs to a refused stream (#1526). */
static void test_http2_hpack_expansion_limit(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    for (int refused = 0; refused < 2; refused++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        test_http2_server_ctx server = {
            .fd = sv[0], .handler = http2_test_handler, .standard_data = true};
        pthread_t tid;
        SSL *client = test_http2_start_client(sv, &server, &tid);
        assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
        test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);

        /* Stream 1 inserts x: a*4020 with incremental indexing. Its block
         * lacks :path and :authority, so the stream is reset, but the
         * insertion stands. */
        size_t insert_len = 7 + 4020;
        unsigned char *insert = malloc(insert_len);
        assert(insert != NULL);
        memcpy(insert, "\x82\x40\x01x\x7f\xb5\x1e", 7);
        memset(insert + 7, 'a', 4020);
        test_http2_write_frame(client, 0x1, 0x5, 1, insert, insert_len);
        free(insert);

        unsigned char amplified[16000];
        memset(amplified, 0xbe, sizeof(amplified));
        /* refused: stream 1 again (reset by us) takes the decode-only path. */
        test_http2_write_frame(client, 0x1, 0x5, refused ? 1 : 3, amplified, sizeof(amplified));
        uint32_t err = test_http2_read_goaway(client);
        if (err != 0xb) fprintf(stderr, "refused=%d: GOAWAY error %u\n", refused, err);
        assert(err == 0xb);
        test_http2_stop_client(client, sv[1], tid);
    }
    printf("Passed HTTP/2 HPACK expansion limit.\n");
}

static _Atomic int hook_trailer_end_seen;

static int test_http2_note_end(void *conn_ctx, void *stream_ctx, const unsigned char *data,
                               size_t len, int end_stream) {
    (void)conn_ctx;
    (void)stream_ctx;
    (void)data;
    (void)len;
    if (end_stream) atomic_store(&hook_trailer_end_seen, 1);
    return 0;
}

/* Request trailers (RFC 9113 section 8.1) on a stream a hook took (gRPC
 * client streaming) end the inbound flow instead of resetting the stream;
 * the trailer fields are still validated (#1535). Cases: valid trailers in
 * HEADERS, valid trailers split over CONTINUATION, a connection-specific
 * field (reset), a field not allowed in trailers (dropped, #1588). */
static void test_http2_hook_stream_request_trailers(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char headers[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    static const unsigned char data[] = {'x'};
    /* x-client-trailer: 1 (literal, new name) */
    static const unsigned char trailer[] = {0x00, 0x10, 'x', '-', 'c', 'l', 'i', 'e', 'n',
                                            't',  '-',  't', 'r', 'a', 'i', 'l', 'e', 'r',
                                            0x01, '1'};
    /* connection: x is connection-specific: malformed in any section */
    static const unsigned char bad_trailer[] = {0x00, 0x0a, 'c', 'o', 'n', 'n', 'e',
                                                'c',  't',  'i', 'o', 'n', 0x01, 'x'};
    /* content-length: 1 may not be a trailer: dropped, not a reset (#1588) */
    static const unsigned char dropped_trailer[] = {0x0f, 0x0d, 0x01, '1'};
    static const unsigned char ping[8] = {'t', 'r', 'a', 'i', 'l', 'e', 'r', 's'};
    for (int c = 0; c < 4; c++) {
        cwist_http2_stream_hooks hooks = {0};
        hooks.on_headers = test_http2_take_stream;
        hooks.on_data = test_http2_note_end;
        hooks.on_close = test_http2_close_stream;
        atomic_store(&hook_trailer_end_seen, 0);
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        test_http2_server_ctx server = {.fd = sv[0],
                                        .handler = http2_test_handler,
                                        .hooks = &hooks,
                                        .standard_data = true};
        pthread_t tid;
        SSL *client = test_http2_start_client(sv, &server, &tid);
        assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
        test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
        test_http2_write_frame(client, 0x1, 0x4, 1, headers, sizeof(headers));
        test_http2_write_frame(client, 0x0, 0, 1, data, sizeof(data));
        if (c == 0) {
            test_http2_write_frame(client, 0x1, 0x5, 1, trailer, sizeof(trailer));
        } else if (c == 1) {
            test_http2_write_frame(client, 0x1, 0x1, 1, trailer, 5);
            test_http2_write_frame(client, 0x9, 0x4, 1, trailer + 5, sizeof(trailer) - 5);
        } else if (c == 2) {
            test_http2_write_frame(client, 0x1, 0x5, 1, bad_trailer, sizeof(bad_trailer));
        } else {
            test_http2_write_frame(client, 0x1, 0x5, 1, dropped_trailer, sizeof(dropped_trailer));
        }
        test_http2_write_frame(client, 0x6, 0, 0, ping, sizeof(ping));

        bool acked = false, reset = false;
        for (int i = 0; i < 16 && !acked; i++) {
            unsigned char hdr[9], payload[4096];
            assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
            uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
            assert(len <= sizeof(payload));
            if (len) assert(ssl_read_exact(client, payload, len) == 0);
            assert(hdr[3] != 0x7);
            if (hdr[3] == 0x3) {
                assert(len == 4 && payload[3] == 0x1);
                reset = true;
            }
            if (hdr[3] == 0x6 && (hdr[4] & 0x1)) acked = true;
        }
        assert(acked);
        assert(reset == (c == 2));
        if (c != 2) assert(atomic_load(&hook_trailer_end_seen));
        test_http2_stop_client(client, sv[1], tid);
    }
    printf("Passed HTTP/2 request trailers on hook-taken streams.\n");
}

/* A pushed body larger than the peer's initial window waits for
 * WINDOW_UPDATE like any response instead of being cut and reset, and the
 * PUSH_PROMISE block opens with the dynamic table size update once the
 * client lowered SETTINGS_HEADER_TABLE_SIZE (#1534). */
static void test_http2_server_push_large_body(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char table_zero[] = {0, 1, 0, 0, 0, 0};
    static const unsigned char req[] = {0x82, 0x87, 0x04, 0x08, '/', 'b', 'i', 'g', 'p', 'u', 's',
                                        'h',  0x01, 0x01, 'h'};
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_push_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, table_zero, sizeof(table_zero));
    test_http2_write_frame(client, 0x1, 0x5, 1, req, sizeof(req));

    size_t pushed = 0;
    bool promise_prefixed = false, push_headers_prefixed = false, pushed_end = false,
         main_body = false, credited = false;
    for (int i = 0; i < 64 && !(pushed_end && main_body); i++) {
        unsigned char hdr[9], payload[16384];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t sid = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                       ((uint32_t)hdr[7] << 8) | hdr[8];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        assert(hdr[3] != 0x3 && hdr[3] != 0x7); /* no RST_STREAM, no GOAWAY */
        if (hdr[3] == 0x5) promise_prefixed = len > 4 && payload[4] == 0x20;
        if (hdr[3] == 0x1 && sid == 2) push_headers_prefixed = len > 0 && payload[0] == 0x20;
        if (hdr[3] == 0x0 && sid == 2) {
            pushed += len;
            if (hdr[4] & 0x1) pushed_end = true;
        }
        if (hdr[3] == 0x0 && sid == 1) {
            assert(len == 4 && memcmp(payload, "main", 4) == 0);
            main_body = true;
        }
        if (!credited && pushed >= 65535 - 4) {
            /* The connection window is spent: grant more on the connection
             * and on the promised stream. */
            static const unsigned char inc[] = {0x00, 0x10, 0x00, 0x00};
            test_http2_write_frame(client, 0x8, 0, 0, inc, sizeof(inc));
            test_http2_write_frame(client, 0x8, 0, 2, inc, sizeof(inc));
            credited = true;
        }
    }
    assert(promise_prefixed && push_headers_prefixed);
    assert(pushed == 100000 && pushed_end && main_body);
    test_http2_stop_client(client, sv[1], tid);
    printf("Passed HTTP/2 server push past the initial window.\n");
}

/* Send `frame` `total` times and return the GOAWAY error code that answers it,
 * or UINT32_MAX when the connection stays open (or closes without one).
 *
 * Sends in chunks, each ending in a PING, and reads up to its ACK (or the
 * GOAWAY) before writing more. The PING goes out in the same write as the
 * chunk: the budget can run out partway through a chunk, and a separate PING
 * write could then race the server's close (EPIPE). The server handles frames
 * in order and only acts on bytes it has read, so it never closes while a
 * write is still in flight, which would leave the TLS session unusable before
 * the GOAWAY is read. */
static uint32_t test_http2_flood(SSL *client, const unsigned char *frame, size_t frame_len,
                                 size_t total) {
    enum { CHUNK = 100 };
    static const unsigned char sync_ping[17] = {0,   0,   8,   0x6, 0,   0,   0,   0,  0,
                                                'f', 'l', 'o', 'o', 'd', 's', 'y', 'n'};
    size_t burst_len = frame_len * CHUNK + sizeof(sync_ping);
    unsigned char *burst = malloc(burst_len);
    assert(burst != NULL);
    for (size_t i = 0; i < CHUNK; i++) memcpy(burst + i * frame_len, frame, frame_len);
    memcpy(burst + frame_len * CHUNK, sync_ping, sizeof(sync_ping));
    uint32_t err = UINT32_MAX;
    bool open = true;
    for (size_t sent = 0; sent < total && open && err == UINT32_MAX; sent += CHUNK) {
        if (ssl_write_all(client, burst, burst_len) != 0) break;
        for (;;) {
            unsigned char hdr[9], body[64];
            if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) {
                open = false;
                break;
            }
            uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
            assert(len <= sizeof(body));
            if (len && ssl_read_exact(client, body, len) != 0) {
                open = false;
                break;
            }
            if (hdr[3] == 0x07 && len >= 8) {
                err = ((uint32_t)body[4] << 24) | ((uint32_t)body[5] << 16) |
                      ((uint32_t)body[6] << 8) | body[7];
                break;
            }
            if (hdr[3] == 0x06 && (hdr[4] & 0x1) && len == 8 && memcmp(body, sync_ping + 9, 8) == 0)
                break;
        }
    }
    free(burst);
    return err;
}

/* SETTINGS, empty DATA, WINDOW_UPDATE and PRIORITY floods exhaust the
 * control-frame budget and close the connection with ENHANCE_YOUR_CALM
 * (CVE-2019-9515 / CVE-2019-9518, #1536). */
static void test_http2_control_frame_flood(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    /* POST / without END_STREAM keeps stream 1 open for the empty DATA. */
    static const unsigned char post[] = {0x83, 0x87, 0x84, 0x01, 0x01, 'h'};
    static const unsigned char settings[9] = {0, 0, 0, 0x4, 0, 0, 0, 0, 0};
    static const unsigned char empty_data[9] = {0, 0, 0, 0x0, 0, 0, 0, 0, 1};
    static const unsigned char window[13] = {0, 0, 4, 0x8, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    static const unsigned char priority[14] = {0, 0, 5, 0x2, 0, 0, 0, 0, 3, 0, 0, 0, 0, 15};
    const struct {
        const unsigned char *frame;
        size_t len;
    } cases[] = {{settings, sizeof(settings)},
                 {empty_data, sizeof(empty_data)},
                 {window, sizeof(window)},
                 {priority, sizeof(priority)}};
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        test_http2_server_ctx server = {
            .fd = sv[0], .handler = http2_test_handler, .standard_data = true};
        pthread_t tid;
        SSL *client = test_http2_start_client(sv, &server, &tid);
        assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
        test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
        test_http2_write_frame(client, 0x1, 0x4, 1, post, sizeof(post));
        uint32_t err = test_http2_flood(client, cases[c].frame, cases[c].len, 5000);
        if (err != 0xb) fprintf(stderr, "flood case %zu: GOAWAY error %u\n", c, err);
        assert(err == 0xb);
        test_http2_stop_client(client, sv[1], tid);
    }
    printf("Passed HTTP/2 control frame flood limits.\n");
}

enum { WU_CREDIT_BODY = 4 * 1024 * 1024 };

static void http2_wu_credit_handler(void *user_ctx, cwist_http_request *req,
                                    cwist_http_response *res) {
    (void)user_ctx;
    (void)req;
    char *body = malloc(WU_CREDIT_BODY);
    assert(body != NULL);
    memset(body, 'w', WU_CREDIT_BODY);
    cwist_sstring_assign_len(res->body, body, WU_CREDIT_BODY);
    free(body);
}

/* A client that takes a whole 4 MiB body and then returns the credit 2 KiB at
 * a time only acknowledges data it was sent, so it must not be treated as a
 * flood (#1627). What the body earned is finite, and only WINDOW_UPDATE may
 * spend it: both floods that follow still end in ENHANCE_YOUR_CALM. The frame
 * counts keep the sync PINGs below the separate PING limit of 100. */
static void test_http2_window_update_credit(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    /* SETTINGS_INITIAL_WINDOW_SIZE and a connection credit of 16 MiB. */
    static const unsigned char initial_window[] = {0, 4, 0x01, 0, 0, 0};
    static const unsigned char conn_credit[] = {0x01, 0, 0, 0};
    static const unsigned char get[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    static const unsigned char ack_2k[13] = {0, 0, 4, 0x8, 0, 0, 0, 0, 0, 0, 0, 0x08, 0};
    static const unsigned char window[13] = {0, 0, 4, 0x8, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    static const unsigned char settings[9] = {0, 0, 0, 0x4, 0, 0, 0, 0, 0};
    for (int flood = 0; flood < 2; flood++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        test_http2_server_ctx server = {
            .fd = sv[0], .handler = http2_wu_credit_handler, .standard_data = true};
        pthread_t tid;
        SSL *client = test_http2_start_client(sv, &server, &tid);
        assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
        test_http2_write_frame(client, 0x4, 0, 0, initial_window, sizeof(initial_window));
        test_http2_write_frame(client, 0x8, 0, 0, conn_credit, sizeof(conn_credit));
        test_http2_write_frame(client, 0x1, 0x5, 1, get, sizeof(get));

        size_t received = 0;
        for (bool end = false; !end;) {
            unsigned char hdr[9], payload[16384];
            assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
            uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
            assert(len <= sizeof(payload));
            if (len) assert(ssl_read_exact(client, payload, len) == 0);
            assert(hdr[3] != 0x3 && hdr[3] != 0x7); /* no RST_STREAM, no GOAWAY */
            if (hdr[3] != 0x0) continue;
            received += len;
            end = (hdr[4] & 0x1) != 0;
        }
        assert(received == WU_CREDIT_BODY);

        uint32_t err = test_http2_flood(client, ack_2k, sizeof(ack_2k), WU_CREDIT_BODY / 2048);
        if (err != UINT32_MAX) fprintf(stderr, "acknowledging the body: GOAWAY error %u\n", err);
        assert(err == UINT32_MAX);

        err = flood == 0 ? test_http2_flood(client, window, sizeof(window), 6000)
                         : test_http2_flood(client, settings, sizeof(settings), 5000);
        if (err != 0xb) fprintf(stderr, "flood %d after a download: GOAWAY error %u\n", flood, err);
        assert(err == 0xb);
        test_http2_stop_client(client, sv[1], tid);
    }
    printf("Passed HTTP/2 WINDOW_UPDATE credit for sent DATA.\n");
}

static void test_hpack_integer_boundaries(void) {
    static const unsigned char maximum[] = {0x7f, 0x80, 0xff, 0xff, 0xff, 0x0f};
    size_t pos = 0;
    uint32_t value = 0;
    assert(h2_decode_integer(maximum, sizeof(maximum), &pos, 7, &value) == 0);
    assert(value == UINT32_MAX && pos == sizeof(maximum));

    static const unsigned char overflow[] = {0x7f, 0x80, 0xff, 0xff, 0xff, 0x10};
    pos = 0;
    assert(h2_decode_integer(overflow, sizeof(overflow), &pos, 7, &value) == -1);
    pos = 0;
    assert(h2_decode_string(maximum, sizeof(maximum), &pos) == NULL);

    /* A full buffer: the encoders report 0 and write nothing. */
    unsigned char *full = malloc(8);
    assert(full != NULL);
    assert(h2_encode_integer(full + 8, 0, 5, 7) == 0);
    assert(h2_encode_string(full + 8, 0, "abc") == 0);
    assert(h2_encode_string(full + 7, 1, "abc") == 0);
    free(full);
}

static _Atomic int http2_expect_calls;

static void http2_expect_never_handler(void *user_ctx, cwist_http_request *req,
                                       cwist_http_response *res) {
    (void)user_ctx;
    (void)req;
    atomic_fetch_add(&http2_expect_calls, 1);
    res->status_code = 200;
    cwist_sstring_assign(res->body, "wrong");
}

/* Regression test for #1718: a flow-control-paused 417 Expectation Failed
 * must not dispatch the request when subsequent DATA with END_STREAM arrives,
 * and must still flush the complete 417 body once send credit opens. */
static void test_http2_paused_417_skips_dispatch(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char win_zero[] = {0, 4, 0, 0, 0, 0};
    /* POST / with Expect: unsupported (static index 35 = expect) */
    static const unsigned char req[] = {0x83, 0x87, 0x84, 0x01, 0x01, 'h',
                                        0x0f, 0x14, 0x0b, 'u',  'n',  's',
                                        'u',  'p',  'p',  'o',  'r',  't',
                                        'e',  'd'};
    static const unsigned char body[] = "body";
    static const unsigned char win_open[] = {0x00, 0x00, 0xff, 0xff};
    static const unsigned char ping[8] = {'4', '1', '7', 'c', 'h', 'e', 'c', 'k'};
    static const unsigned char status_417[] = {0x00, 0x07, ':', 's', 't', 'a', 't',
                                               'u',  's',  0x03, '4', '1', '7'};

    atomic_store(&http2_expect_calls, 0);
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_expect_never_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, win_zero, sizeof(win_zero));
    /* END_HEADERS only (no END_STREAM). */
    test_http2_write_frame(client, 0x1, 0x4, 1, req, sizeof(req));
    /* Follow-up DATA with END_STREAM while 417 body is still paused. */
    test_http2_write_frame(client, 0x0, 0x1, 1, body, sizeof(body));
    /* Release send window and sync with PING. */
    test_http2_write_frame(client, 0x8, 0, 1, win_open, sizeof(win_open));
    test_http2_write_frame(client, 0x6, 0, 0, ping, sizeof(ping));

    bool saw_417_hdr = false, saw_417_body = false, saw_end = false, acked = false;
    unsigned char got[128];
    size_t got_len = 0;
    for (int i = 0; i < 64 && !acked; i++) {
        unsigned char hdr[9], payload[4096];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t sid = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                       ((uint32_t)hdr[7] << 8) | hdr[8];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        assert(hdr[3] != 0x3 && hdr[3] != 0x7);
        if (hdr[3] == 0x1 && sid == 1) {
            assert(memmem(payload, len, status_417, sizeof(status_417)) != NULL);
            saw_417_hdr = true;
        }
        if (hdr[3] == 0x0 && sid == 1) {
            assert(got_len + len <= sizeof(got));
            memcpy(got + got_len, payload, len);
            got_len += len;
            if (hdr[4] & 0x1) saw_end = true;
        }
        if (hdr[3] == 0x6 && (hdr[4] & 0x1) && len == 8 && memcmp(payload, ping, 8) == 0)
            acked = true;
    }
    saw_417_body = (got_len == sizeof("417 Expectation Failed") - 1 &&
                    memcmp(got, "417 Expectation Failed", got_len) == 0);
    assert(saw_417_hdr && saw_417_body && saw_end && acked);
    assert(atomic_load(&http2_expect_calls) == 0);
    test_http2_stop_client(client, sv[1], tid);
    printf("Passed HTTP/2 paused 417 skips dispatch.\n");
}

/* Regression test for #1730 item 1: repeated content-length mismatches must
 * spend the outbound RST_STREAM budget and close with ENHANCE_YOUR_CALM. */
static void test_http2_content_length_rst_budget(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    /* GET / with content-length: 5 and END_STREAM (0 bytes received). */
    static const unsigned char bad_cl[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h',
                                           0x0f, 0x0d, 0x01, '5'};
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_test_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    /* Send every request in one write, which fits one TLS record. The budget
     * runs out partway through, and a later write could race the server's
     * close (EPIPE). */
    enum { REQUESTS = 201, FRAME_LEN = 9 + sizeof(bad_cl) };
    unsigned char burst[REQUESTS * FRAME_LEN];
    for (uint32_t i = 0; i < REQUESTS; i++) {
        uint32_t sid = 2 * i + 1;
        unsigned char *frame = burst + (size_t)i * FRAME_LEN;
        const unsigned char hdr[9] = {
            0, 0, sizeof(bad_cl), 0x1, 0x5, 0, 0, (unsigned char)(sid >> 8), (unsigned char)sid};
        memcpy(frame, hdr, sizeof(hdr));
        memcpy(frame + sizeof(hdr), bad_cl, sizeof(bad_cl));
    }
    assert(ssl_write_all(client, burst, sizeof(burst)) == 0);
    uint32_t goaway_err = UINT32_MAX;
    unsigned rsts = 0;
    for (int i = 0; i < 1024; i++) {
        unsigned char hdr[9], body[16384];
        if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        assert(len <= sizeof(body));
        if (len && ssl_read_exact(client, body, len) != 0) break;
        if (hdr[3] == 0x3) rsts++;
        if (hdr[3] == 0x7 && len >= 8) {
            goaway_err = ((uint32_t)body[4] << 24) | ((uint32_t)body[5] << 16) |
                         ((uint32_t)body[6] << 8) | body[7];
            break;
        }
    }
    assert(rsts > 0 && goaway_err == 0xb);
    test_http2_stop_client(client, sv[1], tid);
    printf("Passed HTTP/2 content-length RST budget enforcement.\n");
}

/* Regression test for #1730 item 4: SETTINGS(ACK) floods spend ctrl_budget. */
static void test_http2_settings_ack_flood(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char settings_ack[9] = {0, 0, 0, 0x4, 0x1, 0, 0, 0, 0};
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_test_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    uint32_t err = test_http2_flood(client, settings_ack, sizeof(settings_ack), 5000);
    assert(err == 0xb);
    test_http2_stop_client(client, sv[1], tid);
    printf("Passed HTTP/2 SETTINGS(ACK) flood limit.\n");
}

/* Regression test for #1730 item 5: SETTINGS_MAX_CONCURRENT_STREAMS = 0
 * forbids server push per RFC 9113 section 6.5.2. */
static void test_http2_push_max_concurrent_zero(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char max_zero[] = {0, 3, 0, 0, 0, 0};
    static const unsigned char req[] = {0x82, 0x87, 0x04, 0x05, '/', 'p',
                                        'u',  's',  'h',  0x01, 0x01, 'h'};
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_push_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, max_zero, sizeof(max_zero));
    test_http2_write_frame(client, 0x1, 0x5, 1, req, sizeof(req));

    bool saw_body = false, saw_push = false;
    for (int i = 0; i < 32 && !saw_body; i++) {
        unsigned char hdr[9], payload[4096];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint32_t sid = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                       ((uint32_t)hdr[7] << 8) | hdr[8];
        assert(len <= sizeof(payload));
        if (len) assert(ssl_read_exact(client, payload, len) == 0);
        assert(hdr[3] != 0x3 && hdr[3] != 0x7);
        if (hdr[3] == 0x5) saw_push = true;
        if (hdr[3] == 0x0 && sid == 1) {
            assert(len == sizeof("push disabled") - 1 &&
                   memcmp(payload, "push disabled", len) == 0);
            saw_body = true;
        }
    }
    assert(saw_body && !saw_push);
    test_http2_stop_client(client, sv[1], tid);
    printf("Passed HTTP/2 SETTINGS_MAX_CONCURRENT_STREAMS=0 forbids push.\n");
}

/* Regression test for #1730 item 6: malformed PRIORITY on an idle even stream
 * must send GOAWAY instead of RST_STREAM. */
static void test_http2_priority_idle_even_stream(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char bad_prio[] = {0, 0, 0, 0}; /* len 4 != 5 */
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_test_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    test_http2_write_frame(client, 0x2, 0, 2, bad_prio, sizeof(bad_prio));

    uint32_t goaway_err = UINT32_MAX;
    for (int i = 0; i < 32; i++) {
        unsigned char hdr[9], body[16384];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t len = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        assert(len <= sizeof(body));
        if (len) assert(ssl_read_exact(client, body, len) == 0);
        assert(hdr[3] != 0x3); /* must not send RST_STREAM on idle even stream */
        if (hdr[3] == 0x7 && len >= 8) {
            goaway_err = ((uint32_t)body[4] << 24) | ((uint32_t)body[5] << 16) |
                         ((uint32_t)body[6] << 8) | body[7];
            break;
        }
    }
    assert(goaway_err == 0x6); /* FRAME_SIZE_ERROR */
    test_http2_stop_client(client, sv[1], tid);
    printf("Passed HTTP/2 malformed PRIORITY on idle even stream sends GOAWAY.\n");
}

static void http2_head_long_length_handler(void *user_ctx, cwist_http_request *req,
                                           cwist_http_response *res) {
    (void)user_ctx;
    if (strcmp(req->path->data, "/304") == 0) res->status_code = 304;
    cwist_http_header_add(&res->headers, "Content-Length",
                          "00000000000000000000000000000000123");
}

/* Regression test for #1730 item 7: HEAD/304 content-length longer than 31
 * chars (leading zeros) must not silently truncate to 0. */
static void test_http2_head_long_content_length(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char head_req[] = {0x02, 0x04, 'H', 'E',  'A',  'D', 0x87,
                                             0x04, 0x02, '/', 'x',  0x01, 0x01, 'h'};
    static const unsigned char get_304[] = {0x82, 0x87, 0x04, 0x04, '/', '3',
                                            '0',  '4',  0x01, 0x01, 'h'};
    static const unsigned char want[] = {0x0f, 0x0d, 0x03, '1', '2', '3'};
    const struct {
        const unsigned char *req;
        size_t len;
    } cases[] = {{head_req, sizeof(head_req)}, {get_304, sizeof(get_304)}};
    for (size_t c = 0; c < 2; c++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        test_http2_server_ctx server = {
            .fd = sv[0], .handler = http2_head_long_length_handler, .standard_data = true};
        pthread_t tid;
        SSL *client = test_http2_start_client(sv, &server, &tid);
        assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
        test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
        test_http2_write_frame(client, 0x1, 0x5, 1, cases[c].req, cases[c].len);
        unsigned char block[16384];
        size_t n = test_http2_read_headers(client, 1, block, sizeof(block));
        assert(n > 0);
        assert(memmem(block, n, want, sizeof(want)) != NULL);
        test_http2_stop_client(client, sv[1], tid);
    }
    printf("Passed HTTP/2 HEAD/304 long Content-Length without truncation.\n");
}

static void http2_stream_mode_handler(void *ctx, cwist_http_request *req,
                                      cwist_http_response *res) {
    (void)ctx;
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    cwist_http_response_header_add(res, "Content-Type", "text/plain");
    /* Also verify outbound H2 header sanitization drops CTL values. */
    cwist_http_header_add(&res->headers, "X-Ctrl-Bad", "bad\x01value");
    assert(cwist_http_response_stream_begin(res) == 0);
    assert(cwist_http_response_stream_write(res, "hello ", 6) == 0);
    assert(cwist_http_response_stream_write(res, "h2-stream", 9) == 0);
    assert(cwist_http_response_stream_end(res) == 0);
}

/* #1867: cwist_http_response_stream_*() delivers its unchunked payload over
 * HTTP/2 (instead of 0 bytes) and outbound H2 header encoding drops CTLs. */
static void test_http2_response_stream_and_sanitization(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    /* :method GET (0x82), :scheme https (0x87), :path / (0x84), :authority h */
    static const unsigned char req_hdrs[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_stream_mode_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    test_http2_write_frame(client, 0x1, 0x5, 1, req_hdrs, sizeof(req_hdrs));

    unsigned char hdr_block[4096];
    size_t hdr_len = 0;
    unsigned char body[256];
    size_t body_len = 0;
    bool end_stream = false;
    for (int i = 0; i < 32 && !end_stream; i++) {
        unsigned char fh[9];
        assert(ssl_read_exact(client, fh, sizeof(fh)) == 0);
        uint32_t flen = ((uint32_t)fh[0] << 16) | ((uint32_t)fh[1] << 8) | fh[2];
        uint32_t sid = (((uint32_t)fh[5] & 0x7f) << 24) | ((uint32_t)fh[6] << 16) |
                       ((uint32_t)fh[7] << 8) | fh[8];
        unsigned char payload[4096];
        assert(flen <= sizeof(payload));
        if (flen) assert(ssl_read_exact(client, payload, flen) == 0);
        assert(fh[3] != 0x3 && fh[3] != 0x7); /* no RST_STREAM or GOAWAY */
        if (fh[3] == 0x1 && sid == 1) {
            assert(hdr_len + flen <= sizeof(hdr_block));
            memcpy(hdr_block + hdr_len, payload, flen);
            hdr_len += flen;
        } else if (fh[3] == 0x0 && sid == 1) {
            assert(body_len + flen <= sizeof(body));
            memcpy(body + body_len, payload, flen);
            body_len += flen;
            if (fh[4] & 0x1) end_stream = true;
        }
    }
    assert(end_stream);
    assert(body_len == 15 && memcmp(body, "hello h2-stream", 15) == 0);
    assert(memmem(hdr_block, hdr_len, "x-ctrl-bad", 10) == NULL);
    test_http2_stop_client(client, sv[1], tid);
    printf("Passed HTTP/2 response streaming and outbound header sanitization.\n");
}

/* #1867: trailing HEADERS with END_STREAM but without END_HEADERS must wait
 * for CONTINUATION (END_HEADERS) before dispatching instead of failing with
 * PROTOCOL_ERROR on the CONTINUATION frame. */
static void test_http2_split_trailer_headers_continuation(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    /* :method POST (0x83), :scheme https (0x87), :path / (0x84), :authority h */
    static const unsigned char req_hdrs[] = {0x83, 0x87, 0x84, 0x01, 0x01, 'h'};
    /* Trailer part 1: literal x-t1: a; part 2: literal x-t2: b */
    static const unsigned char tr1[] = {0x00, 4, 'x', '-', 't', '1', 1, 'a'};
    static const unsigned char tr2[] = {0x00, 4, 'x', '-', 't', '2', 1, 'b'};
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_test_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    /* Initial HEADERS with END_HEADERS (0x4), no END_STREAM */
    test_http2_write_frame(client, 0x1, 0x4, 1, req_hdrs, sizeof(req_hdrs));
    /* DATA frame without END_STREAM */
    test_http2_write_frame(client, 0x0, 0x0, 1, (const unsigned char *)"ping", 4);
    /* Trailing HEADERS with END_STREAM (0x1) ONLY (no END_HEADERS) */
    test_http2_write_frame(client, 0x1, 0x1, 1, tr1, sizeof(tr1));
    /* CONTINUATION with END_HEADERS (0x4) completes the trailer block */
    test_http2_write_frame(client, 0x9, 0x4, 1, tr2, sizeof(tr2));

    bool saw_response = false;
    for (int i = 0; i < 32 && !saw_response; i++) {
        unsigned char fh[9];
        assert(ssl_read_exact(client, fh, sizeof(fh)) == 0);
        uint32_t flen = ((uint32_t)fh[0] << 16) | ((uint32_t)fh[1] << 8) | fh[2];
        uint32_t sid = (((uint32_t)fh[5] & 0x7f) << 24) | ((uint32_t)fh[6] << 16) |
                       ((uint32_t)fh[7] << 8) | fh[8];
        unsigned char payload[4096];
        assert(flen <= sizeof(payload));
        if (flen) assert(ssl_read_exact(client, payload, flen) == 0);
        assert(fh[3] != 0x3 && fh[3] != 0x7); /* must NOT receive RST_STREAM or GOAWAY */
        if (fh[3] == 0x1 && sid == 1) saw_response = true;
    }
    assert(saw_response);
    test_http2_stop_client(client, sv[1], tid);
    printf("Passed HTTP/2 split trailing HEADERS + CONTINUATION.\n");
}

static void http2_max_hdr_list_handler(void *ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)ctx;
    res->status_code = CWIST_HTTP_OK;
    if (req->path && req->path->data && strcmp(req->path->data, "/big") == 0) {
        char big[301];
        memset(big, 'a', 300);
        big[300] = '\0';
        cwist_http_header_add(&res->headers, "X-Big", big);
        cwist_sstring_assign(res->body, "big");
    } else {
        cwist_sstring_assign(res->body, "ok");
    }
}

/* #1875: peer SETTINGS_MAX_HEADER_LIST_SIZE (0x6) must be honored on outbound
 * response headers using the RFC 9113 section 6.5.2 formula (name+value+32). */
static void test_http2_peer_max_header_list_size(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    /* SETTINGS_MAX_HEADER_LIST_SIZE (0x0006) = 256 (0x00000100) */
    static const unsigned char settings[] = {0x00, 0x06, 0x00, 0x00, 0x01, 0x00};
    /* Stream 1: GET /big */
    static const unsigned char req_big[] = {
        0x82, 0x87, 0x04, 0x04, '/', 'b', 'i', 'g', 0x01, 0x01, 'h',
    };
    /* Stream 3: GET / */
    static const unsigned char req_small[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h'};

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_max_hdr_list_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, settings, sizeof(settings));
    test_http2_write_frame(client, 0x1, 0x5, 1, req_big, sizeof(req_big));
    test_http2_write_frame(client, 0x1, 0x5, 3, req_small, sizeof(req_small));

    bool stream1_reset = false;
    bool stream1_headers = false;
    bool stream3_headers = false;
    bool stream3_end = false;
    unsigned char body3[64] = {0};
    size_t body3_len = 0;

    for (int i = 0; i < 64 && !(stream1_reset && stream3_end); i++) {
        unsigned char fh[9];
        assert(ssl_read_exact(client, fh, sizeof(fh)) == 0);
        uint32_t flen = ((uint32_t)fh[0] << 16) | ((uint32_t)fh[1] << 8) | fh[2];
        uint32_t sid = (((uint32_t)fh[5] & 0x7f) << 24) | ((uint32_t)fh[6] << 16) |
                       ((uint32_t)fh[7] << 8) | fh[8];
        unsigned char payload[4096];
        assert(flen <= sizeof(payload));
        if (flen) assert(ssl_read_exact(client, payload, flen) == 0);
        assert(fh[3] != 0x7); /* must not GOAWAY the whole connection */
        if (sid == 1 && fh[3] == 0x1) stream1_headers = true;
        if (sid == 1 && fh[3] == 0x3 && flen == 4) {
            uint32_t err = ((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) |
                           ((uint32_t)payload[2] << 8) | payload[3];
            assert(err == 0x2); /* INTERNAL_ERROR */
            stream1_reset = true;
        }
        if (sid == 3 && fh[3] == 0x1) {
            stream3_headers = true;
            if (fh[4] & 0x1) stream3_end = true;
        }
        if (sid == 3 && fh[3] == 0x0) {
            assert(body3_len + flen <= sizeof(body3));
            memcpy(body3 + body3_len, payload, flen);
            body3_len += flen;
            if (fh[4] & 0x1) stream3_end = true;
        }
    }
    assert(stream1_reset && !stream1_headers);
    assert(stream3_headers && stream3_end);
    assert(body3_len == 2 && memcmp(body3, "ok", 2) == 0);

    test_http2_stop_client(client, sv[1], tid);
    printf("Passed HTTP/2 peer SETTINGS_MAX_HEADER_LIST_SIZE enforcement.\n");
}

static void http2_seq_echo_handler(void *ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)ctx;
    res->status_code = CWIST_HTTP_OK;
    cwist_http_header_add(&res->headers, "content-type", "text/plain");
    if (req->body && req->body->data && req->body->size > 0) {
        cwist_sstring_assign_len(res->body, req->body->data, req->body->size);
    } else {
        cwist_sstring_assign(res->body, "<empty>");
    }
}

/* #1921: when sequenced_data is enabled, DATA frames accumulated in
 * s->body_assembler must be assembled and validated against Content-Length
 * even when END_STREAM arrives on trailing HEADERS or trailing CONTINUATION. */
static void test_http2_sequenced_data_trailing_headers(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    /* POST / with content-length: 10 (index 28 -> 0x0f 0x0d, len 2, "10") */
    static const unsigned char post_cl10[] = {0x83, 0x87, 0x84, 0x01, 0x01, 'h',
                                              0x0f, 0x0d, 0x02, '1',  '0'};
    /* POST / with content-length: 99 (mismatch) */
    static const unsigned char post_cl99[] = {0x83, 0x87, 0x84, 0x01, 0x01, 'h',
                                              0x0f, 0x0d, 0x02, '9',  '9'};
    static const unsigned char tr1[] = {0x00, 4, 'x', '-', 't', '1', 1, 'a'};
    static const unsigned char tr2[] = {0x00, 4, 'x', '-', 't', '2', 1, 'b'};
    static const uint8_t body_bytes[10] = {'0', '1', '2', '3', '4', '5', '6', '7', '8', '9'};

    cwist_seq_message_t seq_msg;
    assert(cwist_seq_split(body_bytes, sizeof(body_bytes), 5, &seq_msg));
    assert(seq_msg.count == 2);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    /* standard_data=false enables hc->sequenced_data=true */
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_seq_echo_handler, .standard_data = false};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);

    /* Stream 1: sequenced chunks + single trailing HEADERS(END_HEADERS|END_STREAM) */
    test_http2_write_frame(client, 0x1, 0x4, 1, post_cl10, sizeof(post_cl10));
    test_http2_write_frame(client, 0x0, 0x0, 1, seq_msg.chunks[1], seq_msg.chunk_lens[1]);
    test_http2_write_frame(client, 0x0, 0x0, 1, seq_msg.chunks[0], seq_msg.chunk_lens[0]);
    test_http2_write_frame(client, 0x1, 0x5, 1, tr1, sizeof(tr1));

    /* Stream 3: sequenced chunks + split trailing HEADERS(END_STREAM) + CONTINUATION(END_HEADERS) */
    test_http2_write_frame(client, 0x1, 0x4, 3, post_cl10, sizeof(post_cl10));
    test_http2_write_frame(client, 0x0, 0x0, 3, seq_msg.chunks[0], seq_msg.chunk_lens[0]);
    test_http2_write_frame(client, 0x0, 0x0, 3, seq_msg.chunks[1], seq_msg.chunk_lens[1]);
    test_http2_write_frame(client, 0x1, 0x1, 3, tr1, sizeof(tr1));
    test_http2_write_frame(client, 0x9, 0x4, 3, tr2, sizeof(tr2));

    /* Stream 5: incomplete sequenced body (only 1 of 2 chunks) + trailing HEADERS -> REFUSED_STREAM */
    test_http2_write_frame(client, 0x1, 0x4, 5, post_cl10, sizeof(post_cl10));
    test_http2_write_frame(client, 0x0, 0x0, 5, seq_msg.chunks[0], seq_msg.chunk_lens[0]);
    test_http2_write_frame(client, 0x1, 0x5, 5, tr1, sizeof(tr1));

    /* Stream 7: complete sequenced body but Content-Length mismatch + trailing HEADERS -> PROTOCOL_ERROR */
    test_http2_write_frame(client, 0x1, 0x4, 7, post_cl99, sizeof(post_cl99));
    test_http2_write_frame(client, 0x0, 0x0, 7, seq_msg.chunks[0], seq_msg.chunk_lens[0]);
    test_http2_write_frame(client, 0x0, 0x0, 7, seq_msg.chunks[1], seq_msg.chunk_lens[1]);
    test_http2_write_frame(client, 0x1, 0x5, 7, tr1, sizeof(tr1));

    char body1[64] = {0}, body3[64] = {0};
    size_t body1_len = 0, body3_len = 0;
    bool done1 = false, done3 = false, rst5 = false, rst7 = false;

    for (int i = 0; i < 64 && !(done1 && done3 && rst5 && rst7); i++) {
        unsigned char fh[9];
        assert(ssl_read_exact(client, fh, sizeof(fh)) == 0);
        uint32_t flen = ((uint32_t)fh[0] << 16) | ((uint32_t)fh[1] << 8) | fh[2];
        uint32_t sid = (((uint32_t)fh[5] & 0x7f) << 24) | ((uint32_t)fh[6] << 16) |
                       ((uint32_t)fh[7] << 8) | fh[8];
        unsigned char payload[4096];
        assert(flen <= sizeof(payload));
        if (flen) assert(ssl_read_exact(client, payload, flen) == 0);
        assert(fh[3] != 0x7);
        if (sid == 1 && fh[3] == 0x0) {
            assert(http2_read_seq_payload(payload, flen, body1, sizeof(body1), &body1_len));
            if (fh[4] & 0x1) done1 = true;
        }
        if (sid == 3 && fh[3] == 0x0) {
            assert(http2_read_seq_payload(payload, flen, body3, sizeof(body3), &body3_len));
            if (fh[4] & 0x1) done3 = true;
        }
        if (sid == 5 && fh[3] == 0x3 && flen == 4) {
            uint32_t err = ((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) |
                           ((uint32_t)payload[2] << 8) | payload[3];
            assert(err == 0x7); /* REFUSED_STREAM */
            rst5 = true;
        }
        if (sid == 7 && fh[3] == 0x3 && flen == 4) {
            uint32_t err = ((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) |
                           ((uint32_t)payload[2] << 8) | payload[3];
            assert(err == 0x1); /* PROTOCOL_ERROR */
            rst7 = true;
        }
    }
    assert(done1 && body1_len == 10 && memcmp(body1, "0123456789", 10) == 0);
    assert(done3 && body3_len == 10 && memcmp(body3, "0123456789", 10) == 0);
    assert(rst5 && rst7);

    cwist_seq_message_free(&seq_msg);
    test_http2_stop_client(client, sv[1], tid);
    printf("Passed HTTP/2 sequenced_data assembly on trailing HEADERS and CONTINUATION.\n");
}

static void http2_push_hold_handler(void *ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)ctx;
    if (req->path && req->path->data && strcmp(req->path->data, "/push-big") == 0) {
        static unsigned char big[70000];
        memset(big, 'p', sizeof(big));
        assert(cwist_http2_push_resource(req, "/pushed", "text/plain", big, sizeof(big)) == 0);
    }
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, "ok");
}

/* #1921: server-initiated push streams (even IDs) must be counted separately
 * from client-initiated streams (odd IDs) against SETTINGS_MAX_CONCURRENT_STREAMS
 * (RFC 9113 section 5.1.2). */
static void test_http2_push_does_not_count_against_client_concurrency(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    /* SETTINGS_ENABLE_PUSH=1, SETTINGS_INITIAL_WINDOW_SIZE=1024 (keeps push stream open) */
    static const unsigned char settings[] = {0x00, 0x02, 0x00, 0x00, 0x00, 0x01,
                                             0x00, 0x04, 0x00, 0x00, 0x04, 0x00};
    static const unsigned char get_push[] = {0x82, 0x87, 0x04, 0x09, '/', 'p', 'u', 's',
                                             'h',  '-',  'b',  'i',  'g', 0x01, 0x01, 'h'};
    static const unsigned char post_root[] = {0x83, 0x87, 0x84, 0x01, 0x01, 'h'};

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = http2_push_hold_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, settings, sizeof(settings));

    /* Trigger server push on stream 1; pushed stream 2 pauses at 1024-byte window
     * and stays open in hc->streams while stream 1 finishes. */
    test_http2_write_frame(client, 0x1, 0x5, 1, get_push, sizeof(get_push));
    bool saw_push = false, done1 = false;
    for (int i = 0; i < 64 && !(saw_push && done1); i++) {
        unsigned char fh[9], payload[4096];
        assert(ssl_read_exact(client, fh, sizeof(fh)) == 0);
        uint32_t flen = ((uint32_t)fh[0] << 16) | ((uint32_t)fh[1] << 8) | fh[2];
        uint32_t sid = (((uint32_t)fh[5] & 0x7f) << 24) | ((uint32_t)fh[6] << 16) |
                       ((uint32_t)fh[7] << 8) | fh[8];
        assert(flen <= sizeof(payload));
        if (flen) assert(ssl_read_exact(client, payload, flen) == 0);
        if (fh[3] == 0x5 && sid == 1) saw_push = true;
        if (fh[3] == 0x0 && sid == 1 && (fh[4] & 0x1)) done1 = true;
    }
    assert(saw_push && done1);

    /* Now open CWIST_HTTP2_MAX_CONCURRENT_STREAMS (100) concurrent client streams
     * (IDs 3, 5, ..., 201) without END_STREAM. All 100 must be accepted despite
     * server-initiated push stream 2 still being open; only stream 203 is refused. */
    uint32_t sid = 3;
    for (int i = 0; i < 100; i++, sid += 2) {
        test_http2_write_frame(client, 0x1, 0x4, sid, post_root, sizeof(post_root));
    }
    uint32_t refused_sid = sid;
    test_http2_write_frame(client, 0x1, 0x4, refused_sid, post_root, sizeof(post_root));

    bool saw_rst_203 = false;
    for (int i = 0; i < 256 && !saw_rst_203; i++) {
        unsigned char fh[9], payload[4096];
        assert(ssl_read_exact(client, fh, sizeof(fh)) == 0);
        uint32_t flen = ((uint32_t)fh[0] << 16) | ((uint32_t)fh[1] << 8) | fh[2];
        uint32_t fsid = (((uint32_t)fh[5] & 0x7f) << 24) | ((uint32_t)fh[6] << 16) |
                        ((uint32_t)fh[7] << 8) | fh[8];
        assert(flen <= sizeof(payload));
        if (flen) assert(ssl_read_exact(client, payload, flen) == 0);
        assert(fh[3] != 0x7);
        if (fh[3] == 0x3) {
            uint32_t err = ((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) |
                           ((uint32_t)payload[2] << 8) | payload[3];
            assert(fsid == refused_sid && err == 0x7); /* ONLY the 101st client stream refused */
            saw_rst_203 = true;
        }
    }
    assert(saw_rst_203);
    test_http2_stop_client(client, sv[1], tid);
    printf("Passed HTTP/2 push stream count separate from client concurrency limit.\n");
}

typedef struct {
    cwist_h2_stream *stream;
    pthread_t tid;
    bool started;
} h2_max_hdr_hook_stream_t;

static void *h2_max_hdr_sender(void *arg) {
    h2_max_hdr_hook_stream_t *hs = (h2_max_hdr_hook_stream_t *)arg;
    /* Build ~18 KiB of headers so HEADERS fills peer_max_frame_size (16384)
     * and splits into CONTINUATION. */
    char val[1000];
    memset(val, 'v', sizeof(val) - 1);
    val[sizeof(val) - 1] = '\0';
    cwist_http2_header pairs[20];
    for (int i = 0; i < 20; i++) {
        pairs[i].name = "x-big";
        pairs[i].value = val;
    }
    (void)cwist_http2_stream_send_headers(hs->stream, 200, pairs, 20, 1);
    return NULL;
}

static void *h2_max_hdr_on_headers(void *conn_ctx, cwist_http_request *req,
                                   cwist_h2_stream *stream) {
    (void)conn_ctx;
    cwist_http_request_destroy(req);
    h2_max_hdr_hook_stream_t *hs = calloc(1, sizeof(*hs));
    assert(hs != NULL);
    hs->stream = stream;
    if (pthread_create(&hs->tid, NULL, h2_max_hdr_sender, hs) == 0) hs->started = true;
    return hs;
}

static void h2_max_hdr_on_close(void *conn_ctx, void *stream_ctx) {
    (void)conn_ctx;
    h2_max_hdr_hook_stream_t *hs = (h2_max_hdr_hook_stream_t *)stream_ctx;
    if (!hs) return;
    if (hs->started) pthread_join(hs->tid, NULL);
    free(hs);
}

/* #1921: concurrent SETTINGS_HEADER_TABLE_SIZE=0 while hook handler threads
 * send max-size HEADERS blocks must never produce a HEADERS frame larger than
 * peer_max_frame_size (16384 bytes). */
static void test_http2_concurrent_settings_header_table_size_frame_limit(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    static const unsigned char get_root[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h'};
    static const unsigned char table_zero[] = {0x00, 0x01, 0x00, 0x00, 0x00, 0x00};

    cwist_http2_stream_hooks hooks = {0};
    hooks.on_headers = h2_max_hdr_on_headers;
    hooks.on_close = h2_max_hdr_on_close;

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {.fd = sv[0],
                                    .handler = http2_test_handler,
                                    .hooks = &hooks,
                                    .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);

    /* Open multiple streams and race SETTINGS_HEADER_TABLE_SIZE=0 concurrently. */
    const int nstreams = 8;
    for (int i = 0; i < nstreams; i++) {
        uint32_t sid = (uint32_t)(1 + i * 2);
        test_http2_write_frame(client, 0x1, 0x5, sid, get_root, sizeof(get_root));
        if (i == 1) {
            test_http2_write_frame(client, 0x4, 0, 0, table_zero, sizeof(table_zero));
        }
    }

    int ended_headers = 0;
    unsigned char *payload = malloc(20000);
    assert(payload != NULL);
    for (int i = 0; i < 128 && ended_headers < nstreams; i++) {
        unsigned char fh[9];
        assert(ssl_read_exact(client, fh, sizeof(fh)) == 0);
        uint32_t flen = ((uint32_t)fh[0] << 16) | ((uint32_t)fh[1] << 8) | fh[2];
        assert(flen <= 16384); /* MUST never exceed peer_max_frame_size */
        if (flen) assert(ssl_read_exact(client, payload, flen) == 0);
        assert(fh[3] != 0x7);
        if ((fh[3] == 0x1 || fh[3] == 0x9) && (fh[4] & 0x4)) ended_headers++;
    }
    assert(ended_headers == nstreams);
    free(payload);
    test_http2_stop_client(client, sv[1], tid);
    printf("Passed HTTP/2 concurrent SETTINGS_HEADER_TABLE_SIZE frame-size check.\n");
}

/* --- RFC 8441 Extended CONNECT + Live HTTP/2 SSE tests --- */

static size_t h2_test_encode_literal(unsigned char *dst, size_t cap, const char *name,
                                     const char *value) {
    size_t pos = 0;
    assert(cap > 0);
    dst[pos++] = 0x00; /* literal without indexing, new name */
    size_t n = h2_encode_string(dst + pos, cap - pos, name);
    assert(n > 0);
    pos += n;
    n = h2_encode_string(dst + pos, cap - pos, value);
    assert(n > 0);
    pos += n;
    return pos;
}

static int h2_test_send_headers_frame(SSL *client, uint32_t stream_id, const unsigned char *block,
                                      size_t block_len, uint8_t flags) {
    unsigned char hdr[9];
    hdr[0] = (unsigned char)((block_len >> 16) & 0xff);
    hdr[1] = (unsigned char)((block_len >> 8) & 0xff);
    hdr[2] = (unsigned char)(block_len & 0xff);
    hdr[3] = 0x01; /* HEADERS */
    hdr[4] = flags;
    hdr[5] = (unsigned char)((stream_id >> 24) & 0x7f);
    hdr[6] = (unsigned char)((stream_id >> 16) & 0xff);
    hdr[7] = (unsigned char)((stream_id >> 8) & 0xff);
    hdr[8] = (unsigned char)(stream_id & 0xff);
    if (ssl_write_all(client, hdr, sizeof(hdr)) != 0) return -1;
    if (block_len > 0 && ssl_write_all(client, block, block_len) != 0) return -1;
    return 0;
}

static void h2_ext_connect_handler(void *user_ctx, cwist_http_request *req,
                                   cwist_http_response *res) {
    char *seen_proto = (char *)user_ctx;
    const char *proto = cwist_http_request_header(req, ":protocol");
    if (seen_proto && proto) {
        snprintf(seen_proto, 64, "%s", proto);
    }
    assert(req->method == CWIST_HTTP_CONNECT);
    assert(req->path && strcmp(req->path->data, "/chat") == 0);
    cwist_http_header_add(&res->headers, "x-seen-protocol", proto ? proto : "none");
    cwist_sstring_assign(res->body, "ext-connect-ok");
}

static void test_http2_rfc8441_extended_connect(void) {
    printf("Testing HTTP/2 RFC 8441 Extended CONNECT...\n");
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

    /* 1. With CWIST_HTTP2_ENABLE_CONNECT_PROTOCOL=1, server advertises
     * SETTINGS_ENABLE_CONNECT_PROTOCOL (0x08 = 1), accepts peer 0x08=0 and
     * 0x08=1, and handles valid Extended CONNECT
     * (:method=CONNECT, :protocol=websocket, :scheme=https, :path=/chat,
     * :authority=example.com without port). */
    setenv("CWIST_HTTP2_ENABLE_CONNECT_PROTOCOL", "1", 1);
    {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        char seen_proto[64] = {0};
        test_http2_server_ctx server_ctx = {.fd = sv[0],
                                            .result = make_error(CWIST_ERR_INT16),
                                            .handler = h2_ext_connect_handler,
                                            .handler_ctx = seen_proto,
                                            .standard_data = true};
        pthread_t tid;
        assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

        SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
        assert(client_ctx != NULL);
        SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
        SSL *client = SSL_new(client_ctx);
        assert(client != NULL && SSL_set_fd(client, sv[1]) == 1 && SSL_connect(client) == 1);

        /* Peer sends SETTINGS with 0x08=0 then 0x08=1 (valid transition). */
        static const unsigned char settings_08_0[] = {0x00, 0x00, 0x06, 0x04, 0x00, 0x00, 0x00,
                                                      0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00,
                                                      0x00};
        static const unsigned char settings_08_1[] = {0x00, 0x00, 0x06, 0x04, 0x00, 0x00, 0x00,
                                                      0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00,
                                                      0x01};
        assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
        assert(ssl_write_all(client, settings_08_0, sizeof(settings_08_0)) == 0);
        assert(ssl_write_all(client, settings_08_1, sizeof(settings_08_1)) == 0);

        /* Verify server initial SETTINGS advertises 0x08 = 1. */
        bool saw_server_ext_connect = false;
        int saw_settings_acks = 0;
        for (int i = 0; i < 8 && (!saw_server_ext_connect || saw_settings_acks < 2); ++i) {
            unsigned char hdr[9];
            assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
            uint32_t flen = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
            uint8_t ftype = hdr[3];
            uint8_t fflags = hdr[4];
            unsigned char payload[512] = {0};
            assert(flen <= sizeof(payload));
            if (flen > 0) assert(ssl_read_exact(client, payload, flen) == 0);
            if (ftype == 0x04 && (fflags & 0x01)) {
                saw_settings_acks++;
            } else if (ftype == 0x04 && !(fflags & 0x01)) {
                for (uint32_t off = 0; off + 6 <= flen; off += 6) {
                    uint16_t sid = (uint16_t)(((uint16_t)payload[off] << 8) | payload[off + 1]);
                    uint32_t sval = ((uint32_t)payload[off + 2] << 24) |
                                    ((uint32_t)payload[off + 3] << 16) |
                                    ((uint32_t)payload[off + 4] << 8) | payload[off + 5];
                    if (sid == 0x08 && sval == 1) saw_server_ext_connect = true;
                }
            }
        }
        assert(saw_server_ext_connect);
        assert(saw_settings_acks == 2);

        /* Stream 1: valid Extended CONNECT. */
        unsigned char blk[256];
        size_t blen = 0;
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":method", "CONNECT");
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":protocol", "websocket");
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":scheme", "https");
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":path", "/chat");
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":authority", "example.com");
        assert(h2_test_send_headers_frame(client, 1, blk, blen, 0x05) == 0);

        /* Stream 3: Extended CONNECT missing :scheme -> RST_STREAM(PROTOCOL_ERROR). */
        blen = 0;
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":method", "CONNECT");
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":protocol", "websocket");
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":path", "/chat");
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":authority", "example.com");
        assert(h2_test_send_headers_frame(client, 3, blk, blen, 0x05) == 0);

        /* Stream 5: :protocol on GET -> RST_STREAM(PROTOCOL_ERROR). */
        blen = 0;
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":method", "GET");
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":protocol", "websocket");
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":scheme", "https");
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":path", "/chat");
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":authority", "example.com");
        assert(h2_test_send_headers_frame(client, 5, blk, blen, 0x05) == 0);

        bool saw_s1_data = false, saw_s3_rst = false, saw_s5_rst = false;
        for (int i = 0; i < 20 && !(saw_s1_data && saw_s3_rst && saw_s5_rst); ++i) {
            unsigned char hdr[9];
            assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
            uint32_t flen = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
            uint8_t ftype = hdr[3];
            uint32_t sid = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                           ((uint32_t)hdr[7] << 8) | hdr[8];
            unsigned char payload[512] = {0};
            assert(flen <= sizeof(payload));
            if (flen > 0) assert(ssl_read_exact(client, payload, flen) == 0);
            if (ftype == 0x00 && sid == 1) {
                assert(flen == 14 && memcmp(payload, "ext-connect-ok", 14) == 0);
                saw_s1_data = true;
            } else if (ftype == 0x03 && sid == 3) {
                uint32_t err = ((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) |
                               ((uint32_t)payload[2] << 8) | payload[3];
                assert(err == 0x01); /* PROTOCOL_ERROR */
                saw_s3_rst = true;
            } else if (ftype == 0x03 && sid == 5) {
                uint32_t err = ((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) |
                               ((uint32_t)payload[2] << 8) | payload[3];
                assert(err == 0x01); /* PROTOCOL_ERROR */
                saw_s5_rst = true;
            }
        }
        assert(saw_s1_data && saw_s3_rst && saw_s5_rst);
        assert(strcmp(seen_proto, "websocket") == 0);

        SSL_shutdown(client);
        SSL_free(client);
        SSL_CTX_free(client_ctx);
        close(sv[1]);
        pthread_join(tid, NULL);
    }

    /* 2. Invalid SETTINGS_ENABLE_CONNECT_PROTOCOL value (2) -> GOAWAY(PROTOCOL_ERROR). */
    {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        test_http2_server_ctx server_ctx = {.fd = sv[0],
                                            .result = make_error(CWIST_ERR_INT16),
                                            .handler = http2_test_handler,
                                            .standard_data = true};
        pthread_t tid;
        assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

        SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
        SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
        SSL *client = SSL_new(client_ctx);
        assert(SSL_set_fd(client, sv[1]) == 1 && SSL_connect(client) == 1);

        static const unsigned char bad_settings[] = {0x00, 0x00, 0x06, 0x04, 0x00, 0x00, 0x00, 0x00,
                                                     0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x02};
        assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
        assert(ssl_write_all(client, bad_settings, sizeof(bad_settings)) == 0);

        bool saw_goaway_proto_err = false;
        for (int i = 0; i < 8 && !saw_goaway_proto_err; ++i) {
            unsigned char hdr[9];
            if (ssl_read_exact(client, hdr, sizeof(hdr)) != 0) break;
            uint32_t flen = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
            uint8_t ftype = hdr[3];
            unsigned char payload[512] = {0};
            assert(flen <= sizeof(payload));
            if (flen > 0 && ssl_read_exact(client, payload, flen) != 0) break;
            if (ftype == 0x07 && flen >= 8) {
                uint32_t err = ((uint32_t)payload[4] << 24) | ((uint32_t)payload[5] << 16) |
                               ((uint32_t)payload[6] << 8) | payload[7];
                if (err == 0x01) saw_goaway_proto_err = true;
            }
        }
        assert(saw_goaway_proto_err);
        SSL_shutdown(client);
        SSL_free(client);
        SSL_CTX_free(client_ctx);
        close(sv[1]);
        pthread_join(tid, NULL);
    }

    /* 3. When CWIST_HTTP2_ENABLE_CONNECT_PROTOCOL=0, server omits 0x08 and
     * rejects :protocol with RST_STREAM(PROTOCOL_ERROR). */
    setenv("CWIST_HTTP2_ENABLE_CONNECT_PROTOCOL", "0", 1);
    {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        test_http2_server_ctx server_ctx = {.fd = sv[0],
                                            .result = make_error(CWIST_ERR_INT16),
                                            .handler = http2_test_handler,
                                            .standard_data = true};
        pthread_t tid;
        assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

        SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
        SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
        SSL *client = SSL_new(client_ctx);
        assert(SSL_set_fd(client, sv[1]) == 1 && SSL_connect(client) == 1);

        static const unsigned char empty_settings[] = {0x00, 0x00, 0x00, 0x04, 0x00,
                                                       0x00, 0x00, 0x00, 0x00};
        assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
        assert(ssl_write_all(client, empty_settings, sizeof(empty_settings)) == 0);

        unsigned char blk[256];
        size_t blen = 0;
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":method", "CONNECT");
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":protocol", "websocket");
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":scheme", "https");
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":path", "/chat");
        blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":authority", "example.com");
        assert(h2_test_send_headers_frame(client, 1, blk, blen, 0x05) == 0);

        bool saw_server_settings = false;
        bool saw_08 = false;
        bool saw_s1_rst = false;
        for (int i = 0; i < 12 && !(saw_server_settings && saw_s1_rst); ++i) {
            unsigned char hdr[9];
            assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
            uint32_t flen = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
            uint8_t ftype = hdr[3];
            uint8_t fflags = hdr[4];
            uint32_t sid = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                           ((uint32_t)hdr[7] << 8) | hdr[8];
            unsigned char payload[512] = {0};
            assert(flen <= sizeof(payload));
            if (flen > 0) assert(ssl_read_exact(client, payload, flen) == 0);
            if (ftype == 0x04 && !(fflags & 0x01)) {
                saw_server_settings = true;
                for (uint32_t off = 0; off + 6 <= flen; off += 6) {
                    uint16_t id = (uint16_t)(((uint16_t)payload[off] << 8) | payload[off + 1]);
                    if (id == 0x08) saw_08 = true;
                }
            } else if (ftype == 0x03 && sid == 1) {
                uint32_t err = ((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) |
                               ((uint32_t)payload[2] << 8) | payload[3];
                assert(err == 0x01); /* PROTOCOL_ERROR */
                saw_s1_rst = true;
            }
        }
        assert(saw_server_settings && !saw_08 && saw_s1_rst);
        SSL_shutdown(client);
        SSL_free(client);
        SSL_CTX_free(client_ctx);
        close(sv[1]);
        pthread_join(tid, NULL);
    }
    unsetenv("CWIST_HTTP2_ENABLE_CONNECT_PROTOCOL");
    printf("Passed HTTP/2 RFC 8441 Extended CONNECT.\n");
}

#ifdef CWIST_WS
static _Atomic int h2_ws_route_calls;

static void h2_ws_route_handler(cwist_websocket *ws) {
    (void)ws;
    atomic_fetch_add(&h2_ws_route_calls, 1);
}

static void h2_ws_app_ping(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring_assign(res->body, "pong");
}

/* TLS connection to @p app through the HTTPS pool; @p alpn is the only
 * protocol offered (length-prefixed). */
static SSL *h2_ws_app_connect(cwist_app *app, const char *alpn, int *fd) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    https_pool_submit(sv[0], app->ssl_ctx, app->https_request_handler, app);
    struct timeval tv = {.tv_sec = 5};
    assert(setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0);
    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL && SSL_set_fd(client, sv[1]) == 1);
    assert(SSL_set_alpn_protos(client, (const unsigned char *)alpn, (unsigned)strlen(alpn)) == 0);
    assert(SSL_connect(client) == 1);
    *fd = sv[1];
    return client;
}

static void h2_ws_app_disconnect(SSL *client, int fd) {
    SSL_CTX *client_ctx = SSL_get_SSL_CTX(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(fd);
}

/* cwist_app_ws() routes serve WebSocket over HTTP/1.1 only. An HTTP/2 app must
 * not offer Extended CONNECT by default, or a browser opens wss:// on its
 * HTTP/2 connection and never reaches the route (RFC 8441 section 3). */
static void test_http2_app_ws_route_no_extended_connect(void) {
    printf("Testing HTTP/2 app with a WebSocket route...\n");
    unsetenv("CWIST_HTTP2_ENABLE_CONNECT_PROTOCOL");
    assert(https_pool_init() == 0);
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_use_https(app, TEST_CERT, TEST_KEY).error.err_i16 == 0);
    assert(cwist_app_use_https2(app, true).error.err_i16 == 0);
    cwist_app_ws(app, "/ws", h2_ws_route_handler);
    cwist_app_get(app, "/ping", h2_ws_app_ping);

    /* HTTP/2: no 0x08 in SETTINGS; :protocol is malformed and resets only its
     * own stream. */
    int fd;
    SSL *client = h2_ws_app_connect(app, "\x02h2", &fd);
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, NULL, 0);
    unsigned char blk[256];
    size_t blen = 0;
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":method", "CONNECT");
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":protocol", "websocket");
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":scheme", "https");
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":path", "/ws");
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":authority", "localhost");
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, "sec-websocket-version", "13");
    assert(h2_test_send_headers_frame(client, 1, blk, blen, 0x04) == 0);
    blen = 0;
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":method", "GET");
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":scheme", "https");
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":path", "/ping");
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":authority", "localhost");
    assert(h2_test_send_headers_frame(client, 3, blk, blen, 0x05) == 0);

    bool saw_settings = false, s1_reset = false, s3_body = false;
    for (int i = 0; i < 32 && !(saw_settings && s1_reset && s3_body); ++i) {
        unsigned char fh[9];
        unsigned char payload[1024];
        assert(ssl_read_exact(client, fh, sizeof(fh)) == 0);
        uint32_t flen = ((uint32_t)fh[0] << 16) | ((uint32_t)fh[1] << 8) | fh[2];
        uint32_t sid = (((uint32_t)fh[5] & 0x7f) << 24) | ((uint32_t)fh[6] << 16) |
                       ((uint32_t)fh[7] << 8) | fh[8];
        assert(flen <= sizeof(payload));
        if (flen > 0) assert(ssl_read_exact(client, payload, flen) == 0);
        assert(fh[3] != 0x7); /* no GOAWAY */
        if (fh[3] == 0x4 && !(fh[4] & 0x1)) {
            for (uint32_t off = 0; off + 6 <= flen; off += 6)
                assert(((payload[off] << 8) | payload[off + 1]) != 0x08);
            saw_settings = true;
        } else if (sid == 1) {
            assert(fh[3] == 0x3 && flen == 4 && payload[3] == 0x01); /* PROTOCOL_ERROR */
            s1_reset = true;
        } else if (sid == 3 && fh[3] == 0x0 && flen > 0) {
            assert(flen == 4 && memcmp(payload, "pong", 4) == 0);
            s3_body = true;
        }
    }
    assert(saw_settings && s1_reset && s3_body);
    assert(atomic_load(&h2_ws_route_calls) == 0);
    h2_ws_app_disconnect(client, fd);

    /* HTTP/1.1 on the same app: the upgrade reaches the route. */
    client = h2_ws_app_connect(app, "\x08http/1.1", &fd);
    static const char upgrade[] = "GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n"
                                  "Connection: Upgrade\r\n"
                                  "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                  "Sec-WebSocket-Version: 13\r\n\r\n";
    assert(ssl_write_all(client, upgrade, sizeof(upgrade) - 1) == 0);
    char status[13] = {0};
    assert(ssl_read_exact(client, status, sizeof(status) - 1) == 0);
    assert(strcmp(status, "HTTP/1.1 101") == 0);
    /* The handler returns at once, and the server then closes the connection. */
    char rest[256];
    while (SSL_read(client, rest, sizeof(rest)) > 0) {
    }
    assert(atomic_load(&h2_ws_route_calls) == 1);
    h2_ws_app_disconnect(client, fd);

    https_pool_destroy();
    cwist_app_destroy(app);
    printf("Passed HTTP/2 app with a WebSocket route.\n");
}
#endif

static void *h2_sse_async_producer(void *arg) {
    cwist_sse_stream_t *stream = (cwist_sse_stream_t *)arg;
    struct timespec delay = {.tv_nsec = 40 * 1000000L};
    nanosleep(&delay, NULL);
    assert(cwist_sse_stream_send(stream, "tick", "1", 500, "hello-h2").error.err_i16 == 0);
    assert(cwist_sse_stream_comment(stream, "ping-h2").error.err_i16 == 0);
    assert(cwist_sse_stream_send(stream, "tick", "2", -1, "second-h2").error.err_i16 == 0);
    cwist_sse_stream_close(stream);
    return NULL;
}

static void h2_sse_handler(void *user_ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)user_ctx;
    (void)res;
    cwist_sse_stream_t *stream = cwist_sse_stream_open(req);
    assert(stream != NULL && req->upgraded);
    if (req->method == CWIST_HTTP_HEAD) {
        assert(cwist_sse_stream_send(stream, "head", NULL, -1, "nope").error.err_i16 != 0);
        cwist_sse_stream_close(stream);
        return;
    }
    pthread_t pt;
    assert(pthread_create(&pt, NULL, h2_sse_async_producer, stream) == 0);
    pthread_detach(pt);
}

static void test_http2_live_sse(void) {
    printf("Testing HTTP/2 live SSE streaming...\n");
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server_ctx = {.fd = sv[0],
                                        .result = make_error(CWIST_ERR_INT16),
                                        .handler = h2_sse_handler,
                                        .standard_data = true};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, http2_handler_server_thread, &server_ctx) == 0);

    SSL_CTX *client_ctx = SSL_CTX_new(TLS_client_method());
    assert(client_ctx != NULL);
    SSL_CTX_set_verify(client_ctx, SSL_VERIFY_NONE, NULL);
    SSL *client = SSL_new(client_ctx);
    assert(client != NULL && SSL_set_fd(client, sv[1]) == 1 && SSL_connect(client) == 1);

    /* Advertise small INITIAL_WINDOW_SIZE (32 bytes) to exercise HTTP/2 flow control! */
    static const unsigned char settings_small_win[] = {0x00, 0x00, 0x06, 0x04, 0x00, 0x00, 0x00,
                                                       0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00,
                                                       0x20};
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    assert(ssl_write_all(client, settings_small_win, sizeof(settings_small_win)) == 0);

    /* Stream 1: GET /events */
    unsigned char blk[128];
    size_t blen = 0;
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":method", "GET");
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":scheme", "https");
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":path", "/events");
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":authority", "localhost");
    assert(h2_test_send_headers_frame(client, 1, blk, blen, 0x05) == 0);

    /* Stream 3: HEAD /events */
    blen = 0;
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":method", "HEAD");
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":scheme", "https");
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":path", "/events");
    blen += h2_test_encode_literal(blk + blen, sizeof(blk) - blen, ":authority", "localhost");
    assert(h2_test_send_headers_frame(client, 3, blk, blen, 0x05) == 0);

    bool s1_headers = false, s1_end = false, s3_headers_end = false;
    char s1_body[1024] = {0};
    size_t s1_body_len = 0;
    for (int i = 0; i < 64 && !(s1_end && s3_headers_end); ++i) {
        unsigned char hdr[9];
        assert(ssl_read_exact(client, hdr, sizeof(hdr)) == 0);
        uint32_t flen = ((uint32_t)hdr[0] << 16) | ((uint32_t)hdr[1] << 8) | hdr[2];
        uint8_t ftype = hdr[3];
        uint8_t fflags = hdr[4];
        uint32_t sid = (((uint32_t)hdr[5] & 0x7f) << 24) | ((uint32_t)hdr[6] << 16) |
                       ((uint32_t)hdr[7] << 8) | hdr[8];
        unsigned char payload[1024] = {0};
        assert(flen < sizeof(payload));
        if (flen > 0) assert(ssl_read_exact(client, payload, flen) == 0);
        if (ftype == 0x01 && sid == 1) {
            assert((fflags & 0x01) == 0); /* END_STREAM must be 0 for GET SSE */
            assert(memmem(payload, flen, "text/event-stream", 17) != NULL);
            assert(memmem(payload, flen, "no-cache", 8) != NULL);
            assert(memmem(payload, flen, "connection", 10) == NULL);
            assert(memmem(payload, flen, "transfer-encoding", 17) == NULL);
            s1_headers = true;
        } else if (ftype == 0x00 && sid == 1) {
            assert(flen <= 32); /* respected INITIAL_WINDOW_SIZE = 32 */
            assert(s1_body_len + flen < sizeof(s1_body));
            if (flen > 0) {
                memcpy(s1_body + s1_body_len, payload, flen);
                s1_body_len += flen;
                s1_body[s1_body_len] = '\0';
                /* Return only the bytes consumed so the window stays at most 32. */
                const unsigned char update[4] = {0, 0, 0, (unsigned char)flen};
                test_http2_write_frame(client, 0x8, 0, 1, update, sizeof(update));
            }
            if (fflags & 0x01) s1_end = true;
        } else if (ftype == 0x01 && sid == 3) {
            assert((fflags & 0x01) != 0); /* END_STREAM = 1 for HEAD SSE */
            assert(memmem(payload, flen, "text/event-stream", 17) != NULL);
            s3_headers_end = true;
        } else if (ftype == 0x00 && sid == 3) {
            assert(false); /* HEAD must not emit DATA */
        }
    }
    assert(s1_headers && s1_end && s3_headers_end);
    assert(strcmp(s1_body,
                  "id: 1\nevent: tick\nretry: 500\ndata: hello-h2\n\n"
                  ": ping-h2\n\n"
                  "id: 2\nevent: tick\ndata: second-h2\n\n") == 0);

    SSL_shutdown(client);
    SSL_free(client);
    SSL_CTX_free(client_ctx);
    close(sv[1]);
    pthread_join(tid, NULL);
    printf("Passed HTTP/2 live SSE streaming.\n");
}

/* GET /events opens a live SSE stream; any other path gets a normal response. */
static void h2_sse_header_limit_handler(void *user_ctx, cwist_http_request *req,
                                        cwist_http_response *res) {
    (void)user_ctx;
    if (strcmp(req->path->data, "/events") != 0) {
        cwist_sstring_assign(res->body, "ok");
        return;
    }
    cwist_sse_stream_t *stream = cwist_sse_stream_open(req);
    assert(stream != NULL);
    cwist_sse_stream_close(stream);
}

/* SSE response headers over the peer's SETTINGS_MAX_HEADER_LIST_SIZE reset only
 * the SSE stream; another stream on the connection still completes. */
static void test_http2_sse_peer_max_header_list_size(void) {
    static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    /* SETTINGS_MAX_HEADER_LIST_SIZE (0x0006) = 200: less than the SSE headers. */
    static const unsigned char settings[] = {0x00, 0x06, 0x00, 0x00, 0x00, 0xc8};
    /* Stream 1: GET /events */
    static const unsigned char req_sse[] = {0x82, 0x87, 0x04, 0x07, '/',  'e',  'v',
                                            'e',  'n',  't',  's',  0x01, 0x01, 'h'};
    /* Stream 3: GET / */
    static const unsigned char req_small[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'h'};

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    test_http2_server_ctx server = {
        .fd = sv[0], .handler = h2_sse_header_limit_handler, .standard_data = true};
    pthread_t tid;
    SSL *client = test_http2_start_client(sv, &server, &tid);
    assert(ssl_write_all(client, preface, sizeof(preface) - 1) == 0);
    test_http2_write_frame(client, 0x4, 0, 0, settings, sizeof(settings));
    test_http2_write_frame(client, 0x1, 0x5, 1, req_sse, sizeof(req_sse));

    /* Request stream 3 only after the reset, so the connection must outlive it. */
    bool stream1_reset = false, stream3_end = false;
    for (int i = 0; i < 64 && !stream3_end; i++) {
        unsigned char fh[9];
        assert(ssl_read_exact(client, fh, sizeof(fh)) == 0);
        uint32_t flen = ((uint32_t)fh[0] << 16) | ((uint32_t)fh[1] << 8) | fh[2];
        uint32_t sid = (((uint32_t)fh[5] & 0x7f) << 24) | ((uint32_t)fh[6] << 16) |
                       ((uint32_t)fh[7] << 8) | fh[8];
        unsigned char payload[4096];
        assert(flen <= sizeof(payload));
        if (flen) assert(ssl_read_exact(client, payload, flen) == 0);
        assert(fh[3] != 0x7); /* must not GOAWAY the whole connection */
        if (sid == 1) {
            assert(!stream1_reset && fh[3] == 0x3 && flen == 4);
            assert(payload[0] == 0 && payload[1] == 0 && payload[2] == 0 &&
                   payload[3] == 0x2); /* INTERNAL_ERROR */
            stream1_reset = true;
            test_http2_write_frame(client, 0x1, 0x5, 3, req_small, sizeof(req_small));
        } else if (sid == 3 && fh[3] == 0x0 && flen > 0) {
            assert(flen == 2 && memcmp(payload, "ok", 2) == 0);
            stream3_end = (fh[4] & 0x1) != 0;
        }
    }
    assert(stream1_reset && stream3_end);

    test_http2_stop_client(client, sv[1], tid);
    printf("Passed HTTP/2 SSE peer SETTINGS_MAX_HEADER_LIST_SIZE enforcement.\n");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    test_hpack_integer_boundaries();
    test_http2_control_frame_validation();
    test_http2_settings_ack_payload();
    test_http2_settings_initial_window_size_overflow();
    test_http2_goaway_nonzero_stream();
    test_http2_empty_headers_frame();
    test_http2_roundtrip();
    test_http2_large_body_interleave();
    test_http2_ping();
    test_http2_frame_write_atomicity();
    test_http2_grpc_long_messages();
    test_http2_multi_stream_concurrent();
    test_http2_continuation();
#if defined(CWIST_TEST_WRAP) && !defined(CWIST_TLS_MBEDTLS)
    test_http2_partial_flush_retries_only_unsent_bytes();
#endif
    test_http2_flow_control();
    test_http2_stalled_stream_does_not_block_other_streams();
    test_http2_pacing_does_not_block_streams();
    test_http2_response_headers();
    test_http2_long_response_header_names();
    test_http2_split_cookie_fields();
    test_http2_invalid_final_status();
    test_http2_server_push();
    test_http2_server_push_long_authority();
    test_http2_server_push_large_body();
    test_http2_head_content_length();
    test_http2_hpack_errors_are_compression_errors();
    test_http2_decoded_header_list_limit();
    test_http2_hpack_expansion_limit();
    test_http2_hook_error_sends_reset();
    test_http2_hook_stream_content_length();
    test_http2_hook_stream_request_trailers();
    test_http2_refused_stream_first_fragment();
    test_http2_request_trailers();
    test_http2_hpack_incremental_indexing();
    test_http2_async_defer();
    test_http2_async_defer_rst_drops();
    test_http2_missing_pseudo_header();
    test_http2_request_validation();
    test_http2_nul_query_rejected();
    test_http2_malformed_headers_padding();
    test_http2_max_concurrent_streams();
    test_http2_refused_stream_keeps_hpack_state();
    test_http2_rapid_reset();
    test_http2_control_frame_flood();
    test_http2_window_update_credit();
    test_http2_idle_stream_rst();
    test_http2_continuation_flood();
    test_http2_closed_stream_reuse(false);
    test_http2_closed_stream_reuse(true);
    test_http2_lower_stream_trailers();
    static const unsigned char interleaved_ping[] = {0, 0, 8, 6, 0, 0, 0, 0, 0,
                                                     1, 2, 3, 4, 5, 6, 7, 8};
    static const unsigned char interleaved_settings[] = {0, 0, 0, 4, 0, 0, 0, 0, 0};
    static const unsigned char interleaved_data[] = {0, 0, 0, 0, 0, 0, 0, 0, 1};
    static const unsigned char interleaved_window[] = {0, 0, 4, 8, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    test_http2_continuation_interleave(interleaved_ping, sizeof(interleaved_ping));
    test_http2_continuation_interleave(interleaved_settings, sizeof(interleaved_settings));
    test_http2_continuation_interleave(interleaved_data, sizeof(interleaved_data));
    test_http2_continuation_interleave(interleaved_window, sizeof(interleaved_window));
    static const unsigned char padded_hi[] = {2, 'h', 'i', 0, 0};
    static const unsigned char padded_empty[] = {2, 0, 0};
    static const unsigned char invalid_padding[] = {5, 'h', 'i', 0, 0};
    test_http2_padded_data(padded_hi, sizeof(padded_hi), 0x09, false, false,
                           (const unsigned char *)"hi", 2);
    test_http2_padded_data(padded_hi, sizeof(padded_hi), 0x08, true, false,
                           (const unsigned char *)"hi", 2);
    test_http2_padded_data(NULL, 0, 0x01, false, false, (const unsigned char *)"", 0);
    test_http2_padded_data(padded_empty, sizeof(padded_empty), 0x09, false, false,
                           (const unsigned char *)"", 0);
    test_http2_padded_data(invalid_padding, sizeof(invalid_padding), 0x09, false, true, NULL, 0);
    test_http2_padded_data(NULL, 0, 0x09, false, true, NULL, 0);
    test_http2_data_frame_size(16384, false);
    test_http2_data_frame_size(16385, true);
    test_http2_oversized_frame(0x01, true);
    test_http2_oversized_frame(0x20, false);
    test_http2_paused_417_skips_dispatch();
    test_http2_content_length_rst_budget();
    test_http2_settings_ack_flood();
    test_http2_push_max_concurrent_zero();
    test_http2_priority_idle_even_stream();
    test_http2_head_long_content_length();
    test_http2_response_stream_and_sanitization();
    test_http2_split_trailer_headers_continuation();
    test_http2_peer_max_header_list_size();
    test_http2_sequenced_data_trailing_headers();
    test_http2_push_does_not_count_against_client_concurrency();
    test_http2_concurrent_settings_header_table_size_frame_limit();
    test_http2_rfc8441_extended_connect();
#ifdef CWIST_WS
    test_http2_app_ws_route_no_extended_connect();
#endif
    test_http2_live_sse();
    test_http2_sse_peer_max_header_list_size();
    printf("All HTTP/2 tests passed!\n");
    return 0;
}
