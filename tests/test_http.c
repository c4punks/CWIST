#include <cwist/net/http/http.h>
#include <cwist/net/http/query.h>
#include <cwist/core/mem/alloc.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <assert.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <pthread.h>
#include "../src/net/http/path_decode.h"

void test_methods() {
    printf("Testing HTTP methods...\n");
    assert(strcmp(cwist_http_method_to_string(CWIST_HTTP_GET), "GET") == 0);
    assert(cwist_http_string_to_method("POST") == CWIST_HTTP_POST);
    assert(cwist_http_string_to_method_len("POST", 4) == CWIST_HTTP_POST);
    assert(cwist_http_string_to_method_len("GET /", 3) == CWIST_HTTP_GET);
    const char exact_get[3] = {'G', 'E', 'T'};
    assert(cwist_http_string_to_method_len(exact_get, sizeof(exact_get)) == CWIST_HTTP_GET);
    /* A method matches only as a whole token (RFC 9110 section 9.1). */
    assert(cwist_http_string_to_method_len("DELETE", 6) == CWIST_HTTP_DELETE);
    assert(cwist_http_string_to_method_len("DELEXY", 6) == CWIST_HTTP_UNKNOWN);
    assert(cwist_http_string_to_method_len("DELETX", 6) == CWIST_HTTP_UNKNOWN);
    assert(cwist_http_string_to_method("GET junk") == CWIST_HTTP_UNKNOWN);
    assert(cwist_http_string_to_method("PUT x") == CWIST_HTTP_UNKNOWN);
    assert(strcmp(cwist_http_status_reason(200), "OK") == 0);
    assert(strcmp(cwist_http_status_reason(404), "Not Found") == 0);
    assert(strcmp(cwist_http_status_reason(500), "Internal Server Error") == 0);
    printf("Passed methods.\n");
}

void test_client_ip_validation() {
    printf("Testing client IP validation...\n");
    assert(cwist_get_client_ip_from_fd(-1) == NULL);
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    assert(cwist_get_client_ip_from_fd(fds[0]) == NULL);
    close(fds[0]);
    close(fds[1]);
    cwist_http_request *req = cwist_http_request_create();
    assert(req != NULL);
    assert(cwist_http_request_client_ip(req) == NULL);
    cwist_http_request_destroy(req);
    printf("Passed client IP validation.\n");
}

static int open_fd_count(void) {
#ifdef __linux__
    DIR *dir = opendir("/proc/self/fd");
    if (!dir) return -1;
    int count = 0;
    while (readdir(dir)) count++;
    closedir(dir);
    return count;
#else
    return -1;
#endif
}

static void connect_to_listener(int listener, uint16_t port, int family) {
    int fd = socket(family, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_storage addr = {0};
    socklen_t len;
    if (family == AF_INET) {
        struct sockaddr_in *v4 = (struct sockaddr_in *)&addr;
        v4->sin_family = AF_INET;
        v4->sin_port = htons(port);
        v4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        len = sizeof(*v4);
    } else {
        struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&addr;
        v6->sin6_family = AF_INET6;
        v6->sin6_port = htons(port);
        v6->sin6_addr = in6addr_loopback;
        len = sizeof(*v6);
    }
    if (connect(fd, (struct sockaddr *)&addr, len) == 0) {
        int accepted = accept(listener, NULL, NULL);
        assert(accepted >= 0);
        close(accepted);
    } else {
        assert(family == AF_INET6);
    }
    close(fd);
}

void test_dual_stack_listener(void) {
    printf("Testing dual-stack listener...\n");
    struct sockaddr_in6 addr;
    int listener = cwist_make_socket_dual(&addr, "::", 0, 16);
    assert(listener >= 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(listener, (struct sockaddr *)&addr, &len) == 0);
    uint16_t port = ntohs(addr.sin6_port);
    assert(port != 0);

    connect_to_listener(listener, port, AF_INET);
    connect_to_listener(listener, port, AF_INET6);

    setenv("CWIST_REUSEPORT", "0", 1);
    int before = open_fd_count();
    struct sockaddr_in6 duplicate;
    assert(cwist_make_socket_dual(&duplicate, "::", port, 16) < 0);
    int after = open_fd_count();
    if (before >= 0) assert(after == before);
    struct sockaddr_in ipv4 = {0};
    assert(cwist_make_socket_ipv4(&ipv4, "0.0.0.0", port, 16) < 0);
    after = open_fd_count();
    if (before >= 0) assert(after == before);
    unsetenv("CWIST_REUSEPORT");
    close(listener);
    printf("Passed dual-stack listener.\n");
}

static void accept_twice_handler(int client_fd, void *ctx) {
    int *accepted = ctx;
    close(client_fd);
    if (++*accepted == 2) _exit(0);
}

/* A dual-stack listener reports 28-byte peer addresses.  accept(2) writes
 * the real length back, so cwist_accept_socket() has to offer a buffer that
 * holds it and reset the length before every call.  The child runs the
 * accept loop (it never returns on its own) and exits 0 after the second
 * connection; a sanitizer build aborts the child instead when the second
 * accept writes past the address buffer. */
void test_accept_socket_dual_stack(void) {
    printf("Testing cwist_accept_socket on a dual-stack listener...\n");
    struct sockaddr_in6 addr;
    int listener = cwist_make_socket_dual(&addr, "::", 0, 16);
    assert(listener >= 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(listener, (struct sockaddr *)&addr, &len) == 0);
    uint16_t port = ntohs(addr.sin6_port);

    fflush(stdout);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        int accepted = 0;
        cwist_accept_socket(listener, NULL, accept_twice_handler, &accepted);
        _exit(1);
    }
    close(listener);
    for (int i = 0; i < 2; i++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(fd >= 0);
        struct sockaddr_in v4 = {0};
        v4.sin_family = AF_INET;
        v4.sin_port = htons(port);
        v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        assert(connect(fd, (struct sockaddr *)&v4, sizeof(v4)) == 0);
        /* Returns once the child closed its end (or exited). */
        char byte;
        ssize_t got = read(fd, &byte, 1);
        (void)got;
        close(fd);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    printf("Passed cwist_accept_socket on a dual-stack listener.\n");
}

void test_request_lifecycle() {
    printf("Testing Request Lifecycle...\n");
    cwist_http_request *req = cwist_http_request_create();
    assert(req != NULL);
    assert(req->method == CWIST_HTTP_GET);
    assert(strcmp(req->version->data, "HTTP/1.1") == 0);
    assert(req->keep_alive == true);

    cwist_http_header_add(&req->headers, "Content-Type", "application/json");
    cwist_http_header_add(&req->headers, "Host", "example.com");

    assert(strcmp(cwist_http_header_get(req->headers, "Host"), "example.com") == 0);
    assert(strcmp(cwist_http_header_get(req->headers, "host"), "example.com") == 0);
    assert(strcmp(cwist_http_header_get(req->headers, "Content-Type"), "application/json") == 0);
    assert(cwist_http_header_get(req->headers, "Invalid") == NULL);

    assert(cwist_http_header_remove(&req->headers, "Host") == 1);
    assert(cwist_http_header_get(req->headers, "Host") == NULL);
    assert(cwist_http_header_remove(&req->headers, "Non-Existent") == 0);

    cwist_sstring_assign(req->body, "{\"key\": \"value\"}");
    assert(strcmp(req->body->data, "{\"key\": \"value\"}") == 0);

    cwist_http_request_destroy(req);
    printf("Passed Request Lifecycle.\n");
}

void test_wasm_content_type_detection() {
    printf("Testing WASM content-type detection...\n");
    const char *tmpdir = getenv("TMPDIR");
    const int wasm_suffix_len = 5; // ".wasm"
    char path[256];
    snprintf(path, sizeof(path), "%s/cwist_test_XXXXXX.wasm", tmpdir ? tmpdir : "/tmp");
    int fd = mkstemps(path, wasm_suffix_len);
    assert(fd >= 0);
    const unsigned char wasm_magic[4] = {0x00, 0x61, 0x73, 0x6d};
    assert(write(fd, wasm_magic, sizeof(wasm_magic)) == (ssize_t)sizeof(wasm_magic));
    close(fd);

    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    cwist_error_t err = cwist_http_response_send_file(res, path, NULL, NULL);
    assert(err.errtype == CWIST_ERR_INT16);
    assert(err.error.err_i16 == 0);
    assert(strcmp(cwist_http_header_get(res->headers, "content-type"), "application/wasm") == 0);

    cwist_http_response_destroy(res);
    unlink(path);
    printf("Passed WASM content-type detection.\n");
}

void test_response_lifecycle() {
    printf("Testing Response Lifecycle...\n");
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    assert(res->status_code == CWIST_HTTP_OK);

    cwist_http_response_header_add(res, "Server", "Cwist/0.1");
    assert(strcmp(cwist_http_header_get(res->headers, "Server"), "Cwist/0.1") == 0);

    cwist_http_response_destroy(res);
    printf("Passed Response Lifecycle.\n");
}

void test_parse_request() {
    printf("Testing Request Parsing...\n");
    const char *raw =
        "POST /api/users HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Type: application/json\r\n\r\n{\"name\":\"test\"}";

    cwist_http_request *req = cwist_http_parse_request(raw);
    assert(req != NULL);
    assert(req->method == CWIST_HTTP_POST);
    assert(strcmp(req->path->data, "/api/users") == 0);
    assert(strcmp(req->version->data, "HTTP/1.1") == 0);

    assert(strcmp(cwist_http_header_get(req->headers, "Host"), "localhost") == 0);
    assert(strcmp(cwist_http_header_get(req->headers, "Content-Type"), "application/json") == 0);

    assert(strcmp(req->body->data, "{\"name\":\"test\"}") == 0);
    assert(req->keep_alive == false);

    cwist_http_request_destroy(req);
    printf("Passed Request Parsing.\n");
}

void test_send_response() {
    printf("Testing Response Sending...\n");
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        perror("socketpair");
        return;
    }

    cwist_http_response *res = cwist_http_response_create();
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->status_text, "OK");
    cwist_http_header_add(&res->headers, "Content-Type", "text/plain");
    cwist_sstring_assign(res->body, "Hello World");
    res->keep_alive = false;

    cwist_http_send_response(sv[0], res);

    char buffer[1024];
    ssize_t len = recv(sv[1], buffer, sizeof(buffer) - 1, 0);
    buffer[len] = '\0';

    // Check key parts (order of headers might vary if implementation changes, but currently it's a
    // stack)
    assert(strstr(buffer, "HTTP/1.1 200 OK\r\n") != NULL);
    assert(strstr(buffer, "Content-Type: text/plain\r\n") != NULL);
    assert(strstr(buffer, "Connection: close\r\n") != NULL);
    assert(strstr(buffer, "\r\nHello World") != NULL);

    cwist_http_response_destroy(res);
    close(sv[0]);
    close(sv[1]);
    printf("Passed Response Sending.\n");
}

/* CR or LF in a header name or value must be rejected so caller-supplied data
 * cannot end the header early and inject more headers into the response. */
static void test_header_add_rejects_crlf(void) {
    printf("Testing header add CR/LF rejection...\n");
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    cwist_http_header_node *before = res->headers;

    const char *bad_values[] = {"x\r\nSet-Cookie: injected=1", "x\nSet-Cookie: injected=1",
                                "x\rSet-Cookie: injected=1"};
    for (size_t i = 0; i < sizeof(bad_values) / sizeof(bad_values[0]); i++) {
        cwist_error_t err = cwist_http_header_add(&res->headers, "Location", bad_values[i]);
        assert(!cwist_error_is_ok(&err));
        cwist_error_dispose(&err);
        assert(res->headers == before);
    }
    cwist_error_t err = cwist_http_header_add(&res->headers, "X-A\r\nSet-Cookie", "injected=1");
    assert(!cwist_error_is_ok(&err));
    cwist_error_dispose(&err);
    assert(res->headers == before);

    err = cwist_http_header_add(NULL, "X-A", "b");
    assert(!cwist_error_is_ok(&err));
    cwist_error_dispose(&err);

    err = cwist_http_header_add(&res->headers, "X-Safe", "value: with colon; and spaces");
    assert(cwist_error_is_ok(&err));
    cwist_error_dispose(&err);
    assert(strcmp(cwist_http_header_get(res->headers, "X-Safe"), "value: with colon; and spaces") ==
           0);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    res->keep_alive = false;
    cwist_http_send_response(sv[0], res);
    close(sv[0]);
    char rbuf[4096];
    size_t total = 0;
    ssize_t n;
    while ((n = read(sv[1], rbuf + total, sizeof(rbuf) - 1 - total)) > 0) total += (size_t)n;
    rbuf[total] = '\0';
    close(sv[1]);
    assert(strstr(rbuf, "X-Safe: value: with colon; and spaces\r\n") != NULL);
    assert(strstr(rbuf, "injected") == NULL);

    cwist_http_response_destroy(res);
    printf("Passed header add CR/LF rejection.\n");
}

static void test_alt_svc_rejects_crlf_and_ctls(void) {
    printf("Testing Alt-Svc CR/LF and control-character rejection...\n");
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);

    const char *bad_values[] = {
        "h3=\":443\"\r\nSet-Cookie: sid=attacker; Path=/",
        "h3=\":443\"\nSet-Cookie: sid=attacker",
        "h3=\":443\"\rSet-Cookie: sid=attacker",
        "h3=\":443\"; ma=\x01" "86400",
        "h3=\":443\"; ma=\x7f" "86400",
    };

    for (size_t i = 0; i < sizeof(bad_values) / sizeof(bad_values[0]); i++) {
        cwist_http_response_set_alt_svc(res, bad_values[i]);
        assert(res->alt_svc == NULL);
    }

    cwist_http_response_set_alt_svc(res, "h3=\":443\"; ma=86400");
    assert(res->alt_svc != NULL);
    assert(strcmp(res->alt_svc, "h3=\":443\"; ma=86400") == 0);

    for (size_t i = 0; i < sizeof(bad_values) / sizeof(bad_values[0]); i++) {
        cwist_http_response_set_alt_svc(res, bad_values[i]);
        assert(res->alt_svc != NULL);
        assert(strcmp(res->alt_svc, "h3=\":443\"; ma=86400") == 0);
    }

    char *out = NULL;
    size_t out_len = 0;
    assert(cwist_http_response_serialize(res, &out, &out_len) == 0);
    assert(out != NULL);
    assert(strstr(out, "\r\nAlt-Svc: h3=\":443\"; ma=86400\r\n") != NULL);
    assert(strstr(out, "Set-Cookie") == NULL);
    free(out);

    cwist_http_response_set_alt_svc(res, NULL);
    assert(res->alt_svc == NULL);

    /* Direct struct assignment of an unsafe Alt-Svc value must still fail serialization. */
    res->alt_svc = (char *)bad_values[0];
    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    assert(cwist_http_serialize_headers(res, header_buf, sizeof(header_buf)) == 0);
    out = NULL;
    out_len = 0;
    assert(cwist_http_response_serialize(res, &out, &out_len) == -1);
    assert(out == NULL);
    res->alt_svc = NULL;

    cwist_http_response_destroy(res);
    printf("Passed Alt-Svc CR/LF and control-character rejection.\n");
}

/* --- RFC 9110/9112 compliance tests -------------------------------------- */

/* Feed a raw request through cwist_http_receive_request over a socketpair and
 * assert it is rejected with the expected parse error, then verify the error
 * response blob the app layer would send before closing. */
static void expect_parse_rejection(const char *raw, cwist_http_parse_error_t want_err,
                                   int want_status) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(write(sv[1], raw, strlen(raw)) == (ssize_t)strlen(raw));

    char buf[4096];
    memset(buf, 0, sizeof(buf));
    size_t buf_len = 0;
    cwist_http_parse_error_t perr = CWIST_HTTP_PARSE_OK;
    cwist_http_request *req = cwist_http_receive_request(sv[0], buf, sizeof(buf), &buf_len, &perr);
    assert(req == NULL);
    assert(perr == want_err);

    if (want_status > 0) {
        cwist_http_send_error_response(sv[0], want_status, NULL);
        close(sv[0]);
        char rbuf[1024];
        ssize_t n = read(sv[1], rbuf, sizeof(rbuf) - 1);
        assert(n > 0);
        rbuf[n] = '\0';
        char status_line[64];
        snprintf(status_line, sizeof(status_line), "HTTP/1.1 %d ", want_status);
        assert(strstr(rbuf, status_line) != NULL);
        assert(strstr(rbuf, "Connection: close\r\n") != NULL);
    } else {
        close(sv[0]);
    }
    close(sv[1]);
}

/* Assert a raw request parses successfully; returns the request. */
static cwist_http_request *expect_parse_success(const char *raw) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(write(sv[1], raw, strlen(raw)) == (ssize_t)strlen(raw));
    shutdown(sv[1], SHUT_WR);

    char buf[4096];
    memset(buf, 0, sizeof(buf));
    size_t buf_len = 0;
    cwist_http_parse_error_t perr = CWIST_HTTP_PARSE_OK;
    cwist_http_request *req = cwist_http_receive_request(sv[0], buf, sizeof(buf), &buf_len, &perr);
    assert(req != NULL);
    assert(perr == CWIST_HTTP_PARSE_OK);
    close(sv[0]);
    close(sv[1]);
    return req;
}

void test_host_header_rules() {
    printf("Testing Host header rules (RFC 9112 3.2)...\n");

    /* HTTP/1.1 without Host -> 400 */
    expect_parse_rejection("GET / HTTP/1.1\r\nConnection: close\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    /* Duplicate Host -> 400 */
    expect_parse_rejection("GET / HTTP/1.1\r\nHost: a.example\r\nHost: b.example\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    /* Empty Host value -> 400 */
    expect_parse_rejection("GET / HTTP/1.1\r\nHost:\r\n\r\n", CWIST_HTTP_PARSE_MALFORMED, 400);
    /* RFC 9112 section 3.2.2: with an absolute-form target the server MUST
     * ignore Host and use the target's authority, so an empty Host (valid
     * syntax) does not make the request invalid. Ported from Http11Probe
     * COMP-HOST-EMPTY-ABSOLUTE-FORM. */
    {
        static const char *const empty_host_abs[] = {
            "GET http://a.example/x HTTP/1.1\r\nHost:\r\n\r\n",
            "GET http://a.example/x HTTP/1.1\r\nHost: \r\n\r\n",
        };
        for (size_t i = 0; i < sizeof(empty_host_abs) / sizeof(empty_host_abs[0]); i++) {
            cwist_http_request *abs_req = expect_parse_success(empty_host_abs[i]);
            const char *h = cwist_http_header_get(abs_req->headers, "Host");
            assert(h && strcmp(h, "a.example") == 0);
            cwist_http_request_destroy(abs_req);
        }
        /* Two Host lines stay invalid even with an absolute-form target. */
        expect_parse_rejection("GET http://a.example/x HTTP/1.1\r\nHost:\r\nHost: b\r\n\r\n",
                               CWIST_HTTP_PARSE_MALFORMED, 400);
    }
    /* #1590: an empty port is valid (RFC 3986 section 3.2.3, port = *DIGIT). */
    cwist_http_request *empty_port = expect_parse_success("GET / HTTP/1.1\r\nHost: example.com:\r\n\r\n");
    cwist_http_request_destroy(empty_port);
    empty_port = expect_parse_success("GET / HTTP/1.1\r\nHost: [::1]:\r\n\r\n");
    cwist_http_request_destroy(empty_port);
    /* CONNECT still needs an explicit port (RFC 9110 section 9.3.6). */
    expect_parse_rejection("CONNECT example.com: HTTP/1.1\r\nHost: example.com:\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    /* HTTP/1.0 without Host -> accepted */
    cwist_http_request *req = expect_parse_success("GET / HTTP/1.0\r\n\r\n");
    assert(strcmp(req->version->data, "HTTP/1.0") == 0);
    assert(req->keep_alive == false);
    cwist_http_request_destroy(req);

    printf("Passed Host header rules.\n");
}

void test_cl_te_smuggling_rules() {
    printf("Testing CL/TE interaction rules (RFC 9112 6.1/6.3)...\n");

    /* TE + CL together -> 400 */
    expect_parse_rejection(
        "POST /x HTTP/1.1\r\nHost: h\r\nContent-Length: 4\r\nTransfer-Encoding: chunked\r\n\r\n",
        CWIST_HTTP_PARSE_MALFORMED, 400);
    /* Duplicate CL with mismatching values -> 400 */
    expect_parse_rejection(
        "POST /x HTTP/1.1\r\nHost: h\r\nContent-Length: 4\r\nContent-Length: 5\r\n\r\n",
        CWIST_HTTP_PARSE_MALFORMED, 400);
    /* Non-numeric CL -> 400 */
    expect_parse_rejection("POST /x HTTP/1.1\r\nHost: h\r\nContent-Length: 4x\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    /* Whitespace before the field-name colon is a framing error. */
    expect_parse_rejection(
        "POST /x HTTP/1.1\r\nHost: h\r\nContent-Length : 5\r\n\r\nabcdeGET /next HTTP/1.1\r\n",
        CWIST_HTTP_PARSE_MALFORMED, 400);
    /* TE whose final coding is not chunked -> 400 */
    expect_parse_rejection(
        "POST /x HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked, gzip\r\n\r\n",
        CWIST_HTTP_PARSE_MALFORMED, 400);
    /* #1590: RFC 9110 section 5.6.1.2 - a recipient MUST parse and ignore a
     * reasonable number of empty list elements, so these are plain chunked. */
    {
        static const char *const empty_ok[] = {
            "POST /x HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked,\r\n\r\n0\r\n\r\n",
            "POST /x HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: ,chunked\r\n\r\n0\r\n\r\n",
            "POST /x HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: , ,chunked , \r\n\r\n0\r\n\r\n",
        };
        for (size_t i = 0; i < sizeof(empty_ok) / sizeof(empty_ok[0]); i++) {
            cwist_http_request *te_req = expect_parse_success(empty_ok[i]);
            assert(te_req->te_chunked_seen);
            cwist_http_request_destroy(te_req);
        }
    }
    /* ...but not an unbounded run of them, and not a list with no coding. */
    expect_parse_rejection("POST /x HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: "
                           ",,,,,,,,,,,,,,,,,,,,chunked\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("POST /x HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: ,\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection(
        "POST /x HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked,,chunked\r\n\r\n",
        CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection(
        "POST /x HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked, chunked\r\n\r\n0\r\n\r\n",
        CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection(
        "POST /x HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nBadTrailer\r\n\r\n",
        CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection(
        "POST /x HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n X: folded\r\n\r\n",
        CWIST_HTTP_PARSE_MALFORMED, 400);
    /* Field names must be nonempty RFC tokens. */
    expect_parse_rejection("GET / HTTP/1.1\r\nHost: h\r\nX Bad: value\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET / HTTP/1.1\r\nHost: h\r\n: value\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET / HTTP/1.1\r\nHost: h\r\nX\001Bad: value\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    /* Unsupported transfer coding alongside a final chunked -> 501 */
    expect_parse_rejection(
        "POST /x HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: gzip, chunked\r\n\r\n",
        CWIST_HTTP_PARSE_TE_UNSUPPORTED, 501);
    /* Unsupported Expect value -> 417 */
    expect_parse_rejection(
        "POST /x HTTP/1.1\r\nHost: h\r\nExpect: bananas\r\nContent-Length: 1\r\n\r\n",
        CWIST_HTTP_PARSE_EXPECT_FAILED, 417);

    /* Duplicate CL with identical values -> idempotent accept */
    cwist_http_request *req = expect_parse_success(
        "POST /x HTTP/1.1\r\nHost: h\r\nContent-Length: 4\r\nContent-Length: 4\r\n\r\nbody");
    assert(req->content_length == 4);
    assert(strcmp(req->body->data, "body") == 0);
    cwist_http_request_destroy(req);

    printf("Passed CL/TE interaction rules.\n");
}

void test_malformed_request_line() {
    printf("Testing malformed request-line -> 400...\n");
    expect_parse_rejection("GARBAGE-NO-SPACES\r\nHost: h\r\n\r\n", CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET /missing-version\r\nHost: h\r\n\r\n", CWIST_HTTP_PARSE_MALFORMED,
                           400);
    printf("Passed malformed request-line.\n");
}

void test_request_version_rules() {
    printf("Testing HTTP/1 request version rules (Issue #742)...\n");

    /* Trailing junk after HTTP/1.1 -> 400 */
    expect_parse_rejection("GET / HTTP/1.1junk\r\nHost: localhost\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET / HTTP/1.10\r\nHost: localhost\r\n\r\n", CWIST_HTTP_PARSE_MALFORMED,
                           400);
    expect_parse_rejection("GET / HTTP/1.1extra\r\nHost: localhost\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET / HTTP/1.0junk\r\nHost: localhost\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    /* RFC 9110 section 2.5: another major version is 505, not 400 (#1353). */
    expect_parse_rejection("GET / HTTP/2.0\r\nHost: localhost\r\n\r\n",
                           CWIST_HTTP_PARSE_VERSION_UNSUPPORTED, 505);
    expect_parse_rejection("GET / HTTP/3.0\r\nHost: localhost\r\n\r\n",
                           CWIST_HTTP_PARSE_VERSION_UNSUPPORTED, 505);
    expect_parse_rejection("GET / HTTP/0.9\r\nHost: localhost\r\n\r\n",
                           CWIST_HTTP_PARSE_VERSION_UNSUPPORTED, 505);
    expect_parse_rejection("GET / HTTP/1.x\r\nHost: localhost\r\n\r\n", CWIST_HTTP_PARSE_MALFORMED,
                           400);
    expect_parse_rejection("GET / http/1.1\r\nHost: localhost\r\n\r\n", CWIST_HTTP_PARSE_MALFORMED,
                           400);
    expect_parse_rejection("GET / HTTP/1.\r\nHost: localhost\r\n\r\n", CWIST_HTTP_PARSE_MALFORMED,
                           400);
    expect_parse_rejection("GET / HTTP/1.1 \r\nHost: localhost\r\n\r\n", CWIST_HTTP_PARSE_MALFORMED,
                           400);

    /* Valid exact HTTP/1.1 and HTTP/1.0 -> accepted */
    cwist_http_request *r1 = expect_parse_success("GET /test HTTP/1.1\r\nHost: localhost\r\n\r\n");
    assert(r1 != NULL);
    assert(strcmp(r1->version->data, "HTTP/1.1") == 0);
    assert(r1->keep_alive == true);
    cwist_http_request_destroy(r1);

    cwist_http_request *r0 = expect_parse_success("GET /test HTTP/1.0\r\n\r\n");
    assert(r0 != NULL);
    assert(strcmp(r0->version->data, "HTTP/1.0") == 0);
    assert(r0->keep_alive == false);
    cwist_http_request_destroy(r0);

    /* A higher minor version is processed as HTTP/1.1 (#1353). */
    cwist_http_request *r2 = expect_parse_success("GET /test HTTP/1.2\r\nHost: localhost\r\n\r\n");
    assert(strcmp(r2->version->data, "HTTP/1.1") == 0);
    assert(r2->keep_alive == true);
    cwist_http_request_destroy(r2);
    expect_parse_rejection("GET /test HTTP/1.9\r\n\r\n", CWIST_HTTP_PARSE_MALFORMED, 400);

    /* RFC 9112 section 2.2: empty lines before the request-line are ignored (#1352). */
    cwist_http_request *rl =
        expect_parse_success("\r\n\r\nGET /lead HTTP/1.1\r\nHost: localhost\r\n\r\n");
    assert(strcmp(rl->path->data, "/lead") == 0);
    cwist_http_request_destroy(rl);
    rl = expect_parse_success("\r\nGET /lead HTTP/1.1\r\nHost: localhost\r\n\r\n");
    assert(strcmp(rl->path->data, "/lead") == 0);
    cwist_http_request_destroy(rl);

    printf("Passed HTTP/1 request version rules.\n");
}

typedef struct {
    int fd;
    char buf[4096];
    size_t buf_len;
    cwist_http_request *req;
    cwist_http_parse_error_t err;
} expect_recv_ctx;

static void *expect_recv_thread(void *arg) {
    expect_recv_ctx *c = (expect_recv_ctx *)arg;
    c->req = cwist_http_receive_request(c->fd, c->buf, sizeof(c->buf), &c->buf_len, &c->err);
    return NULL;
}

void test_expect_100_continue_flow() {
    printf("Testing Expect: 100-continue flow (RFC 9110 10.1.1)...\n");

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    expect_recv_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.fd = sv[0];
    ctx.err = CWIST_HTTP_PARSE_OK;

    pthread_t tid;
    assert(pthread_create(&tid, NULL, expect_recv_thread, &ctx) == 0);

    const char *headers = "POST /upload HTTP/1.1\r\n"
                          "Host: localhost\r\n"
                          "Expect: 100-continue\r\n"
                          "Content-Length: 5\r\n"
                          "\r\n";
    assert(write(sv[1], headers, strlen(headers)) == (ssize_t)strlen(headers));

    /* The server must emit the interim 100 Continue before the body arrives. */
    char rbuf[256];
    ssize_t n = read(sv[1], rbuf, sizeof(rbuf) - 1);
    assert(n > 0);
    rbuf[n] = '\0';
    assert(strstr(rbuf, "HTTP/1.1 100 Continue\r\n\r\n") != NULL);

    assert(write(sv[1], "hello", 5) == 5);
    assert(pthread_join(tid, NULL) == 0);

    assert(ctx.req != NULL);
    assert(ctx.err == CWIST_HTTP_PARSE_OK);
    assert(ctx.req->body && strcmp(ctx.req->body->data, "hello") == 0);
    cwist_http_request_destroy(ctx.req);

    close(sv[0]);
    close(sv[1]);

    /* RFC 9110 sections 10.1.1 and 15.2: HTTP/1.0 never gets 100 Continue (#1349). */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    const char *http10 = "POST /upload HTTP/1.0\r\n"
                         "Expect: 100-continue\r\n"
                         "Content-Length: 5\r\n"
                         "\r\n"
                         "hello";
    assert(write(sv[1], http10, strlen(http10)) == (ssize_t)strlen(http10));
    char buf10[4096] = {0};
    size_t len10 = 0;
    cwist_http_parse_error_t err10 = CWIST_HTTP_PARSE_OK;
    cwist_http_request *req10 = cwist_http_receive_request(sv[0], buf10, sizeof(buf10), &len10, &err10);
    assert(req10 != NULL && err10 == CWIST_HTTP_PARSE_OK);
    assert(!req10->expect_100_seen);
    assert(req10->body && strcmp(req10->body->data, "hello") == 0);
    cwist_http_request_destroy(req10);
    close(sv[0]);
    n = read(sv[1], rbuf, sizeof(rbuf) - 1);
    assert(n == 0); /* nothing was written back */
    close(sv[1]);
    printf("Passed Expect: 100-continue flow.\n");
}

void test_head_response_headers_only() {
    printf("Testing HEAD response suppression (RFC 9110 9.3.2)...\n");

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    cwist_http_response *res = cwist_http_response_create();
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->status_text, "OK");
    cwist_http_header_add(&res->headers, "Content-Type", "text/plain");
    cwist_sstring_assign(res->body, "Hello World");

    cwist_error_t err = cwist_http_send_response_head(sv[0], res);
    assert(err.error.err_i16 == 0);
    close(sv[0]);

    char buffer[1024];
    ssize_t len = read(sv[1], buffer, sizeof(buffer) - 1);
    assert(len > 0);
    buffer[len] = '\0';

    /* Status line and headers survive; Content-Length reflects the body... */
    assert(strstr(buffer, "HTTP/1.1 200 OK\r\n") != NULL);
    assert(strstr(buffer, "Content-Type: text/plain\r\n") != NULL);
    assert(strstr(buffer, "Content-Length: 11\r\n") != NULL);
    /* ...but no body bytes are on the wire. */
    assert(strstr(buffer, "Hello World") == NULL);
    char *body_start = strstr(buffer, "\r\n\r\n");
    assert(body_start != NULL);
    assert(body_start[4] == '\0');

    cwist_http_response_destroy(res);
    close(sv[1]);
    printf("Passed HEAD response suppression.\n");
}

static int no_content_cleanup_calls;

static void no_content_cleanup(const void *ptr, size_t len, void *ctx) {
    (void)ptr;
    (void)len;
    (void)ctx;
    no_content_cleanup_calls++;
}

static void assert_no_content_serialization(int status, int mode) {
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    cwist_http_header_add(&res->headers, "Content-Length", "15");
    cwist_http_header_add(&res->headers, "Transfer-Encoding", "chunked");
    if (mode == 0) {
        cwist_sstring_assign(res->body, "forbidden-body");
    } else if (mode == 1) {
        cwist_http_response_set_body_ptr(res, "forbidden-body", 15);
    } else if (mode == 2) {
        assert(cwist_http_response_stream_begin(res) == 0);
        assert(cwist_http_response_stream_write(res, "forbidden-body", 15) == 0);
        assert(cwist_http_response_stream_end(res) == 0);
    } else {
        char path[] = "/tmp/cwist-no-content-XXXXXX";
        int fd = mkstemp(path);
        assert(fd >= 0);
        assert(write(fd, "forbidden-body", 15) == 15);
        close(fd);
        cwist_error_t err = cwist_http_response_send_file(res, path, NULL, NULL);
        assert(cwist_error_is_ok(&err));
        unlink(path);
    }
    res->status_code = status;
    /* 101 is a valid final HTTP/1 status only for a protocol upgrade (#1348). */
    if (status == 101) {
        cwist_error_t uerr = cwist_http_header_add(&res->headers, "Upgrade", "websocket");
        assert(cwist_error_is_ok(&uerr));
    }

    char *out = NULL;
    size_t out_len = 0;
    assert(cwist_http_response_serialize(res, &out, &out_len) == 0);
    assert(out != NULL && out_len > 0);
    assert(strstr(out, "forbidden-body") == NULL);
    char *body = strstr(out, "\r\n\r\n");
    assert(body != NULL && body[4] == '\0');
    if (status == 304) {
        assert(strstr(out, "Content-Length: 15\r\n") != NULL);
    } else if (status == 205) {
        /* #1590: 205 is not exempt from framing (RFC 9112 section 6.3), so
         * it says Content-Length: 0 instead of leaving the client to read
         * until the close; the handler's Content-Length: 15 is dropped. */
        assert(strstr(out, "Content-Length: 0\r\n") != NULL);
        assert(strstr(out, "Content-Length: 15") == NULL);
    } else {
        assert(strstr(out, "Content-Length") == NULL);
    }
    assert(strstr(out, "Transfer-Encoding") == NULL);
    cwist_free(out);
    cwist_http_response_destroy(res);
}

static void test_no_content_statuses(void) {
    const int statuses[] = {101, 204, 205, 304};
    for (size_t i = 0; i < sizeof(statuses) / sizeof(statuses[0]); i++)
        for (int mode = 0; mode < 4; mode++) assert_no_content_serialization(statuses[i], mode);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    no_content_cleanup_calls = 0;
    cwist_http_response *res = cwist_http_response_create();
    res->status_code = 204;
    res->keep_alive = true;
    cwist_http_response_set_body_ptr_managed(res, "forbidden-body", 15, no_content_cleanup, NULL);
    assert(cwist_http_send_response(sv[0], res).error.err_i16 == 0);
    cwist_http_response_destroy(res);
    assert(no_content_cleanup_calls == 1);

    res = cwist_http_response_create();
    res->keep_alive = false;
    cwist_sstring_assign(res->body, "next");
    assert(cwist_http_send_response(sv[0], res).error.err_i16 == 0);
    cwist_http_response_destroy(res);
    close(sv[0]);

    char buf[4096];
    size_t used = 0;
    ssize_t n;
    while ((n = read(sv[1], buf + used, sizeof(buf) - 1 - used)) > 0) used += (size_t)n;
    buf[used] = '\0';
    close(sv[1]);
    assert(strstr(buf, "forbidden-body") == NULL);
    char *next = strstr(buf, "\r\n\r\n");
    assert(next != NULL);
    char *second_response = next + 4;
    char second_first = *second_response;
    next[4] = '\0';
    assert(strstr(buf, "Content-Length") == NULL);
    next[4] = second_first;
    assert(strncmp(second_response, "HTTP/1.1 200 ", 13) == 0);
    assert(strstr(second_response, "\r\n\r\nnext") != NULL);
    printf("Passed no-content status response suppression.\n");
}

static void test_response_header_overflow(void) {
    char header_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    char huge[9000];
    memset(huge, 'x', sizeof(huge) - 1);
    huge[sizeof(huge) - 1] = '\0';

    cwist_http_response *res = cwist_http_response_create();
    cwist_http_header_add(&res->headers, "X-Oversized", huge);
    assert(cwist_http_serialize_headers(res, header_buf, sizeof(header_buf)) == 0);
    cwist_http_response_destroy(res);

    char value[41];
    memset(value, 'v', sizeof(value) - 1);
    value[sizeof(value) - 1] = '\0';
    res = cwist_http_response_create();
    for (int i = 0; i < 300; i++) cwist_http_header_add(&res->headers, "X-Fill", value);
    cwist_sstring_assign(res->body, "hello");
    assert(cwist_http_serialize_headers(res, header_buf, sizeof(header_buf)) == 0);

    /* #1585: the send paths no longer drop such a response silently; the
     * block is built on the heap and the client gets all of it. */
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(cwist_http_send_response(sv[0], res).error.err_i16 == 0);
    cwist_http_response_destroy(res);
    close(sv[0]);
    static char wire[32768];
    size_t used = 0;
    ssize_t rn;
    while ((rn = read(sv[1], wire + used, sizeof(wire) - 1 - used)) > 0) used += (size_t)rn;
    wire[used] = '\0';
    close(sv[1]);
    assert(strncmp(wire, "HTTP/1.1 200 ", 13) == 0);
    size_t fills = 0;
    for (const char *p = wire; (p = strstr(p, "X-Fill: ")) != NULL; p++) fills++;
    assert(fills == 300);
    assert(strstr(wire, "Content-Length: 5\r\n") != NULL);
    assert(used > 5 && memcmp(wire + used - 9, "\r\n\r\nhello", 9) == 0);

    /* The C1M coalesced path, the default, used to answer such a block with
     * a silent close (CWIST_ASYNC_SEND_CLOSE and no bytes). */
    res = cwist_http_response_create();
    for (int i = 0; i < 300; i++) cwist_http_header_add(&res->headers, "X-Fill", value);
    cwist_sstring_assign(res->body, "hello");
    res->keep_alive = true;
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    cwist_http_async_conn_t conn = {0};
    conn.fd = sv[0];
    cwist_async_send_status_t st = cwist_http_send_response_coalesced(sv[0], res, &conn, true, false);
    assert(st == CWIST_ASYNC_SEND_KEEPALIVE);
    assert(cwist_http_coalesce_flush_blocking(sv[0], &conn) == 0);
    cwist_free(conn.obuf);
    cwist_http_response_destroy(res);
    close(sv[0]);
    used = 0;
    while ((rn = read(sv[1], wire + used, sizeof(wire) - 1 - used)) > 0) used += (size_t)rn;
    wire[used] = '\0';
    close(sv[1]);
    assert(strncmp(wire, "HTTP/1.1 200 ", 13) == 0);
    assert(used > 5 && memcmp(wire + used - 9, "\r\n\r\nhello", 9) == 0);

    res = cwist_http_response_create();
    cwist_http_response_set_alt_svc(res, huge);
    assert(cwist_http_serialize_headers(res, header_buf, sizeof(header_buf)) == 0);
    cwist_http_response_destroy(res);
    printf("Passed response header overflow rejection.\n");
}

/* A message longer than the internal header buffer must arrive in full, and
 * Content-Length must match the bytes actually sent. */
static void test_error_response_long_message(void) {
    printf("Testing error response with a long message...\n");
    char msg[2000];
    memset(msg, 'e', sizeof(msg) - 1);
    msg[sizeof(msg) - 1] = '\0';

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    cwist_http_send_error_response(sv[0], 400, msg);
    close(sv[0]);

    char rbuf[4096];
    size_t total = 0;
    ssize_t n;
    while ((n = read(sv[1], rbuf + total, sizeof(rbuf) - 1 - total)) > 0) total += (size_t)n;
    rbuf[total] = '\0';
    close(sv[1]);

    assert(strncmp(rbuf, "HTTP/1.1 400 ", 13) == 0);
    char want[64];
    snprintf(want, sizeof(want), "Content-Length: %zu\r\n", strlen(msg));
    assert(strstr(rbuf, want) != NULL);
    char *body = strstr(rbuf, "\r\n\r\n");
    assert(body != NULL);
    body += 4;
    assert(strlen(body) == strlen(msg));
    assert(strcmp(body, msg) == 0);
    printf("Passed error response with a long message.\n");
}

/* #1590: the request header field count is bounded (431 past it). */
static void test_header_field_count_limit(void) {
    char raw[4096];
    size_t off = (size_t)snprintf(raw, sizeof(raw), "GET / HTTP/1.1\r\nHost: h\r\n");
    for (int i = 0; i < 99; i++) off += (size_t)snprintf(raw + off, sizeof(raw) - off, "a:\r\n");
    snprintf(raw + off, sizeof(raw) - off, "\r\n");
    cwist_http_request *req = expect_parse_success(raw); /* 100 fields */
    cwist_http_request_destroy(req);
    snprintf(raw + off, sizeof(raw) - off, "a:\r\n\r\n");
    expect_parse_rejection(raw, CWIST_HTTP_PARSE_HEADER_OVERFLOW, 431);
    printf("Passed header field count limit.\n");
}

/* #1674: a request line longer than the read buffer gets 414, a header
 * block that is too long gets 431. */
static void test_uri_too_long(void) {
    static char raw[6000];
    int pre = snprintf(raw, sizeof(raw), "GET /ok?");
    memset(raw + pre, 'a', 5000);
    snprintf(raw + pre + 5000, sizeof(raw) - (size_t)pre - 5000, " HTTP/1.1\r\nHost: h\r\n\r\n");
    expect_parse_rejection(raw, CWIST_HTTP_PARSE_URI_TOO_LONG, 414);

    pre = snprintf(raw, sizeof(raw), "GET / HTTP/1.1\r\nHost: h\r\nX-Fill: ");
    memset(raw + pre, 'a', 5000);
    snprintf(raw + pre + 5000, sizeof(raw) - (size_t)pre - 5000, "\r\n\r\n");
    expect_parse_rejection(raw, CWIST_HTTP_PARSE_HEADER_OVERFLOW, 431);
    printf("Passed 414 for an over-long request line.\n");
}

static void test_request_target_and_header_hardening(void) {
    expect_parse_rejection("GET / HTTP/1.1\r\nHost: h\r\nX-A: b\r\n c\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET / HTTP/1.1\r\nHost: h\r\nGarbage\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET / HTTP/1.1\r\nHost: h\r\nX-A: b\rc\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET / HTTP/1.1\r\nHost: h\r\nX-A: b\001c\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("POST / HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET / HTTP/1.1\r\nHost: a b\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET / HTTP/1.1\r\nHost: example.com:99999\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET / HTTP/1.1\nHost: h\n\n", CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET index HTTP/1.1\r\nHost: h\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET /#fragment HTTP/1.1\r\nHost: h\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET /bad\001target HTTP/1.1\r\nHost: h\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("G@T / HTTP/1.1\r\nHost: h\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("CONNECT example.com HTTP/1.1\r\nHost: example.com\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET / HTTP/1.1\r\nHost: [::::]\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET / HTTP/1.1\r\nHost: [1:2:3:4:5:6:7]\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET / HTTP/1.1\r\nHost: [::1%eth0]\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 20000000\r\n"
                           "Expect: 100-continue\r\n\r\n",
                           CWIST_HTTP_PARSE_BODY_TOO_LARGE, 413);
    expect_parse_rejection("POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n"
                           "5;bad@\r\nhello\r\n0\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);

    static const char raw_nul[] = "GET / HTTP/1.1\r\nHost: h\r\nX-A: b\0c\r\n\r\n";
    cwist_http_request *nul = cwist_http_parse_request_len(raw_nul, sizeof(raw_nul) - 1);
    assert(nul == NULL);

    cwist_http_request *req = expect_parse_success(
        "GET http://other.example/a?x=1 HTTP/1.1\r\nHost: ignored.example\r\n\r\n");
    assert(strcmp(req->path->data, "/a") == 0);
    assert(strcmp(req->query->data, "x=1") == 0);
    assert(strcmp(cwist_http_header_get(req->headers, "Host"), "other.example") == 0);
    cwist_http_request_destroy(req);

    req = expect_parse_success("GET http://other.example HTTP/1.1\r\nHost: h\r\n\r\n");
    assert(strcmp(req->path->data, "/") == 0);
    cwist_http_request_destroy(req);
    /* RFC 9112 section 3.2.2: the absolute-form authority is the target host
     * even when an HTTP/1.0 request sends no Host header (#1518). */
    req = expect_parse_success("GET http://other.example/x HTTP/1.0\r\n\r\n");
    assert(strcmp(req->path->data, "/x") == 0);
    assert(cwist_http_header_get(req->headers, "Host") != NULL);
    assert(strcmp(cwist_http_header_get(req->headers, "Host"), "other.example") == 0);
    cwist_http_request_destroy(req);
    cwist_http_request *abs10 =
        cwist_http_parse_request_len("GET http://other.example:8080 HTTP/1.0\r\n\r\n",
                                     strlen("GET http://other.example:8080 HTTP/1.0\r\n\r\n"));
    assert(abs10 != NULL);
    assert(strcmp(cwist_http_header_get(abs10->headers, "host"), "other.example:8080") == 0);
    cwist_http_request_destroy(abs10);
    req = expect_parse_success("OPTIONS * HTTP/1.1\r\nHost: h\r\n\r\n");
    assert(strcmp(req->path->data, "*") == 0);
    cwist_http_request_destroy(req);
    req = expect_parse_success("CONNECT example.com:443 HTTP/1.1\r\nHost: example.com\r\n\r\n");
    assert(strcmp(req->path->data, "example.com:443") == 0);
    cwist_http_request_destroy(req);
    req = expect_parse_success("GET / HTTP/1.1\r\nHost: h\r\nConnection: close, TE\r\n\r\n");
    assert(!req->keep_alive);
    cwist_http_request_destroy(req);
    req = expect_parse_success("GET / HTTP/1.0\r\nConnection: keep-alive, TE\r\n\r\n");
    assert(req->keep_alive);
    cwist_http_request_destroy(req);
    req = expect_parse_success("FOO / HTTP/1.1\r\nHost: h\r\n\r\n");
    assert(req->method == CWIST_HTTP_UNKNOWN);
    cwist_http_request_destroy(req);
    req = expect_parse_success("POSTER / HTTP/1.1\r\nHost: h\r\n\r\n");
    assert(req->method == CWIST_HTTP_UNKNOWN);
    cwist_http_request_destroy(req);
    req = expect_parse_success("DELETEX / HTTP/1.1\r\nHost: h\r\n\r\n");
    assert(req->method == CWIST_HTTP_UNKNOWN);
    cwist_http_request_destroy(req);
    req = expect_parse_success("GET / HTTP/1.1\r\nHost: [::1]\r\n\r\n");
    assert(strcmp(cwist_http_header_get(req->headers, "host"), "[::1]") == 0);
    cwist_http_request_destroy(req);
    req = expect_parse_success("GET / HTTP/1.1\r\nHost: [v1.fe:zz]\r\n\r\n");
    cwist_http_request_destroy(req);
    req = expect_parse_success("CONNECT [::1]:443 HTTP/1.1\r\nHost: [::1]\r\n\r\n");
    cwist_http_request_destroy(req);
    req = expect_parse_success("POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n"
                               "5;name=value;quoted=\"a\\\"b\"\r\nhello\r\n0\r\n\r\n");
    assert(req->body && strcmp(req->body->data, "hello") == 0);
    cwist_http_request_destroy(req);
}

static void test_http10_streaming_and_date(void) {
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    cwist_sstring_assign(res->version, "HTTP/1.0");
    assert(cwist_http_response_stream_begin(res) == 0);
    assert(cwist_http_response_stream_write(res, "abc", 3) == 0);
    assert(cwist_http_response_stream_end(res) == 0);
    char *wire = NULL;
    size_t wire_len = 0;
    assert(cwist_http_response_serialize(res, &wire, &wire_len) == 0);
    /* HTTP/1.0 framing, HTTP/1.1 status-line (RFC 9112 section 2.5, #1354). */
    assert(strncmp(wire, "HTTP/1.1 200 OK\r\n", 17) == 0);
    assert(strstr(wire, "Transfer-Encoding") == NULL);
    assert(strstr(wire, "Connection: close\r\n") != NULL);
    assert(strstr(wire, "\r\n\r\nabc") != NULL);
    assert(strstr(wire, "3\r\nabc") == NULL);
    free(wire);
    cwist_http_response_destroy(res);

    res = cwist_http_response_create();
    assert(res != NULL);
    char headers[1024];
    size_t header_len = cwist_http_serialize_headers(res, headers, sizeof(headers));
    assert(header_len > 0 && header_len < sizeof(headers));
    headers[header_len] = '\0';
    assert(strstr(headers, "Date: ") != NULL);
    cwist_http_response_destroy(res);
}

static void test_null_pointer_body(void) {
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);

    /* cwist_http_response_set_body_ptr_managed() rejects NULL with nonzero length */
    cwist_http_response_set_body_ptr_managed(res, NULL, 32, NULL, NULL);
    assert(!res->is_ptr_body);

    /* Direct assignment of NULL pointer body with nonzero length must not cause memcpy(..., NULL, ...) */
    res->is_ptr_body = true;
    res->ptr_body = NULL;
    res->ptr_body_len = 32;

    char *out = NULL;
    size_t out_len = 0;
    assert(cwist_http_response_serialize(res, &out, &out_len) == -1);
    assert(out == NULL);

    cwist_http_response_destroy(res);
}

static void test_chunked_16kib_and_nb_incremental(void) {
    printf("Testing 16 KiB single chunk and incremental nb chunked decode...\n");

    /* 1. Classic blocking cwist_http_receive_request() with a 0x4000 (16384B) chunk
     *    using the default 16 KiB read buffer (#1491). */
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    const char *hdr = "POST /chunk HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n4000\r\n";
    assert(write(sv[1], hdr, strlen(hdr)) == (ssize_t)strlen(hdr));
    char payload[16384];
    memset(payload, 'A', sizeof(payload));
    size_t sent = 0;
    while (sent < sizeof(payload)) {
        ssize_t n = write(sv[1], payload + sent, sizeof(payload) - sent);
        assert(n > 0);
        sent += (size_t)n;
    }
    const char *tail = "\r\n0\r\n\r\n";
    assert(write(sv[1], tail, strlen(tail)) == (ssize_t)strlen(tail));
    shutdown(sv[1], SHUT_WR);

    char read_buf[CWIST_HTTP_READ_BUFFER_SIZE];
    size_t buf_len = 0;
    cwist_http_parse_error_t perr = CWIST_HTTP_PARSE_OK;
    cwist_http_request *req =
        cwist_http_receive_request(sv[0], read_buf, sizeof(read_buf), &buf_len, &perr);
    assert(req != NULL);
    assert(perr == CWIST_HTTP_PARSE_OK);
    assert(req->body != NULL && req->body->size == 16384);
    assert(memcmp(req->body->data, payload, 16384) == 0);
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);

    /* 2. Non-blocking cwist_http_receive_request_nb() with incremental chunks (#1494). */
    cwist_http_async_conn_t conn = {0};
    conn.fd = -1;
    conn.cap = CWIST_HTTP_READ_BUFFER_SIZE;
    conn.rbuf = cwist_alloc(conn.cap);
    assert(conn.rbuf != NULL);
    const char *nb_parts[] = {
        "POST /nb HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello",
        "\r\n6\r\n world\r\n0\r\n\r\n",
    };
    cwist_http_request *nb_req = NULL;
    for (size_t i = 0; i < 2; i++) {
        size_t plen = strlen(nb_parts[i]);
        memcpy(conn.rbuf + conn.len, nb_parts[i], plen);
        conn.len += plen;
        conn.rbuf[conn.len] = '\0';
        cwist_recv_status_t st = cwist_http_receive_request_nb(&conn, &nb_req, &perr);
        if (i == 0) {
            assert(st == CWIST_RECV_NEED_MORE);
            assert(nb_req == NULL);
        } else {
            assert(st == CWIST_RECV_OK);
            assert(nb_req != NULL);
            assert(nb_req->body != NULL && nb_req->body->size == 11);
            assert(memcmp(nb_req->body->data, "hello world", 11) == 0);
        }
    }
    cwist_http_request_destroy(nb_req);
    cwist_free(conn.rbuf);
    printf("Passed 16 KiB single chunk and incremental nb chunked decode.\n");
}

/* #1590: an unfinished async header block is searched once; the next turn
 * resumes where the last one stopped instead of rescanning from byte 0. */
static void test_nb_header_scan_resumes(void) {
    cwist_http_async_conn_t conn = {0};
    conn.fd = -1;
    conn.cap = CWIST_HTTP_READ_BUFFER_SIZE;
    conn.rbuf = cwist_alloc(conn.cap);
    assert(conn.rbuf != NULL);
    cwist_http_parse_error_t perr = CWIST_HTTP_PARSE_OK;
    cwist_http_request *req = NULL;

    /* 1. A head delivered one byte per turn still parses. */
    const char *head = "\r\nGET /trickle HTTP/1.1\r\nHost: h\r\nX-A: 1\r\n\r\n";
    size_t head_len = strlen(head);
    cwist_recv_status_t st = CWIST_RECV_NEED_MORE;
    for (size_t i = 0; i < head_len; i++) {
        conn.rbuf[conn.len++] = head[i];
        conn.rbuf[conn.len] = '\0';
        st = cwist_http_receive_request_nb(&conn, &req, &perr);
        if (i + 1 < head_len) assert(st == CWIST_RECV_NEED_MORE && req == NULL);
    }
    assert(st == CWIST_RECV_OK && req != NULL);
    assert(strcmp(req->path->data, "/trickle") == 0);
    cwist_http_request_destroy(req);
    req = NULL;
    assert(conn.len == 0);

    /* 2. Probe: bytes an earlier turn already searched are not searched
     * again. Overwriting them with a terminator behind the parser's back is
     * not noticed; the old code rescanned from byte 0 and found it. */
    const char *part = "GET /probe HTTP/1.1\r\nHost: h\r\nX-Pad: abcdefgh";
    memcpy(conn.rbuf, part, strlen(part));
    conn.len = strlen(part);
    conn.rbuf[conn.len] = '\0';
    assert(cwist_http_receive_request_nb(&conn, &req, &perr) == CWIST_RECV_NEED_MORE);
    char *pad = strstr(conn.rbuf, "abcdefgh");
    memcpy(pad, "\r\n\r\n", 4);
    conn.rbuf[conn.len++] = 'x';
    conn.rbuf[conn.len] = '\0';
    assert(cwist_http_receive_request_nb(&conn, &req, &perr) == CWIST_RECV_NEED_MORE);
    assert(req == NULL);
    /* Bytes that arrive later are searched, so the real terminator ends it. */
    memcpy(conn.rbuf + conn.len, "\r\n\r\n", 4);
    conn.len += 4;
    conn.rbuf[conn.len] = '\0';
    assert(cwist_http_receive_request_nb(&conn, &req, &perr) == CWIST_RECV_OK);
    assert(req != NULL);
    cwist_http_request_destroy(req);
    cwist_free(conn.rbuf);
    printf("Passed async header scan resume.\n");
}

/* tests/conformance/h1cases.go h1-60, h1-75. */
static void test_request_target_octets(void) {
    printf("Testing request-target octets...\n");
    /* RFC 9112 section 3, RFC 3986 section 2: raw non-ASCII and the
     * backslash are not URI characters, in the path or the query. */
    expect_parse_rejection("GET /caf\xc3\xa9 HTTP/1.1\r\nHost: h\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET /path\\file HTTP/1.1\r\nHost: h\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET /p?a=\\b HTTP/1.1\r\nHost: h\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("GET http://h/\x80 HTTP/1.1\r\nHost: h\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    /* The percent-encoded forms and unencoded "|{}" in a query still pass. */
    cwist_http_request *ok = expect_parse_success(
        "GET /caf%C3%A9/a%5Cb?q=%7C|{x} HTTP/1.1\r\nHost: h\r\n\r\n");
    cwist_http_request_destroy(ok);
    printf("Passed request-target octets.\n");
}

/* tests/conformance/h1cases.go h1-70. */
static void test_duplicate_content_type(void) {
    printf("Testing duplicate Content-Type...\n");
    /* RFC 9110 sections 5.3 and 8.3: two different Content-Type lines. */
    expect_parse_rejection("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 5\r\n"
                           "Content-Type: text/plain\r\nContent-Type: text/html\r\n\r\nhello",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    expect_parse_rejection("POST / HTTP/1.1\r\nHost: h\r\ncontent-type: a/b\r\n"
                           "Content-Length: 0\r\nCONTENT-TYPE: a/b; x=1\r\n\r\n",
                           CWIST_HTTP_PARSE_MALFORMED, 400);
    cwist_http_request *ok =
        expect_parse_success("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 5\r\n"
                             "Content-Type: text/plain\r\nContent-Type: text/plain \r\n\r\nhello");
    assert(strcmp(cwist_http_header_get(ok->headers, "Content-Type"), "text/plain") == 0);
    cwist_http_request_destroy(ok);
    printf("Passed duplicate Content-Type.\n");
}

/* tests/conformance/h1cases.go h1-61. */
static void test_overlong_method(void) {
    printf("Testing overlong method...\n");
    /* RFC 9112 section 3: a method longer than any implemented gets 501
     * before the head is complete, not 431 at the header limit. The writer
     * shuts down, so a receiver that waits for more ends with EOF instead. */
    static const struct {
        const char *raw;
        cwist_http_parse_error_t err;
    } heads[] = {
        {"PROPFINDX", CWIST_HTTP_PARSE_METHOD_NOT_IMPLEMENTED},
        {"\r\n\r\nAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", CWIST_HTTP_PARSE_METHOD_NOT_IMPLEMENTED},
        {"OPTIONS / HTTP/1.1\r\nHost: h\r\n", CWIST_HTTP_PARSE_EOF},
        {"CONNECT", CWIST_HTTP_PARSE_EOF},
        {"GE@AAAAAAAAAAAA", CWIST_HTTP_PARSE_EOF},
    };
    for (size_t i = 0; i < sizeof(heads) / sizeof(heads[0]); i++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        size_t len = strlen(heads[i].raw);
        assert(write(sv[1], heads[i].raw, len) == (ssize_t)len);
        shutdown(sv[1], SHUT_WR);
        char buf[4096] = {0};
        size_t buf_len = 0;
        cwist_http_parse_error_t perr = CWIST_HTTP_PARSE_OK;
        assert(cwist_http_receive_request(sv[0], buf, sizeof(buf), &buf_len, &perr) == NULL);
        assert(perr == heads[i].err);
        close(sv[0]);
        close(sv[1]);
    }
    /* The nonblocking receiver answers the same way. */
    cwist_http_async_conn_t conn = {0};
    conn.fd = -1;
    conn.cap = CWIST_HTTP_READ_BUFFER_SIZE;
    conn.rbuf = cwist_alloc(conn.cap);
    assert(conn.rbuf != NULL);
    cwist_http_request *req = NULL;
    cwist_http_parse_error_t perr = CWIST_HTTP_PARSE_OK;
    memcpy(conn.rbuf, "OPTIONS", 7);
    conn.len = 7;
    conn.rbuf[conn.len] = '\0';
    assert(cwist_http_receive_request_nb(&conn, &req, &perr) == CWIST_RECV_NEED_MORE);
    conn.rbuf[conn.len++] = 'X';
    conn.rbuf[conn.len] = '\0';
    assert(cwist_http_receive_request_nb(&conn, &req, &perr) == CWIST_RECV_FATAL);
    assert(req == NULL && perr == CWIST_HTTP_PARSE_METHOD_NOT_IMPLEMENTED);
    cwist_free(conn.rbuf);
    printf("Passed overlong method.\n");
}

/* tests/conformance/h1cases.go h1-59. */
static void test_expect_continue_with_upgrade(void) {
    printf("Testing Expect: 100-continue with Upgrade...\n");
    /* RFC 9110 section 7.8: with Upgrade and Expect: 100-continue, the 100
     * goes out even though the request has no content, so it precedes any
     * 101. Without Upgrade, a request with no content still gets none. */
    static const char *const upgrade_heads[] = {
        "GET /ws HTTP/1.1\r\nHost: h\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n"
        "Expect: 100-continue\r\n\r\n",
        "GET /ws HTTP/1.1\r\nHost: h\r\nExpect: 100-continue\r\n\r\n",
    };
    for (int async = 0; async < 2; async++) {
        for (size_t i = 0; i < 2; i++) {
            int sv[2];
            assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
            size_t len = strlen(upgrade_heads[i]);
            cwist_http_request *r = NULL;
            cwist_http_parse_error_t perr = CWIST_HTTP_PARSE_OK;
            if (async) {
                cwist_http_async_conn_t ac = {0};
                ac.fd = sv[0];
                ac.cap = CWIST_HTTP_READ_BUFFER_SIZE;
                ac.rbuf = cwist_alloc(ac.cap);
                assert(ac.rbuf != NULL);
                memcpy(ac.rbuf, upgrade_heads[i], len);
                ac.len = len;
                ac.rbuf[ac.len] = '\0';
                assert(cwist_http_receive_request_nb(&ac, &r, &perr) == CWIST_RECV_OK);
                cwist_free(ac.rbuf);
            } else {
                assert(write(sv[1], upgrade_heads[i], len) == (ssize_t)len);
                char buf[4096] = {0};
                size_t buf_len = 0;
                r = cwist_http_receive_request(sv[0], buf, sizeof(buf), &buf_len, &perr);
            }
            assert(r != NULL && perr == CWIST_HTTP_PARSE_OK && r->expect_100_seen);
            cwist_http_request_destroy(r);
            char rbuf[128];
            ssize_t n = recv(sv[1], rbuf, sizeof(rbuf) - 1, MSG_DONTWAIT);
            if (i == 0) {
                assert(n == (ssize_t)strlen("HTTP/1.1 100 Continue\r\n\r\n"));
                rbuf[n] = '\0';
                assert(strcmp(rbuf, "HTTP/1.1 100 Continue\r\n\r\n") == 0);
            } else {
                assert(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
            }
            close(sv[0]);
            close(sv[1]);
        }
    }
    printf("Passed Expect: 100-continue with Upgrade.\n");
}

/* The HTTP/2 and HTTP/3 :path check shares the HTTP/1 request-target
 * octet rule (tests/conformance/pathcases.go h2-08, h3-44). */
static void test_origin_target_octets(void) {
    printf("Testing :path octet rule...\n");
    static const char *const bad[] = {"/caf\xc3\xa9", "/path\\file", "/p?a=\\b", "/\x80",
                                      "/\x7f", "/a b", "/a#b", "/%zz"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        assert(!cwist_http_origin_target_is_valid(bad[i], strlen(bad[i])));
    static const char *const good[] = {"/", "*", "/caf%C3%A9/a%5Cb?q=%7C|{x}", "/~a-b_c.d"};
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++)
        assert(cwist_http_origin_target_is_valid(good[i], strlen(good[i])));
    printf("Passed :path octet rule.\n");
}

/* A "%" not followed by two hex digits is refused on HTTP/1 as on the
 * HTTP/2 and HTTP/3 :path (RFC 3986 section 2.1, RFC 9112 section 3). */
static void test_request_target_escapes(void) {
    printf("Testing request-target percent-escapes...\n");
    static const char *const bad[] = {
        "GET /%zz HTTP/1.1\r\nHost: h\r\n\r\n",
        "GET /a%2 HTTP/1.1\r\nHost: h\r\n\r\n",
        "GET /a?q=100% HTTP/1.1\r\nHost: h\r\n\r\n",
        "GET /a?q=%g1 HTTP/1.1\r\nHost: h\r\n\r\n",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        expect_parse_rejection(bad[i], CWIST_HTTP_PARSE_MALFORMED, 400);
    cwist_http_request *ok =
        expect_parse_success("GET /a%2Fb%7e?q=100%25&r=%aF HTTP/1.1\r\nHost: h\r\n\r\n");
    cwist_http_request_destroy(ok);
    printf("Passed request-target percent-escapes.\n");
}

/* #1867: TE without CL, strict header name/value sanitization, and 413 for
 * oversized chunked request bodies in both blocking and non-blocking paths. */
static void test_r8_framing_sanitization_and_chunked_413(void) {
    printf("Testing TE/CL suppression, header sanitization, and chunked 413...\n");
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    res->status_code = CWIST_HTTP_OK;
    cwist_error_t err = cwist_http_response_header_add(res, "Transfer-Encoding", "chunked");
    assert(cwist_error_is_ok(&err));
    cwist_error_dispose(&err);
    cwist_sstring_assign(res->body, "5\r\nhello\r\n0\r\n\r\n");
    cwist_sstring *wire = cwist_http_stringify_response(res);
    assert(wire != NULL && wire->data != NULL);
    assert(strstr(wire->data, "Transfer-Encoding: chunked\r\n") != NULL);
    assert(strstr(wire->data, "Content-Length:") == NULL);
    cwist_sstring_destroy(wire);

    /* Invalid header names (empty, ':', space, CTL) and CTL values rejected. */
    static const char *const bad_names[] = {"", "X:Bad", "X Bad", "X\tBad", "X\x01" "Bad", ":pseudo"};
    for (size_t i = 0; i < sizeof(bad_names) / sizeof(bad_names[0]); i++) {
        err = cwist_http_header_add(&res->headers, bad_names[i], "ok");
        assert(!cwist_error_is_ok(&err));
        cwist_error_dispose(&err);
        err = cwist_http_response_header_add(res, bad_names[i], "ok");
        assert(!cwist_error_is_ok(&err));
        cwist_error_dispose(&err);
    }
    static const char *const bad_vals[] = {"a\x01" "b", "a\x1f" "b", "a\x7f" "b", "a\r\nb"};
    for (size_t i = 0; i < sizeof(bad_vals) / sizeof(bad_vals[0]); i++) {
        err = cwist_http_response_header_add(res, "X-Test", bad_vals[i]);
        assert(!cwist_error_is_ok(&err));
        cwist_error_dispose(&err);
    }
    /* #1927: cwist_http_header_add() now rejects CTL values upfront, matching
     * cwist_http_response_header_add() and serialize_headers(). */
    err = cwist_http_header_add(&res->headers, "X-Ctrl-Drop", "bad\x01val");
    assert(!cwist_error_is_ok(&err));
    cwist_error_dispose(&err);
    /* Defense-in-depth: outbound serializer also drops CTL values mutated in place. */
    err = cwist_http_header_add(&res->headers, "X-Ctrl-Drop", "ok-val");
    assert(cwist_error_is_ok(&err));
    cwist_error_dispose(&err);
    res->headers->value->data[2] = '\x01';
    wire = cwist_http_stringify_response(res);
    assert(wire != NULL && wire->data != NULL);
    assert(strstr(wire->data, "X-Ctrl-Drop") == NULL);
    cwist_sstring_destroy(wire);
    cwist_http_response_destroy(res);

    /* Oversized chunked request returns CWIST_HTTP_PARSE_BODY_TOO_LARGE (413). */
    char oversized[256];
    snprintf(oversized, sizeof(oversized),
             "POST /up HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n%zx\r\n",
             (size_t)CWIST_HTTP_MAX_BODY_SIZE + 1u);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(write(sv[1], oversized, strlen(oversized)) == (ssize_t)strlen(oversized));
    shutdown(sv[1], SHUT_WR);
    char rbuf[CWIST_HTTP_READ_BUFFER_SIZE];
    size_t rlen = 0;
    cwist_http_parse_error_t perr = CWIST_HTTP_PARSE_OK;
    cwist_http_request *parsed =
        cwist_http_receive_request(sv[0], rbuf, sizeof(rbuf), &rlen, &perr);
    assert(parsed == NULL && perr == CWIST_HTTP_PARSE_BODY_TOO_LARGE);
    close(sv[0]);
    close(sv[1]);

    /* Same for the non-blocking async receiver. */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(write(sv[1], oversized, strlen(oversized)) == (ssize_t)strlen(oversized));
    shutdown(sv[1], SHUT_WR);
    cwist_http_async_conn_t aconn = {0};
    aconn.fd = sv[0];
    assert(cwist_http_async_conn_fill(&aconn) == 0);
    perr = CWIST_HTTP_PARSE_OK;
    cwist_http_request *nb_req = NULL;
    cwist_recv_status_t st = cwist_http_receive_request_nb(&aconn, &nb_req, &perr);
    assert(st == CWIST_RECV_FATAL && nb_req == NULL && perr == CWIST_HTTP_PARSE_BODY_TOO_LARGE);
    cwist_free(aconn.rbuf);
    cwist_free(aconn.obuf);
    close(sv[0]);
    close(sv[1]);
    printf("Passed TE/CL suppression, header sanitization, and chunked 413.\n");
}

static void test_multi_value_query_params(void) {
    printf("Testing multi-value query parameters...\n");

    cwist_query_map *map = cwist_query_map_create();
    assert(map != NULL);
    assert(cwist_query_map_parse_checked(map, "tag=alpha&single=one&tag=beta%20two&tag=gamma") == 0);
    /* Unique key count stays 2 ("tag", "single") while all duplicate values are retained. */
    assert(map->count == 2);
    /* Existing get() semantics remain last-value-wins. */
    assert(strcmp(cwist_query_map_get(map, "tag"), "gamma") == 0);
    assert(strcmp(cwist_query_map_get(map, "single"), "one") == 0);

    /* Query total count with NULL output array. */
    assert(cwist_query_map_get_all(map, "tag", NULL, 0) == 3);
    assert(cwist_query_map_get_all(map, "missing", NULL, 0) == 0);
    assert(cwist_query_map_get_all(NULL, "tag", NULL, 0) == 0);

    /* Retrieve all values in parse order. */
    const char *vals[4] = {0};
    size_t total = cwist_query_map_get_all(map, "tag", vals, 4);
    assert(total == 3);
    assert(strcmp(vals[0], "alpha") == 0);
    assert(strcmp(vals[1], "beta two") == 0);
    assert(strcmp(vals[2], "gamma") == 0);

    /* Truncated output buffer still returns total count without overflowing. */
    const char *small[2] = {0};
    assert(cwist_query_map_get_all(map, "tag", small, 2) == 3);
    assert(strcmp(small[0], "alpha") == 0);
    assert(strcmp(small[1], "beta two") == 0);

    /* Trigger multiple bucket rehashes and verify order + get() remain intact. */
    for (int i = 0; i < 40; i++) {
        char k[16], v[16];
        snprintf(k, sizeof(k), "k%d", i);
        snprintf(v, sizeof(v), "v%d", i);
        cwist_query_map_set(map, k, v);
    }
    assert(strcmp(cwist_query_map_get(map, "tag"), "gamma") == 0);
    total = cwist_query_map_get_all(map, "tag", vals, 4);
    assert(total == 3);
    assert(strcmp(vals[0], "alpha") == 0);
    assert(strcmp(vals[1], "beta two") == 0);
    assert(strcmp(vals[2], "gamma") == 0);

    /* cwist_query_map_set() collapses duplicates to a single value. */
    cwist_query_map_set(map, "tag", "only");
    assert(cwist_query_map_get_all(map, "tag", vals, 4) == 1);
    assert(strcmp(vals[0], "only") == 0);
    assert(strcmp(cwist_query_map_get(map, "tag"), "only") == 0);

    /* cwist_query_map_delete() removes all duplicate values for a key. */
    cwist_query_map_clear(map);
    assert(cwist_query_map_parse_checked(map, "tag=a&tag=b&keep=yes") == 0);
    assert(cwist_query_map_get_all(map, "tag", NULL, 0) == 2);
    cwist_query_map_delete(map, "tag");
    assert(cwist_query_map_get(map, "tag") == NULL);
    assert(cwist_query_map_get_all(map, "tag", NULL, 0) == 0);
    assert(map->count == 1);
    assert(strcmp(cwist_query_map_get(map, "keep"), "yes") == 0);
    cwist_query_map_destroy(map);

    /* End-to-end HTTP request parsing preserves multi-value query params. */
    const char *raw = "GET /search?tag=a&tag=b&tag=c HTTP/1.1\r\nHost: localhost\r\n\r\n";
    cwist_http_request *req = cwist_http_parse_request(raw);
    assert(req != NULL && req->query_params != NULL);
    assert(strcmp(cwist_query_map_get(req->query_params, "tag"), "c") == 0);
    total = cwist_query_map_get_all(req->query_params, "tag", vals, 4);
    assert(total == 3);
    assert(strcmp(vals[0], "a") == 0);
    assert(strcmp(vals[1], "b") == 0);
    assert(strcmp(vals[2], "c") == 0);
    cwist_http_request_destroy(req);

    printf("Passed multi-value query parameters.\n");
}

/* #1927 Findings 4 & 6: serialize_headers() framing consistency, request
 * parser chunked/truncation/size enforcement, and header CTL rejection. */
static void test_r10_framing_parse_and_header_ctl(void) {
    printf("Testing R10 framing, parser, and header CTL hardening...\n");
    char hdr[4096];

    /* 1. stream_mode + caller Content-Length on HTTP/1.1 -> chunked, no CL. */
    {
        cwist_http_response *res = cwist_http_response_create();
        assert(res != NULL);
        cwist_error_t e = cwist_http_header_add(&res->headers, "Content-Length", "5");
        assert(cwist_error_is_ok(&e));
        assert(cwist_http_response_stream_begin(res) == 0);
        assert(cwist_http_response_stream_write(res, "hello", 5) == 0);
        assert(cwist_http_response_stream_end(res) == 0);
        size_t n = cwist_http_serialize_headers(res, hdr, sizeof(hdr) - 1);
        assert(n > 0);
        hdr[n] = '\0';
        assert(strstr(hdr, "Transfer-Encoding: chunked\r\n") != NULL);
        assert(strstr(hdr, "Content-Length:") == NULL);
        cwist_http_response_destroy(res);
    }

    /* 2. Both Transfer-Encoding and Content-Length in res->headers -> TE only. */
    {
        cwist_http_response *res = cwist_http_response_create();
        assert(res != NULL);
        cwist_error_t e1 = cwist_http_header_add(&res->headers, "Content-Length", "5");
        cwist_error_t e2 = cwist_http_header_add(&res->headers, "Transfer-Encoding", "chunked");
        assert(cwist_error_is_ok(&e1) && cwist_error_is_ok(&e2));
        size_t n = cwist_http_serialize_headers(res, hdr, sizeof(hdr) - 1);
        assert(n > 0);
        hdr[n] = '\0';
        assert(strstr(hdr, "Transfer-Encoding: chunked\r\n") != NULL);
        assert(strstr(hdr, "Content-Length:") == NULL);
        cwist_http_response_destroy(res);
    }

    /* 3. HTTP/1.0 strips Transfer-Encoding (RFC 9112 section 6.1). */
    {
        cwist_http_response *res = cwist_http_response_create();
        assert(res != NULL);
        cwist_sstring_assign(res->version, "HTTP/1.0");
        cwist_sstring_assign(res->body, "abc");
        cwist_error_t e = cwist_http_header_add(&res->headers, "Transfer-Encoding", "chunked");
        assert(cwist_error_is_ok(&e));
        size_t n = cwist_http_serialize_headers(res, hdr, sizeof(hdr) - 1);
        assert(n > 0);
        hdr[n] = '\0';
        assert(strstr(hdr, "Transfer-Encoding:") == NULL);
        assert(strstr(hdr, "Content-Length: 3\r\n") != NULL);
        cwist_http_response_destroy(res);
    }

    /* 4. cwist_http_parse_request* decodes chunked bodies & rejects truncated CL. */
    {
        const char *chunked_req =
            "POST /chunk HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
            "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n";
        cwist_http_request *req = cwist_http_parse_request(chunked_req);
        assert(req != NULL);
        assert(req->body->size == 11);
        assert(memcmp(req->body->data, "hello world", 11) == 0);
        assert(req->content_length == 11);
        cwist_http_request_destroy(req);

        const char *bad_chunked =
            "POST /chunk HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
            "5\r\nhel";
        assert(cwist_http_parse_request(bad_chunked) == NULL);

        const char *truncated_cl =
            "POST /trunc HTTP/1.1\r\nHost: localhost\r\nContent-Length: 10\r\n\r\nabc";
        assert(cwist_http_parse_request(truncated_cl) == NULL);
    }

    /* 5. cwist_http_header_add() rejects CTLs 0x01..0x1f (except HTAB). */
    {
        cwist_http_header_node *headers = NULL;
        const char ctl_val[] = {'o', 'k', 0x0b, 'x', '\0'};
        cwist_error_t bad = cwist_http_header_add(&headers, "X-Test", ctl_val);
        assert(!cwist_error_is_ok(&bad));
        cwist_error_dispose(&bad);
        assert(headers == NULL);

        cwist_error_t good = cwist_http_header_add(&headers, "X-Test", "a\tb");
        assert(cwist_error_is_ok(&good));
        cwist_error_dispose(&good);
        assert(headers != NULL);
        cwist_http_header_free_all(headers);
    }

    printf("Passed R10 framing, parser, and header CTL hardening.\n");
}

int main() {
    test_methods();
    test_client_ip_validation();
    test_dual_stack_listener();
    test_accept_socket_dual_stack();
    test_request_lifecycle();
    test_response_lifecycle();
    test_parse_request();
    test_send_response();
    test_header_add_rejects_crlf();
    test_alt_svc_rejects_crlf_and_ctls();
    test_wasm_content_type_detection();
    test_host_header_rules();
    test_cl_te_smuggling_rules();
    test_malformed_request_line();
    test_request_version_rules();
    test_expect_100_continue_flow();
    test_request_target_and_header_hardening();
    test_header_field_count_limit();
    test_uri_too_long();
    test_http10_streaming_and_date();
    test_head_response_headers_only();
    test_no_content_statuses();
    test_response_header_overflow();
    test_error_response_long_message();
    test_null_pointer_body();
    test_chunked_16kib_and_nb_incremental();
    test_nb_header_scan_resumes();
    test_request_target_octets();
    test_duplicate_content_type();
    test_overlong_method();
    test_expect_continue_with_upgrade();
    test_origin_target_octets();
    test_request_target_escapes();
    test_r8_framing_sanitization_and_chunked_413();
    test_multi_value_query_params();
    test_r10_framing_parse_and_header_ctl();
    printf("All HTTP tests passed!\n");
    return 0;
}
