/**
 * @file test_compress_backends.c
 * @brief Tests for the built-in deflate and zstd compression backends
 *        (issue #392): descriptor sanity, an init/compress/finish/cleanup
 *        round-trip, and register/unregister smoke. Decompression is not
 *        part of the backend interface, so only output size and return
 *        codes are asserted.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/compress.h>
#include <cwist/net/http/http.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <zlib.h>

/* Output buffer shared by all round-trip tests. */
#define OUT_CAP 65536
static char out_buf[OUT_CAP];

static void test_descriptor(const cwist_compress_backend *b, const char *label) {
    printf("test_%s_descriptor...\n", label);

    assert(b != NULL);
    assert(b->encoding_name != NULL);
    assert(b->encoding_name[0] != '\0');
    assert(b->init    != NULL);
    assert(b->compress != NULL);
    assert(b->finish  != NULL);
    assert(b->cleanup != NULL);

    printf("  encoding_name=%s OK\n", b->encoding_name);
}

static void test_round_trip(const cwist_compress_backend *b, const char *label) {
    printf("test_%s_round_trip...\n", label);

    void *state = NULL;
    int rc = b->init(&state);
    assert(rc == 0);
    assert(state != NULL);

    const char input[] = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    size_t out_len = OUT_CAP;

    rc = b->compress(state, input, sizeof(input) - 1, out_buf, &out_len, 1 /* flush */);
    assert(rc == 0);

    size_t finish_len = OUT_CAP - out_len;
    rc = b->finish(state, out_buf + out_len, &finish_len);
    assert(rc == 0);

    size_t total = out_len + finish_len;
    assert(total > 0);

    b->cleanup(state);
    printf("  compressed %zu -> %zu bytes OK\n", sizeof(input) - 1, total);
}

static void test_distinct_names(void) {
    printf("test_distinct_encoding_names...\n");

    const cwist_compress_backend *deflate = cwist_compress_backend_deflate();
    const cwist_compress_backend *zstd    = cwist_compress_backend_zstd();

    assert(deflate != NULL && zstd != NULL);
    assert(strcmp(deflate->encoding_name, zstd->encoding_name) != 0);

    printf("  deflate=%s, zstd=%s OK\n",
           deflate->encoding_name, zstd->encoding_name);
}

static void test_register_unregister(void) {
    printf("test_compress_register_backend + unregister_all...\n");

    const cwist_compress_backend *b = cwist_compress_backend_deflate();
    assert(b != NULL);

    cwist_compress_register_backend(b);

    cwist_compress_unregister_all();
    cwist_compress_unregister_all();

    printf("  OK\n");
}

static void fill_compressible_body(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    cwist_http_header_add(&res->headers, "Content-Type", "text/plain");
    cwist_sstring_assign(
        res->body,
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
}

static void test_independent_mw_thresholds(void) {
    printf("test_independent_mw_thresholds...\n");
    cwist_compress_unregister_all();
    cwist_middleware_func mw_low = cwist_mw_compress(16);
    cwist_middleware_func mw_high = cwist_mw_compress(4096);
    assert(mw_low != NULL && mw_high != NULL && mw_low != mw_high);

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_header_add(&req->headers, "Accept-Encoding", "gzip");

    /* mw_low must still compress an 80-byte body even after mw_high(4096) was created. */
    cwist_http_response *res1 = cwist_http_response_create();
    mw_low(req, res1, fill_compressible_body);
    assert(cwist_http_header_get(res1->headers, "Content-Encoding") != NULL);
    cwist_http_response_destroy(res1);

    /* mw_high must NOT compress an 80-byte body. */
    cwist_http_response *res2 = cwist_http_response_create();
    mw_high(req, res2, fill_compressible_body);
    assert(cwist_http_header_get(res2->headers, "Content-Encoding") == NULL);
    cwist_http_response_destroy(res2);

    cwist_http_request_destroy(req);
    printf("  OK\n");
}

static char g_static_asset[512];
static char g_static_asset_copy[512];
static int g_ptr_cleanup_calls;
static const char *g_ptr_mime = "text/css";

static void ptr_asset_cleanup(const void *ptr, size_t len, void *ctx) {
    (void)ptr;
    (void)len;
    (void)ctx;
    g_ptr_cleanup_calls++;
}

static void ptr_body_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    cwist_http_header_add(&res->headers, "Content-Type", g_ptr_mime);
    cwist_http_header_add(&res->headers, "ETag", "\"asset-v1\"");
    cwist_http_header_add(&res->headers, "Content-Length", "512");
    res->is_ptr_body = true;
    res->ptr_body = g_static_asset;
    res->ptr_body_len = sizeof(g_static_asset);
    res->ptr_body_cleanup = ptr_asset_cleanup;
    res->ptr_body_cleanup_ctx = NULL;
}

static void test_ptr_body_compression(void) {
    printf("test_ptr_body_compression...\n");
    for (size_t i = 0; i < sizeof(g_static_asset); ++i) {
        g_static_asset[i] = (char)('a' + (i % 26));
    }
    memcpy(g_static_asset_copy, g_static_asset, sizeof(g_static_asset));

    cwist_compress_unregister_all();
    cwist_compress_register_backend(cwist_compress_backend_gzip());
    cwist_middleware_func mw = cwist_mw_compress(64);
    assert(mw != NULL);

    /* 1. Eligible text/css ptr_body compresses into res->body without mutating source. */
    g_ptr_mime = "text/css";
    g_ptr_cleanup_calls = 0;
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    cwist_http_header_add(&req->headers, "Accept-Encoding", "gzip");
    mw(req, res, ptr_body_handler);

    const char *ce = cwist_http_header_get(res->headers, "Content-Encoding");
    assert(ce != NULL && strcmp(ce, "gzip") == 0);
    assert(!res->is_ptr_body);
    assert(res->body != NULL && res->body->size > 0 && res->body->size < sizeof(g_static_asset));
    assert(g_ptr_cleanup_calls == 1);
    assert(memcmp(g_static_asset, g_static_asset_copy, sizeof(g_static_asset)) == 0);
    assert(cwist_http_header_get(res->headers, "Content-Length") == NULL);
    const char *etag = cwist_http_header_get(res->headers, "ETag");
    assert(etag != NULL && strcmp(etag, "W/\"asset-v1\"") == 0);

    /* Verify decompressed payload matches original borrowed buffer byte-for-byte. */
    z_stream zs = {0};
    assert(inflateInit2(&zs, 15 + 16) == Z_OK);
    unsigned char out[1024];
    zs.next_in = (Bytef *)res->body->data;
    zs.avail_in = (uInt)res->body->size;
    zs.next_out = out;
    zs.avail_out = sizeof(out);
    assert(inflate(&zs, Z_FINISH) == Z_STREAM_END);
    size_t out_len = sizeof(out) - zs.avail_out;
    inflateEnd(&zs);
    assert(out_len == sizeof(g_static_asset));
    assert(memcmp(out, g_static_asset_copy, sizeof(g_static_asset)) == 0);

    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    /* 2. Precompressed MIME type (image/png) leaves ptr_body untouched. */
    g_ptr_mime = "image/png";
    g_ptr_cleanup_calls = 0;
    req = cwist_http_request_create();
    res = cwist_http_response_create();
    cwist_http_header_add(&req->headers, "Accept-Encoding", "gzip");
    mw(req, res, ptr_body_handler);
    assert(cwist_http_header_get(res->headers, "Content-Encoding") == NULL);
    assert(res->is_ptr_body && res->ptr_body == g_static_asset);
    assert(g_ptr_cleanup_calls == 0);
    cwist_http_response_destroy(res);
    assert(g_ptr_cleanup_calls == 1); /* cleanup runs on response destroy */
    cwist_http_request_destroy(req);

    /* 3. Below min_size leaves ptr_body untouched. */
    g_ptr_mime = "text/css";
    g_ptr_cleanup_calls = 0;
    cwist_middleware_func mw_high = cwist_mw_compress(1024);
    req = cwist_http_request_create();
    res = cwist_http_response_create();
    cwist_http_header_add(&req->headers, "Accept-Encoding", "gzip");
    mw_high(req, res, ptr_body_handler);
    assert(cwist_http_header_get(res->headers, "Content-Encoding") == NULL);
    assert(res->is_ptr_body && res->ptr_body == g_static_asset);
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    cwist_compress_unregister_all();
    printf("  OK\n");
}

static void test_zstd_empty_and_large_stream(const cwist_compress_backend *zstd) {
    printf("test_zstd_empty_and_large_stream...\n");
    void *state = NULL;
    assert(zstd->init(&state) == 0 && state != NULL);

    /* #1896: empty flush must not hit malloc(0) failure and must emit a valid frame. */
    char out[256];
    size_t out_len = sizeof(out);
    assert(zstd->compress(state, NULL, 0, out, &out_len, 1) == 0);
    assert(out_len > 0);
    size_t tail = sizeof(out);
    assert(zstd->finish(state, out, &tail) == 0);

    /* Large multi-chunk stream (>128 KiB) must drain all frame bytes cleanly. */
    const size_t total_in = 200 * 1024;
    char *in_buf = malloc(total_in);
    assert(in_buf != NULL);
    for (size_t i = 0; i < total_in; i++) in_buf[i] = (char)((i * 31u + (i >> 7)) & 0xffu);

    assert(zstd->compress(state, in_buf, total_in / 2, out, &(size_t){sizeof(out)}, 0) == 0);
    size_t comp_cap = total_in + 4096;
    char *comp = malloc(comp_cap);
    assert(comp != NULL);
    size_t comp_len = comp_cap;
    assert(zstd->compress(state, in_buf + total_in / 2, total_in - total_in / 2, comp, &comp_len,
                          1) == 0);
    size_t total_comp = comp_len;
    for (;;) {
        size_t chunk = comp_cap - total_comp;
        if (chunk == 0) break;
        assert(zstd->finish(state, comp + total_comp, &chunk) == 0);
        if (chunk == 0) break;
        total_comp += chunk;
    }
    assert(total_comp > 0);

    free(comp);
    free(in_buf);
    zstd->cleanup(state);
    printf("  OK\n");
}

int main(void) {
    const cwist_compress_backend *deflate = cwist_compress_backend_deflate();
    const cwist_compress_backend *zstd    = cwist_compress_backend_zstd();

    test_descriptor(deflate, "deflate");
    test_descriptor(zstd,    "zstd");

    test_round_trip(deflate, "deflate");
    test_round_trip(zstd,    "zstd");
    test_zstd_empty_and_large_stream(zstd);

    test_distinct_names();
    test_register_unregister();
    test_independent_mw_thresholds();
    test_ptr_body_compression();

    printf("All test_compress_backends tests passed.\n");
    return 0;
}
