#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/test_client.h>
#include <cwist/sys/app/shutdown.h>
#include <arpa/inet.h>
#include <assert.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void root_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, "root");
}

static void sub_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, "sub");
}

static void root_only_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
    cwist_sstring_assign(res->body, "root-only");
}

typedef struct {
    cwist_app *app;
    unsigned short port;
    unsigned short extra;
    int rc;
    int done;
} multiport_run_t;

static void *multiport_thread(void *arg) {
    multiport_run_t *run = arg;
    unsigned short extra[] = {run->extra};
    run->rc = cwist_app_multiport(&run->app, run->port, cwist_create_multiport(extra));
    __atomic_store_n(&run->done, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

/* Two distinct ports the kernel just handed out (#1683): a fixed range can
 * collide with ephemeral ports other sockets on the machine hold. */
static void free_port_pair(unsigned short *a, unsigned short *b) {
    int fds[2];
    unsigned short ports[2];
    for (int i = 0; i < 2; i++) {
        struct sockaddr_in addr = {.sin_family = AF_INET};
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        socklen_t len = sizeof(addr);
        fds[i] = socket(AF_INET, SOCK_STREAM, 0);
        assert(fds[i] >= 0);
        assert(bind(fds[i], (struct sockaddr *)&addr, sizeof(addr)) == 0);
        assert(getsockname(fds[i], (struct sockaddr *)&addr, &len) == 0);
        ports[i] = ntohs(addr.sin_port);
    }
    close(fds[0]);
    close(fds[1]);
    *a = ports[0];
    *b = ports[1];
}

/* Issue #1525: cwist_shutdown_request() closes the first listener through
 * g_cwist_listen_fd; the facade must not close that number again on its way
 * out, because by then it can belong to another descriptor. */
static void test_shutdown_does_not_double_close_listener(void) {
    multiport_run_t run;
    pthread_t tid;
    int listen_fd = -1;
    /* Another process can still take a port between the check and the
     * bind: start over with new ports when the listen fails. */
    for (int attempt = 0; attempt < 8 && listen_fd < 0; attempt++) {
        memset(&run, 0, sizeof(run));
        run.app = cwist_app_create();
        assert(run.app != NULL);
        free_port_pair(&run.port, &run.extra);
        cwist_app_get(run.app, "/who", root_handler);
        cwist_shutdown_reset();

        assert(pthread_create(&tid, NULL, multiport_thread, &run) == 0);
        for (int i = 0; i < 500 && listen_fd < 0; i++) {
            listen_fd = __atomic_load_n(&g_cwist_listen_fd, __ATOMIC_SEQ_CST);
            if (listen_fd >= 0 || __atomic_load_n(&run.done, __ATOMIC_SEQ_CST)) break;
            struct timespec ts = {0, 10 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
        if (listen_fd < 0) {
            fprintf(stderr, "multiport listen on %u/%u failed, retrying\n", run.port, run.extra);
            cwist_shutdown_request();
            assert(pthread_join(tid, NULL) == 0);
            cwist_shutdown_restore_handlers();
            cwist_shutdown_reset();
            cwist_app_destroy(run.app);
        }
    }
    assert(listen_fd >= 0);

    cwist_shutdown_request();
    /* Take the freed number back as an unrelated descriptor. */
    int held[64];
    int nheld = 0;
    int reused = -1;
    while (nheld < 64) {
        int d = dup(STDERR_FILENO);
        assert(d >= 0);
        held[nheld++] = d;
        if (d == listen_fd) {
            reused = d;
            break;
        }
        if (d > listen_fd) break;
    }
    assert(reused == listen_fd);

    assert(pthread_join(tid, NULL) == 0);
    assert(run.rc == 0);
    assert(fcntl(reused, F_GETFD) != -1);
    for (int i = 0; i < nheld; i++) close(held[i]);
    cwist_shutdown_reset();
    cwist_app_destroy(run.app);
}

static void dummy_sig_handler(int sig) {
    (void)sig;
}

static atomic_int g_mp_ws_entered = 0;

static void mp_blocking_ws_handler(cwist_websocket *ws) {
    atomic_store_explicit(&g_mp_ws_entered, 1, memory_order_release);
    cwist_ws_frame *f;
    while ((f = cwist_websocket_receive(ws)) != NULL) {
        cwist_websocket_frame_destroy(f);
    }
}

/* #1915: multiport cleartext graceful shutdown must not hang on active blocking
 * WebSocket clients, and cwist_app_multiport() must restore signal handlers on
 * both error and normal exit paths. */
static void test_multiport_ws_shutdown_and_signals(void) {
    struct sigaction custom = {0};
    custom.sa_handler = dummy_sig_handler;
    sigemptyset(&custom.sa_mask);
    struct sigaction orig_term = {0}, check_term = {0};
    assert(sigaction(SIGTERM, &custom, &orig_term) == 0);

    /* Error exit path must restore SIGTERM handler. */
    cwist_app *null_app = NULL;
    cwist_multiport_t empty = cwist_create_multiport_from_array(NULL, 0);
    assert(cwist_app_multiport(&null_app, 0, empty) == -1);
    assert(sigaction(SIGTERM, NULL, &check_term) == 0);
    assert(check_term.sa_handler == dummy_sig_handler);

    /* Active blocking WS client over cleartext multiport must unblock cleanly on shutdown. */
    multiport_run_t run;
    pthread_t tid;
    int listen_fd = -1;
    for (int attempt = 0; attempt < 8 && listen_fd < 0; attempt++) {
        memset(&run, 0, sizeof(run));
        run.app = cwist_app_create();
        assert(run.app != NULL);
        free_port_pair(&run.port, &run.extra);
        cwist_app_ws(run.app, "/ws", mp_blocking_ws_handler);
        atomic_store_explicit(&g_mp_ws_entered, 0, memory_order_release);
        cwist_shutdown_reset();

        assert(pthread_create(&tid, NULL, multiport_thread, &run) == 0);
        for (int i = 0; i < 500 && listen_fd < 0; i++) {
            listen_fd = __atomic_load_n(&g_cwist_listen_fd, __ATOMIC_SEQ_CST);
            if (listen_fd >= 0 || __atomic_load_n(&run.done, __ATOMIC_SEQ_CST)) break;
            struct timespec ts = {0, 10 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
        if (listen_fd < 0) {
            cwist_shutdown_request();
            assert(pthread_join(tid, NULL) == 0);
            cwist_shutdown_reset();
            cwist_app_destroy(run.app);
        }
    }
    assert(listen_fd >= 0);

    /* Open a WebSocket connection and keep it idle in cwist_websocket_receive(). */
    int cfd = socket(AF_INET, SOCK_STREAM, 0);
    assert(cfd >= 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(run.port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    assert(connect(cfd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    const char *ws_req =
        "GET /ws HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    assert(send(cfd, ws_req, strlen(ws_req), 0) == (ssize_t)strlen(ws_req));
    char resp[512];
    ssize_t rn = recv(cfd, resp, sizeof(resp) - 1, 0);
    assert(rn > 0);
    resp[rn] = '\0';
    assert(strstr(resp, "101 Switching Protocols") != NULL);

    for (int i = 0; i < 200 && !atomic_load_explicit(&g_mp_ws_entered, memory_order_acquire); i++) {
        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    assert(atomic_load_explicit(&g_mp_ws_entered, memory_order_acquire) == 1);

    /* Trigger graceful shutdown WITHOUT closing cfd first; server must NOT hang. */
    cwist_shutdown_request();
    assert(pthread_join(tid, NULL) == 0);
    assert(run.rc == 0);
    close(cfd);

    /* Normal exit path must also restore SIGTERM handler. */
    assert(sigaction(SIGTERM, NULL, &check_term) == 0);
    assert(check_term.sa_handler == dummy_sig_handler);
    assert(sigaction(SIGTERM, &orig_term, NULL) == 0);

    cwist_shutdown_reset();
    cwist_app_destroy(run.app);
    printf("test_multiport_ws_shutdown_and_signals: OK\n");
}

/* #1929: cwist_app_listen_ex(..., port=0, workers=2, ...) must resolve the
 * ephemeral port before forking so parent and worker bind the same port. */
static void test_multiworker_ephemeral_port_zero(void) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        cwist_app *app = cwist_app_create();
        assert(app != NULL);
        cwist_app_get(app, "/who", root_handler);
        cwist_shutdown_reset();
        /* Spawn a short-lived stopper thread in the supervisor so it exits cleanly. */
        int rc = cwist_app_listen_ex(app, 0, 2, 1);
        cwist_app_destroy(app);
        _exit(rc == 0 ? 0 : 1);
    }
    struct timespec ts = {0, 250 * 1000 * 1000};
    nanosleep(&ts, NULL);
    assert(kill(pid, SIGTERM) == 0);
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    printf("test_multiworker_ephemeral_port_zero: OK\n");
}

int main(void) {
    unsigned short additional[] = {18081, 18082};
    cwist_multiport_t ports = cwist_create_multiport(additional);
    assert(ports.valid);
    assert(ports.count == 2);
    assert(ports.ports[0] == 18081);
    assert(ports.ports[1] == 18082);

    cwist_multiport_t empty = cwist_create_multiport_from_array(NULL, 0);
    assert(empty.valid);
    assert(empty.count == 0);

    cwist_app *root = cwist_app_create();
    assert(root != NULL);
    root->port = 18080;
    cwist_app_get(root, "/who", root_handler);

    cwist_app *sub = cwist_multiport_get_app(&root, 18081);
    assert(sub != NULL);
    assert(sub != root);
    assert(sub->port == 18081);
    assert(cwist_multiport_get_app(&root, 18080) == NULL);
    assert(cwist_multiport_get_app(&root, 0) == NULL);
    assert(cwist_multiport_get_app(&root, 18081) == sub);

    cwist_app_get(sub, "/who", sub_handler);
    cwist_app_get(root, "/root-only", root_only_handler);

    cwist_test_client *root_client = cwist_test_client_create(root);
    cwist_test_client *sub_client = cwist_test_client_create(sub);
    assert(root_client != NULL);
    assert(sub_client != NULL);

    cwist_http_response *res = cwist_test_client_get(root_client, "/who");
    assert(res != NULL && res->body != NULL);
    assert(strcmp(res->body->data, "root") == 0);
    cwist_http_response_destroy(res);

    res = cwist_test_client_get(sub_client, "/who");
    assert(res != NULL && res->body != NULL);
    assert(strcmp(res->body->data, "sub") == 0);
    cwist_http_response_destroy(res);

    res = cwist_test_client_get(sub_client, "/root-only");
    assert(res != NULL);
    assert(res->status_code == CWIST_HTTP_NOT_FOUND);
    cwist_http_response_destroy(res);

    cwist_test_client_destroy(sub_client);
    cwist_test_client_destroy(root_client);
    cwist_app_destroy(root);

    test_shutdown_does_not_double_close_listener();
    test_multiport_ws_shutdown_and_signals();
    test_multiworker_ephemeral_port_zero();

    printf("test_multiport: OK\n");
    return 0;
}
