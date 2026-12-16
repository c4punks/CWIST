/**
 * @file test_http3_app_request.c
 * @brief HTTP/3 calls made on a request from inside a cwist_app route handler.
 *
 * While a route handler runs, req->private_data belongs to the app's
 * middleware executor, not to the HTTP/3 layer. cwist_http3_push_resource()
 * and the client address lookup used to read it as an lsquic stream there.
 * A real HTTP/3 client talks to a forked cwist_app server; the handlers
 * report what the calls returned.
 *
 * Also the two accessors a binding needs to send a datagram from a route
 * handler (#36): cwist_app_http3_context() to turn datagrams on for the
 * app's listener, and cwist_http3_request_conn() for the connection of the
 * request being handled.
 */

#include <cwist/net/http/http3.h>
#include <cwist/net/http/http3_client.h>
#include <cwist/sys/app/app.h>

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define TEST_PORT 19985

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

/* --- Server ---------------------------------------------------------------- */

static void ready_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring_assign(res->body, "ready");
}

/* The peer address, looked up while the route handler runs. */
static void ip_handler(cwist_http_request *req, cwist_http_response *res) {
    cwist_sstring *ip = cwist_http_request_client_ip(req);
    cwist_sstring_assign(res->body, ip && ip->data ? ip->data : "none");
    if (ip) cwist_sstring_destroy(ip);
}

/* Push is off on this server: the call must find the request's connection
 * and refuse, not read the middleware executor as a stream. */
static void push_handler(cwist_http_request *req, cwist_http_response *res) {
    char body[32];
    snprintf(body, sizeof(body), "push=%d", cwist_http3_push_resource(req, "/style.css", NULL));
    cwist_sstring_assign(res->body, body);
}

/* Sends a datagram to the client that made this request. */
static void dgram_handler(cwist_http_request *req, cwist_http_response *res) {
    void *conn = cwist_http3_request_conn(req);
    char body[32];
    snprintf(body, sizeof(body), "dgram=%d",
             conn ? cwist_http3_send_datagram(conn, "pong", 4) : -2);
    cwist_sstring_assign(res->body, body);
}

static void pass_mw(cwist_http_request *req, cwist_http_response *res, cwist_handler_func next) {
    next(req, res);
}

static void run_server(void) {
    setenv("CWIST_WORKERS", "1", 1);
    cwist_app *app = cwist_app_create();
    if (!app || cwist_app_use_http3(app, true).error.err_i16 != 0) _exit(2);
    /* The app's own HTTP/3 context: datagrams are off by default. */
    cwist_http3_context *h3 = cwist_app_http3_context(app);
    if (!h3 || h3 != app->h3_ctx) _exit(4);
    cwist_http3_set_datagram_enabled(h3, 1);
    cwist_app_use(app, pass_mw);
    cwist_app_get(app, "/ready", ready_handler);
    cwist_app_get(app, "/ip", ip_handler);
    cwist_app_get(app, "/push", push_handler);
    cwist_app_get(app, "/dgram", dgram_handler);
    _exit(cwist_app_listen(app, TEST_PORT) == 0 ? 0 : 3);
}

/* --- Client ---------------------------------------------------------------- */

static cwist_http3_client *new_client(void) {
    cwist_http3_client *c = cwist_http3_client_create();
    if (!c) exit(1);
    cwist_http3_client_set_insecure(c, 1);
    cwist_http3_client_enable_datagrams(c, 1);
    cwist_http3_client_set_server(c, "127.0.0.1", TEST_PORT);
    cwist_http3_client_set_timeout_ms(c, 5000);
    cwist_http3_client_set_conn_timeout_ms(c, 5000);
    return c;
}

static int h3_get(cwist_http3_client *c, const char *path, char *body, size_t cap) {
    cwist_http_response *res = NULL;
    int status = -1;
    body[0] = '\0';
    cwist_error_t e = cwist_http3_client_request(c, path, CWIST_HTTP_GET, NULL, NULL, 0, &res);
    if (cwist_error_is_ok(&e) && res) {
        status = (int)res->status_code;
        if (res->body && res->body->data)
            snprintf(body, cap, "%.*s", (int)res->body->size, res->body->data);
        cwist_http_response_destroy(res);
    }
    cwist_error_dispose(&e);
    return status;
}

static int wait_server(void) {
    for (int i = 0; i < 100; i++) {
        cwist_http3_client *c = new_client();
        cwist_http3_client_set_timeout_ms(c, 300);
        cwist_http3_client_set_conn_timeout_ms(c, 300);
        char body[64];
        int status = h3_get(c, "/ready", body, sizeof(body));
        cwist_http3_client_destroy(c);
        if (status == 200) return 0;
        usleep(100000);
    }
    return -1;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IONBF, 0);

    pid_t server = fork();
    if (server == 0) run_server();
    if (wait_server() != 0) {
        printf("  FAIL server did not start\n");
        kill(server, SIGTERM);
        waitpid(server, NULL, 0);
        return 1;
    }

    printf("HTTP/3 calls from a cwist_app route handler\n");
    cwist_http3_client *c = new_client();
    char body[64];

    int status = h3_get(c, "/ip", body, sizeof(body));
    CHECK(status == 200 && strcmp(body, "127.0.0.1") == 0, "client address inside a route handler");

    status = h3_get(c, "/push", body, sizeof(body));
    CHECK(status == 200 && strcmp(body, "push=-1") == 0, "push refused while push is disabled");

    /* The handler reaches its own connection and the datagram arrives. */
    status = h3_get(c, "/dgram", body, sizeof(body));
    CHECK(status == 200 && strcmp(body, "dgram=0") == 0, "datagram queued from a route handler");
    char pong[8];
    ssize_t pong_len = -1;
    for (int i = 0; i < 20 && pong_len != 4; i++) {
        pong_len = cwist_http3_client_recv_datagram(c, pong, sizeof(pong));
        if (pong_len == 4) break;
        /* Receiving runs with the client's request loop. */
        char skip[64];
        (void)h3_get(c, "/ready", skip, sizeof(skip));
    }
    CHECK(pong_len == 4 && memcmp(pong, "pong", 4) == 0, "datagram reached the client");

    status = h3_get(c, "/ready", body, sizeof(body));
    CHECK(status == 200, "server healthy afterwards");
    cwist_http3_client_destroy(c);

    kill(server, SIGTERM);
    int st = 0;
    waitpid(server, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "server shut down cleanly");

    if (g_failures) {
        printf("test_http3_app_request: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_http3_app_request: all passed\n");
    return 0;
}
