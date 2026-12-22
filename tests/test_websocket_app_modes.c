/**
 * @file test_websocket_app_modes.c
 * @brief A blocking cwist_app_ws() route and an async cwist_app_ws_async()
 *        route work in both server modes, over plain TCP and over TLS (wss).
 *
 * In C1M mode the route handler runs on a reactor thread with a non-blocking
 * fd; the blocking handler used to see EAGAIN at once, so every connection
 * closed right after the 101. Over TLS the upgrade used to send the 101 in
 * plaintext and read frames without decrypting them. Each mode runs in a
 * forked server: echo a text message, answer a PING, and complete the close
 * handshake. In C1M mode a client that sends a frame before the 101 (RFC 6455
 * section 4.1) gets 400.
 *
 * #1573: middleware runs on the upgrade request (a middleware that answers
 * 401 stops the upgrade), and a route's Origin allow-list (or
 * CWIST_WS_ALLOWED_ORIGINS) answers 403 to other origins. #1587: a route
 * with deflate turned off never negotiates permessage-deflate.
 *
 * Follow-ups to #1573: without any list a browser upgrade from another
 * origin gets 403 while same-origin and Origin-less upgrades are accepted,
 * and "*" (per route or in CWIST_WS_ALLOWED_ORIGINS) accepts any Origin.
 * Handlers read the upgrade request (path, query, headers) through
 * cwist_websocket_request() and cwist_websocket_async_request() after the
 * HTTP layer released it.
 *
 * cwist_app_ws_async_ex() (#36): on_open runs before the first message and
 * can send, every callback gets the route's context, and on_close runs once
 * per opened connection, for a close handshake and for a dropped peer, also
 * on a route registered without on_open.
 */

#include <cwist/app.h>
#include <cwist/sys/app/app.h>
#include <cwist/net/websocket/websocket.h>
#include <cwist/net/websocket/websocket_async.h>
#include <cwist/net/graphql/graphql_ws.h>

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

/* A TCP port nobody listens on right now, chosen by the kernel. A port
 * derived from the pid could collide with another test's server that is
 * still shutting down (the stress gate runs these back to back). */
static int free_tcp_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    socklen_t len = sizeof(a);
    int port = -1;
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0 &&
        getsockname(fd, (struct sockaddr *)&a, &len) == 0)
        port = ntohs(a.sin_port);
    close(fd);
    return port;
}

#define TEST_CERT "example/othello-web/server.crt"
#define TEST_KEY "example/othello-web/server.key"

static void echo_handler(cwist_websocket *ws) {
    cwist_ws_frame *frame;
    while ((frame = cwist_websocket_receive(ws)) != NULL) {
        if (frame->opcode == CWIST_WS_FRAME_TEXT || frame->opcode == CWIST_WS_FRAME_BINARY)
            cwist_websocket_send(ws, frame->opcode, frame->payload, frame->payload_len);
        cwist_websocket_frame_destroy(frame);
    }
    /* The framework closes and frees ws when the handler returns. */
}

/* cwist_app_ws_ex(): echoes with the registered context's prefix, so a
 * reply proves the handler got its own context. */
static void ctx_echo_handler(void *user_ctx, cwist_websocket *ws) {
    const char *prefix = (const char *)user_ctx;
    size_t plen = strlen(prefix);
    cwist_ws_frame *frame;
    while ((frame = cwist_websocket_receive(ws)) != NULL) {
        if ((frame->opcode == CWIST_WS_FRAME_TEXT || frame->opcode == CWIST_WS_FRAME_BINARY) &&
            frame->payload_len < 64) {
            uint8_t out[128];
            memcpy(out, prefix, plen);
            memcpy(out + plen, frame->payload, frame->payload_len);
            cwist_websocket_send(ws, frame->opcode, out, plen + frame->payload_len);
        }
        cwist_websocket_frame_destroy(frame);
    }
}

static void async_echo(cwist_websocket_async *ws, cwist_ws_frame *frame, void *user_data) {
    (void)user_data;
    if (frame->opcode == CWIST_WS_FRAME_TEXT || frame->opcode == CWIST_WS_FRAME_BINARY)
        cwist_websocket_async_send(ws, frame->opcode, frame->payload, frame->payload_len);
    cwist_websocket_frame_destroy(frame);
}

/* Context of the cwist_app_ws_async_ex() routes. It lives in memory shared
 * with the forked server and its workers, so the test process can read the
 * counters. */
typedef struct {
    char prefix[8];
    atomic_int opens;
    atomic_int messages;
    atomic_int closes;
    atomic_int bad_ctx;
} async_ex_ctx;

static async_ex_ctx *g_ex;      /* route with on_open and on_close */
static async_ex_ctx *g_ex_only; /* route with on_close only */

static void async_ex_open(cwist_websocket_async *ws, void *user_data) {
    async_ex_ctx *c = (async_ex_ctx *)user_data;
    if (c != g_ex) atomic_fetch_add(&g_ex->bad_ctx, 1);
    atomic_fetch_add(&c->opens, 1);
    /* The upgrade request is readable and the connection can send already. */
    const cwist_http_request *req = cwist_websocket_async_request(ws);
    char hello[64];
    int n = snprintf(hello, sizeof(hello), "open:%s%s", c->prefix,
                     req && req->path && req->path->data ? req->path->data : "?");
    cwist_websocket_async_send(ws, CWIST_WS_FRAME_TEXT, (const uint8_t *)hello, (size_t)n);
}

static void async_ex_message(cwist_websocket_async *ws, cwist_ws_frame *frame, void *user_data) {
    async_ex_ctx *c = (async_ex_ctx *)user_data;
    atomic_fetch_add(&c->messages, 1);
    if ((frame->opcode == CWIST_WS_FRAME_TEXT || frame->opcode == CWIST_WS_FRAME_BINARY) &&
        frame->payload_len < 64) {
        uint8_t out[128];
        size_t plen = strlen(c->prefix);
        memcpy(out, c->prefix, plen);
        memcpy(out + plen, frame->payload, frame->payload_len);
        cwist_websocket_async_send(ws, frame->opcode, out, plen + frame->payload_len);
    }
    cwist_websocket_frame_destroy(frame);
}

static void async_ex_close(cwist_websocket_async *ws, void *user_data) {
    (void)ws;
    atomic_fetch_add(&((async_ex_ctx *)user_data)->closes, 1);
}

/* "path|query|X-Token|room" from the upgrade request a handler sees. */
static size_t request_info(const cwist_http_request *req, char *out, size_t cap) {
    if (!req) return (size_t)snprintf(out, cap, "no request");
    const char *room = req->query_params ? cwist_query_map_get(req->query_params, "room") : NULL;
    const char *token = cwist_http_header_get(req->headers, "X-Token");
    int n = snprintf(out, cap, "%s|%s|%s|%s", req->path && req->path->data ? req->path->data : "",
                     req->query && req->query->data ? req->query->data : "",
                     token ? token : "-", room ? room : "-");
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

/* Sends what it read from the upgrade request, then echoes. */
static void request_handler(cwist_websocket *ws) {
    char info[256];
    size_t n = request_info(cwist_websocket_request(ws), info, sizeof(info));
    cwist_websocket_send(ws, CWIST_WS_FRAME_TEXT, (const uint8_t *)info, n);
    echo_handler(ws);
}

/* Answers "req" with what it read from the upgrade request, echoes the rest. */
static void async_request(cwist_websocket_async *ws, cwist_ws_frame *frame, void *user_data) {
    if (frame->opcode == CWIST_WS_FRAME_TEXT && frame->payload_len == 3 &&
        memcmp(frame->payload, "req", 3) == 0) {
        char info[256];
        size_t n = request_info(cwist_websocket_async_request(ws), info, sizeof(info));
        cwist_websocket_async_send(ws, CWIST_WS_FRAME_TEXT, (const uint8_t *)info, n);
        cwist_websocket_frame_destroy(frame);
        return;
    }
    async_echo(ws, frame, user_data);
}

/* cwist_app_graphql_ws() (#36): one subscription field on the "counter"
 * topic, and an HTTP route that publishes to it from the worker that
 * serves the request. */
static cwist_graphql_event_source_t *gql_counter_subscribe(const cJSON *args,
                                                           const cJSON *variables, void *ctx) {
    (void)args;
    (void)variables;
    (void)ctx;
    cwist_graphql_event_source_t *src = cwist_graphql_event_source_create();
    if (src && !cwist_graphql_event_source_add_topic(src, "counter")) {
        cwist_graphql_event_source_destroy(src);
        src = NULL;
    }
    return src;
}

static void gql_publish_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cJSON *payload = cJSON_CreateNumber(7);
    size_t queued = cwist_graphql_publish("counter", payload);
    cJSON_Delete(payload);
    cwist_sstring_assign(res->body, queued ? "queued" : "none");
}

/* Stands in for an auth middleware: "X-Deny" gets 401 and no upgrade. */
static void deny_middleware(cwist_http_request *req, cwist_http_response *res,
                            cwist_handler_func next) {
    if (cwist_http_header_get(req->headers, "X-Deny")) {
        res->status_code = CWIST_HTTP_UNAUTHORIZED;
        cwist_sstring_assign(res->body, "denied");
        return;
    }
    next(req, res);
}

static void run_server(int port, int c1m, int tls, const char *env_origins) {
    /* The server forks its workers; a process group lets the test kill them
     * all (PR_SET_PDEATHSIG is not inherited across fork). */
    setpgid(0, 0);
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (env_origins) setenv("CWIST_WS_ALLOWED_ORIGINS", env_origins, 1);
    cwist_app *app = cwist_app_create();
    if (!app) _exit(2);
    if (tls && (cwist_app_use_https(app, TEST_CERT, TEST_KEY).error.err_i16 != 0)) _exit(3);
    cwist_app_use(app, deny_middleware);
    cwist_app_ws(app, "/ws", echo_handler);
    cwist_app_ws_async(app, "/async", async_echo, NULL);
    static const char *const origins[] = {"https://good.example", "same-origin"};
    cwist_app_ws(app, "/ws-origin", echo_handler);
    cwist_app_ws_async(app, "/async-origin", async_echo, NULL);
    if (!cwist_app_ws_allow_origins(app, "/ws-origin", origins, 2) ||
        !cwist_app_ws_allow_origins(app, "/async-origin", origins, 2))
        _exit(4);
    static const char *const any[] = {"*"};
    cwist_app_ws(app, "/ws-any", echo_handler);
    cwist_app_ws_async(app, "/async-any", async_echo, NULL);
    if (!cwist_app_ws_allow_origins(app, "/ws-any", any, 1) ||
        !cwist_app_ws_allow_origins(app, "/async-any", any, 1))
        _exit(7);
    cwist_app_ws(app, "/ws-req", request_handler);
    cwist_app_ws_async(app, "/async-req", async_request, NULL);
    cwist_app_ws(app, "/ws-plain", echo_handler);
    static char ex_prefix[] = "ex:";
    static char opt_ex_prefix[] = "optex:";
    if (cwist_app_ws_ex(app, "/ws-ex", ctx_echo_handler, ex_prefix, NULL).error.err_i16 != 0 ||
        cwist_app_ws_opt_ex(app, "/ws-opt-ex", ctx_echo_handler, CWIST_ENDPOINT_DEFAULT,
                            opt_ex_prefix, NULL)
                .error.err_i16 != 0)
        _exit(7);
    if (cwist_app_ws_async_ex(app, "/async-ex", async_ex_open, async_ex_message, async_ex_close,
                              g_ex, NULL)
                .error.err_i16 != 0 ||
        cwist_app_ws_async_ex(app, "/async-ex-close", NULL, async_ex_message, async_ex_close,
                              g_ex_only, NULL)
                .error.err_i16 != 0)
        _exit(8);
    cwist_app_ws_async(app, "/async-plain", async_echo, NULL);
    if (!cwist_app_ws_set_deflate(app, "/ws-plain", false) ||
        !cwist_app_ws_set_deflate(app, "/async-plain", false))
        _exit(5);
    /* Not a WebSocket route: the policy setters refuse it. */
    if (cwist_app_ws_allow_origins(app, "/nope", origins, 2) ||
        cwist_app_ws_set_deflate(app, "/nope", false))
        _exit(6);
    /* The route keeps the endpoint: the caller's reference can go now. */
    cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
    cwist_graphql_ws_t *gws = schema ? cwist_graphql_ws_create(schema) : NULL;
    if (!gws || !cwist_graphql_ws_add_subscription(gws, "counter", gql_counter_subscribe, NULL) ||
        cwist_app_graphql_ws(app, "/graphql", gws).error.err_i16 != 0)
        _exit(9);
    cwist_graphql_ws_destroy(gws);
    cwist_app_get(app, "/gql-publish", gql_publish_handler);
    cwist_app_listen_ex(app, port, 2, c1m);
    _exit(0);
}

/* A client connection, plain or TLS. */
typedef struct {
    int fd;
    SSL_CTX *ctx;
    SSL *ssl;
} client_t;

static int client_connect(client_t *c, int port, int tls) {
    memset(c, 0, sizeof(*c));
    c->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (c->fd < 0) return -1;
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(c->fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(c->fd);
        c->fd = -1;
        return -1;
    }
    struct timeval tv = {.tv_sec = 5};
    setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (!tls) return 0;
    c->ctx = SSL_CTX_new(TLS_client_method());
    assert(c->ctx);
    SSL_CTX_set_verify(c->ctx, SSL_VERIFY_NONE, NULL);
    static const unsigned char alpn[] = "\x08http/1.1";
    SSL_CTX_set_alpn_protos(c->ctx, alpn, sizeof(alpn) - 1);
    c->ssl = SSL_new(c->ctx);
    assert(c->ssl);
    SSL_set_fd(c->ssl, c->fd);
    if (SSL_connect(c->ssl) != 1) return -1;
    return 0;
}

static void client_close(client_t *c) {
    if (c->ssl) SSL_free(c->ssl);
    if (c->ctx) SSL_CTX_free(c->ctx);
    if (c->fd >= 0) close(c->fd);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

static void client_send(client_t *c, const void *buf, size_t len) {
    if (c->ssl) {
        assert(SSL_write(c->ssl, buf, (int)len) == (int)len);
    } else {
        assert(send(c->fd, buf, len, MSG_NOSIGNAL) == (ssize_t)len);
    }
}

/* >0 bytes, 0 at end of stream, -1 on error or timeout. */
static ssize_t client_recv(client_t *c, void *buf, size_t len) {
    if (c->ssl) {
        int n = SSL_read(c->ssl, buf, (int)len);
        if (n > 0) return n;
        int err = SSL_get_error(c->ssl, n);
        if (err == SSL_ERROR_ZERO_RETURN || (err == SSL_ERROR_SYSCALL && n == 0)) return 0;
        return -1;
    }
    return recv(c->fd, buf, len, 0);
}

static const char upgrade_req_fmt[] = "GET %s HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n"
                                      "Connection: Upgrade\r\n"
                                      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                      "Sec-WebSocket-Version: 13\r\n\r\n";

/* Read the response head into @p head (if not NULL); returns the status code. */
static int read_status_head(client_t *c, char *head, size_t head_cap) {
    char buf[1024];
    size_t got = 0;
    while (got < sizeof(buf) - 1) {
        ssize_t n = client_recv(c, buf + got, 1);
        if (n <= 0) return -1;
        got++;
        buf[got] = '\0';
        if (got >= 4 && memcmp(buf + got - 4, "\r\n\r\n", 4) == 0) break;
    }
    int status = -1;
    if (sscanf(buf, "HTTP/1.1 %d", &status) != 1) return -1;
    if (head) snprintf(head, head_cap, "%s", buf);
    return status;
}

static int read_status(client_t *c) {
    return read_status_head(c, NULL, 0);
}

/* Send an upgrade for @p path with @p extra header lines ("Name: v\r\n"),
 * return the status, and keep the connection open in @p c. */
static int upgrade_with(client_t *c, int port, int tls, const char *path, const char *extra,
                        char *head, size_t head_cap) {
    assert(client_connect(c, port, tls) == 0);
    char req[1024];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                     "Sec-WebSocket-Version: 13\r\n%s\r\n",
                     path, extra ? extra : "");
    assert(n > 0 && (size_t)n < sizeof(req));
    client_send(c, req, (size_t)n);
    return read_status_head(c, head, head_cap);
}

/* Status of one upgrade attempt; the connection is closed afterwards. */
static int upgrade_status(int port, int tls, const char *path, const char *extra) {
    client_t c;
    int status = upgrade_with(&c, port, tls, path, extra, NULL, 0);
    client_close(&c);
    return status;
}


static size_t masked_frame(uint8_t *out, uint8_t head0, const void *payload, size_t len) {
    static const uint8_t mask[4] = {0x37, 0xfa, 0x21, 0x3d};
    assert(len < 126);
    out[0] = head0;
    out[1] = (uint8_t)(0x80 | len);
    memcpy(out + 2, mask, 4);
    for (size_t i = 0; i < len; i++) out[6 + i] = ((const uint8_t *)payload)[i] ^ mask[i % 4];
    return 6 + len;
}

static void send_frame(client_t *c, uint8_t head0, const void *payload, size_t len) {
    uint8_t frame[140];
    size_t n = masked_frame(frame, head0, payload, len);
    client_send(c, frame, n);
}

static void recv_exact(client_t *c, uint8_t *buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = client_recv(c, buf + got, len - got);
        assert(n > 0);
        got += (size_t)n;
    }
}

static void read_frame(client_t *c, uint8_t *head0, uint8_t *payload, size_t *len) {
    uint8_t head[2];
    recv_exact(c, head, 2);
    assert((head[1] & 0x80) == 0 && (head[1] & 0x7f) < 126);
    *head0 = head[0];
    *len = head[1] & 0x7f;
    recv_exact(c, payload, *len);
}

/* One echo round trip on an upgraded connection, then the close handshake. */
static void echo_and_close(client_t *c) {
    uint8_t head0, payload[128];
    size_t len;
    send_frame(c, 0x81, "hello", 5);
    read_frame(c, &head0, payload, &len);
    assert(head0 == 0x81 && len == 5 && memcmp(payload, "hello", 5) == 0);
    const uint8_t code[2] = {0x03, 0xE8};
    send_frame(c, 0x88, code, sizeof(code));
    read_frame(c, &head0, payload, &len);
    assert(head0 == 0x88);
    client_close(c);
}

static void check_echo_session(int port, int tls, const char *path) {
    client_t c;
    assert(client_connect(&c, port, tls) == 0);
    char req[512];
    int req_len = snprintf(req, sizeof(req), upgrade_req_fmt, path);
    client_send(&c, req, (size_t)req_len);
    assert(read_status(&c) == 101);

    uint8_t head0, payload[128];
    size_t len;
    send_frame(&c, 0x81, "hello", 5);
    read_frame(&c, &head0, payload, &len);
    assert(head0 == 0x81 && len == 5 && memcmp(payload, "hello", 5) == 0);

    send_frame(&c, 0x89, "p", 1);
    read_frame(&c, &head0, payload, &len);
    assert(head0 == 0x8A && len == 1 && payload[0] == 'p');

    const uint8_t code[2] = {0x03, 0xE8}; /* 1000 */
    send_frame(&c, 0x88, code, sizeof(code));
    read_frame(&c, &head0, payload, &len);
    assert(head0 == 0x88 && len == 2 && payload[0] == 0x03 && payload[1] == 0xE8);
    uint8_t eof;
    assert(client_recv(&c, &eof, 1) == 0);
    client_close(&c);
}

/* A cwist_app_ws_ex() route answers "hello" with its context's prefix. */
static void check_ctx_session(int port, int tls, const char *path, const char *expect) {
    client_t c;
    assert(client_connect(&c, port, tls) == 0);
    char req[512];
    int req_len = snprintf(req, sizeof(req), upgrade_req_fmt, path);
    client_send(&c, req, (size_t)req_len);
    assert(read_status(&c) == 101);
    uint8_t head0, payload[128];
    size_t len;
    send_frame(&c, 0x81, "hello", 5);
    read_frame(&c, &head0, payload, &len);
    assert(head0 == 0x81 && len == strlen(expect) && memcmp(payload, expect, len) == 0);
    const uint8_t code[2] = {0x03, 0xE8}; /* 1000 */
    send_frame(&c, 0x88, code, sizeof(code));
    read_frame(&c, &head0, payload, &len);
    assert(head0 == 0x88);
    client_close(&c);
}

/* Wait until @p counter reaches @p want (the server runs in another process). */
static void await_count(atomic_int *counter, int want) {
    for (int i = 0; i < 400 && atomic_load(counter) != want; i++) usleep(10 * 1000);
    if (atomic_load(counter) != want)
        fprintf(stderr, "counter is %d, want %d\n", atomic_load(counter), want);
    assert(atomic_load(counter) == want);
}

/* cwist_app_ws_async_ex(): open greeting, context echo, one on_close per
 * connection whether the peer completes the close handshake or just drops. */
static void check_async_ex(int port, int tls) {
    int opens = atomic_load(&g_ex->opens), closes = atomic_load(&g_ex->closes);
    int messages = atomic_load(&g_ex->messages);
    uint8_t head0, payload[128];
    size_t len;
    client_t c;

    assert(upgrade_with(&c, port, tls, "/async-ex", NULL, NULL, 0) == 101);
    read_frame(&c, &head0, payload, &len); /* sent from on_open */
    assert(head0 == 0x81 && len == 17 && memcmp(payload, "open:ex:/async-ex", 17) == 0);
    send_frame(&c, 0x81, "hello", 5);
    read_frame(&c, &head0, payload, &len);
    assert(head0 == 0x81 && len == 8 && memcmp(payload, "ex:hello", 8) == 0);
    assert(atomic_load(&g_ex->opens) == opens + 1 && atomic_load(&g_ex->closes) == closes);
    const uint8_t code[2] = {0x03, 0xE8}; /* 1000 */
    send_frame(&c, 0x88, code, sizeof(code));
    read_frame(&c, &head0, payload, &len);
    assert(head0 == 0x88);
    client_close(&c);
    await_count(&g_ex->closes, closes + 1);
    assert(atomic_load(&g_ex->messages) == messages + 1);

    /* A peer that drops the connection without a Close frame. */
    assert(upgrade_with(&c, port, tls, "/async-ex", NULL, NULL, 0) == 101);
    read_frame(&c, &head0, payload, &len);
    assert(head0 == 0x81);
    client_close(&c);
    await_count(&g_ex->closes, closes + 2);
    assert(atomic_load(&g_ex->opens) == opens + 2);

    /* A frame pipelined with the upgrade is parsed inside the attach, after
     * on_open; its protocol error (unmasked) ends the connection there. */
    assert(client_connect(&c, port, tls) == 0);
    char req[512];
    int req_len = snprintf(req, sizeof(req), upgrade_req_fmt, "/async-ex");
    static const uint8_t unmasked[] = {0x81, 0x01, 'x'};
    memcpy(req + req_len, unmasked, sizeof(unmasked));
    client_send(&c, req, (size_t)req_len + sizeof(unmasked));
    await_count(&g_ex->closes, closes + 3);
    assert(atomic_load(&g_ex->opens) == opens + 3);
    client_close(&c);

    /* No on_open: on_close still runs once per connection. */
    int only = atomic_load(&g_ex_only->closes);
    assert(upgrade_with(&c, port, tls, "/async-ex-close", NULL, NULL, 0) == 101);
    send_frame(&c, 0x81, "hi", 2);
    read_frame(&c, &head0, payload, &len);
    assert(head0 == 0x81 && len == 7 && memcmp(payload, "only:hi", 7) == 0);
    client_close(&c);
    await_count(&g_ex_only->closes, only + 1);
    assert(client_connect(&c, port, tls) == 0);
    req_len = snprintf(req, sizeof(req), upgrade_req_fmt, "/async-ex-close");
    memcpy(req + req_len, unmasked, sizeof(unmasked));
    client_send(&c, req, (size_t)req_len + sizeof(unmasked));
    await_count(&g_ex_only->closes, only + 2);
    client_close(&c);
    assert(atomic_load(&g_ex_only->opens) == 0);

    /* A refused upgrade is not a connection: no hook runs. */
    assert(upgrade_status(port, tls, "/async-ex", "Origin: https://evil.example\r\n") == 403);
    assert(upgrade_status(port, tls, "/async-ex", "X-Deny: 1\r\n") == 401);
    usleep(50 * 1000);
    assert(atomic_load(&g_ex->opens) == opens + 3 && atomic_load(&g_ex->closes) == closes + 3);
    assert(atomic_load(&g_ex->bad_ctx) == 0);
}

/* A text frame whose payload contains every string in @p needles. */
static void expect_text_with(client_t *c, const char *const *needles, size_t count) {
    uint8_t head0;
    uint8_t payload[128];
    size_t len = 0;
    read_frame(c, &head0, payload, &len);
    assert(head0 == 0x81);
    payload[len] = '\0';
    for (size_t i = 0; i < count; i++) {
        if (!strstr((const char *)payload, needles[i])) {
            fprintf(stderr, "frame \"%s\" lacks \"%s\"\n", (const char *)payload, needles[i]);
            abort();
        }
    }
}

/* cwist_app_graphql_ws(): the route negotiates graphql-transport-ws and
 * speaks the protocol, with no upgrade or reactor code in the application. */
static void check_graphql_route(int port, int tls) {
    static const char proto[] = "Sec-WebSocket-Protocol: graphql-transport-ws\r\n";
    /* Without the subprotocol, or with another one only: 400. */
    assert(upgrade_status(port, tls, "/graphql", NULL) == 400);
    assert(upgrade_status(port, tls, "/graphql", "Sec-WebSocket-Protocol: chat\r\n") == 400);
    /* Middleware still sees the upgrade request first. */
    char denied[128];
    snprintf(denied, sizeof(denied), "%sX-Deny: 1\r\n", proto);
    assert(upgrade_status(port, tls, "/graphql", denied) == 401);

    client_t c;
    char head[1024];
    assert(upgrade_with(&c, port, tls, "/graphql",
                        "Sec-WebSocket-Protocol: chat, graphql-transport-ws\r\n", head,
                        sizeof(head)) == 101);
    assert(strstr(head, "Sec-WebSocket-Protocol: graphql-transport-ws\r\n") != NULL);

    static const char init[] = "{\"type\":\"connection_init\"}";
    send_frame(&c, 0x81, init, sizeof(init) - 1);
    static const char *const ack[] = {"connection_ack"};
    expect_text_with(&c, ack, 1);

    static const char ping[] = "{\"type\":\"ping\"}";
    send_frame(&c, 0x81, ping, sizeof(ping) - 1);
    static const char *const pong[] = {"pong"};
    expect_text_with(&c, pong, 1);

    static const char subscribe[] = "{\"id\":\"1\",\"type\":\"subscribe\",\"payload\":"
                                    "{\"query\":\"subscription { counter }\"}}";
    send_frame(&c, 0x81, subscribe, sizeof(subscribe) - 1);
    /* The subscription is registered once the server has read the frame;
     * the ping after it is answered after that. */
    send_frame(&c, 0x81, ping, sizeof(ping) - 1);
    expect_text_with(&c, pong, 1);

    /* The broker is per process and the server runs two workers: publish
     * through requests until one has reached the worker that holds this
     * connection. */
    int queued = 0;
    for (int i = 0; i < 200 && !queued; i++) {
        client_t h;
        assert(client_connect(&h, port, tls) == 0);
        static const char get[] = "GET /gql-publish HTTP/1.1\r\nHost: x\r\n"
                                  "Connection: close\r\n\r\n";
        client_send(&h, get, sizeof(get) - 1);
        assert(read_status(&h) == 200);
        char body[16] = {0};
        ssize_t n = client_recv(&h, body, sizeof(body) - 1);
        queued = n >= 6 && memcmp(body, "queued", 6) == 0;
        client_close(&h);
    }
    assert(queued);
    static const char *const next[] = {"\"next\"", "\"1\"", "counter", "7"};
    expect_text_with(&c, next, 4);

    /* complete ends the operation; the connection stays usable. */
    static const char complete[] = "{\"id\":\"1\",\"type\":\"complete\"}";
    send_frame(&c, 0x81, complete, sizeof(complete) - 1);
    send_frame(&c, 0x81, ping, sizeof(ping) - 1);
    expect_text_with(&c, pong, 1);
    client_close(&c);

    /* A subscribe before connection_init is a protocol error: close 4401. */
    assert(upgrade_with(&c, port, tls, "/graphql", proto, NULL, 0) == 101);
    send_frame(&c, 0x81, subscribe, sizeof(subscribe) - 1);
    uint8_t head0;
    uint8_t payload[128];
    size_t len = 0;
    read_frame(&c, &head0, payload, &len);
    assert(head0 == 0x88 && len >= 2 && ((payload[0] << 8) | payload[1]) == 4401);
    client_close(&c);
}

static void check_mode(int c1m, int tls) {
    int port = free_tcp_port();
    assert(port > 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) run_server(port, c1m, tls, NULL);
    setpgid(child, child);

    client_t probe;
    int up = -1;
    for (int i = 0; i < 100 && up != 0; i++) {
        up = client_connect(&probe, port, tls);
        client_close(&probe);
        if (up != 0) usleep(50 * 1000);
    }
    assert(up == 0);

    check_echo_session(port, tls, "/ws");
    check_ctx_session(port, tls, "/ws-ex", "ex:hello");
    check_ctx_session(port, tls, "/ws-opt-ex", "optex:hello");
    /* The async route needs the C1M reactor; classic mode answers 501. */
    if (c1m) check_echo_session(port, tls, "/async");
    if (c1m)
        check_async_ex(port, tls);
    else
        assert(upgrade_status(port, tls, "/async-ex", NULL) == 501);
    if (c1m)
        check_graphql_route(port, tls);
    else
        assert(upgrade_status(port, tls, "/graphql",
                              "Sec-WebSocket-Protocol: graphql-transport-ws\r\n") == 501);

    if (c1m) {
        /* A frame sent before the 101 is a protocol error. */
        client_t c;
        assert(client_connect(&c, port, tls) == 0);
        char req[512];
        int req_len = snprintf(req, sizeof(req), upgrade_req_fmt, "/ws");
        uint8_t early[sizeof(req) + 16];
        memcpy(early, req, (size_t)req_len);
        size_t n = (size_t)req_len + masked_frame(early + req_len, 0x81, "x", 1);
        client_send(&c, early, n);
        assert(read_status(&c) == 400);
        client_close(&c);
    }

    kill(-child, SIGKILL);
    int status;
    assert(waitpid(child, &status, 0) == child);
    printf("cwist_app_ws%s in %s mode over %s: echo, ping and close: ok\n",
           c1m ? " and cwist_app_ws_async" : "", c1m ? "C1M" : "classic", tls ? "TLS" : "TCP");
}

static pid_t start_server(int *port_out, int c1m, int tls, const char *env_origins) {
    int port = free_tcp_port();
    assert(port > 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) run_server(port, c1m, tls, env_origins);
    setpgid(child, child);
    client_t probe;
    int up = -1;
    for (int i = 0; i < 100 && up != 0; i++) {
        up = client_connect(&probe, port, tls);
        client_close(&probe);
        if (up != 0) usleep(50 * 1000);
    }
    assert(up == 0);
    *port_out = port;
    return child;
}

static void stop_server(pid_t child) {
    kill(-child, SIGKILL);
    int status;
    assert(waitpid(child, &status, 0) == child);
}

/* #1573 and #1587 on the app routes. */
static void check_policy(int c1m, int tls) {
    int port;
    pid_t child = start_server(&port, c1m, tls, NULL);
    const char *blocking[] = {"/ws", "/ws-origin", "/ws-plain"};
    const char *async_[] = {"/async", "/async-origin", "/async-plain"};
    for (int k = 0; k < (c1m ? 2 : 1); k++) {
        const char *const *paths = k ? async_ : blocking;
        /* Middleware ran on the upgrade request and refused it. */
        assert(upgrade_status(port, tls, paths[0], "X-Deny: 1\r\n") == 401);
        assert(upgrade_status(port, tls, paths[1], "X-Deny: 1\r\nOrigin: http://x\r\n") ==
               401);
        /* Origin allow-list. */
        assert(upgrade_status(port, tls, paths[1], "Origin: https://evil.example\r\n") == 403);
        assert(upgrade_status(port, tls, paths[1], NULL) == 403);
        assert(upgrade_status(port, tls, paths[1], "Origin: http://y\r\n") == 403);
        client_t c;
        assert(upgrade_with(&c, port, tls, paths[1], "Origin: https://good.example\r\n", NULL,
                            0) == 101);
        echo_and_close(&c);
        /* same-origin: the request's scheme (https over TLS), and Origin
         * host equals Host ("x"). */
        const char *same = tls ? "Origin: https://x\r\n" : "Origin: http://x\r\n";
        const char *same_port = tls ? "Origin: https://x:443\r\n" : "Origin: http://x:80\r\n";
        const char *other_scheme = tls ? "Origin: http://x\r\n" : "Origin: https://x\r\n";
        assert(upgrade_with(&c, port, tls, paths[1], same, NULL, 0) == 101);
        echo_and_close(&c);
        assert(upgrade_status(port, tls, paths[1], other_scheme) == 403);
        /* No list and no CWIST_WS_ALLOWED_ORIGINS: a browser upgrade from
         * another origin is refused, a same-origin one and one without
         * Origin (not a browser) are accepted. */
        assert(upgrade_status(port, tls, paths[0], "Origin: https://evil.example\r\n") == 403);
        assert(upgrade_status(port, tls, paths[0], "Origin: http://x:8080\r\n") == 403);
        assert(upgrade_status(port, tls, paths[0], "Origin: null\r\n") == 403);
        /* The scheme counts: http:// on a TLS endpoint and https:// on a
         * plain one are other origins. */
        assert(upgrade_status(port, tls, paths[0], other_scheme) == 403);
        assert(upgrade_with(&c, port, tls, paths[0], same, NULL, 0) == 101);
        echo_and_close(&c);
        /* The scheme's default port may be written out. */
        assert(upgrade_with(&c, port, tls, paths[0], same_port, NULL, 0) == 101);
        echo_and_close(&c);
        assert(upgrade_with(&c, port, tls, paths[0], NULL, NULL, 0) == 101);
        echo_and_close(&c);
        /* "*" in the route's list accepts any Origin, and none. */
        const char *any_path = k ? "/async-any" : "/ws-any";
        assert(upgrade_with(&c, port, tls, any_path, "Origin: https://evil.example\r\n", NULL,
                            0) == 101);
        echo_and_close(&c);
        assert(upgrade_with(&c, port, tls, any_path, NULL, NULL, 0) == 101);
        echo_and_close(&c);
        /* The handler reads the upgrade request after the HTTP layer let
         * go of it. */
        assert(upgrade_with(&c, port, tls, k ? "/async-req?room=7" : "/ws-req?room=7",
                            "X-Token: abc\r\n", NULL, 0) == 101);
        uint8_t h0, info[128];
        size_t info_len;
        if (k) send_frame(&c, 0x81, "req", 3);
        read_frame(&c, &h0, info, &info_len);
        info[info_len] = '\0';
        char want[64];
        snprintf(want, sizeof(want), "%s|room=7|abc|7", k ? "/async-req" : "/ws-req");
        if (h0 != 0x81 || strcmp((const char *)info, want) != 0) {
            fprintf(stderr, "request seen by the handler: \"%s\", want \"%s\"\n", info, want);
            abort();
        }
        echo_and_close(&c);
        /* Deflate on by default, off on the -plain route. */
        char head[1024];
        assert(upgrade_with(&c, port, tls, paths[0],
                            "Sec-WebSocket-Extensions: permessage-deflate\r\n", head,
                            sizeof(head)) == 101);
        assert(strstr(head, "permessage-deflate") != NULL);
        echo_and_close(&c);
        assert(upgrade_with(&c, port, tls, paths[2],
                            "Sec-WebSocket-Extensions: permessage-deflate\r\n", head,
                            sizeof(head)) == 101);
        assert(strstr(head, "permessage-deflate") == NULL);
        echo_and_close(&c);
    }
    stop_server(child);

    /* CWIST_WS_ALLOWED_ORIGINS applies to routes without their own list. */
    child = start_server(&port, c1m, tls, "https://env.example, same-origin");
    for (int k = 0; k < (c1m ? 2 : 1); k++) {
        const char *path = k ? "/async" : "/ws";
        assert(upgrade_status(port, tls, path, "Origin: https://evil.example\r\n") == 403);
        client_t c;
        assert(upgrade_with(&c, port, tls, path, "Origin: https://env.example\r\n", NULL, 0) ==
               101);
        echo_and_close(&c);
        /* The route's own list wins over the environment. */
        assert(upgrade_status(port, tls, k ? "/async-origin" : "/ws-origin",
                              "Origin: https://env.example\r\n") == 403);
    }
    stop_server(child);

    /* CWIST_WS_ALLOWED_ORIGINS="*" restores accepting any Origin. */
    child = start_server(&port, c1m, tls, "*");
    for (int k = 0; k < (c1m ? 2 : 1); k++) {
        client_t c;
        assert(upgrade_with(&c, port, tls, k ? "/async" : "/ws",
                            "Origin: https://evil.example\r\n", NULL, 0) == 101);
        echo_and_close(&c);
        assert(upgrade_status(port, tls, k ? "/async-origin" : "/ws-origin",
                              "Origin: https://evil.example\r\n") == 403);
    }
    stop_server(child);
    printf("%s mode over %s: middleware, Origin allow-list and deflate switch: ok\n",
           c1m ? "C1M" : "classic", tls ? "TLS" : "TCP");
}

/* #1912 item 2: C1M blocking WebSocket handoff must enforce a concurrency cap
 * (returning 503 before upgrade when full) and shut down + join all active
 * blocking WS threads before cwist_app_listen() returns so ctx_destroy cannot
 * free user_ctx while handlers still run. */
typedef struct {
    atomic_int entered;
    atomic_int exited;
    atomic_int destroyed;
    atomic_int uaf_seen;
} c1m_ws_cap_ctx_t;

static void c1m_ws_cap_handler(void *user_ctx, cwist_websocket *ws) {
    c1m_ws_cap_ctx_t *ctx = (c1m_ws_cap_ctx_t *)user_ctx;
    atomic_fetch_add_explicit(&ctx->entered, 1, memory_order_acq_rel);
    cwist_ws_frame *f;
    while ((f = cwist_websocket_receive(ws)) != NULL) {
        cwist_websocket_frame_destroy(f);
    }
    if (atomic_load_explicit(&ctx->destroyed, memory_order_acquire) != 0) {
        atomic_store_explicit(&ctx->uaf_seen, 1, memory_order_release);
    }
    atomic_fetch_add_explicit(&ctx->exited, 1, memory_order_acq_rel);
}

static void c1m_ws_cap_destroy(void *user_ctx) {
    c1m_ws_cap_ctx_t *ctx = (c1m_ws_cap_ctx_t *)user_ctx;
    if (atomic_load_explicit(&ctx->exited, memory_order_acquire) !=
        atomic_load_explicit(&ctx->entered, memory_order_acquire)) {
        atomic_store_explicit(&ctx->uaf_seen, 1, memory_order_release);
    }
    atomic_store_explicit(&ctx->destroyed, 1, memory_order_release);
}

static void check_c1m_blocking_ws_cap_and_shutdown(void) {
    c1m_ws_cap_ctx_t *ctx = mmap(NULL, sizeof(*ctx), PROT_READ | PROT_WRITE,
                                 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(ctx != MAP_FAILED);
    memset(ctx, 0, sizeof(*ctx));

    int port = free_tcp_port();
    assert(port > 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        setenv("CWIST_WS_BLOCKING_MAX_THREADS", "2", 1);
        setenv("CWIST_WORKERS", "1", 1);
        setenv("CWIST_WORKER_THREADS", "1", 1);
        setenv("CWIST_C1M_MODE", "1", 1);
        setenv("CWIST_REUSEPORT", "0", 1);
        cwist_app *app = cwist_app_create();
        assert(app != NULL);
        cwist_error_t err =
            cwist_app_ws_ex(app, "/cap", c1m_ws_cap_handler, ctx, c1m_ws_cap_destroy);
        assert(cwist_error_is_ok(&err));
        int rc = cwist_app_listen(app, port);
        cwist_app_destroy(app);
        _exit(rc == 0 ? 0 : 1);
    }

    int fds[2] = {-1, -1};
    const char *ws_req =
        "GET /cap HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";

    /* Wait for server and open 2 active blocking WS connections (filling the cap). */
    for (int i = 0; i < 2; i++) {
        int fd = -1;
        for (int attempt = 0; attempt < 50 && fd < 0; attempt++) {
            int s = socket(AF_INET, SOCK_STREAM, 0);
            assert(s >= 0);
            struct sockaddr_in a = {0};
            a.sin_family = AF_INET;
            a.sin_port = htons((uint16_t)port);
            inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
            if (connect(s, (struct sockaddr *)&a, sizeof(a)) == 0) {
                fd = s;
            } else {
                close(s);
                usleep(50 * 1000);
            }
        }
        assert(fd >= 0);
        assert(send(fd, ws_req, strlen(ws_req), 0) == (ssize_t)strlen(ws_req));
        char buf[512];
        ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
        assert(n > 0);
        buf[n] = '\0';
        assert(strstr(buf, "101 Switching Protocols") != NULL);
        fds[i] = fd;
    }

    for (int i = 0; i < 200 && atomic_load_explicit(&ctx->entered, memory_order_acquire) < 2; i++) {
        usleep(10 * 1000);
    }
    assert(atomic_load_explicit(&ctx->entered, memory_order_acquire) == 2);

    /* 3rd upgrade must be rejected with 503 before upgrading. */
    {
        int fd3 = socket(AF_INET, SOCK_STREAM, 0);
        assert(fd3 >= 0);
        struct sockaddr_in a = {0};
        a.sin_family = AF_INET;
        a.sin_port = htons((uint16_t)port);
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        assert(connect(fd3, (struct sockaddr *)&a, sizeof(a)) == 0);
        assert(send(fd3, ws_req, strlen(ws_req), 0) == (ssize_t)strlen(ws_req));
        char buf[512];
        ssize_t n = recv(fd3, buf, sizeof(buf) - 1, 0);
        assert(n > 0);
        buf[n] = '\0';
        assert(strncmp(buf, "HTTP/1.1 503", 12) == 0);
        close(fd3);
    }

    /* Shut down the server while both blocking WS handlers are still active. */
    assert(kill(pid, SIGTERM) == 0);
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    close(fds[0]);
    close(fds[1]);

    assert(atomic_load_explicit(&ctx->exited, memory_order_acquire) == 2);
    assert(atomic_load_explicit(&ctx->destroyed, memory_order_acquire) == 1);
    assert(atomic_load_explicit(&ctx->uaf_seen, memory_order_acquire) == 0);
    munmap(ctx, sizeof(*ctx));
    puts("check_c1m_blocking_ws_cap_and_shutdown passed");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    async_ex_ctx *shared = mmap(NULL, 2 * sizeof(*shared), PROT_READ | PROT_WRITE,
                                MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(shared != MAP_FAILED);
    g_ex = &shared[0];
    g_ex_only = &shared[1];
    snprintf(g_ex->prefix, sizeof(g_ex->prefix), "ex:");
    snprintf(g_ex_only->prefix, sizeof(g_ex_only->prefix), "only:");
    for (int tls = 0; tls <= 1; tls++) {
        check_mode(1, tls);
        check_mode(0, tls);
        check_policy(1, tls);
        check_policy(0, tls);
    }
    check_c1m_blocking_ws_cap_and_shutdown();
    puts("test_websocket_app_modes passed");
    return 0;
}
