/* Experimental graphql-ws subscriptions (v3.7 Phase 4): drives the
 * graphql-transport-ws protocol over the non-blocking WebSocket transport
 * through socketpairs on a reactor thread, acting as a masked RFC 6455 client
 * from the main thread.  Covers the connection lifecycle (init/ack, ping/pong,
 * close codes 4400/4401/4408/4409/4429), the topic broker (publish -> next fan-out,
 * topic filtering, unsubscribe), operation-level errors, and teardown leaks
 * (ASan/LSAN gate).
 */
#include <cwist/net/graphql/graphql_ws.h>
#include <cwist/core/mem/gc.h>
#include <cwist/sys/app/app.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/wait.h>

#ifdef CWIST_TEST_WRAP
static _Atomic int fail_header;
cwist_error_t __real_cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                           const char *value);
cwist_error_t __wrap_cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                           const char *value) {
    if (atomic_load(&fail_header) && strcmp(key, "Sec-WebSocket-Protocol") == 0 &&
        strcmp(value, "graphql-transport-ws") == 0)
        return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_http_header_add(head, key, value);
}
#endif

#ifdef CWIST_TEST_WRAP
static _Atomic int fail_add;
cJSON_bool __real_cJSON_AddItemToObject(cJSON *object, const char *string, cJSON *item);
cJSON_bool __wrap_cJSON_AddItemToObject(cJSON *object, const char *string, cJSON *item) {
    if (atomic_load(&fail_add)) return 0;
    return __real_cJSON_AddItemToObject(object, string, item);
}
static _Atomic int fail_string;
cJSON *__real_cJSON_AddStringToObject(cJSON *object, const char *string, const char *value);
cJSON *__wrap_cJSON_AddStringToObject(cJSON *object, const char *string, const char *value) {
    if (atomic_load(&fail_string)) return NULL;
    return __real_cJSON_AddStringToObject(object, string, value);
}
#endif

#include <cwist/net/websocket/websocket.h>
#include <cwist/sys/io/reactor.h>

#define TIMEOUT_MS 5000
#define CLOSE_BAD_REQUEST 4400
#define CLOSE_UNAUTHORIZED 4401
#define CLOSE_DUPLICATE_ID 4409
#define CLOSE_TOO_MANY_INIT 4429
#define CLOSE_INIT_TIMEOUT 4408

static cwist_graphql_schema_t *g_schema;
static cwist_graphql_ws_t *g_gws;

/* Subscription resolver: subscribes to the `topic` argument (default
 * "default"); topic "reject" exercises the resolver-rejection path. */
static cwist_graphql_event_source_t *counter_subscribe(const cJSON *args, const cJSON *variables,
                                                       void *ctx) {
    (void)variables;
    (void)ctx;
    const char *topic = "default";
    if (args) {
        cJSON *t = cJSON_GetObjectItemCaseSensitive(args, "topic");
        if (cJSON_IsString(t) && t->valuestring) topic = t->valuestring;
    }
    if (strcmp(topic, "reject") == 0) return NULL;
    cwist_graphql_event_source_t *src = cwist_graphql_event_source_create();
    if (!src) return NULL;
    if (!cwist_graphql_event_source_add_topic(src, topic)) {
        cwist_graphql_event_source_destroy(src);
        return NULL;
    }
    return src;
}

/* ---- masked RFC 6455 client helpers (main thread) ---- */

static void append_masked_frame(uint8_t *frame, size_t *pos, uint8_t head0, const uint8_t *payload,
                                size_t len) {
    frame[(*pos)++] = head0;
    if (len < 126) {
        frame[(*pos)++] = (uint8_t)(0x80 | len);
    } else {
        assert(len < 65536);
        frame[(*pos)++] = 0x80 | 126;
        frame[(*pos)++] = (uint8_t)(len >> 8);
        frame[(*pos)++] = (uint8_t)len;
    }
    static const uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    memcpy(frame + *pos, mask, 4);
    *pos += 4;
    for (size_t i = 0; i < len; i++) frame[(*pos)++] = payload[i] ^ mask[i % 4];
}

static void write_masked(int fd, uint8_t head0, const uint8_t *payload, size_t len) {
    uint8_t frame[1024];
    size_t pos = 0;
    frame[pos++] = head0;
    if (len < 126) {
        frame[pos++] = (uint8_t)(0x80 | len);
    } else {
        assert(len < 65536);
        frame[pos++] = (uint8_t)(0x80 | 126);
        frame[pos++] = (uint8_t)(len >> 8);
        frame[pos++] = (uint8_t)len;
    }
    uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    memcpy(frame + pos, mask, 4);
    pos += 4;
    for (size_t i = 0; i < len; i++) frame[pos++] = payload[i] ^ mask[i % 4];
    /* MSG_NOSIGNAL: a frame can race a server-side close; SIGPIPE must not
     * kill the test process. */
    ssize_t off = 0;
    while ((size_t)off < pos) {
        ssize_t n = send(fd, frame + off, pos - (size_t)off, MSG_NOSIGNAL);
        assert(n > 0);
        off += n;
    }
}

static void write_text(int fd, const char *text) {
    write_masked(fd, 0x81, (const uint8_t *)text, strlen(text));
}

/* Read one server frame (never masked) with a poll timeout. */
static void read_server_frame(int fd, uint8_t *opcode, uint8_t *payload, size_t *out_len,
                              size_t cap) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);

    uint8_t head[2];
    assert(read(fd, head, 2) == 2);
    *opcode = head[0] & 0x0F;
    assert((head[0] & 0x80) != 0);
    uint64_t len = head[1] & 0x7F;
    assert((head[1] & 0x80) == 0);
    if (len == 126) {
        uint8_t ext[2];
        assert(read(fd, ext, 2) == 2);
        len = ((uint64_t)ext[0] << 8) | ext[1];
    } else if (len == 127) {
        uint8_t ext[8];
        assert(read(fd, ext, 8) == 8);
        len = 0;
        for (size_t i = 0; i < 8; i++) len = (len << 8) | ext[i];
    }
    assert(len < cap);
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, payload + got, (size_t)len - got);
        assert(n > 0);
        got += (size_t)n;
    }
    payload[len] = '\0';
    *out_len = (size_t)len;
}

/* Read one JSON text message and return its parsed form (caller deletes). */
static cJSON *read_json_message(int fd) {
    uint8_t opcode;
    static uint8_t payload[2 * 1024 * 1024];
    size_t len;
    read_server_frame(fd, &opcode, payload, &len, sizeof(payload));
    assert(opcode == CWIST_WS_FRAME_TEXT);
    cJSON *msg = cJSON_Parse((const char *)payload);
    assert(msg);
    return msg;
}

static void expect_close_code(int fd, uint16_t code) {
    uint8_t opcode;
    uint8_t payload[16];
    size_t len;
    read_server_frame(fd, &opcode, payload, &len, sizeof(payload));
    assert(opcode == CWIST_WS_FRAME_CLOSE);
    assert(len == 2);
    uint16_t got = (uint16_t)((payload[0] << 8) | payload[1]);
    assert(got == code);
}

/* The server must send nothing within `ms` milliseconds. */
static void expect_silence(int fd, int ms) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    assert(poll(&pfd, 1, ms) == 0);
}

static void expect_eof(int fd) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
    uint8_t b;
    assert(read(fd, &b, 1) == 0);
}

static void expect_eof_after_drain(int fd) {
    for (int i = 0; i < 20; i++) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
        uint8_t buf[256];
        ssize_t n = read(fd, buf, sizeof(buf));
        assert(n >= 0);
        if (n == 0) return;
    }
    assert(false);
}

static void *reactor_thread(void *arg) {
    cwist_reactor_run((cwist_reactor_t *)arg);
    return NULL;
}

static void stop_cb(void *ctx) {
    cwist_reactor_stop((cwist_reactor_t *)ctx);
}

static int attach_conn(cwist_reactor_t *reactor) {
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    assert(cwist_graphql_ws_attach(g_gws, fds[0], reactor, NULL, 0));
    return fds[1];
}

/* Publish `value` to `topic` and expect one `next` on `fd`. */
static void publish_and_expect_next(int fd, const char *topic, const char *op_id, int value) {
    cJSON *payload = cJSON_CreateObject();
    assert(payload);
    cJSON_AddNumberToObject(payload, "value", value);
    assert(cwist_graphql_publish(topic, payload) == 1);
    cJSON_Delete(payload);

    cJSON *msg = read_json_message(fd);
    cJSON *type = cJSON_GetObjectItemCaseSensitive(msg, "type");
    assert(cJSON_IsString(type) && strcmp(type->valuestring, "next") == 0);
    cJSON *id = cJSON_GetObjectItemCaseSensitive(msg, "id");
    assert(cJSON_IsString(id) && strcmp(id->valuestring, op_id) == 0);
    cJSON *data =
        cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(msg, "payload"), "data");
    assert(cJSON_IsObject(data));
    cJSON *counter = cJSON_GetObjectItemCaseSensitive(data, "counter");
    assert(cJSON_IsObject(counter));
    cJSON *v = cJSON_GetObjectItemCaseSensitive(counter, "value");
    assert(cJSON_IsNumber(v) && v->valuedouble == (double)value);
    cJSON_Delete(msg);
}

static cwist_http_request *new_upgrade_request(bool offered) {
    cwist_http_request *req = cwist_http_request_create();
    assert(req);
    cwist_http_header_add(&req->headers, "Connection", "keep-alive, Upgrade");
    cwist_http_header_add(&req->headers, "Upgrade", "websocket");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Version", "13");
    if (offered)
        cwist_http_header_add(&req->headers, "Sec-WebSocket-Protocol",
                              "chat, graphql-transport-ws");
    return req;
}

static void test_upgrade_negotiation(void) {
    cwist_http_request *direct_req = new_upgrade_request(true);
    cwist_http_response *direct_res = cwist_http_response_create();
    assert(direct_res);
    assert(cwist_graphql_ws_upgrade_response(direct_req, direct_res));
    assert(strcmp(cwist_http_header_get(direct_res->headers, "Sec-WebSocket-Protocol"),
                  "graphql-transport-ws") == 0);
    cwist_http_response_destroy(direct_res);
    cwist_http_request_destroy(direct_req);

#ifdef CWIST_TEST_WRAP
    direct_req = new_upgrade_request(true);
    direct_res = cwist_http_response_create();
    atomic_store(&fail_header, 1);
    bool metadata_failed = cwist_graphql_ws_upgrade_response(direct_req, direct_res);
    atomic_store(&fail_header, 0);
    assert(!metadata_failed);
    assert(direct_res->status_code == CWIST_HTTP_INTERNAL_ERROR);
    cwist_http_response_destroy(direct_res);
    cwist_http_request_destroy(direct_req);
#endif

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    cwist_http_request *req = new_upgrade_request(true);
    assert(cwist_graphql_ws_upgrade(req, sv[0]));
    char response[4096];
    ssize_t len = read(sv[1], response, sizeof(response) - 1);
    assert(len > 0);
    response[len] = '\0';
    assert(strstr(response, "101 Switching Protocols"));
    assert(strstr(response, "Sec-WebSocket-Protocol: graphql-transport-ws"));
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    req = new_upgrade_request(false);
    assert(!cwist_graphql_ws_upgrade(req, sv[0]));
    len = read(sv[1], response, sizeof(response) - 1);
    assert(len > 0);
    response[len] = '\0';
    assert(strstr(response, "400 Bad Request"));
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);

    /* Origin (follow-up to #1573): graphql-ws applies the WebSocket
     * default, so a page on another origin gets 403, while a same-origin
     * page and a client without Origin are accepted. */
    static const struct {
        const char *origin;
        int status;
    } cases[] = {{"https://evil.example", 403},
                 {"http://api.example", 101},
                 {"https://api.example", 403}, /* plain request: scheme differs */
                 {NULL, 101}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        req = new_upgrade_request(true);
        cwist_http_header_add(&req->headers, "Host", "api.example");
        if (cases[i].origin) cwist_http_header_add(&req->headers, "Origin", cases[i].origin);
        cwist_http_response *res = cwist_http_response_create();
        bool ok = cwist_graphql_ws_upgrade_response(req, res);
        assert(ok == (cases[i].status == 101));
        assert((int)res->status_code == cases[i].status);
        cwist_http_response_destroy(res);
        cwist_http_request_destroy(req);
    }
    /* The endpoint's own list: exact entries, and "*" for any Origin. */
    static const char *const listed[] = {"https://app.example"};
    static const char *const any[] = {"*"};
    req = new_upgrade_request(true);
    cwist_http_header_add(&req->headers, "Host", "api.example");
    cwist_http_header_add(&req->headers, "Origin", "https://app.example");
    direct_res = cwist_http_response_create();
    assert(cwist_graphql_ws_upgrade_response_ex(req, direct_res, listed, 1));
    cwist_http_response_destroy(direct_res);
    direct_res = cwist_http_response_create();
    assert(!cwist_graphql_ws_upgrade_response_ex(req, direct_res, NULL, 0));
    assert(direct_res->status_code == CWIST_HTTP_FORBIDDEN);
    cwist_http_response_destroy(direct_res);
    cwist_http_request_destroy(req);

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    req = new_upgrade_request(true);
    cwist_http_header_add(&req->headers, "Origin", "https://evil.example");
    assert(!cwist_graphql_ws_upgrade_ex(req, sv[0], listed, 1));
    len = read(sv[1], response, sizeof(response) - 1);
    assert(len > 0);
    response[len] = '\0';
    assert(strstr(response, "403 Forbidden"));
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    req = new_upgrade_request(true);
    cwist_http_header_add(&req->headers, "Origin", "https://evil.example");
    assert(cwist_graphql_ws_upgrade_ex(req, sv[0], any, 1));
    len = read(sv[1], response, sizeof(response) - 1);
    assert(len > 0);
    response[len] = '\0';
    assert(strstr(response, "101 Switching Protocols"));
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);
}

static void test_init_timeout(void) {
    cwist_graphql_ws_t *gws = cwist_graphql_ws_create(g_schema);
    assert(gws);
    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    assert(cwist_graphql_ws_attach_ex(gws, sv[0], reactor, NULL, 0, 20));
    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);
    expect_close_code(sv[1], CLOSE_INIT_TIMEOUT);
    /* The server ends the connection once its Close is written (#1586), so
     * the client's answering Close may find the socket gone already. */
    static const uint8_t close_frame[8] = {0x88, 0x82, 0x12, 0x34, 0x56, 0x78,
                                           0x11 ^ 0x12, 0x38 ^ 0x34};
    (void)send(sv[1], close_frame, sizeof(close_frame), MSG_NOSIGNAL);
    expect_eof_after_drain(sv[1]);
    close(sv[1]);
    cwist_reactor_post_t stop = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);
    cwist_graphql_ws_destroy(gws);
}

static void test_subscription_argument_validation(void) {
    char field[32];
    cJSON *args = (cJSON *)1;
    assert(!cwist_graphql_parse_subscription("subscription { counter(bad: ?) }", NULL, field,
                                             sizeof(field), &args));
    assert(args == NULL);
    args = (cJSON *)1;
    assert(!cwist_graphql_parse_subscription("subscription { counter(limit: 1) garbage }", NULL,
                                             field, sizeof(field), &args));
    assert(args == NULL);
    assert(cwist_graphql_parse_subscription("subscription { counter(limit: 1) }", NULL, field,
                                            sizeof(field), &args));
    assert(strcmp(field, "counter") == 0);
    cJSON *limit = cJSON_GetObjectItemCaseSensitive(args, "limit");
    assert(cJSON_IsNumber(limit) && limit->valueint == 1);
    cJSON_Delete(args);

    args = (cJSON *)1;
    assert(!cwist_graphql_parse_subscription(
        "subscription { counter(topic: \"prefix\\u0000suffix\") }", NULL, field, sizeof(field),
        &args));
    assert(args == NULL);

    /* Valid nested selection set passes. */
    assert(cwist_graphql_parse_subscription("subscription { counter { id meta { seq } } }", NULL,
                                            field, sizeof(field), &args));
    assert(strcmp(field, "counter") == 0 && args == NULL);

    /* Empty selection set and malformed syntax rejected. */
    assert(!cwist_graphql_parse_subscription("subscription { counter {} }", NULL, field,
                                             sizeof(field), &args));
    assert(!cwist_graphql_parse_subscription("subscription { counter { 123 } }", NULL, field,
                                             sizeof(field), &args));

    /* Excessive nesting depth rejected. */
    char deep[256];
    size_t dpos = (size_t)snprintf(deep, sizeof(deep), "subscription { counter ");
    for (int i = 0; i < 20; i++) dpos += (size_t)snprintf(deep + dpos, sizeof(deep) - dpos, "{ a ");
    for (int i = 0; i < 20; i++) dpos += (size_t)snprintf(deep + dpos, sizeof(deep) - dpos, "} ");
    snprintf(deep + dpos, sizeof(deep) - dpos, "}");
    assert(!cwist_graphql_parse_subscription(deep, NULL, field, sizeof(field), &args));
}

/* Regression for #1869 (array field counting + dup_budget on parent_item) and #1858 (schema GC disown). */
static cJSON *items_120_resolver(const cJSON *args, const cJSON *variables, void *ctx) {
    (void)args;
    (void)variables;
    (void)ctx;
    cJSON *arr = cJSON_CreateArray();
    assert(arr);
    for (int i = 0; i < 120; i++) {
        cJSON *obj = cJSON_CreateObject();
        assert(obj);
        cJSON_AddNumberToObject(obj, "id", i);
        cJSON_AddStringToObject(obj, "name", "item");
        cJSON_AddStringToObject(obj, "role", "user");
        cJSON_AddStringToObject(obj, "secret", "should-not-appear");
        cJSON_AddItemToArray(arr, obj);
    }
    return arr;
}

static cJSON *blob_resolver(const cJSON *args, const cJSON *variables, void *ctx) {
    (void)args;
    (void)variables;
    (void)ctx;
    cJSON *obj = cJSON_CreateObject();
    cJSON *big = cJSON_CreateArray();
    assert(obj && big);
    for (int i = 0; i < 200; i++) cJSON_AddItemToArray(big, cJSON_CreateNumber(i));
    cJSON_AddItemToObject(obj, "big", big);
    return obj;
}

static void test_graphql_array_limit_and_dup_budget(void) {
    cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
    assert(schema);
    assert(cwist_graphql_add_query(schema, "items", items_120_resolver, NULL));
    assert(cwist_graphql_add_query(schema, "blob", blob_resolver, NULL));

    /* 120 items x 3 selected fields = 360 output leaves > 256, but only 4 AST fields. */
    cwist_sstring *out = NULL;
    cwist_error_t err =
        cwist_graphql_execute(schema, "{\"query\":\"{ items { id name role } }\"}", &out);
    assert(cwist_error_is_ok(&err) && out && out->data);
    cJSON *resp = cJSON_Parse(out->data);
    assert(resp);
    assert(cJSON_GetObjectItemCaseSensitive(resp, "errors") == NULL);
    cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
    cJSON *items = cJSON_GetObjectItemCaseSensitive(data, "items");
    assert(cJSON_IsArray(items) && cJSON_GetArraySize(items) == 120);
    cJSON *first = cJSON_GetArrayItem(items, 0);
    assert(cJSON_GetObjectItemCaseSensitive(first, "secret") == NULL);
    assert(cJSON_GetObjectItemCaseSensitive(first, "id")->valueint == 0);
    cJSON_Delete(resp);
    cwist_sstring_destroy(out);

    /* Aliasing a 201-node sub-object 60 times (12,060 nodes > 8192) must hit dup_budget. */
    char qbuf[2048];
    size_t qpos = (size_t)snprintf(qbuf, sizeof(qbuf), "{\"query\":\"{ blob { ");
    for (int i = 0; i < 60; i++)
        qpos += (size_t)snprintf(qbuf + qpos, sizeof(qbuf) - qpos, "b%d: big ", i);
    snprintf(qbuf + qpos, sizeof(qbuf) - qpos, "} }\"}");
    out = NULL;
    err = cwist_graphql_execute(schema, qbuf, &out);
    assert(cwist_error_is_ok(&err) && out && out->data);
    resp = cJSON_Parse(out->data);
    assert(resp);
    cJSON *errors = cJSON_GetObjectItemCaseSensitive(resp, "errors");
    assert(cJSON_IsArray(errors) && cJSON_GetArraySize(errors) > 0);
    cJSON_Delete(resp);
    cwist_sstring_destroy(out);

    cwist_graphql_schema_destroy(schema);
    printf("GraphQL array field count & parent_item dup_budget (#1869): ok\n");
}

static void test_graphql_schema_full_gc_disown(void) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        cwist_full_gc(true);
        size_t before = cwist_gc_scope_pending_count();
        cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
        assert(schema);
        assert(cwist_graphql_add_query(schema, "items", items_120_resolver, NULL));
        assert(cwist_graphql_add_mutation(schema, "mutateItems", items_120_resolver, NULL));
        assert(cwist_gc_scope_pending_count() == before);
        cwist_gc_scope_flush();
        /* Schema and fields must survive GC flush and execute cleanly. */
        cwist_sstring *out = NULL;
        cwist_error_t err =
            cwist_graphql_execute(schema, "{\"query\":\"{ items { id } }\"}", &out);
        assert(cwist_error_is_ok(&err) && out && out->data);
        cwist_sstring_destroy(out);
        cwist_graphql_schema_destroy(schema);
        _exit(0);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    printf("GraphQL schema/field full-GC disown (#1858): ok\n");
}

/* cwist_app_graphql_ws(): arguments and endpoint ownership. The route holds
 * its own reference, so the caller may drop its own at once, and replacing
 * the route or destroying the app releases the route's (the sanitizer runs
 * check that nothing is freed early or leaked). The protocol over a real
 * socket is covered by tests/test_websocket_app_modes.c. */
static void test_app_route_registration(void) {
    cwist_app *app = cwist_app_create();
    assert(app);
    cwist_graphql_ws_t *first = cwist_graphql_ws_create(g_schema);
    cwist_graphql_ws_t *second = cwist_graphql_ws_create(g_schema);
    assert(first && second);
    assert(cwist_graphql_ws_add_subscription(first, "counter", counter_subscribe, NULL));
    assert(cwist_graphql_ws_add_subscription(second, "counter", counter_subscribe, NULL));

    assert(cwist_app_graphql_ws(NULL, "/graphql", first).error.err_i16 == -1);
    assert(cwist_app_graphql_ws(app, NULL, first).error.err_i16 == -1);
    assert(cwist_app_graphql_ws(app, "/graphql", NULL).error.err_i16 == -1);

    assert(cwist_app_graphql_ws(app, "/graphql", first).error.err_i16 == 0);
    /* The caller's reference is no longer needed: the route keeps it. */
    cwist_graphql_ws_destroy(first);
    assert(cwist_graphql_ws_add_subscription(first, "other", counter_subscribe, NULL));
    /* The same endpoint again on the same path, then on a second path. */
    assert(cwist_app_graphql_ws(app, "/graphql", first).error.err_i16 == 0);
    assert(cwist_app_graphql_ws(app, "/graphql2", first).error.err_i16 == 0);
    /* Replacing the first route leaves the endpoint to the second path. */
    assert(cwist_app_graphql_ws(app, "/graphql", second).error.err_i16 == 0);
    assert(cwist_graphql_ws_add_subscription(first, "third", counter_subscribe, NULL));
    /* The route options of a WebSocket route apply to it. */
    assert(cwist_app_ws_set_deflate(app, "/graphql", false));

    cwist_app_destroy(app);
    /* The app is gone; the caller's own reference still holds this one. */
    assert(cwist_graphql_ws_add_subscription(second, "late", counter_subscribe, NULL));
    cwist_graphql_ws_destroy(second);
    printf("app route registration and endpoint ownership: ok\n");
}

static bool require_token_auth(const cJSON *connection_params, void *user_data) {
    const char *expected = (const char *)user_data;
    if (!connection_params || !cJSON_IsObject(connection_params)) return false;
    const cJSON *tok = cJSON_GetObjectItemCaseSensitive(connection_params, "token");
    return tok && cJSON_IsString(tok) && tok->valuestring && strcmp(tok->valuestring, expected) == 0;
}

static void test_ws_auth_callback(void) {
    cwist_graphql_ws_set_auth_cb(NULL, require_token_auth, (void *)"s3cr3t");

    cwist_graphql_ws_t *auth_ws = cwist_graphql_ws_create(g_schema);
    assert(auth_ws);
    assert(cwist_graphql_ws_add_subscription(auth_ws, "counter", counter_subscribe, NULL));
    cwist_graphql_ws_set_auth_cb(auth_ws, require_token_auth, (void *)"s3cr3t");

    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);
    int sv_missing[2], sv_bad[2], sv_ok[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv_missing) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv_bad) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv_ok) == 0);
    assert(cwist_graphql_ws_attach(auth_ws, sv_missing[0], reactor, NULL, 0));
    assert(cwist_graphql_ws_attach(auth_ws, sv_bad[0], reactor, NULL, 0));
    assert(cwist_graphql_ws_attach(auth_ws, sv_ok[0], reactor, NULL, 0));

    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    /* Missing payload -> rejected with 4401. */
    write_text(sv_missing[1], "{\"type\":\"connection_init\"}");
    expect_close_code(sv_missing[1], 4401);
    expect_eof(sv_missing[1]);
    close(sv_missing[1]);

    /* Wrong token -> rejected with 4401. */
    write_text(sv_bad[1], "{\"type\":\"connection_init\",\"payload\":{\"token\":\"wrong\"}}");
    expect_close_code(sv_bad[1], 4401);
    expect_eof(sv_bad[1]);
    close(sv_bad[1]);

    /* Valid token -> accepted with connection_ack and subscription works. */
    write_text(sv_ok[1], "{\"type\":\"connection_init\",\"payload\":{\"token\":\"s3cr3t\"}}");
    {
        cJSON *ack = read_json_message(sv_ok[1]);
        cJSON *type = cJSON_GetObjectItemCaseSensitive(ack, "type");
        assert(cJSON_IsString(type) && strcmp(type->valuestring, "connection_ack") == 0);
        cJSON_Delete(ack);
    }
    write_text(sv_ok[1],
               "{\"id\":\"auth1\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
               "counter(topic: \\\"auth_t\\\") }\"}}");
    expect_silence(sv_ok[1], 150);
    publish_and_expect_next(sv_ok[1], "auth_t", "auth1", 7);

    uint8_t close_code[2] = {0x03, 0xE8};
    write_masked(sv_ok[1], 0x88, close_code, 2);
    uint8_t opcode, payload[16];
    size_t len;
    read_server_frame(sv_ok[1], &opcode, payload, &len, sizeof(payload));
    assert(opcode == CWIST_WS_FRAME_CLOSE);
    expect_eof(sv_ok[1]);
    close(sv_ok[1]);

    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);

    cwist_graphql_ws_set_auth_cb(auth_ws, NULL, NULL);
    cwist_graphql_ws_destroy(auth_ws);
    printf("graphql-ws connection_init auth callback (4401 / ack): ok\n");
}

int main(void) {
    alarm(60);
    signal(SIGPIPE, SIG_IGN);
    /* Run the fork()-based full-GC disown check while single-threaded so TSan
     * does not abort on starting the libttak GC thread after a multi-threaded fork. */
    test_graphql_schema_full_gc_disown();
    test_subscription_argument_validation();

    g_schema = cwist_graphql_schema_create();
    assert(g_schema);
    g_gws = cwist_graphql_ws_create(g_schema);
    assert(g_gws);
    assert(cwist_graphql_ws_add_subscription(g_gws, "counter", counter_subscribe, NULL));

    test_upgrade_negotiation();
    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);

    /* All connections attach before the reactor thread starts, matching the
     * harness pattern in tests/test_websocket_async.c. */
    int fd_early = attach_conn(reactor);       /* subscribe-before-init */
    int fd_ping = attach_conn(reactor);        /* ping-before-init */
    int fd_garbage = attach_conn(reactor);     /* malformed JSON */
    int fd_second_init = attach_conn(reactor); /* duplicate connection_init */
    int fd_binary = attach_conn(reactor);      /* binary GraphQL message */
    int fd_shape = attach_conn(reactor);       /* non-object JSON message */
    int fd_trailing = attach_conn(reactor);    /* valid prefix with trailing garbage */
    int fd_bad_subscribe = attach_conn(reactor);
    int fd_nul_query = attach_conn(reactor);
    int fd_nul_var = attach_conn(reactor);
    int fd_escaped_bs = attach_conn(reactor);
    int fd_dup = attach_conn(reactor);         /* duplicate operation id */
    int fd = attach_conn(reactor);             /* main flow */

    pthread_t rt;
    assert(pthread_create(&rt, NULL, reactor_thread, reactor) == 0);

    /* 1. subscribe before connection_init closes with 4401. */
    write_text(fd_early,
               "{\"id\":\"1\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription "
               "{ counter }\"}}");
    expect_close_code(fd_early, CLOSE_UNAUTHORIZED);
    expect_eof(fd_early);
    close(fd_early);
    printf("1. subscribe before init -> close 4401: ok\n");

    /* 2. Keepalive is valid before connection_init. */
    write_text(fd_ping, "{\"type\":\"ping\",\"payload\":{\"early\":true}}");
    cJSON *early_pong = read_json_message(fd_ping);
    cJSON *early_type = cJSON_GetObjectItemCaseSensitive(early_pong, "type");
    assert(cJSON_IsString(early_type) && strcmp(early_type->valuestring, "pong") == 0);
    cJSON_Delete(early_pong);
    write_masked(fd_ping, 0x88, (const uint8_t *)"\x03\xE8", 2);
    expect_close_code(fd_ping, 1000);
    expect_eof(fd_ping);
    close(fd_ping);
    printf("2. ping before init -> pong: ok\n");

    /* 3. Malformed JSON, non-object JSON, and binary messages close with 4400. */
    write_text(fd_garbage, "this is not json");
    expect_close_code(fd_garbage, CLOSE_BAD_REQUEST);
    expect_eof(fd_garbage);
    close(fd_garbage);
    write_text(fd_shape, "[]");
    expect_close_code(fd_shape, CLOSE_BAD_REQUEST);
    expect_eof(fd_shape);
    close(fd_shape);
    write_text(fd_trailing, "{\"type\":\"connection_init\"} trailing");
    expect_close_code(fd_trailing, CLOSE_BAD_REQUEST);
    expect_eof(fd_trailing);
    close(fd_trailing);
    write_masked(fd_binary, 0x82, (const uint8_t *)"x", 1);
    expect_close_code(fd_binary, CLOSE_BAD_REQUEST);
    expect_eof(fd_binary);
    close(fd_binary);
    printf("3. malformed and non-text messages -> close 4400: ok\n");

    /* 4. A second connection_init closes with 4429. */
    write_text(fd_second_init, "{\"type\":\"connection_init\"}");
    {
        cJSON *ack = read_json_message(fd_second_init);
        cJSON_Delete(ack);
    }
    write_text(fd_second_init, "{\"type\":\"connection_init\"}");
    expect_close_code(fd_second_init, CLOSE_TOO_MANY_INIT);
    expect_eof(fd_second_init);
    close(fd_second_init);
    printf("4. duplicate connection_init -> close 4429: ok\n");

#ifdef CWIST_TEST_WRAP
    int fd_oom = attach_conn(reactor);
    atomic_store(&fail_string, 1);
    write_text(fd_oom, "{\"type\":\"connection_init\"}");
    expect_eof_after_drain(fd_oom);
    atomic_store(&fail_string, 0);
    close(fd_oom);
#endif

    write_text(fd_bad_subscribe, "{\"type\":\"connection_init\"}");
    cJSON_Delete(read_json_message(fd_bad_subscribe));
    write_text(fd_bad_subscribe, "{\"id\":\"bad\",\"type\":\"subscribe\",\"payload\":{}}");
    expect_close_code(fd_bad_subscribe, CLOSE_BAD_REQUEST);
    expect_eof(fd_bad_subscribe);
    close(fd_bad_subscribe);
    puts("invalid subscribe shape -> close 4400: ok");

    write_text(fd_nul_query, "{\"type\":\"connection_init\"}");
    cJSON_Delete(read_json_message(fd_nul_query));
    write_text(fd_nul_query,
               "{\"id\":\"nul_q\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
               "counter\\u0000suffix }\"}}");
    expect_close_code(fd_nul_query, CLOSE_BAD_REQUEST);
    expect_eof(fd_nul_query);
    close(fd_nul_query);
    puts("subscribe with embedded NUL in query -> close 4400: ok");

    write_text(fd_nul_var, "{\"type\":\"connection_init\"}");
    cJSON_Delete(read_json_message(fd_nul_var));
    write_text(fd_nul_var,
               "{\"id\":\"nul_v\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
               "counter }\",\"variables\":{\"topic\":\"t\\u0000suffix\"}}}");
    expect_close_code(fd_nul_var, CLOSE_BAD_REQUEST);
    expect_eof(fd_nul_var);
    close(fd_nul_var);
    puts("subscribe with embedded NUL in variables -> close 4400: ok");

    write_text(fd_escaped_bs, "{\"type\":\"connection_init\"}");
    cJSON_Delete(read_json_message(fd_escaped_bs));
    write_text(fd_escaped_bs,
               "{\"id\":\"esc\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
               "counter(topic: \\\"t\\\\\\\\u0000suffix\\\") }\"}}");
    expect_silence(fd_escaped_bs, 100);
    write_text(fd_escaped_bs, "{\"id\":\"esc\",\"type\":\"complete\"}");
    write_masked(fd_escaped_bs, 0x88, (const uint8_t *)"\x03\xE8", 2);
    expect_close_code(fd_escaped_bs, 1000);
    expect_eof(fd_escaped_bs);
    close(fd_escaped_bs);
    puts("subscribe with escaped backslash -> ok");

    /* 5. Duplicate subscriber id closes with 4409. */
    write_text(fd_dup, "{\"type\":\"connection_init\"}");
    {
        cJSON *ack = read_json_message(fd_dup);
        cJSON *type = cJSON_GetObjectItemCaseSensitive(ack, "type");
        assert(cJSON_IsString(type) && strcmp(type->valuestring, "connection_ack") == 0);
        cJSON_Delete(ack);
    }
    write_text(fd_dup,
               "{\"id\":\"1\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
               "counter(topic: \\\"t1\\\") }\"}}");
    expect_silence(fd_dup, 200); /* no per-operation response to subscribe */
    write_text(fd_dup,
               "{\"id\":\"1\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
               "counter(topic: \\\"t2\\\") }\"}}");
    expect_close_code(fd_dup, CLOSE_DUPLICATE_ID);
    expect_eof(fd_dup);
    /* Teardown purges the still-active operation: a later publish on t1 must
     * find no subscribers once teardown has run. */
    usleep(200000);
    assert(cwist_graphql_publish("t1", NULL) == 0);
    close(fd_dup);
    printf("4. duplicate subscribe id -> close 4409: ok\n");

    /* 5. connection_init -> connection_ack. */
    write_text(fd, "{\"type\":\"connection_init\"}");
    {
        cJSON *ack = read_json_message(fd);
        cJSON *type = cJSON_GetObjectItemCaseSensitive(ack, "type");
        assert(cJSON_IsString(type) && strcmp(type->valuestring, "connection_ack") == 0);
        cJSON_Delete(ack);
    }
    printf("5. connection_init -> connection_ack: ok\n");

    /* 6. ping -> pong (payload echoed). */
    write_text(fd, "{\"type\":\"ping\",\"payload\":{\"tick\":7}}");
    {
        cJSON *pong = read_json_message(fd);
        cJSON *type = cJSON_GetObjectItemCaseSensitive(pong, "type");
        assert(cJSON_IsString(type) && strcmp(type->valuestring, "pong") == 0);
        cJSON *tick = cJSON_GetObjectItemCaseSensitive(
            cJSON_GetObjectItemCaseSensitive(pong, "payload"), "tick");
        assert(cJSON_IsNumber(tick) && tick->valuedouble == 7.0);
        cJSON_Delete(pong);
    }
    printf("6. ping -> pong: ok\n");

    /* 7. subscribe registers quietly; publish fans out one `next` per event. */
    write_text(fd, "{\"id\":\"1\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
                   "counter(topic: \\\"t1\\\") }\"}}");
    expect_silence(fd, 200); /* no ack for subscribe */
#ifdef CWIST_TEST_WRAP
    atomic_store(&fail_add, 1);
    assert(cwist_graphql_publish("t1", NULL) == 0);
    expect_silence(fd, 200);
    atomic_store(&fail_add, 0);
#endif
    publish_and_expect_next(fd, "t1", "1", 1);
    printf("7. subscribe + publish -> next: ok\n");

    /* 8. Topic filtering: an unmatched topic reaches nobody. */
    assert(cwist_graphql_publish("nowhere", NULL) == 0);
    expect_silence(fd, 200);
    publish_and_expect_next(fd, "t1", "1", 2);
    printf("8. topic filtering: ok\n");

    /* 9. Operation-level failures send `error` and keep the connection. */
    write_text(fd, "{\"id\":\"u\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
                   "nope }\"}}");
    {
        cJSON *err = read_json_message(fd);
        cJSON *type = cJSON_GetObjectItemCaseSensitive(err, "type");
        assert(cJSON_IsString(type) && strcmp(type->valuestring, "error") == 0);
        cJSON *id = cJSON_GetObjectItemCaseSensitive(err, "id");
        assert(cJSON_IsString(id) && strcmp(id->valuestring, "u") == 0);
        cJSON_Delete(err);
    }
    write_text(fd, "{\"id\":\"q\",\"type\":\"subscribe\",\"payload\":{\"query\":\"{ counter }\"}}");
    {
        cJSON *err = read_json_message(fd);
        cJSON *type = cJSON_GetObjectItemCaseSensitive(err, "type");
        assert(cJSON_IsString(type) && strcmp(type->valuestring, "error") == 0);
        cJSON_Delete(err);
    }
    write_text(fd, "{\"id\":\"r\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
                   "counter(topic: \\\"reject\\\") }\"}}");
    {
        cJSON *err = read_json_message(fd);
        cJSON *type = cJSON_GetObjectItemCaseSensitive(err, "type");
        assert(cJSON_IsString(type) && strcmp(type->valuestring, "error") == 0);
        cJSON_Delete(err);
    }
    printf("9. unknown field / non-subscription / rejected resolver -> error: ok\n");

    /* 10. client `complete` unsubscribes: no further `next`, no response. */
    write_text(fd, "{\"id\":\"1\",\"type\":\"complete\"}");
    expect_silence(fd, 200);
    assert(cwist_graphql_publish("t1", NULL) == 0);
    expect_silence(fd, 200);
    printf("10. complete unsubscribes: ok\n");

    /* 11. A default-topic subscription receives its own events. */
    write_text(fd, "{\"id\":\"2\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
                   "counter }\"}}");
    expect_silence(fd, 200);
    publish_and_expect_next(fd, "default", "2", 3);
    printf("11. default topic subscription: ok\n");

    /* 11a. Subscription root alias & nested selection set filtering (#1869). */
    write_text(fd,
               "{\"id\":\"sel1\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
               "latest: counter(topic: \\\"t_sel\\\") { value meta { ok } } }\"}}");
    write_text(fd,
               "{\"id\":\"sel2\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
               "ev: counter(topic: \\\"t_nest\\\") { v: value info: meta { flag: ok } } }\"}}");
    write_text(fd,
               "{\"id\":\"sel3\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
               "list: counter(topic: \\\"t_arr\\\") { id } }\"}}");
    expect_silence(fd, 200);
    {
        cJSON *pl = cJSON_Parse(
            "{\"value\":42,\"secret\":\"top-secret\",\"meta\":{\"ok\":true,\"priv\":\"x\"}}");
        assert(pl);
        assert(cwist_graphql_publish("t_sel", pl) == 1);
        cJSON_Delete(pl);
        cJSON *msg = read_json_message(fd);
        cJSON *data = cJSON_GetObjectItemCaseSensitive(
            cJSON_GetObjectItemCaseSensitive(msg, "payload"), "data");
        assert(cJSON_GetObjectItemCaseSensitive(data, "counter") == NULL);
        cJSON *latest = cJSON_GetObjectItemCaseSensitive(data, "latest");
        assert(cJSON_IsObject(latest));
        assert(cJSON_GetObjectItemCaseSensitive(latest, "value")->valueint == 42);
        assert(cJSON_GetObjectItemCaseSensitive(latest, "secret") == NULL);
        cJSON *meta = cJSON_GetObjectItemCaseSensitive(latest, "meta");
        assert(cJSON_IsObject(meta));
        assert(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(meta, "ok")));
        assert(cJSON_GetObjectItemCaseSensitive(meta, "priv") == NULL);
        cJSON_Delete(msg);

        pl = cJSON_Parse("{\"value\":99,\"secret\":\"no\",\"meta\":{\"ok\":true,\"priv\":\"y\"}}");
        assert(pl);
        assert(cwist_graphql_publish("t_nest", pl) == 1);
        cJSON_Delete(pl);
        msg = read_json_message(fd);
        data = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(msg, "payload"),
                                                "data");
        cJSON *ev = cJSON_GetObjectItemCaseSensitive(data, "ev");
        assert(cJSON_IsObject(ev));
        assert(cJSON_GetObjectItemCaseSensitive(ev, "v")->valueint == 99);
        assert(cJSON_GetObjectItemCaseSensitive(ev, "value") == NULL);
        assert(cJSON_GetObjectItemCaseSensitive(ev, "secret") == NULL);
        cJSON *info = cJSON_GetObjectItemCaseSensitive(ev, "info");
        assert(cJSON_IsObject(info) && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(info, "flag")));
        assert(cJSON_GetObjectItemCaseSensitive(info, "priv") == NULL);
        cJSON_Delete(msg);

        pl = cJSON_Parse("[{\"id\":1,\"secret\":\"a\"},{\"id\":2,\"secret\":\"b\"}]");
        assert(pl);
        assert(cwist_graphql_publish("t_arr", pl) == 1);
        cJSON_Delete(pl);
        msg = read_json_message(fd);
        data = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(msg, "payload"),
                                                "data");
        cJSON *list = cJSON_GetObjectItemCaseSensitive(data, "list");
        assert(cJSON_IsArray(list) && cJSON_GetArraySize(list) == 2);
        assert(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(list, 0), "id")->valueint == 1);
        assert(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(list, 0), "secret") == NULL);
        assert(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(list, 1), "id")->valueint == 2);
        assert(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(list, 1), "secret") == NULL);
        cJSON_Delete(msg);
    }
    write_text(fd, "{\"id\":\"sel1\",\"type\":\"complete\"}");
    write_text(fd, "{\"id\":\"sel2\",\"type\":\"complete\"}");
    write_text(fd, "{\"id\":\"sel3\",\"type\":\"complete\"}");
    expect_silence(fd, 200);
    printf("11a. subscription alias & nested selection filtering (#1869): ok\n");

    /* 11a-r10. Multi-operation subscription documents honor operationName (#1922). */
    write_text(
        fd,
        "{\"id\":\"op1\",\"type\":\"subscribe\",\"payload\":{"
        "\"query\":\"subscription A { counter(topic: \\\"op_a\\\") } "
        "subscription B { counter(topic: \\\"op_b\\\") }\","
        "\"operationName\":\"B\"}}");
    expect_silence(fd, 200);
    assert(cwist_graphql_publish("op_a", NULL) == 0);
    publish_and_expect_next(fd, "op_b", "op1", 11);
    write_text(fd, "{\"id\":\"op1\",\"type\":\"complete\"}");
    expect_silence(fd, 200);

    /* Unknown operationName, missing operationName on multi-op doc, or
     * selecting a non-subscription operation must return an `error` message. */
    write_text(
        fd,
        "{\"id\":\"op_bad1\",\"type\":\"subscribe\",\"payload\":{"
        "\"query\":\"subscription A { counter(topic: \\\"op_a\\\") } "
        "subscription B { counter(topic: \\\"op_b\\\") }\","
        "\"operationName\":\"Missing\"}}");
    {
        cJSON *err = read_json_message(fd);
        cJSON *type = cJSON_GetObjectItemCaseSensitive(err, "type");
        assert(cJSON_IsString(type) && strcmp(type->valuestring, "error") == 0);
        cJSON_Delete(err);
    }
    write_text(
        fd,
        "{\"id\":\"op_bad2\",\"type\":\"subscribe\",\"payload\":{"
        "\"query\":\"subscription A { counter(topic: \\\"op_a\\\") } "
        "subscription B { counter(topic: \\\"op_b\\\") }\"}}");
    {
        cJSON *err = read_json_message(fd);
        cJSON *type = cJSON_GetObjectItemCaseSensitive(err, "type");
        assert(cJSON_IsString(type) && strcmp(type->valuestring, "error") == 0);
        cJSON_Delete(err);
    }
    write_text(
        fd,
        "{\"id\":\"op_bad3\",\"type\":\"subscribe\",\"payload\":{"
        "\"query\":\"query Q { ping } subscription B { counter(topic: \\\"op_b\\\") }\","
        "\"operationName\":\"Q\"}}");
    {
        cJSON *err = read_json_message(fd);
        cJSON *type = cJSON_GetObjectItemCaseSensitive(err, "type");
        assert(cJSON_IsString(type) && strcmp(type->valuestring, "error") == 0);
        cJSON_Delete(err);
    }
    printf("11a-r10. subscription operationName selection (#1922): ok\n");

    /* 11b. The per-connection operation limit answers with `error` and keeps
     *      the connection; the limit counts this connection's open ops. */
    cwist_graphql_ws_set_max_operations(g_gws, 2);
    write_text(fd, "{\"id\":\"3\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
                   "counter(topic: \\\"t9\\\") }\"}}");
    expect_silence(fd, 200);
    write_text(fd, "{\"id\":\"4\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
                   "counter(topic: \\\"t9\\\") }\"}}");
    {
        cJSON *err = read_json_message(fd);
        cJSON *type = cJSON_GetObjectItemCaseSensitive(err, "type");
        assert(cJSON_IsString(type) && strcmp(type->valuestring, "error") == 0);
        cJSON *id = cJSON_GetObjectItemCaseSensitive(err, "id");
        assert(cJSON_IsString(id) && strcmp(id->valuestring, "4") == 0);
        cJSON_Delete(err);
    }
    write_text(fd, "{\"id\":\"3\",\"type\":\"complete\"}");
    expect_silence(fd, 200);
    cwist_graphql_ws_set_max_operations(g_gws, CWIST_GRAPHQL_WS_DEFAULT_MAX_OPERATIONS);
    cwist_graphql_ws_set_max_operations(NULL, 1);
    printf("11b. per-connection subscription limit -> error: ok\n");

    /* 12. Socket close tears the subscription down; later publishes find
     *     nothing. */
    {
        uint8_t code[2] = {0x03, 0xE8}; /* 1000 */
        write_masked(fd, 0x88, code, 2);
        uint8_t opcode, payload[8];
        size_t len;
        read_server_frame(fd, &opcode, payload, &len, sizeof(payload));
        assert(opcode == CWIST_WS_FRAME_CLOSE);
        expect_eof(fd);
        usleep(200000); /* let the reactor thread run teardown */
        assert(cwist_graphql_publish("default", NULL) == 0);
        close(fd);
    }
    printf("12. socket close purges the subscription: ok\n");

    /* 13. Pending payload is bounded before the reactor can drain it. */
    cwist_reactor_t *limited = cwist_reactor_create();
    assert(limited);
    int limited_sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, limited_sv) == 0);
    uint8_t initial[512];
    size_t initial_len = 0;
    append_masked_frame(initial, &initial_len, 0x81,
                        (const uint8_t *)"{\"type\":\"connection_init\"}",
                        sizeof("{\"type\":\"connection_init\"}") - 1);
    static const char subscribe[] =
        "{\"id\":\"large\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
        "counter }\"}}";
    append_masked_frame(initial, &initial_len, 0x81, (const uint8_t *)subscribe,
                        sizeof(subscribe) - 1);
    assert(cwist_graphql_ws_attach(g_gws, limited_sv[0], limited, initial, initial_len));

    cJSON *large = cJSON_CreateObject();
    assert(large);
    char *large_text = malloc(256 * 1024 + 1);
    assert(large_text);
    memset(large_text, 'x', 256 * 1024);
    large_text[256 * 1024] = '\0';
    assert(cJSON_AddStringToObject(large, "value", large_text));
    free(large_text);
    assert(cwist_graphql_publish("default", large) == 1);
    assert(cwist_graphql_publish("default", large) == 1);
    assert(cwist_graphql_publish("default", large) == 1);
    assert(cwist_graphql_publish("default", large) == 0);
    cJSON_Delete(large);

    pthread_t limited_rt;
    assert(pthread_create(&limited_rt, NULL, reactor_thread, limited) == 0);
    {
        cJSON *ack = read_json_message(limited_sv[1]);
        cJSON_Delete(ack);
        cJSON *next = read_json_message(limited_sv[1]);
        cJSON *id = cJSON_GetObjectItemCaseSensitive(next, "id");
        assert(cJSON_IsString(id) && strcmp(id->valuestring, "large") == 0);
        cJSON_Delete(next);
        cJSON_Delete(read_json_message(limited_sv[1]));
        cJSON_Delete(read_json_message(limited_sv[1]));
    }
    {
        uint8_t code[2] = {0x03, 0xE8};
        write_masked(limited_sv[1], 0x88, code, 2);
        uint8_t opcode, payload[2 * 1024 * 1024];
        size_t len;
        read_server_frame(limited_sv[1], &opcode, payload, &len, sizeof(payload));
        assert(opcode == CWIST_WS_FRAME_CLOSE);
        expect_eof(limited_sv[1]);
        close(limited_sv[1]);
    }
    bool limited_purged = false;
    for (int i = 0; i < 500 && !limited_purged; i++) {
        limited_purged = cwist_graphql_publish("default", NULL) == 0;
        if (!limited_purged) usleep(20000);
    }
    assert(limited_purged);
    cwist_reactor_post_t limited_stop = {.cb = stop_cb, .ctx = limited};
    assert(cwist_reactor_post(limited, &limited_stop));
    assert(pthread_join(limited_rt, NULL) == 0);
    cwist_reactor_destroy(limited);
    printf("13. pending payload cap drops overflow: ok\n");

    /* 13b. Closing while queued messages are still in flight. Sending the
     * close reply drains the parked output inline and leaves the write slot
     * armed; the connection must not be freed before that slot fires (a
     * heap-use-after-free under TSan before the fix). Closing drops output
     * still parked, so read to EOF. */
    cwist_reactor_t *closing = cwist_reactor_create();
    assert(closing);
    int closing_sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, closing_sv) == 0);
    assert(cwist_graphql_ws_attach(g_gws, closing_sv[0], closing, initial, initial_len));
    {
        cJSON *big = cJSON_CreateObject();
        assert(big);
        char *big_text = malloc(256 * 1024 + 1);
        assert(big_text);
        memset(big_text, 'y', 256 * 1024);
        big_text[256 * 1024] = '\0';
        assert(cJSON_AddStringToObject(big, "value", big_text));
        free(big_text);
        for (int i = 0; i < 3; i++) assert(cwist_graphql_publish("default", big) == 1);
        cJSON_Delete(big);
    }
    pthread_t closing_rt;
    assert(pthread_create(&closing_rt, NULL, reactor_thread, closing) == 0);
    {
        cJSON_Delete(read_json_message(closing_sv[1])); /* connection_ack */
        cJSON_Delete(read_json_message(closing_sv[1])); /* first next */
        uint8_t code[2] = {0x03, 0xE8};
        write_masked(closing_sv[1], 0x88, code, 2);
        static uint8_t drain[64 * 1024];
        for (int i = 0;; i++) {
            assert(i < 4096);
            struct pollfd pfd = {.fd = closing_sv[1], .events = POLLIN};
            assert(poll(&pfd, 1, TIMEOUT_MS) == 1);
            ssize_t n = read(closing_sv[1], drain, sizeof(drain));
            assert(n >= 0);
            if (n == 0) break;
        }
        close(closing_sv[1]);
    }
    bool closing_purged = false;
    for (int i = 0; i < 500 && !closing_purged; i++) {
        closing_purged = cwist_graphql_publish("default", NULL) == 0;
        if (!closing_purged) usleep(20000);
    }
    assert(closing_purged);
    cwist_reactor_post_t closing_stop = {.cb = stop_cb, .ctx = closing};
    assert(cwist_reactor_post(closing, &closing_stop));
    assert(pthread_join(closing_rt, NULL) == 0);
    cwist_reactor_destroy(closing);
    printf("13b. close with queued messages in flight: ok\n");

    /* 14. Dropping the caller's endpoint reference keeps its resolvers alive
     * until the attached connection closes. */
    int fd_lifetime = attach_conn(reactor);
    cwist_graphql_ws_destroy(g_gws);
    g_gws = NULL;
    write_text(fd_lifetime, "{\"type\":\"connection_init\"}");
    {
        cJSON *ack = read_json_message(fd_lifetime);
        cJSON_Delete(ack);
    }
    write_text(fd_lifetime,
               "{\"id\":\"life\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { "
               "counter }\"}}");
    expect_silence(fd_lifetime, 200);
    publish_and_expect_next(fd_lifetime, "default", "life", 4);
    {
        uint8_t code[2] = {0x03, 0xE8};
        write_masked(fd_lifetime, 0x88, code, 2);
        uint8_t opcode, payload[8];
        size_t len;
        read_server_frame(fd_lifetime, &opcode, payload, &len, sizeof(payload));
        assert(opcode == CWIST_WS_FRAME_CLOSE);
        expect_eof(fd_lifetime);
        close(fd_lifetime);
    }
    printf("13. endpoint lifetime follows active connections: ok\n");

    /* Clean shutdown: nothing may outlive the reactor (ASan leak gate). */
    cwist_reactor_post_t stop_node = {.cb = stop_cb, .ctx = reactor};
    assert(cwist_reactor_post(reactor, &stop_node));
    assert(pthread_join(rt, NULL) == 0);
    cwist_reactor_destroy(reactor);

    test_init_timeout();
    test_app_route_registration();
    test_ws_auth_callback();
    test_graphql_array_limit_and_dup_budget();
    cwist_graphql_ws_destroy(g_gws);
    cwist_graphql_schema_destroy(g_schema);

    printf("graphql subscriptions (graphql-ws) test passed\n");
    return 0;
}
