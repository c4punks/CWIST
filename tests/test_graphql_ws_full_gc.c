/**
 * @file test_graphql_ws_full_gc.c
 * @brief Full-GC ownership handoff tests for graphql_ws.c (#1753).
 *
 * Full GC latches once per process, so this is a separate binary.
 * Covers cross-thread handoffs under cwist_full_gc(true):
 * 1. gql_ws_conn_t allocated in gql_ws_conn_create() is disowned from the
 *    attaching thread's pending-sweep list.
 * 2. gql_ws_flush_t allocated in gql_ws_post_flush() is disowned from a
 *    publishing worker thread and survives that thread's exit sweep until
 *    gql_ws_flush_cb() runs on the reactor.
 */
#include <cwist/core/mem/gc.h>
#include <cwist/net/graphql/graphql_ws.h>
#include <cwist/net/websocket/websocket.h>
#include <cwist/sys/io/reactor.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define TIMEOUT_MS 5000

/* No assert(): checks must remain active under -DNDEBUG. */
#define CHECK(expr)                                                         \
    do {                                                                    \
        if (!(expr)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
            abort();                                                        \
        }                                                                   \
    } while (0)

static cwist_graphql_event_source_t *counter_subscribe(const cJSON *args, const cJSON *variables,
                                                       void *ctx) {
    (void)args;
    (void)variables;
    (void)ctx;
    cwist_graphql_event_source_t *src = cwist_graphql_event_source_create();
    CHECK(src != NULL);
    CHECK(cwist_graphql_event_source_add_topic(src, "default"));
    return src;
}

static void append_masked_frame(uint8_t *frame, size_t *pos, uint8_t head0, const uint8_t *payload,
                                size_t len) {
    frame[(*pos)++] = head0;
    CHECK(len < 126);
    frame[(*pos)++] = (uint8_t)(0x80 | len);
    static const uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    memcpy(frame + *pos, mask, 4);
    *pos += 4;
    for (size_t i = 0; i < len; i++) frame[(*pos)++] = payload[i] ^ mask[i % 4];
}

static void write_masked(int fd, uint8_t head0, const uint8_t *payload, size_t len) {
    uint8_t frame[512];
    size_t pos = 0;
    append_masked_frame(frame, &pos, head0, payload, len);
    ssize_t off = 0;
    while ((size_t)off < pos) {
        ssize_t n = send(fd, frame + off, pos - (size_t)off, MSG_NOSIGNAL);
        CHECK(n > 0);
        off += n;
    }
}

static void write_text(int fd, const char *text) {
    write_masked(fd, 0x81, (const uint8_t *)text, strlen(text));
}

static void read_server_frame(int fd, uint8_t *opcode, uint8_t *payload, size_t *out_len,
                              size_t cap) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    CHECK(poll(&pfd, 1, TIMEOUT_MS) == 1);

    uint8_t head[2];
    CHECK(read(fd, head, 2) == 2);
    *opcode = head[0] & 0x0F;
    CHECK((head[0] & 0x80) != 0);
    uint64_t len = head[1] & 0x7F;
    CHECK((head[1] & 0x80) == 0);
    CHECK(len < 126 && len < cap);

    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, payload + got, (size_t)len - got);
        CHECK(n > 0);
        got += (size_t)n;
    }
    payload[len] = '\0';
    *out_len = (size_t)len;
}

static cJSON *read_json_message(int fd) {
    uint8_t opcode;
    uint8_t payload[4096];
    size_t len;
    read_server_frame(fd, &opcode, payload, &len, sizeof(payload));
    CHECK(opcode == CWIST_WS_FRAME_TEXT);
    cJSON *msg = cJSON_Parse((const char *)payload);
    CHECK(msg != NULL);
    return msg;
}

static void expect_eof(int fd) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    CHECK(poll(&pfd, 1, TIMEOUT_MS) == 1);
    uint8_t b;
    CHECK(read(fd, &b, 1) == 0);
}

static void *reactor_thread(void *arg) {
    cwist_reactor_run((cwist_reactor_t *)arg);
    return NULL;
}

static void stop_cb(void *ctx) {
    cwist_reactor_stop((cwist_reactor_t *)ctx);
}

static void *publish_and_exit(void *arg) {
    int value = *(int *)arg;
    CHECK(cwist_gc_scope_pending_count() == 0);
    cJSON *payload = cJSON_CreateObject();
    CHECK(payload != NULL);
    CHECK(cJSON_AddNumberToObject(payload, "value", value) != NULL);
    CHECK(cwist_graphql_publish("default", payload) == 1);
    cJSON_Delete(payload);
    /* gql_ws_flush_t was handed off to the reactor, so nothing may stay on
     * this thread's pending-sweep list when it exits. */
    CHECK(cwist_gc_scope_pending_count() == 0);
    return NULL;
}

static void close_and_drain(int client_fd) {
    uint8_t code[2] = {0x03, 0xE8};
    write_masked(client_fd, 0x88, code, 2);
    uint8_t opcode, payload[16];
    size_t len;
    read_server_frame(client_fd, &opcode, payload, &len, sizeof(payload));
    CHECK(opcode == CWIST_WS_FRAME_CLOSE);
    expect_eof(client_fd);
    close(client_fd);
}

static void expect_next_value(int client_fd, int expected) {
    cJSON *next = read_json_message(client_fd);
    cJSON *next_type = cJSON_GetObjectItemCaseSensitive(next, "type");
    CHECK(cJSON_IsString(next_type) && strcmp(next_type->valuestring, "next") == 0);
    cJSON *v = cJSON_GetObjectItemCaseSensitive(
        cJSON_GetObjectItemCaseSensitive(
            cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(next, "payload"),
                                             "data"),
            "counter"),
        "value");
    CHECK(cJSON_IsNumber(v) && v->valuedouble == (double)expected);
    cJSON_Delete(next);
}

static void wait_broker_empty(void) {
    bool purged = false;
    for (int i = 0; i < 200 && !purged; i++) {
        purged = cwist_graphql_publish("default", NULL) == 0;
        if (!purged) usleep(10000);
    }
    CHECK(purged);
}

/* 1. Attach disowns gql_ws_conn_t and handles cross-thread publish. */
static void test_attach_disowns_conn_and_publish(cwist_graphql_ws_t *gws) {
    cwist_reactor_t *reactor = cwist_reactor_create();
    CHECK(reactor != NULL);

    /* Prime the per-reactor ws_async_sweep_t once so the second attach measures
     * only the connection allocations on this thread. */
    int prime_sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, prime_sv) == 0);
    CHECK(cwist_graphql_ws_attach_ex(gws, prime_sv[0], reactor, NULL, 0, 0));

    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    size_t pending_before = cwist_gc_scope_pending_count();
    CHECK(cwist_graphql_ws_attach_ex(gws, sv[0], reactor, NULL, 0, 0));
    /* gql_ws_conn_t must be disowned (at most the underlying ws handle may
     * remain tracked on this thread). */
    size_t pending_after = cwist_gc_scope_pending_count();
    CHECK(pending_after <= pending_before + 1);

    pthread_t rt;
    CHECK(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    close_and_drain(prime_sv[1]);

    write_text(sv[1], "{\"type\":\"connection_init\"}");
    cJSON *ack = read_json_message(sv[1]);
    cJSON *ack_type = cJSON_GetObjectItemCaseSensitive(ack, "type");
    CHECK(cJSON_IsString(ack_type) && strcmp(ack_type->valuestring, "connection_ack") == 0);
    cJSON_Delete(ack);

    write_text(sv[1],
               "{\"id\":\"s1\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
               "counter }\"}}");
    /* Sync with the reactor by round-tripping a ping/pong after subscribe so
     * publication happens only after subscribe has been handled. */
    write_text(sv[1], "{\"type\":\"ping\"}");
    cJSON *pong = read_json_message(sv[1]);
    cJSON *pong_type = cJSON_GetObjectItemCaseSensitive(pong, "type");
    CHECK(cJSON_IsString(pong_type) && strcmp(pong_type->valuestring, "pong") == 0);
    cJSON_Delete(pong);

    int val = 7;
    pthread_t pub;
    CHECK(pthread_create(&pub, NULL, publish_and_exit, &val) == 0);
    CHECK(pthread_join(pub, NULL) == 0);

    expect_next_value(sv[1], 7);
    close_and_drain(sv[1]);
    wait_broker_empty();

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    CHECK(cwist_reactor_post(reactor, &stop_node));
    CHECK(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
    printf("1. attach disowns conn and cross-thread publish works: ok\n");
}

/* 2. Publish from an exiting thread before the reactor runs flush_cb. */
static void test_publish_survives_publisher_exit_before_reactor(cwist_graphql_ws_t *gws) {
    cwist_reactor_t *reactor = cwist_reactor_create();
    CHECK(reactor != NULL);

    uint8_t initial[512];
    size_t initial_len = 0;
    static const char init_msg[] = "{\"type\":\"connection_init\"}";
    static const char sub_msg[] =
        "{\"id\":\"fgc2\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
        "counter }\"}}";
    append_masked_frame(initial, &initial_len, 0x81, (const uint8_t *)init_msg,
                        sizeof(init_msg) - 1);
    append_masked_frame(initial, &initial_len, 0x81, (const uint8_t *)sub_msg,
                        sizeof(sub_msg) - 1);

    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(cwist_graphql_ws_attach_ex(gws, sv[0], reactor, initial, initial_len, 0));

    int val = 42;
    pthread_t publisher;
    CHECK(pthread_create(&publisher, NULL, publish_and_exit, &val) == 0);
    CHECK(pthread_join(publisher, NULL) == 0);

    pthread_t rt;
    CHECK(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    cJSON *ack = read_json_message(sv[1]);
    cJSON *ack_type = cJSON_GetObjectItemCaseSensitive(ack, "type");
    CHECK(cJSON_IsString(ack_type) && strcmp(ack_type->valuestring, "connection_ack") == 0);
    cJSON_Delete(ack);

    expect_next_value(sv[1], 42);
    close_and_drain(sv[1]);
    wait_broker_empty();

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    CHECK(cwist_reactor_post(reactor, &stop_node));
    CHECK(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
    printf("2. publish flush survives publisher thread exit: ok\n");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    cwist_full_gc(true);

    cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
    CHECK(schema != NULL);
    cwist_graphql_ws_t *gws = cwist_graphql_ws_create(schema);
    CHECK(gws != NULL);
    CHECK(cwist_graphql_ws_add_subscription(gws, "counter", counter_subscribe, NULL));

    test_attach_disowns_conn_and_publish(gws);
    test_publish_survives_publisher_exit_before_reactor(gws);

    cwist_graphql_ws_destroy(gws);
    cwist_graphql_schema_destroy(schema);
    printf("test_graphql_ws_full_gc: ok\n");
    return 0;
}
