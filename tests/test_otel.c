/**
 * @file test_otel.c
 * @brief OpenTelemetry middleware: W3C traceparent handling, the trace id
 *        handlers read, and the OTLP/HTTP export a collector receives.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/otel.h>
#include <cwist/sys/app/middleware.h>
#include <cwist/sys/app/test_client.h>
#include <cwist/net/http/async.h>
#include <cwist/core/mem/gc.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../src/sys/app/otel.c"

#ifdef CWIST_TEST_WRAP
static _Atomic int fail_export_header;
cwist_error_t __real_cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                           const char *value);
cwist_error_t __wrap_cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                           const char *value) {
    if (fail_export_header)
        return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_http_header_add(head, key, value);
}
#endif

#define FAIL_IF(cond, msg)                      \
    do {                                        \
        if (cond) {                             \
            fprintf(stderr, "FAIL: %s\n", msg); \
            return 1;                           \
        }                                       \
    } while (0)

static void trace_id_handler(cwist_http_request *req, cwist_http_response *res) {
    const char *id = cwist_mw_otel_get_trace_id(req);
    cwist_sstring_assign(res->body, id ? id : "none");
    res->status_code = CWIST_HTTP_OK;
}

static void deferred_next(cwist_http_request *req, cwist_http_response *res) {
    cwist_async_defer(req, res);
}

static int is_lower_hex(const char *s, size_t len) {
    if (strlen(s) != len) return 0;
    for (size_t i = 0; i < len; i++) {
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0;
    }
    return 1;
}

/* GET / with an optional traceparent header; copies the response body. */
static int get_trace_id(cwist_test_client *client, const char *traceparent, char *out, size_t cap) {
    cwist_test_client_kv hdr = {"traceparent", traceparent};
    cwist_test_client_request_options opts = {
        .headers = traceparent ? &hdr : NULL,
        .header_count = traceparent ? 1 : 0,
    };
    cwist_http_response *res = cwist_test_client_request_ex(client, CWIST_HTTP_GET, "/", &opts);
    if (!res) return -1;
    int ok = res->status_code == CWIST_HTTP_OK && res->body && res->body->data;
    if (ok) snprintf(out, cap, "%s", res->body->data);
    cwist_http_response_destroy(res);
    return ok ? 0 : -1;
}

/* One-shot collector: a listening socket on an ephemeral loopback port. */
static int collector_listen(int *port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    if (fd < 0 || bind(fd, (struct sockaddr *)&addr, len) != 0 || listen(fd, 1) != 0 ||
        getsockname(fd, (struct sockaddr *)&addr, &len) != 0)
        return -1;
    *port = ntohs(addr.sin_port);
    return fd;
}

/* Accept one export, answer 200 and return what was received (headers+body). */
static int collector_receive(int lfd, char *buf, size_t cap) {
    struct pollfd p = {.fd = lfd, .events = POLLIN};
    if (poll(&p, 1, 5000) != 1) return -1;
    int fd = accept(lfd, NULL, NULL);
    if (fd < 0) return -1;
    size_t got = 0;
    p.fd = fd;
    while (got + 1 < cap && poll(&p, 1, 3000) == 1) {
        ssize_t n = read(fd, buf + got, cap - 1 - got);
        if (n <= 0) break;
        got += (size_t)n;
        buf[got] = '\0';
        if (strstr(buf, "]}]}]}")) break; /* end of the OTLP JSON body */
    }
    buf[got] = '\0';
    static const char ok[] = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}";
    (void)!write(fd, ok, sizeof(ok) - 1);
    close(fd);
    return 0;
}

int main(void) {
    int port = 0;
    int lfd = collector_listen(&port);
    FAIL_IF(lfd < 0, "collector socket");
    char endpoint[64];
    snprintf(endpoint, sizeof(endpoint), "http://127.0.0.1:%d/v1/traces", port);
    cwist_otel_cfg_t cfg = {.endpoint = endpoint, .service_name = "otel-test", .batch_size = 1};

    cwist_app *app = cwist_app_create();
    FAIL_IF(!app, "app create");
    cwist_middleware_func mw = cwist_mw_otel_trace(&cfg);
    FAIL_IF(!mw, "middleware create");
    cwist_app_use(app, mw);
    cwist_app_get(app, "/", trace_id_handler);

    cwist_test_client *client = cwist_test_client_create(app);
    FAIL_IF(!client, "client create");

    char id[64];
    FAIL_IF(get_trace_id(client, "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01", id,
                         sizeof(id)) != 0,
            "request with traceparent");
    FAIL_IF(strcmp(id, "4bf92f3577b34da6a3ce929d0e0e4736") != 0, "trace id from traceparent");

    static char export[16384];
    FAIL_IF(collector_receive(lfd, export, sizeof(export)) != 0, "span exported to collector");
    FAIL_IF(!strstr(export, "POST /v1/traces"), "OTLP/HTTP POST");
    FAIL_IF(!strstr(export, "\"otel-test\""), "service.name");
    FAIL_IF(!strstr(export, "\"traceId\":\"4bf92f3577b34da6a3ce929d0e0e4736\""), "span trace id");
    FAIL_IF(!strstr(export, "\"parentSpanId\":\"00f067aa0ba902b7\""), "parent span id");
    FAIL_IF(!strstr(export, "\"startTimeUnixNano\""), "span timestamps");

    FAIL_IF(get_trace_id(client, "00-00000000000000000000000000000000-00f067aa0ba902b7-01", id,
                         sizeof(id)) != 0 ||
                strcmp(id, "00000000000000000000000000000000") == 0 || !is_lower_hex(id, 32),
            "all-zero trace id is rejected and replaced");
    FAIL_IF(collector_receive(lfd, export, sizeof(export)) != 0, "replacement trace span exported");
    FAIL_IF(get_trace_id(client, "00-4BF92F3577B34DA6A3CE929D0E0E4736-00f067aa0ba902b7-01", id,
                         sizeof(id)) != 0 ||
                strcmp(id, "4bf92f3577b34da6a3ce929d0e0e4736") == 0,
            "uppercase traceparent is rejected");
    FAIL_IF(collector_receive(lfd, export, sizeof(export)) != 0, "uppercase rejection span exported");

    FAIL_IF(get_trace_id(client, NULL, id, sizeof(id)) != 0, "request without traceparent");
    FAIL_IF(!is_lower_hex(id, 32), "fresh 128-bit trace id without traceparent");
    FAIL_IF(collector_receive(lfd, export, sizeof(export)) != 0, "fresh trace span exported");

    /* #1877: honor traceparent sampled bit (flags & 0x01). */
    FAIL_IF(get_trace_id(client, "00-11112222333344445555666677778888-00f067aa0ba902b7-00", id,
                         sizeof(id)) != 0,
            "request with unsampled traceparent");
    FAIL_IF(strcmp(id, "11112222333344445555666677778888") != 0,
            "unsampled traceparent still exposes trace id to handler");
    {
        struct pollfd unsampled_p = {.fd = lfd, .events = POLLIN};
        FAIL_IF(poll(&unsampled_p, 1, 250) != 0,
                "unsampled (00) traceparent must not export span");
    }
    FAIL_IF(get_trace_id(client, "00-11112222333344445555666677778889-00f067aa0ba902b7-02", id,
                         sizeof(id)) != 0,
            "request with unsampled (02) traceparent");
    {
        struct pollfd unsampled_p = {.fd = lfd, .events = POLLIN};
        FAIL_IF(poll(&unsampled_p, 1, 250) != 0,
                "unsampled (02) traceparent must not export span");
    }

    /* #1877: custom OTLP export headers, CR/LF rejection, and full-GC survival. */
    {
        cwist_error_t herr = cwist_otel_set_header(NULL, "val");
        FAIL_IF(cwist_error_is_ok(&herr), "NULL header name rejected");
        herr = cwist_otel_set_header("", "val");
        FAIL_IF(cwist_error_is_ok(&herr), "empty header name rejected");
        herr = cwist_otel_set_header("Bad\r\nName", "val");
        FAIL_IF(cwist_error_is_ok(&herr), "CRLF header name rejected");
        herr = cwist_otel_set_header("Bad:Name", "val");
        FAIL_IF(cwist_error_is_ok(&herr), "colon header name rejected");
        herr = cwist_otel_set_header("Authorization", "Bearer tok\r\nX-Evil: 1");
        FAIL_IF(cwist_error_is_ok(&herr), "CRLF header value rejected");

        cwist_full_gc(true);
        herr = cwist_otel_set_header("Authorization", "Bearer initial-tok");
        FAIL_IF(!cwist_error_is_ok(&herr), "set Authorization header");
        herr = cwist_otel_set_header("authorization", "Bearer secret-1877");
        FAIL_IF(!cwist_error_is_ok(&herr), "update Authorization header case-insensitively");
        herr = cwist_otel_set_header("X-Tenant", "acme");
        FAIL_IF(!cwist_error_is_ok(&herr), "set X-Tenant header");
        cwist_gc_scope_flush();
        cwist_full_gc(false);

        FAIL_IF(get_trace_id(client, "00-aaaa2222333344445555666677778888-00f067aa0ba902b7-03", id,
                             sizeof(id)) != 0,
                "sampled (03) request with custom OTLP headers");
        FAIL_IF(collector_receive(lfd, export, sizeof(export)) != 0,
                "sampled (03) span exported with custom headers");
        FAIL_IF(!strstr(export, "Authorization: Bearer secret-1877"),
                "custom Authorization header received by collector");
        FAIL_IF(!strstr(export, "X-Tenant: acme"), "custom X-Tenant header received by collector");

        herr = cwist_otel_set_header("X-Tenant", NULL);
        FAIL_IF(!cwist_error_is_ok(&herr), "remove X-Tenant header");
        FAIL_IF(get_trace_id(client, NULL, id, sizeof(id)) != 0, "request after header removal");
        FAIL_IF(collector_receive(lfd, export, sizeof(export)) != 0, "span after header removal");
        FAIL_IF(strstr(export, "X-Tenant:") != NULL, "removed X-Tenant header no longer sent");
        FAIL_IF(!strstr(export, "Authorization: Bearer secret-1877"),
                "remaining Authorization header still sent");
    }

    FAIL_IF(cwist_mw_otel_get_trace_id(NULL), "NULL request");

    cwist_http_request *deferred_req = cwist_http_request_create();
    cwist_http_response *deferred_res = cwist_http_response_create();
    deferred_req->app = app;
    cwist_full_gc(true);
    mw(deferred_req, deferred_res, deferred_next);
    cwist_async *a = deferred_res->async;
    FAIL_IF(!a, "deferred async handle");
    cwist_async_dispatch_ack(a);
    FAIL_IF(!cwist_async_respond(a, CWIST_HTTP_SERVICE_UNAVAILABLE, "text/plain", "down", 4),
            "deferred response");
    cwist_full_gc(false);
    FAIL_IF(collector_receive(lfd, export, sizeof(export)) != 0, "deferred span exported");
    FAIL_IF(!strstr(export,
                    "\"key\":\"http.response.status_code\",\"value\":{\"intValue\":\"503\"}"),
            "deferred status recorded after completion");

#ifdef CWIST_TEST_WRAP
    fail_export_header = 1;
    FAIL_IF(get_trace_id(client, NULL, id, sizeof(id)) != 0, "request with failed export header");
    struct pollfd idle = {.fd = lfd, .events = POLLIN};
    int export_rc = poll(&idle, 1, 250);
    fail_export_header = 0;
    FAIL_IF(export_rc != 0, "export was sent despite header failure");
#endif
    close(lfd);

    cwist_test_client_destroy(client);
    cwist_app_destroy(app);
    otel_shutdown();
    FAIL_IF(g_otel.configured || g_otel.exporter_alive || g_otel.endpoint || g_otel.service_name ||
                g_otel.ring,
            "exporter shutdown releases process state");
    FAIL_IF(!g_otel.atfork_registered, "atfork registration tracked");

    /* Post-shutdown enqueue must not divide by zero, deref NULL, or respawn. */
    otel_span_t post = {.method = CWIST_HTTP_GET, .status = 200};
    otel_enqueue(&post);
    FAIL_IF(g_otel.exporter_alive || g_otel.count != 0,
            "post-shutdown otel_enqueue is a safe no-op");

    /* Re-initializing after shutdown must not register duplicate atfork hooks,
     * and full-GC flushes must not free g_otel.endpoint/service_name (#1858). */
    cwist_full_gc(true);
    cwist_middleware_func mw2 = cwist_mw_otel_trace(&cfg);
    FAIL_IF(!mw2 || !g_otel.configured || !g_otel.atfork_registered,
            "re-init after shutdown succeeds");
    cwist_gc_scope_flush();
    FAIL_IF(strcmp(g_otel.endpoint, endpoint) != 0 ||
                strcmp(g_otel.service_name, "otel-test") != 0,
            "g_otel strings survive full-GC flush");
    pid_t child = fork();
    FAIL_IF(child < 0, "fork after otel re-init");
    if (child == 0) _exit(0);
    int cstatus = 0;
    FAIL_IF(waitpid(child, &cstatus, 0) != child || !WIFEXITED(cstatus) ||
                WEXITSTATUS(cstatus) != 0,
            "child exits cleanly after otel re-init");
    otel_shutdown();
    cwist_full_gc(false);

    /* #1870: otel_shutdown() bounds total drain time across queued batches when
     * the collector never replies (stalled socket), instead of waiting
     * OTEL_EXPORT_TIMEOUT_MS per batch. */
    int stall_port = 0;
    int stall_fd = collector_listen(&stall_port);
    FAIL_IF(stall_fd < 0, "stall socket");
    char stall_ep[64];
    snprintf(stall_ep, sizeof(stall_ep), "http://127.0.0.1:%d/v1/traces", stall_port);
    cwist_otel_cfg_t stall_cfg = {
        .endpoint = stall_ep, .service_name = "otel-stall", .queue_cap = 32, .batch_size = 1};
    FAIL_IF(!cwist_mw_otel_trace(&stall_cfg), "stall init");
    for (int i = 0; i < 6; i++) {
        otel_span_t s = {.method = CWIST_HTTP_GET, .status = 200};
        snprintf(s.path, sizeof(s.path), "/stall/%d", i);
        otel_enqueue(&s);
    }
    uint64_t t0 = otel_mono_nanos();
    otel_shutdown();
    uint64_t elapsed_ms = (otel_mono_nanos() - t0) / 1000000ULL;
    close(stall_fd);
    FAIL_IF(elapsed_ms > 4500, "otel_shutdown exceeded bounded drain budget");

    printf("test_otel: OK\n");
    return 0;
}
