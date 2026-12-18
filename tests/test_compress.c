/**
 * @file test_compress.c
 * @brief Test compression middleware with zlib and Brotli backends.
 */

#include <cwist/sys/app/app.h>
#include <cwist/sys/app/compress.h>
#include <cwist/sys/app/middleware.h>
#include <cwist/net/http/http.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <zlib.h>
#include <brotli/decode.h>
#include <brotli/encode.h>

#ifdef CWIST_TEST_WRAP
/* #1581 footprint check: the largest single cwist_malloc/cwist_realloc
 * request made while g_track_allocs is set. */
static int g_track_allocs;
static size_t g_max_alloc;
void *__real_cwist_malloc(size_t size);
void *__wrap_cwist_malloc(size_t size) {
    if (g_track_allocs && size > g_max_alloc) g_max_alloc = size;
    return __real_cwist_malloc(size);
}
void *__real_cwist_realloc(void *ptr, size_t new_size);
void *__wrap_cwist_realloc(void *ptr, size_t new_size) {
    if (g_track_allocs && new_size > g_max_alloc) g_max_alloc = new_size;
    return __real_cwist_realloc(ptr, new_size);
}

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

static void check_encoding(const char *accept, const char *expected) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    cwist_app_use(app, cwist_mw_compress(64));
    cwist_app_get(app, "/", large_handler);
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->method = CWIST_HTTP_GET;
    cwist_sstring_assign(req->path, "/");
    cwist_http_header_add(&req->headers, "Accept-Encoding", accept);
    cwist_app_dispatch(app, req, res);
    const char *encoding = cwist_http_header_get(res->headers, "Content-Encoding");
    if (expected)
        assert(encoding && strcmp(encoding, expected) == 0);
    else
        assert(encoding == NULL);
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
    cwist_app_destroy(app);
}

static void test_accept_encoding_negotiation(void) {
    printf("Testing Accept-Encoding negotiation...\n");
    cwist_compress_register_backend(cwist_compress_backend_brotli());
    cwist_compress_register_backend(cwist_compress_backend_gzip());
    check_encoding("gzip;q=0", NULL);
    check_encoding("xgzip", NULL);
    check_encoding("*;q=0.5", "br");
    check_encoding("br;q=0, *;q=1", "gzip");
    check_encoding("br;q=0.1, gzip;q=0.9", "gzip");
    check_encoding("gzip;q=0.9, br;q=0.1", "gzip");
    check_encoding("gzip;q=0, br", "br");
    cwist_compress_unregister_all();
    printf("Passed Accept-Encoding negotiation tests.\n");
}

static cwist_http_response *dispatch_with_threshold(size_t threshold, const char *accept) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    void *ctx = NULL;
    cwist_middleware_ctx_destroy_func destroy = NULL;
    cwist_middleware_func_ex mw = cwist_mw_compress_ex(threshold, &ctx, &destroy);
    assert(mw != NULL);
    cwist_error_t err = cwist_app_use_ex(app, NULL, mw, ctx, destroy);
    assert(cwist_error_is_ok(&err));
    cwist_error_dispose(&err);
    cwist_app_get(app, "/", large_handler);

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->method = CWIST_HTTP_GET;
    cwist_sstring_assign(req->path, "/");
    cwist_http_header_add(&req->headers, "Accept-Encoding", accept);
    cwist_http_header_add(&res->headers, "Vary", "Origin");
    cwist_app_dispatch(app, req, res);
    cwist_http_request_destroy(req);
    cwist_app_destroy(app);
    return res;
}

static bool header_has_value(const cwist_http_header_node *headers, const char *key,
                             const char *value) {
    for (const cwist_http_header_node *node = headers; node; node = node->next) {
        if (node->key && node->value && strcasecmp(node->key->data, key) == 0 &&
            strstr(node->value->data, value))
            return true;
    }
    return false;
}

static void test_vary_and_independent_thresholds(void) {
    printf("Testing Vary and independent compression thresholds...\n");
    assert(cwist_mw_compress_ex(0, NULL, NULL) == NULL);
    cwist_compress_register_backend(cwist_compress_backend_gzip());

    cwist_http_response *compressed = dispatch_with_threshold(64, "gzip");
    const char *encoding = cwist_http_header_get(compressed->headers, "Content-Encoding");
    assert(encoding && strcmp(encoding, "gzip") == 0);
    assert(header_has_value(compressed->headers, "Vary", "Origin"));
    assert(header_has_value(compressed->headers, "Vary", "Accept-Encoding"));
    cwist_http_response_destroy(compressed);

    cwist_http_response *identity = dispatch_with_threshold(4096, "gzip");
    assert(cwist_http_header_get(identity->headers, "Content-Encoding") == NULL);
    cwist_http_response_destroy(identity);

    cwist_http_response *identity_variant = dispatch_with_threshold(64, "gzip;q=0");
    assert(cwist_http_header_get(identity_variant->headers, "Content-Encoding") == NULL);
    assert(header_has_value(identity_variant->headers, "Vary", "Origin"));
    assert(header_has_value(identity_variant->headers, "Vary", "Accept-Encoding"));
    cwist_http_response_destroy(identity_variant);

    cwist_compress_unregister_all();
    printf("Passed Vary and independent threshold tests.\n");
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

#ifdef CWIST_TEST_WRAP
#include <zstd.h>

#define BIG_BODY_LEN (1u << 20)
static char *g_big_body;

/* About 1 MiB of text that compresses well but not to nothing. */
static void build_big_body(void) {
    g_big_body = malloc(BIG_BODY_LEN);
    assert(g_big_body != NULL);
    size_t off = 0;
    for (unsigned i = 0; off < BIG_BODY_LEN; i++) {
        char line[96];
        int n = snprintf(line, sizeof(line), "%u: the quick brown fox %u jumps over %u lazy dogs\n",
                         i, i * 7919u, i % 977u);
        size_t take = (size_t)n;
        if (take > BIG_BODY_LEN - off) take = BIG_BODY_LEN - off;
        memcpy(g_big_body + off, line, take);
        off += take;
    }
}

static void big_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring_assign_len(res->body, g_big_body, BIG_BODY_LEN);
    res->status_code = CWIST_HTTP_OK;
    g_max_alloc = 0;
    g_track_allocs = 1; /* from here on only the middleware allocates */
}

static void check_big_roundtrip(const char *coding, const char *data, size_t len) {
    char *out = malloc(BIG_BODY_LEN);
    assert(out != NULL);
    size_t out_len = BIG_BODY_LEN;
    if (strcmp(coding, "br") == 0) {
        assert(BrotliDecoderDecompress(len, (const uint8_t *)data, &out_len, (uint8_t *)out) ==
               BROTLI_DECODER_RESULT_SUCCESS);
    } else if (strcmp(coding, "zstd") == 0) {
        out_len = ZSTD_decompress(out, BIG_BODY_LEN, data, len);
        assert(!ZSTD_isError(out_len));
    } else {
        z_stream zs = {0};
        assert(inflateInit2(&zs, strcmp(coding, "gzip") == 0 ? 15 + 16 : 15) == Z_OK);
        zs.next_in = (Bytef *)data;
        zs.avail_in = (uInt)len;
        zs.next_out = (Bytef *)out;
        zs.avail_out = BIG_BODY_LEN;
        assert(inflate(&zs, Z_FINISH) == Z_STREAM_END);
        out_len = BIG_BODY_LEN - zs.avail_out;
        inflateEnd(&zs);
    }
    assert(out_len == BIG_BODY_LEN && memcmp(out, g_big_body, BIG_BODY_LEN) == 0);
    free(out);
}

/* #1581: compressing a body must not allocate a second body-sized buffer.
 * The old middleware allocated body size + 256 up front for every backend
 * (and brotli/zstd copied the input and a worst-case output inside). */
static void test_large_body_footprint(void) {
    printf("Testing compression footprint on a 1 MiB body...\n");
    build_big_body();
    const cwist_compress_backend *backends[] = {
        cwist_compress_backend_gzip(), cwist_compress_backend_deflate(),
        cwist_compress_backend_brotli(), cwist_compress_backend_zstd()};
    for (size_t b = 0; b < sizeof(backends) / sizeof(backends[0]); b++) {
        cwist_compress_register_backend(backends[b]);
        cwist_app *app = cwist_app_create();
        assert(app != NULL);
        cwist_app_use(app, cwist_mw_compress(64));
        cwist_app_get(app, "/", big_handler);
        cwist_http_request *req = cwist_http_request_create();
        cwist_http_response *res = cwist_http_response_create();
        req->method = CWIST_HTTP_GET;
        cwist_sstring_assign(req->path, "/");
        cwist_http_header_add(&req->headers, "Accept-Encoding", backends[b]->encoding_name);
        cwist_app_dispatch(app, req, res);
        g_track_allocs = 0;
        const char *ce = cwist_http_header_get(res->headers, "Content-Encoding");
        assert(ce && strcmp(ce, backends[b]->encoding_name) == 0);
        check_big_roundtrip(ce, res->body->data, res->body->size);
        printf("  %s: %zu -> %zu bytes, largest middleware allocation %zu\n", ce,
               (size_t)BIG_BODY_LEN, res->body->size, g_max_alloc);
        assert(g_max_alloc < BIG_BODY_LEN / 2);
        cwist_http_request_destroy(req);
        cwist_http_response_destroy(res);
        cwist_app_destroy(app);
        cwist_compress_unregister_all();
    }
    free(g_big_body);
    g_big_body = NULL;
    printf("Passed compression footprint test.\n");
}
#endif

/* #1679: with nothing registered, the middleware registers the built-in
 * backends instead of silently compressing nothing. */
static void test_default_backends(void) {
    cwist_compress_unregister_all();
    check_encoding("gzip", "gzip");
    check_encoding("gzip, deflate, br, zstd", "br");
    check_encoding("zstd", "zstd");
    check_encoding("identity", NULL);
    cwist_compress_unregister_all();
    printf("Passed default backend registration test.\n");
}

int main(void) {
    test_default_backends();
    test_gzip();
    test_brotli();
    test_accept_encoding_negotiation();
    test_vary_and_independent_thresholds();
    test_compression_eligibility();
#ifdef CWIST_TEST_WRAP
    test_large_body_footprint();
#endif
    printf("Passed compression middleware tests.\n");
    return 0;
}
