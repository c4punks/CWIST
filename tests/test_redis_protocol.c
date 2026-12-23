#define _POSIX_C_SOURCE 200809L
#include <cwist/net/redis/cwist_redis.h>
#include <cwist/net/nats/cwist_nats.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/sstring/sstring.h>

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#ifdef CWIST_TEST_WRAP
static int fail_append;
cwist_error_t __real_cwist_sstring_append(cwist_sstring *str, const char *data);
cwist_error_t __wrap_cwist_sstring_append(cwist_sstring *str, const char *data) {
    if (fail_append) return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_sstring_append(str, data);
}
#endif

typedef struct {
    int listen_fd;
    uint16_t port;
    const char *wire;
    size_t wire_len;
    pthread_t thread;
    int hold_open; /* after the reply, wait for the client to close */
} mock_server;

static int send_all(int fd, const char *data, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = send(fd, data + done, len - done, MSG_NOSIGNAL);
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static void *mock_main(void *arg) {
    mock_server *server = arg;
    int fd = accept(server->listen_fd, NULL, NULL);
    if (fd >= 0) {
        char request[4096];
        (void)recv(fd, request, sizeof(request), 0);
        (void)send_all(fd, server->wire, server->wire_len);
        while (server->hold_open && recv(fd, request, sizeof(request), 0) > 0) {
        }
        close(fd);
    }
    close(server->listen_fd);
    return NULL;
}

static void mock_start_mode(mock_server *server, const char *wire, int hold_open);

static void mock_start(mock_server *server, const char *wire) {
    mock_start_mode(server, wire, 0);
}

static void mock_start_mode(mock_server *server, const char *wire, int hold_open) {
    memset(server, 0, sizeof(*server));
    server->hold_open = hold_open;
    server->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(server->listen_fd >= 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(server->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t addr_len = sizeof(addr);
    assert(getsockname(server->listen_fd, (struct sockaddr *)&addr, &addr_len) == 0);
    server->port = ntohs(addr.sin_port);
    assert(listen(server->listen_fd, 1) == 0);
    server->wire = wire;
    server->wire_len = strlen(wire);
    assert(pthread_create(&server->thread, NULL, mock_main, server) == 0);
}

static cwist_redis_t *mock_connect(mock_server *server) {
    cwist_redis_t *redis = cwist_redis_connect("127.0.0.1", server->port);
    assert(redis);
    return redis;
}

static void mock_join(mock_server *server) {
    assert(pthread_join(server->thread, NULL) == 0);
}

static void test_malformed_replies(void) {
    static const char *const replies[] = {
        ":9223372036854775808\r\n",
        "$9223372036854775808\r\n",
        "*9223372036854775808\r\n",
        "+OK\n",
        "+bad\rline\r\n",
    };
    for (size_t i = 0; i < sizeof(replies) / sizeof(replies[0]); i++) {
        mock_server server;
        mock_start(&server, replies[i]);
        cwist_redis_t *redis = mock_connect(&server);
        char *out = NULL;
        cwist_error_t err = cwist_redis_get(redis, "key", &out);
        assert(err.error.err_i16 != 0 && out == NULL);
        cwist_redis_close(redis);
        mock_join(&server);
    }

    mock_server server;
    mock_start(&server, "+OK\r\n");
    cwist_redis_t *redis = mock_connect(&server);
    char *out = NULL;
    cwist_error_t err = cwist_redis_get(redis, "key", &out);
    assert(err.error.err_i16 == 0 && out && strcmp(out, "OK") == 0);
    cwist_free(out);
    cwist_redis_close(redis);
    mock_join(&server);
}

typedef struct {
    char messages[4][8];
    size_t count;
} subscription_capture;

static void capture_message(const char *channel, const char *message, void *arg) {
    subscription_capture *capture = arg;
    assert(channel && strcmp(channel, "x") == 0);
    assert(capture->count < 4);
    snprintf(capture->messages[capture->count], sizeof(capture->messages[0]), "%s", message);
    capture->count++;
}

static void test_pubsub_consumes_nested_extras(void) {
    static const char wire[] =
        "*1\r\n*3\r\n$9\r\nsubscribe\r\n$1\r\nx\r\n:1\r\n"
        "*4\r\n$7\r\nmessage\r\n$1\r\nx\r\n$3\r\none\r\n"
        "*3\r\n$7\r\nmessage\r\n$1\r\nx\r\n$4\r\nfake\r\n"
        "*3\r\n$7\r\nmessage\r\n$1\r\nx\r\n$3\r\ntwo\r\n";
    mock_server server;
    mock_start(&server, wire);
    cwist_redis_t *redis = mock_connect(&server);
    const char *channels[] = {"x", NULL};
    subscription_capture capture = {0};
    cwist_error_t err = cwist_redis_subscribe(redis, channels, capture_message, &capture);
    /* Mock closes the socket without cwist_redis_close(), so peer EOF is an error (#1931). */
    assert(err.error.err_i16 == -EIO);
    assert(capture.count == 2);
    assert(strcmp(capture.messages[0], "one") == 0);
    assert(strcmp(capture.messages[1], "two") == 0);
    cwist_redis_close(redis);
    mock_join(&server);
}

static const char k_two_messages[] =
    "*3\r\n$9\r\nsubscribe\r\n$1\r\nx\r\n:1\r\n"
    "*3\r\n$7\r\nmessage\r\n$1\r\nx\r\n$3\r\none\r\n"
    "*3\r\n$7\r\nmessage\r\n$1\r\nx\r\n$3\r\ntwo\r\n";

typedef struct {
    cwist_redis_t *redis;
    atomic_int seen;
} close_capture;

static void close_in_callback(const char *channel, const char *message, void *arg) {
    close_capture *capture = arg;
    (void)channel;
    (void)message;
    atomic_fetch_add(&capture->seen, 1);
    cwist_redis_close(capture->redis);
}

/* cwist_redis_close() from the subscribe callback ends the loop; the handle
 * is freed after the loop left it (ASan checks the order). */
static void test_subscribe_closed_from_callback(void) {
    mock_server server;
    mock_start_mode(&server, k_two_messages, 1);
    close_capture capture = {.redis = mock_connect(&server)};
    const char *channels[] = {"x", NULL};
    cwist_error_t err =
        cwist_redis_subscribe(capture.redis, channels, close_in_callback, &capture);
    assert(err.error.err_i16 == 0);
    assert(atomic_load(&capture.seen) == 1);
    mock_join(&server);
}

static void count_message(const char *channel, const char *message, void *arg) {
    close_capture *capture = arg;
    (void)channel;
    (void)message;
    atomic_fetch_add(&capture->seen, 1);
}

static void *subscribe_main(void *arg) {
    close_capture *capture = arg;
    const char *channels[] = {"x", NULL};
    cwist_error_t err = cwist_redis_subscribe(capture->redis, channels, count_message, capture);
    assert(err.error.err_i16 == 0);
    return NULL;
}

/* cwist_redis_close() from another thread stops a blocked subscribe and
 * frees the handle only after the loop left it. */
static void test_subscribe_closed_from_other_thread(void) {
    for (int round = 0; round < 20; round++) {
        mock_server server;
        mock_start_mode(&server, k_two_messages, 1);
        close_capture capture = {.redis = mock_connect(&server)};
        pthread_t subscriber;
        assert(pthread_create(&subscriber, NULL, subscribe_main, &capture) == 0);
        while (atomic_load(&capture.seen) < 2) usleep(200);
        cwist_redis_close(capture.redis);
        assert(pthread_join(subscriber, NULL) == 0);
        mock_join(&server);
    }
}

/* A command whose send fails must report an error.  The mock closes its end
 * after one reply, so later commands cannot be written (or get no reply). */
static void test_send_failure_is_an_error(void) {
    mock_server server;
    mock_start(&server, "+OK\r\n");
    cwist_redis_t *redis = mock_connect(&server);
    char *out = NULL;
    cwist_error_t err = cwist_redis_get(redis, "key", &out);
    assert(err.error.err_i16 == 0 && out);
    cwist_free(out);
    mock_join(&server);
    for (int i = 0; i < 4; i++) {
        out = NULL;
        err = cwist_redis_get(redis, "key", &out);
        assert(err.error.err_i16 != 0 && out == NULL);
        err = cwist_redis_set(redis, "key", "value");
        assert(err.error.err_i16 != 0);
    }
    cwist_redis_close(redis);
}

/* A '-' reply to a typed helper is a failure: the caller gets no reply to
 * inspect, so success would hide refused credentials or a refused write. */
static void test_typed_helpers_fail_on_error_reply(void) {
    static const char refused[] = "-WRONGPASS invalid username-password pair\r\n";
    static const char noauth[] = "-NOAUTH Authentication required.\r\n";
    mock_server server;
    cwist_redis_t *redis;
    cwist_error_t err;
    char *out = NULL;

    mock_start(&server, refused);
    redis = mock_connect(&server);
    err = cwist_redis_auth(redis, NULL, "wrong");
    assert(err.error.err_i16 == -EPROTO);
    cwist_redis_close(redis);
    mock_join(&server);

    mock_start(&server, refused);
    redis = mock_connect(&server);
    err = cwist_redis_auth(redis, "user", "wrong");
    assert(err.error.err_i16 == -EPROTO);
    cwist_redis_close(redis);
    mock_join(&server);

    mock_start(&server, "-ERR DB index is out of range\r\n");
    redis = mock_connect(&server);
    err = cwist_redis_select(redis, 999);
    assert(err.error.err_i16 == -EPROTO);
    cwist_redis_close(redis);
    mock_join(&server);

    mock_start(&server, noauth);
    redis = mock_connect(&server);
    err = cwist_redis_set(redis, "key", "value");
    assert(err.error.err_i16 == -EPROTO);
    cwist_redis_close(redis);
    mock_join(&server);

    mock_start(&server, noauth);
    redis = mock_connect(&server);
    err = cwist_redis_get(redis, "key", &out);
    assert(err.error.err_i16 == -EPROTO && out == NULL);
    cwist_redis_close(redis);
    mock_join(&server);

    /* The generic command keeps the legacy form. */
    mock_start(&server, noauth);
    redis = mock_connect(&server);
    const void *args[] = {"GET", "key"};
    size_t lens[] = {3, 3};
    err = cwist_redis_command_argv(redis, 2, args, lens, &out, NULL);
    assert(err.error.err_i16 == 0 && out == NULL);
    cwist_redis_close(redis);
    mock_join(&server);

    mock_start(&server, "+OK\r\n");
    redis = mock_connect(&server);
    err = cwist_redis_auth(redis, NULL, "right");
    assert(err.error.err_i16 == 0);
    cwist_redis_close(redis);
    mock_join(&server);
}

/* A mock that behaves like a server reading inline commands: it answers
 * only once a complete line has arrived, and keeps what it received. */
typedef struct {
    int listen_fd;
    uint16_t port;
    const char *wire;
    pthread_t thread;
    char request[256];
    size_t request_len;
} line_server;

static void *line_server_main(void *arg) {
    line_server *server = arg;
    int fd = accept(server->listen_fd, NULL, NULL);
    if (fd >= 0) {
        struct timeval tv = {.tv_sec = 1};
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        while (server->request_len < sizeof(server->request) - 1 &&
               !memchr(server->request, '\n', server->request_len)) {
            ssize_t n = recv(fd, server->request + server->request_len,
                             sizeof(server->request) - 1 - server->request_len, 0);
            if (n <= 0) break;
            server->request_len += (size_t)n;
        }
        if (memchr(server->request, '\n', server->request_len))
            (void)send_all(fd, server->wire, strlen(server->wire));
        close(fd);
    }
    close(server->listen_fd);
    return NULL;
}

static void line_server_start(line_server *server, const char *wire) {
    memset(server, 0, sizeof(*server));
    server->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(server->listen_fd >= 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(server->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t addr_len = sizeof(addr);
    assert(getsockname(server->listen_fd, (struct sockaddr *)&addr, &addr_len) == 0);
    server->port = ntohs(addr.sin_port);
    assert(listen(server->listen_fd, 1) == 0);
    server->wire = wire;
    assert(pthread_create(&server->thread, NULL, line_server_main, server) == 0);
}

/* cwist_redis_command() takes plain text such as "GET foo": the line
 * terminator is added, so the server sees a complete inline command. Text
 * that already ends in a newline (a RESP frame, or a terminated line) is
 * sent as written. */
static void test_command_plain_text_is_terminated(void) {
    static const struct {
        const char *cmd;
        const char *sent;
    } cases[] = {
        {"GET foo", "GET foo\r\n"},
        {"GET foo\r\n", "GET foo\r\n"},
        {"GET foo\n", "GET foo\n"},
        {"*2\r\n$3\r\nGET\r\n$3\r\nfoo\r\n", "*2\r\n$3\r\nGET\r\n$3\r\nfoo\r\n"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        line_server server;
        line_server_start(&server, "$3\r\nbar\r\n");
        cwist_redis_t *redis = cwist_redis_connect("127.0.0.1", server.port);
        assert(redis);
        char *out = NULL;
        cwist_error_t err = cwist_redis_command(redis, cases[i].cmd, &out);
        assert(err.error.err_i16 == 0 && out && strcmp(out, "bar") == 0);
        cwist_free(out);
        cwist_redis_close(redis);
        assert(pthread_join(server.thread, NULL) == 0);
        assert(server.request_len == strlen(cases[i].sent));
        assert(memcmp(server.request, cases[i].sent, server.request_len) == 0);
    }

    /* Nothing to send: an empty or blank command gets no reply from a
     * server, so it is refused instead of waiting for the timeout. */
    mock_server idle;
    mock_start(&idle, "+OK\r\n");
    cwist_redis_t *redis = mock_connect(&idle);
    char *out = (char *)1;
    cwist_error_t err = cwist_redis_command(redis, "", &out);
    assert(err.error.err_i16 == -EINVAL && out == NULL);
    out = (char *)1;
    err = cwist_redis_command(redis, " \t", &out);
    assert(err.error.err_i16 == -EINVAL && out == NULL);
    cwist_redis_close(redis);
    mock_join(&idle);
}

/* cwist_redis_command_argv_reply() fails on a '-' reply and still hands the
 * caller the tree, so the server's error text is not lost. */
static void test_argv_reply_keeps_error_text(void) {
    mock_server server;
    mock_start(&server, "-WRONGTYPE Operation against a key holding the wrong kind of value\r\n");
    cwist_redis_t *redis = mock_connect(&server);
    const void *args[] = {"LPUSH", "key", "v"};
    size_t lens[] = {5, 3, 1};
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err = cwist_redis_command_argv_reply(redis, 3, args, lens, &reply);
    assert(err.error.err_i16 == -EPROTO);
    assert(reply && reply->type == '-');
    assert(reply->str &&
           strcmp(reply->str, "WRONGTYPE Operation against a key holding the wrong kind of value") ==
               0);
    assert(reply->len == strlen(reply->str));
    cwist_redis_reply_free(reply);
    cwist_redis_close(redis);
    mock_join(&server);

    /* A transport failure or malformed reply leaves no tree. */
    mock_start(&server, "?garbage\r\n");
    redis = mock_connect(&server);
    reply = (cwist_redis_reply_t *)1;
    err = cwist_redis_command_argv_reply(redis, 3, args, lens, &reply);
    assert(err.error.err_i16 != 0 && reply == NULL);
    cwist_redis_close(redis);
    mock_join(&server);
}

#ifdef CWIST_TEST_WRAP
static void test_command_allocation_failure(void) {
    mock_server server;
    mock_start(&server, "+OK\r\n");
    cwist_redis_t *redis = mock_connect(&server);
    char *out = NULL;
    fail_append = 1;
    cwist_error_t err = cwist_redis_get(redis, "key", &out);
    fail_append = 0;
    assert(err.error.err_i16 != 0 && out == NULL);
    cwist_redis_close(redis);
    mock_join(&server);
}
#endif

typedef struct {
    cwist_redis_t *redis;
    atomic_int done;
} sub_confirm_args;

static void *sub_confirm_main(void *arg) {
    sub_confirm_args *a = arg;
    const char *channels[] = {"x", NULL};
    (void)cwist_redis_subscribe(a->redis, channels, count_message, NULL);
    atomic_store(&a->done, 1);
    return NULL;
}

static void test_subscribe_closed_during_confirm(void) {
    mock_server server;
    /* Server holds open without sending subscribe confirmation. */
    mock_start_mode(&server, "", 1);
    sub_confirm_args args = {.redis = mock_connect(&server), .done = 0};
    pthread_t th;
    assert(pthread_create(&th, NULL, sub_confirm_main, &args) == 0);
    struct timespec ts = {0, 20 * 1000 * 1000};
    nanosleep(&ts, NULL);
    cwist_redis_close(args.redis);
    assert(pthread_join(th, NULL) == 0);
    assert(atomic_load(&args.done) == 1);
    mock_join(&server);
}

static void test_resp_node_budget(void) {
    /* *2 where first child claims 1048576 elements: nodes becomes 1 + 2 = 3,
     * then child's count (1048576) exceeds remaining budget (1048576 - 3). */
    static const char wire[] = "*2\r\n*1048576\r\n";
    mock_server server;
    mock_start(&server, wire);
    cwist_redis_t *redis = mock_connect(&server);
    const void *const args[] = {"GET", "k"};
    size_t lens[] = {3, 1};
    cwist_redis_reply_t *reply = (cwist_redis_reply_t *)1;
    cwist_error_t err = cwist_redis_command_argv_reply(redis, 2, args, lens, &reply);
    assert(err.error.err_i16 != 0 && reply == NULL);
    cwist_redis_close(redis);
    mock_join(&server);

    /* #1931: 16 nested huge array headers followed by EOF must be rejected via
     * cumulative slot reservation without allocating 128 MiB of pointer arrays. */
    static const char nested_dos[] =
        "*1048575\r\n*1048574\r\n*1048573\r\n*1048572\r\n"
        "*1048571\r\n*1048570\r\n*1048569\r\n*1048568\r\n"
        "*1048567\r\n*1048566\r\n*1048565\r\n*1048564\r\n"
        "*1048563\r\n*1048562\r\n*1048561\r\n*1048560\r\n";
    mock_start(&server, nested_dos);
    redis = mock_connect(&server);
    reply = (cwist_redis_reply_t *)1;
    err = cwist_redis_command_argv_reply(redis, 2, args, lens, &reply);
    assert(err.error.err_i16 != 0 && reply == NULL);
    cwist_redis_close(redis);
    mock_join(&server);
}

static void test_subscribe_error_reply_fails_immediately(void) {
    /* #1864: -NOAUTH / -ERR reply to SUBSCRIBE must immediately return an error
     * instead of silently entering the message loop or hanging for 30s on
     * multi-channel subscriptions. */
    static const char err_wire[] = "-NOAUTH Authentication required.\r\n";
    {
        mock_server server;
        mock_start_mode(&server, err_wire, 1);
        cwist_redis_t *redis = mock_connect(&server);
        const char *channels[] = {"x", NULL};
        subscription_capture capture = {0};
        cwist_error_t err = cwist_redis_subscribe(redis, channels, capture_message, &capture);
        assert(err.error.err_i16 == -EPROTO);
        assert(capture.count == 0);
        cwist_redis_close(redis);
        mock_join(&server);
    }
    {
        mock_server server;
        mock_start_mode(&server, err_wire, 1);
        cwist_redis_t *redis = mock_connect(&server);
        const char *channels[] = {"x", "y", "z", NULL};
        subscription_capture capture = {0};
        cwist_error_t err = cwist_redis_subscribe(redis, channels, capture_message, &capture);
        assert(err.error.err_i16 == -EPROTO);
        assert(capture.count == 0);
        cwist_redis_close(redis);
        mock_join(&server);
    }
}

typedef struct {
    int listen_fd;
    uint16_t port;
    pthread_t thread;
} delayed_sub_server;

static void *delayed_sub_main(void *arg) {
    delayed_sub_server *s = (delayed_sub_server *)arg;
    int fd = accept(s->listen_fd, NULL, NULL);
    if (fd >= 0) {
        char req[1024];
        (void)recv(fd, req, sizeof(req), 0);
        static const char confirm[] = "*3\r\n$9\r\nsubscribe\r\n$1\r\nx\r\n:1\r\n";
        (void)send_all(fd, confirm, sizeof(confirm) - 1);
        /* Stay idle well past client's 60ms SO_RCVTIMEO before publishing. */
        struct timespec ts = {0, 220 * 1000 * 1000L};
        nanosleep(&ts, NULL);
        static const char msg[] = "*3\r\n$7\r\nmessage\r\n$1\r\nx\r\n$5\r\nafter\r\n";
        (void)send_all(fd, msg, sizeof(msg) - 1);
        close(fd);
    }
    close(s->listen_fd);
    return NULL;
}

static void test_subscribe_idle_beyond_rcvtimeo(void) {
    /* #1864: idle Pub/Sub must NOT exit/poison when SO_RCVTIMEO elapses. */
    delayed_sub_server s;
    memset(&s, 0, sizeof(s));
    s.listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(s.listen_fd >= 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(s.listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t addr_len = sizeof(addr);
    assert(getsockname(s.listen_fd, (struct sockaddr *)&addr, &addr_len) == 0);
    s.port = ntohs(addr.sin_port);
    assert(listen(s.listen_fd, 1) == 0);
    assert(pthread_create(&s.thread, NULL, delayed_sub_main, &s) == 0);

    cwist_redis_t *redis = cwist_redis_connect("127.0.0.1", s.port);
    assert(redis != NULL);
    assert(cwist_redis_set_timeout_ms(redis, 60) == 0);
    const char *channels[] = {"x", NULL};
    subscription_capture capture = {0};
    cwist_error_t err = cwist_redis_subscribe(redis, channels, capture_message, &capture);
    /* Server closes socket after delivering the delayed message (#1931). */
    assert(err.error.err_i16 == -EIO);
    assert(capture.count == 1 && strcmp(capture.messages[0], "after") == 0);
    cwist_redis_close(redis);
    assert(pthread_join(s.thread, NULL) == 0);
}

typedef struct {
    int listen_fd;
    uint16_t port;
    pthread_t thread;
    atomic_int in_get;
} slow_get_server;

static void *slow_get_main(void *arg) {
    slow_get_server *s = (slow_get_server *)arg;
    int fd = accept(s->listen_fd, NULL, NULL);
    if (fd >= 0) {
        char req[1024];
        ssize_t n = recv(fd, req, sizeof(req), 0);
        if (n > 0) {
            atomic_store(&s->in_get, 1);
            struct timespec ts = {0, 25 * 1000 * 1000L};
            nanosleep(&ts, NULL);
            static const char ok[] = "$2\r\nok\r\n";
            (void)send_all(fd, ok, sizeof(ok) - 1);
        }
        close(fd);
    }
    close(s->listen_fd);
    return NULL;
}

typedef struct {
    cwist_redis_pool_t *pool;
} pool_get_arg;

static void *pool_get_worker(void *arg) {
    pool_get_arg *a = (pool_get_arg *)arg;
    char *val = NULL;
    (void)cwist_redis_pool_get(a->pool, "k", &val);
    cwist_free(val);
    return NULL;
}

static void test_pool_destroy_with_blocked_acquirer(void) {
    /* #1864: cwist_redis_pool_destroy() must wait for threads blocked in
     * redis_pool_acquire() via pool->waiters instead of freeing pool early. */
    for (int round = 0; round < 15; round++) {
        slow_get_server s;
        memset(&s, 0, sizeof(s));
        atomic_init(&s.in_get, 0);
        s.listen_fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(s.listen_fd >= 0);
        struct sockaddr_in addr = {.sin_family = AF_INET,
                                   .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        assert(bind(s.listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
        socklen_t addr_len = sizeof(addr);
        assert(getsockname(s.listen_fd, (struct sockaddr *)&addr, &addr_len) == 0);
        s.port = ntohs(addr.sin_port);
        assert(listen(s.listen_fd, 4) == 0);
        assert(pthread_create(&s.thread, NULL, slow_get_main, &s) == 0);

        cwist_redis_pool_t *pool = cwist_redis_pool_create("127.0.0.1", s.port, 1);
        assert(pool != NULL);

        pool_get_arg arg = {.pool = pool};
        pthread_t t_holder, t_waiter;
        assert(pthread_create(&t_holder, NULL, pool_get_worker, &arg) == 0);
        while (!atomic_load(&s.in_get)) {
            struct timespec ts = {0, 1000 * 1000L};
            nanosleep(&ts, NULL);
        }
        /* t_waiter blocks in redis_pool_acquire() because slot 0 is held by t_holder. */
        assert(pthread_create(&t_waiter, NULL, pool_get_worker, &arg) == 0);
        struct timespec ts = {0, 5 * 1000 * 1000L};
        nanosleep(&ts, NULL);

        cwist_redis_pool_destroy(pool);
        assert(pthread_join(t_holder, NULL) == 0);
        assert(pthread_join(t_waiter, NULL) == 0);
        assert(pthread_join(s.thread, NULL) == 0);
    }
}

/* Mock Redis server that handles multiple sequential connections and validates
 * AUTH + SELECT replay on both initial pool usage and reconnects. */
typedef struct {
    int listen_fd;
    uint16_t port;
    pthread_t thread;
    int expected_conns;
    int auth_count;
    int select_count;
    int get_count;
    bool reject_auth;
} auth_db_server;

static int recv_resp_cmd(int fd, char *buf, size_t cap) {
    size_t got = 0;
    struct timeval tv = {.tv_sec = 2};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    while (got + 1 < cap) {
        ssize_t n = recv(fd, buf + got, cap - 1 - got, 0);
        if (n <= 0) return -1;
        got += (size_t)n;
        buf[got] = '\0';
        /* All test commands are short 2-arg RESP arrays: count CRLFs (5 lines). */
        int crlf = 0;
        for (size_t i = 0; i + 1 < got; i++) {
            if (buf[i] == '\r' && buf[i + 1] == '\n') crlf++;
        }
        if (crlf >= 5) return (int)got;
    }
    return -1;
}

static void *auth_db_server_main(void *arg) {
    auth_db_server *s = (auth_db_server *)arg;
    for (int c = 0; c < s->expected_conns; c++) {
        int fd = accept(s->listen_fd, NULL, NULL);
        if (fd < 0) break;
        char cmd[512];
        /* Expect AUTH, then SELECT, then GET; close after GET to force reconnect on next call. */
        if (recv_resp_cmd(fd, cmd, sizeof(cmd)) > 0 && strstr(cmd, "AUTH") &&
            strstr(cmd, "s3cr3t")) {
            s->auth_count++;
            if (s->reject_auth) {
                static const char bad[] = "-WRONGPASS invalid\r\n";
                (void)send_all(fd, bad, sizeof(bad) - 1);
                close(fd);
                continue;
            }
            (void)send_all(fd, "+OK\r\n", 5);
        } else {
            close(fd);
            continue;
        }
        if (recv_resp_cmd(fd, cmd, sizeof(cmd)) > 0 && strstr(cmd, "SELECT") &&
            strstr(cmd, "\r\n2\r\n")) {
            s->select_count++;
            (void)send_all(fd, "+OK\r\n", 5);
        } else {
            close(fd);
            continue;
        }
        if (recv_resp_cmd(fd, cmd, sizeof(cmd)) > 0 && strstr(cmd, "GET")) {
            s->get_count++;
            static const char val[] = "$5\r\nhello\r\n";
            (void)send_all(fd, val, sizeof(val) - 1);
        }
        close(fd);
    }
    close(s->listen_fd);
    return NULL;
}

static void test_pool_auth_and_db_replay(void) {
    assert(cwist_redis_pool_set_auth(NULL, "pw").error.err_i16 == -EINVAL);
    assert(cwist_redis_pool_set_db(NULL, 0).error.err_i16 == -EINVAL);

    /* Connection 1 (initial) + Connection 2 (reconnected after server closes #1). */
    auth_db_server s;
    memset(&s, 0, sizeof(s));
    s.expected_conns = 2;
    s.listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(s.listen_fd >= 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(s.listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t addr_len = sizeof(addr);
    assert(getsockname(s.listen_fd, (struct sockaddr *)&addr, &addr_len) == 0);
    s.port = ntohs(addr.sin_port);
    assert(listen(s.listen_fd, 4) == 0);
    assert(pthread_create(&s.thread, NULL, auth_db_server_main, &s) == 0);

    cwist_redis_pool_t *pool = cwist_redis_pool_create("127.0.0.1", s.port, 1);
    assert(pool != NULL);
    assert(cwist_redis_pool_set_db(pool, -1).error.err_i16 == -EINVAL);
    assert(cwist_redis_pool_set_db(pool, 2).error.err_i16 == 0);
    assert(cwist_redis_pool_set_auth(pool, "s3cr3t").error.err_i16 == 0);

    /* Call 1: runs AUTH + SELECT + GET on initial pooled socket, then server closes it. */
    char *val = NULL;
    cwist_error_t err = cwist_redis_pool_get(pool, "k1", &val);
    assert(err.error.err_i16 == 0 && val && strcmp(val, "hello") == 0);
    cwist_free(val);

    /* Give the server a brief moment to close fd #1 so redis_conn_unclean() detects EOF. */
    struct timespec ts = {0, 20 * 1000 * 1000L};
    nanosleep(&ts, NULL);

    /* Call 2: triggers redis_reconnect(), automatically replaying AUTH + SELECT + GET. */
    const void *argv[2] = {"GET", "k2"};
    size_t lens[2] = {3, 2};
    cwist_redis_reply_t *reply = NULL;
    err = cwist_redis_pool_command_argv_reply_timeout(pool, 2, argv, lens, 2000, &reply);
    assert(err.error.err_i16 == 0 && reply && reply->type == '$' && reply->len == 5 &&
           memcmp(reply->str, "hello", 5) == 0);
    cwist_redis_reply_free(reply);

    /* Clearing password works cleanly and pool destroy cleanses password. */
    assert(cwist_redis_pool_set_auth(pool, NULL).error.err_i16 == 0);
    cwist_redis_pool_destroy(pool);
    assert(pthread_join(s.thread, NULL) == 0);
    assert(s.auth_count == 2 && s.select_count == 2 && s.get_count == 2);

    /* Rejected AUTH fails cleanly on timed pooled call. */
    memset(&s, 0, sizeof(s));
    s.expected_conns = 1;
    s.reject_auth = true;
    s.listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(s.listen_fd >= 0);
    addr.sin_port = 0;
    assert(bind(s.listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    addr_len = sizeof(addr);
    assert(getsockname(s.listen_fd, (struct sockaddr *)&addr, &addr_len) == 0);
    s.port = ntohs(addr.sin_port);
    assert(listen(s.listen_fd, 4) == 0);
    assert(pthread_create(&s.thread, NULL, auth_db_server_main, &s) == 0);

    pool = cwist_redis_pool_create("127.0.0.1", s.port, 1);
    assert(pool != NULL);
    assert(cwist_redis_pool_set_auth(pool, "s3cr3t").error.err_i16 == 0);
    reply = NULL;
    err = cwist_redis_pool_command_argv_reply_timeout(pool, 2, argv, lens, 2000, &reply);
    assert(err.error.err_i16 == -EPROTO && reply == NULL);
    cwist_redis_pool_destroy(pool);
    assert(pthread_join(s.thread, NULL) == 0);
    assert(s.auth_count == 1 && s.select_count == 0);
}

typedef struct {
    cwist_redis_t *redis;
    char channel[64];
    char payload[64];
    size_t payload_len;
    size_t count;
    bool close_on_msg;
} psub_bin_capture;

static void capture_bin_message(const char *channel, const char *payload, size_t payload_len,
                                void *user_data) {
    psub_bin_capture *cap = (psub_bin_capture *)user_data;
    snprintf(cap->channel, sizeof(cap->channel), "%s", channel);
    assert(payload_len <= sizeof(cap->payload));
    memcpy(cap->payload, payload, payload_len);
    cap->payload_len = payload_len;
    cap->count++;
    if (cap->close_on_msg) cwist_redis_close(cap->redis);
}

static void test_psubscribe_binary_safe(void) {
    const char *pats[] = {"events:*", "alerts:*"};
    assert(cwist_redis_psubscribe(NULL, pats, 2, capture_bin_message, NULL).error.err_i16 ==
           -EINVAL);

    /* Wire payload containing embedded NUL byte: "bin\0ok" (6 bytes). */
    static const char wire[] =
        "*3\r\n$10\r\npsubscribe\r\n$8\r\nevents:*\r\n:1\r\n"
        "*3\r\n$10\r\npsubscribe\r\n$8\r\nalerts:*\r\n:2\r\n"
        "*4\r\n$8\r\npmessage\r\n$8\r\nevents:*\r\n$11\r\nevents:user\r\n$6\r\nbin\0ok\r\n";

    mock_server server;
    memset(&server, 0, sizeof(server));
    server.hold_open = 1;
    server.listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(server.listen_fd >= 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(server.listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t addr_len = sizeof(addr);
    assert(getsockname(server.listen_fd, (struct sockaddr *)&addr, &addr_len) == 0);
    server.port = ntohs(addr.sin_port);
    assert(listen(server.listen_fd, 1) == 0);
    server.wire = wire;
    server.wire_len = sizeof(wire) - 1;
    assert(pthread_create(&server.thread, NULL, mock_main, &server) == 0);

    cwist_redis_t *redis = mock_connect(&server);
    assert(cwist_redis_psubscribe(redis, pats, 0, capture_bin_message, NULL).error.err_i16 ==
           -EINVAL);
    psub_bin_capture cap = {.redis = redis, .close_on_msg = true};
    cwist_error_t err = cwist_redis_psubscribe(redis, pats, 2, capture_bin_message, &cap);
    assert(err.error.err_i16 == 0);
    assert(cap.count == 1);
    assert(strcmp(cap.channel, "events:user") == 0);
    assert(cap.payload_len == 6);
    assert(memcmp(cap.payload, "bin\0ok", 6) == 0);
    mock_join(&server);

    /* -NOAUTH error reply to PSUBSCRIBE fails immediately. */
    mock_start_mode(&server, "-NOAUTH Authentication required.\r\n", 1);
    redis = mock_connect(&server);
    memset(&cap, 0, sizeof(cap));
    err = cwist_redis_psubscribe(redis, pats, 2, capture_bin_message, &cap);
    assert(err.error.err_i16 == -EPROTO && cap.count == 0);
    cwist_redis_close(redis);
    mock_join(&server);

    /* #1931: unexpected peer disconnect or corrupt frame during subscribe/psubscribe
     * must return a non-zero error instead of 0. */
    static const char psub_eof[] =
        "*3\r\n$10\r\npsubscribe\r\n$8\r\nevents:*\r\n:1\r\n";
    mock_start(&server, psub_eof);
    redis = mock_connect(&server);
    memset(&cap, 0, sizeof(cap));
    const char *one_pat[] = {"events:*"};
    err = cwist_redis_psubscribe(redis, one_pat, 1, capture_bin_message, &cap);
    assert(err.error.err_i16 == -EIO && cap.count == 0);
    cwist_redis_close(redis);
    mock_join(&server);

    static const char psub_corrupt[] =
        "*3\r\n$10\r\npsubscribe\r\n$8\r\nevents:*\r\n:1\r\n"
        "*4\r\n$8\r\npmessage\r\n$8\r\nevents:*\r\n$11\r\nevents:user\r\n$99\r\ntrunc";
    mock_start(&server, psub_corrupt);
    redis = mock_connect(&server);
    memset(&cap, 0, sizeof(cap));
    err = cwist_redis_psubscribe(redis, one_pat, 1, capture_bin_message, &cap);
    assert(err.error.err_i16 != 0 && cap.count == 0);
    cwist_redis_close(redis);
    mock_join(&server);

    static const char sub_corrupt[] =
        "*3\r\n$9\r\nsubscribe\r\n$1\r\nx\r\n:1\r\n"
        "*3\r\n$7\r\nmessage\r\n$1\r\nx\r\n$50\r\nshort";
    mock_start(&server, sub_corrupt);
    redis = mock_connect(&server);
    const char *sub_ch[] = {"x", NULL};
    subscription_capture sub_cap = {0};
    err = cwist_redis_subscribe(redis, sub_ch, capture_message, &sub_cap);
    assert(err.error.err_i16 != 0 && sub_cap.count == 0);
    cwist_redis_close(redis);
    mock_join(&server);
}

static void test_nats_new_api_validation(void) {
    /* Null / invalid parameter validation for newly added NATS APIs. */
    cwist_error_t err = cwist_nats_publish_bytes(NULL, "events.bin", "abc\0def", 7);
    assert(err.error.err_i16 == CWIST_ERROR_INVALID_PARAM);

    err = cwist_nats_flush(NULL, 100);
    assert(err.error.err_i16 == CWIST_ERROR_INVALID_PARAM);

    err = cwist_nats_flush(NULL, -1);
    assert(err.error.err_i16 == CWIST_ERROR_INVALID_PARAM);

    err = cwist_nats_unsubscribe(NULL);
    assert(err.error.err_i16 == CWIST_ERROR_INVALID_PARAM);
}

int main(void) {
#ifdef CWIST_TEST_WRAP
    test_command_allocation_failure();
#endif
    test_malformed_replies();
    test_pubsub_consumes_nested_extras();
    test_send_failure_is_an_error();
    test_typed_helpers_fail_on_error_reply();
    test_command_plain_text_is_terminated();
    test_argv_reply_keeps_error_text();
    test_subscribe_closed_from_callback();
    test_subscribe_closed_from_other_thread();
    test_subscribe_closed_during_confirm();
    test_subscribe_error_reply_fails_immediately();
    test_subscribe_idle_beyond_rcvtimeo();
    test_pool_destroy_with_blocked_acquirer();
    test_pool_auth_and_db_replay();
    test_psubscribe_binary_safe();
    test_nats_new_api_validation();
    test_resp_node_budget();
    puts("strict RESP and pub/sub framing: ok");
    return 0;
}
