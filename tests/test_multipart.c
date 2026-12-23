/**
 * @file test_multipart.c
 * @brief Unit tests for the multipart/form-data parser wrapper.
 */

#include <cwist/net/http/multipart.h>
#include <cwist/core/mem/gc.h>
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define B "XbOuNdArYx"

static const cwist_multipart_field *find_field(const cwist_multipart_result *r, const char *name) {
    for (const cwist_multipart_field *f = r->fields; f; f = f->next) {
        if (f->name && strcmp(f->name, name) == 0) return f;
    }
    return NULL;
}

static size_t count_fields(const cwist_multipart_result *r) {
    size_t n = 0;
    for (const cwist_multipart_field *f = r->fields; f; f = f->next) n++;
    return n;
}

static void test_basic_two_fields(void) {
    printf("Testing basic two-field body...\n");
    static const char body[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"greeting\"\r\n"
        "\r\n"
        "hello\r\n"
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"a.txt\"\r\n"
        "Content-Type: text/plain\r\n"
        "\r\n"
        "file body\r\n"
        "--" B "--\r\n";

    cwist_multipart_result *r = cwist_multipart_parse(body, sizeof(body) - 1, B);
    assert(r != NULL);
    assert(count_fields(r) == 2);
    assert(r->fields && strcmp(r->fields->name, "greeting") == 0);
    assert(r->fields->next && strcmp(r->fields->next->name, "file") == 0);

    const cwist_multipart_field *g = find_field(r, "greeting");
    assert(g != NULL);
    assert(g->filename == NULL);
    assert(g->data_len == 5 && memcmp(g->data, "hello", 5) == 0);
    assert(g->data[g->data_len] == '\0');

    const cwist_multipart_field *f = find_field(r, "file");
    assert(f != NULL);
    assert(f->filename && strcmp(f->filename, "a.txt") == 0);
    assert(f->content_type && strcmp(f->content_type, "text/plain") == 0);
    assert(f->data_len == 9 && memcmp(f->data, "file body", 9) == 0);
    assert(f->data[f->data_len] == '\0');

    cwist_multipart_result_destroy(r);
    printf("  Passed.\n");
}

/* An empty header value must still terminate its header instead of swallowing
 * the next one. */
static void test_empty_header_value_does_not_swallow_next_header(void) {
    printf("Testing empty header value followed by Content-Disposition...\n");
    static const char body[] = "--" B "\r\n"
                               "X-Empty:\r\n"
                               "Content-Disposition: form-data; name=\"named\"\r\n"
                               "\r\n"
                               "value\r\n"
                               "--" B "--\r\n";

    cwist_multipart_result *r = cwist_multipart_parse(body, sizeof(body) - 1, B);
    assert(r != NULL);
    assert(count_fields(r) == 1);
    assert(r->fields->name != NULL);
    assert(strcmp(r->fields->name, "named") == 0);
    assert(r->fields->data_len == 5 && memcmp(r->fields->data, "value", 5) == 0);
    cwist_multipart_result_destroy(r);

    /* Same thing with a space after the colon, which the parser skips. */
    static const char body2[] = "--" B "\r\n"
                                "X-Empty: \r\n"
                                "Content-Disposition: form-data; name=\"named2\"\r\n"
                                "\r\n"
                                "v2\r\n"
                                "--" B "--\r\n";
    r = cwist_multipart_parse(body2, sizeof(body2) - 1, B);
    assert(r != NULL);
    assert(count_fields(r) == 1);
    assert(r->fields->name && strcmp(r->fields->name, "named2") == 0);
    cwist_multipart_result_destroy(r);
    printf("  Passed.\n");
}

static void test_truncated_body_rejected(void) {
    printf("Testing truncated body rejection...\n");
    static const char body[] = "--" B "\r\n"
                               "Content-Disposition: form-data; name=\"done\"\r\n"
                               "\r\n"
                               "complete\r\n"
                               "--" B "\r\n"
                               "Content-Disposition: form-data; name=\"cut\"\r\n"
                               "\r\n"
                               "this part never sees its closing boundary";
    assert(cwist_multipart_parse(body, sizeof(body) - 1, B) == NULL);

    static const char body2[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"only\"\r\n"
        "\r\n"
        "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
    assert(cwist_multipart_parse(body2, sizeof(body2) - 1, B) == NULL);
    printf("  Passed.\n");
}

/* Input the parser rejects is reported as NULL per the documented contract. */
static void test_malformed_input_returns_null(void) {
    printf("Testing malformed input...\n");
    static const char body[] = "--" B "\r\n"
                               "Bad Header Name: x\r\n"
                               "\r\n"
                               "data\r\n"
                               "--" B "--\r\n";
    assert(cwist_multipart_parse(body, sizeof(body) - 1, B) == NULL);

    static const char garbage[] = "this is not multipart at all";
    assert(cwist_multipart_parse(garbage, sizeof(garbage) - 1, B) == NULL);
    printf("  Passed.\n");
}

static void test_long_disposition_parameters(void) {
    printf("Testing long Content-Disposition parameters...\n");
    char name[1001];
    memset(name, 'n', 1000);
    name[1000] = '\0';
    char body[4096];
    snprintf(body, sizeof(body),
             "--" B "\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\nvalue\r\n--" B "--\r\n",
             name);
    cwist_multipart_result *r = cwist_multipart_parse(body, strlen(body), B);
    assert(r != NULL && r->fields->name && strcmp(r->fields->name, name) == 0);
    cwist_multipart_result_destroy(r);

    snprintf(body, sizeof(body),
             "--" B "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"%s\"\r\n\r\n"
             "value\r\n--" B "--\r\n",
             name);
    r = cwist_multipart_parse(body, strlen(body), B);
    assert(r != NULL && r->fields->filename && strcmp(r->fields->filename, name) == 0);
    cwist_multipart_result_destroy(r);

    char value[1025];
    memset(value, 'v', 1024);
    value[1024] = '\0';
    snprintf(body, sizeof(body),
             "--" B "\r\nX-Long: %s\r\nContent-Disposition: form-data; name=\"ok\"\r\n\r\n"
             "value\r\n--" B "--\r\n",
             value);
    r = cwist_multipart_parse(body, strlen(body), B);
    assert(r != NULL && find_field(r, "ok") != NULL);
    cwist_multipart_result_destroy(r);

    memset(name, 'n', 256);
    name[256] = '\0';
    snprintf(body, sizeof(body), "--" B "\r\n%s: value\r\n\r\nvalue\r\n--" B "--\r\n", name);
    assert(cwist_multipart_parse(body, strlen(body), B) == NULL);
    printf("  Passed.\n");
}

static void test_disposition_parameter_forms(void) {
    printf("Testing Content-Disposition parameter forms...\n");
    static const char unquoted[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=title; filename=report.txt\r\n"
        "\r\n"
        "body\r\n"
        "--" B "--\r\n";
    cwist_multipart_result *r = cwist_multipart_parse(unquoted, sizeof(unquoted) - 1, B);
    assert(r != NULL && count_fields(r) == 1);
    assert(r->fields->name && strcmp(r->fields->name, "title") == 0);
    assert(r->fields->filename && strcmp(r->fields->filename, "report.txt") == 0);
    assert(r->fields->data_len == 4 && memcmp(r->fields->data, "body", 4) == 0);
    cwist_multipart_result_destroy(r);

    static const char mixed[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; NAME=plain; FILENAME=\"quoted.txt\"\r\n"
        "\r\n"
        "x\r\n"
        "--" B "--\r\n";
    r = cwist_multipart_parse(mixed, sizeof(mixed) - 1, B);
    assert(r != NULL && r->fields->name && strcmp(r->fields->name, "plain") == 0);
    assert(r->fields->filename && strcmp(r->fields->filename, "quoted.txt") == 0);
    cwist_multipart_result_destroy(r);

    static const char escaped[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"escaped\\\"name\"; filename=\"a\\\\b.txt\"\r\n"
        "\r\n"
        "x\r\n"
        "--" B "--\r\n";
    r = cwist_multipart_parse(escaped, sizeof(escaped) - 1, B);
    assert(r != NULL && r->fields->name && strcmp(r->fields->name, "escaped\"name") == 0);
    assert(r->fields->filename && strcmp(r->fields->filename, "a\\b.txt") == 0);
    cwist_multipart_result_destroy(r);

    static const char exact[] = "--" B "\r\n"
                                "Content-Disposition: form-data; x-name=wrong; name=right\r\n"
                                "\r\n"
                                "x\r\n"
                                "--" B "--\r\n";
    r = cwist_multipart_parse(exact, sizeof(exact) - 1, B);
    assert(r != NULL && r->fields->name && strcmp(r->fields->name, "right") == 0);
    cwist_multipart_result_destroy(r);

    static const char filename_only[] = "--" B "\r\n"
                                        "Content-Disposition: form-data; filename=only.txt\r\n"
                                        "\r\n"
                                        "x\r\n"
                                        "--" B "--\r\n";
    assert(cwist_multipart_parse(filename_only, sizeof(filename_only) - 1, B) == NULL);

    static const char missing_disposition[] = "--" B "\r\nContent-Type: text/plain\r\n\r\n"
                                            "x\r\n--" B "--\r\n";
    assert(cwist_multipart_parse(missing_disposition, sizeof(missing_disposition) - 1, B) == NULL);

    static const char wrong_disposition[] = "--" B "\r\n"
                                          "Content-Disposition: attachment; name=x\r\n\r\n"
                                          "x\r\n--" B "--\r\n";
    assert(cwist_multipart_parse(wrong_disposition, sizeof(wrong_disposition) - 1, B) == NULL);

    static const char invalid[] = "--" B "\r\n"
                                  "Content-Disposition: form-data; name=bad\"token\r\n"
                                  "\r\n"
                                  "x\r\n"
                                  "--" B "--\r\n";
    assert(cwist_multipart_parse(invalid, sizeof(invalid) - 1, B) == NULL);

    static const char trailing[] = "--" B "\r\n"
                                   "Content-Disposition: form-data; name=\"bad\" garbage\r\n"
                                   "\r\n"
                                   "x\r\n"
                                   "--" B "--\r\n";
    assert(cwist_multipart_parse(trailing, sizeof(trailing) - 1, B) == NULL);
    printf("  Passed.\n");
}

static void test_extract_boundary(void) {
    printf("Testing boundary extraction...\n");
    char *b = cwist_multipart_extract_boundary("multipart/form-data; boundary=" B);
    assert(b && strcmp(b, B) == 0);
    free(b);
    b = cwist_multipart_extract_boundary("multipart/form-data; boundary=\"" B "\"");
    assert(b && strcmp(b, B) == 0);
    free(b);
    assert(cwist_multipart_extract_boundary("text/plain") == NULL);
    assert(cwist_multipart_extract_boundary("multipart/form-data; boundary=\"" B) == NULL);
    assert(cwist_multipart_extract_boundary("multipart/form-data; boundary=\"\"") == NULL);
    assert(cwist_multipart_extract_boundary("multipart/form-data; boundary=") == NULL);
    assert(cwist_multipart_extract_boundary("multipart/form-data; boundary=\"" B "\" garbage") ==
           NULL);

    b = cwist_multipart_extract_boundary("multipart/form-data; boundary=\"a?b\"");
    assert(b && strcmp(b, "a?b") == 0);
    static const char escaped_body[] = "--a?b\r\n"
                                       "Content-Disposition: form-data; name=\"x\"\r\n\r\n"
                                       "value\r\n--a?b--\r\n";
    cwist_multipart_result *r = cwist_multipart_parse(escaped_body, sizeof(escaped_body) - 1, b);
    assert(r && find_field(r, "x") != NULL);
    cwist_multipart_result_destroy(r);
    free(b);

    assert(cwist_multipart_extract_boundary("multipart/form-data; boundary=\"a\\\\b\"") == NULL);
    assert(cwist_multipart_extract_boundary("multipart/form-data; boundary=\"a b \"") == NULL);
    char long_boundary[128] = "multipart/form-data; boundary=";
    size_t prefix_len = strlen(long_boundary);
    memset(long_boundary + prefix_len, 'a', 71);
    long_boundary[prefix_len + 70] = '\0';
    b = cwist_multipart_extract_boundary(long_boundary);
    assert(b && strlen(b) == 70);
    free(b);
    long_boundary[prefix_len + 70] = 'a';
    long_boundary[prefix_len + 71] = '\0';
    assert(cwist_multipart_extract_boundary(long_boundary) == NULL);
    printf("  Passed.\n");
}

/* #1669: RFC 2046 section 5.1.1 preamble and transport padding. */
static void expect_one_field(const char *body, const char *value) {
    cwist_multipart_result *r = cwist_multipart_parse(body, strlen(body), "xyz");
    if (!r || !r->fields) {
        fprintf(stderr, "rejected: %s\n", body);
        assert(0);
    }
    assert(strcmp(r->fields->name, "a") == 0);
    assert(r->fields->data_len == strlen(value) && memcmp(r->fields->data, value, strlen(value)) == 0);
    cwist_multipart_result_destroy(r);
}

static void test_preamble_and_padding(void) {
    expect_one_field("preamble\r\n--xyz\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n"
                     "v\r\n--xyz--\r\n", "v");
    expect_one_field("\r\n--xyz\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n"
                     "v\r\n--xyz--\r\n", "v");
    /* A preamble line that only starts like the boundary is skipped too. */
    expect_one_field("--xyzz\r\n--xyz\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n"
                     "v\r\n--xyz--\r\n", "v");
    expect_one_field("--xyz  \r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n"
                     "v w\r\n--xyz\t\r\nContent-Disposition: form-data; name=\"b\"\r\n\r\n"
                     "2\r\n--xyz-- \r\n", "v w");
    /* Data that contains the boundary text inside a line is kept as it is. */
    expect_one_field("--xyz\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n"
                     "x--xyz  y\r\n--xyz--\r\n", "x--xyz  y");
    /* Still rejected: no delimiter at all, or no close delimiter. */
    const char *bad[] = {"no delimiter here",
                         "pre\r\n--xyz\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nv"};
    for (size_t i = 0; i < 2; i++) assert(cwist_multipart_parse(bad[i], strlen(bad[i]), "xyz") == NULL);
}

static void test_rfc5987_filename_star(void) {
    printf("Testing RFC 5987/8187 filename* decoding...\n");

    /* filename* preferred over fallback filename, UTF-8 multi-byte + space. */
    static const char prefer_ext[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"doc\"; filename=\"fallback.txt\"; "
        "filename*=UTF-8''%E2%9C%93%20report%2B1.txt\r\n"
        "\r\n"
        "ok\r\n"
        "--" B "--\r\n";
    cwist_multipart_result *r = cwist_multipart_parse(prefer_ext, sizeof(prefer_ext) - 1, B);
    assert(r != NULL && r->fields != NULL);
    assert(r->fields->filename != NULL);
    assert(strcmp(r->fields->filename, "\xE2\x9C\x93 report+1.txt") == 0);
    cwist_multipart_result_destroy(r);

    /* Reverse parameter order + language tag still prefers filename*. */
    static const char reverse_order[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"doc\"; FILENAME*=utf-8'ko'%ED%95%9C%EA%B8%80.pdf; "
        "filename=\"ascii.pdf\"\r\n"
        "\r\n"
        "pdf\r\n"
        "--" B "--\r\n";
    r = cwist_multipart_parse(reverse_order, sizeof(reverse_order) - 1, B);
    assert(r != NULL && r->fields != NULL && r->fields->filename != NULL);
    assert(strcmp(r->fields->filename, "\xED\x95\x9C\xEA\xB8\x80.pdf") == 0);
    cwist_multipart_result_destroy(r);

    /* filename* alone (without plain filename) works. */
    static const char ext_only[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"only\"; filename*=UTF-8''my%20file.txt\r\n"
        "\r\n"
        "x\r\n"
        "--" B "--\r\n";
    r = cwist_multipart_parse(ext_only, sizeof(ext_only) - 1, B);
    assert(r != NULL && r->fields != NULL && r->fields->filename != NULL);
    assert(strcmp(r->fields->filename, "my file.txt") == 0);
    cwist_multipart_result_destroy(r);

    /* ISO-8859-1 converts high bytes to UTF-8. */
    static const char latin1[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"lat\"; filename*=ISO-8859-1''%A3%20rates.txt\r\n"
        "\r\n"
        "x\r\n"
        "--" B "--\r\n";
    r = cwist_multipart_parse(latin1, sizeof(latin1) - 1, B);
    assert(r != NULL && r->fields != NULL && r->fields->filename != NULL);
    assert(strcmp(r->fields->filename, "\xC2\xA3 rates.txt") == 0);
    cwist_multipart_result_destroy(r);

    /* Malformed filename* forms are rejected cleanly. */
    static const char bad_nul[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"f\"; filename*=UTF-8''evil%00.txt\r\n"
        "\r\n"
        "x\r\n"
        "--" B "--\r\n";
    assert(cwist_multipart_parse(bad_nul, sizeof(bad_nul) - 1, B) == NULL);

    static const char bad_hex[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"f\"; filename*=UTF-8''bad%ZZ.txt\r\n"
        "\r\n"
        "x\r\n"
        "--" B "--\r\n";
    assert(cwist_multipart_parse(bad_hex, sizeof(bad_hex) - 1, B) == NULL);

    static const char bad_missing_quotes[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"f\"; filename*=UTF-8_no_quotes.txt\r\n"
        "\r\n"
        "x\r\n"
        "--" B "--\r\n";
    assert(cwist_multipart_parse(bad_missing_quotes, sizeof(bad_missing_quotes) - 1, B) == NULL);

    static const char bad_charset[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"f\"; filename*=UTF-16''a.txt\r\n"
        "\r\n"
        "x\r\n"
        "--" B "--\r\n";
    assert(cwist_multipart_parse(bad_charset, sizeof(bad_charset) - 1, B) == NULL);

    printf("  Passed.\n");
}

static void test_embedded_nul_in_headers_rejected(void) {
    printf("Testing embedded NUL rejection in part headers...\n");

    static const char nul_disp[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"a\"\0; name=\"b\"\r\n"
        "\r\n"
        "val\r\n"
        "--" B "--\r\n";
    assert(cwist_multipart_parse(nul_disp, sizeof(nul_disp) - 1, B) == NULL);

    static const char nul_ct[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"a\"\r\n"
        "Content-Type: text/plain\0; extra=1\r\n"
        "\r\n"
        "val\r\n"
        "--" B "--\r\n";
    assert(cwist_multipart_parse(nul_ct, sizeof(nul_ct) - 1, B) == NULL);

    static const char nul_field[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"a\"\r\n"
        "X-Bad\0Name: value\r\n"
        "\r\n"
        "val\r\n"
        "--" B "--\r\n";
    assert(cwist_multipart_parse(nul_field, sizeof(nul_field) - 1, B) == NULL);

    printf("  Passed.\n");
}

/* =========================================================================
 * Streaming Multipart Parser Tests
 * ========================================================================= */

typedef struct {
    char name[256];
    char filename[256];
    bool has_filename;
    char content_type[256];
    bool has_content_type;
    char *data;
    size_t data_len;
    size_t data_cap;
    bool ended;
} stream_part_record_t;

typedef struct {
    stream_part_record_t parts[16];
    size_t count;
    bool in_part;
    int abort_on_begin;
    int abort_on_data;
    int abort_on_end;
} stream_collector_t;

static void collector_free(stream_collector_t *c) {
    for (size_t i = 0; i < c->count; i++) {
        free(c->parts[i].data);
        c->parts[i].data = NULL;
    }
    memset(c, 0, sizeof(*c));
}

static int collector_on_begin(const cwist_multipart_part_meta_t *meta, void *user_ctx) {
    stream_collector_t *c = (stream_collector_t *)user_ctx;
    if (c->abort_on_begin) return 1;
    assert(!c->in_part);
    assert(c->count < 16);
    stream_part_record_t *p = &c->parts[c->count++];
    memset(p, 0, sizeof(*p));
    assert(meta && meta->name);
    snprintf(p->name, sizeof(p->name), "%s", meta->name);
    if (meta->filename) {
        p->has_filename = true;
        snprintf(p->filename, sizeof(p->filename), "%s", meta->filename);
    }
    if (meta->content_type) {
        p->has_content_type = true;
        snprintf(p->content_type, sizeof(p->content_type), "%s", meta->content_type);
    }
    c->in_part = true;
    return 0;
}

static int collector_on_data(const char *data, size_t len, void *user_ctx) {
    stream_collector_t *c = (stream_collector_t *)user_ctx;
    if (c->abort_on_data) return 1;
    assert(c->in_part && c->count > 0);
    stream_part_record_t *p = &c->parts[c->count - 1];
    if (p->data_len + len + 1 > p->data_cap) {
        size_t new_cap = p->data_cap ? p->data_cap * 2 : 64;
        while (new_cap < p->data_len + len + 1) new_cap *= 2;
        char *nb = (char *)realloc(p->data, new_cap);
        assert(nb != NULL);
        p->data = nb;
        p->data_cap = new_cap;
    }
    if (len > 0) memcpy(p->data + p->data_len, data, len);
    p->data_len += len;
    p->data[p->data_len] = '\0';
    return 0;
}

static int collector_on_end(void *user_ctx) {
    stream_collector_t *c = (stream_collector_t *)user_ctx;
    if (c->abort_on_end) return 1;
    assert(c->in_part && c->count > 0);
    c->parts[c->count - 1].ended = true;
    c->in_part = false;
    return 0;
}

static const cwist_multipart_stream_callbacks_t g_collector_cbs = {
    .on_part_begin = collector_on_begin,
    .on_part_data = collector_on_data,
    .on_part_end = collector_on_end,
};

static void test_stream_arbitrary_chunk_sizes(void) {
    printf("Testing streaming parser across arbitrary chunk sizes (including 1-byte)...\n");
    static const char body[] =
        "ignored preamble\r\n"
        "--" B "_not_a_boundary\r\n"
        "--" B "-\r\n"
        "--" B "  \r\n"
        "Content-Disposition: form-data; name=\"greeting\"\r\n"
        "X-Empty:\r\n"
        "\r\n"
        "hello\r\n--" B "_fake\r\n--" B "-x\r\n--" B "  nope\r\n--" B "\rX\r\n"
        "--" B "\t\r\n"
        "Content-Disposition: form-data; name=\"doc\"; filename=\"fallback.txt\"; "
        "filename*=UTF-8''%E2%9C%93%20report.txt\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "\r\n"
        "line1\r\nline2\r\n"
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"empty\"\r\n"
        "\r\n"
        "\r\n"
        "--" B "--  \r\n"
        "epilogue text ignored";

    static const char expected_p0[] =
        "hello\r\n--" B "_fake\r\n--" B "-x\r\n--" B "  nope\r\n--" B "\rX";
    static const char expected_p1[] = "line1\r\nline2";

    static const size_t chunk_sizes[] = {1, 2, 3, 5, 7, 13, 64, sizeof(body) - 1};
    for (size_t ci = 0; ci < sizeof(chunk_sizes) / sizeof(chunk_sizes[0]); ci++) {
        size_t step = chunk_sizes[ci];
        stream_collector_t col = {0};
        cwist_multipart_stream_t *s = cwist_multipart_stream_create(
            "multipart/form-data; boundary=" B, &g_collector_cbs, &col, 0, 0);
        assert(s != NULL);

        size_t total = sizeof(body) - 1;
        for (size_t off = 0; off < total; off += step) {
            size_t n = (off + step <= total) ? step : (total - off);
            assert(cwist_multipart_stream_feed(s, body + off, n) == 0);
        }
        assert(cwist_multipart_stream_finish(s) == 0);
        cwist_multipart_stream_destroy(s);

        assert(!col.in_part);
        assert(col.count == 3);
        assert(strcmp(col.parts[0].name, "greeting") == 0);
        assert(!col.parts[0].has_filename);
        assert(!col.parts[0].has_content_type);
        assert(col.parts[0].ended);
        assert(col.parts[0].data_len == sizeof(expected_p0) - 1);
        assert(memcmp(col.parts[0].data, expected_p0, sizeof(expected_p0) - 1) == 0);

        assert(strcmp(col.parts[1].name, "doc") == 0);
        assert(col.parts[1].has_filename &&
               strcmp(col.parts[1].filename, "\xE2\x9C\x93 report.txt") == 0);
        assert(col.parts[1].has_content_type &&
               strcmp(col.parts[1].content_type, "text/plain; charset=utf-8") == 0);
        assert(col.parts[1].ended);
        assert(col.parts[1].data_len == sizeof(expected_p1) - 1);
        assert(memcmp(col.parts[1].data, expected_p1, sizeof(expected_p1) - 1) == 0);

        assert(strcmp(col.parts[2].name, "empty") == 0);
        assert(col.parts[2].ended);
        assert(col.parts[2].data_len == 0);

        collector_free(&col);
    }
    printf("  Passed.\n");
}

static void test_stream_binary_nul_payload(void) {
    printf("Testing streaming parser with binary NUL payloads...\n");
    static const char prefix[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"bin\"; filename=\"data.bin\"\r\n"
        "Content-Type: application/octet-stream\r\n"
        "\r\n";
    static const char bin_payload[] = {
        '\x00', '\x01', '\x02', '\r', '\n', '-', '-', '\x00', '\xFF', '\xFE',
        '\r', '\n', '-', '-', 'X', 'b', 'O', 'u', '\x00', 'n', 'd', '\r', '\n', '\x00'
    };
    static const char suffix[] = "\r\n--" B "--";

    size_t total = (sizeof(prefix) - 1) + sizeof(bin_payload) + (sizeof(suffix) - 1);
    char *body = (char *)malloc(total);
    assert(body != NULL);
    size_t pos = 0;
    memcpy(body + pos, prefix, sizeof(prefix) - 1);
    pos += sizeof(prefix) - 1;
    memcpy(body + pos, bin_payload, sizeof(bin_payload));
    pos += sizeof(bin_payload);
    memcpy(body + pos, suffix, sizeof(suffix) - 1);

    static const size_t steps[] = {1, 4, 11, 1024};
    for (size_t si = 0; si < sizeof(steps) / sizeof(steps[0]); si++) {
        stream_collector_t col = {0};
        cwist_multipart_stream_t *s = cwist_multipart_stream_create(
            "multipart/form-data; boundary=\"" B "\"", &g_collector_cbs, &col, 0, 0);
        assert(s != NULL);
        for (size_t off = 0; off < total; off += steps[si]) {
            size_t n = (off + steps[si] <= total) ? steps[si] : (total - off);
            assert(cwist_multipart_stream_feed(s, body + off, n) == 0);
        }
        assert(cwist_multipart_stream_finish(s) == 0);
        cwist_multipart_stream_destroy(s);

        assert(col.count == 1);
        assert(col.parts[0].ended);
        assert(col.parts[0].data_len == sizeof(bin_payload));
        assert(memcmp(col.parts[0].data, bin_payload, sizeof(bin_payload)) == 0);
        collector_free(&col);
    }
    free(body);
    printf("  Passed.\n");
}

static void test_stream_empty_and_zero_parts(void) {
    printf("Testing streaming parser with zero-part bodies and edge cases...\n");
    static const char *zero_bodies[] = {
        "--" B "--",
        "--" B "--\r\n",
        "preamble\r\n--" B "--\r\nepilogue",
    };
    for (size_t i = 0; i < sizeof(zero_bodies) / sizeof(zero_bodies[0]); i++) {
        stream_collector_t col = {0};
        cwist_multipart_stream_t *s = cwist_multipart_stream_create(
            "multipart/form-data; boundary=" B, &g_collector_cbs, &col, 0, 0);
        assert(s != NULL);
        assert(cwist_multipart_stream_feed(s, NULL, 0) == 0);
        for (size_t j = 0; j < strlen(zero_bodies[i]); j++) {
            assert(cwist_multipart_stream_feed(s, zero_bodies[i] + j, 1) == 0);
        }
        assert(cwist_multipart_stream_finish(s) == 0);
        cwist_multipart_stream_destroy(s);
        assert(col.count == 0);
        collector_free(&col);
    }

    assert(cwist_multipart_stream_finish(NULL) == -1);
    assert(cwist_multipart_stream_feed(NULL, "a", 1) == -1);
    cwist_multipart_stream_destroy(NULL);
    printf("  Passed.\n");
}

static void test_stream_security_and_limits(void) {
    printf("Testing streaming parser security hardening, limits, and truncation...\n");

    /* Invalid / duplicate boundary Content-Type rejected. */
    assert(cwist_multipart_stream_create(NULL, &g_collector_cbs, NULL, 0, 0) == NULL);
    assert(cwist_multipart_stream_create("text/plain; boundary=" B, &g_collector_cbs, NULL, 0, 0) ==
           NULL);
    assert(cwist_multipart_stream_create(
               "multipart/form-data; boundary=" B "; boundary=" B, &g_collector_cbs, NULL, 0, 0) ==
           NULL);

    /* Duplicate parameters / duplicate headers / embedded NUL / bare LF rejected. */
    static const char *bad_bodies[] = {
        "--" B "\r\nContent-Disposition: form-data; name=\"a\"; name=\"b\"\r\n\r\nv\r\n--" B "--\r\n",
        "--" B "\r\nContent-Disposition: form-data; name=\"a\"; filename=\"1\"; filename=\"2\"\r\n\r\nv\r\n--" B "--\r\n",
        "--" B "\r\nContent-Disposition: form-data; name=\"a\"\r\nContent-Disposition: form-data; name=\"b\"\r\n\r\nv\r\n--" B "--\r\n",
        "--" B "\r\nContent-Disposition: form-data; name=\"a\"\r\nContent-Type: text/plain\r\nContent-Type: text/html\r\n\r\nv\r\n--" B "--\r\n",
        "--" B "\r\nContent-Disposition: attachment; name=\"a\"\r\n\r\nv\r\n--" B "--\r\n",
        "--" B "\r\nContent-Type: text/plain\r\n\r\nv\r\n--" B "--\r\n",
        "--" B "\r\nBad Header: x\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nv\r\n--" B "--\r\n",
        "--" B "\r\nContent-Disposition: form-data; name=\"a\"\n\nv\r\n--" B "--\r\n",
    };
    for (size_t i = 0; i < sizeof(bad_bodies) / sizeof(bad_bodies[0]); i++) {
        cwist_multipart_stream_t *s =
            cwist_multipart_stream_create("multipart/form-data; boundary=" B, NULL, NULL, 0, 0);
        assert(s != NULL);
        assert(cwist_multipart_stream_feed(s, bad_bodies[i], strlen(bad_bodies[i])) == -1);
        assert(cwist_multipart_stream_finish(s) == -1);
        cwist_multipart_stream_destroy(s);
    }

    /* Embedded NUL in header rejected. */
    static const char nul_hdr[] =
        "--" B "\r\nContent-Disposition: form-data; name=\"a\"\0\r\n\r\nv\r\n--" B "--\r\n";
    cwist_multipart_stream_t *s =
        cwist_multipart_stream_create("multipart/form-data; boundary=" B, NULL, NULL, 0, 0);
    assert(s != NULL);
    assert(cwist_multipart_stream_feed(s, nul_hdr, sizeof(nul_hdr) - 1) == -1);
    cwist_multipart_stream_destroy(s);

    /* NULL chunk with len > 0 rejected. */
    s = cwist_multipart_stream_create("multipart/form-data; boundary=" B, NULL, NULL, 0, 0);
    assert(s != NULL);
    assert(cwist_multipart_stream_feed(s, NULL, 5) == -1);
    cwist_multipart_stream_destroy(s);

    /* Truncated streams rejected by finish(). */
    static const char *truncated[] = {
        "only preamble",
        "--" B "\r\nContent-Disposition: form-data; name=\"a\"\r\n",
        "--" B "\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nno closing boundary",
        "--" B "\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\ndata\r\n--" B "-",
    };
    for (size_t i = 0; i < sizeof(truncated) / sizeof(truncated[0]); i++) {
        s = cwist_multipart_stream_create("multipart/form-data; boundary=" B, NULL, NULL, 0, 0);
        assert(s != NULL);
        assert(cwist_multipart_stream_feed(s, truncated[i], strlen(truncated[i])) == 0);
        assert(cwist_multipart_stream_finish(s) == -1);
        cwist_multipart_stream_destroy(s);
    }

    /* max_part_headers_bytes enforcement. */
    static const char hdr_body[] =
        "--" B "\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nv\r\n--" B "--\r\n";
    s = cwist_multipart_stream_create("multipart/form-data; boundary=" B, NULL, NULL, 20, 0);
    assert(s != NULL);
    assert(cwist_multipart_stream_feed(s, hdr_body, sizeof(hdr_body) - 1) == -1);
    cwist_multipart_stream_destroy(s);

    /* max_parts enforcement (allow 1 part, reject 2nd). */
    static const char two_parts[] =
        "--" B "\r\nContent-Disposition: form-data; name=\"p1\"\r\n\r\n1\r\n"
        "--" B "\r\nContent-Disposition: form-data; name=\"p2\"\r\n\r\n2\r\n"
        "--" B "--\r\n";
    s = cwist_multipart_stream_create("multipart/form-data; boundary=" B, NULL, NULL, 0, 1);
    assert(s != NULL);
    assert(cwist_multipart_stream_feed(s, two_parts, sizeof(two_parts) - 1) == -1);
    assert(cwist_multipart_stream_finish(s) == -1);
    cwist_multipart_stream_destroy(s);

    /* Callback abort propagation. */
    for (int mode = 0; mode < 3; mode++) {
        stream_collector_t col = {0};
        if (mode == 0) col.abort_on_begin = 1;
        if (mode == 1) col.abort_on_data = 1;
        if (mode == 2) col.abort_on_end = 1;
        s = cwist_multipart_stream_create(
            "multipart/form-data; boundary=" B, &g_collector_cbs, &col, 0, 0);
        assert(s != NULL);
        assert(cwist_multipart_stream_feed(s, hdr_body, sizeof(hdr_body) - 1) == -1);
        assert(cwist_multipart_stream_finish(s) == -1);
        cwist_multipart_stream_destroy(s);
        collector_free(&col);
    }
    printf("  Passed.\n");
}

static void test_stream_linear_time_adversarial(void) {
    printf("Testing streaming parser linear-time adversarial near-matches...\n");
    static const char prefix[] =
        "--" B "\r\nContent-Disposition: form-data; name=\"big\"\r\n\r\n";
    static const char near_match[] = "\r\n--" B "!";
    static const char suffix[] = "\r\n--" B "--\r\n";
    const size_t reps = 4096;

    stream_collector_t col = {0};
    cwist_multipart_stream_t *s = cwist_multipart_stream_create(
        "multipart/form-data; boundary=" B, &g_collector_cbs, &col, 0, 0);
    assert(s != NULL);
    assert(cwist_multipart_stream_feed(s, prefix, sizeof(prefix) - 1) == 0);
    for (size_t i = 0; i < reps; i++) {
        assert(cwist_multipart_stream_feed(s, near_match, sizeof(near_match) - 1) == 0);
    }
    assert(cwist_multipart_stream_feed(s, suffix, sizeof(suffix) - 1) == 0);
    assert(cwist_multipart_stream_finish(s) == 0);
    cwist_multipart_stream_destroy(s);

    assert(col.count == 1);
    assert(col.parts[0].ended);
    assert(col.parts[0].data_len == reps * (sizeof(near_match) - 1));
    collector_free(&col);
    printf("  Passed.\n");
}

static void test_stream_full_gc(void) {
    printf("Testing streaming parser under full-GC mode...\n");
    cwist_full_gc(true);
    assert(cwist_full_gc_enabled());

    static const char body[] =
        "--" B "\r\n"
        "Content-Disposition: form-data; name=\"gc_field\"; filename=\"gc.bin\"\r\n"
        "X-Padding: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\n"
        "Content-Type: application/octet-stream\r\n"
        "\r\n"
        "payload-survives-gc-flush\r\n"
        "--" B "--\r\n";

    size_t pending_before = cwist_gc_scope_pending_count();
    stream_collector_t col = {0};
    cwist_multipart_stream_t *s = cwist_multipart_stream_create(
        "multipart/form-data; boundary=" B, &g_collector_cbs, &col, 0, 0);
    assert(s != NULL);
    assert(cwist_gc_scope_pending_count() == pending_before);

    size_t total = sizeof(body) - 1;
    size_t half = total / 2;
    for (size_t i = 0; i < half; i += 3) {
        size_t n = (i + 3 <= half) ? 3 : (half - i);
        assert(cwist_multipart_stream_feed(s, body + i, n) == 0);
    }

    /* All stream-owned allocations must be disowned so a scope flush mid-stream
     * cannot reclaim live parser state. */
    assert(cwist_gc_scope_pending_count() == pending_before);
    /* cwist-ack: cwist_gc_scope_flush */
    cwist_gc_scope_flush();

    for (size_t i = half; i < total; i += 3) {
        size_t n = (i + 3 <= total) ? 3 : (total - i);
        assert(cwist_multipart_stream_feed(s, body + i, n) == 0);
    }
    assert(cwist_multipart_stream_finish(s) == 0);
    cwist_multipart_stream_destroy(s);

    assert(col.count == 1);
    assert(strcmp(col.parts[0].name, "gc_field") == 0);
    assert(col.parts[0].has_filename && strcmp(col.parts[0].filename, "gc.bin") == 0);
    assert(col.parts[0].data_len == 25 &&
           memcmp(col.parts[0].data, "payload-survives-gc-flush", 25) == 0);
    collector_free(&col);
    printf("  Passed.\n");
}

int main(void) {
    test_preamble_and_padding();
    test_basic_two_fields();
    test_empty_header_value_does_not_swallow_next_header();
    test_truncated_body_rejected();
    test_malformed_input_returns_null();
    test_long_disposition_parameters();
    test_disposition_parameter_forms();
    test_embedded_nul_in_headers_rejected();
    test_extract_boundary();
    test_rfc5987_filename_star();
    test_stream_arbitrary_chunk_sizes();
    test_stream_binary_nul_payload();
    test_stream_empty_and_zero_parts();
    test_stream_security_and_limits();
    test_stream_linear_time_adversarial();
    test_stream_full_gc();
    printf("All multipart tests passed.\n");
    return 0;
}
