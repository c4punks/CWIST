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
 */

#include <cwist/app.h>
#include <cwist/sys/app/app.h>
#include <cwist/net/websocket/websocket.h>
#include <cwist/net/websocket/websocket_async.h>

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

static void async_echo(cwist_websocket_async *ws, cwist_ws_frame *frame, void *user_data) {
    (void)user_data;
    if (frame->opcode == CWIST_WS_FRAME_TEXT || frame->opcode == CWIST_WS_FRAME_BINARY)
        cwist_websocket_async_send(ws, frame->opcode, frame->payload, frame->payload_len);
    cwist_websocket_frame_destroy(frame);
}

static void run_server(int port, int c1m, int tls) {
    /* The server forks its workers; a process group lets the test kill them
     * all (PR_SET_PDEATHSIG is not inherited across fork). */
    setpgid(0, 0);
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    cwist_app *app = cwist_app_create();
    if (!app) _exit(2);
    if (tls && (cwist_app_use_https(app, TEST_CERT, TEST_KEY).error.err_i16 != 0)) _exit(3);
    cwist_app_ws(app, "/ws", echo_handler);
    cwist_app_ws_async(app, "/async", async_echo, NULL);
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

/* Read the response head; returns the status code. */
static int read_status(client_t *c) {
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

static void check_mode(int c1m, int tls) {
    int port = free_tcp_port();
    assert(port > 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) run_server(port, c1m, tls);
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
    /* The async route needs the C1M reactor; classic mode answers 501. On
     * the v4 LTS line HTTPS always runs on the classic pool, so the async
     * route over TLS answers 501 too. */
    if (c1m && !tls) {
        check_echo_session(port, tls, "/async");
    } else {
        client_t a;
        assert(client_connect(&a, port, tls) == 0);
        char areq[512];
        int areq_len = snprintf(areq, sizeof(areq), upgrade_req_fmt, "/async");
        client_send(&a, areq, (size_t)areq_len);
        assert(read_status(&a) == 501);
        client_close(&a);
    }

    if (c1m && !tls) {
        /* A frame sent before the 101 is a protocol error. (C1M only, and
         * on the v4 LTS line TLS connections run in classic mode.) */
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
           c1m && !tls ? " and cwist_app_ws_async" : "", c1m ? "C1M" : "classic", tls ? "TLS" : "TCP");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    for (int tls = 0; tls <= 1; tls++) {
        check_mode(1, tls);
        check_mode(0, tls);
    }
    puts("test_websocket_app_modes passed");
    return 0;
}
