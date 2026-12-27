#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/test_client.h>
#include <cwist/net/grpc/grpc.h>
#include "../../src/net/grpc/grpc_status_message.h"
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#ifdef CWIST_TEST_WRAP
static int fail_body;
static int fail_message;
static int fail_header;
cwist_error_t __real_cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                           const char *value);
cwist_error_t __wrap_cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                           const char *value) {
    if (fail_header && strcmp(key, "grpc-accept-encoding") == 0)
        return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_http_header_add(head, key, value);
}
cwist_error_t __real_cwist_sstring_assign_len(cwist_sstring *str, const char *data, size_t len);
cwist_error_t __wrap_cwist_sstring_assign_len(cwist_sstring *str, const char *data, size_t len) {
    if (fail_body && data && len >= 5 && (unsigned char)data[0] <= 1)
        return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_sstring_assign_len(str, data, len);
}
void *__real_cwist_alloc(size_t size);
void *__wrap_cwist_alloc(size_t size) {
    if (fail_message && (size == 4 || size == 28)) return NULL;
    return __real_cwist_alloc(size);
}
#endif

static void echo_unary(cwist_http_request *req, cwist_http_response *res,
                       const cwist_grpc_message *message, void *user_ctx) {
    (void)req;
    const char *prefix = (const char *)user_ctx;
    cwist_pb_reader reader;
    cwist_pb_reader_init(&reader, message->data, message->len);
    cwist_pb_field field;
    const char *input = NULL;
    size_t input_len = 0;
    while (cwist_pb_read_field(&reader, &field) > 0) {
        if (field.number == 1 && field.wire_type == CWIST_PB_LEN) {
            input = (const char *)field.bytes;
            input_len = field.len;
        }
    }
    assert(input != NULL);

    char out[128];
    int n = snprintf(out, sizeof(out), "%s:%.*s", prefix ? prefix : "echo", (int)input_len, input);
    assert(n > 0);

    cwist_pb_writer writer;
    cwist_pb_writer_init(&writer);
    assert(cwist_pb_write_string_field(&writer, 1, out) == 0);
    assert(cwist_pb_write_uint64_field(&writer, 2, 7) == 0);
    cwist_grpc_set_response(res, CWIST_GRPC_OK, NULL, writer.data, writer.len);
    cwist_pb_writer_free(&writer);
}

static void echo_stream(cwist_grpc_stream *stream, void *user_ctx) {
    const char *prefix = (const char *)user_ctx;
    for (size_t i = 0; i < stream->message_count; i++) {
        cwist_pb_reader reader;
        cwist_pb_reader_init(&reader, stream->messages[i].data, stream->messages[i].len);
        cwist_pb_field field;
        const char *input = NULL;
        size_t input_len = 0;
        while (cwist_pb_read_field(&reader, &field) > 0) {
            if (field.number == 1 && field.wire_type == CWIST_PB_LEN) {
                input = (const char *)field.bytes;
                input_len = field.len;
            }
        }
        assert(input != NULL);

        char out[128];
        int n = snprintf(out, sizeof(out), "%s-%zu:%.*s", prefix ? prefix : "stream", i + 1,
                         (int)input_len, input);
        assert(n > 0);

        cwist_pb_writer writer;
        cwist_pb_writer_init(&writer);
        assert(cwist_pb_write_string_field(&writer, 1, out) == 0);
        assert(cwist_grpc_stream_send(stream, writer.data, writer.len) == 0);
        cwist_pb_writer_free(&writer);
    }
    cwist_grpc_stream_close(stream, CWIST_GRPC_OK, NULL);
}

typedef struct grpc_size_ctx {
    size_t calls;
    size_t message_len;
} grpc_size_ctx;

static void size_unary(cwist_http_request *req, cwist_http_response *res,
                       const cwist_grpc_message *message, void *user_ctx) {
    (void)req;
    grpc_size_ctx *ctx = user_ctx;
    ctx->calls++;
    ctx->message_len = message->len;
    cwist_grpc_set_response(res, CWIST_GRPC_OK, NULL, NULL, 0);
}

static void size_stream(cwist_grpc_stream *stream, void *user_ctx) {
    grpc_size_ctx *ctx = user_ctx;
    ctx->calls++;
    if (stream->message_count > 0) ctx->message_len = stream->messages[0].len;
    cwist_grpc_stream_close(stream, CWIST_GRPC_OK, NULL);
}

static void meta_unary(cwist_http_request *req, cwist_http_response *res,
                       const cwist_grpc_message *message, void *user_ctx) {
    (void)message;
    (void)user_ctx;
    /* Metadata normalization: case-insensitive textual lookup, and a
     * base64-decoded *-bin value. */
    const char *meta = cwist_grpc_metadata_get(req, "x-meta-echo");
    assert(meta != NULL && strcmp(meta, "hello-meta") == 0);
    uint8_t bin[16];
    size_t bin_len = 0;
    assert(cwist_grpc_metadata_get_binary(req, "trace-bin", bin, sizeof(bin), &bin_len) == 0);
    assert(bin_len == 3 && memcmp(bin, "\x01\x02\x03", 3) == 0);

    cwist_pb_writer writer;
    cwist_pb_writer_init(&writer);
    assert(cwist_pb_write_string_field(&writer, 1, meta) == 0);
    cwist_grpc_set_response(res, CWIST_GRPC_OK, NULL, writer.data, writer.len);
    cwist_pb_writer_free(&writer);
}

static void recv_stream(cwist_grpc_stream *stream, void *user_ctx) {
    (void)user_ctx;
    /* Exercise the buffered-path recv API: it must replay every decoded
     * message in order, then report EOF. */
    cwist_grpc_message msg;
    size_t seen = 0;
    int rc;
    while ((rc = cwist_grpc_stream_recv(stream, &msg)) == 1) {
        cwist_pb_reader reader;
        cwist_pb_reader_init(&reader, msg.data, msg.len);
        cwist_pb_field field;
        const char *input = NULL;
        size_t input_len = 0;
        while (cwist_pb_read_field(&reader, &field) > 0) {
            if (field.number == 1 && field.wire_type == CWIST_PB_LEN) {
                input = (const char *)field.bytes;
                input_len = field.len;
            }
        }
        assert(input != NULL);
        cwist_pb_writer writer;
        cwist_pb_writer_init(&writer);
        char out[128];
        snprintf(out, sizeof(out), "recv-%zu:%.*s", seen + 1, (int)input_len, input);
        assert(cwist_pb_write_string_field(&writer, 1, out) == 0);
        assert(cwist_grpc_stream_send(stream, writer.data, writer.len) == 0);
        cwist_pb_writer_free(&writer);
        seen++;
    }
    assert(rc == 0);
    assert(seen == stream->message_count);
    assert(cwist_grpc_stream_deadline_remaining_ms(stream) == UINT64_MAX);
    cwist_grpc_stream_close(stream, CWIST_GRPC_OK, NULL);
}

/* gzip-compress with zlib (client side of the compression test). */
static void gzip_compress(const uint8_t *in, size_t in_len, uint8_t **out, size_t *out_len) {
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    assert(deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8,
                        Z_DEFAULT_STRATEGY) == Z_OK);
    size_t cap = deflateBound(&zs, in_len) + 32;
    uint8_t *buf = cwist_alloc(cap);
    assert(buf != NULL);
    zs.next_in = (Bytef *)in;
    zs.avail_in = (uInt)in_len;
    zs.next_out = buf;
    zs.avail_out = (uInt)cap;
    assert(deflate(&zs, Z_FINISH) == Z_STREAM_END);
    *out_len = cap - zs.avail_out;
    *out = buf;
    deflateEnd(&zs);
}

static cwist_http_response *request_gzip_zeros(cwist_test_client *client, const char *path,
                                               size_t plain_len) {
    uint8_t *plain = cwist_alloc(plain_len);
    assert(plain != NULL);
    memset(plain, 0, plain_len);
    uint8_t *zipped = NULL;
    size_t zipped_len = 0;
    gzip_compress(plain, plain_len, &zipped, &zipped_len);
    uint8_t *frame = NULL;
    size_t frame_len = 0;
    assert(cwist_grpc_encode_message(zipped, zipped_len, 1, &frame, &frame_len) == 0);

    static const cwist_test_client_kv headers[] = {{"grpc-encoding", "gzip"}};
    cwist_test_client_request_options opts = {
        .body = (const char *)frame,
        .body_len = frame_len,
        .content_type = "application/grpc",
        .headers = headers,
        .header_count = 1,
    };
    cwist_http_response *res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, path, &opts);
    cwist_free(frame);
    cwist_free(zipped);
    cwist_free(plain);
    return res;
}

static void test_gzip_inflate(const uint8_t *in, size_t in_len, uint8_t **out, size_t *out_len) {
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    assert(inflateInit2(&zs, 16 + MAX_WBITS) == Z_OK);
    size_t cap = in_len * 4 + 1024;
    uint8_t *buf = (uint8_t *)cwist_alloc(cap);
    assert(buf != NULL);
    zs.next_in = (Bytef *)in;
    zs.avail_in = (uInt)in_len;
    zs.next_out = buf;
    zs.avail_out = (uInt)cap;
    assert(inflate(&zs, Z_FINISH) == Z_STREAM_END);
    *out_len = cap - zs.avail_out;
    *out = buf;
    inflateEnd(&zs);
}

static void decode_compressed_response(cwist_http_response *res, const char *expected) {
    assert(res != NULL);
    assert(res->status_code == CWIST_HTTP_OK);
    assert(strcmp(cwist_http_header_get(res->headers, "content-type"), "application/grpc") == 0);
    assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "0") == 0);
    assert(strcmp(cwist_http_header_get(res->headers, "grpc-encoding"), "gzip") == 0);

    cwist_grpc_message msg;
    assert(cwist_grpc_decode_message(res->body->data, res->body->size, &msg) == 0);
    assert(msg.compressed == 1);

    uint8_t *plain = NULL;
    size_t plain_len = 0;
    test_gzip_inflate(msg.data, msg.len, &plain, &plain_len);

    cwist_pb_reader reader;
    cwist_pb_reader_init(&reader, plain, plain_len);
    cwist_pb_field field;
    int saw_text = 0;
    int saw_code = 0;
    while (cwist_pb_read_field(&reader, &field) > 0) {
        if (field.number == 1 && field.wire_type == CWIST_PB_LEN) {
            assert(field.len == strlen(expected));
            assert(memcmp(field.bytes, expected, field.len) == 0);
            saw_text = 1;
        } else if (field.number == 2 && field.wire_type == CWIST_PB_VARINT) {
            assert(field.varint == 7);
            saw_code = 1;
        }
    }
    assert(saw_text && saw_code);
    cwist_free(plain);
}

static void decode_response(cwist_http_response *res, const char *expected) {
    assert(res != NULL);
    assert(res->status_code == CWIST_HTTP_OK);
    assert(strcmp(cwist_http_header_get(res->headers, "content-type"), "application/grpc") == 0);
    assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "0") == 0);

    cwist_grpc_message msg;
    assert(cwist_grpc_decode_message(res->body->data, res->body->size, &msg) == 0);
    assert(msg.compressed == 0);

    cwist_pb_reader reader;
    cwist_pb_reader_init(&reader, msg.data, msg.len);
    cwist_pb_field field;
    int saw_text = 0;
    int saw_code = 0;
    while (cwist_pb_read_field(&reader, &field) > 0) {
        if (field.number == 1 && field.wire_type == CWIST_PB_LEN) {
            assert(field.len == strlen(expected));
            assert(memcmp(field.bytes, expected, field.len) == 0);
            saw_text = 1;
        } else if (field.number == 2 && field.wire_type == CWIST_PB_VARINT) {
            assert(field.varint == 7);
            saw_code = 1;
        }
    }
    assert(saw_text && saw_code);
}

static void append_grpc_string_frame(cwist_sstring *body, const char *value) {
    cwist_pb_writer pb;
    cwist_pb_writer_init(&pb);
    assert(cwist_pb_write_string_field(&pb, 1, value) == 0);

    uint8_t *frame = NULL;
    size_t frame_len = 0;
    assert(cwist_grpc_encode_message(pb.data, pb.len, 0, &frame, &frame_len) == 0);
    cwist_error_t append_err = cwist_sstring_append_len(body, (char *)frame, frame_len);
    assert(cwist_error_is_ok(&append_err));

    cwist_free(frame);
    cwist_pb_writer_free(&pb);
}

static void assert_stream_response(cwist_http_response *res, const char **expected,
                                   size_t expected_count) {
    assert(res != NULL);
    assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "0") == 0);

    size_t offset = 0;
    size_t seen = 0;
    while (offset < res->body->size) {
        cwist_grpc_message msg;
        assert(cwist_grpc_decode_next_message(res->body->data, res->body->size, &offset, &msg) ==
               0);
        assert(seen < expected_count);
        cwist_pb_reader reader;
        cwist_pb_reader_init(&reader, msg.data, msg.len);
        cwist_pb_field field;
        int saw_text = 0;
        while (cwist_pb_read_field(&reader, &field) > 0) {
            if (field.number == 1 && field.wire_type == CWIST_PB_LEN) {
                assert(field.len == strlen(expected[seen]));
                assert(memcmp(field.bytes, expected[seen], field.len) == 0);
                saw_text = 1;
            }
        }
        assert(saw_text);
        seen++;
    }
    assert(seen == expected_count);
}

static int decoder_count(void *ctx, const cwist_grpc_message *message) {
    size_t *count = ctx;
    assert(message->compressed == 0);
    (*count)++;
    return 0;
}

/* --- unregistration (#602) --- */

typedef struct {
    int calls;
    int released;
    cwist_app *app;     /* when set, the handler unregisters its own method */
    int released_during_call;
} unreg_ctx;

static void unreg_release(void *user_ctx) {
    unreg_ctx *ctx = user_ctx;
    ctx->released++;
}

static void unreg_unary(cwist_http_request *req, cwist_http_response *res,
                        const cwist_grpc_message *message, void *user_ctx) {
    (void)req;
    unreg_ctx *ctx = user_ctx;
    ctx->calls++;
    if (ctx->app) {
        /* The running call pins the method: release must wait for it. */
        assert(cwist_app_grpc_unregister(ctx->app, "cwist.test.Unreg", "Unary", unreg_release) ==
               0);
        ctx->released_during_call = ctx->released;
    }
    cwist_grpc_set_response(res, CWIST_GRPC_OK, NULL, message->data, message->len);
}

static void unreg_stream(cwist_grpc_stream *stream, void *user_ctx) {
    unreg_ctx *ctx = user_ctx;
    ctx->calls++;
    if (ctx->app) {
        assert(cwist_app_grpc_unregister(ctx->app, "cwist.test.Unreg", "Stream", unreg_release) ==
               0);
        ctx->released_during_call = ctx->released;
    }
    stream->status = CWIST_GRPC_OK;
}

static const char *unreg_call(cwist_test_client *client, const char *path, const uint8_t *frame,
                              size_t frame_len, char *status, size_t status_len) {
    cwist_test_client_request_options opts = {
        .body = (const char *)frame,
        .body_len = frame_len,
        .content_type = "application/grpc",
    };
    cwist_http_response *res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, path, &opts);
    assert(res != NULL);
    const char *value = cwist_http_header_get(res->headers, "grpc-status");
    assert(value != NULL);
    snprintf(status, status_len, "%s", value);
    cwist_http_response_destroy(res);
    return status;
}

static void test_unregister(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    cwist_test_client *client = cwist_test_client_create(app);
    assert(client != NULL);
    uint8_t *frame = NULL;
    size_t frame_len = 0;
    assert(cwist_grpc_encode_message("x", 1, 0, &frame, &frame_len) == 0);
    char status[16];

    /* Unary and streaming removal: new calls get UNIMPLEMENTED (12) and the
     * release callback runs once, immediately, when nothing is in flight. */
    unreg_ctx unary = {0}, stream = {0};
    assert(cwist_app_grpc_unary(app, "cwist.test.Unreg", "Unary", unreg_unary, &unary) == 0);
    assert(cwist_app_grpc_stream(app, "cwist.test.Unreg", "Stream", unreg_stream, &stream) == 0);
    assert(strcmp(unreg_call(client, "/cwist.test.Unreg/Unary", frame, frame_len, status,
                             sizeof(status)),
                  "0") == 0);
    assert(strcmp(unreg_call(client, "/cwist.test.Unreg/Stream", frame, frame_len, status,
                             sizeof(status)),
                  "0") == 0);
    assert(cwist_app_grpc_unregister(app, "cwist.test.Unreg", "Unary", unreg_release) == 0);
    assert(cwist_app_grpc_unregister(app, "cwist.test.Unreg", "Stream", unreg_release) == 0);
    assert(unary.released == 1 && stream.released == 1);
    assert(strcmp(unreg_call(client, "/cwist.test.Unreg/Unary", frame, frame_len, status,
                             sizeof(status)),
                  "12") == 0);
    assert(strcmp(unreg_call(client, "/cwist.test.Unreg/Stream", frame, frame_len, status,
                             sizeof(status)),
                  "12") == 0);
    assert(unary.calls == 1 && stream.calls == 1);

    /* Unknown methods and bad arguments fail without side effects. */
    assert(cwist_app_grpc_unregister(app, "cwist.test.Unreg", "Unary", unreg_release) == -1);
    assert(cwist_app_grpc_unregister(app, "cwist.test.Unreg", "Missing", NULL) == -1);
    assert(cwist_app_grpc_unregister(NULL, "cwist.test.Unreg", "Unary", NULL) == -1);
    assert(cwist_app_grpc_unregister(app, "", "Unary", NULL) == -1);
    assert(cwist_app_grpc_unregister(app, "cwist.test.Unreg", NULL, NULL) == -1);
    assert(unary.released == 1);

    /* Replacement after removal: the same path serves again, and its kind may change. */
    unreg_ctx again = {0};
    assert(cwist_app_grpc_stream(app, "cwist.test.Unreg", "Unary", unreg_stream, &again) == 0);
    assert(strcmp(unreg_call(client, "/cwist.test.Unreg/Unary", frame, frame_len, status,
                             sizeof(status)),
                  "0") == 0);
    assert(again.calls == 1 && unary.calls == 1);
    assert(cwist_app_grpc_unregister(app, "cwist.test.Unreg", "Unary", NULL) == 0);

    /* A call that removes its own method defers release until it returns. */
    unreg_ctx self_unary = {.app = app}, self_stream = {.app = app};
    assert(cwist_app_grpc_unary(app, "cwist.test.Unreg", "Unary", unreg_unary, &self_unary) == 0);
    assert(cwist_app_grpc_stream(app, "cwist.test.Unreg", "Stream", unreg_stream, &self_stream) ==
           0);
    assert(strcmp(unreg_call(client, "/cwist.test.Unreg/Unary", frame, frame_len, status,
                             sizeof(status)),
                  "0") == 0);
    assert(strcmp(unreg_call(client, "/cwist.test.Unreg/Stream", frame, frame_len, status,
                             sizeof(status)),
                  "0") == 0);
    assert(self_unary.released_during_call == 0 && self_unary.released == 1);
    assert(self_stream.released_during_call == 0 && self_stream.released == 1);

    /* Health cleanup: removing one method removes the service and its
     * registry; it can then be registered from scratch. */
    assert(cwist_app_grpc_health(app) == 0);
    assert(cwist_app_grpc_health_set_status(app, "cwist.test.Unreg", 1) == 0);
    assert(cwist_app_grpc_unregister(app, "grpc.health.v1.Health", "Watch", unreg_release) == 0);
    assert(cwist_app_grpc_health_set_status(app, "cwist.test.Unreg", 1) == -1);
    assert(cwist_app_grpc_health_watchers(app) == -1);
    assert(strcmp(unreg_call(client, "/grpc.health.v1.Health/Check", frame, frame_len, status,
                             sizeof(status)),
                  "12") == 0);
    assert(cwist_app_grpc_unregister(app, "grpc.health.v1.Health", "Check", NULL) == -1);
    assert(cwist_app_grpc_health(app) == 0);
    assert(cwist_app_grpc_health_watchers(app) == 0);
    assert(cwist_app_grpc_health_set_status(app, "cwist.test.Unreg", 0) == 0);

    /* Built-ins own their context: an application handler cannot overwrite one. */
    unreg_ctx hijack = {0};
    assert(cwist_app_grpc_unary(app, "grpc.health.v1.Health", "Check", unreg_unary, &hijack) == -1);
    assert(cwist_app_grpc_reflection(app) == 0);
    assert(cwist_app_grpc_reflection(app) == 0);
    assert(cwist_app_grpc_unregister(app, "grpc.reflection.v1alpha.ServerReflection",
                                     "ServerReflectionInfo", NULL) == 0);
    assert(cwist_app_grpc_reflection(app) == 0);

    cwist_test_client_destroy(client);
    cwist_app_destroy(app); /* frees the re-registered health registry */
    cwist_free(frame);
    printf("gRPC unregister tests passed.\n");
}

#ifdef CWIST_TEST_WRAP
static void test_response_failures(void) {
    cwist_http_response *res = cwist_http_response_create();
    fail_message = 1;
    cwist_grpc_set_response(res, CWIST_GRPC_OK, "x", NULL, 0);
    fail_message = 0;
    assert(res->status_code == CWIST_HTTP_INTERNAL_ERROR);
    const char *grpc_status = cwist_http_header_get(res->headers, "grpc-status");
    assert(grpc_status == NULL || strcmp(grpc_status, "13") == 0);
    cwist_http_response_destroy(res);

    res = cwist_http_response_create();
    fail_body = 1;
    cwist_grpc_set_response(res, CWIST_GRPC_OK, NULL, "x", 1);
    fail_body = 0;
    assert(res->status_code == CWIST_HTTP_INTERNAL_ERROR);
    grpc_status = cwist_http_header_get(res->headers, "grpc-status");
    assert(grpc_status == NULL || strcmp(grpc_status, "13") == 0);
    cwist_http_response_destroy(res);

    res = cwist_http_response_create();
    fail_message = 1;
    cwist_grpc_set_response(res, CWIST_GRPC_INVALID_ARGUMENT, "bad input", NULL, 0);
    fail_message = 0;
    assert(res->status_code == CWIST_HTTP_INTERNAL_ERROR);
    grpc_status = cwist_http_header_get(res->headers, "grpc-status");
    assert(grpc_status == NULL || strcmp(grpc_status, "13") == 0);
    cwist_http_response_destroy(res);

    res = cwist_http_response_create();
    fail_header = 1;
    cwist_grpc_set_response(res, CWIST_GRPC_OK, NULL, "x", 1);
    fail_header = 0;
    assert(res->status_code == CWIST_HTTP_INTERNAL_ERROR);
    grpc_status = cwist_http_header_get(res->headers, "grpc-status");
    assert(grpc_status && strcmp(grpc_status, "13") == 0);
    cwist_http_response_destroy(res);
}
#endif

static void slow_unary(cwist_http_request *req, cwist_http_response *res,
                       const cwist_grpc_message *message, void *user_ctx) {
    (void)req;
    (void)message;
    int *calls = (int *)user_ctx;
    if (calls) (*calls)++;
    struct timespec ts = {0, 50 * 1000 * 1000L}; /* 50ms */
    nanosleep(&ts, NULL);
    cwist_grpc_set_response(res, CWIST_GRPC_OK, NULL, "ok", 2);
}

static void test_unary_grpc_timeout(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    int calls = 0;
    assert(cwist_app_grpc_unary(app, "cwist.test.Timeout", "Slow", slow_unary, &calls) == 0);

    cwist_test_client *client = cwist_test_client_create(app);
    assert(client != NULL);

    uint8_t *frame = NULL;
    size_t frame_len = 0;
    assert(cwist_grpc_encode_message("hi", 2, 0, &frame, &frame_len) == 0);

    /* 1) grpc-timeout: 0m expires immediately without invoking the handler. */
    static const cwist_test_client_kv hdr0[] = {{"grpc-timeout", "0m"}};
    cwist_test_client_request_options opts0 = {
        .body = (const char *)frame,
        .body_len = frame_len,
        .content_type = "application/grpc",
        .headers = hdr0,
        .header_count = 1,
    };
    cwist_http_response *res =
        cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Timeout/Slow", &opts0);
    assert(res != NULL);
    assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "4") == 0);
    assert(calls == 0);
    cwist_http_response_destroy(res);

    /* 2) Slow unary handler (50ms) exceeding grpc-timeout: 15m -> DEADLINE_EXCEEDED. */
    static const cwist_test_client_kv hdr1[] = {{"grpc-timeout", "15m"}};
    cwist_test_client_request_options opts1 = {
        .body = (const char *)frame,
        .body_len = frame_len,
        .content_type = "application/grpc",
        .headers = hdr1,
        .header_count = 1,
    };
    res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Timeout/Slow", &opts1);
    assert(res != NULL);
    assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "4") == 0);
    assert(calls == 1);
    cwist_http_response_destroy(res);

    /* 3) Generous grpc-timeout: 5S -> OK. */
    static const cwist_test_client_kv hdr2[] = {{"grpc-timeout", "5S"}};
    cwist_test_client_request_options opts2 = {
        .body = (const char *)frame,
        .body_len = frame_len,
        .content_type = "application/grpc",
        .headers = hdr2,
        .header_count = 1,
    };
    res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Timeout/Slow", &opts2);
    assert(res != NULL);
    assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "0") == 0);
    assert(calls == 2);
    cwist_http_response_destroy(res);

    cwist_free(frame);
    cwist_test_client_destroy(client);
    cwist_app_destroy(app);
}

typedef struct {
    cwist_app *src;
    volatile int stop;
} clone_race_ctx;

static void *clone_mutator_thread(void *arg) {
    clone_race_ctx *ctx = (clone_race_ctx *)arg;
    for (int i = 0; i < 60 && !ctx->stop; i++) {
        (void)cwist_app_grpc_health_set_status(ctx->src, "svc.A", i & 1);
        (void)cwist_app_grpc_unary(ctx->src, "cwist.test.Race", "Dyn", slow_unary, NULL);
        (void)cwist_app_grpc_unregister(ctx->src, "cwist.test.Race", "Dyn", NULL);
    }
    return NULL;
}

static void test_routes_clone_concurrent(void) {
    cwist_app *src = cwist_app_create();
    assert(src != NULL);
    assert(cwist_app_grpc_health(src) == 0);
    assert(cwist_app_grpc_health_set_status(src, "svc.A", 1) == 0);
    assert(cwist_app_grpc_reflection(src) == 0);
    assert(cwist_app_grpc_unary(src, "cwist.test.Race", "Stable", slow_unary, NULL) == 0);

    clone_race_ctx ctx = {.src = src, .stop = 0};
    pthread_t th;
    assert(pthread_create(&th, NULL, clone_mutator_thread, &ctx) == 0);
    for (int i = 0; i < 40; i++) {
        cwist_app *dst = cwist_app_create();
        assert(dst != NULL);
        assert(cwist_grpc_routes_clone(dst, src) == 0);
        cwist_app_destroy(dst);
    }
    ctx.stop = 1;
    pthread_join(th, NULL);
    cwist_app_destroy(src);
}

static int dummy_decode_cb(void *ctx, const cwist_grpc_message *message) {
    (void)ctx;
    (void)message;
    return 0;
}

static void *decoder_gc_worker(void *arg) {
    cwist_grpc_decoder *dec = (cwist_grpc_decoder *)arg;
    /* Feed header (10 bytes) + 2 bytes of payload so decoder->payload stays allocated. */
    static const uint8_t partial[7] = {0, 0, 0, 0, 10, 'a', 'b'};
    assert(cwist_grpc_decoder_feed(dec, partial, sizeof(partial), dummy_decode_cb, NULL) == 0);
    assert(dec->payload != NULL);
    /* Thread exit runs the full-GC scope sweep; disowned decoder->payload must survive. */
    return NULL;
}

static void test_decoder_full_gc_cross_thread(void) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        cwist_full_gc(true);
        cwist_grpc_decoder dec;
        cwist_grpc_decoder_init(&dec, 1024);
        pthread_t th;
        assert(pthread_create(&th, NULL, decoder_gc_worker, &dec) == 0);
        pthread_join(th, NULL);
        assert(dec.payload != NULL && dec.payload[0] == 'a' && dec.payload[1] == 'b');
        cwist_grpc_decoder_destroy(&dec);
        _exit(0);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

typedef struct {
    int magic;
    int *release_count;
} clone_owned_ctx;

static void clone_owned_release(void *user_ctx) {
    clone_owned_ctx *c = (clone_owned_ctx *)user_ctx;
    assert(c->magic == 0x51a7c0de);
    (*c->release_count)++;
    cwist_free(c);
}

static void clone_owned_handler(cwist_http_request *req, cwist_http_response *res,
                                const cwist_grpc_message *message, void *user_ctx) {
    (void)req;
    (void)message;
    clone_owned_ctx *c = (clone_owned_ctx *)user_ctx;
    assert(c != NULL && c->magic == 0x51a7c0de);
    cwist_grpc_set_response(res, CWIST_GRPC_OK, NULL, "ok", 2);
}

static void test_routes_clone_release_lifetime(void) {
    int release_count = 0;
    clone_owned_ctx *ctx = (clone_owned_ctx *)cwist_alloc(sizeof(*ctx));
    assert(ctx != NULL);
    ctx->magic = 0x51a7c0de;
    ctx->release_count = &release_count;

    cwist_app *src = cwist_app_create();
    cwist_app *dst = cwist_app_create();
    assert(src != NULL && dst != NULL);
    assert(cwist_app_grpc_unary_ex(src, "cwist.test.Clone", "Owned", clone_owned_handler, ctx,
                                   clone_owned_release) == 0);
    assert(cwist_grpc_routes_clone(dst, src) == 0);

    /* Destroying src must NOT free user_ctx while dst still holds the cloned route. */
    cwist_app_destroy(src);
    assert(release_count == 0);

    uint8_t *frame = NULL;
    size_t frame_len = 0;
    assert(cwist_grpc_encode_message(NULL, 0, 0, &frame, &frame_len) == 0);
    cwist_test_client *client = cwist_test_client_create(dst);
    assert(client != NULL);
    cwist_test_client_request_options opts = {
        .body = (const char *)frame,
        .body_len = frame_len,
        .content_type = "application/grpc",
    };
    cwist_http_response *res =
        cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Clone/Owned", &opts);
    assert(res != NULL && strcmp(cwist_http_header_get(res->headers, "grpc-status"), "0") == 0);
    cwist_http_response_destroy(res);
    cwist_test_client_destroy(client);
    cwist_free(frame);

    /* Once dst is destroyed too, release runs exactly once. */
    cwist_app_destroy(dst);
    assert(release_count == 1);
}

static void noop_stream_handler(cwist_grpc_stream *stream, void *user_ctx) {
    (void)user_ctx;
    cwist_grpc_stream_close(stream, CWIST_GRPC_OK, NULL);
}

static void test_buffered_stream_message_count_cap(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_grpc_stream(app, "cwist.test.Cap", "Many", noop_stream_handler, NULL) == 0);

    /* 4097 empty 5-byte gRPC frames (20485 bytes, well below 16 MiB) must hit
     * the buffered stream message-count limit with RESOURCE_EXHAUSTED. */
    size_t body_len = 4097u * 5u;
    uint8_t *body = (uint8_t *)cwist_alloc(body_len);
    assert(body != NULL);
    memset(body, 0, body_len);

    cwist_test_client *client = cwist_test_client_create(app);
    assert(client != NULL);
    cwist_test_client_request_options opts = {
        .body = (const char *)body,
        .body_len = body_len,
        .content_type = "application/grpc",
    };
    cwist_http_response *res =
        cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Cap/Many", &opts);
    assert(res != NULL && strcmp(cwist_http_header_get(res->headers, "grpc-status"), "8") == 0);
    cwist_http_response_destroy(res);
    cwist_test_client_destroy(client);
    cwist_free(body);
    cwist_app_destroy(app);
}

static void test_mixed_stream_inflate_budget(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    grpc_size_ctx stream_size = {0};
    assert(cwist_app_grpc_stream(app, "cwist.test.Mixed", "Size", size_stream, &stream_size) == 0);
    cwist_test_client *client = cwist_test_client_create(app);
    assert(client != NULL);

    /* Uncompressed message around 60% of CWIST_HTTP_MAX_BODY_SIZE + small gzip message
     * must succeed without double-counting the uncompressed message (#2003). */
    size_t big_len = ((size_t)CWIST_HTTP_MAX_BODY_SIZE * 6u) / 10u;
    uint8_t *big_plain = cwist_alloc(big_len);
    assert(big_plain != NULL);
    memset(big_plain, 'a', big_len);
    uint8_t *big_frame = NULL;
    size_t big_frame_len = 0;
    assert(cwist_grpc_encode_message(big_plain, big_len, 0, &big_frame, &big_frame_len) == 0);
    cwist_free(big_plain);

    static const uint8_t small_plain[] = "hello";
    uint8_t *small_zip = NULL;
    size_t small_zip_len = 0;
    gzip_compress(small_plain, 5, &small_zip, &small_zip_len);
    uint8_t *small_frame = NULL;
    size_t small_frame_len = 0;
    assert(cwist_grpc_encode_message(small_zip, small_zip_len, 1, &small_frame, &small_frame_len) ==
           0);
    cwist_free(small_zip);

    char *body = cwist_alloc(big_frame_len + small_frame_len);
    assert(body != NULL);
    memcpy(body, big_frame, big_frame_len);
    memcpy(body + big_frame_len, small_frame, small_frame_len);
    static const cwist_test_client_kv gzip_header[] = {{"grpc-encoding", "gzip"}};
    cwist_test_client_request_options opts = {
        .body = body,
        .body_len = big_frame_len + small_frame_len,
        .content_type = "application/grpc",
        .headers = gzip_header,
        .header_count = 1,
    };
    cwist_http_response *res =
        cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Mixed/Size", &opts);
    assert(res != NULL && strcmp(cwist_http_header_get(res->headers, "grpc-status"), "0") == 0);
    assert(stream_size.calls == 1);
    cwist_http_response_destroy(res);
    cwist_free(body);
    cwist_free(small_frame);

    /* Compressed message exceeding remaining budget (max - big_len) must fail with
     * RESOURCE_EXHAUSTED (#2003). */
    size_t over_len = ((size_t)CWIST_HTTP_MAX_BODY_SIZE - big_len) + 1u;
    uint8_t *over_plain = cwist_alloc(over_len);
    assert(over_plain != NULL);
    memset(over_plain, 0, over_len);
    uint8_t *over_zip = NULL;
    size_t over_zip_len = 0;
    gzip_compress(over_plain, over_len, &over_zip, &over_zip_len);
    cwist_free(over_plain);
    uint8_t *over_frame = NULL;
    size_t over_frame_len = 0;
    assert(cwist_grpc_encode_message(over_zip, over_zip_len, 1, &over_frame, &over_frame_len) == 0);
    cwist_free(over_zip);

    body = cwist_alloc(big_frame_len + over_frame_len);
    assert(body != NULL);
    memcpy(body, big_frame, big_frame_len);
    memcpy(body + big_frame_len, over_frame, over_frame_len);
    opts.body = body;
    opts.body_len = big_frame_len + over_frame_len;
    res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Mixed/Size", &opts);
    assert(res != NULL && strcmp(cwist_http_header_get(res->headers, "grpc-status"), "8") == 0);
    assert(stream_size.calls == 1);
    cwist_http_response_destroy(res);

    cwist_free(body);
    cwist_free(over_frame);
    cwist_free(big_frame);
    cwist_test_client_destroy(client);
    cwist_app_destroy(app);
}

static void test_reregister_preserves_release_hook(void) {
    int release_count = 0;
    clone_owned_ctx *ctx = (clone_owned_ctx *)cwist_alloc(sizeof(*ctx));
    assert(ctx != NULL);
    ctx->magic = 0x51a7c0de;
    ctx->release_count = &release_count;

    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_grpc_unary_ex(app, "cwist.test.Release", "Keep", clone_owned_handler, ctx,
                                   clone_owned_release) == 0);
    /* Re-register with same user_ctx and NULL release; existing destructor must remain. */
    assert(cwist_app_grpc_unary(app, "cwist.test.Release", "Keep", clone_owned_handler, ctx) == 0);
    assert(release_count == 0);
    cwist_app_destroy(app);
    assert(release_count == 1);
}

static void test_health_malformed_protobuf(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_grpc_health(app) == 0);
    cwist_test_client *client = cwist_test_client_create(app);
    assert(client != NULL);

    static const uint8_t trunc_pb[] = {0x0a, 0x10, 'a'};
    static const uint8_t bad_wt_pb[] = {0x08, 0x01};
    static const uint8_t nul_pb[] = {0x0a, 0x03, 'a', 0x00, 'b'};
    const uint8_t *cases[] = {trunc_pb, bad_wt_pb, nul_pb};
    const size_t lens[] = {sizeof(trunc_pb), sizeof(bad_wt_pb), sizeof(nul_pb)};
    const char *paths[] = {"/grpc.health.v1.Health/Check", "/grpc.health.v1.Health/Watch"};

    for (size_t c = 0; c < 3; c++) {
        uint8_t *frame = NULL;
        size_t frame_len = 0;
        assert(cwist_grpc_encode_message(cases[c], lens[c], 0, &frame, &frame_len) == 0);
        cwist_test_client_request_options opts = {
            .body = (const char *)frame,
            .body_len = frame_len,
            .content_type = "application/grpc",
        };
        for (size_t p = 0; p < 2; p++) {
            cwist_http_response *res =
                cwist_test_client_request_ex(client, CWIST_HTTP_POST, paths[p], &opts);
            assert(res != NULL &&
                   strcmp(cwist_http_header_get(res->headers, "grpc-status"), "3") == 0);
            cwist_http_response_destroy(res);
        }
        cwist_free(frame);
    }

    cwist_test_client_destroy(client);
    cwist_app_destroy(app);
}

int main(void) {
#ifdef CWIST_TEST_WRAP
    test_response_failures();
#endif
    cwist_pb_writer request_pb;
    cwist_pb_writer_init(&request_pb);
    assert(cwist_pb_write_string_field(&request_pb, 1, "ping") == 0);
    assert(cwist_pb_write_bool_field(&request_pb, 2, 1) == 0);

    uint8_t *frame = NULL;
    size_t frame_len = 0;
    assert(cwist_grpc_encode_message(request_pb.data, request_pb.len, 0, &frame, &frame_len) == 0);
    assert(frame_len == request_pb.len + 5);

    cwist_grpc_message decoded;
    assert(cwist_grpc_decode_message(frame, frame_len, &decoded) == 0);
    assert(decoded.compressed == 0);
    assert(decoded.len == request_pb.len);
    assert(memcmp(decoded.data, request_pb.data, request_pb.len) == 0);
    assert(cwist_grpc_decode_message(frame, frame_len - 1, &decoded) != 0);
    frame[0] = 2;
    assert(cwist_grpc_decode_message(frame, frame_len, &decoded) != 0);
    size_t next_offset = 0;
    assert(cwist_grpc_decode_next_message(frame, frame_len, &next_offset, &decoded) != 0);
    frame[0] = 0;

    cwist_grpc_decoder decoder;
    cwist_grpc_decoder_init(&decoder, 1024);
    size_t decoded_count = 0;
    assert(cwist_grpc_decoder_feed(&decoder, frame, 2, decoder_count, &decoded_count) == 0);
    assert(cwist_grpc_decoder_feed(&decoder, frame + 2, frame_len - 2, decoder_count,
                                   &decoded_count) == 0);
    assert(decoded_count == 1);

    /* #1694: after an oversized header or invalid compression flag, feeding
     * more bytes must not dereference NULL payload, and decoder state resets
     * cleanly for subsequent valid frames. */
    static const unsigned char oversized_hdr[5] = {0, 0, 0, 0x08, 0x00}; /* 2048 > 1024 */
    static const unsigned char trailing_bytes[4] = {'a', 'b', 'c', 'd'};
    assert(cwist_grpc_decoder_feed(&decoder, oversized_hdr, sizeof(oversized_hdr), decoder_count,
                                   &decoded_count) == -1);
    assert(decoder.header_len == 0 && decoder.payload_len == 0 && decoder.payload_used == 0 &&
           decoder.payload == NULL);
    assert(cwist_grpc_decoder_feed(&decoder, trailing_bytes, sizeof(trailing_bytes), decoder_count,
                                   &decoded_count) == 0);
    /* Reset partial header bytes collected from trailing_bytes before next valid frame. */
    cwist_grpc_decoder_destroy(&decoder);

    cwist_grpc_decoder_init(&decoder, 1024);
    static const unsigned char bad_comp_hdr[5] = {2, 0, 0, 0, 4};
    assert(cwist_grpc_decoder_feed(&decoder, bad_comp_hdr, sizeof(bad_comp_hdr), decoder_count,
                                   &decoded_count) == -1);
    assert(decoder.header_len == 0 && decoder.payload_len == 0 && decoder.payload_used == 0 &&
           decoder.compressed == 0 && decoder.payload == NULL);
    decoded_count = 0;
    assert(cwist_grpc_decoder_feed(&decoder, frame, frame_len, decoder_count, &decoded_count) == 0);
    assert(decoded_count == 1);
    cwist_grpc_decoder_destroy(&decoder);

    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_grpc_unary(app, "cwist.test.Echo", "Say", echo_unary, "reply") == 0);
    assert(cwist_app_grpc_unary(app, "cwist.test.Echo", "Meta", meta_unary, NULL) == 0);
    assert(cwist_app_grpc_stream(app, "cwist.test.Echo", "Chat", echo_stream, "chunk") == 0);
    assert(cwist_app_grpc_stream(app, "cwist.test.Echo", "Recv", recv_stream, NULL) == 0);
    grpc_size_ctx unary_size = {0};
    grpc_size_ctx stream_size = {0};
    assert(cwist_app_grpc_unary(app, "cwist.test.Echo", "Size", size_unary, &unary_size) == 0);
    assert(cwist_app_grpc_stream(app, "cwist.test.Echo", "SizeStream", size_stream, &stream_size) ==
           0);
    assert(cwist_app_grpc_health(app) == 0);
    assert(cwist_app_grpc_health_set_status(app, "cwist.test.Echo", 1) == 0);
    assert(cwist_app_grpc_reflection(app) == 0);

    cwist_test_client *client = cwist_test_client_create(app);
    assert(client != NULL);

    cwist_test_client_request_options opts = {
        .body = (const char *)frame,
        .body_len = frame_len,
        .content_type = "application/grpc",
    };
    cwist_http_response *res =
        cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Echo/Say", &opts);
    decode_response(res, "reply:ping");
    cwist_http_response_destroy(res);

    static const cwist_test_client_kv accept_gzip[] = {{"grpc-accept-encoding", "gzip"}};
    opts.headers = accept_gzip;
    opts.header_count = 1;
#ifdef CWIST_TEST_WRAP
    fail_body = 1;
    res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Echo/Say", &opts);
    fail_body = 0;
    assert(res != NULL);
    assert(res->status_code == CWIST_HTTP_INTERNAL_ERROR);
    const char *grpc_status = cwist_http_header_get(res->headers, "grpc-status");
    assert(grpc_status == NULL || strcmp(grpc_status, "13") == 0);
    const char *encoding = cwist_http_header_get(res->headers, "grpc-encoding");
    assert(encoding == NULL || strcmp(encoding, "gzip") != 0);
    cwist_http_response_destroy(res);
#endif
    opts.headers = NULL;
    opts.header_count = 0;

    opts.content_type = "application/octet-stream";
    res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Echo/Say", &opts);
    assert(res != NULL);
    assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "3") == 0);
    cwist_http_response_destroy(res);

    cwist_sstring *stream_body = cwist_sstring_create();
    assert(stream_body != NULL);
    append_grpc_string_frame(stream_body, "one");
    append_grpc_string_frame(stream_body, "two");

    opts.body = stream_body->data;
    opts.body_len = stream_body->size;
    opts.content_type = "application/grpc";
#ifdef CWIST_TEST_WRAP
    fail_header = 1;
    res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Echo/Chat", &opts);
    fail_header = 0;
    assert(res && res->status_code == CWIST_HTTP_INTERNAL_ERROR);
    grpc_status = cwist_http_header_get(res->headers, "grpc-status");
    assert(grpc_status && strcmp(grpc_status, "13") == 0);
    cwist_http_response_destroy(res);
#endif

    res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Echo/Chat", &opts);
    const char *expected_stream[] = {"chunk-1:one", "chunk-2:two"};
    assert_stream_response(res, expected_stream, 2);
    cwist_http_response_destroy(res);
    cwist_sstring_destroy(stream_body);

    uint8_t *empty_frame = NULL;
    size_t empty_frame_len = 0;
    assert(cwist_grpc_encode_message(NULL, 0, 0, &empty_frame, &empty_frame_len) == 0);
    opts.body = (const char *)empty_frame;
    opts.body_len = empty_frame_len;
    res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/grpc.health.v1.Health/Check",
                                       &opts);
    cwist_grpc_message health_message;
    assert(cwist_grpc_decode_message(res->body->data, res->body->size, &health_message) == 0);
    cwist_pb_reader health_reader;
    cwist_pb_reader_init(&health_reader, health_message.data, health_message.len);
    cwist_pb_field health_field;
    assert(cwist_pb_read_field(&health_reader, &health_field) > 0);
    assert(health_field.number == 1 && health_field.varint == 1);
    cwist_http_response_destroy(res);
    cwist_free(empty_frame);

    /* grpc.health.v1: Check for a service the server does not know fails
     * with NOT_FOUND; SERVICE_UNKNOWN is a Watch-only status. A known
     * service is answered with its status. */
    {
        static const struct {
            const char *service;
            const char *grpc_status;
            uint64_t serving_status;
        } checks[] = {
            {"cwist.test.Missing", "5", 0},
            {"cwist.test.Echo", "0", 1},
        };
        for (size_t i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
            cwist_pb_writer check_req;
            cwist_pb_writer_init(&check_req);
            assert(cwist_pb_write_string_field(&check_req, 1, checks[i].service) == 0);
            uint8_t *cframe = NULL;
            size_t cframe_len = 0;
            assert(cwist_grpc_encode_message(check_req.data, check_req.len, 0, &cframe,
                                             &cframe_len) == 0);
            opts.body = (const char *)cframe;
            opts.body_len = cframe_len;
            res = cwist_test_client_request_ex(client, CWIST_HTTP_POST,
                                               "/grpc.health.v1.Health/Check", &opts);
            assert(res != NULL);
            const char *gs = cwist_http_header_get(res->headers, "grpc-status");
            assert(gs && strcmp(gs, checks[i].grpc_status) == 0);
            if (checks[i].serving_status) {
                cwist_grpc_message cmsg;
                assert(cwist_grpc_decode_message(res->body->data, res->body->size, &cmsg) == 0);
                cwist_pb_reader cr;
                cwist_pb_reader_init(&cr, cmsg.data, cmsg.len);
                cwist_pb_field cf;
                assert(cwist_pb_read_field(&cr, &cf) > 0);
                assert(cf.number == 1 && cf.varint == checks[i].serving_status);
            } else {
                const char *gm = cwist_http_header_get(res->headers, "grpc-message");
                assert(gm && strstr(gm, "unknown") != NULL);
            }
            cwist_http_response_destroy(res);
            cwist_free(cframe);
            cwist_pb_writer_free(&check_req);
        }
    }

    /* Buffered Watch dispatch: single snapshot response with the current
     * status, properly closed with grpc-status 0. */
    {
        cwist_pb_writer watch_req;
        cwist_pb_writer_init(&watch_req);
        assert(cwist_pb_write_string_field(&watch_req, 1, "cwist.test.Echo") == 0);
        uint8_t *wframe = NULL;
        size_t wframe_len = 0;
        assert(cwist_grpc_encode_message(watch_req.data, watch_req.len, 0, &wframe, &wframe_len) ==
               0);
        opts.body = (const char *)wframe;
        opts.body_len = wframe_len;
        opts.content_type = "application/grpc";
        res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/grpc.health.v1.Health/Watch",
                                           &opts);
        assert(res != NULL);
        assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "0") == 0);
        size_t woff = 0;
        cwist_grpc_message wmsg;
        assert(cwist_grpc_decode_next_message(res->body->data, res->body->size, &woff, &wmsg) == 0);
        cwist_pb_reader wr;
        cwist_pb_reader_init(&wr, wmsg.data, wmsg.len);
        cwist_pb_field wf;
        assert(cwist_pb_read_field(&wr, &wf) > 0);
        assert(wf.number == 1 && wf.varint == 1); /* SERVING */
        assert(woff == res->body->size); /* exactly one snapshot message */
        cwist_http_response_destroy(res);
        cwist_free(wframe);
        cwist_pb_writer_free(&watch_req);
    }

    opts.content_type = "application/grpc";
    static const unsigned char malformed[] = {0, 0, 0, 0, 5, 'b', 'a', 'd'};
    opts.body = (const char *)malformed;
    opts.body_len = sizeof(malformed);
    res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Echo/Say", &opts);
    assert(res != NULL);
    assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "3") == 0);
    cwist_http_response_destroy(res);

    /* Metadata normalization over the buffered path. */
    static const cwist_test_client_kv meta_headers[] = {
        {"X-Meta-Echo", "hello-meta"},  /* case-insensitive lookup */
        {"trace-bin", "AQID"},          /* base64 of 0x01 0x02 0x03 */
    };
    opts.body = (const char *)frame;
    opts.body_len = frame_len;
    opts.headers = meta_headers;
    opts.header_count = 2;
    res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Echo/Meta", &opts);
    assert(res != NULL);
    assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "0") == 0);
    {
        cwist_grpc_message meta_msg;
        assert(cwist_grpc_decode_message(res->body->data, res->body->size, &meta_msg) == 0);
        cwist_pb_reader meta_reader;
        cwist_pb_reader_init(&meta_reader, meta_msg.data, meta_msg.len);
        cwist_pb_field meta_field;
        assert(cwist_pb_read_field(&meta_reader, &meta_field) > 0);
        assert(meta_field.len == strlen("hello-meta"));
        assert(memcmp(meta_field.bytes, "hello-meta", meta_field.len) == 0);
    }
    cwist_http_response_destroy(res);
    opts.headers = NULL;
    opts.header_count = 0;

    /* gzip-compressed request message round trip. */
    {
        cwist_pb_writer zip_pb;
        cwist_pb_writer_init(&zip_pb);
        assert(cwist_pb_write_string_field(&zip_pb, 1, "ping") == 0);
        assert(cwist_pb_write_bool_field(&zip_pb, 2, 1) == 0);
        uint8_t *zipped = NULL;
        size_t zipped_len = 0;
        gzip_compress(zip_pb.data, zip_pb.len, &zipped, &zipped_len);
        uint8_t *zframe = NULL;
        size_t zframe_len = 0;
        assert(cwist_grpc_encode_message(zipped, zipped_len, 1, &zframe, &zframe_len) == 0);

        static const cwist_test_client_kv gzip_headers[] = {
            {"grpc-encoding", "gzip"},
        };
        opts.body = (const char *)zframe;
        opts.body_len = zframe_len;
        opts.headers = gzip_headers;
        opts.header_count = 1;
        res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Echo/Say", &opts);
        assert(res != NULL);
        assert(strcmp(cwist_http_header_get(res->headers, "grpc-accept-encoding"),
                      "gzip, identity") == 0);
        decode_response(res, "reply:ping");
        cwist_http_response_destroy(res);
        opts.headers = NULL;
        opts.header_count = 0;
        cwist_free(zframe);
        cwist_free(zipped);
        cwist_pb_writer_free(&zip_pb);
    }

    /* Decompression is bounded without rejecting an exact-limit message. */
    {
        res = request_gzip_zeros(client, "/cwist.test.Echo/Size", CWIST_HTTP_MAX_BODY_SIZE);
        assert(res != NULL);
        assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "0") == 0);
        assert(unary_size.calls == 1);
        assert(unary_size.message_len == CWIST_HTTP_MAX_BODY_SIZE);
        cwist_http_response_destroy(res);

        res = request_gzip_zeros(client, "/cwist.test.Echo/Size", CWIST_HTTP_MAX_BODY_SIZE + 1);
        assert(res != NULL);
        assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "8") == 0);
        assert(unary_size.calls == 1);
        cwist_http_response_destroy(res);

        res = request_gzip_zeros(client, "/cwist.test.Echo/SizeStream", 1024);
        assert(res != NULL);
        assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "0") == 0);
        assert(stream_size.calls == 1);
        assert(stream_size.message_len == 1024);
        cwist_http_response_destroy(res);

        res =
            request_gzip_zeros(client, "/cwist.test.Echo/SizeStream", CWIST_HTTP_MAX_BODY_SIZE + 1);
        assert(res != NULL);
        assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "8") == 0);
        assert(stream_size.calls == 1);
        cwist_http_response_destroy(res);

        uint8_t *plain = cwist_alloc(CWIST_HTTP_MAX_BODY_SIZE);
        assert(plain != NULL);
        memset(plain, 0, CWIST_HTTP_MAX_BODY_SIZE);
        uint8_t *zipped = NULL;
        size_t zipped_len = 0;
        gzip_compress(plain, CWIST_HTTP_MAX_BODY_SIZE, &zipped, &zipped_len);
        uint8_t *first = NULL, *second = NULL;
        size_t first_len = 0, second_len = 0;
        assert(cwist_grpc_encode_message(zipped, zipped_len, 1, &first, &first_len) == 0);
        assert(cwist_grpc_encode_message(zipped, zipped_len, 1, &second, &second_len) == 0);
        char *pair = cwist_alloc(first_len + second_len);
        assert(pair != NULL);
        memcpy(pair, first, first_len);
        memcpy(pair + first_len, second, second_len);
        static const cwist_test_client_kv gzip_header[] = {{"grpc-encoding", "gzip"}};
        cwist_test_client_request_options pair_opts = {
            .body = pair,
            .body_len = first_len + second_len,
            .content_type = "application/grpc",
            .headers = gzip_header,
            .header_count = 1,
        };
        res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Echo/SizeStream",
                                           &pair_opts);
        assert(res != NULL);
        assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "8") == 0);
        assert(stream_size.calls == 1);
        cwist_http_response_destroy(res);
        cwist_free(pair);
        cwist_free(first);
        cwist_free(second);
        cwist_free(zipped);
        cwist_free(plain);
    }

    /* Client sending grpc-accept-encoding: gzip receives a compressed response. */
    {
        static const cwist_test_client_kv accept_gzip[] = {
            {"grpc-accept-encoding", "gzip, identity"},
        };
        opts.body = (const char *)frame;
        opts.body_len = frame_len;
        opts.headers = accept_gzip;
        opts.header_count = 1;
        res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Echo/Say", &opts);
        assert(res != NULL);
        decode_compressed_response(res, "reply:ping");
        cwist_http_response_destroy(res);
        opts.headers = NULL;
        opts.header_count = 0;
    }

    /* Unsupported grpc-encoding is rejected with UNIMPLEMENTED. */
    {
        static const cwist_test_client_kv bad_enc[] = {
            {"grpc-encoding", "deflate"},
        };
        opts.body = (const char *)frame;
        opts.body_len = frame_len;
        opts.headers = bad_enc;
        opts.header_count = 1;
        res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Echo/Say", &opts);
        assert(res != NULL);
        assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "12") == 0);
        cwist_http_response_destroy(res);
        opts.headers = NULL;
        opts.header_count = 0;
    }

    /* Compressed flag without a matching grpc-encoding is rejected. */
    {
        uint8_t *cframe = NULL;
        size_t cframe_len = 0;
        assert(cwist_grpc_encode_message(request_pb.data, request_pb.len, 1, &cframe,
                                         &cframe_len) == 0);
        opts.body = (const char *)cframe;
        opts.body_len = cframe_len;
        res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Echo/Say", &opts);
        assert(res != NULL);
        assert(strcmp(cwist_http_header_get(res->headers, "grpc-status"), "12") == 0);
        cwist_http_response_destroy(res);
        cwist_free(cframe);
    }

    /* Buffered-path recv API replays every message in order. */
    {
        cwist_sstring *recv_body = cwist_sstring_create();
        assert(recv_body != NULL);
        append_grpc_string_frame(recv_body, "aaa");
        append_grpc_string_frame(recv_body, "bbb");
        append_grpc_string_frame(recv_body, "ccc");
        opts.body = recv_body->data;
        opts.body_len = recv_body->size;
        res = cwist_test_client_request_ex(client, CWIST_HTTP_POST, "/cwist.test.Echo/Recv", &opts);
        const char *expected_recv[] = {"recv-1:aaa", "recv-2:bbb", "recv-3:ccc"};
        assert_stream_response(res, expected_recv, 3);
        cwist_http_response_destroy(res);
        cwist_sstring_destroy(recv_body);
    }

    cwist_test_client_destroy(client);
    cwist_app_destroy(app);

    /* Replacing a route must replace both its gRPC mode and HTTP dispatcher. */
    {
        cwist_app *replace_app = cwist_app_create();
        assert(replace_app != NULL);
        grpc_size_ctx unary_calls = {0};
        grpc_size_ctx stream_calls = {0};
        const char *path = "/cwist.test.Echo/Replace";
        uint8_t *replace_frame = NULL;
        size_t replace_frame_len = 0;
        assert(cwist_grpc_encode_message(NULL, 0, 0, &replace_frame, &replace_frame_len) == 0);
        assert(cwist_app_grpc_unary(replace_app, "cwist.test.Echo", "Replace", size_unary,
                                    &unary_calls) == 0);
        cwist_test_client *replace_client = cwist_test_client_create(replace_app);
        assert(replace_client != NULL);
        cwist_test_client_request_options replace_opts = {
            .body = (const char *)replace_frame,
            .body_len = replace_frame_len,
            .content_type = "application/grpc",
        };
        res = cwist_test_client_request_ex(replace_client, CWIST_HTTP_POST, path, &replace_opts);
        assert(res != NULL && strcmp(cwist_http_header_get(res->headers, "grpc-status"), "0") == 0);
        assert(unary_calls.calls == 1 && stream_calls.calls == 0);
        cwist_http_response_destroy(res);

        assert(cwist_app_grpc_stream(replace_app, "cwist.test.Echo", "Replace", size_stream,
                                     &stream_calls) == 0);
        res = cwist_test_client_request_ex(replace_client, CWIST_HTTP_POST, path, &replace_opts);
        assert(res != NULL && strcmp(cwist_http_header_get(res->headers, "grpc-status"), "0") == 0);
        assert(unary_calls.calls == 1 && stream_calls.calls == 1);
        cwist_http_response_destroy(res);

        assert(cwist_app_grpc_unary(replace_app, "cwist.test.Echo", "Replace", size_unary,
                                    &unary_calls) == 0);
        res = cwist_test_client_request_ex(replace_client, CWIST_HTTP_POST, path, &replace_opts);
        assert(res != NULL && strcmp(cwist_http_header_get(res->headers, "grpc-status"), "0") == 0);
        assert(unary_calls.calls == 2 && stream_calls.calls == 1);
        cwist_http_response_destroy(res);
        cwist_test_client_destroy(replace_client);
        cwist_app_destroy(replace_app);
        cwist_free(replace_frame);
    }

    {
        char *encoded = cwist_grpc_status_message_encode("100% complete\r\n");
        assert(encoded != NULL && strcmp(encoded, "100%25 complete%0D%0A") == 0);
        char *decoded = cwist_grpc_status_message_decode(encoded);
        assert(decoded != NULL && strcmp(decoded, "100% complete\r\n") == 0);
        cwist_free(encoded);
        cwist_free(decoded);
        decoded = cwist_grpc_status_message_decode("bad%ZZ%00");
        assert(decoded != NULL && strcmp(decoded, "bad%ZZ%00") == 0);
        cwist_free(decoded);
        encoded = cwist_grpc_status_message_encode("\xec\x95\x88");
        assert(encoded != NULL && strcmp(encoded, "%EC%95%88") == 0);
        cwist_free(encoded);

        cwist_http_response *message_res = cwist_http_response_create();
        assert(message_res != NULL);
        cwist_grpc_set_error(message_res, CWIST_GRPC_INVALID_ARGUMENT, "100% complete\r\n");
        assert(strcmp(cwist_http_header_get(message_res->headers, "grpc-message"),
                      "100%25 complete%0D%0A") == 0);
        cwist_http_response_destroy(message_res);
    }

    /* grpc-timeout parsing */
    uint64_t ms = 0;
    assert(cwist_grpc_parse_timeout("100m", &ms) == 0 && ms == 100);
    assert(cwist_grpc_parse_timeout("2S", &ms) == 0 && ms == 2000);
    assert(cwist_grpc_parse_timeout("1M", &ms) == 0 && ms == 60000);
    assert(cwist_grpc_parse_timeout("3H", &ms) == 0 && ms == 3 * 3600000);
    assert(cwist_grpc_parse_timeout("500u", &ms) == 0 && ms == 1);
    assert(cwist_grpc_parse_timeout("99999999n", &ms) == 0 && ms == 100);
    assert(cwist_grpc_parse_timeout("", &ms) != 0);
    assert(cwist_grpc_parse_timeout("10x", &ms) != 0);
    assert(cwist_grpc_parse_timeout("1x", &ms) != 0);
    assert(cwist_grpc_parse_timeout("m", &ms) != 0);
    assert(cwist_grpc_parse_timeout("123456789m", &ms) != 0);

    cwist_free(frame);
    cwist_pb_writer_free(&request_pb);

    test_unregister();
    test_unary_grpc_timeout();
    test_routes_clone_concurrent();
    test_routes_clone_release_lifetime();
    test_buffered_stream_message_count_cap();
    test_mixed_stream_inflate_budget();
    test_reregister_preserves_release_hook();
    test_health_malformed_protobuf();
    test_decoder_full_gc_cross_thread();
    printf("test_grpc: OK\n");
    return 0;
}
