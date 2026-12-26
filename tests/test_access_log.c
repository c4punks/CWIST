/**
 * @file test_access_log.c
 * @brief Unit tests for access log middleware formats.
 */

#include <cwist/sys/app/middleware.h>
#include <cwist/net/http/http.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <assert.h>

static void dummy_next(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, "OK");
}

static char *capture_access_log_for(cwist_middleware_func mw, cwist_http_method_t method,
                                    cwist_handler_func handler) {
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->client_fd = -1;
    req->method = method;

    FILE *tmp = tmpfile();
    assert(tmp != NULL);
    int fd = fileno(tmp);
    int saved = dup(STDOUT_FILENO);
    dup2(fd, STDOUT_FILENO);

    mw(req, res, handler);

    fflush(stdout);
    dup2(saved, STDOUT_FILENO);
    close(saved);

    rewind(tmp);
    static char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, tmp);
    buf[n] = '\0';
    fclose(tmp);

    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
    return buf;
}

static char *capture_access_log(cwist_middleware_func mw) {
    return capture_access_log_for(mw, CWIST_HTTP_GET, dummy_next);
}

void test_access_log_common(void) {
    printf("test_access_log_common...\n");
    char *out = capture_access_log(cwist_mw_access_log(CWIST_LOG_COMMON));
    assert(strstr(out, "GET") != NULL);
    assert(strstr(out, "/") != NULL);
    assert(strstr(out, "200") != NULL);
    assert(strstr(out, "2") != NULL); /* at least 2 bytes body */
    printf("  OK\n");
}

void test_access_log_combined(void) {
    printf("test_access_log_combined...\n");
    char *out = capture_access_log(cwist_mw_access_log(CWIST_LOG_COMBINED));
    assert(strstr(out, "GET") != NULL);
    assert(strstr(out, "200") != NULL);
    assert(strstr(out, "\"") != NULL); /* quoted fields present */
    printf("  OK\n");
}

void test_access_log_json(void) {
    printf("test_access_log_json...\n");
    char *out = capture_access_log(cwist_mw_access_log(CWIST_LOG_JSON));
    assert(strstr(out, "\"time\"") != NULL);
    assert(strstr(out, "\"method\":\"GET\"") != NULL);
    assert(strstr(out, "\"status\":200") != NULL);
    assert(strstr(out, "\"duration_ms\"") != NULL);
    printf("  OK\n");
}

static const char blob[5000] = {'x'};

static void ptr_next(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_http_response_set_body_ptr(res, blob, sizeof(blob));
}

/* What the static file handler sets for a byte range of a large file. */
static void file_next(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_PARTIAL_CONTENT;
    res->use_file_stream = true;
    res->file_stream_fd = -1;
    res->file_stream_len = 300000;
    res->file_stream_offset = 100;
}

static void not_modified_next(cwist_http_request *req, cwist_http_response *res) {
    ptr_next(req, res);
    res->status_code = CWIST_HTTP_NOT_MODIFIED;
}

/* #1978: the logged size is the size of the body that is sent, whichever way
 * the handler set it. */
void test_access_log_body_size(void) {
    printf("test_access_log_body_size...\n");
    const struct {
        const char *name;
        cwist_http_method_t method;
        cwist_handler_func handler;
        int status;
        int size;
    } cases[] = {
        {"string body", CWIST_HTTP_GET, dummy_next, 200, 2},
        {"pointer body", CWIST_HTTP_GET, ptr_next, 200, 5000},
        {"file stream", CWIST_HTTP_GET, file_next, 206, 300000},
        {"304 with a body set", CWIST_HTTP_GET, not_modified_next, 304, 0},
        {"HEAD, string body", CWIST_HTTP_HEAD, dummy_next, 200, 0},
        {"HEAD, pointer body", CWIST_HTTP_HEAD, ptr_next, 200, 0},
        {"HEAD, file stream", CWIST_HTTP_HEAD, file_next, 206, 0},
    };
    const cwist_log_format_t formats[] = {CWIST_LOG_COMMON, CWIST_LOG_COMBINED, CWIST_LOG_JSON};
    int failed = 0;
    for (size_t f = 0; f < sizeof(formats) / sizeof(formats[0]); f++) {
        for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
            char want[96];
            if (formats[f] == CWIST_LOG_JSON)
                snprintf(want, sizeof(want), "\"res_bytes\":%d}", cases[c].size);
            else
                snprintf(want, sizeof(want), "\" %d %d%s", cases[c].status, cases[c].size,
                         formats[f] == CWIST_LOG_COMMON ? "\n" : " \"");
            char *out = capture_access_log_for(cwist_mw_access_log(formats[f]), cases[c].method,
                                               cases[c].handler);
            if (!strstr(out, want)) {
                fprintf(stderr, "  %s: want %s\n  got %s", cases[c].name, want, out);
                failed++;
            }
        }
    }
    assert(failed == 0);
    printf("  OK\n");
}

int main(void) {
    test_access_log_common();
    test_access_log_combined();
    test_access_log_json();
    test_access_log_body_size();
    printf("All access log tests passed.\n");
    return 0;
}
