/**
 * @file test_websocket_app_modes.c
 * @brief A blocking cwist_app_ws() handler works in both server modes.
 *
 * In C1M mode the route handler runs on a reactor thread with a non-blocking
 * fd; the blocking handler used to see EAGAIN at once, so every connection
 * closed right after the 101. Each mode runs in a forked server: echo a text
 * message, answer a PING, and complete the close handshake. In C1M mode a
 * client that sends a frame before the 101 (RFC 6455 section 4.1) gets 400.
 */

#include <cwist/app.h>
#include <cwist/sys/app/app.h>
#include <cwist/net/websocket/websocket.h>

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static void echo_handler(cwist_websocket *ws) {
    cwist_ws_frame *frame;
    while ((frame = cwist_websocket_receive(ws)) != NULL) {
        if (frame->opcode == CWIST_WS_FRAME_TEXT || frame->opcode == CWIST_WS_FRAME_BINARY)
            cwist_websocket_send(ws, frame->opcode, frame->payload, frame->payload_len);
        cwist_websocket_frame_destroy(frame);
    }
    /* The framework closes and frees ws when the handler returns. */
}

static void run_server(int port, int c1m) {
    /* The server forks its workers; a process group lets the test kill them
     * all (PR_SET_PDEATHSIG is not inherited across fork). */
    setpgid(0, 0);
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    cwist_app *app = cwist_app_create();
    if (!app) _exit(2);
    cwist_app_ws(app, "/ws", echo_handler);
    cwist_app_listen_ex(app, port, 2, c1m);
    _exit(0);
}

static int connect_port(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(fd);
        return -1;
    }
    struct timeval tv = {.tv_sec = 5};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

static const char upgrade_req[] = "GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n"
                                  "Connection: Upgrade\r\n"
                                  "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                                  "Sec-WebSocket-Version: 13\r\n\r\n";

/* Read the response head; returns the status code. */
static int read_status(int fd) {
    char buf[1024];
    size_t got = 0;
    while (got < sizeof(buf) - 1) {
        ssize_t n = recv(fd, buf + got, 1, 0);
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

static void send_frame(int fd, uint8_t head0, const void *payload, size_t len) {
    uint8_t frame[140];
    size_t n = masked_frame(frame, head0, payload, len);
    assert(send(fd, frame, n, MSG_NOSIGNAL) == (ssize_t)n);
}

static void read_frame(int fd, uint8_t *head0, uint8_t *payload, size_t *len) {
    uint8_t head[2];
    size_t got = 0;
    while (got < 2) {
        ssize_t n = recv(fd, head + got, 2 - got, 0);
        assert(n > 0);
        got += (size_t)n;
    }
    assert((head[1] & 0x80) == 0 && (head[1] & 0x7f) < 126);
    *head0 = head[0];
    *len = head[1] & 0x7f;
    got = 0;
    while (got < *len) {
        ssize_t n = recv(fd, payload + got, *len - got, 0);
        assert(n > 0);
        got += (size_t)n;
    }
}

static void check_mode(int c1m) {
    int port = 22000 + (int)(getpid() % 20000) + c1m;
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) run_server(port, c1m);
    setpgid(child, child);

    int fd = -1;
    for (int i = 0; i < 100 && fd < 0; i++) {
        fd = connect_port(port);
        if (fd < 0) usleep(50 * 1000);
    }
    assert(fd >= 0);

    assert(send(fd, upgrade_req, sizeof(upgrade_req) - 1, MSG_NOSIGNAL) ==
           (ssize_t)(sizeof(upgrade_req) - 1));
    assert(read_status(fd) == 101);

    uint8_t head0, payload[128];
    size_t len;
    send_frame(fd, 0x81, "hello", 5);
    read_frame(fd, &head0, payload, &len);
    assert(head0 == 0x81 && len == 5 && memcmp(payload, "hello", 5) == 0);

    send_frame(fd, 0x89, "p", 1);
    read_frame(fd, &head0, payload, &len);
    assert(head0 == 0x8A && len == 1 && payload[0] == 'p');

    const uint8_t code[2] = {0x03, 0xE8}; /* 1000 */
    send_frame(fd, 0x88, code, sizeof(code));
    read_frame(fd, &head0, payload, &len);
    assert(head0 == 0x88 && len == 2 && payload[0] == 0x03 && payload[1] == 0xE8);
    char eof;
    assert(recv(fd, &eof, 1, 0) == 0);
    close(fd);

    if (c1m) {
        /* A frame sent before the 101 is a protocol error. */
        fd = connect_port(port);
        assert(fd >= 0);
        uint8_t early[sizeof(upgrade_req) + 16];
        memcpy(early, upgrade_req, sizeof(upgrade_req) - 1);
        size_t n = sizeof(upgrade_req) - 1;
        n += masked_frame(early + n, 0x81, "x", 1);
        assert(send(fd, early, n, MSG_NOSIGNAL) == (ssize_t)n);
        assert(read_status(fd) == 400);
        close(fd);
    }

    kill(-child, SIGKILL);
    int status;
    assert(waitpid(child, &status, 0) == child);
    printf("cwist_app_ws in %s mode: echo, ping and close: ok\n", c1m ? "C1M" : "classic");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    check_mode(1);
    check_mode(0);
    puts("test_websocket_app_modes passed");
    return 0;
}
