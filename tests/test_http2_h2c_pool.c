/**
 * @file test_http2_h2c_pool.c
 * @brief #1584: idle h2c connections must not lock out new h2c clients.
 *
 * Cleartext HTTP/2 (prior knowledge) is served by the HTTPS pool and its park
 * set, as TLS HTTP/2 is, so an idle h2c connection holds no thread and there
 * is no fixed number of h2c slots. The server (one worker process) gets
 * IDLE_CONNS connections that send only the preface and SETTINGS and then
 * stay idle; each must be served (SETTINGS, no GOAWAY), and a new client must
 * then get its response at once. Before, at most 64 h2c connections were
 * served, each on a thread of its own, and the rest were refused with GOAWAY.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/app.h>

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TEST_PORT 19992
#define IDLE_CONNS 100

static const unsigned char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
/* GET / (http, authority h) */
static const unsigned char get_root[] = {0x82, 0x86, 0x84, 0x01, 0x01, 'h'};

static void hello(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring_assign(res->body, "ok");
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static int read_full(int fd, unsigned char *buf, size_t len, uint64_t deadline) {
    size_t got = 0;
    while (got < len) {
        uint64_t now = now_ms();
        if (now >= deadline) return -1;
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int rc = poll(&p, 1, (int)(deadline - now));
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) return -1;
        ssize_t n = read(fd, buf + got, len - got);
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    return 0;
}

/* Read one frame; returns its type, or -1 on timeout/EOF. */
static int read_frame(int fd, uint32_t *sid, uint64_t deadline) {
    unsigned char h[9];
    unsigned char payload[16384];
    if (read_full(fd, h, 9, deadline) != 0) return -1;
    uint32_t len = ((uint32_t)h[0] << 16) | ((uint32_t)h[1] << 8) | h[2];
    if (len > sizeof(payload)) return -1;
    if (len && read_full(fd, payload, len, deadline) != 0) return -1;
    if (sid) *sid = (((uint32_t)h[5] & 0x7f) << 24) | ((uint32_t)h[6] << 16) |
                    ((uint32_t)h[7] << 8) | h[8];
    return h[3];
}

static void send_frame(int fd, uint8_t type, uint8_t flags, uint32_t sid, const void *p,
                       size_t len) {
    unsigned char hdr[9] = {(unsigned char)(len >> 16), (unsigned char)(len >> 8),
                            (unsigned char)len,         type,
                            flags,                      (unsigned char)((sid >> 24) & 0x7f),
                            (unsigned char)(sid >> 16), (unsigned char)(sid >> 8),
                            (unsigned char)sid};
    if (write(fd, hdr, 9) != 9) return;
    if (len) (void)!write(fd, p, len);
}

/* Connect and send the preface plus an empty SETTINGS. */
static int h2c_open(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(TEST_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(fd);
        return -1;
    }
    if (write(fd, preface, sizeof(preface) - 1) != (ssize_t)(sizeof(preface) - 1)) {
        close(fd);
        return -1;
    }
    send_frame(fd, 0x4, 0, 0, NULL, 0);
    return fd;
}

/* The server's first frame must be SETTINGS, not GOAWAY. */
static bool served(int fd, uint64_t deadline) {
    return read_frame(fd, NULL, deadline) == 0x4;
}

/* One GET on a fresh connection; true once its response HEADERS arrive. */
static bool request_ok(uint64_t deadline) {
    int fd = h2c_open();
    if (fd < 0) return false;
    send_frame(fd, 0x1, 0x5, 1, get_root, sizeof(get_root));
    bool ok = false;
    for (;;) {
        uint32_t sid = 0;
        int type = read_frame(fd, &sid, deadline);
        if (type < 0 || type == 0x7) break; /* timeout, EOF or GOAWAY */
        if (type == 0x1 && sid == 1) {
            ok = true;
            break;
        }
    }
    close(fd);
    return ok;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    int failures = 0;
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        setenv("CWIST_WORKERS", "1", 1);
        cwist_app *app = cwist_app_create();
        cwist_app_get(app, "/", hello);
        cwist_app_use_http2(app, true);
        _exit(cwist_app_listen(app, TEST_PORT) == 0 ? 0 : 1);
    }

    bool up = false;
    for (int i = 0; i < 50 && !up; i++) {
        usleep(100000);
        up = request_ok(now_ms() + 1000);
    }
    if (!up) {
        fprintf(stderr, "FAIL: server did not come up\n");
        failures++;
        goto out;
    }

    int idle[IDLE_CONNS];
    int refused = 0;
    for (int i = 0; i < IDLE_CONNS; i++) {
        idle[i] = h2c_open();
        if (idle[i] < 0 || !served(idle[i], now_ms() + 2000)) refused++;
    }
    if (refused) {
        fprintf(stderr, "FAIL: %d of %d idle h2c connections were not served\n", refused,
                IDLE_CONNS);
        failures++;
    }

    uint64_t t0 = now_ms();
    if (!request_ok(t0 + 2000)) {
        fprintf(stderr, "FAIL: a new h2c client got no response with %d idle connections open\n",
                IDLE_CONNS);
        failures++;
    } else {
        printf("new h2c client served in %llu ms with %d idle connections open\n",
               (unsigned long long)(now_ms() - t0), IDLE_CONNS);
    }
    for (int i = 0; i < IDLE_CONNS; i++)
        if (idle[i] >= 0) close(idle[i]);

out:
    if (pid > 0) {
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
    }
    if (failures) return 1;
    printf("h2c pool test passed\n");
    return 0;
}
