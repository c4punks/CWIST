/**
 * @file test_static_disk.c
 * @brief Static files the RAM cache does not hold are served from disk
 *        (#1576), and the startup scan does not follow directory symlinks
 *        (#1580). The cache evicts least recently used files to admit new
 *        ones, and a hot reload that no longer fits drops the stale copy
 *        (#1576). Dotfiles are not served, except .well-known (#1668).
 *        Subdirectories serve their index.html (#1680).
 */
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/shutdown.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TEST_PORT 19434
#define BIG_SIZE (64 * 1024)

static char g_root[128];
static int g_port = TEST_PORT;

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
        struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)g_port)};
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

/* --- LRU eviction and hot reload, with the server in this process so the
 * test can look at app->mem_manager (#1576). --- */

#define LRU_FILE 3000
#define LRU_BUDGET 8192

typedef struct {
    cwist_app *app;
    int result;
} lru_server_t;

static void *lru_server_thread(void *arg) {
    lru_server_t *s = arg;
    g_cwist_drain_timeout_sec = 1;
    s->result = cwist_app_listen_ex(s->app, g_port, 1, -1);
    return NULL;
}

/* The cache is created on the server thread. A request handler, which runs
 * after that, publishes it; the TCP round trip alone gives no ordering that
 * ThreadSanitizer can see. */
static cwist_fix_server_mem *_Atomic g_mem;

static void publish_mem_handler(cwist_http_request *req, cwist_http_response *res) {
    atomic_store_explicit(&g_mem, req->app->mem_manager, memory_order_release);
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, "ok");
}

static bool cache_holds(cwist_app *app, const char *name) {
    (void)app;
    cwist_fix_server_mem *mem = atomic_load_explicit(&g_mem, memory_order_acquire);
    assert(mem != NULL);
    bool found = false;
    pthread_mutex_lock(&mem->lock);
    for (size_t i = 0; i < mem->file_count && !found; i++) {
        const char *slash = strrchr(mem->files[i].fs_path, '/');
        found = slash && strcmp(slash + 1, name) == 0;
    }
    assert(mem->current_used <= mem->total_capacity);
    pthread_mutex_unlock(&mem->lock);
    return found;
}

static void fetch_ok(const char *name, size_t size, char seed) {
    static char buf[32 * 1024];
    char path[64];
    snprintf(path, sizeof(path), "/s/%s", name);
    size_t got = fetch("GET", path, NULL, buf, sizeof(buf));
    assert(strncmp(buf, "HTTP/1.1 200 ", 13) == 0);
    const char *body = body_of(buf);
    assert((size_t)(buf + got - body) == size);
    check_body(body, size, 0, seed);
}

static void test_lru_and_reload(void) {
    snprintf(g_root, sizeof(g_root), "/tmp/cwist-static-lru-XXXXXX");
    assert(mkdtemp(g_root) != NULL);
    g_port = TEST_PORT + 1;

    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    cwist_app_set_max_memspace(app, LRU_BUDGET);
    cwist_app_static(app, "/s", g_root);
    cwist_app_get(app, "/mem", publish_mem_handler);
    lru_server_t srv = {.app = app, .result = -1};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, lru_server_thread, &srv) == 0);
    static char sync_buf[1024];
    fetch("GET", "/mem", NULL, sync_buf, sizeof(sync_buf));
    assert(strncmp(sync_buf, "HTTP/1.1 200 ", 13) == 0);

    /* Files added after startup; two fit in the budget, three do not. */
    write_file("f1.txt", LRU_FILE, 'a');
    write_file("f2.txt", LRU_FILE, 'f');
    write_file("f3.txt", LRU_FILE, 'K');
    fetch_ok("f1.txt", LRU_FILE, 'a');
    fetch_ok("f2.txt", LRU_FILE, 'f');
    assert(cache_holds(app, "f1.txt") && cache_holds(app, "f2.txt"));
    fetch_ok("f1.txt", LRU_FILE, 'a'); /* f2 is now the least recently used */

    /* Before the fix a full cache never admitted another file. */
    fetch_ok("f3.txt", LRU_FILE, 'K');
    assert(cache_holds(app, "f3.txt"));
    assert(cache_holds(app, "f1.txt"));
    assert(!cache_holds(app, "f2.txt"));
    fetch_ok("f2.txt", LRU_FILE, 'f'); /* evicted files still serve */

    /* A cached file that grows past the budget: the old reload kept serving
     * the stale copy forever; now the entry is dropped and the new contents
     * stream from disk. Wait out the watcher (2 s interval). */
    assert(cache_holds(app, "f3.txt"));
    struct timespec pause = {.tv_sec = 1, .tv_nsec = 100 * 1000000L};
    nanosleep(&pause, NULL); /* a different mtime second */
    write_file("f3.txt", 3 * LRU_FILE, 'P');
    for (int i = 0; i < 60 && cache_holds(app, "f3.txt"); i++) {
        struct timespec delay = {.tv_nsec = 100 * 1000000L};
        nanosleep(&delay, NULL);
    }
    assert(!cache_holds(app, "f3.txt"));
    fetch_ok("f3.txt", 3 * LRU_FILE, 'P');

    /* #1915: deleting a cached file on disk must cause the watcher to evict it
     * so requests return 404 rather than stale cached contents. */
    assert(cache_holds(app, "f2.txt"));
    char f2_path[256];
    snprintf(f2_path, sizeof(f2_path), "%s/f2.txt", g_root);
    assert(unlink(f2_path) == 0);
    for (int i = 0; i < 60 && cache_holds(app, "f2.txt"); i++) {
        struct timespec delay = {.tv_nsec = 100 * 1000000L};
        nanosleep(&delay, NULL);
    }
    assert(!cache_holds(app, "f2.txt"));
    fetch("GET", "/s/f2.txt", NULL, sync_buf, sizeof(sync_buf));
    assert(strncmp(sync_buf, "HTTP/1.1 404 ", 13) == 0);

    cwist_shutdown_request();
    pthread_join(tid, NULL);
    assert(srv.result == 0);
    cwist_app_destroy(app);
    cwist_shutdown_reset();

    /* #1915: duplicate symlinks / overlapping static mounts must not insert
     * duplicate fs_path entries into mem_manager->files. */
    {
        char dup_root[128];
        snprintf(dup_root, sizeof(dup_root), "/tmp/cwist-static-dup-XXXXXX");
        assert(mkdtemp(dup_root) != NULL);
        char target_path[256], link_path[256];
        snprintf(target_path, sizeof(target_path), "%s/real.txt", dup_root);
        snprintf(link_path, sizeof(link_path), "%s/alias.txt", dup_root);
        FILE *tf = fopen(target_path, "wb");
        assert(tf != NULL);
        assert(fwrite("hello-dedup", 1, 11, tf) == 11);
        assert(fclose(tf) == 0);
        assert(symlink(target_path, link_path) == 0);

        cwist_app *dapp = cwist_app_create();
        assert(dapp != NULL);
        cwist_app_static(dapp, "/s1", dup_root);
        cwist_app_static(dapp, "/s2", dup_root);
        cwist_app_get(dapp, "/mem", publish_mem_handler);
        g_port = TEST_PORT + 2;
        lru_server_t dsrv = {.app = dapp, .result = -1};
        pthread_t dtid;
        atomic_store_explicit(&g_mem, NULL, memory_order_release);
        assert(pthread_create(&dtid, NULL, lru_server_thread, &dsrv) == 0);
        fetch("GET", "/mem", NULL, sync_buf, sizeof(sync_buf));
        assert(strncmp(sync_buf, "HTTP/1.1 200 ", 13) == 0);

        cwist_fix_server_mem *dmem = atomic_load_explicit(&g_mem, memory_order_acquire);
        assert(dmem != NULL);
        pthread_mutex_lock(&dmem->lock);
        assert(dmem->file_count == 1);
        pthread_mutex_unlock(&dmem->lock);

        cwist_shutdown_request();
        pthread_join(dtid, NULL);
        assert(dsrv.result == 0);
        cwist_app_destroy(dapp);
        cwist_shutdown_reset();

        unlink(link_path);
        unlink(target_path);
        rmdir(dup_root);
    }

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_root);
    assert(system(cmd) == 0);
    puts("Static cache LRU and reload tests passed.");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    snprintf(g_root, sizeof(g_root), "/tmp/cwist-static-disk-XXXXXX");
    assert(mkdtemp(g_root) != NULL);
    write_file("small.txt", 100, 'a');
    write_file("big.bin", BIG_SIZE, 'A');
    write_file(".env", 10, 's');
    char dir_path[256];
    const char *dirs[] = {".git", ".well-known", "sub"};
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        snprintf(dir_path, sizeof(dir_path), "%s/%s", g_root, dirs[i]);
        assert(mkdir(dir_path, 0700) == 0);
    }
    write_file(".git/config", 10, 's');
    write_file(".well-known/security.txt", 10, 'w');
    write_file("sub/.htpasswd", 10, 's');
    write_file("sub/index.html", 12, 'i');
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
        /* A cache far smaller than big.bin: it used to answer 404 forever. */
        cwist_app_set_max_memspace(app, 4096);
        cwist_app_static(app, "/s", g_root);
        int rc = cwist_app_listen(app, TEST_PORT);
        cwist_app_destroy(app);
        _exit(rc == 0 ? 0 : 1);
    }

    static char buf[BIG_SIZE + 4096];

    /* A cached file still works. */
    size_t got = fetch("GET", "/s/small.txt", NULL, buf, sizeof(buf));
    assert(got > 0 && strncmp(buf, "HTTP/1.1 200 ", 13) == 0);
    check_body(body_of(buf), 100, 0, 'a');

    /* #1576: a file the cache refuses streams from disk. */
    got = fetch("GET", "/s/big.bin", NULL, buf, sizeof(buf));
    assert(strncmp(buf, "HTTP/1.1 200 ", 13) == 0);
    assert(strstr(buf, "Content-Length: 65536\r\n") != NULL);
    assert(strstr(buf, "ETag: \"") != NULL);
    const char *body = body_of(buf);
    assert((size_t)(buf + got - body) == BIG_SIZE);
    check_body(body, BIG_SIZE, 0, 'A');

    /* Ranges and HEAD work on the disk path too. */
    got = fetch("GET", "/s/big.bin", "Range: bytes=1000-1999\r\n", buf, sizeof(buf));
    assert(strncmp(buf, "HTTP/1.1 206 ", 13) == 0);
    assert(strstr(buf, "Content-Range: bytes 1000-1999/65536\r\n") != NULL);
    body = body_of(buf);
    assert((size_t)(buf + got - body) == 1000);
    check_body(body, 1000, 1000, 'A');

    got = fetch("HEAD", "/s/big.bin", NULL, buf, sizeof(buf));
    assert(strncmp(buf, "HTTP/1.1 200 ", 13) == 0);
    assert(strstr(buf, "Content-Length: 65536\r\n") != NULL);
    assert(*body_of(buf) == '\0');

    /* A large file added after startup is served as well. */
    write_file("late.bin", BIG_SIZE, 'K');
    got = fetch("GET", "/s/late.bin", NULL, buf, sizeof(buf));
    assert(strncmp(buf, "HTTP/1.1 200 ", 13) == 0);
    body = body_of(buf);
    assert((size_t)(buf + got - body) == BIG_SIZE);
    check_body(body, BIG_SIZE, 0, 'K');

    /* #1580: files under a directory symlink are still served on request,
     * through the confined lookup (the link points inside the root). */
    got = fetch("GET", "/s/a/small.txt", NULL, buf, sizeof(buf));
    assert(strncmp(buf, "HTTP/1.1 200 ", 13) == 0);

    /* #1668: dotfiles are not served; .well-known is. */
    const char *hidden[] = {"/s/.env", "/s/.git/config", "/s/sub/.htpasswd", "/s/%2eenv"};
    for (size_t i = 0; i < sizeof(hidden) / sizeof(hidden[0]); i++) {
        fetch("GET", hidden[i], NULL, buf, sizeof(buf));
        if (strncmp(buf, "HTTP/1.1 404 ", 13) != 0) {
            fprintf(stderr, "%s was served: %.40s\n", hidden[i], buf);
            assert(0);
        }
    }
    fetch("GET", "/s/.well-known/security.txt", NULL, buf, sizeof(buf));
    assert(strncmp(buf, "HTTP/1.1 200 ", 13) == 0);

    /* #1680: a subdirectory serves its index.html, and redirects to the
     * slash form first. */
    fetch("GET", "/s/sub/", NULL, buf, sizeof(buf));
    assert(strncmp(buf, "HTTP/1.1 200 ", 13) == 0);
    check_body(body_of(buf), 12, 0, 'i');
    fetch("GET", "/s/sub", NULL, buf, sizeof(buf));
    assert(strncmp(buf, "HTTP/1.1 301 ", 13) == 0);
    assert(strstr(buf, "Location: /s/sub/\r\n") != NULL);
    fetch("GET", "/s/sub?x=1", NULL, buf, sizeof(buf));
    assert(strstr(buf, "Location: /s/sub/?x=1\r\n") != NULL);
    fetch("GET", "/s/a/", NULL, buf, sizeof(buf));
    assert(strncmp(buf, "HTTP/1.1 404 ", 13) == 0); /* no index.html in the root */

    /* #1732: symlink to an external directory must return 403, not 301. */
    char ext_dir[160];
    snprintf(ext_dir, sizeof(ext_dir), "%s-ext", g_root);
    assert(mkdir(ext_dir, 0755) == 0);
    char ext_link[160];
    snprintf(ext_link, sizeof(ext_link), "%s/extdir", g_root);
    assert(symlink(ext_dir, ext_link) == 0);
    fetch("GET", "/s/extdir", NULL, buf, sizeof(buf));
    assert(strncmp(buf, "HTTP/1.1 403 ", 13) == 0);
    unlink(ext_link);
    rmdir(ext_dir);

    /* #1724: relative static path >= PATH_MAX must be rejected with 400. */
    {
        size_t long_len = 4100;
        char *long_path = malloc(long_len + 4);
        assert(long_path != NULL);
        long_path[0] = '/';
        long_path[1] = 's';
        long_path[2] = '/';
        memset(long_path + 3, 'a', long_len);
        long_path[3 + long_len] = '\0';
        int fd = connect_server();
        assert(fd >= 0);
        const char *p1 = "GET ";
        const char *p2 = " HTTP/1.1\r\nHost: h\r\nConnection: close\r\n\r\n";
        assert(send(fd, p1, strlen(p1), 0) == (ssize_t)strlen(p1));
        assert(send(fd, long_path, strlen(long_path), 0) == (ssize_t)strlen(long_path));
        assert(send(fd, p2, strlen(p2), 0) == (ssize_t)strlen(p2));
        ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
        assert(n > 0);
        buf[n] = '\0';
        close(fd);
        free(long_path);
        assert(strncmp(buf, "HTTP/1.1 400 ", 13) == 0 ||
               strncmp(buf, "HTTP/1.1 414 ", 13) == 0);
    }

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
    test_lru_and_reload();
    puts("All static disk-fallback tests passed.");
    return 0;
}
