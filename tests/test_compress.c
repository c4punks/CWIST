/**
 * @file test_compress.c
 * @brief Test compression middleware with zlib and Brotli backends.
 */

#include <cwist/sys/app/app.h>
#include <cwist/sys/app/compress.h>
#include <cwist/sys/app/middleware.h>
#include <cwist/net/http/http.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdbool.h>
#include <assert.h>
#include <zlib.h>
#include <brotli/decode.h>
#include <brotli/encode.h>

#ifdef CWIST_TEST_WRAP
static int fail_assign_len;
cwist_error_t __real_cwist_sstring_assign_len(cwist_sstring *str, const char *data, size_t len);
cwist_error_t __wrap_cwist_sstring_assign_len(cwist_sstring *str, const char *data, size_t len) {
    if (fail_assign_len) return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_sstring_assign_len(str, data, len);
}
#endif

static void large_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    /* Build a large repetitive body that compresses well */
    char buf[4096];
    for (size_t i = 0; i < sizeof(buf) - 1; ++i) {
        buf[i] = "abcdefghijklmnopqrstuvwxyz"[i % 26];
    }
    buf[sizeof(buf) - 1] = '\0';
    cwist_sstring_assign(res->body, buf);
    res->status_code = CWIST_HTTP_OK;
}

static int response_mode;

static void eligibility_handler(cwist_http_request *req, cwist_http_response *res) {
    large_handler(req, res);
    if (response_mode == 1) {
        res->status_code = CWIST_HTTP_PARTIAL_CONTENT;
        cwist_http_header_add(&res->headers, "Content-Range", "bytes 0-4094/4095");
    } else if (response_mode == 2) {
        cwist_http_header_add(&res->headers, "Content-Encoding", "gzip");
    } else if (response_mode == 3) {
        cwist_http_header_add(&res->headers, "Content-Type", "image/png");
    } else if (response_mode == 4) {
        cwist_http_header_add(&res->headers, "Content-Type", "image/svg+xml; charset=utf-8");
    }
    cwist_http_header_add(&res->headers, "ETag", "\"strong\"");
}

static void verify_original(const unsigned char *data, size_t len) {
    assert(len == 4095);
    for (size_t i = 0; i < len; ++i) {
        assert(data[i] == "abcdefghijklmnopqrstuvwxyz"[i % 26]);
    }
}

static void test_gzip(void) {
    printf("Testing gzip compression...\n");

    cwist_compress_register_backend(cwist_compress_backend_gzip());

    cwist_app *app = cwist_app_create();
    assert(app != NULL);

    cwist_app_use(app, cwist_mw_compress(64));
    cwist_app_get(app, "/", large_handler);

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->method = CWIST_HTTP_GET;
    cwist_sstring_assign(req->path, "/");
    cwist_http_header_add(&req->headers, "Accept-Encoding", "gzip");

    cwist_app_dispatch(app, req, res);

    assert(res->status_code == CWIST_HTTP_OK);
    char *ce = cwist_http_header_get(res->headers, "Content-Encoding");
    assert(ce != NULL);
    assert(strcmp(ce, "gzip") == 0);
    assert(res->body->size < 4096);

    z_stream zs = {0};
    assert(inflateInit2(&zs, 15 + 16) == Z_OK);
    unsigned char decompressed[8192];
    zs.next_in = (Bytef *)res->body->data;
    zs.avail_in = (uInt)res->body->size;
    zs.next_out = decompressed;
    zs.avail_out = sizeof(decompressed);
    int rc = inflate(&zs, Z_FINISH);
    assert(rc == Z_STREAM_END || rc == Z_OK);
    size_t decompressed_len = sizeof(decompressed) - zs.avail_out;
    inflateEnd(&zs);
    verify_original(decompressed, decompressed_len);

    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
    req = cwist_http_request_create();
    res = cwist_http_response_create();
    req->method = CWIST_HTTP_GET;
    cwist_sstring_assign(req->path, "/");
    cwist_http_header_add(&req->headers, "Accept-Encoding", "gzip");
#ifdef CWIST_TEST_WRAP
    fail_assign_len = 1;
    cwist_app_dispatch(app, req, res);
    fail_assign_len = 0;
    const char *failed_encoding = cwist_http_header_get(res->headers, "Content-Encoding");
    assert(failed_encoding == NULL || strcmp(failed_encoding, "gzip") != 0);
#endif
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
    cwist_app_destroy(app);
    cwist_compress_unregister_all();

    printf("Passed gzip compression test.\n");
}

static void test_brotli(void) {
    printf("Testing Brotli compression...\n");

    /* Register Brotli first so it is preferred when both are acceptable. */
    cwist_compress_register_backend(cwist_compress_backend_brotli());
    cwist_compress_register_backend(cwist_compress_backend_gzip());

    cwist_app *app = cwist_app_create();
    assert(app != NULL);

    cwist_app_use(app, cwist_mw_compress(64));
    cwist_app_get(app, "/", large_handler);

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->method = CWIST_HTTP_GET;
    cwist_sstring_assign(req->path, "/");
    cwist_http_header_add(&req->headers, "Accept-Encoding", "br, gzip");

    cwist_app_dispatch(app, req, res);

    assert(res->status_code == CWIST_HTTP_OK);
    char *ce = cwist_http_header_get(res->headers, "Content-Encoding");
    assert(ce != NULL);
    assert(strcmp(ce, "br") == 0);
    assert(res->body->size < 4096);

    unsigned char decompressed[8192];
    size_t decompressed_len = sizeof(decompressed);
    BrotliDecoderResult result = BrotliDecoderDecompress(
        res->body->size, (const uint8_t *)res->body->data, &decompressed_len, decompressed);
    assert(result == BROTLI_DECODER_RESULT_SUCCESS);
    verify_original(decompressed, decompressed_len);

    /* #1581: the response path encodes at quality 5, not the maximum 11
     * (BROTLI_DEFAULT_QUALITY); brotli output is deterministic per quality. */
    uint8_t q5[8192], q11[8192];
    size_t q5_len = sizeof(q5), q11_len = sizeof(q11);
    assert(BrotliEncoderCompress(5, BROTLI_DEFAULT_WINDOW, BROTLI_DEFAULT_MODE, decompressed_len,
                                 decompressed, &q5_len, q5));
    assert(BrotliEncoderCompress(11, BROTLI_DEFAULT_WINDOW, BROTLI_DEFAULT_MODE,
                                 decompressed_len, decompressed, &q11_len, q11));
    assert(q5_len != q11_len || memcmp(q5, q11, q5_len) != 0);
    assert(res->body->size == q5_len && memcmp(res->body->data, q5, q5_len) == 0);

    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
    cwist_app_destroy(app);
    cwist_compress_unregister_all();

    printf("Passed Brotli compression test.\n");
}

static cwist_http_response *dispatch_eligibility(int mode, bool range) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    cwist_app_use(app, cwist_mw_compress(64));
    cwist_app_get(app, "/", eligibility_handler);
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->method = CWIST_HTTP_GET;
    cwist_sstring_assign(req->path, "/");
    cwist_http_header_add(&req->headers, "Accept-Encoding", "gzip");
    if (range) cwist_http_header_add(&req->headers, "Range", "bytes=0-4");
    response_mode = mode;
    cwist_app_dispatch(app, req, res);
    cwist_http_request_destroy(req);
    cwist_app_destroy(app);
    return res;
}

static void test_compression_eligibility(void) {
    cwist_compress_register_backend(cwist_compress_backend_gzip());
    cwist_http_response *res = dispatch_eligibility(1, false);
    assert(res->status_code == CWIST_HTTP_PARTIAL_CONTENT);
    assert(cwist_http_header_get(res->headers, "Content-Encoding") == NULL);
    assert(strcmp(cwist_http_header_get(res->headers, "ETag"), "\"strong\"") == 0);
    assert(res->body->size == 4095);
    cwist_http_response_destroy(res);

    res = dispatch_eligibility(2, false);
    size_t encoding_count = 0;
    for (cwist_http_header_node *h = res->headers; h; h = h->next) {
        if (strcasecmp(h->key->data, "Content-Encoding") == 0) encoding_count++;
    }
    assert(encoding_count == 1);
    assert(res->body->size == 4095);
    cwist_http_response_destroy(res);

    /* #1581: already-compressed media types are passed through. */
    res = dispatch_eligibility(3, false);
    assert(cwist_http_header_get(res->headers, "Content-Encoding") == NULL);
    assert(res->body->size == 4095);
    cwist_http_response_destroy(res);
    res = dispatch_eligibility(4, false);
    assert(strcmp(cwist_http_header_get(res->headers, "Content-Encoding"), "gzip") == 0);
    cwist_http_response_destroy(res);

    res = dispatch_eligibility(0, false);
    assert(strcmp(cwist_http_header_get(res->headers, "Content-Encoding"), "gzip") == 0);
    assert(strcmp(cwist_http_header_get(res->headers, "ETag"), "W/\"strong\"") == 0);
    assert(res->body->size < 4095);
    cwist_http_response_destroy(res);

    res = dispatch_eligibility(0, true);
    assert(cwist_http_header_get(res->headers, "Content-Encoding") == NULL);
    assert(res->body->size == 4095);
    cwist_http_response_destroy(res);
    cwist_compress_unregister_all();
}

int main(void) {
    test_gzip();
    test_brotli();
    test_compression_eligibility();
    printf("Passed compression middleware tests.\n");
    return 0;
}
