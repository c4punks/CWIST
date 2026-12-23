/**
 * @file test_http_client.c
 * @brief Loopback tests for cwist_http_client against a real CWIST server.
 *
 * A forked child runs a plain-HTTP CWIST server (classic mode, one worker)
 * on a free loopback port; the parent drives it through
 * cwist_http_client_request(). Failures are counted instead of asserted so
 * the server is always stopped and the client always destroyed.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/shutdown.h>
#include "../src/net/http/http_client.c"
#include <assert.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif

#define HELLO_BODY "hello from cwist"
#define REDIRECT_BODY "redirecting"
#define LARGE_POST_LEN 20000
#define CLOSED_PORT_TIMEOUT_MS 2000

static int g_failures = 0;
#ifdef CWIST_TEST_WRAP
static int fail_body_assign;
static int fail_header;
cwist_error_t __real_cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                           const char *value);
cwist_error_t __wrap_cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                           const char *value) {
    if (fail_header) return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_http_header_add(head, key, value);
}

cwist_error_t __real_cwist_sstring_assign_len(cwist_sstring *str, const char *data, size_t len);
cwist_error_t __wrap_cwist_sstring_assign_len(cwist_sstring *str, const char *data, size_t len) {
    if (fail_body_assign) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_RESIZE_TOO_LARGE;
        return err;
    }
    return __real_cwist_sstring_assign_len(str, data, len);
}
#endif

#define CHECK(cond, ...)                                         \
    do {                                                         \
        if (!(cond)) {                                           \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                        \
            fputc('\n', stderr);                                 \
            g_failures++;                                        \
        }                                                        \
    } while (0)

/* Print a test's pass line only if it added no failures. */
static void report(int failures_before, const char *what) {
    if (g_failures == failures_before) printf("Passed %s\n", what);
}

/* --- server side --------------------------------------------------------- */

static void hello_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    /* Not 200, so the test proves the status comes from the handler. */
    res->status_code = CWIST_HTTP_ACCEPTED;
    cwist_http_header_add(&res->headers, "X-Cwist-Test", "hello");
    cwist_http_header_add(&res->headers, "X-Empty", "");
    cwist_sstring_assign(res->body, HELLO_BODY);
}

static void echo_handler(cwist_http_request *req, cwist_http_response *res) {
    size_t len = (req->body && req->body->data) ? req->body->size : 0;
    char prefix[32];
    snprintf(prefix, sizeof(prefix), "len=%zu;", len);
    res->status_code = CWIST_HTTP_CREATED;
    cwist_sstring_assign(res->body, prefix);
    if (len) cwist_sstring_append_len(res->body, req->body->data, len);
}

static void redirect_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_FOUND;
    cwist_http_header_add(&res->headers, "Location", "/hello");
    cwist_sstring_assign(res->body, REDIRECT_BODY);
}

static void see_other_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_SEE_OTHER;
    cwist_http_header_add(&res->headers, "Location", "/hello");
}

static int redirect_loop_count;

static void redirect_loop_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    redirect_loop_count++;
    if (redirect_loop_count >= 12) {
        res->status_code = CWIST_HTTP_ACCEPTED;
        cwist_sstring_assign(res->body, "done");
        return;
    }
    res->status_code = CWIST_HTTP_FOUND;
    cwist_http_header_add(&res->headers, "Location", "/loop");
}

static void query_handler(cwist_http_request *req, cwist_http_response *res) {
    struct timespec delay = {0, 15000000L};
    nanosleep(&delay, NULL);
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, req->query && req->query->data ? req->query->data : "");
}

static void large_header_handler(cwist_http_request *req, cwist_http_response *res) {
    const char *value = cwist_http_header_get(req->headers, "X-Large-Header");
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, value ? value : "missing");
}

static void put_see_other_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_SEE_OTHER;
    cwist_http_header_add(&res->headers, "Location", "/hello");
}

static void run_server(int port) {
#if defined(__linux__)
    /* Never outlive the test process, even if it aborts before cleanup. */
    prctl(PR_SET_PDEATHSIG, SIGKILL);
#endif
    setenv("CWIST_C1M_MODE", "0", 1);
    setenv("CWIST_WORKERS", "1", 1);
    cwist_app *app = cwist_app_create();
    if (!app) _exit(1);
    cwist_app_get(app, "/hello", hello_handler);
    cwist_app_post(app, "/echo", echo_handler);
    cwist_app_put(app, "/put-echo", echo_handler);
    cwist_app_put(app, "/put-see-other", put_see_other_handler);
    cwist_app_get(app, "/get-echo", echo_handler);
    cwist_app_get(app, "/redirect", redirect_handler);
    cwist_app_post(app, "/see-other", see_other_handler);
    cwist_app_get(app, "/loop", redirect_loop_handler);
    cwist_app_get(app, "/query", query_handler);
    cwist_app_get(app, "/large-header", large_header_handler);
    g_cwist_drain_timeout_sec = 1;
    int rc = cwist_app_listen(app, port);
    cwist_app_destroy(app);
    _exit(rc == 0 ? 0 : 1);
}

/* --- process and socket helpers ------------------------------------------ */

/* Ask the kernel for an unused loopback port. Nothing listens on it once
 * this returns, which is also what the closed-port test relies on. */
static int pick_free_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = 0};
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    int port = -1;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
        getsockname(fd, (struct sockaddr *)&addr, &len) == 0) {
        port = ntohs(addr.sin_port);
    }
    close(fd);
    return port;
}

static int can_connect(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 0;
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int ok = connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0;
    close(fd);
    return ok;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Poll until the server accepts connections; fail fast if the child died
 * (for example because another process took the port first). */
static int wait_for_server(pid_t pid, int port) {
    for (int i = 0; i < 200; i++) {
        int status = 0;
        if (waitpid(pid, &status, WNOHANG) == pid) {
            fprintf(stderr, "FAIL: server exited during startup (status=%d)\n", status);
            return -1;
        }
        if (can_connect(port)) return 0;
        sleep_ms(25);
    }
    fprintf(stderr, "FAIL: server did not accept connections on port %d\n", port);
    return -1;
}

static int stop_server(pid_t pid) {
    if (kill(pid, SIGTERM) < 0 && errno != ESRCH) perror("kill SIGTERM");
    int status = 0;
    pid_t reaped = 0;
    for (int i = 0; i < 100; i++) {
        reaped = waitpid(pid, &status, WNOHANG);
        if (reaped < 0 && errno == ECHILD) return 0;
        if (reaped == pid || (reaped < 0 && errno != EINTR)) break;
        sleep_ms(50);
    }
    if (reaped != pid) {
        fprintf(stderr, "FAIL: server did not exit after SIGTERM, sending SIGKILL\n");
        kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        return 1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "FAIL: server exited abnormally (status=%d)\n", status);
        return 1;
    }
    return 0;
}

/* --- client-side checks -------------------------------------------------- */

static bool body_equals(const cwist_http_response *res, const char *want, size_t want_len) {
    size_t len = (res->body && res->body->data) ? res->body->size : 0;
    return len == want_len && (want_len == 0 || memcmp(res->body->data, want, want_len) == 0);
}

static cwist_http_response *request(cwist_http_client *client, const char *url,
                                    cwist_http_method_t method, const char *body, size_t body_len) {
    cwist_http_response *res = NULL;
    cwist_error_t err = cwist_http_client_request(client, url, method, NULL, body, body_len, &res);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    CHECK(ok, "request to %s reported an error", url);
    CHECK(ok == (res != NULL), "request to %s: response pointer does not match the result", url);
    if (!ok && res) {
        cwist_http_response_destroy(res);
        res = NULL;
    }
    return res;
}

#ifdef CWIST_TEST_WRAP
static void test_body_allocation_failure(cwist_http_client *client, const char *base) {
    int before = g_failures;
    char url[128];
    snprintf(url, sizeof(url), "%s/hello", base);
    fail_body_assign = 1;
    cwist_http_response *res = NULL;
    cwist_error_t err = cwist_http_client_request(client, url, CWIST_HTTP_GET, NULL, NULL, 0, &res);
    CHECK(!cwist_error_is_ok(&err), "response body allocation failure was reported as success");
    CHECK(res == NULL, "response body allocation failure returned a partial response");
    cwist_error_dispose(&err);
    if (res) cwist_http_response_destroy(res);
    fail_body_assign = 0;
    report(before, "response body allocation failure is propagated");
}
#endif

static void test_file_head_content_length(cwist_http_client *client) {
    int before = g_failures;
    char path[] = "/tmp/cwist-http-head-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0, "mkstemp for HEAD fixture failed");
    if (fd < 0) return;
    CHECK(write(fd, "abc", 3) == 3, "HEAD fixture write failed");
    close(fd);
    CHECK(cwist_http_client_set_file_root(client, "/tmp") == 0, "setting file root failed");
    char url[256];
    snprintf(url, sizeof(url), "file://%s", path);
    cwist_http_response *res = request(client, url, CWIST_HTTP_HEAD, NULL, 0);
    if (res) {
        const char *len = cwist_http_header_get(res->headers, "Content-Length");
        CHECK(len && strcmp(len, "3") == 0, "HEAD: Content-Length is missing or wrong");
        CHECK(body_equals(res, "", 0), "HEAD returned a body");
        cwist_http_response_destroy(res);
    }
#ifdef CWIST_TEST_WRAP
    fail_header = 1;
    res = NULL;
    cwist_error_t err = cwist_http_client_request(client, url, CWIST_HTTP_HEAD, NULL, NULL, 0, &res);
    fail_header = 0;
    CHECK(!cwist_error_is_ok(&err), "file response header allocation failure was reported as success");
    cwist_error_dispose(&err);
    CHECK(res == NULL, "file response header allocation failure returned a partial response");
    if (res) cwist_http_response_destroy(res);
#endif
    unlink(path);
    report(before, "file HEAD includes Content-Length");
}

typedef struct {
    cwist_http_client *client;
    const char *base;
    int ok;
} shared_client_arg;

static void *shared_client_worker(void *arg) {
    shared_client_arg *a = arg;
    char url[128];
    snprintf(url, sizeof(url), "%s/hello", a->base);
    for (int i = 0; i < 20; i++) {
        cwist_http_response *res = NULL;
        cwist_error_t err =
            cwist_http_client_request(a->client, url, CWIST_HTTP_GET, NULL, NULL, 0, &res);
        if (cwist_error_is_ok(&err) && res && res->status_code == CWIST_HTTP_ACCEPTED &&
            body_equals(res, HELLO_BODY, strlen(HELLO_BODY)))
            a->ok++;
        cwist_error_dispose(&err);
        if (res) cwist_http_response_destroy(res);
    }
    return NULL;
}

/* #997: one client shared by several threads; requests are serialized. */
static void test_shared_client_threads(cwist_http_client *client, const char *base) {
    int before = g_failures;
    pthread_t threads[4];
    shared_client_arg args[4];
    for (int i = 0; i < 4; i++) {
        args[i] = (shared_client_arg){client, base, 0};
        CHECK(pthread_create(&threads[i], NULL, shared_client_worker, &args[i]) == 0,
              "shared client: pthread_create failed");
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(threads[i], NULL);
        CHECK(args[i].ok == 20, "shared client: thread %d got %d/20 good responses", i, args[i].ok);
    }
    report(before, "one client shared by four threads");
}

static void test_get(cwist_http_client *client, const char *base) {
    int before = g_failures;
    char url[128];
    snprintf(url, sizeof(url), "%s/hello", base);
    cwist_http_response *res = request(client, url, CWIST_HTTP_GET, NULL, 0);
    if (!res) return;
    CHECK(res->status_code == CWIST_HTTP_ACCEPTED, "GET: status %d, want 202",
          (int)res->status_code);
    CHECK(body_equals(res, HELLO_BODY, strlen(HELLO_BODY)), "GET: unexpected body");
    const char *h = cwist_http_header_get(res->headers, "X-Cwist-Test");
    CHECK(h && strcmp(h, "hello") == 0, "GET: handler header missing");
    const char *empty = cwist_http_header_get(res->headers, "X-Empty");
    CHECK(empty && strcmp(empty, "") == 0, "GET: empty response header missing");
    cwist_http_response_destroy(res);
    report(before, "GET status, body and header");
}

static void post_and_expect_echo(cwist_http_client *client, const char *url, const char *body,
                                 size_t body_len) {
    cwist_http_response *res = request(client, url, CWIST_HTTP_POST, body, body_len);
    if (!res) return;
    CHECK(res->status_code == CWIST_HTTP_CREATED, "POST: status %d, want 201",
          (int)res->status_code);
    char prefix[32];
    int plen = snprintf(prefix, sizeof(prefix), "len=%zu;", body_len);
    size_t got = (res->body && res->body->data) ? res->body->size : 0;
    CHECK(got == (size_t)plen + body_len, "POST: echoed %zu bytes, want %zu", got,
          (size_t)plen + body_len);
    if (got == (size_t)plen + body_len) {
        CHECK(memcmp(res->body->data, prefix, (size_t)plen) == 0,
              "POST: server saw a different body length");
        CHECK(memcmp(res->body->data + plen, body, body_len) == 0,
              "POST: server saw different body bytes");
    }
    cwist_http_response_destroy(res);
}

static void test_get_with_body_preserves_method(cwist_http_client *client, const char *base) {
    int before = g_failures;
    char url[128];
    snprintf(url, sizeof(url), "%s/get-echo", base);
    cwist_http_response *res = request(client, url, CWIST_HTTP_GET, "x", 1);
    if (res) {
        CHECK(res->status_code == CWIST_HTTP_CREATED,
              "GET with body changed the method or returned %d", (int)res->status_code);
        CHECK(body_equals(res, "len=1;x", 7), "GET with body: wrong echoed body");
        cwist_http_response_destroy(res);
    }
    report(before, "GET with body preserves the method");
}

static void test_redirect_limit(cwist_http_client *client, const char *base) {
    int before = g_failures;
    char url[128];
    snprintf(url, sizeof(url), "%s/loop", base);
    redirect_loop_count = 0;
    cwist_http_response *res = NULL;
    cwist_error_t err = cwist_http_client_request(client, url, CWIST_HTTP_GET, NULL, NULL, 0, &res);
    CHECK(!cwist_error_is_ok(&err), "redirect loop exceeded the configured limit");
    CHECK(res == NULL, "redirect loop unexpectedly returned a response");
    if (res) cwist_http_response_destroy(res);
    cwist_error_dispose(&err);
    report(before, "redirect limit survives easy-handle reset");
}

static void test_post(cwist_http_client *client, const char *base) {
    int before = g_failures;
    char url[128];
    snprintf(url, sizeof(url), "%s/echo", base);

    const char *small = "name=cwist&note=a b+c%20d";
    post_and_expect_echo(client, url, small, strlen(small));

    /* Large enough to arrive in several reads on the server side. */
    static char large[LARGE_POST_LEN];
    for (size_t i = 0; i < sizeof(large); i++) large[i] = (char)('a' + (i * 31) % 26);
    post_and_expect_echo(client, url, large, sizeof(large));

    /* #955: a POST without a body sends an empty body; libcurl must not
     * fall back to reading the process's stdin. */
    int fds[2];
    int saved_stdin = dup(STDIN_FILENO);
    if (saved_stdin >= 0 && pipe(fds) == 0) {
        static const char secret[] = "SECRET-FROM-STDIN\n";
        CHECK(write(fds[1], secret, sizeof(secret) - 1) == (ssize_t)(sizeof(secret) - 1),
              "POST: pipe write failed");
        close(fds[1]);
        dup2(fds[0], STDIN_FILENO);
        close(fds[0]);
        post_and_expect_echo(client, url, "", 0);
        dup2(saved_stdin, STDIN_FILENO);
    }
    if (saved_stdin >= 0) close(saved_stdin);
    report(before, "POST body reaches the handler");
}

static void test_redirect_followed(cwist_http_client *client, const char *base) {
    int before = g_failures;
    char url[128];
    snprintf(url, sizeof(url), "%s/redirect", base);
    cwist_http_client_set_follow_redirects(client, 1);
    cwist_http_response *res = request(client, url, CWIST_HTTP_GET, NULL, 0);
    if (!res) return;
    CHECK(res->status_code == CWIST_HTTP_ACCEPTED, "follow: status %d, want the target's 202",
          (int)res->status_code);
    CHECK(body_equals(res, HELLO_BODY, strlen(HELLO_BODY)), "follow: body is not the target's");
    /* Headers must describe the final response only, not the 302 hop. */
    CHECK(cwist_http_header_get(res->headers, "Location") == NULL,
          "follow: Location from the redirect hop leaked into the final response");
    int content_length_headers = 0;
    for (cwist_http_header_node *n = res->headers; n; n = n->next) {
        if (n->key && n->key->data && strcasecmp(n->key->data, "Content-Length") == 0) {
            content_length_headers++;
        }
    }
    CHECK(content_length_headers == 1, "follow: %d Content-Length headers, want 1",
          content_length_headers);
    cwist_http_response_destroy(res);

    snprintf(url, sizeof(url), "%s/see-other", base);
    res = request(client, url, CWIST_HTTP_POST, "payload", 7);
    if (res) {
        CHECK(res->status_code == CWIST_HTTP_ACCEPTED,
              "303 redirect did not switch POST to GET: status %d", (int)res->status_code);
        CHECK(body_equals(res, HELLO_BODY, strlen(HELLO_BODY)),
              "303 redirect did not reach the GET target");
        cwist_http_response_destroy(res);
    }
    report(before, "redirect following enabled");
}

static void test_redirect_not_followed(cwist_http_client *client, const char *base) {
    int before = g_failures;
    char url[128];
    snprintf(url, sizeof(url), "%s/redirect", base);
    cwist_http_client_set_follow_redirects(client, 0);
    cwist_http_response *res = request(client, url, CWIST_HTTP_GET, NULL, 0);
    cwist_http_client_set_follow_redirects(client, 1);
    if (!res) return;
    CHECK(res->status_code == CWIST_HTTP_FOUND, "no-follow: status %d, want 302",
          (int)res->status_code);
    const char *loc = cwist_http_header_get(res->headers, "Location");
    CHECK(loc && strcmp(loc, "/hello") == 0, "no-follow: Location header missing or wrong");
    CHECK(body_equals(res, REDIRECT_BODY, strlen(REDIRECT_BODY)),
          "no-follow: body is not the redirect handler's");
    cwist_http_response_destroy(res);
    report(before, "redirect following disabled");
}

static void test_custom_headers_not_forwarded_on_redirect(cwist_http_client *client,
                                                          const char *base) {
    int before = g_failures;
    char url[128];
    snprintf(url, sizeof(url), "%s/redirect", base);
    cwist_http_header_node *headers = NULL;
    cwist_http_header_add(&headers, "X-Api-Key", "secret");
    cwist_http_response *res = NULL;
    cwist_error_t err =
        cwist_http_client_request(client, url, CWIST_HTTP_GET, headers, NULL, 0, &res);
    CHECK(cwist_error_is_ok(&err), "custom-header redirect request failed");
    cwist_error_dispose(&err);
    cwist_http_header_free_all(headers);
    if (res) {
        CHECK(res->status_code == CWIST_HTTP_FOUND,
              "custom-header request followed a redirect and could forward credentials");
        cwist_http_response_destroy(res);
    }

    /* Benign standard headers (Accept, X-Request-Id) keep redirect following active (#1868). */
    headers = NULL;
    cwist_http_header_add(&headers, "Accept", "application/json");
    cwist_http_header_add(&headers, "X-Request-Id", "req-123");
    res = NULL;
    err = cwist_http_client_request(client, url, CWIST_HTTP_GET, headers, NULL, 0, &res);
    CHECK(cwist_error_is_ok(&err), "benign-header redirect request failed");
    cwist_error_dispose(&err);
    cwist_http_header_free_all(headers);
    if (res) {
        CHECK(res->status_code == CWIST_HTTP_ACCEPTED,
              "benign-header request failed to follow redirect: status %d", (int)res->status_code);
        CHECK(body_equals(res, HELLO_BODY, strlen(HELLO_BODY)),
              "benign-header redirect body mismatch");
        cwist_http_response_destroy(res);
    }

    /* PUT uses native upload (no CUSTOMREQUEST), so PUT + 303 downgrades to GET (#1868). */
    snprintf(url, sizeof(url), "%s/put-echo", base);
    res = request(client, url, CWIST_HTTP_PUT, "putdata", 7);
    if (res) {
        CHECK(res->status_code == CWIST_HTTP_CREATED, "PUT echo: status %d", (int)res->status_code);
        CHECK(body_equals(res, "len=7;putdata", 13), "PUT echo: body mismatch");
        cwist_http_response_destroy(res);
    }
    snprintf(url, sizeof(url), "%s/put-see-other", base);
    res = request(client, url, CWIST_HTTP_PUT, "putdata", 7);
    if (res) {
        CHECK(res->status_code == CWIST_HTTP_ACCEPTED,
              "PUT 303 redirect did not downgrade to GET: status %d", (int)res->status_code);
        CHECK(body_equals(res, HELLO_BODY, strlen(HELLO_BODY)),
              "PUT 303 redirect did not reach GET target");
        cwist_http_response_destroy(res);
    }
    report(before, "custom headers and PUT redirect downgrade");
}

static void test_bdr_query_isolation(cwist_http_client *client, const char *base) {
    int before = g_failures;
    char url[128];
    for (int i = 0; i < 2; i++) {
        snprintf(url, sizeof(url), "%s/query?user=alice", base);
        cwist_http_response *res = request(client, url, CWIST_HTTP_GET, NULL, 0);
        if (res) {
            CHECK(body_equals(res, "user=alice", strlen("user=alice")),
                  "BDR query: first response was not cached correctly");
            cwist_http_response_destroy(res);
        }
    }
    snprintf(url, sizeof(url), "%s/query?user=bob", base);
    cwist_http_response *res = request(client, url, CWIST_HTTP_GET, NULL, 0);
    if (res) {
        CHECK(body_equals(res, "user=bob", strlen("user=bob")),
              "BDR query: response for alice leaked into bob's request");
        cwist_http_response_destroy(res);
    }
    report(before, "BDR isolates query-string responses");
}

static void test_large_request_header(cwist_http_client *client, const char *base) {
    int before = g_failures;
    char url[128];
    snprintf(url, sizeof(url), "%s/large-header", base);
    size_t len = 5000;
    char *value = malloc(len + 1);
    CHECK(value != NULL, "large header allocation failed");
    if (!value) return;
    for (size_t i = 0; i < len; i++) value[i] = (char)('a' + i % 26);
    value[len] = '\0';
    cwist_http_header_node *headers = NULL;
    cwist_error_t header_err = cwist_http_header_add(&headers, "X-Large-Header", value);
    CHECK(cwist_error_is_ok(&header_err), "large header could not be created");
    cwist_error_dispose(&header_err);

    cwist_http_response *res = NULL;
    cwist_error_t err =
        cwist_http_client_request(client, url, CWIST_HTTP_GET, headers, NULL, 0, &res);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    CHECK(ok, "large request header failed the transfer");
    if (res) {
        CHECK(body_equals(res, value, len), "large request header was truncated or dropped");
        cwist_http_response_destroy(res);
    }
    cwist_http_header_free_all(headers);
    free(value);
    report(before, "large request header arrives intact");
}

static void test_closed_port(cwist_http_client *client) {
    int before = g_failures;
    int port = pick_free_port();
    CHECK(port > 0, "could not pick a closed port");
    if (port <= 0) return;
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/hello", port);

    cwist_http_client_set_timeout_ms(client, CLOSED_PORT_TIMEOUT_MS);
    cwist_http_client_set_timeout_ms(client, -1); /* Invalid values keep the prior timeout. */
    cwist_http_response *res = NULL;
    long start = now_ms();
    cwist_error_t err = cwist_http_client_request(client, url, CWIST_HTTP_GET, NULL, NULL, 0, &res);
    long elapsed = now_ms() - start;
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);

    CHECK(!ok, "request to closed port %d reported success", port);
    CHECK(res == NULL, "request to closed port returned a response");
    /* Refused connections fail at once; the bound is the configured
     * timeout plus scheduling slack, never the 30 s default. */
    CHECK(elapsed < CLOSED_PORT_TIMEOUT_MS + 1000, "closed port took %ld ms to fail", elapsed);
    if (res) cwist_http_response_destroy(res);
    if (g_failures == before) {
        printf("Passed closed port fails without hanging (%ld ms)\n", elapsed);
    }
}

static void test_file_scheme(cwist_http_client *client) {
    int before = g_failures;
    char path[] = "cwist-http-file-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0, "mkstemp failed");
    if (fd < 0) return;
    const char payload[] = "file-body";
    CHECK(write(fd, payload, sizeof(payload) - 1) == (ssize_t)(sizeof(payload) - 1),
          "could not write file fixture");
    close(fd);

    char cwd[512];
    assert(getcwd(cwd, sizeof(cwd)) != NULL);
    char url[1024];
    snprintf(url, sizeof(url), "file://%s/%s", cwd, path);
    /* Check the default on a fresh client: test_file_head_content_length()
     * already set a /tmp file root on the shared one, so this check used to
     * fail (and leak the response) whenever the tree lived under /tmp. */
    cwist_http_response *res = NULL;
    cwist_error_t err;
    cwist_http_client *fresh = cwist_http_client_create();
    CHECK(fresh != NULL, "cwist_http_client_create failed");
    if (fresh) {
        err = cwist_http_client_request(fresh, url, CWIST_HTTP_GET, NULL, NULL, 0, &res);
        CHECK(!cwist_error_is_ok(&err) && res == NULL, "file URL was enabled by default");
        cwist_error_dispose(&err);
        if (res) cwist_http_response_destroy(res);
        res = NULL;
        cwist_http_client_destroy(fresh);
    }
    CHECK(cwist_http_client_set_file_root(client, cwd) == 0, "could not enable the file root");

    res = request(client, url, CWIST_HTTP_GET, NULL, 0);
    if (res) {
        CHECK(res->status_code == CWIST_HTTP_OK, "file GET: status %d", (int)res->status_code);
        CHECK(body_equals(res, payload, sizeof(payload) - 1), "file GET: wrong body");
        cwist_http_response_destroy(res);
    }
    res = request(client, url, CWIST_HTTP_HEAD, NULL, 0);
    if (res) {
        CHECK(res->status_code == CWIST_HTTP_OK && res->body && res->body->size == 0,
              "file HEAD: expected an empty body");
        cwist_http_response_destroy(res);
    }

    res = NULL;
    err = cwist_http_client_request(client, url, CWIST_HTTP_POST, NULL, "x", 1, &res);
    CHECK(!cwist_error_is_ok(&err) && res == NULL, "file POST was not rejected");
    cwist_error_dispose(&err);
    err = cwist_http_client_request(client, "file://example.com/tmp/a", CWIST_HTTP_GET, NULL, NULL,
                                    0, &res);
    CHECK(!cwist_error_is_ok(&err) && res == NULL, "remote file authority was not rejected");
    cwist_error_dispose(&err);
    err = cwist_http_client_request(client, "file:///etc/hostname", CWIST_HTTP_GET, NULL, NULL, 0,
                                    &res);
    CHECK(!cwist_error_is_ok(&err) && res == NULL, "file root escape was not rejected");
    cwist_error_dispose(&err);
    err = cwist_http_client_request(client, "gopher://example.com/", CWIST_HTTP_GET, NULL, NULL, 0,
                                    &res);
    CHECK(!cwist_error_is_ok(&err) && res == NULL, "non-HTTP protocol was not rejected");
    cwist_error_dispose(&err);
    CHECK(cwist_http_client_set_file_root(client, NULL) == 0, "could not disable the file root");
    err = cwist_http_client_request(client, url, CWIST_HTTP_GET, NULL, NULL, 0, &res);
    CHECK(!cwist_error_is_ok(&err) && res == NULL, "disabled file root still allowed a request");
    cwist_error_dispose(&err);
    if (res) cwist_http_response_destroy(res);
    unlink(path);
    report(before, "file scheme is opt-in and root-confined");
}

static void test_status_line_is_length_delimited(void) {
    int before = g_failures;
    char status[12];
    memcpy(status, "HTTP/1.1 200", sizeof(status));
    response_headers_t headers = {0};
    CHECK(header_callback(status, 1, sizeof(status), &headers) == sizeof(status),
          "status line: callback did not consume the complete buffer");
    CHECK(headers.status_code == 200, "status line: status %ld, want 200", headers.status_code);
    CHECK(headers.headers == NULL, "status line: unexpected response headers");
    report(before, "length-delimited status line");
}

static void test_body_len_overflow(cwist_http_client *client) {
    int f0 = g_failures;
    cwist_http_header_node *headers = NULL;
    cwist_http_header_add(&headers, "X-Test", "1");
    cwist_http_response *res = NULL;
    const char dummy = 'x';
    cwist_error_t err = cwist_http_client_request(client, "http://127.0.0.1:1/overflow",
                                                  CWIST_HTTP_POST, headers, &dummy,
                                                  (size_t)INT64_MAX + 1u, &res);
    CHECK(err.error.err_i16 != 0, "body_len > INT64_MAX should fail");
    CHECK(res == NULL, "response should stay NULL on body_len overflow");
    cwist_http_header_free_all(headers);
    printf("[%s] body_len > INT64_MAX rejected (#1731)\n", g_failures == f0 ? "PASS" : "FAIL");
}

static void test_connect_timeout_proxy_and_client_cert(cwist_http_client *client,
                                                       const char *base) {
    int f0 = g_failures;

    /* Connect timeout: negative ignored, positive applied and survives reset. */
    cwist_http_client_set_connect_timeout_ms(NULL, 1000);
    cwist_http_client_set_connect_timeout_ms(client, -50);
    CHECK(client->connect_timeout_ms == 0, "negative connect_timeout_ms ignored");
    cwist_http_client_set_connect_timeout_ms(client, 2000);
    CHECK(client->connect_timeout_ms == 2000, "connect_timeout_ms stored");

    char url[128];
    snprintf(url, sizeof(url), "%s/hello", base);
    cwist_http_response *res = NULL;
    cwist_error_t err = cwist_http_client_request(client, url, CWIST_HTTP_GET, NULL, NULL, 0, &res);
    CHECK(err.error.err_i16 == 0 && res && res->status_code == CWIST_HTTP_ACCEPTED,
          "GET with connect_timeout_ms succeeded");
    if (res) cwist_http_response_destroy(res);
    cwist_http_client_set_connect_timeout_ms(client, 0);

    /* Proxy configuration validation + live routing effect. */
    CHECK(cwist_http_client_set_proxy(NULL, "http://127.0.0.1:8080").error.err_i16 == -1,
          "NULL client rejected by set_proxy");
    CHECK(cwist_http_client_set_proxy(client, "").error.err_i16 == -1,
          "empty proxy URL rejected");
    CHECK(cwist_http_client_set_proxy(client, "http://127.0.0.1:8080\r\nX: 1").error.err_i16 == -1,
          "CRLF in proxy URL rejected");
    CHECK(cwist_http_client_set_proxy(client, "http://127.0.0.1:8080\n").error.err_i16 == -1,
          "LF in proxy URL rejected");

    int closed_proxy_port = pick_free_port();
    CHECK(closed_proxy_port > 0, "picked free port for closed proxy test");
    char proxy_url[64];
    snprintf(proxy_url, sizeof(proxy_url), "http://127.0.0.1:%d", closed_proxy_port);
    CHECK(cwist_http_client_set_proxy(client, proxy_url).error.err_i16 == 0,
          "valid proxy URL accepted");
    CHECK(client->proxy_url && strcmp(client->proxy_url, proxy_url) == 0,
          "proxy_url persisted on client");

    /* With proxy pointing to a closed port, request to live server must fail. */
    res = NULL;
    err = cwist_http_client_request(client, url, CWIST_HTTP_GET, NULL, NULL, 0, &res);
    CHECK(err.error.err_i16 != 0 && res == NULL, "request through closed proxy failed");
    if (res) cwist_http_response_destroy(res);

    /* Clearing proxy restores direct connectivity. */
    CHECK(cwist_http_client_set_proxy(client, NULL).error.err_i16 == 0, "clear proxy succeeded");
    CHECK(client->proxy_url == NULL, "proxy_url cleared");
    res = NULL;
    err = cwist_http_client_request(client, url, CWIST_HTTP_GET, NULL, NULL, 0, &res);
    CHECK(err.error.err_i16 == 0 && res && res->status_code == CWIST_HTTP_ACCEPTED,
          "GET after clearing proxy succeeded");
    if (res) cwist_http_response_destroy(res);

    /* Client certificate / mTLS configuration validation. */
    CHECK(cwist_http_client_set_client_cert(NULL, "/tmp/c.pem", "/tmp/k.pem").error.err_i16 == -1,
          "NULL client rejected by set_client_cert");
    CHECK(cwist_http_client_set_client_cert(client, NULL, "/tmp/k.pem").error.err_i16 == -1,
          "key without cert rejected");
    CHECK(cwist_http_client_set_client_cert(client, "", "/tmp/k.pem").error.err_i16 == -1,
          "empty cert path rejected");
    CHECK(cwist_http_client_set_client_cert(client, "/tmp/c.pem", "").error.err_i16 == -1,
          "empty key path rejected");
    CHECK(cwist_http_client_set_client_cert(client, "/tmp/c\r\n.pem", NULL).error.err_i16 == -1,
          "CRLF in cert path rejected");
    CHECK(cwist_http_client_set_client_cert(client, "/tmp/c.pem", "/tmp/k\n.pem").error.err_i16 ==
              -1,
          "LF in key path rejected");

    CHECK(cwist_http_client_set_client_cert(client, "/tmp/client.pem", "/tmp/client.key")
              .error.err_i16 == 0,
          "cert + key accepted");
    CHECK(client->client_cert_path && strcmp(client->client_cert_path, "/tmp/client.pem") == 0 &&
              client->client_key_path && strcmp(client->client_key_path, "/tmp/client.key") == 0,
          "cert and key stored");

    CHECK(cwist_http_client_set_client_cert(client, "/tmp/combined.pem", NULL).error.err_i16 == 0,
          "combined cert-only PEM accepted");
    CHECK(client->client_cert_path && strcmp(client->client_cert_path, "/tmp/combined.pem") == 0 &&
              client->client_key_path == NULL,
          "key cleared when replaced by combined PEM");

    CHECK(cwist_http_client_set_client_cert(client, NULL, NULL).error.err_i16 == 0,
          "clear client cert succeeded");
    CHECK(client->client_cert_path == NULL && client->client_key_path == NULL,
          "cert and key cleared");

    report(f0, "connect timeout, proxy, and client cert configuration");
}

typedef struct {
    int conn_fd;
    int delay_ms;
} slow_conn_arg_t;

static void *slow_conn_worker(void *arg) {
    slow_conn_arg_t *a = (slow_conn_arg_t *)arg;
    char buf[1024];
    (void)recv(a->conn_fd, buf, sizeof(buf), 0);
    struct timespec ts = {.tv_sec = a->delay_ms / 1000,
                          .tv_nsec = (long)(a->delay_ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
    static const char reply[] =
        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
    (void)send(a->conn_fd, reply, sizeof(reply) - 1, MSG_NOSIGNAL);
    close(a->conn_fd);
    free(a);
    return NULL;
}

typedef struct {
    int listen_fd;
    int expected_conns;
    int delay_ms;
} slow_server_arg_t;

static void *slow_server_thread(void *arg) {
    slow_server_arg_t *sa = (slow_server_arg_t *)arg;
    pthread_t workers[8];
    int spawned = 0;
    for (int i = 0; i < sa->expected_conns && spawned < 8; i++) {
        int cfd = accept(sa->listen_fd, NULL, NULL);
        if (cfd < 0) break;
        slow_conn_arg_t *ca = malloc(sizeof(*ca));
        if (!ca) {
            close(cfd);
            break;
        }
        ca->conn_fd = cfd;
        ca->delay_ms = sa->delay_ms;
        if (pthread_create(&workers[spawned], NULL, slow_conn_worker, ca) == 0) {
            spawned++;
        } else {
            close(cfd);
            free(ca);
        }
    }
    for (int i = 0; i < spawned; i++) pthread_join(workers[i], NULL);
    close(sa->listen_fd);
    return NULL;
}

typedef struct {
    cwist_http_client *client;
    const char *url;
    int iterations;
    int failures;
} pool_worker_arg_t;

static void *pool_worker_thread(void *arg) {
    pool_worker_arg_t *wa = (pool_worker_arg_t *)arg;
    for (int i = 0; i < wa->iterations; i++) {
        cwist_http_response *res = NULL;
        cwist_error_t err =
            cwist_http_client_request(wa->client, wa->url, CWIST_HTTP_GET, NULL, NULL, 0, &res);
        bool ok = cwist_error_is_ok(&err) && res &&
                  (res->status_code == CWIST_HTTP_OK || res->status_code == CWIST_HTTP_ACCEPTED);
        cwist_error_dispose(&err);
        if (!ok) wa->failures++;
        if (res) cwist_http_response_destroy(res);
    }
    return NULL;
}

static void test_pooled_client(const char *base) {
    int f0 = g_failures;

    CHECK(cwist_http_client_get_pool_size(NULL) == 0, "NULL client pool size is 0");
    CHECK(cwist_http_client_set_pool_size(NULL, 4) == -1, "NULL client rejected by set_pool_size");

    cwist_http_client *pool = cwist_http_client_create();
    CHECK(pool != NULL, "pooled client create failed");
    if (!pool) return;

    CHECK(cwist_http_client_get_pool_size(pool) == 1, "default pool size is 1");
    CHECK(cwist_http_client_set_pool_size(pool, 0) == -1, "pool size 0 rejected");
    CHECK(cwist_http_client_set_pool_size(pool, CWIST_HTTP_CLIENT_MAX_POOL_SIZE + 1) == -1,
          "pool size above max rejected");
    CHECK(cwist_http_client_set_pool_size(pool, 4) == 0, "set pool size to 4");
    CHECK(cwist_http_client_get_pool_size(pool) == 4, "pool size reads back as 4");
    cwist_http_client_set_timeout_ms(pool, 5000);

    /* Prove true concurrency: 4 simultaneous 120ms requests finish in parallel
     * (< 420 ms) rather than serialized (>= 480 ms). */
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(lfd >= 0, "slow server socket");
    int opt = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr = {.sin_family = AF_INET,
                               .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
                               .sin_port = 0};
    socklen_t alen = sizeof(addr);
    CHECK(bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(lfd, 8) == 0 &&
              getsockname(lfd, (struct sockaddr *)&addr, &alen) == 0,
          "slow server bind/listen");
    int slow_port = ntohs(addr.sin_port);

    slow_server_arg_t sa = {.listen_fd = lfd, .expected_conns = 4, .delay_ms = 120};
    pthread_t srv_tid;
    CHECK(pthread_create(&srv_tid, NULL, slow_server_thread, &sa) == 0, "spawn slow server");

    char slow_url[128];
    snprintf(slow_url, sizeof(slow_url), "http://127.0.0.1:%d/slow", slow_port);
    pool_worker_arg_t pargs[4];
    pthread_t ptids[4];
    long t0 = now_ms();
    for (int i = 0; i < 4; i++) {
        pargs[i] = (pool_worker_arg_t){
            .client = pool, .url = slow_url, .iterations = 1, .failures = 0};
        CHECK(pthread_create(&ptids[i], NULL, pool_worker_thread, &pargs[i]) == 0,
              "spawn pool thread");
    }
    for (int i = 0; i < 4; i++) {
        pthread_join(ptids[i], NULL);
        CHECK(pargs[i].failures == 0, "concurrent pooled request %d failed", i);
    }
    long elapsed = now_ms() - t0;
    pthread_join(srv_tid, NULL);
    CHECK(elapsed < 420, "4 parallel 120ms requests took %ld ms (expected < 420 ms)", elapsed);

    /* Shrink pool to 2 and drive 6 threads x 3 requests against the loopback server. */
    CHECK(cwist_http_client_set_pool_size(pool, 2) == 0, "shrink pool size to 2");
    CHECK(cwist_http_client_get_pool_size(pool) == 2, "pool size reads back as 2");
    char hello_url[128];
    snprintf(hello_url, sizeof(hello_url), "%s/hello", base);
    pool_worker_arg_t cargs[6];
    pthread_t ctids[6];
    for (int i = 0; i < 6; i++) {
        cargs[i] = (pool_worker_arg_t){
            .client = pool, .url = hello_url, .iterations = 3, .failures = 0};
        CHECK(pthread_create(&ctids[i], NULL, pool_worker_thread, &cargs[i]) == 0,
              "spawn contention thread");
    }
    for (int i = 0; i < 6; i++) {
        pthread_join(ctids[i], NULL);
        CHECK(cargs[i].failures == 0, "pooled contention worker %d had failures", i);
    }

    cwist_http_client_destroy(pool);
    report(f0, "concurrent pooled HTTP client");
}

int main(void) {
    printf("Testing cwist_http_client against a loopback CWIST server...\n");
    test_status_line_is_length_delimited();

    int port = -1;
    pid_t pid = -1;
    for (int attempt = 0; attempt < 5; attempt++) {
        port = pick_free_port();
        if (port <= 0) {
            fprintf(stderr, "FAIL: could not pick a loopback port\n");
            return 1;
        }
        pid = fork();
        if (pid < 0) {
            perror("fork");
            return 1;
        }
        if (pid == 0) run_server(port);

        if (wait_for_server(pid, port) == 0) break;
        stop_server(pid);
        pid = -1;
    }
    if (pid < 0) {
        g_failures++;
        return 1;
    }

    cwist_http_client *client = cwist_http_client_create();
    CHECK(client != NULL, "cwist_http_client_create failed");
    if (client) {
        cwist_http_client_set_timeout_ms(client, 10000);
        cwist_http_client_set_ca_bundle(client, "/dev/null");
        cwist_http_client_set_ca_bundle(client, NULL);
        cwist_http_client_enable_altsvc(client, 1);
        cwist_http_client_set_altsvc_db(client, "alt-svc-cache.db");
        cwist_http_client_set_altsvc_db(client, NULL);
        cwist_http_client_enable_altsvc(client, 0);
        char base[64];
        snprintf(base, sizeof(base), "http://127.0.0.1:%d", port);
        test_get(client, base);
        test_post(client, base);
        test_get_with_body_preserves_method(client, base);
        test_redirect_limit(client, base);
        test_redirect_followed(client, base);
        test_redirect_not_followed(client, base);
        test_custom_headers_not_forwarded_on_redirect(client, base);
        test_bdr_query_isolation(client, base);
        test_large_request_header(client, base);
        test_shared_client_threads(client, base);
#ifdef CWIST_TEST_WRAP
        test_body_allocation_failure(client, base);
#endif
        test_file_head_content_length(client);
        test_connect_timeout_proxy_and_client_cert(client, base);
        test_pooled_client(base);
    }

    g_failures += stop_server(pid);

    if (client) {
        test_closed_port(client);
        test_file_scheme(client);
        test_body_len_overflow(client);
        cwist_http_client_destroy(client);
    }

    if (g_failures) {
        fprintf(stderr, "test_http_client: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("All cwist_http_client tests passed!\n");
    return 0;
}
