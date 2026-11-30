/**
 * @file test_worker_master_death.c
 * @brief Forked workers exit when the master is killed outright.
 *
 * A graceful shutdown stops the workers through the master, but a SIGKILL
 * (or crash) of the master used to leave them running as orphans that kept
 * the port. Linux workers now get SIGTERM when the master dies. The test
 * starts a two-worker server, finds the worker through /proc, SIGKILLs the
 * master and waits for the worker to go away.
 */

#include <cwist/app.h>
#include <cwist/sys/app/app.h>

#include <arpa/inet.h>
#include <assert.h>
#include <dirent.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/prctl.h>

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

static void ok_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring_assign(res->body, "ok");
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
    return fd;
}

/* First process whose parent is @p parent, or -1. */
static pid_t find_child(pid_t parent) {
    DIR *d = opendir("/proc");
    if (!d) return -1;
    pid_t found = -1;
    struct dirent *e;
    while (found < 0 && (e = readdir(d)) != NULL) {
        char *end;
        long pid = strtol(e->d_name, &end, 10);
        if (*end != '\0' || pid <= 0) continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%ld/stat", pid);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char buf[512];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = '\0';
        /* The comm field may contain spaces; ppid follows ") S ". */
        char *rp = strrchr(buf, ')');
        int ppid;
        char state;
        if (rp && sscanf(rp + 1, " %c %d", &state, &ppid) == 2 && ppid == parent)
            found = (pid_t)pid;
    }
    closedir(d);
    return found;
}

/* A process that exited but was not reaped yet is gone for this test. */
static int process_alive(pid_t pid) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[512];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    char *rp = strrchr(buf, ')');
    char state = 0;
    if (rp) sscanf(rp + 1, " %c", &state);
    return state != 'Z' && state != 'X';
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    int port = free_tcp_port();
    assert(port > 0);
    pid_t master = fork();
    assert(master >= 0);
    if (master == 0) {
        setpgid(0, 0);
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        cwist_app *app = cwist_app_create();
        if (!app) _exit(2);
        cwist_app_get(app, "/", ok_handler);
        cwist_app_listen_ex(app, port, 2, 1);
        _exit(0);
    }
    setpgid(master, master);

    int fd = -1;
    for (int i = 0; i < 100 && fd < 0; i++) {
        fd = connect_port(port);
        if (fd < 0) usleep(50 * 1000);
    }
    assert(fd >= 0);
    close(fd);

    pid_t worker = -1;
    for (int i = 0; i < 100 && worker < 0; i++) {
        worker = find_child(master);
        if (worker < 0) usleep(50 * 1000);
    }
    if (worker < 0) {
        fprintf(stderr, "no worker process found under master %d\n", (int)master);
        kill(-master, SIGKILL);
        return 1;
    }

    kill(master, SIGKILL);
    int status;
    assert(waitpid(master, &status, 0) == master);

    /* The worker runs the graceful stop (drain included), so allow some
     * seconds before calling it an orphan. */
    int alive = 1;
    for (int i = 0; i < 200 && alive; i++) {
        alive = process_alive(worker);
        if (alive) usleep(50 * 1000);
    }
    if (alive) {
        fprintf(stderr, "worker %d outlived its killed master\n", (int)worker);
        kill(-master, SIGKILL);
        return 1;
    }
    puts("test_worker_master_death: worker exited after the master was killed");
    return 0;
}
#else
int main(void) {
    puts("test_worker_master_death: Linux only, skipped");
    return 0;
}
#endif
