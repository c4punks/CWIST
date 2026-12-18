#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/test_client.h>
#include <cwist/sys/app/shutdown.h>
#include <arpa/inet.h>
#include <assert.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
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
    cwist_shutdown_restore_handlers();
    cwist_shutdown_reset();
    cwist_app_destroy(run.app);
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

    printf("test_multiport: OK\n");
    return 0;
}
