/**
 * @file test_https_stalled_peer.c
 * @brief A TLS peer that stops in the middle of a record must not hold back
 *        other HTTPS connections.
 *
 * HTTP/2 over TLS is served on the HTTPS worker pool, which a pinned worker
 * process sized to one thread. The pool handed the session a blocking
 * socket, so SSL_read waited inside a record the peer never completed, with
 * no deadline, and every other TLS connection of that process queued behind
 * it (h2spec over TLS failed about one run in five that way).
 *
 * The server starts with one pool thread. Connection A completes the
 * handshake with ALPN h2 and then sends only the 5-byte header of a TLS
 * record. Connection B then sends an HTTP/2 GET and must get its response
 * within two seconds.
 */

#include <cwist/app.h>
#include <cwist/sys/app/app.h>

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <openssl/ssl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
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

static void hello(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring_assign(res->body, "ok");
}

static void run_server(int port) {
    setpgid(0, 0);
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    /* One HTTPS pool thread to start with, as in a pinned worker process. */
    setenv("CWIST_WORKER_THREADS", "1", 1);
    cwist_app *app = cwist_app_create();
    if (!app) _exit(2);
    if (cwist_app_use_https(app, TEST_CERT, TEST_KEY).error.err_i16 != 0) _exit(3);
    if (cwist_app_use_https2(app, true).error.err_i16 != 0) _exit(4);
    cwist_app_get(app, "/", hello);
    cwist_app_listen_ex(app, port, 1, 1);
    _exit(0);
}

static int tcp_connect(int port) {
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
    struct timeval tv = {.tv_sec = 2};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

/* TLS handshake offering only h2. */
static SSL *tls_h2_connect(SSL_CTX *ctx, int fd) {
    SSL *ssl = SSL_new(ctx);
    assert(ssl);
    SSL_set_fd(ssl, fd);
    if (SSL_connect(ssl) != 1) {
        SSL_free(ssl);
        return NULL;
    }
    const unsigned char *proto = NULL;
    unsigned len = 0;
    SSL_get0_alpn_selected(ssl, &proto, &len);
    assert(len == 2 && memcmp(proto, "h2", 2) == 0);
    return ssl;
}

static void write_frame(SSL *ssl, uint8_t type, uint8_t flags, uint32_t stream, const void *p,
                        size_t len) {
    uint8_t h[9] = {(uint8_t)(len >> 16), (uint8_t)(len >> 8), (uint8_t)len, type, flags,
                    (uint8_t)(stream >> 24), (uint8_t)(stream >> 16), (uint8_t)(stream >> 8),
                    (uint8_t)stream};
    assert(SSL_write(ssl, h, 9) == 9);
    if (len) assert(SSL_write(ssl, p, (int)len) == (int)len);
}

static int read_exact(SSL *ssl, uint8_t *buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        int n = SSL_read(ssl, buf + got, (int)(len - got));
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

/* Send a GET on stream 1 and wait for the response HEADERS frame. */
static int h2_get(SSL *ssl) {
    static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    assert(SSL_write(ssl, preface, sizeof(preface) - 1) == (int)(sizeof(preface) - 1));
    write_frame(ssl, 0x4, 0, 0, NULL, 0); /* SETTINGS */
    /* HPACK: :method GET, :scheme https, :path /, :authority "x" (literal
     * without indexing, name index 1). */
    static const uint8_t block[] = {0x82, 0x87, 0x84, 0x01, 0x01, 'x'};
    write_frame(ssl, 0x1, 0x5, 1, block, sizeof(block)); /* HEADERS, END_STREAM|END_HEADERS */
    for (;;) {
        uint8_t h[9];
        if (read_exact(ssl, h, 9) != 0) return -1;
        size_t len = ((size_t)h[0] << 16) | ((size_t)h[1] << 8) | h[2];
        uint8_t payload[16384];
        if (len > sizeof(payload) || read_exact(ssl, payload, len) != 0) return -1;
        uint32_t stream = ((uint32_t)(h[5] & 0x7f) << 24) | ((uint32_t)h[6] << 16) |
                          ((uint32_t)h[7] << 8) | h[8];
        if (h[3] == 0x4 && !(h[4] & 0x1)) write_frame(ssl, 0x4, 0x1, 0, NULL, 0); /* ACK */
        if (h[3] == 0x1 && stream == 1) return 0;
        if (h[3] == 0x7) return -1; /* GOAWAY */
    }
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    int port = free_tcp_port();
    assert(port > 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) run_server(port);
    setpgid(child, child);

    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    assert(ctx);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
    static const unsigned char alpn[] = "\x02h2";
    SSL_CTX_set_alpn_protos(ctx, alpn, sizeof(alpn) - 1);

    int fd_a = -1;
    for (int i = 0; i < 600 && fd_a < 0; i++) { /* up to 30 s: CI starts slowly */
        fd_a = tcp_connect(port);
        if (fd_a < 0) usleep(50 * 1000);
    }
    assert(fd_a >= 0);
    SSL *a = tls_h2_connect(ctx, fd_a);
    assert(a);
    /* The header of an application-data record announcing 32 bytes, and
     * nothing after it. */
    static const uint8_t partial[5] = {0x17, 0x03, 0x03, 0x00, 0x20};
    assert(send(fd_a, partial, sizeof(partial), MSG_NOSIGNAL) == (ssize_t)sizeof(partial));
    usleep(200 * 1000); /* let the pool thread pick up connection A */

    int fd_b = tcp_connect(port);
    assert(fd_b >= 0);
    double t0 = now_s();
    SSL *b = tls_h2_connect(ctx, fd_b);
    int rc = b ? h2_get(b) : -1;
    double took = now_s() - t0;

    if (b) SSL_free(b);
    close(fd_b);
    SSL_free(a);
    close(fd_a);
    SSL_CTX_free(ctx);
    kill(-child, SIGKILL);
    int status;
    waitpid(child, &status, 0);

    if (rc != 0) {
        fprintf(stderr, "FAIL: no HTTP/2 response while another TLS peer stalled (%.1f s)\n",
                took);
        return 1;
    }
    printf("test_https_stalled_peer: response in %.3f s while another peer stalled\n", took);
    return 0;
}
