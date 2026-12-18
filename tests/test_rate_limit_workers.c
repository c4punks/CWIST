/**
 * @file test_rate_limit_workers.c
 * @brief The in-memory rate limiter holds across forked workers (#1671):
 *        with 4 workers and a limit of 5, the 6th request is refused.
 */
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/middleware.h>
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_port;

static void ok_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, "ok");
}

static size_t fetch(const char *path, char *buf, size_t cap) {
    int fd = -1;
    for (int attempt = 0; attempt < 100; attempt++) {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(fd >= 0);
        struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)g_port)};
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) break;
        close(fd);
        fd = -1;
        struct timespec delay = {.tv_nsec = 50 * 1000000L};
        nanosleep(&delay, NULL);
    }
    assert(fd >= 0);
    struct timeval tv = {.tv_sec = 5};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char req[256];
    int n = snprintf(req, sizeof(req), "GET %s HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n", path);
    assert(send(fd, req, (size_t)n, 0) == n);
    size_t used = 0;
    while (used < cap - 1) {
        ssize_t r = recv(fd, buf + used, cap - 1 - used, 0);
        if (r <= 0) break;
        used += (size_t)r;
    }
    buf[used] = '\0';
    close(fd);
    return used;
}

/* A port the kernel just handed out, so it is free right now. */
static int free_port(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in addr = {.sin_family = AF_INET};
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    assert(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    close(fd);
    return ntohs(addr.sin_port);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    g_port = free_port();
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        setenv("CWIST_WORKERS", "4", 1);
        cwist_app *app = cwist_app_create();
        if (!app) _exit(1);
        cwist_app_use(app, cwist_mw_rate_limit_ip(5));
        cwist_app_get(app, "/", ok_handler);
        int rc = cwist_app_listen(app, g_port);
        cwist_app_destroy(app);
        _exit(rc == 0 ? 0 : 1);
    }

    static char buf[8192];
    int ok = 0, limited = 0;
    for (int i = 0; i < 12; i++) {
        fetch("/", buf, sizeof(buf));
        if (strncmp(buf, "HTTP/1.1 200 ", 13) == 0)
            ok++;
        else if (strncmp(buf, "HTTP/1.1 429 ", 13) == 0)
            limited++;
    }
    /* One token may come back during the run (5 per minute). */
    if (ok < 5 || ok > 6 || ok + limited != 12) {
        fprintf(stderr, "200 x%d, 429 x%d\n", ok, limited);
        assert(0);
    }

    kill(pid, SIGTERM);
    int status = 0;
    for (int i = 0; i < 100 && waitpid(pid, &status, WNOHANG) != pid; i++) {
        struct timespec delay = {.tv_nsec = 100 * 1000000L};
        nanosleep(&delay, NULL);
        if (i == 99) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
        }
    }
    puts("Rate limit holds across workers.");
    return 0;
}
