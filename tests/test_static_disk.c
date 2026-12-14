/**
 * @file test_static_disk.c
 * @brief The static startup scan does not follow directory symlinks
 *        (#1580).
 */
#include <cwist/sys/app/app.h>
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TEST_PORT 19434

static char g_root[128];

static void write_file(const char *name, size_t size, char seed) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", g_root, name);
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    for (size_t i = 0; i < size; i++) fputc(seed + (char)(i % 23), f);
    fclose(f);
}

static int connect_server(void) {
    /* The server must come up within 5 s: with two symlinks back to the
     * root the old startup scan did not finish at all (#1580). */
    for (int attempt = 0; attempt < 50; attempt++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(fd >= 0);
        struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(TEST_PORT)};
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            struct timeval tv = {.tv_sec = 5};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            return fd;
        }
        close(fd);
        struct timespec delay = {.tv_nsec = 100 * 1000000L};
        nanosleep(&delay, NULL);
    }
    return -1;
}

/* Send one Connection: close request and read the whole reply. */
static size_t fetch(const char *method, const char *path, const char *extra, char *buf,
                    size_t cap) {
    int fd = connect_server();
    assert(fd >= 0);
    char req[512];
    int n = snprintf(req, sizeof(req), "%s %s HTTP/1.1\r\nHost: h\r\n%sConnection: close\r\n\r\n",
                     method, path, extra ? extra : "");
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

static const char *body_of(const char *resp) {
    const char *end = strstr(resp, "\r\n\r\n");
    assert(end != NULL);
    return end + 4;
}

static void check_body(const char *body, size_t len, size_t offset, char seed) {
    for (size_t i = 0; i < len; i++) assert(body[i] == seed + (char)((offset + i) % 23));
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    snprintf(g_root, sizeof(g_root), "/tmp/cwist-static-disk-XXXXXX");
    assert(mkdtemp(g_root) != NULL);
    write_file("small.txt", 100, 'a');
    char link_path[256];
    snprintf(link_path, sizeof(link_path), "%s/a", g_root);
    assert(symlink(".", link_path) == 0);
    snprintf(link_path, sizeof(link_path), "%s/b", g_root);
    assert(symlink(".", link_path) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        setenv("CWIST_WORKERS", "1", 1);
        cwist_app *app = cwist_app_create();
        if (!app) _exit(1);
        cwist_app_static(app, "/s", g_root);
        int rc = cwist_app_listen(app, TEST_PORT);
        cwist_app_destroy(app);
        _exit(rc == 0 ? 0 : 1);
    }

    static char buf[4096];

    /* The server came up and serves the cached file. */
    size_t got = fetch("GET", "/s/small.txt", NULL, buf, sizeof(buf));
    assert(got > 0 && strncmp(buf, "HTTP/1.1 200 ", 13) == 0);
    check_body(body_of(buf), 100, 0, 'a');

    kill(pid, SIGTERM);
    int status = 0;
    for (int i = 0; i < 50 && waitpid(pid, &status, WNOHANG) != pid; i++) {
        struct timespec delay = {.tv_nsec = 100 * 1000000L};
        nanosleep(&delay, NULL);
        if (i == 49) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
        }
    }

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_root);
    assert(system(cmd) == 0);
    puts("All static scan tests passed.");
    return 0;
}
