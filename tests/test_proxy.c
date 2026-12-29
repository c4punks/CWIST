/**
 * @file test_proxy.c
 * @brief Reverse proxy tests: input validation, rule resolution, and
 *        end-to-end forwarding through forked upstream and proxy servers.
 */

#include <cwist/net/proxy/proxy.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/net/http/http.h>
#include <cwist/sys/app/app.h>
#include "../src/net/proxy/proxy_internal.h"
#include "../src/net/http/tls_info.h"
#include "../src/sys/app/app_route_internal.h"
#include <cwist/net/http/http3_client.h>
#include <curl/curl.h>
#include <openssl/ssl.h>
#include <openssl/err.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define UPSTREAM_PORT 19961
#define PROXY_PORT 19962
#define FWD_PORT 19963
#define FWD_PORT2 19964
#define DEAD_PORT 19965
#define WS_UP_PORT 19966   /* raw WebSocket-echo upstream */
#define WS_PROXY_PORT 19967 /* cleartext front for WS passthrough */
#define LIMIT_PROXY_PORT 19968 /* cleartext front with a one-tunnel CONNECT limit */
#define WS_STRICT_UP_PORT 19969 /* raw upstream answering upgrades by path (#1604) */
#define CONNECT_SINK_PORT 19970 /* listener that must never be dialed by CONNECT (#1608) */
#define UP_PQ_PORT 19971       /* https upstream offering hybrid PQ key exchange */
#define UP_CLASSIC_PORT 19972  /* https upstream with classical groups only */
#define TLS_MIRROR_PORT 19974  /* https origin, TLS level mirrored upstream */
#define TLS_PROMOTE_PORT 19975 /* https origin, tls_auto_promote */
#define SLOW_WS_UP_PORT 19976  /* upstream that accepts and stalls WS upgrade (#1699) */
#define DEFER_PROXY_PORT 19977 /* single-worker, single-thread proxy for #1699 */
#define WS_PRESERVE_PROXY_PORT 19978 /* cleartext front with preserve_host=true (#1868) */
#define UP_H2_PORT 19979       /* https/h2 upstream echoing negotiated HTTP version */
#define TLS_TUNNEL_PORT 19980  /* https/1.1 front for wss:// and TLS CONNECT passthrough */

#define DROP_UP_PORT 19981     /* upstream that reads a request, then closes unanswered */
#define SIZE_PROXY_PORT 19986  /* single-worker front with an 8-byte response limit */
#define SIZE_UP_A_PORT 19987   /* counting upstream whose answers exceed that limit */
#define SIZE_UP_B_PORT 19988   /* counting upstream that never exceeds it */
#define HEALTH_PROXY_PORT 19989 /* 2-worker front with active health checks (#1986) */
#define HEALTH_UP_A_PORT 19990  /* upstream whose /health status is toggled via shared mmap */
#define HEALTH_UP_B_PORT 19991  /* always-healthy upstream */

static _Atomic int *g_health_a_status = NULL;

static char g_cert[256];
static char g_key[256];

static int g_failures = 0;

#define CHECK(cond, msg)                                            \
    do {                                                            \
        if (cond) {                                                 \
            printf("  ok   %s\n", msg);                             \
        } else {                                                    \
            printf("  FAIL %s (%s:%d)\n", msg, __FILE__, __LINE__); \
            g_failures++;                                           \
        }                                                           \
    } while (0)

/* --- Unit tests -------------------------------------------------------------- */

static void test_path_safety(void) {
    printf("path safety\n");
    CHECK(cwist_proxy_path_is_safe("/"), "root");
    CHECK(cwist_proxy_path_is_safe("/api/users/1"), "plain path");
    CHECK(cwist_proxy_path_is_safe("/a/.well-known/x"), "dot-prefixed segment");
    CHECK(cwist_proxy_path_is_safe("/a/b%20c"), "percent escape");
    CHECK(cwist_proxy_path_is_safe("/a/..."), "three dots is a name");
    CHECK(!cwist_proxy_path_is_safe("/api/../admin"), "dot-dot");
    CHECK(!cwist_proxy_path_is_safe("/api/.."), "trailing dot-dot");
    CHECK(!cwist_proxy_path_is_safe("/api/./x"), "single dot");
    CHECK(!cwist_proxy_path_is_safe("/api/%2e%2E/admin"), "encoded dot-dot");
    CHECK(!cwist_proxy_path_is_safe("/api/.%2e"), "mixed dot-dot");
    CHECK(!cwist_proxy_path_is_safe("/api%2fadmin"), "encoded slash");
    CHECK(!cwist_proxy_path_is_safe("/api%5Cadmin"), "encoded backslash");
    CHECK(!cwist_proxy_path_is_safe("/api\\admin"), "backslash");
    CHECK(!cwist_proxy_path_is_safe("/a%00b"), "encoded NUL");
    CHECK(!cwist_proxy_path_is_safe("/a%zz"), "bad escape");
    CHECK(!cwist_proxy_path_is_safe("/a%4"), "truncated escape");
    CHECK(!cwist_proxy_path_is_safe("/a b"), "space");
    CHECK(!cwist_proxy_path_is_safe("http://evil/"), "absolute form");
    CHECK(!cwist_proxy_path_is_safe(""), "empty");
    CHECK(cwist_proxy_query_is_safe("a=1&b=%20"), "query ok");
    CHECK(!cwist_proxy_query_is_safe("a=1\r\nX: y"), "query CRLF");
    CHECK(!cwist_proxy_query_is_safe("a=%g1"), "query bad escape");
}

static void test_header_validation(void) {
    printf("header validation\n");
    CHECK(cwist_proxy_header_name_ok("X-Request-Id"), "token name");
    CHECK(!cwist_proxy_header_name_ok("X Bad"), "space in name");
    CHECK(!cwist_proxy_header_name_ok("X:Bad"), "colon in name");
    CHECK(!cwist_proxy_header_name_ok(""), "empty name");
    CHECK(cwist_proxy_header_value_ok("a\tb c"), "htab and space");
    CHECK(cwist_proxy_header_value_ok("caf\xc3\xa9"), "obs-text");
    CHECK(!cwist_proxy_header_value_ok("a\r\nX-Injected: 1"), "CRLF");
    CHECK(!cwist_proxy_header_value_ok("a\nb"), "LF");
    CHECK(!cwist_proxy_header_value_ok("a\x01"), "control byte");
}

static int url_is(char *url, const char *want) {
    int ok = url && strcmp(url, want) == 0;
    if (!ok) printf("       got %s, want %s\n", url ? url : "(null)", want ? want : "(null)");
    cwist_free(url);
    return ok;
}

static int miss_is(unsigned short port, const char *host, const char *path, int want) {
    int status = 0;
    char *url = cwist_proxy_resolve_url(port, host, path, NULL, &status);
    int ok = !url && status == want;
    if (!ok) printf("       got %s/%d, want NULL/%d\n", url ? url : "(null)", status, want);
    cwist_free(url);
    return ok;
}

static void test_body_grow(void) {
    printf("buffered body growth\n");
    const size_t K = 1024, M = 1024 * 1024, MAX = 64 * M;
    CHECK(cwist_proxy_body_grow(0, 1, MAX) == 4 * K, "first chunk starts at 4 KiB");
    CHECK(cwist_proxy_body_grow(8 * K, 6 * K, MAX) == 8 * K, "fitting buffer is kept");
    CHECK(cwist_proxy_body_grow(64 * K, 64 * K + 1, MAX) == 96 * K, "small bodies grow x1.5");
    CHECK(cwist_proxy_body_grow(2 * M, 2 * M + 1, MAX) == 4 * M, "mid-size bodies grow x2");
    CHECK(cwist_proxy_body_grow(8 * M, 8 * M + 1, MAX) == 32 * M, "large bodies grow x4");
    CHECK(cwist_proxy_body_grow(32 * M, 32 * M + 1, MAX) == MAX, "growth clamps to the cap");
    CHECK(cwist_proxy_body_grow(MAX, MAX + 1, MAX) == 0, "over the cap is refused");
    CHECK(cwist_proxy_body_grow(0, 10 * M, MAX) >= 10 * M, "one large chunk fits at once");
    size_t cap = 0, steps = 0;
    for (size_t need = 1; need <= MAX; need = cap + 1) {
        cap = cwist_proxy_body_grow(cap, need, MAX);
        steps++;
        if (cap == MAX) break;
    }
    CHECK(cap == MAX && steps < 24, "reaching 64 MiB takes few reallocs");
    printf("       %zu growth steps to 64 MiB\n", steps);
}

static void test_rules(void) {
    printf("rule registration and resolution\n");
    cwist_proxy_reset();

    cwist_error_t e =
        cwist_proxy_route("http://api.example.com:8080", "/api", "http://127.0.0.1:3000", "/v1");
    CHECK(cwist_error_is_ok(&e), "origin URL with port");
    e = cwist_proxy_route("http://API.Example.com:8080/", "/api/admin/", "127.0.0.1:3001", "/");
    CHECK(cwist_error_is_ok(&e), "same origin, longer prefix, bare target");
    e = cwist_proxy_route("http://localhost:8080", "/", "https://backend.internal:8443", "/x/");
    CHECK(cwist_error_is_ok(&e), "second origin on the same port");
    e = cwist_proxy_route("http://plain.example", "/", "http://127.0.0.1:3003", "/");
    CHECK(cwist_error_is_ok(&e), "default port 80");
    e = cwist_proxy_port_forward(9090, 4000);
    CHECK(cwist_error_is_ok(&e), "port forward");

    e = cwist_proxy_route("http://api.example.com:8080", "/api/", "http://127.0.0.1:3002", "/");
    CHECK(!cwist_error_is_ok(&e), "duplicate rule rejected");
    e = cwist_proxy_route("https://api.example.com:8080", "/tls", "http://127.0.0.1:1", "/");
    CHECK(!cwist_error_is_ok(&e), "http and https origins on one port rejected");
    e = cwist_proxy_route(":8080", "/", "http://127.0.0.1:1", "/");
    CHECK(!cwist_error_is_ok(&e), "host-less origin rejected");
    e = cwist_proxy_route("api.example.com:8080", "/", "http://127.0.0.1:1", "/");
    CHECK(!cwist_error_is_ok(&e), "scheme-less origin rejected");
    e = cwist_proxy_route("http://api.example.com:8080/app", "/", "http://127.0.0.1:1", "/");
    CHECK(!cwist_error_is_ok(&e), "origin with path rejected");
    e = cwist_proxy_route("http://api.example.com:0", "/", "http://127.0.0.1:1", "/");
    CHECK(!cwist_error_is_ok(&e), "port 0 rejected");
    e = cwist_proxy_route("http://a.test:8080", "api", "http://127.0.0.1:1", "/");
    CHECK(!cwist_error_is_ok(&e), "relative route rejected");
    e = cwist_proxy_route("http://a.test:8080", "/b", "http://127.0.0.1:1/path", "/");
    CHECK(!cwist_error_is_ok(&e), "target with path rejected");
    e = cwist_proxy_route("http://a.test:8080", "/b", "http://user@127.0.0.1:1", "/");
    CHECK(!cwist_error_is_ok(&e), "target with userinfo rejected");
    e = cwist_proxy_route("http://a.test:8080", "/b", "ftp://127.0.0.1:1", "/");
    CHECK(!cwist_error_is_ok(&e), "non-http scheme rejected");
    e = cwist_proxy_route("http://a.test:8080", "/b/../c", "http://127.0.0.1:1", "/");
    CHECK(!cwist_error_is_ok(&e), "unsafe origin route rejected");

    CHECK(url_is(cwist_proxy_resolve_url(8080, "api.example.com:8080", "/api/users", "x=1", NULL),
                 "http://127.0.0.1:3000/v1/users?x=1"),
          "prefix rewrite with query");
    CHECK(url_is(cwist_proxy_resolve_url(8080, "API.EXAMPLE.COM:8080", "/api", NULL, NULL),
                 "http://127.0.0.1:3000/v1"),
          "host is case-insensitive");
    CHECK(url_is(cwist_proxy_resolve_url(8080, "api.example.com:8080", "/api/", NULL, NULL),
                 "http://127.0.0.1:3000/v1/"),
          "prefix with trailing slash");
    CHECK(url_is(
              cwist_proxy_resolve_url(8080, "api.example.com:8080", "/api/admin/users", NULL, NULL),
              "http://127.0.0.1:3001/users"),
          "longest prefix wins");
    CHECK(url_is(cwist_proxy_resolve_url(8080, "localhost:8080", "/api/a", NULL, NULL),
                 "https://backend.internal:8443/x/api/a"),
          "each origin keeps its own routes");
    CHECK(url_is(cwist_proxy_resolve_url(80, "plain.example", "/p", NULL, NULL),
                 "http://127.0.0.1:3003/p"),
          "Host without port means the scheme default");
    CHECK(url_is(cwist_proxy_resolve_url(9090, "anything:9090", "/any/path", "q", NULL),
                 "http://127.0.0.1:4000/any/path?q"),
          "port forward ignores Host");
    CHECK(miss_is(8080, "api.example.com:8080", "/apix", CWIST_HTTP_NOT_FOUND),
          "origin matches, route does not -> 404");
    CHECK(miss_is(8080, "127.0.0.1:8080", "/api", CWIST_HTTP_MISDIRECTED_REQUEST),
          "127.0.0.1 is not localhost -> 421");
    CHECK(miss_is(8080, "api.example.com", "/api", CWIST_HTTP_MISDIRECTED_REQUEST),
          "Host without port means :80, not :8080 -> 421");
    CHECK(miss_is(8080, "api.example.com:9999", "/api", CWIST_HTTP_MISDIRECTED_REQUEST),
          "different Host port -> 421");
    CHECK(miss_is(8080, NULL, "/api", CWIST_HTTP_MISDIRECTED_REQUEST), "missing Host -> 421");
    CHECK(miss_is(8080, "bad host", "/api", CWIST_HTTP_MISDIRECTED_REQUEST),
          "malformed Host -> 421");
    CHECK(miss_is(8080, "api.example.com:8080", "/api/../x", CWIST_HTTP_BAD_REQUEST),
          "unsafe path -> 400");

    CHECK(cwist_proxy.http_auto_promote == false && cwist_proxy.timeout_ms == 30000, "defaults");
    cwist_proxy.h3_enabled = true;
    cwist_proxy_reset();
    CHECK(cwist_proxy.h3_enabled == false, "reset restores defaults");
    CHECK(cwist_proxy_resolve_url(9090, NULL, "/", NULL, NULL) == NULL, "reset drops rules");
    CHECK(cwist_proxy_listen() == -1, "listen without rules fails");

    cwist_proxy_route("https://secure.test:8443", "/", "http://127.0.0.1:1", "/");
    CHECK(cwist_proxy_listen() == -1, "https origin without certificate fails");
    cwist_proxy_reset();
    cwist_proxy_route("http://a.test:8081", "/", "http://127.0.0.1:1", "/");
    cwist_proxy_route("https://b.test:8444", "/", "http://127.0.0.1:1", "/");
    cwist_proxy.cert_path = "x.pem";
    cwist_proxy.key_path = "x.key";
    CHECK(cwist_proxy_listen() == -1, "mixed schemes across ports fail");
    cwist_proxy_reset();
}

static void test_load_balancing_rules(void) {
    printf("load balancing and health tracking rules\n");
    cwist_proxy_reset();

    cwist_error_t e = cwist_proxy_route_add_upstream(
        "http://lb.test:8080", "/svc", "http://127.0.0.1:4001", "/a", 2);
    CHECK(cwist_error_is_ok(&e), "add first weighted upstream");
    e = cwist_proxy_route_add_upstream(
        "http://lb.test:8080", "/svc", "http://127.0.0.1:4002", "/b", 1);
    CHECK(cwist_error_is_ok(&e), "add second weighted upstream on same route");

    /* Invalid weight / scheme mismatch rejected. */
    e = cwist_proxy_route_add_upstream(
        "http://lb.test:8080", "/svc", "http://127.0.0.1:4003", "/c", 10001);
    CHECK(!cwist_error_is_ok(&e), "excessive upstream weight rejected");
    e = cwist_proxy_route_add_upstream(
        "https://lb.test:8080", "/svc", "http://127.0.0.1:4003", "/c", 1);
    CHECK(!cwist_error_is_ok(&e), "mixed scheme on same port rejected");

    /* 6 resolutions with weights 2:1 -> 4 to 4001, 2 to 4002. */
    int hits_a = 0, hits_b = 0;
    for (int i = 0; i < 6; i++) {
        char *u = cwist_proxy_resolve_url(8080, "lb.test:8080", "/svc/ping", NULL, NULL);
        if (u && strcmp(u, "http://127.0.0.1:4001/a/ping") == 0) hits_a++;
        else if (u && strcmp(u, "http://127.0.0.1:4002/b/ping") == 0) hits_b++;
        cwist_free(u);
    }
    CHECK(hits_a == 4 && hits_b == 2, "weighted round-robin distributes 2:1 across 6 requests");

    /* Mark 4001 unhealthy -> all subsequent picks fail over to 4002. */
    cwist_proxy_test_record_upstream_result(8080, "lb.test:8080", "/svc/ping",
                                            "http://127.0.0.1:4001", false);
    int failover_b = 0;
    for (int i = 0; i < 4; i++) {
        char *u = cwist_proxy_resolve_url(8080, "lb.test:8080", "/svc/ping", NULL, NULL);
        if (u && strcmp(u, "http://127.0.0.1:4002/b/ping") == 0) failover_b++;
        cwist_free(u);
    }
    CHECK(failover_b == 4, "unhealthy upstream skipped during cooldown");

    /* Recover 4001 -> returns to rotation. */
    cwist_proxy_test_record_upstream_result(8080, "lb.test:8080", "/svc/ping",
                                            "http://127.0.0.1:4001", true);
    int recovered_a = 0;
    for (int i = 0; i < 6; i++) {
        char *u = cwist_proxy_resolve_url(8080, "lb.test:8080", "/svc/ping", NULL, NULL);
        if (u && strcmp(u, "http://127.0.0.1:4001/a/ping") == 0) recovered_a++;
        cwist_free(u);
    }
    CHECK(recovered_a == 4, "recovered upstream rejoins weighted rotation");

    cwist_proxy_reset();
}

static void test_shared_health_fork(void) {
    printf("shared upstream health across fork (#1986)\n");
    cwist_proxy_reset();

    cwist_error_t e = cwist_proxy_route_add_upstream(
        "http://fork.test:8080", "/svc", "http://127.0.0.1:4001", "/a", 1);
    CHECK(cwist_error_is_ok(&e), "add first upstream for fork test");
    e = cwist_proxy_route_add_upstream(
        "http://fork.test:8080", "/svc", "http://127.0.0.1:4002", "/b", 1);
    CHECK(cwist_error_is_ok(&e), "add second upstream for fork test");
    CHECK(cwist_proxy_test_init_shared_health(), "allocate shared health table");

    /* Child records a passive failure on 4001; parent must see it immediately. */
    pid_t pid = fork();
    if (pid == 0) {
        cwist_proxy_test_record_upstream_result(8080, "fork.test:8080", "/svc/ping",
                                                "http://127.0.0.1:4001", false);
        _exit(0);
    }
    CHECK(pid >= 0, "fork worker for passive failure");
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "passive failure child exited cleanly");
    int failover_b = 0;
    for (int i = 0; i < 6; i++) {
        char *u = cwist_proxy_resolve_url(8080, "fork.test:8080", "/svc/ping", NULL, NULL);
        if (u && strcmp(u, "http://127.0.0.1:4002/b/ping") == 0) failover_b++;
        cwist_free(u);
    }
    CHECK(failover_b == 6, "parent sees passive failure recorded by forked worker");

    /* Recover, then mark 4001 actively unhealthy in parent; child must see it. */
    cwist_proxy_test_record_upstream_result(8080, "fork.test:8080", "/svc/ping",
                                            "http://127.0.0.1:4001", true);
    cwist_proxy_test_set_active_health(8080, "fork.test:8080", "/svc/ping",
                                       "http://127.0.0.1:4001", false);
    pid = fork();
    if (pid == 0) {
        int b = 0;
        for (int i = 0; i < 6; i++) {
            char *u = cwist_proxy_resolve_url(8080, "fork.test:8080", "/svc/ping", NULL, NULL);
            if (u && strcmp(u, "http://127.0.0.1:4002/b/ping") == 0) b++;
            cwist_free(u);
        }
        _exit(b == 6 ? 0 : 1);
    }
    CHECK(pid >= 0, "fork worker for active unhealthy check");
    status = 0;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "forked worker sees active unhealthy update from parent");

    /* Mark 4001 actively healthy again in parent; child must route to both. */
    cwist_proxy_test_set_active_health(8080, "fork.test:8080", "/svc/ping",
                                       "http://127.0.0.1:4001", true);
    pid = fork();
    if (pid == 0) {
        int a = 0, b = 0;
        for (int i = 0; i < 6; i++) {
            char *u = cwist_proxy_resolve_url(8080, "fork.test:8080", "/svc/ping", NULL, NULL);
            if (u && strcmp(u, "http://127.0.0.1:4001/a/ping") == 0) a++;
            else if (u && strcmp(u, "http://127.0.0.1:4002/b/ping") == 0) b++;
            cwist_free(u);
        }
        _exit((a > 0 && b > 0) ? 0 : 1);
    }
    CHECK(pid >= 0, "fork worker for active recovery check");
    status = 0;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "forked worker sees active recovery update from parent");

    cwist_proxy_reset();
}

/* --- End-to-end ------------------------------------------------------------------ */

static const char *hdr(cwist_http_request *req, const char *k) {
    const char *v = cwist_http_header_get(req->headers, k);
    return v ? v : "-";
}

static void upstream_echo(cwist_http_request *req, cwist_http_response *res) {
    char buf[2048];
    cwist_tls_info ti;
    char tls[48] = "tls=none";
    if (cwist_http_request_tls_info(req, &ti)) {
        snprintf(tls, sizeof(tls), "tls=%04x group=%04x", ti.version, ti.group);
    }
    snprintf(buf, sizeof(buf),
             "%s method=%s path=%s query=%s host=%s xff=%s xfh=%s xfp=%s fwd=%s secret=%s "
             "keepalive=%s accept=%s ctype=%s via=%s mf=%s body=%s",
             tls, cwist_http_method_to_string(req->method), req->path->data,
             (req->query && req->query->data && req->query->data[0]) ? req->query->data : "-",
             hdr(req, "host"), hdr(req, "x-forwarded-for"), hdr(req, "x-forwarded-host"),
             hdr(req, "x-forwarded-proto"), hdr(req, "forwarded"), hdr(req, "x-secret"),
             hdr(req, "keep-alive"), hdr(req, "accept"), hdr(req, "content-type"), hdr(req, "via"),
             hdr(req, "max-forwards"),
             (req->body && req->body->data && req->body->size) ? req->body->data : "-");
    cwist_http_header_add(&res->headers, "Content-Type", "text/plain");
    cwist_http_header_add(&res->headers, "Connection", "keep-alive, X-Up-Secret");
    cwist_http_header_add(&res->headers, "X-Up-Secret", "leak");
    cwist_http_header_add(&res->headers, "X-Up-Public", "visible");
    cwist_http_header_add(&res->headers, "Alt-Svc", "h3=\":1\"");
    cwist_sstring_assign(res->body, buf);
}

static void upstream_redirect(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_FOUND;
    cwist_http_header_add(&res->headers, "Location", "/v1/elsewhere");
}

static void upstream_teapot(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_IM_A_TEAPOT;
    cwist_sstring_assign(res->body, "short and stout");
}

static void upstream_many_headers(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    for (int i = 0; i < 201; i++) {
        char name[32];
        snprintf(name, sizeof(name), "X-Filler-%d", i);
        cwist_http_header_add(&res->headers, name, "value");
    }
}

static void upstream_big(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    static char big[200000];
    memset(big, 'z', sizeof(big));
    cwist_http_response_set_body_ptr(res, big, sizeof(big));
}

/* Each server runs in its own process group so stop_group() also reaches the
 * worker processes cwist_app_listen() forks (CWIST_WORKERS stays at its
 * default, keeping the multi-worker path under test). */
static pid_t spawn(void (*fn)(void)) {
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
#if defined(__SANITIZE_THREAD__)
        setenv("CWIST_WORKERS", "1", 1);
#endif
        fn();
        _exit(0);
    }
    setpgid(pid, pid);
    return pid;
}

static void stop_group(pid_t pgid) {
    kill(-pgid, SIGTERM);
    waitpid(pgid, NULL, 0);
    /* Workers are grandchildren: wait until the whole group is gone so a
     * draining listener cannot join the next run's SO_REUSEPORT group. */
    for (int i = 0; i < 200 && kill(-pgid, 0) == 0; i++) usleep(50000);
    if (kill(-pgid, 0) == 0) kill(-pgid, SIGKILL);
}

/* Raw upstream that takes a whole request and closes without answering, as a
 * peer that crashes mid-request does. */
static void run_drop_upstream(void) {
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(DROP_UP_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(ls, 16) != 0) _exit(3);
    for (;;) {
        int fd = accept(ls, NULL, NULL);
        if (fd < 0) continue;
        char buf[4096];
        size_t used = 0;
        while (used < sizeof(buf) - 1) {
            ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - used);
            if (n <= 0) break;
            used += (size_t)n;
            buf[used] = '\0';
            const char *end = strstr(buf, "\r\n\r\n");
            const char *cl = strcasestr(buf, "\r\ncontent-length:");
            size_t want = cl && end && cl < end ? strtoul(cl + 17, NULL, 10) : 0;
            if (end && used >= (size_t)(end + 4 - buf) + want) break;
        }
        close(fd);
    }
}

/* Raw upstream @p name. Only "A" answers over the 8-byte limit of
 * run_size_proxy(), in the way the path asks for; every other answer is the
 * name. "/hits" returns how many requests came before it. */
static void serve_size_upstream(int port, const char *name) {
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(ls, 16) != 0) _exit(3);
    int hits = 0;
    for (;;) {
        int fd = accept(ls, NULL, NULL);
        if (fd < 0) continue;
        char req[4096], out[8192];
        size_t used = 0;
        ssize_t n;
        req[0] = '\0';
        while (used < sizeof(req) - 1 && !strstr(req, "\r\n\r\n") &&
               (n = read(fd, req + used, sizeof(req) - 1 - used)) > 0) {
            used += (size_t)n;
            req[used] = '\0';
        }
        if (used == 0) { /* a wait_port() probe */
            close(fd);
            continue;
        }
        bool over = name[0] == 'A';
        int len = snprintf(out, sizeof(out), "HTTP/1.1 200 OK\r\nConnection: close\r\n");
        if (strncmp(req, "GET /hits ", 10) == 0) {
            len += snprintf(out + len, sizeof(out) - (size_t)len, "\r\nhits=%d", hits);
        } else {
            hits++;
            if (over && strstr(req, "/length ")) {
                len += snprintf(out + len, sizeof(out) - (size_t)len,
                                "Content-Length: 9\r\n\r\n123456789");
            } else if (over && strstr(req, "/chunked ")) {
                len += snprintf(out + len, sizeof(out) - (size_t)len,
                                "Transfer-Encoding: chunked\r\n\r\n9\r\n123456789\r\n0\r\n\r\n");
            } else if (over && strstr(req, "/headers ")) {
                for (int i = 0; i < 201; i++)
                    len += snprintf(out + len, sizeof(out) - (size_t)len, "X-Filler-%d: v\r\n", i);
                len += snprintf(out + len, sizeof(out) - (size_t)len, "Content-Length: 0\r\n\r\n");
            } else {
                len += snprintf(out + len, sizeof(out) - (size_t)len, "Content-Length: 1\r\n\r\n%s",
                                name);
            }
        }
        n = write(fd, out, (size_t)len);
        (void)n;
        close(fd);
    }
}

static void run_size_upstream_a(void) {
    serve_size_upstream(SIZE_UP_A_PORT, "A");
}

static void run_size_upstream_b(void) {
    serve_size_upstream(SIZE_UP_B_PORT, "B");
}

static void serve_health_upstream(int port, const char *name, _Atomic int *health_status) {
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(ls, 32) != 0) _exit(3);
    for (;;) {
        int fd = accept(ls, NULL, NULL);
        if (fd < 0) continue;
        char req[2048], out[512];
        size_t used = 0;
        ssize_t n;
        req[0] = '\0';
        while (used < sizeof(req) - 1 && !strstr(req, "\r\n\r\n") &&
               (n = read(fd, req + used, sizeof(req) - 1 - used)) > 0) {
            used += (size_t)n;
            req[used] = '\0';
        }
        if (used == 0) {
            close(fd);
            continue;
        }
        int code = 200;
        const char *reason = "OK";
        const char *body = name;
        if (strncmp(req, "GET /health ", 12) == 0 && health_status) {
            code = atomic_load_explicit(health_status, memory_order_acquire);
            if (code != 200) {
                reason = "Service Unavailable";
                body = "down";
            }
        }
        int len = snprintf(out, sizeof(out),
                           "HTTP/1.1 %d %s\r\nConnection: close\r\nContent-Length: %zu\r\n\r\n%s",
                           code, reason, strlen(body), body);
        n = write(fd, out, (size_t)len);
        (void)n;
        close(fd);
    }
}

static void run_health_upstream_a(void) {
    serve_health_upstream(HEALTH_UP_A_PORT, "A", g_health_a_status);
}

static void run_health_upstream_b(void) {
    serve_health_upstream(HEALTH_UP_B_PORT, "B", NULL);
}

static bool upstream_options_only(cwist_app *app, cwist_http_request *req) {
    (void)app;
    return req->method == CWIST_HTTP_OPTIONS && strcmp(req->path->data, "/v1/echo") == 0;
}

static void run_upstream(void) {
    cwist_app *app = cwist_app_create();
    cwist_app_internal_set_fallback(upstream_options_only, upstream_echo);
    cwist_app_get(app, "/v1/echo", upstream_echo);
    cwist_app_post(app, "/v1/echo", upstream_echo);
    cwist_app_put(app, "/v1/echo", upstream_echo);
    cwist_app_get(app, "/v1/redirect", upstream_redirect);
    cwist_app_get(app, "/v1/teapot", upstream_teapot);
    cwist_app_get(app, "/v1/big", upstream_big);
    cwist_app_get(app, "/v1/many-headers", upstream_many_headers);
    cwist_app_get(app, "/fwd/echo", upstream_echo);
    cwist_app_listen_ex(app, UPSTREAM_PORT, 1, -1);
}

/* TLS upstreams: both TLS 1.3 (PQC layer), one with hybrid PQ groups, one
 * restricted to classical groups. */
static void run_tls_upstream(int port, const char *groups) {
    cwist_app *app = cwist_app_create();
    cwist_app_use_pqc_layer(app, true);
    cwist_app_set_tls_groups(app, groups);
    cwist_error_t e = cwist_app_use_https(app, g_cert, g_key);
    if (!cwist_error_is_ok(&e)) _exit(4);
    cwist_app_get(app, "/echo", upstream_echo);
    cwist_app_listen_ex(app, port, 1, -1);
}

static void run_up_pq(void) {
    run_tls_upstream(UP_PQ_PORT, "X25519MLKEM768:X25519");
}

static void run_up_classic(void) {
    run_tls_upstream(UP_CLASSIC_PORT, "X25519:P-256");
}

static void upstream_version_echo(cwist_http_request *req, cwist_http_response *res) {
    const char *ver = (req->version && req->version->data) ? req->version->data : "unknown";
    res->status_code = CWIST_HTTP_OK;
    cwist_http_header_add(&res->headers, "Content-Type", "text/plain");
    cwist_http_header_add(&res->headers, "X-Upstream-Proto", ver);
    cwist_sstring_assign(res->body, ver);
}

static void run_up_h2(void) {
    cwist_app *app = cwist_app_create();
    cwist_error_t e = cwist_app_use_https(app, g_cert, g_key);
    if (!cwist_error_is_ok(&e)) _exit(4);
    e = cwist_app_use_https2(app, true);
    if (!cwist_error_is_ok(&e)) _exit(4);
    cwist_app_get(app, "/ver", upstream_version_echo);
    cwist_app_listen_ex(app, UP_H2_PORT, 1, -1);
}

static void run_tls_tunnel_proxy(void) {
    cwist_proxy_route("https://tls-ws.test:19980", "/", "http://127.0.0.1:19966", "/");
    cwist_proxy.cert_path = g_cert;
    cwist_proxy.key_path = g_key;
    cwist_proxy.h2_enabled = false;
    cwist_proxy.h3_enabled = false;
    cwist_proxy.workers = 2;
    _exit(cwist_proxy_listen() == 0 ? 0 : 3);
}

static void add_tls_routes(const char *origin) {
    cwist_proxy_route(origin, "/pq", "https://localhost:19971", "/");
    cwist_proxy_route(origin, "/classic", "https://localhost:19972", "/");
    cwist_proxy_route(origin, "/h2up", "https://localhost:19979", "/");
    cwist_proxy_route(origin, "/plain", "http://127.0.0.1:19961", "/fwd");
    cwist_proxy.cert_path = g_cert;
    cwist_proxy.key_path = g_key;
    cwist_proxy.upstream_ca_path = g_cert; /* self-signed: the cert is its own CA */
    cwist_proxy.h2_enabled = true;
#ifdef CWIST_HTTP3
    cwist_proxy.h3_enabled = true;
#endif
}

static void run_tls_mirror_proxy(void) {
    add_tls_routes("https://localhost:19974");
    _exit(cwist_proxy_listen() == 0 ? 0 : 3);
}

static void run_tls_promote_proxy(void) {
    add_tls_routes("https://localhost:19975");
    cwist_proxy.tls_auto_promote = true;
    _exit(cwist_proxy_listen() == 0 ? 0 : 3);
}

/* Minimal raw upstream: accept, read the handshake request, reply 101, then
 * echo every byte. Exercises the proxy's raw tunnel relay without depending on
 * a full WebSocket server on the upstream side. */
static void run_ws_upstream(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(WS_UP_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) _exit(5);
    if (listen(s, 16) != 0) _exit(5);
    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c < 0) continue;
        char buf[8192];
        ssize_t first = read(c, buf, sizeof(buf) - 1);
        if (first <= 0) {
            close(c);
            continue;
        }
        size_t used = (size_t)first;
        buf[used] = 0;
        if (strncmp(buf, "GET ", 4) == 0) {
            while (used < sizeof(buf) - 1 && !strstr(buf, "\r\n\r\n")) {
                ssize_t n = read(c, buf + used, sizeof(buf) - 1 - used);
                if (n <= 0) break;
                used += (size_t)n;
                buf[used] = 0;
            }
            if (strncmp(buf, "GET /chunked ", 13) == 0) {
                const char *head = "HTTP/1.1 200 OK\r\n"
                                   "Transfer-Encoding: chunked\r\n"
                                   "X-Stream: yes\r\n\r\n"
                                   "5\r\nhello\r\n";
                const char *tail = "6\r\n world\r\n0\r\n\r\n";
                if (write(c, head, strlen(head)) > 0) {
                    usleep(10000);
                    (void)!write(c, tail, strlen(tail));
                }
                close(c);
                continue;
            }
            if (strncmp(buf, "GET /close-delim ", 17) == 0) {
                const char *resp = "HTTP/1.0 200 OK\r\n"
                                   "X-Mode: close\r\n\r\n"
                                   "close-body";
                (void)!write(c, resp, strlen(resp));
                close(c);
                continue;
            }
            if (strncmp(buf, "GET /dup-clen ", 14) == 0) {
                const char *resp = "HTTP/1.1 200 OK\r\n"
                                   "Content-Length: 5\r\n"
                                   "Content-Length: 5\r\n"
                                   "X-Dup: ok\r\n\r\n"
                                   "hello";
                (void)!write(c, resp, strlen(resp));
                close(c);
                continue;
            }
            static const char *const forbidden[] = {
                "Proxy-Authorization:", "Forwarded: for=6.6.6.6", "X-Real-IP:", "Keep-Alive:",
                "TE:", "Trailer:", "Transfer-Encoding:", "X-Secret:",
            };
            for (size_t i = 0; i < sizeof(forbidden) / sizeof(forbidden[0]); i++) {
                if (strstr(buf, forbidden[i])) _exit(40 + (int)i);
            }
            if (!strstr(buf, "Forwarded: for=127.0.0.1;proto=http;") &&
                !strstr(buf, "Forwarded: for=127.0.0.1;proto=https;"))
                _exit(49);
            if (!strstr(buf, "Sec-WebSocket-Key:") || !strstr(buf, "Upgrade: websocket") ||
                !strstr(buf, "Connection: Upgrade"))
                _exit(50);
            char seen_host[256] = "-";
            const char *h = strstr(buf, "\r\nHost:");
            if (h) {
                h += 7;
                while (*h == ' ' || *h == '\t') h++;
                const char *he = strstr(h, "\r\n");
                if (he && (size_t)(he - h) < sizeof(seen_host)) {
                    memcpy(seen_host, h, (size_t)(he - h));
                    seen_host[he - h] = '\0';
                }
            }
            char resp[512];
            int rn = snprintf(resp, sizeof(resp),
                              "HTTP/1.1 101 Switching Protocols\r\n"
                              "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                              "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
                              "X-Seen-Host: %s\r\n\r\n",
                              seen_host);
            if (rn <= 0 || write(c, resp, (size_t)rn) < 0) {
                close(c);
                continue;
            }
        } else if (strncmp(buf, "HEAD /dup-clen ", 15) == 0) {
            while (used < sizeof(buf) - 1 && !strstr(buf, "\r\n\r\n")) {
                ssize_t n = read(c, buf + used, sizeof(buf) - 1 - used);
                if (n <= 0) break;
                used += (size_t)n;
                buf[used] = 0;
            }
            const char *resp = "HTTP/1.1 200 OK\r\n"
                               "Content-Length: 5\r\n"
                               "Content-Length: 5\r\n"
                               "X-Dup: ok\r\n\r\n";
            (void)!write(c, resp, strlen(resp));
            close(c);
            continue;
        } else if (used == 9 && memcmp(buf, "HALFCLOSE", 9) == 0) {
            /* #1868: wait for client half-close FIN propagated via shutdown(SHUT_WR)
             * before replying so the test verifies half-close preservation. */
            char drain[64];
            while (read(c, drain, sizeof(drain)) > 0) {
            }
            (void)!write(c, "AFTER_FIN", 9);
            close(c);
            continue;
        } else {
            if (write(c, buf, used) != (ssize_t)used) {
                close(c);
                continue;
            }
        }
        for (;;) {
            char e[4096];
            ssize_t n = read(c, e, sizeof(e));
            if (n <= 0) break;
            if (write(c, e, (size_t)n) != n) break;
        }
        close(c);
    }
}

/* #1604: raw upstream whose answer to an upgrade depends on the path:
 *   /r400     400 with a Content-Length body
 *   /r200     200 with a chunked body (a non-WebSocket route)
 *   /r101bad  101 with a Sec-WebSocket-Accept that does not match the key
 *   /r101     valid 101 followed at once by "TAIL", then an echo; reports in
 *             X-Early-Bytes whether any byte arrived before the 101 went out
 * After a non-101 answer, anything else that arrives on the connection is a
 * request the proxy let through; it is answered with a SMUGGLED body so the
 * client can see it. */
static void run_ws_strict_upstream(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(WS_STRICT_UP_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) _exit(5);
    if (listen(s, 16) != 0) _exit(5);
    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c < 0) continue;
        char buf[8192];
        size_t used = 0;
        buf[0] = 0;
        char *end = NULL;
        while (used < sizeof(buf) - 1 && !(end = strstr(buf, "\r\n\r\n"))) {
            ssize_t n = read(c, buf + used, sizeof(buf) - 1 - used);
            if (n <= 0) break;
            used += (size_t)n;
            buf[used] = 0;
        }
        if (!end) {
            close(c);
            continue;
        }
        bool early = (size_t)(end + 4 - buf) < used;
        if (strncmp(buf, "GET /r101 ", 10) == 0) {
            usleep(300000);
            char peek[64];
            if (recv(c, peek, sizeof(peek), MSG_PEEK | MSG_DONTWAIT) > 0) early = true;
            char resp[512];
            snprintf(resp, sizeof(resp),
                     "HTTP/1.1 101 Switching Protocols\r\n"
                     "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
                     "X-Early-Bytes: %s\r\n\r\nTAIL",
                     early ? "yes" : "no");
            if (write(c, resp, strlen(resp)) > 0) {
                for (;;) {
                    char e[4096];
                    ssize_t n = read(c, e, sizeof(e));
                    if (n <= 0) break;
                    if (write(c, e, (size_t)n) != n) break;
                }
            }
            close(c);
            continue;
        }
        const char *resp;
        if (strncmp(buf, "GET /r400 ", 10) == 0) {
            resp = "HTTP/1.1 400 Bad Request\r\nContent-Length: 11\r\n\r\nbad upgrade";
        } else if (strncmp(buf, "GET /r200 ", 10) == 0) {
            resp = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                   "5\r\nplain\r\n6\r\n-route\r\n0\r\n\r\n";
        } else {
            resp = "HTTP/1.1 101 Switching Protocols\r\n"
                   "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                   "Sec-WebSocket-Accept: AAAAAAAAAAAAAAAAAAAAAAAAAAA=\r\n\r\n";
        }
        static const char smuggled[] = "HTTP/1.1 200 OK\r\nContent-Length: 8\r\n\r\nSMUGGLED";
        if (write(c, resp, strlen(resp)) > 0) {
            if (early) (void)!write(c, smuggled, sizeof(smuggled) - 1);
            for (;;) {
                ssize_t n = read(c, buf, sizeof(buf));
                if (n <= 0) break;
                if (write(c, smuggled, sizeof(smuggled) - 1) < 0) break;
            }
        }
        close(c);
    }
}

static void run_ws_proxy(void) {
    cwist_proxy_route("http://ws.test:19967", "/", "http://127.0.0.1:19966", "/");
    cwist_proxy_route("http://strict.test:19967", "/", "http://127.0.0.1:19969", "/");
    /* #1608: rules that expose only part of an upstream. */
    cwist_proxy_route("http://pfx.test:19967", "/api", "http://127.0.0.1:19970", "/");
    cwist_proxy_route("http://sub.test:19967", "/", "http://127.0.0.1:19970", "/v1");
    _exit(cwist_proxy_listen() == 0 ? 0 : 3);
}

static void run_ws_preserve_proxy(void) {
    cwist_proxy_route("http://preserve.test:19978", "/", "http://127.0.0.1:19966", "/");
    cwist_proxy.preserve_host = true;
    _exit(cwist_proxy_listen() == 0 ? 0 : 3);
}

/* One worker process, so the CONNECT tunnel count is not split across
 * workers, and room for a single tunnel. */
static void run_limit_proxy(void) {
    setenv("CWIST_WORKERS", "1", 1);
    setenv("CWIST_PROXY_CONNECT_MAX_TUNNELS", "1", 1);
    cwist_proxy_route("http://lim.test:19968", "/", "http://127.0.0.1:19966", "/");
    _exit(cwist_proxy_listen() == 0 ? 0 : 3);
}

static void run_slow_ws_upstream(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) _exit(3);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(SLOW_WS_UP_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(s, 8) != 0) _exit(3);
    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c < 0) break;
        if (fork() == 0) {
            close(s);
            char req[1024];
            ssize_t n = read(c, req, sizeof(req));
            (void)n;
            usleep(1500000);
            close(c);
            _exit(0);
        }
        close(c);
    }
    _exit(0);
}

static void run_defer_proxy(void) {
    setenv("CWIST_WORKERS", "1", 1);
    setenv("CWIST_WORKER_THREADS", "1", 1);
    cwist_proxy_route("http://slow.test:19977", "/", "http://127.0.0.1:19976", "/");
    cwist_proxy_route("http://fast.test:19977", "/api", "http://127.0.0.1:19961", "/v1");
    cwist_proxy.timeout_ms = 3000;
    cwist_proxy.workers = 2;
    _exit(cwist_proxy_listen() == 0 ? 0 : 3);
}

static void run_single_port_proxy(void) {
    cwist_proxy_route("http://front.test:19962", "/api", "http://127.0.0.1:19961", "/v1");
    cwist_proxy_route("http://front.test:19962", "/dead", "http://127.0.0.1:19965", "/");
    cwist_proxy_route_add_upstream("http://front.test:19962", "/lb", "http://127.0.0.1:19965",
                                   "/v1", 1);
    cwist_proxy_route_add_upstream("http://front.test:19962", "/lb", "http://127.0.0.1:19961",
                                   "/v1", 1);
    /* One route per case: a failed peer sits out its cooldown, so only the
     * first request on a route is sure to reach it. */
    static const char *const drop_routes[] = {"/drop-post", "/drop-get", "/drop-put"};
    for (size_t i = 0; i < sizeof(drop_routes) / sizeof(drop_routes[0]); i++) {
        cwist_proxy_route_add_upstream("http://front.test:19962", drop_routes[i],
                                       "http://127.0.0.1:19981", "/v1", 1);
        cwist_proxy_route_add_upstream("http://front.test:19962", drop_routes[i],
                                       "http://127.0.0.1:19961", "/v1", 1);
    }
    cwist_proxy_route_add_upstream("http://front.test:19962", "/refused-post",
                                   "http://127.0.0.1:19965", "/v1", 1);
    cwist_proxy_route_add_upstream("http://front.test:19962", "/refused-post",
                                   "http://127.0.0.1:19961", "/v1", 1);
    cwist_proxy.max_response_bytes = 100000;
    cwist_proxy.workers = 2;
    _exit(cwist_proxy_listen() == 0 ? 0 : 3);
}

/* One worker process, because the rotation and the peer health are kept per
 * worker, and one route per case, so that each case starts at peer A. */
static void run_size_proxy(void) {
    setenv("CWIST_WORKERS", "1", 1);
    static const char *const routes[] = {"/length", "/chunked", "/headers", "/stream"};
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        cwist_proxy_route_add_upstream("http://size.test:19986", routes[i],
                                       "http://127.0.0.1:19987", "/", 1);
        cwist_proxy_route_add_upstream("http://size.test:19986", routes[i],
                                       "http://127.0.0.1:19988", "/", 1);
    }
    cwist_proxy.max_response_bytes = 8;
    cwist_proxy.workers = 2;
    _exit(cwist_proxy_listen() == 0 ? 0 : 3);
}

static void run_health_proxy(void) {
#if !defined(__SANITIZE_THREAD__)
    setenv("CWIST_WORKERS", "2", 1);
#endif
    cwist_proxy_route_add_upstream("http://health.test:19989", "/", "http://127.0.0.1:19990", "/",
                                   1);
    cwist_proxy_route_add_upstream("http://health.test:19989", "/", "http://127.0.0.1:19991", "/",
                                   1);
    cwist_proxy.health_check_path = "/health";
    cwist_proxy.health_check_interval_ms = 50;
    cwist_proxy.health_cooldown_ms = 10000;
    cwist_proxy.workers = 2;
    _exit(cwist_proxy_listen() == 0 ? 0 : 3);
}

static void run_multiport_proxy(void) {
    cwist_proxy_port_forward(FWD_PORT, UPSTREAM_PORT);
    cwist_proxy_route("http://only.test:19964", "/", "http://127.0.0.1:19961", "/fwd");
    cwist_proxy.http_auto_promote = true;
#ifdef CWIST_HTTP3
    cwist_proxy.h3_enabled = true; /* ephemeral HTTP/3 next to cleartext TCP */
#endif
    _exit(cwist_proxy_listen() == 0 ? 0 : 3);
}

static int connect_port(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(fd);
        return -1;
    }
    struct timeval tv = {.tv_sec = 10, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

static int wait_port(int port) {
    for (int i = 0; i < 100; i++) {
        int fd = connect_port(port);
        if (fd >= 0) {
            close(fd);
            return 0;
        }
        usleep(50000);
    }
    return -1;
}

/* Send @p raw and read until the peer closes; returns heap response or NULL. */
static char *exchange(int port, const char *raw) {
    int fd = connect_port(port);
    if (fd < 0) return NULL;
    size_t len = strlen(raw);
    if (write(fd, raw, len) != (ssize_t)len) {
        close(fd);
        return NULL;
    }
    size_t cap = 65536, used = 0;
    char *buf = malloc(cap);
    for (;;) {
        if (used + 4096 > cap) {
            cap *= 2;
            buf = realloc(buf, cap);
        }
        ssize_t n = read(fd, buf + used, cap - used - 1);
        if (n <= 0) break;
        used += (size_t)n;
    }
    buf[used] = '\0';
    close(fd);
    return buf;
}

static int has(const char *resp, const char *needle) {
    return resp && strstr(resp, needle) != NULL;
}

static int status_is(const char *resp, int code) {
    char want[16];
    snprintf(want, sizeof(want), " %d ", code);
    return resp && strncmp(resp, "HTTP/1.1", 8) == 0 && strncmp(resp + 8, want, 5) == 0;
}

static int count_header_ci(const char *resp, const char *name) {
    if (!resp) return 0;
    const char *end = strstr(resp, "\r\n\r\n");
    size_t n = strlen(name);
    int count = 0;
    for (const char *p = strstr(resp, "\r\n"); p && (!end || p < end); p = strstr(p + 2, "\r\n")) {
        if (strncasecmp(p + 2, name, n) == 0 && p[2 + n] == ':') count++;
    }
    return count;
}

static int has_header_ci(const char *resp, const char *name) {
    return count_header_ci(resp, name) > 0;
}

static void test_end_to_end(void) {
    printf("end-to-end (single port)\n");
    char *r;

    r = exchange(PROXY_PORT, "GET /api/echo?a=1 HTTP/1.1\r\nHost: front.test:19962\r\n"
                             "Forwarded: for=6.6.6.6\r\n"
                             "X-Forwarded-For: 6.6.6.6\r\nX-Real-IP: 6.6.6.6\r\n"
                             "Connection: close, X-Secret\r\nX-Secret: s3cr3t\r\n"
                             "Keep-Alive: timeout=99\r\n\r\n");
    CHECK(status_is(r, 200), "GET forwarded");
    CHECK(has(r, "method=GET path=/v1/echo query=a=1"), "path rewritten, query kept");
    CHECK(has(r, "host=127.0.0.1:19961"), "Host set to target authority");
    CHECK(has(r, "xff=127.0.0.1 "), "X-Forwarded-For overwritten");
    CHECK(has(r, "xfh=front.test:19962"), "X-Forwarded-Host");
    CHECK(has(r, "xfp=http"), "X-Forwarded-Proto");
    CHECK(has(r, "fwd=for=127.0.0.1;proto=http;host=\"front.test:19962\""),
          "RFC 7239 Forwarded generated and spoofed value overwritten");
    CHECK(has(r, "via=1.1 cwist"), "request Via added");
    CHECK(has_header_ci(r, "Via"), "response Via added");
    CHECK(has(r, "secret=-"), "Connection-listed request header dropped");
    CHECK(has(r, "keepalive=-"), "hop-by-hop request header dropped");
    CHECK(has(r, "accept=-"), "no Accept invented");
    CHECK(has(r, "X-Up-Public: visible"), "end-to-end response header kept");
    CHECK(!has_header_ci(r, "X-Up-Secret"), "Connection-listed response header dropped");
    CHECK(!has_header_ci(r, "Alt-Svc"), "upstream Alt-Svc dropped, h3 off");
    free(r);

    r = exchange(PROXY_PORT, "OPTIONS /api/echo HTTP/1.1\r\nHost: front.test:19962\r\n"
                             "Max-Forwards: 1\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 200) && has(r, "mf=0"), "Max-Forwards decremented before forwarding");
    free(r);
    r = exchange(PROXY_PORT, "OPTIONS /api/echo HTTP/1.1\r\nHost: front.test:19962\r\n"
                             "Max-Forwards: 0\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 200) && has_header_ci(r, "Allow"), "Max-Forwards zero answered locally");
    free(r);
    r = exchange(PROXY_PORT, "OPTIONS /api/echo HTTP/1.1\r\nHost: front.test:19962\r\n"
                             "Max-Forwards: nope\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 400), "malformed Max-Forwards rejected");
    free(r);
    /* #1868: origin/Host/path validation must run before OPTIONS Max-Forwards: 0. */
    r = exchange(PROXY_PORT, "OPTIONS /api/echo HTTP/1.1\r\nHost: unknown.test:19962\r\n"
                             "Max-Forwards: 0\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 421), "OPTIONS Max-Forwards: 0 with unregistered Host -> 421");
    free(r);
    r = exchange(PROXY_PORT, "OPTIONS /../api/echo HTTP/1.1\r\nHost: front.test:19962\r\n"
                             "Max-Forwards: 0\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 400), "OPTIONS Max-Forwards: 0 with unsafe path -> 400");
    free(r);
    r = exchange(PROXY_PORT, "OPTIONS /api%2fecho HTTP/1.1\r\nHost: front.test:19962\r\n"
                             "Max-Forwards: 0\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 400), "OPTIONS Max-Forwards: 0 with encoded slash -> 400");
    free(r);

    r = exchange(PROXY_PORT,
                 "POST /api/echo HTTP/1.1\r\nHost: front.test:19962\r\nConnection: close\r\n"
                 "Content-Type: text/plain\r\nContent-Length: 11\r\n\r\nhello proxy");
    CHECK(status_is(r, 200) && has(r, "method=POST") && has(r, "body=hello proxy") &&
              has(r, "ctype=text/plain"),
          "POST body and Content-Type forwarded");
    free(r);

    r = exchange(
        PROXY_PORT,
        "GET /api/redirect HTTP/1.1\r\nHost: front.test:19962\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 302) && has(r, "Location: /v1/elsewhere"),
          "redirect returned, not followed");
    free(r);

    r = exchange(PROXY_PORT,
                 "GET /api/teapot HTTP/1.1\r\nHost: front.test:19962\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 418) && has(r, "short and stout"), "upstream status passed through");
    free(r);

    r = exchange(PROXY_PORT,
                 "GET /api/big HTTP/1.1\r\nHost: front.test:19962\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 502), "oversized upstream body -> 502");
    free(r);

    r = exchange(
        PROXY_PORT,
        "GET /api/many-headers HTTP/1.1\r\nHost: front.test:19962\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 502), "oversized upstream headers -> 502");
    free(r);

    r = exchange(PROXY_PORT,
                 "GET /dead/x HTTP/1.1\r\nHost: front.test:19962\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 502), "unreachable upstream -> 502");
    free(r);

    /* #1553: dot segments are resolved before routing, so "/api/../admin"
     * is "/admin" (no rule), and the upstream sees the canonical path. */
    r = exchange(
        PROXY_PORT,
        "GET /api/../admin HTTP/1.1\r\nHost: front.test:19962\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 404), "dot-dot path resolved before matching -> 404");
    free(r);

    r = exchange(PROXY_PORT, "GET //api/x/.././%65cho HTTP/1.1\r\nHost: front.test:19962\r\n"
                             "Connection: close\r\n\r\n");
    CHECK(status_is(r, 200) && has(r, "method=GET path=/v1/echo "),
          "respelled path normalized before proxying");
    free(r);

    r = exchange(
        PROXY_PORT,
        "GET /../api/echo HTTP/1.1\r\nHost: front.test:19962\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 400), "dot-dot above the root -> 400");
    free(r);

    r = exchange(PROXY_PORT,
                 "GET /api%2fecho HTTP/1.1\r\nHost: front.test:19962\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 400), "encoded slash -> 400");
    free(r);

    r = exchange(PROXY_PORT,
                 "GET /other HTTP/1.1\r\nHost: front.test:19962\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 404), "unmatched path -> 404");
    free(r);

    r = exchange(PROXY_PORT,
                 "GET /api/echo HTTP/1.1\r\nHost: 127.0.0.1:19962\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 421), "same port, other Host -> 421");
    free(r);

    /* WebSocket upgrades on a cleartext HTTP/1.1 front are now passed through
     * to the resolved upstream; see test_ws_passthrough(). A non-h1 front
     * still rejects them with 501 (proxy_front_is_plain_h1). */

    /* Two requests on one keep-alive connection: the deferred path re-arms. */
    r = exchange(
        PROXY_PORT,
        "GET /api/echo?n=1 HTTP/1.1\r\nHost: front.test:19962\r\n\r\n"
        "GET /api/echo?n=2 HTTP/1.1\r\nHost: front.test:19962\r\nConnection: close\r\n\r\n");
    if (!(has(r, "query=n=1") && has(r, "query=n=2")))
        printf("       response: %s\n", r ? r : "(null)");
    CHECK(has(r, "query=n=1") && has(r, "query=n=2"), "pipelined keep-alive requests");
    CHECK(r && strstr(r, "query=n=1") < strstr(r, "query=n=2"), "responses stay in order");
    free(r);

    printf("end-to-end (multiport, port forward, auto promote)\n");
    r = exchange(FWD_PORT, "GET /fwd/echo HTTP/1.1\r\nHost: anything\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 200) && has(r, "path=/fwd/echo"), "port forward keeps the path");
#ifdef CWIST_HTTP3
    CHECK(has(r, "Alt-Svc: h3=\":19963\""), "auto promote advertises h3 on the origin port");
#endif
    free(r);

    r = exchange(FWD_PORT2,
                 "GET /echo HTTP/1.1\r\nHost: only.test:19964\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 200) && has(r, "path=/fwd/echo"), "virtual host rule on second port");
    free(r);

    r = exchange(FWD_PORT2,
                 "GET /echo HTTP/1.1\r\nHost: other.test:19964\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 421), "Host naming no origin -> 421");
    free(r);
}

/* --- TLS level handling ------------------------------------------------------ */

typedef struct {
    char *data;
    size_t len;
} buf_t;

static size_t buf_write(void *p, size_t sz, size_t n, void *u) {
    buf_t *b = (buf_t *)u;
    size_t add = sz * n;
    char *grown = realloc(b->data, b->len + add + 1);
    if (!grown) return 0;
    b->data = grown;
    memcpy(b->data + b->len, p, add);
    b->len += add;
    b->data[b->len] = '\0';
    return add;
}

/* GET https://localhost:<port><path> offering only @p groups; returns the
 * status (or -1) and the body in *body (caller frees). */
static long tls_get(int port, const char *path, const char *groups, bool h2, char **body) {
    CURL *c = curl_easy_init();
    char url[128];
    snprintf(url, sizeof(url), "https://localhost:%d%s", port, path);
    buf_t b = {0};
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_CAINFO, g_cert);
    curl_easy_setopt(c, CURLOPT_SSL_EC_CURVES, groups);
    curl_easy_setopt(c, CURLOPT_SSLVERSION, (long)CURL_SSLVERSION_TLSv1_3);
    curl_easy_setopt(c, CURLOPT_HTTP_VERSION,
                     (long)(h2 ? CURL_HTTP_VERSION_2TLS : CURL_HTTP_VERSION_1_1));
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, 10000L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, buf_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    long status = -1;
    if (curl_easy_perform(c) == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    long ver = 0;
    curl_easy_getinfo(c, CURLINFO_HTTP_VERSION, &ver);
    if (h2 && status > 0 && ver != CURL_HTTP_VERSION_2_0) status = -2; /* not h2 */
    curl_easy_cleanup(c);
    *body = b.data;
    return status;
}

#define PQ_GROUP "group=11ec" /* X25519MLKEM768 */
#define X25519_GROUP "group=001d"

static bool tls_pq_supported(void) {
    char *b = NULL;
    long st = tls_get(UP_PQ_PORT, "/echo", "X25519MLKEM768", false, &b);
    bool supported = st == 200 && has(b, PQ_GROUP);
    free(b);
    if (!supported) printf("  skip PQ assertions: libcurl cannot negotiate X25519MLKEM768\n");
    return supported;
}

static void test_tls_levels(void) {
    char *b = NULL;
    long st;
    bool pq = tls_pq_supported();

    printf("TLS level mirroring (no promotion)\n");
    if (pq) {
        st = tls_get(TLS_MIRROR_PORT, "/pq/echo", "X25519MLKEM768", false, &b);
        CHECK(st == 200 && has(b, "tls=0304") && has(b, PQ_GROUP),
              "PQ client -> PQ upstream keeps hybrid key exchange");
        free(b);
        st = tls_get(TLS_MIRROR_PORT, "/classic/echo", "X25519MLKEM768", false, &b);
        CHECK(st == 502, "PQ client -> classical-only upstream refused (no silent downgrade)");
        free(b);
    }
    st = tls_get(TLS_MIRROR_PORT, "/classic/echo", "X25519", false, &b);
    CHECK(st == 200 && has(b, "tls=0304") && has(b, X25519_GROUP),
          "classical client -> classical upstream allowed");
    free(b);
    if (pq) {
        st = tls_get(TLS_MIRROR_PORT, "/pq/echo", "X25519MLKEM768", true, &b);
        CHECK(st == 200 && has(b, PQ_GROUP), "same over HTTP/2 (TLS level read from the h2 conn)");
        free(b);
        st = tls_get(TLS_MIRROR_PORT, "/classic/echo", "X25519MLKEM768", true, &b);
        CHECK(st == 502, "HTTP/2 PQ client -> classical-only upstream refused");
        free(b);
    }
    st = tls_get(TLS_MIRROR_PORT, "/plain/echo", "X25519", false, &b);
    CHECK(st == 200 && has(b, "tls=none") && has(b, "xfp=https") &&
              (has(b, "fwd=for=127.0.0.1;proto=https;host=\"localhost:19974\"") ||
               has(b, "fwd=for=\"[::1]\";proto=https;host=\"localhost:19974\"")),
          "http:// target: TLS stripped, X-Forwarded-Proto https, RFC 7239 Forwarded");
    free(b);

    printf("TLS auto promotion\n");
    if (pq) {
        st = tls_get(TLS_PROMOTE_PORT, "/pq/echo", "X25519", false, &b);
        CHECK(st == 200 && has(b, PQ_GROUP), "classical client promoted to PQ upstream");
        free(b);
    }
    /* Holds without hybrid support too: the upstream leg then fails either way. */
    st = tls_get(TLS_PROMOTE_PORT, "/classic/echo", "X25519", false, &b);
    CHECK(st == 502, "promotion refuses an upstream without PQ key exchange");
    free(b);
    st = tls_get(TLS_PROMOTE_PORT, "/plain/echo", "X25519", false, &b);
    CHECK(st == 200 && has(b, "tls=none"), "promotion still strips TLS for http:// targets");
    free(b);
    if (pq) {
        st = tls_get(TLS_PROMOTE_PORT, "/pq/echo", "X25519MLKEM768", true, &b);
        CHECK(st == 200 && has(b, PQ_GROUP), "front accepts PQ clients over HTTP/2");
        free(b);
    }
}

/* --- HTTP/3 front ------------------------------------------------------------ */

#ifdef CWIST_HTTP3
static int h3_get(int port, const char *authority_host, const char *path, char *out, size_t cap) {
    cwist_http3_client *c = cwist_http3_client_create();
    cwist_http3_client_set_insecure(c, 1);
    cwist_http3_client_set_server(c, authority_host, (uint16_t)port);
    cwist_http3_client_set_timeout_ms(c, 5000);
    cwist_http3_client_set_conn_timeout_ms(c, 5000);
    cwist_http_response *res = NULL;
    int status = -1;
    out[0] = '\0';
    cwist_error_t e = cwist_http3_client_request(c, path, CWIST_HTTP_GET, NULL, NULL, 0, &res);
    if (cwist_error_is_ok(&e) && res) {
        status = (int)res->status_code;
        if (res->body && res->body->data) {
            snprintf(out, cap, "%.*s", (int)res->body->size, res->body->data);
        }
        cwist_http_response_destroy(res);
    }
    cwist_http3_client_destroy(c);
    return status;
}

static void test_h3_front(void) {
    printf("HTTP/3 front (deferred through the engine queue)\n");
    char body[2048];
    int st = h3_get(FWD_PORT, "127.0.0.1", "/fwd/echo?via=h3", body, sizeof(body));
    CHECK(st == 200 && has(body, "path=/fwd/echo query=via=h3"), "port forward over HTTP/3");
    st = h3_get(TLS_MIRROR_PORT, "localhost", "/plain/echo", body, sizeof(body));
    CHECK(st == 200 && has(body, "xfp=https"), "https origin over HTTP/3, TLS stripped");
    st = h3_get(TLS_MIRROR_PORT, "localhost", "/pq/echo", body, sizeof(body));
    CHECK(st == 200 && has(body, "tls=0304"), "HTTP/3 -> https upstream at TLS 1.3");
}
#else
static void test_h3_front(void) {
    printf("HTTP/3 front (skipped: CWIST_HTTP3=0)\n");
}
#endif

static int make_cert(void) {
    static char dir[] = "/tmp/cwist-proxy-test-XXXXXX";
    if (!mkdtemp(dir)) return -1;
    snprintf(g_cert, sizeof(g_cert), "%s/cert.pem", dir);
    snprintf(g_key, sizeof(g_key), "%s/key.pem", dir);
    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
             "openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 2 "
             "-keyout %s -out %s -subj /CN=localhost "
             "-addext subjectAltName=DNS:localhost,IP:127.0.0.1 >/dev/null 2>&1",
             g_key, g_cert);
    return system(cmd) == 0 ? 0 : -1;
}

static void remove_cert(void) {
    unlink(g_cert);
    unlink(g_key);
    char *slash = strrchr(g_cert, '/');
    if (slash) {
        *slash = '\0';
        rmdir(g_cert);
    }
}

static void test_ws_passthrough(void) {
    printf("WebSocket, CONNECT passthrough, and chunked streaming (cleartext HTTP/1.1 front)\n");
    int fd = connect_port(WS_PROXY_PORT);
    CHECK(fd >= 0, "connect to the WS proxy front");
    if (fd < 0) return;
    const char *up = "GET / HTTP/1.1\r\nHost: ws.test:19967\r\n"
                     "Upgrade: websocket\r\nConnection: Upgrade, X-Secret\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                     "Sec-WebSocket-Version: 13\r\n"
                     "Proxy-Authorization: Bearer proxy-secret\r\n"
                     "Forwarded: for=6.6.6.6\r\nX-Real-IP: 6.6.6.6\r\n"
                     "Keep-Alive: timeout=99\r\nTE: trailers\r\nTrailer: X-Trailer\r\n"
                     "X-Secret: must-not-forward\r\n\r\n";
    CHECK(write(fd, up, strlen(up)) == (ssize_t)strlen(up), "send upgrade request");
    char buf[4096];
    size_t used = 0;
    int got101 = 0;
    while (used < sizeof(buf) - 1) {
        ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - used);
        if (n <= 0) break;
        used += (size_t)n;
        buf[used] = 0;
        char *end = strstr(buf, "\r\n\r\n");
        if (end) {
            got101 = strncmp(buf, "HTTP/1.1 101", 12) == 0;
            break;
        }
    }
    CHECK(got101, "upstream 101 relayed back to the client");
    CHECK(has(buf, "X-Seen-Host: 127.0.0.1:19966"),
          "WS passthrough rewrites Host to upstream authority by default");
    const char *payload = "hello-websocket-bytes";
    CHECK(write(fd, payload, strlen(payload)) == (ssize_t)strlen(payload),
          "send post-upgrade bytes");
    char e[64];
    size_t eu = 0;
    while (eu < strlen(payload)) {
        ssize_t n = read(fd, e + eu, sizeof(e) - 1 - eu);
        if (n <= 0) break;
        eu += (size_t)n;
    }
    e[eu] = 0;
    CHECK(strcmp(e, payload) == 0, "bytes relayed bidirectionally after the upgrade");
    close(fd);

    /* #1868: preserve_host=true keeps client Host header on WS upgrades. */
    fd = connect_port(WS_PRESERVE_PROXY_PORT);
    CHECK(fd >= 0, "connect to preserve_host WS proxy front");
    if (fd >= 0) {
        const char *up_ph = "GET / HTTP/1.1\r\nHost: preserve.test:19978\r\n"
                            "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                            "Sec-WebSocket-Version: 13\r\n\r\n";
        CHECK(write(fd, up_ph, strlen(up_ph)) == (ssize_t)strlen(up_ph),
              "send preserve_host WS upgrade request");
        used = 0;
        got101 = 0;
        buf[0] = 0;
        while (used < sizeof(buf) - 1) {
            ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - used);
            if (n <= 0) break;
            used += (size_t)n;
            buf[used] = 0;
            if (strstr(buf, "\r\n\r\n")) {
                got101 = strncmp(buf, "HTTP/1.1 101", 12) == 0;
                break;
            }
        }
        CHECK(got101 && has(buf, "X-Seen-Host: preserve.test:19978"),
              "WS passthrough honors cwist_proxy.preserve_host");
        close(fd);
    }

    /* Chunked upstream response streamed back as HTTP/1.1 chunked */
    char *r = exchange(WS_PROXY_PORT,
                       "GET /chunked HTTP/1.1\r\nHost: ws.test:19967\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 200), "chunked upstream status 200");
    CHECK(has_header_ci(r, "Transfer-Encoding") && !has_header_ci(r, "Content-Length"),
          "streamed chunked response uses Transfer-Encoding: chunked without Content-Length");
    CHECK(has(r, "X-Stream: yes") && has(r, "5\r\nhello\r\n") && has(r, "6\r\n world\r\n") &&
              has(r, "0\r\n\r\n"),
          "chunked upstream body streamed in chunks");
    free(r);

    /* #1920: HTTP/1.0 client receiving chunked and close-delimited upstream responses */
    r = exchange(WS_PROXY_PORT, "GET /chunked HTTP/1.0\r\nHost: ws.test:19967\r\n\r\n");
    CHECK(status_is(r, 200), "HTTP/1.0 chunked upstream status 200");
    CHECK(!has_header_ci(r, "Transfer-Encoding") && has(r, "Content-Length: 11") &&
              has(r, "\r\n\r\nhello world"),
          "HTTP/1.0 chunked upstream buffered with full body and Content-Length");
    free(r);

    r = exchange(WS_PROXY_PORT, "GET /close-delim HTTP/1.0\r\nHost: ws.test:19967\r\n\r\n");
    CHECK(status_is(r, 200), "HTTP/1.0 close-delimited upstream status 200");
    CHECK(has(r, "Content-Length: 10") && has(r, "\r\n\r\nclose-body"),
          "HTTP/1.0 close-delimited upstream returns full body");
    free(r);

    /* #1920: duplicate identical Content-Length headers collapsed to one */
    r = exchange(WS_PROXY_PORT,
                 "GET /dup-clen HTTP/1.1\r\nHost: ws.test:19967\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 200) && count_header_ci(r, "Content-Length") == 1 &&
              has(r, "\r\n\r\nhello"),
          "duplicate identical Content-Length collapsed on GET");
    free(r);

    r = exchange(WS_PROXY_PORT,
                 "HEAD /dup-clen HTTP/1.1\r\nHost: ws.test:19967\r\nConnection: close\r\n\r\n");
    CHECK(status_is(r, 200) && count_header_ci(r, "Content-Length") == 1 &&
              has(r, "Content-Length: 5"),
          "duplicate identical Content-Length collapsed on HEAD");
    free(r);

    /* #1920: non-GET WebSocket upgrade must not be rewritten to GET or tunnelled */
    r = exchange(WS_PROXY_PORT,
                 "POST / HTTP/1.1\r\nHost: ws.test:19967\r\n"
                 "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                 "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                 "Sec-WebSocket-Version: 13\r\n"
                 "Content-Length: 4\r\nConnection: close\r\n\r\nbody");
    CHECK(status_is(r, 501), "POST WebSocket upgrade refused with 501 (not rewritten to GET)");
    free(r);

    r = exchange(WS_PROXY_PORT,
                 "PUT / HTTP/1.1\r\nHost: ws.test:19967\r\n"
                 "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                 "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                 "Sec-WebSocket-Version: 13\r\n\r\n");
    CHECK(status_is(r, 501), "PUT WebSocket upgrade refused with 501");
    free(r);

    /* #1920: pipelined POST body with immediate disconnect (abort race safety) */
    {
        int pfd = connect_port(PROXY_PORT);
        CHECK(pfd >= 0, "connect for pipelined POST abort test");
        if (pfd >= 0) {
            size_t blen = 32768;
            char *pbody = malloc(blen + 1);
            memset(pbody, 'A', blen);
            pbody[blen] = '\0';
            char hdrs[512];
            int hlen = snprintf(hdrs, sizeof(hdrs),
                                "GET /api/echo HTTP/1.1\r\nHost: front.test:19962\r\n\r\n"
                                "POST /api/echo HTTP/1.1\r\nHost: front.test:19962\r\n"
                                "Content-Type: text/plain\r\nContent-Length: %zu\r\n\r\n",
                                blen);
            (void)!write(pfd, hdrs, (size_t)hlen);
            (void)!write(pfd, pbody, blen);
            struct linger lg = {.l_onoff = 1, .l_linger = 0};
            setsockopt(pfd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
            close(pfd);
            free(pbody);
            usleep(50000);
            char *probe = exchange(
                PROXY_PORT,
                "GET /api/echo HTTP/1.1\r\nHost: front.test:19962\r\nConnection: close\r\n\r\n");
            CHECK(status_is(probe, 200), "proxy healthy after pipelined POST abort");
            free(probe);
        }
    }

    /* CONNECT tunnel passthrough to registered upstream */
    fd = connect_port(WS_PROXY_PORT);
    CHECK(fd >= 0, "connect for CONNECT passthrough");
    if (fd >= 0) {
        const char *conn_req = "CONNECT ws.test:19967 HTTP/1.1\r\nHost: ws.test:19967\r\n\r\n";
        CHECK(write(fd, conn_req, strlen(conn_req)) == (ssize_t)strlen(conn_req),
              "send CONNECT request");
        used = 0;
        int got200 = 0;
        while (used < sizeof(buf) - 1) {
            ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - used);
            if (n <= 0) break;
            used += (size_t)n;
            buf[used] = 0;
            if (strstr(buf, "\r\n\r\n")) {
                got200 = strncmp(buf, "HTTP/1.1 200 Connection Established\r\n\r\n", 39) == 0;
                break;
            }
        }
        CHECK(got200, "CONNECT returns 200 Connection Established");
        const char *tun_msg = "hello-connect-tunnel";
        CHECK(write(fd, tun_msg, strlen(tun_msg)) == (ssize_t)strlen(tun_msg),
              "send bytes through CONNECT tunnel");
        eu = 0;
        while (eu < strlen(tun_msg)) {
            ssize_t n = read(fd, e + eu, sizeof(e) - 1 - eu);
            if (n <= 0) break;
            eu += (size_t)n;
        }
        e[eu] = 0;
        CHECK(strcmp(e, tun_msg) == 0, "CONNECT tunnel relays bytes bidirectionally");
        close(fd);
    }

    /* #1868: CONNECT tunnel propagates client TCP half-close (SHUT_WR) and
     * still delivers upstream's post-FIN response back to the client. */
    fd = connect_port(WS_PROXY_PORT);
    CHECK(fd >= 0, "connect for CONNECT half-close test");
    if (fd >= 0) {
        const char *conn_req = "CONNECT ws.test:19967 HTTP/1.1\r\nHost: ws.test:19967\r\n\r\n";
        CHECK(write(fd, conn_req, strlen(conn_req)) == (ssize_t)strlen(conn_req),
              "send CONNECT half-close request");
        used = 0;
        int got200 = 0;
        while (used < sizeof(buf) - 1) {
            ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - used);
            if (n <= 0) break;
            used += (size_t)n;
            buf[used] = 0;
            if (strstr(buf, "\r\n\r\n")) {
                got200 = strncmp(buf, "HTTP/1.1 200 Connection Established\r\n\r\n", 39) == 0;
                break;
            }
        }
        CHECK(got200, "CONNECT half-close returns 200");
        CHECK(write(fd, "HALFCLOSE", 9) == 9, "send HALFCLOSE marker through tunnel");
        CHECK(shutdown(fd, SHUT_WR) == 0, "client half-close SHUT_WR");
        struct timeval tv = {.tv_sec = 3};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        eu = 0;
        while (eu < sizeof(e) - 1) {
            ssize_t n = read(fd, e + eu, sizeof(e) - 1 - eu);
            if (n <= 0) break;
            eu += (size_t)n;
        }
        e[eu] = 0;
        CHECK(strcmp(e, "AFTER_FIN") == 0,
              "CONNECT tunnel propagates SHUT_WR and returns upstream post-FIN reply");
        close(fd);
    }

    r = exchange(WS_PROXY_PORT,
                 "CONNECT nope.test:19967 HTTP/1.1\r\nHost: nope.test:19967\r\n\r\n");
    CHECK(status_is(r, 421), "CONNECT to unregistered authority -> 421");
    free(r);

    r = exchange(WS_PROXY_PORT, "CONNECT other.test:19967 HTTP/1.1\r\nHost: ws.test:19967\r\n\r\n");
    CHECK(status_is(r, 400), "CONNECT target mismatch with Host -> 400");
    free(r);

    r = exchange(WS_PROXY_PORT, "CONNECT ws.test HTTP/1.1\r\nHost: ws.test:19967\r\n\r\n");
    CHECK(status_is(r, 400), "CONNECT without explicit port -> 400");
    free(r);
}


/* Whether a connection is waiting in the backlog of the never-accepting
 * listener @p sink, i.e. whether the proxy dialed it. */
static int sink_was_dialed(int sink) {
    int c = accept(sink, NULL, NULL);
    if (c < 0) return !(errno == EAGAIN || errno == EWOULDBLOCK);
    close(c);
    return 1;
}

/* #1608: a CONNECT tunnel is a byte pipe to the whole upstream, so it is only
 * opened for an authority-form target (RFC 9110 section 9.3.6) whose rule
 * covers the whole host. Rules that expose part of an upstream point at a
 * sink listener that never accepts; any dial shows up in its backlog. */
static void test_connect_scope(void) {
    printf("CONNECT target form and rule scope\n");
    int sink = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    if (sink >= 0) setsockopt(sink, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(CONNECT_SINK_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int sink_ok = sink >= 0 && bind(sink, (struct sockaddr *)&a, sizeof(a)) == 0 &&
                  listen(sink, 16) == 0 && fcntl(sink, F_SETFL, O_NONBLOCK) == 0;
    CHECK(sink_ok, "sink upstream listening");
    if (!sink_ok) {
        if (sink >= 0) close(sink);
        return;
    }

    /* Non-authority-form targets. */
    char *r = exchange(WS_PROXY_PORT, "CONNECT /api HTTP/1.1\r\nHost: pfx.test:19967\r\n\r\n");
    CHECK(status_is(r, 400), "origin-form CONNECT to a prefix rule -> 400");
    free(r);
    r = exchange(WS_PROXY_PORT, "CONNECT /api/x HTTP/1.1\r\nHost: sub.test:19967\r\n\r\n");
    CHECK(status_is(r, 400), "origin-form CONNECT under a target-prefix rule -> 400");
    free(r);
    r = exchange(WS_PROXY_PORT, "CONNECT / HTTP/1.1\r\nHost: ws.test:19967\r\n\r\n");
    CHECK(status_is(r, 400), "origin-form CONNECT to a whole-host rule -> 400");
    free(r);
    r = exchange(WS_PROXY_PORT, "CONNECT * HTTP/1.1\r\nHost: pfx.test:19967\r\n\r\n");
    CHECK(status_is(r, 400), "asterisk-form CONNECT -> 400");
    free(r);
    r = exchange(WS_PROXY_PORT,
                 "CONNECT http://pfx.test:19967/api HTTP/1.1\r\nHost: pfx.test:19967\r\n\r\n");
    CHECK(status_is(r, 400), "absolute-form CONNECT -> 400");
    free(r);
    CHECK(!sink_was_dialed(sink), "non-authority-form CONNECT never reached the upstream");

    /* Authority-form, but the rule exposes only part of the upstream. */
    r = exchange(WS_PROXY_PORT,
                 "CONNECT sub.test:19967 HTTP/1.1\r\nHost: sub.test:19967\r\n\r\n");
    CHECK(status_is(r, 403), "authority-form CONNECT to a target-prefix rule -> 403");
    free(r);
    r = exchange(WS_PROXY_PORT,
                 "CONNECT pfx.test:19967 HTTP/1.1\r\nHost: pfx.test:19967\r\n\r\n");
    CHECK(status_is(r, 403), "authority-form CONNECT to a route-prefix-only origin -> 403");
    free(r);
    CHECK(!sink_was_dialed(sink), "prefix-limited CONNECT refused without dialing");
    close(sink);
}


/* Read from @p fd into @p buf until the peer closes or @p ms pass without data. */
static size_t read_for(int fd, char *buf, size_t cap, int ms) {
    struct timeval tv = {.tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    size_t used = 0;
    buf[0] = 0;
    while (used < cap - 1) {
        ssize_t n = read(fd, buf + used, cap - 1 - used);
        if (n <= 0) break;
        used += (size_t)n;
        buf[used] = 0;
    }
    return used;
}

#define STRICT_UPGRADE(path)                                  \
    "GET " path " HTTP/1.1\r\nHost: strict.test:19967\r\n"    \
    "Upgrade: websocket\r\nConnection: Upgrade\r\n"           \
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"         \
    "Sec-WebSocket-Version: 13\r\n\r\n"
#define STRICT_SMUGGLE "GET /smuggled HTTP/1.1\r\nHost: strict.test:19967\r\n\r\n"

/* Send an upgrade to @p path with a second request pipelined behind it, read
 * what comes back, then try one more request on the same connection. */
static void ws_upgrade_refused(const char *path_req, int want_status, const char *want_body,
                               const char *what) {
    char msg[160];
    int fd = connect_port(WS_PROXY_PORT);
    snprintf(msg, sizeof(msg), "%s: connect", what);
    CHECK(fd >= 0, msg);
    if (fd < 0) return;
    char req[512];
    snprintf(req, sizeof(req), "%s%s", path_req, STRICT_SMUGGLE);
    snprintf(msg, sizeof(msg), "%s: send upgrade with a pipelined request", what);
    CHECK(write(fd, req, strlen(req)) == (ssize_t)strlen(req), msg);
    static char buf[8192];
    read_for(fd, buf, sizeof(buf), 1500);
    snprintf(msg, sizeof(msg), "%s: client gets %d", what, want_status);
    CHECK(status_is(buf, want_status), msg);
    if (want_body) {
        snprintf(msg, sizeof(msg), "%s: upstream body passed on", what);
        CHECK(has(buf, want_body), msg);
    }
    snprintf(msg, sizeof(msg), "%s: response closes the connection", what);
    CHECK(has_header_ci(buf, "Connection") && has(buf, "close"), msg);
    snprintf(msg, sizeof(msg), "%s: pipelined request does not reach the upstream", what);
    CHECK(!has(buf, "SMUGGLED"), msg);
    (void)!write(fd, STRICT_SMUGGLE, strlen(STRICT_SMUGGLE));
    read_for(fd, buf, sizeof(buf), 1000);
    snprintf(msg, sizeof(msg), "%s: later request does not reach the upstream", what);
    CHECK(!has(buf, "SMUGGLED"), msg);
    close(fd);
}

/* #1604: the relay starts only after the upstream answered with a valid 101. */
static void test_ws_upgrade_checked(void) {
    printf("WebSocket passthrough waits for a valid upstream 101\n");
    ws_upgrade_refused(STRICT_UPGRADE("/r400"), 400, "bad upgrade", "upstream 400");
    ws_upgrade_refused(STRICT_UPGRADE("/r200"), 200, "plain-route", "upstream 200");
    ws_upgrade_refused(STRICT_UPGRADE("/r101bad"), 502, NULL, "101 with a wrong accept");

    char *r = exchange(WS_PROXY_PORT, "GET /r101 HTTP/1.1\r\nHost: strict.test:19967\r\n"
                                      "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                                      "Sec-WebSocket-Version: 13\r\n\r\n");
    CHECK(status_is(r, 400), "upgrade without Sec-WebSocket-Key -> 400");
    free(r);

    int fd = connect_port(WS_PROXY_PORT);
    CHECK(fd >= 0, "valid 101: connect");
    if (fd < 0) return;
    const char *up = STRICT_UPGRADE("/r101");
    CHECK(write(fd, up, strlen(up)) == (ssize_t)strlen(up), "valid 101: send upgrade");
    usleep(50000);
    CHECK(write(fd, "EARLY", 5) == 5, "valid 101: send bytes before the 101 arrives");
    static char buf[4096];
    size_t used = 0;
    buf[0] = 0;
    while (used < sizeof(buf) - 1 && !strstr(buf, "EARLY")) {
        ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - used);
        if (n <= 0) break;
        used += (size_t)n;
        buf[used] = 0;
    }
    CHECK(status_is(buf, 101), "valid 101: relayed to the client");
    CHECK(has(buf, "X-Early-Bytes: no"), "valid 101: no client byte reached the upstream first");
    char *tail = strstr(buf, "\r\n\r\n");
    CHECK(tail && strncmp(tail + 4, "TAIL", 4) == 0,
          "valid 101: upstream bytes sent right after the head are forwarded");
    CHECK(has(buf, "TAILEARLY"), "valid 101: held client bytes relayed after the 101");
    const char *payload = "after-upgrade";
    CHECK(write(fd, payload, strlen(payload)) == (ssize_t)strlen(payload),
          "valid 101: send through the tunnel");
    char e[64];
    size_t eu = 0;
    while (eu < strlen(payload)) {
        ssize_t n = read(fd, e + eu, sizeof(e) - 1 - eu);
        if (n <= 0) break;
        eu += (size_t)n;
    }
    e[eu] = 0;
    CHECK(strcmp(e, payload) == 0, "valid 101: tunnel relays both ways");
    close(fd);
}

/* Read one response head (through the blank line) from @p fd. */
static void read_head(int fd, char *buf, size_t cap) {
    size_t used = 0;
    buf[0] = 0;
    while (used < cap - 1 && !strstr(buf, "\r\n\r\n")) {
        ssize_t n = read(fd, buf + used, cap - 1 - used);
        if (n <= 0) break;
        used += (size_t)n;
        buf[used] = 0;
    }
}

/* #1582: with every tunnel slot taken, CONNECT answers 503 instead of
 * 200 Connection Established followed by a 503 inside the "tunnel". */
static void test_connect_tunnel_limit(void) {
    printf("CONNECT tunnel limit (one slot)\n");
    const char *conn_req = "CONNECT lim.test:19968 HTTP/1.1\r\nHost: lim.test:19968\r\n\r\n";
    int fd1 = connect_port(LIMIT_PROXY_PORT);
    CHECK(fd1 >= 0, "connect for the first CONNECT");
    if (fd1 < 0) return;
    CHECK(write(fd1, conn_req, strlen(conn_req)) == (ssize_t)strlen(conn_req),
          "send the first CONNECT");
    char buf[1024];
    read_head(fd1, buf, sizeof(buf));
    CHECK(strncmp(buf, "HTTP/1.1 200 Connection Established\r\n\r\n", 39) == 0,
          "first CONNECT gets the only tunnel");
    const char *msg = "slot-held";
    CHECK(write(fd1, msg, strlen(msg)) == (ssize_t)strlen(msg), "send through the first tunnel");
    char e[64];
    size_t eu = 0;
    while (eu < strlen(msg)) {
        ssize_t n = read(fd1, e + eu, sizeof(e) - 1 - eu);
        if (n <= 0) break;
        eu += (size_t)n;
    }
    e[eu] = 0;
    CHECK(strcmp(e, msg) == 0, "first tunnel relays");

    int fd2 = connect_port(LIMIT_PROXY_PORT);
    CHECK(fd2 >= 0, "connect for the second CONNECT");
    if (fd2 >= 0) {
        CHECK(write(fd2, conn_req, strlen(conn_req)) == (ssize_t)strlen(conn_req),
              "send the second CONNECT");
        read_head(fd2, buf, sizeof(buf));
        CHECK(strncmp(buf, "HTTP/1.1 503 ", 13) == 0,
              "second CONNECT is refused with 503, not 200 then 503");
        close(fd2);
    }
    close(fd1);
}

static void test_ws_upgrade_does_not_block_reactor(void) {
    printf("deferred WS upgrade does not block reactor (#1699)\n");
    int slow_fd = connect_port(DEFER_PROXY_PORT);
    CHECK(slow_fd >= 0, "connect for stalling WS upgrade");
    if (slow_fd < 0) return;

    static const char ws_req[] =
        "GET / HTTP/1.1\r\n"
        "Host: slow.test:19977\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    CHECK(write(slow_fd, ws_req, sizeof(ws_req) - 1) == (ssize_t)(sizeof(ws_req) - 1),
          "send stalling WS upgrade");
    usleep(100000);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int fast_fd = connect_port(DEFER_PROXY_PORT);
    CHECK(fast_fd >= 0, "connect for concurrent GET");
    if (fast_fd >= 0) {
        static const char get_req[] =
            "GET /api/echo HTTP/1.1\r\nHost: fast.test:19977\r\nConnection: close\r\n\r\n";
        CHECK(write(fast_fd, get_req, sizeof(get_req) - 1) == (ssize_t)(sizeof(get_req) - 1),
              "send concurrent GET");
        char buf[1024];
        read_head(fast_fd, buf, sizeof(buf));
        clock_gettime(CLOCK_MONOTONIC, &t1);
        long ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_nsec - t0.tv_nsec) / 1000000L;
        CHECK(strncmp(buf, "HTTP/1.1 200 ", 13) == 0, "concurrent GET returns 200");
        CHECK(ms < 1000, "concurrent GET completes while WS upgrade stalls");
        close(fast_fd);
    }

    char sbuf[512];
    read_head(slow_fd, sbuf, sizeof(sbuf));
    CHECK(strncmp(sbuf, "HTTP/1.1 502 ", 13) == 0 || strncmp(sbuf, "HTTP/1.1 504 ", 13) == 0,
          "stalled WS upgrade returns 502/504 after upstream closes");
    close(slow_fd);
}

static void test_lb_and_failover(void) {
    printf("end-to-end load balancing and passive failover\n");
    for (int i = 0; i < 4; i++) {
        char *r = exchange(
            PROXY_PORT,
            "GET /lb/echo HTTP/1.1\r\nHost: front.test:19962\r\nConnection: close\r\n\r\n");
        CHECK(status_is(r, 200) && has(r, "path=/v1/echo"),
              "LB request succeeds via failover from dead peer to live peer");
        free(r);
    }
}

/* RFC 9110 section 9.2.2: a proxy must not retry a non-idempotent request that
 * the first upstream may already have processed. */
static void test_failover_does_not_replay(void) {
    printf("failover and non-idempotent requests\n");
    static const struct {
        const char *method, *route, *msg;
        int want;
    } cases[] = {
        {"POST", "/drop-post", "POST taken by a peer that then died is not sent to another", 502},
        {"GET", "/drop-get", "GET still fails over after it was sent", 200},
        {"PUT", "/drop-put", "PUT still fails over after it was sent", 200},
        {"POST", "/refused-post", "POST still fails over when the peer refused to connect", 200},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        bool get = strcmp(cases[i].method, "GET") == 0;
        char req[256];
        snprintf(req, sizeof(req),
                 "%s %s/echo HTTP/1.1\r\nHost: front.test:19962\r\n%sConnection: close\r\n\r\n%s",
                 cases[i].method, cases[i].route, get ? "" : "Content-Length: 5\r\n",
                 get ? "" : "pay=1");
        char *r = exchange(PROXY_PORT, req);
        CHECK(status_is(r, cases[i].want) &&
                  (has(r, "path=/v1/echo") != 0) == (cases[i].want == 200) &&
                  (get || cases[i].want != 200 || has(r, "body=pay=1")),
              cases[i].msg);
        free(r);
    }
}

static int size_upstream_hits(int port) {
    char *r = exchange(port, "GET /hits HTTP/1.1\r\nHost: up\r\nConnection: close\r\n\r\n");
    const char *h = r ? strstr(r, "hits=") : NULL;
    int hits = h ? atoi(h + 5) : -1;
    free(r);
    return hits;
}

/* An answer over the proxy's own size limit comes from a working peer: the
 * request must not go to another peer, and the peer must stay in rotation. */
static void test_size_limit_keeps_peer(void) {
    printf("response over the size limit and passive failover\n");
    static const struct {
        const char *route, *kind, *version, *msg;
        bool started; /* the answer streams, so 200 is out before the limit hits */
    } cases[] = {
        {"/length", "length", "1.1", "Content-Length over the limit", false},
        {"/chunked", "chunked", "1.0", "buffered chunked body over the limit", false},
        {"/headers", "headers", "1.1", "too many header fields", false},
        {"/stream", "chunked", "1.1", "streamed chunked body over the limit", true},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char req[256], msg[160];
        int hits_a = size_upstream_hits(SIZE_UP_A_PORT);
        int hits_b = size_upstream_hits(SIZE_UP_B_PORT);
        snprintf(req, sizeof(req),
                 "GET %s/%s HTTP/%s\r\nHost: size.test:19986\r\nConnection: close\r\n\r\n",
                 cases[i].route, cases[i].kind, cases[i].version);
        char *r = exchange(SIZE_PROXY_PORT, req);
        snprintf(msg, sizeof(msg), "%s: %s", cases[i].msg,
                 cases[i].started ? "the stream is cut off" : "502");
        CHECK(cases[i].started ? status_is(r, 200) && !has(r, "\r\n0\r\n\r\n")
                               : r && strstr(r, " 502 ") == r + 8,
              msg);
        free(r);
        snprintf(msg, sizeof(msg), "%s: no second request", cases[i].msg);
        CHECK(hits_a >= 0 && size_upstream_hits(SIZE_UP_A_PORT) == hits_a + 1 && hits_b >= 0 &&
                  size_upstream_hits(SIZE_UP_B_PORT) == hits_b,
              msg);

        char order[5] = "";
        for (int j = 0; j < 4; j++) {
            snprintf(req, sizeof(req),
                     "GET %s/who HTTP/1.1\r\nHost: size.test:19986\r\nConnection: close\r\n\r\n",
                     cases[i].route);
            r = exchange(SIZE_PROXY_PORT, req);
            const char *body = status_is(r, 200) ? strstr(r, "\r\n\r\n") : NULL;
            order[j] = body && body[4] ? body[4] : '?';
            free(r);
        }
        snprintf(msg, sizeof(msg), "%s: both peers stay in rotation (%s)", cases[i].msg, order);
    CHECK(strcmp(order, "BABA") == 0, msg);
    }
}

static void test_active_health_shared_workers(void) {
    printf("active health checks shared across forked workers (#1986)\n");
    if (!g_health_a_status) {
        CHECK(false, "shared health toggle mmap");
        return;
    }

    int hits_a = 0, hits_b = 0;
    for (int i = 0; i < 16; i++) {
        char *r = exchange(
            HEALTH_PROXY_PORT,
            "GET /who HTTP/1.1\r\nHost: health.test:19989\r\nConnection: close\r\n\r\n");
        const char *body = status_is(r, 200) ? strstr(r, "\r\n\r\n") : NULL;
        if (body && body[4] == 'A') hits_a++;
        else if (body && body[4] == 'B') hits_b++;
        free(r);
    }
    CHECK(hits_a > 0 && hits_b > 0, "both upstreams receive traffic while healthy");

    /* Flip A's /health to 503; wait for parent health thread to propagate to all workers. */
    atomic_store_explicit(g_health_a_status, 503, memory_order_release);
    usleep(300000);
    hits_a = 0;
    hits_b = 0;
    for (int i = 0; i < 24; i++) {
        char *r = exchange(
            HEALTH_PROXY_PORT,
            "GET /who HTTP/1.1\r\nHost: health.test:19989\r\nConnection: close\r\n\r\n");
        const char *body = status_is(r, 200) ? strstr(r, "\r\n\r\n") : NULL;
        if (body && body[4] == 'A') hits_a++;
        else if (body && body[4] == 'B') hits_b++;
        free(r);
    }
    CHECK(hits_a == 0 && hits_b == 24,
          "all forked workers stop routing to actively unhealthy upstream");

    /* Recover A's /health to 200; verify traffic returns to both upstreams. */
    atomic_store_explicit(g_health_a_status, 200, memory_order_release);
    bool seen_a = false, seen_b = false;
    for (int round = 0; round < 40 && !(seen_a && seen_b); round++) {
        usleep(50000);
        for (int i = 0; i < 4; i++) {
            char *r = exchange(
                HEALTH_PROXY_PORT,
                "GET /who HTTP/1.1\r\nHost: health.test:19989\r\nConnection: close\r\n\r\n");
            const char *body = status_is(r, 200) ? strstr(r, "\r\n\r\n") : NULL;
            if (body && body[4] == 'A') seen_a = true;
            else if (body && body[4] == 'B') seen_b = true;
            free(r);
        }
    }
    CHECK(seen_a && seen_b, "recovered upstream rejoins rotation across forked workers");
}

static void test_h2_upstream(void) {
    printf("HTTP/2 upstream negotiation\n");
    char *b = NULL;
    long st = tls_get(TLS_MIRROR_PORT, "/h2up/ver", "X25519", false, &b);
    CHECK(st == 200 && has(b, "HTTP/2"),
          "https:// upstream negotiates HTTP/2 under CWIST_PROXY_UPSTREAM_HTTP_AUTO");
    free(b);
}

static SSL *tls_client_connect(SSL_CTX *ctx, int port, int *fd_out) {
    int fd = connect_port(port);
    if (fd < 0) return NULL;
    SSL *ssl = SSL_new(ctx);
    if (!ssl) {
        close(fd);
        return NULL;
    }
    SSL_set_fd(ssl, fd);
    if (SSL_connect(ssl) != 1) {
        SSL_free(ssl);
        close(fd);
        return NULL;
    }
    *fd_out = fd;
    return ssl;
}

static size_t ssl_read_head(SSL *ssl, char *buf, size_t cap) {
    size_t len = 0;
    while (len + 1 < cap) {
        int n = SSL_read(ssl, buf + len, (int)(cap - 1 - len));
        if (n <= 0) break;
        len += (size_t)n;
        buf[len] = '\0';
        if (strstr(buf, "\r\n\r\n")) break;
    }
    buf[len] = '\0';
    return len;
}

static void test_tls_ws_and_connect(void) {
    printf("TLS HTTP/1.1 WebSocket (wss://) and CONNECT passthrough\n");
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    CHECK(ctx != NULL, "create client SSL_CTX");
    if (!ctx) return;

    /* 1. wss:// WebSocket upgrade and bidirectional echo over TLS front. */
    int fd = -1;
    SSL *ssl = tls_client_connect(ctx, TLS_TUNNEL_PORT, &fd);
    CHECK(ssl != NULL, "TLS connect for wss:// passthrough");
    if (ssl) {
        static const char req[] =
            "GET /chat HTTP/1.1\r\n"
            "Host: tls-ws.test:19980\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n";
        CHECK(SSL_write(ssl, req, (int)(sizeof(req) - 1)) == (int)(sizeof(req) - 1),
              "send wss:// upgrade over TLS");
        char head[1024];
        ssl_read_head(ssl, head, sizeof(head));
        CHECK(strncmp(head, "HTTP/1.1 101 ", 13) == 0 &&
                  strstr(head, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != NULL,
              "wss:// front relays 101 Switching Protocols");

        static const char payload[] = "wss-relay-echo-test";
        CHECK(SSL_write(ssl, payload, (int)(sizeof(payload) - 1)) == (int)(sizeof(payload) - 1),
              "send wss:// payload over TLS");
        char echo[128];
        size_t got = 0;
        while (got < sizeof(payload) - 1) {
            int n = SSL_read(ssl, echo + got, (int)(sizeof(payload) - 1 - got));
            if (n <= 0) break;
            got += (size_t)n;
        }
        echo[got] = '\0';
        CHECK(got == sizeof(payload) - 1 && strcmp(echo, payload) == 0,
              "wss:// payload echoed bidirectionally over TLS");
        SSL_shutdown(ssl);
        SSL_free(ssl);
        close(fd);
    }

    /* 2. CONNECT tunnel over TLS HTTP/1.1 front. */
    fd = -1;
    ssl = tls_client_connect(ctx, TLS_TUNNEL_PORT, &fd);
    CHECK(ssl != NULL, "TLS connect for TLS CONNECT passthrough");
    if (ssl) {
        static const char creq[] =
            "CONNECT tls-ws.test:19980 HTTP/1.1\r\n"
            "Host: tls-ws.test:19980\r\n\r\n";
        CHECK(SSL_write(ssl, creq, (int)(sizeof(creq) - 1)) == (int)(sizeof(creq) - 1),
              "send CONNECT over TLS");
        char head[512];
        ssl_read_head(ssl, head, sizeof(head));
        CHECK(strncmp(head, "HTTP/1.1 200 ", 13) == 0,
              "TLS CONNECT returns 200 Connection Established");

        static const char cpayload[] = "tls-connect-tunnel-bytes";
        CHECK(SSL_write(ssl, cpayload, (int)(sizeof(cpayload) - 1)) == (int)(sizeof(cpayload) - 1),
              "send tunnel bytes over TLS CONNECT");
        char echo[128];
        size_t got = 0;
        while (got < sizeof(cpayload) - 1) {
            int n = SSL_read(ssl, echo + got, (int)(sizeof(cpayload) - 1 - got));
            if (n <= 0) break;
            got += (size_t)n;
        }
        echo[got] = '\0';
        CHECK(got == sizeof(cpayload) - 1 && strcmp(echo, cpayload) == 0,
              "TLS CONNECT relays bytes bidirectionally");
        SSL_shutdown(ssl);
        SSL_free(ssl);
        close(fd);
    }

    SSL_CTX_free(ctx);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IONBF, 0);
    test_path_safety();
    test_header_validation();
    test_body_grow();
    test_rules();
    test_load_balancing_rules();
    test_shared_health_fork();

    g_health_a_status = mmap(NULL, sizeof(*g_health_a_status), PROT_READ | PROT_WRITE,
                             MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (g_health_a_status != MAP_FAILED) {
        atomic_init(g_health_a_status, 200);
    } else {
        g_health_a_status = NULL;
    }

    if (make_cert() != 0) {
        printf("  FAIL could not create a test certificate (openssl CLI)\n");
        return 1;
    }
    curl_global_init(CURL_GLOBAL_DEFAULT);

    pid_t up = spawn(run_upstream);
    pid_t dropu = spawn(run_drop_upstream);
    pid_t szua = spawn(run_size_upstream_a);
    pid_t szub = spawn(run_size_upstream_b);
    pid_t szpx = spawn(run_size_proxy);
    pid_t hua = spawn(run_health_upstream_a);
    pid_t hub = spawn(run_health_upstream_b);
    pid_t hpx = spawn(run_health_proxy);
    pid_t px = spawn(run_single_port_proxy);
    pid_t mp = spawn(run_multiport_proxy);
    pid_t wsu = spawn(run_ws_upstream);
    pid_t wss = spawn(run_ws_strict_upstream);
    pid_t wsp = spawn(run_ws_proxy);
    pid_t wspp = spawn(run_ws_preserve_proxy);
    pid_t lim = spawn(run_limit_proxy);
    pid_t slowu = spawn(run_slow_ws_upstream);
    pid_t defpx = spawn(run_defer_proxy);
    pid_t upq = spawn(run_up_pq);
    pid_t ucl = spawn(run_up_classic);
    pid_t uph2 = spawn(run_up_h2);
    pid_t tlstun = spawn(run_tls_tunnel_proxy);
    pid_t tm = spawn(run_tls_mirror_proxy);
    pid_t tp = spawn(run_tls_promote_proxy);
    if (wait_port(UPSTREAM_PORT) != 0 || wait_port(PROXY_PORT) != 0 || wait_port(FWD_PORT) != 0 ||
        wait_port(FWD_PORT2) != 0 || wait_port(UP_PQ_PORT) != 0 ||
        wait_port(UP_CLASSIC_PORT) != 0 || wait_port(UP_H2_PORT) != 0 ||
        wait_port(TLS_TUNNEL_PORT) != 0 || wait_port(TLS_MIRROR_PORT) != 0 ||
        wait_port(TLS_PROMOTE_PORT) != 0 || wait_port(WS_UP_PORT) != 0 ||
        wait_port(WS_PROXY_PORT) != 0 || wait_port(WS_PRESERVE_PROXY_PORT) != 0 ||
        wait_port(LIMIT_PROXY_PORT) != 0 || wait_port(WS_STRICT_UP_PORT) != 0 ||
        wait_port(SLOW_WS_UP_PORT) != 0 || wait_port(DEFER_PROXY_PORT) != 0 ||
        wait_port(DROP_UP_PORT) != 0 || wait_port(SIZE_UP_A_PORT) != 0 ||
        wait_port(SIZE_UP_B_PORT) != 0 || wait_port(SIZE_PROXY_PORT) != 0 ||
        wait_port(HEALTH_UP_A_PORT) != 0 || wait_port(HEALTH_UP_B_PORT) != 0 ||
        wait_port(HEALTH_PROXY_PORT) != 0) {
        printf("  FAIL servers did not start\n");
        g_failures++;
    } else {
        test_end_to_end();
        test_lb_and_failover();
        test_failover_does_not_replay();
        test_size_limit_keeps_peer();
        test_active_health_shared_workers();
        test_tls_levels();
        test_h2_upstream();
        test_h3_front();
        test_ws_passthrough();
        test_tls_ws_and_connect();
        test_connect_scope();
        test_ws_upgrade_checked();
        test_connect_tunnel_limit();
        test_ws_upgrade_does_not_block_reactor();
    }
    stop_group(defpx);
    stop_group(slowu);
    stop_group(lim);
    stop_group(tp);
    stop_group(tm);
    stop_group(tlstun);
    stop_group(uph2);
    stop_group(ucl);
    stop_group(upq);
    stop_group(wspp);
    stop_group(wsp);
    stop_group(wss);
    stop_group(wsu);
    stop_group(px);
    stop_group(hpx);
    stop_group(hub);
    stop_group(hua);
    stop_group(szpx);
    stop_group(szub);
    stop_group(szua);
    stop_group(dropu);
    stop_group(mp);
    stop_group(up);
    if (g_health_a_status) {
        munmap(g_health_a_status, sizeof(*g_health_a_status));
        g_health_a_status = NULL;
    }
    curl_global_cleanup();
    remove_cert();

    if (g_failures) {
        printf("test_proxy: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_proxy: all passed\n");
    return 0;
}
