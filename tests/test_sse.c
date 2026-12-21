#include <cwist/net/http/sse.h>
#include <cwist/sys/app/app.h>
#include <cwist/core/sstring/sstring.h>
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>

typedef struct {
    cwist_sse_stream_t *stream;
    atomic_int done;
} sse_sender;

static void *blocked_sender(void *arg) {
    sse_sender *sender = arg;
    char *payload = malloc(1024 * 1024 + 1);
    assert(payload != NULL);
    memset(payload, 'x', 1024 * 1024);
    payload[1024 * 1024] = '\0';
    while (cwist_sse_stream_send(sender->stream, "message", NULL, -1, payload).error.err_i16 == 0) {
    }
    free(payload);
    atomic_store(&sender->done, 1);
    return NULL;
}


/* --- Live streams through the real server (#1574, #1585) ---------------- */

#define SSE_TEST_PORT 19433

static void *late_sender(void *arg) {
    cwist_sse_stream_t *stream = arg;
    struct timespec delay = {.tv_nsec = 300 * 1000000L};
    nanosleep(&delay, NULL);
    (void)cwist_sse_stream_send(stream, "late", NULL, -1, "after-handler");
    cwist_sse_stream_close(stream);
    return NULL;
}

/* Keeps the stream past the handler, as a broadcaster would. HEAD gets a
 * stream that is already closed: its send fails and nothing is written. */
static void events_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)res;
    cwist_sse_stream_t *stream = cwist_sse_stream_open(req);
    if (!stream) return;
    if (req->method == CWIST_HTTP_HEAD) {
        if (cwist_sse_stream_send(stream, "head", NULL, -1, "must-not-appear").error.err_i16 == 0)
            fprintf(stderr, "HEAD stream accepted a send\n");
        cwist_sse_stream_close(stream);
        return;
    }
    pthread_t t;
    if (pthread_create(&t, NULL, late_sender, stream) != 0) {
        cwist_sse_stream_close(stream);
        return;
    }
    pthread_detach(t);
}

static void plain_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring_assign(res->body, "A-BODY");
}

static int sse_connect(void) {
    for (int attempt = 0; attempt < 50; attempt++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(fd >= 0);
        struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(SSE_TEST_PORT)};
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

/* Read until EOF (or the 5 s receive timeout) into buf. */
static size_t sse_read_all(int fd, char *buf, size_t cap) {
    size_t used = 0;
    while (used < cap - 1) {
        ssize_t n = recv(fd, buf + used, cap - 1 - used, 0);
        if (n <= 0) break;
        used += (size_t)n;
    }
    buf[used] = '\0';
    return used;
}

static void test_live_stream_server(void) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        setenv("CWIST_WORKERS", "1", 1);
        cwist_app *app = cwist_app_create();
        if (!app) _exit(1);
        cwist_app_get(app, "/a", plain_handler);
        cwist_app_get(app, "/events", events_handler);
        int rc = cwist_app_listen(app, SSE_TEST_PORT);
        cwist_app_destroy(app);
        _exit(rc == 0 ? 0 : 1);
    }

    /* 1. A pipelined response ahead of the stream goes out first, and the
     * stream keeps working after its handler returned: the server must not
     * close (and so free for reuse) the socket the stream holds. */
    int fd = sse_connect();
    assert(fd >= 0);
    const char *reqs = "GET /a HTTP/1.1\r\nHost: h\r\n\r\nGET /events HTTP/1.1\r\nHost: h\r\n\r\n";
    assert(send(fd, reqs, strlen(reqs), 0) == (ssize_t)strlen(reqs));
    char buf[8192];
    sse_read_all(fd, buf, sizeof(buf));
    close(fd);
    char *first = strstr(buf, "A-BODY");
    char *head = strstr(buf, "text/event-stream");
    assert(first != NULL && head != NULL && first < head);
    assert(strstr(buf, "event: late\ndata: after-handler\n\n") != NULL);

    /* 2. HEAD: the head only, no event bytes, then the connection closes. */
    fd = sse_connect();
    assert(fd >= 0);
    const char *head_req = "HEAD /events HTTP/1.1\r\nHost: h\r\n\r\n";
    assert(send(fd, head_req, strlen(head_req), 0) == (ssize_t)strlen(head_req));
    size_t got = sse_read_all(fd, buf, sizeof(buf));
    close(fd);
    char *end = strstr(buf, "\r\n\r\n");
    assert(strncmp(buf, "HTTP/1.1 200 ", 13) == 0);
    assert(strstr(buf, "text/event-stream") != NULL);
    assert(end != NULL && (size_t)(end + 4 - buf) == got);
    assert(strstr(buf, "must-not-appear") == NULL);

    kill(pid, SIGTERM);
    int status = 0;
    for (int i = 0; i < 50; i++) {
        if (waitpid(pid, &status, WNOHANG) == pid) return;
        struct timespec delay = {.tv_nsec = 100 * 1000000L};
        nanosleep(&delay, NULL);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
}

int main(void) {
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    assert(cwist_sse_response_init(res).error.err_i16 == 0);
    assert(cwist_sse_response_event(res, "update", "42", 1500, "first\nsecond").error.err_i16 == 0);
    assert(cwist_sse_response_comment(res, "heartbeat").error.err_i16 == 0);
    assert(cwist_sse_response_event(res, "safe", NULL, -1, " leading\rhidden: no\r\nlast").error.err_i16 == 0);
    cwist_sse_event_t typed = CWIST_SSE_NAMED("typed", "payload");
    assert(cwist_sse_response_write(res, &typed).error.err_i16 == 0);
    assert(strcmp(cwist_http_header_get(res->headers, "Content-Type"),
                  "text/event-stream; charset=utf-8") == 0);
    assert(
        strcmp(
            res->body->data,
            "id: 42\nevent: update\nretry: 1500\ndata: first\ndata: second\n\n: heartbeat\n\n"
            "event: safe\ndata:  leading\ndata: hidden: no\ndata: last\n\n"
            "event: typed\ndata: payload\n\n") ==
        0);
    cwist_http_response_destroy(res);

    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    cwist_http_request *req = cwist_http_request_create();
    req->client_fd = pair[0];
    cwist_sse_stream_t *stream = cwist_sse_stream_open(req);
    assert(stream != NULL && req->upgraded);
    assert(cwist_sse_stream_send(stream, "message", "7", -1, "ok").error.err_i16 == 0);
    char received[512] = {0};
    ssize_t n = read(pair[1], received, sizeof(received) - 1);
    assert(n > 0);
    assert(strstr(received, "Content-Type: text/event-stream") != NULL);
    assert(strstr(received, "Connection: close\r\n") != NULL);
    assert(strstr(received, "Connection: keep-alive") == NULL);
    assert(strstr(received, "id: 7\nevent: message\ndata: ok\n\n") != NULL);
    cwist_sse_event_t live_event = CWIST_SSE_EVENT("typed payload");
    assert(cwist_sse_stream_write(stream, &live_event).error.err_i16 == 0);
    assert(cwist_sse_stream_comment(stream, "keepalive").error.err_i16 == 0);
    /* The stream owns its socket (#1574): close() releases pair[0]. */
    cwist_sse_stream_close(stream);
    cwist_http_request_destroy(req);
    close(pair[1]);

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    req = cwist_http_request_create();
    req->client_fd = pair[0];
    stream = cwist_sse_stream_open(req);
    assert(stream != NULL);
    sse_sender sender = {.stream = stream};
    atomic_init(&sender.done, 0);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, blocked_sender, &sender) == 0);
    struct timespec delay = {.tv_nsec = 10000000};
    nanosleep(&delay, NULL);
    cwist_sse_stream_close(stream);
    assert(pthread_join(thread, NULL) == 0);
    assert(atomic_load(&sender.done));
    cwist_http_request_destroy(req);
    close(pair[1]);
    /* #956: live streams refuse TLS, HTTP/2 and HTTP/3 requests and write
     * nothing to their socket. */
    for (int kind = 0; kind < 3; kind++) {
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
        req = cwist_http_request_create();
        req->client_fd = pair[0];
        int marker = 0;
        if (kind == 0) req->https_conn = &marker;
        if (kind == 1) {
            req->stream_id = 1;
            cwist_sstring_assign(req->version, "HTTP/2");
        }
        if (kind == 2) cwist_sstring_assign(req->version, "HTTP/3");
        assert(cwist_sse_stream_open(req) == NULL);
        assert(!req->upgraded);
        char byte;
        assert(recv(pair[1], &byte, 1, MSG_DONTWAIT) < 0);
        req->https_conn = NULL;
        cwist_http_request_destroy(req);
        close(pair[0]);
        close(pair[1]);
    }
    /* Concurrent send and close while sender holds a reference. */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    req = cwist_http_request_create();
    req->client_fd = pair[0];
    stream = cwist_sse_stream_open(req);
    assert(stream != NULL);
    sender = (sse_sender){.stream = stream};
    atomic_init(&sender.done, 0);
    assert(pthread_create(&thread, NULL, blocked_sender, &sender) == 0);
    nanosleep(&delay, NULL);
    cwist_sse_stream_close(stream);
    assert(pthread_join(thread, NULL) == 0);
    assert(atomic_load(&sender.done));
    cwist_http_request_destroy(req);
    close(pair[1]);

    /* Failed header send marks the connection non-reusable (and upgraded if any
     * bytes were written before failure) (#1867). */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    close(pair[1]);
    req = cwist_http_request_create();
    req->client_fd = pair[0];
    req->keep_alive = true;
    assert(cwist_sse_stream_open(req) == NULL);
    assert(!req->keep_alive);
    cwist_http_request_destroy(req);
    close(pair[0]);

    test_live_stream_server();
    puts("All SSE tests passed.");
    return 0;
}
