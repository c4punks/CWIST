#include <cwist/net/websocket/websocket.h>
#include <cwist/net/http/http.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/core/seq/seq.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include "../src/net/websocket/ws_utils.h"
#include "../src/net/websocket/ws_deflate.h"
#include <signal.h>
#include <stdio.h>
#include <assert.h>
#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <poll.h>
#include <time.h>
#include <zlib.h>

#ifdef CWIST_TEST_WRAP
static int fail_handshake_header;
cwist_error_t __real_cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                           const char *value);
cwist_error_t __wrap_cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                           const char *value) {
    if (fail_handshake_header && strcmp(key, "Sec-WebSocket-Accept") == 0)
        return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_http_header_add(head, key, value);
}
#endif

void print_hex(const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        printf("%02x ", data[i]);
    }
    printf("\n");
}

void test_sha1() {
    printf("Testing SHA1...\n");
    const char *input = "abc";
    uint8_t hash[20];
    sha1((const uint8_t *)input, strlen(input), hash);

    printf("Computed Hash: ");
    print_hex(hash, 20);

    // Expected for "abc": a9993e36 4706816a ba3e2571 7850c26c 9cd0d89d
    uint8_t expected[] = {0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e,
                          0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d};

    assert(memcmp(hash, expected, 20) == 0);
    printf("SHA1 Test Passed.\n");
}

void test_base64_boundaries() {
    size_t out_len = 0;
    assert(base64_encode(NULL, 0, NULL) == NULL);
    assert(base64_encode(NULL, 1, &out_len) == NULL);
    assert(base64_encode(NULL, SIZE_MAX, &out_len) == NULL);
    uint8_t empty = 0;
    char *encoded = base64_encode(&empty, 0, &out_len);
    assert(encoded && out_len == 0 && encoded[0] == '\0');
    cwist_free(encoded);
}

void test_handshake_key_generation() {
    test_sha1();
    test_base64_boundaries();
    printf("Testing Handshake Key Generation...\n");

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        perror("socketpair");
        return;
    }

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_header_add(&req->headers, "Connection", "Upgrade");
    cwist_http_header_add(&req->headers, "Upgrade", "websocket");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Version", "13");

    cwist_websocket *ws = cwist_websocket_upgrade(req, sv[0]);
    assert(ws != NULL);
    assert(ws->fd == sv[0]);
    assert(req->upgraded == true);

    // Read response from sv[1]
    char buffer[1024];
    int len = read(sv[1], buffer, sizeof(buffer) - 1);
    buffer[len] = '\0';

    printf("Response:\n%s\n", buffer);

    assert(strstr(buffer, "101 Switching Protocols") != NULL);
    assert(strstr(buffer, "Upgrade: websocket") != NULL);
    assert(strstr(buffer, "Connection: Upgrade") != NULL);
    assert(strstr(buffer, "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != NULL);

    cwist_websocket_destroy(ws);
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);

    printf("Handshake Test Passed.\n");
}

/* RFC 6455 section 4.2.1: the client MUST include Sec-WebSocket-Version: 13.
 * Proves the rejection side of the fix, not just that a well-formed
 * request still works. */
void test_handshake_rejects_bad_version() {
    printf("Testing handshake rejects missing/wrong Sec-WebSocket-Version...\n");

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_header_add(&req->headers, "Connection", "Upgrade");
    cwist_http_header_add(&req->headers, "Upgrade", "websocket");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==");
    /* No Sec-WebSocket-Version header at all. */
    assert(cwist_websocket_upgrade(req, sv[0]) == NULL);
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    req = cwist_http_request_create();
    cwist_http_header_add(&req->headers, "Connection", "Upgrade");
    cwist_http_header_add(&req->headers, "Upgrade", "websocket");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Version",
                          "8"); /* pre-RFC6455 draft version */
    assert(cwist_websocket_upgrade(req, sv[0]) == NULL);
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);

    printf("Passed version rejection.\n");
}

static void assert_handshake(const char *connection, const char *key, bool expected) {
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_header_add(&req->headers, "Connection", connection);
    cwist_http_header_add(&req->headers, "Upgrade", "websocket");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Key", key);
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Version", "13");
    cwist_http_response *res = cwist_http_response_create();
    bool accepted = cwist_websocket_upgrade_response(req, res);
    assert(accepted == expected);
    if (accepted) {
        assert(res->status_code == 101);
        assert(strcmp(cwist_http_header_get(res->headers, "Sec-WebSocket-Accept"),
                      "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") == 0);
    }
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
}

static void test_handshake_validation(void) {
    const char *valid_key = "dGhlIHNhbXBsZSBub25jZQ==";
    assert_handshake("not-an-upgrade", valid_key, false);
    assert_handshake("upgrade.invalid", valid_key, false);
    assert_handshake("keep-alive, upgrade.invalid", valid_key, false);
    assert_handshake("Upgrade", "x", false);
    assert_handshake("Upgrade", "AAAAAAAAAAAAAAAAAAAA", false);
    assert_handshake("Upgrade", "!!!!!!!!!!!!!!!!!!!!!!!!", false);
    assert_handshake("Upgrade", "dGhlIHNhbXBsZSBub25jZQ=A", false);
    assert_handshake("keep-alive, Upgrade", valid_key, true);
    assert_handshake("upgrade", valid_key, true);
    printf("WebSocket handshake validation tests passed.\n");
}

static cwist_http_request *new_handshake_request(void) {
    cwist_http_request *req = cwist_http_request_create();
    assert(req != NULL);
    cwist_http_header_add(&req->headers, "Connection", "keep-alive, Upgrade");
    cwist_http_header_add(&req->headers, "Upgrade", "websocket");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Version", "13");
    return req;
}

static void test_handshake_protocol_errors(void) {
    cwist_http_request *req = new_handshake_request();
    req->method = CWIST_HTTP_POST;
    cwist_http_response *res = cwist_http_response_create();
    assert(!cwist_websocket_upgrade_response(req, res));
    assert(res->status_code != 101);
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    req = new_handshake_request();
    cwist_sstring_assign(req->version, "HTTP/1.0");
    res = cwist_http_response_create();
    assert(!cwist_websocket_upgrade_response(req, res));
    assert(res->status_code != 101);
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    req = new_handshake_request();
    cwist_http_header_remove(&req->headers, "Upgrade");
    cwist_http_header_add(&req->headers, "Upgrade", "h2c, websocket");
    res = cwist_http_response_create();
    assert(cwist_websocket_upgrade_response(req, res));
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    req = new_handshake_request();
    cwist_http_header_remove(&req->headers, "Sec-WebSocket-Version");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Version", "8");
    res = cwist_http_response_create();
    assert(!cwist_websocket_upgrade_response(req, res));
    assert(res->status_code == CWIST_HTTP_UPGRADE_REQUIRED);
    assert(strcmp(cwist_http_header_get(res->headers, "Sec-WebSocket-Version"), "13") == 0);
    /* RFC 9110 sections 15.5.22 and 7.8: a 426 names the protocol to
     * upgrade to, with the matching connection option. */
    assert(cwist_http_header_get(res->headers, "Upgrade") &&
           strcmp(cwist_http_header_get(res->headers, "Upgrade"), "websocket") == 0);
    assert(cwist_http_header_get(res->headers, "Connection") &&
           strcasecmp(cwist_http_header_get(res->headers, "Connection"), "Upgrade") == 0);
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    /* RFC 6455 sections 11.3.1 and 11.3.5: a second Sec-WebSocket-Key or
     * Sec-WebSocket-Version makes the handshake invalid (section 4.2.1);
     * the server must not answer 101 for whichever copy it reads. Ported
     * from websockets/ws websocket-server.test.js ("Sec-WebSocket-Key
     * header is invalid", "Sec-WebSocket-Version header is invalid"). */
    req = new_handshake_request();
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Key", "AQIDBAUGBwgJCgsMDQ4PEA==");
    res = cwist_http_response_create();
    assert(!cwist_websocket_upgrade_response(req, res));
    assert(res->status_code != 101);
    assert(cwist_http_header_get(res->headers, "Sec-WebSocket-Accept") == NULL);
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    req = new_handshake_request();
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==");
    res = cwist_http_response_create();
    assert(!cwist_websocket_upgrade_response(req, res));
    assert(res->status_code != 101);
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    req = new_handshake_request();
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Version", "13");
    res = cwist_http_response_create();
    assert(!cwist_websocket_upgrade_response(req, res));
    assert(res->status_code != 101);
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    static const char *allowed[] = {"https://api.example", "https://app.example"};
    req = new_handshake_request();
    cwist_http_header_add(&req->headers, "Origin", "https://app.example");
    res = cwist_http_response_create();
    assert(cwist_websocket_upgrade_response_ex(req, res, allowed, 2));
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    req = new_handshake_request();
    cwist_http_header_add(&req->headers, "Origin", "https://evil.example");
    res = cwist_http_response_create();
    assert(!cwist_websocket_upgrade_response_ex(req, res, allowed, 2));
    assert(res->status_code == CWIST_HTTP_FORBIDDEN);
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    req = new_handshake_request();
    assert(cwist_websocket_upgrade_ex(req, sv[0], allowed, 2) == NULL);
    char reply[1024];
    ssize_t reply_len = read(sv[1], reply, sizeof(reply) - 1);
    assert(reply_len > 0);
    reply[reply_len] = '\0';
    assert(strstr(reply, "403 Forbidden") != NULL);
    close(sv[0]);
    close(sv[1]);
    cwist_http_request_destroy(req);

    req = new_handshake_request();
    res = cwist_http_response_create();
#ifdef CWIST_TEST_WRAP
    fail_handshake_header = 1;
    bool metadata_failed = cwist_websocket_upgrade_response(req, res);
    fail_handshake_header = 0;
    assert(!metadata_failed);
    assert(res->status_code == CWIST_HTTP_INTERNAL_ERROR);
#endif
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    printf("WebSocket handshake protocol error tests passed.\n");
}

static void send_masked_frame(int fd, uint8_t head0, const uint8_t *payload, size_t len) {
    assert(len < 126);
    uint8_t frame[140];
    size_t pos = 0;
    frame[pos++] = head0;
    frame[pos++] = (uint8_t)(0x80 | len);
    uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    memcpy(frame + pos, mask, 4);
    pos += 4;
    for (size_t i = 0; i < len; i++) {
        frame[pos++] = payload[i] ^ mask[i % 4];
    }
    assert(write(fd, frame, pos) == (ssize_t)pos);
}

static void send_masked_extended_frame(int fd, uint8_t head0, const uint8_t *payload, size_t len,
                                       uint8_t length_code) {
    uint8_t frame[65536 + 14];
    size_t pos = 0;
    assert(length_code == 126 || length_code == 127);
    assert(length_code != 126 || len <= 65535);
    frame[pos++] = head0;
    frame[pos++] = 0x80 | length_code;
    size_t ext_len = length_code == 126 ? 2 : 8;
    for (size_t i = 0; i < ext_len; i++) frame[pos++] = (uint8_t)(len >> ((ext_len - i - 1) * 8));
    uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    memcpy(frame + pos, mask, 4);
    pos += 4;
    for (size_t i = 0; i < len; i++) frame[pos++] = payload[i] ^ mask[i % 4];
    assert(write(fd, frame, pos) == (ssize_t)pos);
}

static void send_masked_binary_frame(int fd, const uint8_t *payload, size_t len) {
    send_masked_frame(fd, 0x82, payload, len); /* FIN=1, BINARY */
}

/* RFC 6455 section 5.4: a CONTINUATION frame outside an active fragmented
 * message is a protocol error and the connection must be failed, whether
 * FIN is set or not (issue #158). */
static void test_orphan_continuation_rejected(void) {
    printf("Testing orphan CONTINUATION rejection...\n");

    const uint8_t payload[] = {'x'};

    /* FIN=1 orphan CONTINUATION must be rejected. */
    {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        cwist_http_request *req = cwist_http_request_create();
        cwist_http_header_add(&req->headers, "Connection", "Upgrade");
        cwist_http_header_add(&req->headers, "Upgrade", "websocket");
        cwist_http_header_add(&req->headers, "Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==");
        cwist_http_header_add(&req->headers, "Sec-WebSocket-Version", "13");
        cwist_websocket *ws = cwist_websocket_upgrade(req, sv[0]);
        assert(ws != NULL);
        char buf[1024];
        assert(read(sv[1], buf, sizeof(buf)) > 0);

        send_masked_frame(sv[1], 0x80, payload, 1); /* FIN=1, CONTINUATION */
        assert(cwist_websocket_receive(ws) == NULL);

        cwist_websocket_destroy(ws);
        cwist_http_request_destroy(req);
        close(sv[0]);
        close(sv[1]);
    }

    /* FIN=0 orphan CONTINUATION must be rejected. */
    {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        cwist_http_request *req = cwist_http_request_create();
        cwist_http_header_add(&req->headers, "Connection", "Upgrade");
        cwist_http_header_add(&req->headers, "Upgrade", "websocket");
        cwist_http_header_add(&req->headers, "Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==");
        cwist_http_header_add(&req->headers, "Sec-WebSocket-Version", "13");
        cwist_websocket *ws = cwist_websocket_upgrade(req, sv[0]);
        assert(ws != NULL);
        char buf[1024];
        assert(read(sv[1], buf, sizeof(buf)) > 0);

        send_masked_frame(sv[1], 0x00, payload, 1); /* FIN=0, CONTINUATION */
        assert(cwist_websocket_receive(ws) == NULL);

        cwist_websocket_destroy(ws);
        cwist_http_request_destroy(req);
        close(sv[0]);
        close(sv[1]);
    }

    /* A well-formed fragmented message still reassembles correctly. */
    {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        cwist_http_request *req = cwist_http_request_create();
        cwist_http_header_add(&req->headers, "Connection", "Upgrade");
        cwist_http_header_add(&req->headers, "Upgrade", "websocket");
        cwist_http_header_add(&req->headers, "Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==");
        cwist_http_header_add(&req->headers, "Sec-WebSocket-Version", "13");
        cwist_websocket *ws = cwist_websocket_upgrade(req, sv[0]);
        assert(ws != NULL);
        char buf[1024];
        assert(read(sv[1], buf, sizeof(buf)) > 0);

        send_masked_frame(sv[1], 0x01, (const uint8_t *)"he", 2); /* FIN=0 TEXT */
        send_masked_frame(sv[1], 0x80, (const uint8_t *)"llo", 3); /* FIN=1 CONTINUATION */
        cwist_ws_frame *frame = cwist_websocket_receive(ws);
        assert(frame != NULL);
        assert(frame->opcode == CWIST_WS_FRAME_TEXT);
        assert(frame->payload_len == 5);
        assert(memcmp(frame->payload, "hello", 5) == 0);
        assert(frame->payload[5] == '\0');
        cwist_websocket_frame_destroy(frame);

        cwist_websocket_destroy(ws);
        cwist_http_request_destroy(req);
        close(sv[0]);
        close(sv[1]);
    }

    printf("Orphan CONTINUATION rejection test passed.\n");
}

static cwist_websocket *upgrade_for_frames(int sv[2], cwist_http_request **out_req);

static void test_reserved_opcodes_rejected(void) {
    const uint8_t opcodes[] = {0x83, 0x8B};
    for (size_t i = 0; i < 2; i++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        cwist_http_request *req;
        cwist_websocket *ws = upgrade_for_frames(sv, &req);
        send_masked_frame(sv[1], opcodes[i], NULL, 0);
        assert(cwist_websocket_receive(ws) == NULL);
        cwist_websocket_destroy(ws);
        cwist_http_request_destroy(req);
        close(sv[0]);
        close(sv[1]);
    }
    printf("Reserved WebSocket opcode rejection test passed.\n");
}

static cwist_websocket *upgrade_for_frames(int sv[2], cwist_http_request **out_req) {
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_header_add(&req->headers, "Connection", "Upgrade");
    cwist_http_header_add(&req->headers, "Upgrade", "websocket");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Version", "13");
    cwist_websocket *ws = cwist_websocket_upgrade(req, sv[0]);
    assert(ws != NULL);
    char buf[1024];
    assert(read(sv[1], buf, sizeof(buf)) > 0);
    *out_req = req;
    return ws;
}

static void test_fragmentation_state(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    cwist_http_request *req;
    cwist_websocket *ws = upgrade_for_frames(sv, &req);
    send_masked_frame(sv[1], 0x01, NULL, 0);
    send_masked_frame(sv[1], 0x00, NULL, 0);
    send_masked_frame(sv[1], 0x80, (const uint8_t *)"x", 1);
    cwist_ws_frame *frame = cwist_websocket_receive(ws);
    assert(frame != NULL && frame->opcode == CWIST_WS_FRAME_TEXT);
    assert(frame->payload_len == 1 && frame->payload[0] == 'x');
    cwist_websocket_frame_destroy(frame);
    send_masked_frame(sv[1], 0x01, NULL, 0);
    send_masked_frame(sv[1], 0x80, NULL, 0);
    frame = cwist_websocket_receive(ws);
    assert(frame != NULL && frame->opcode == CWIST_WS_FRAME_TEXT);
    assert(frame->payload_len == 0);
    assert(frame->payload != NULL && frame->payload[0] == '\0');
    cwist_websocket_frame_destroy(frame);
    cwist_websocket_destroy(ws);
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    ws = upgrade_for_frames(sv, &req);
    send_masked_frame(sv[1], 0x01, (const uint8_t *)"a", 1);
    send_masked_frame(sv[1], 0x81, (const uint8_t *)"b", 1);
    assert(cwist_websocket_receive(ws) == NULL);
    cwist_websocket_destroy(ws);
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);

    const uint8_t fragmented_control[] = {0x08, 0x09, 0x0A};
    for (size_t i = 0; i < sizeof(fragmented_control); i++) {
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        ws = upgrade_for_frames(sv, &req);
        send_masked_frame(sv[1], fragmented_control[i], (const uint8_t *)"x", 1);
        assert(cwist_websocket_receive(ws) == NULL);
        cwist_websocket_destroy(ws);
        cwist_http_request_destroy(req);
        close(sv[0]);
        close(sv[1]);
    }

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    ws = upgrade_for_frames(sv, &req);
    send_masked_frame(sv[1], 0x01, (const uint8_t *)"a", 1);
    send_masked_frame(sv[1], 0x89, (const uint8_t *)"p", 1);
    frame = cwist_websocket_receive(ws);
    assert(frame != NULL && frame->opcode == CWIST_WS_FRAME_PING);
    cwist_websocket_frame_destroy(frame);
    send_masked_frame(sv[1], 0x80, (const uint8_t *)"b", 1);
    frame = cwist_websocket_receive(ws);
    assert(frame != NULL && frame->opcode == CWIST_WS_FRAME_TEXT);
    assert(frame->payload_len == 2 && memcmp(frame->payload, "ab", 2) == 0);
    cwist_websocket_frame_destroy(frame);
    cwist_websocket_destroy(ws);
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);
    printf("WebSocket blocking fragmentation state tests passed.\n");
}

/* Read one unmasked server frame from @p fd. */
static void read_server_frame(int fd, uint8_t *head0, uint8_t *payload, size_t cap, size_t *len) {
    uint8_t head[2];
    assert(read(fd, head, 2) == 2);
    assert((head[1] & 0x80) == 0); /* server frames are not masked */
    size_t plen = head[1] & 0x7f;
    if (plen == 126) {
        uint8_t ext[2];
        assert(read(fd, ext, 2) == 2);
        plen = (size_t)ext[0] << 8 | ext[1];
    }
    assert(plen <= cap);
    size_t got = 0;
    while (got < plen) {
        ssize_t n = read(fd, payload + got, plen - got);
        assert(n > 0);
        got += (size_t)n;
    }
    *head0 = head[0];
    *len = plen;
}

static bool fd_has_pending_bytes(int fd) {
    int flags = fcntl(fd, F_GETFL);
    assert(fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
    uint8_t byte;
    ssize_t n = read(fd, &byte, 1);
    bool pending = n > 0;
    assert(pending || errno == EAGAIN || errno == EWOULDBLOCK);
    assert(fcntl(fd, F_SETFL, flags) == 0);
    return pending;
}

static void test_websocket_send_fragments(void) {
    int sv[2];
    cwist_http_request *req;
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    cwist_websocket *ws = upgrade_for_frames(sv, &req);

    uint8_t head0;
    uint8_t payload[512];
    size_t len;

    /* Multi-fragment TEXT: first keeps the opcode, the rest are CONTINUATION,
     * only the last has FIN. The middle fragment splits a UTF-8 sequence. */
    const char *text = "caf\xc3\xa9!";
    cwist_ws_fragment parts[] = {
        {(const uint8_t *)text, 4}, {(const uint8_t *)text + 4, 0}, {(const uint8_t *)text + 4, 2}};
    assert(cwist_websocket_send_fragments(ws, CWIST_WS_FRAME_TEXT, parts, 3) == 0);
    read_server_frame(sv[1], &head0, payload, sizeof(payload), &len);
    assert(head0 == 0x01 && len == 4 && memcmp(payload, "caf\xc3", 4) == 0);
    read_server_frame(sv[1], &head0, payload, sizeof(payload), &len);
    assert(head0 == 0x00 && len == 0);
    read_server_frame(sv[1], &head0, payload, sizeof(payload), &len);
    assert(head0 == 0x80 && len == 2 && memcmp(payload, "\xa9!", 2) == 0);

    /* BINARY keeps its opcode; a 300-byte fragment uses the 16-bit length. */
    uint8_t big[300];
    for (size_t i = 0; i < sizeof(big); i++) big[i] = (uint8_t)i;
    cwist_ws_fragment bin[] = {{big, 300}, {big, 1}};
    assert(cwist_websocket_send_fragments(ws, CWIST_WS_FRAME_BINARY, bin, 2) == 0);
    read_server_frame(sv[1], &head0, payload, sizeof(payload), &len);
    assert(head0 == 0x02 && len == 300 && memcmp(payload, big, 300) == 0);
    read_server_frame(sv[1], &head0, payload, sizeof(payload), &len);
    assert(head0 == 0x80 && len == 1 && payload[0] == 0);

    /* One fragment is an ordinary FIN frame; zero fragments send an empty message. */
    assert(cwist_websocket_send_fragments(ws, CWIST_WS_FRAME_BINARY, bin + 1, 1) == 0);
    read_server_frame(sv[1], &head0, payload, sizeof(payload), &len);
    assert(head0 == 0x82 && len == 1);
    assert(cwist_websocket_send_fragments(ws, CWIST_WS_FRAME_TEXT, NULL, 0) == 0);
    read_server_frame(sv[1], &head0, payload, sizeof(payload), &len);
    assert(head0 == 0x81 && len == 0);

    /* Invalid sequencing and arguments are rejected before anything is written. */
    assert(cwist_websocket_send_fragments(NULL, CWIST_WS_FRAME_TEXT, parts, 3) == -1);
    assert(cwist_websocket_send_fragments(ws, CWIST_WS_FRAME_CONTINUATION, parts, 3) == -1);
    assert(cwist_websocket_send_fragments(ws, CWIST_WS_FRAME_PING, parts, 1) == -1);
    assert(cwist_websocket_send_fragments(ws, CWIST_WS_FRAME_CLOSE, NULL, 0) == -1);
    assert(cwist_websocket_send_fragments(ws, (cwist_ws_opcode_t)0x3, parts, 1) == -1);
    assert(cwist_websocket_send_fragments(ws, CWIST_WS_FRAME_TEXT, NULL, 2) == -1);
    cwist_ws_fragment bad[] = {{(const uint8_t *)"ok", 2}, {NULL, 5}};
    assert(cwist_websocket_send_fragments(ws, CWIST_WS_FRAME_BINARY, bad, 2) == -1);
    assert(!fd_has_pending_bytes(sv[1]));

    /* A peer that reassembles the frames gets the original message back. */
    int peer[2];
    cwist_http_request *peer_req;
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, peer) == 0);
    cwist_websocket *receiver = upgrade_for_frames(peer, &peer_req);
    assert(cwist_websocket_send_fragments(ws, CWIST_WS_FRAME_TEXT, parts, 3) == 0);
    for (int i = 0; i < 3; i++) {
        read_server_frame(sv[1], &head0, payload, sizeof(payload), &len);
        send_masked_frame(peer[1], head0, payload, len);
        if (i == 1) send_masked_frame(peer[1], 0x89, (const uint8_t *)"p", 1);
    }
    cwist_ws_frame *frame = cwist_websocket_receive(receiver);
    assert(frame && frame->opcode == CWIST_WS_FRAME_PING);
    cwist_websocket_frame_destroy(frame);
    frame = cwist_websocket_receive(receiver);
    assert(frame && frame->opcode == CWIST_WS_FRAME_TEXT && frame->fin);
    assert(frame->payload_len == 6 && memcmp(frame->payload, text, 6) == 0);
    cwist_websocket_frame_destroy(frame);
    cwist_websocket_destroy(receiver);
    cwist_http_request_destroy(peer_req);
    close(peer[0]);
    close(peer[1]);

    /* Send failures are reported, and a closed wrapper refuses to send. */
    close(sv[1]);
    assert(cwist_websocket_send_fragments(ws, CWIST_WS_FRAME_BINARY, bin, 2) == -1);
    ws->is_closed = true;
    assert(cwist_websocket_send_fragments(ws, CWIST_WS_FRAME_BINARY, bin, 2) == -1);

    cwist_websocket_destroy(ws);
    cwist_http_request_destroy(req);
    close(sv[0]);
    printf("WebSocket fragmented send tests passed.\n");
}

static void test_websocket_sequenced(void) {
    printf("Testing WebSocket sequenced send/receive...\n");

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_header_add(&req->headers, "Connection", "Upgrade");
    cwist_http_header_add(&req->headers, "Upgrade", "websocket");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Version", "13");

    cwist_websocket *ws = cwist_websocket_upgrade(req, sv[0]);
    assert(ws != NULL);

    char response_buf[1024];
    ssize_t nbytes = read(sv[1], response_buf, sizeof(response_buf) - 1);
    assert(nbytes > 0);
    response_buf[nbytes] = '\0';
    assert(strstr(response_buf, "101 Switching Protocols") != NULL);

    const char *message = "CWIST-sequenced-websocket-message";
    size_t msg_len = strlen(message);
    assert(cwist_websocket_send_sequenced(ws, (const uint8_t *)message, msg_len, 8) == 0);

    /* Read frames from sv[1] and verify they carry sequence chunks. */
    size_t total_payload = 0;
    for (int i = 0; i < 16; i++) {
        uint8_t head[2];
        assert(read(sv[1], head, 2) == 2);
        assert(head[0] == 0x82); /* FIN binary, server does not mask */
        assert((head[1] & 0x80) == 0);
        uint8_t plen = head[1] & 0x7f;
        uint8_t payload[128];
        assert(read(sv[1], payload, plen) == plen);
        cwist_seq_chunk_t chunk;
        assert(cwist_seq_chunk_parse(payload, plen, &chunk));
        assert(chunk.total > 1 || chunk.seq == 1);
        total_payload += chunk.payload_len;
        if (chunk.seq == chunk.total) break;
    }
    assert(total_payload == msg_len);

    /* Now test receive_sequenced: send masked binary frames out of order. */
    cwist_seq_message_t msg;
    assert(cwist_seq_split((const uint8_t *)"hello cwist", 11, 4, &msg));
    assert(msg.count == 3);
    /* Send chunks 2, 0, 1 (out of order). */
    send_masked_binary_frame(sv[1], msg.chunks[1], msg.chunk_lens[1]);
    send_masked_binary_frame(sv[1], msg.chunks[0], msg.chunk_lens[0]);
    send_masked_binary_frame(sv[1], msg.chunks[2], msg.chunk_lens[2]);

    size_t received_len = 0;
    uint8_t *received = cwist_websocket_receive_sequenced(ws, &received_len);
    assert(received != NULL);
    assert(received_len == 11);
    assert(memcmp(received, "hello cwist", 11) == 0);

    cwist_free(received);
    cwist_seq_message_free(&msg);
    cwist_websocket_destroy(ws);
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);
    printf("WebSocket sequenced test passed.\n");
}

static void test_frame_validation(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    cwist_http_request *req;
    cwist_websocket *ws = upgrade_for_frames(sv, &req);
    uint8_t oversized[126] = {0};
    const uint8_t controls[] = {CWIST_WS_FRAME_CLOSE, CWIST_WS_FRAME_PING, CWIST_WS_FRAME_PONG};
    assert(cwist_websocket_send(ws, 0x03, NULL, 0) == -1);
    assert(cwist_websocket_send(ws, 0x0B, NULL, 0) == -1);
    for (size_t i = 0; i < sizeof(controls); i++)
        assert(cwist_websocket_send(ws, controls[i], oversized, sizeof(oversized)) == -1);
    int flags = fcntl(sv[1], F_GETFL, 0);
    assert(flags >= 0 && fcntl(sv[1], F_SETFL, flags | O_NONBLOCK) == 0);
    uint8_t byte;
    assert(recv(sv[1], &byte, 1, 0) == -1 && errno == EAGAIN);
    cwist_websocket_destroy(ws);
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);

    const uint8_t bad999[] = {0x03, 0xE7};
    const uint8_t bad1005[] = {0x03, 0xED};
    const uint8_t bad_utf8[] = {0x03, 0xE8, 0xC0, 0xAF};
    const uint8_t *invalid[] = {bad999, bad1005, bad_utf8};
    const size_t invalid_len[] = {sizeof(bad999), sizeof(bad1005), sizeof(bad_utf8)};
    for (size_t i = 0; i < 3; i++) {
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        ws = upgrade_for_frames(sv, &req);
        send_masked_frame(sv[1], 0x88, invalid[i], invalid_len[i]);
        assert(cwist_websocket_receive(ws) == NULL);
        cwist_websocket_destroy(ws);
        cwist_http_request_destroy(req);
        close(sv[0]);
        close(sv[1]);
    }
    for (size_t i = 0; i < 2; i++) {
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        ws = upgrade_for_frames(sv, &req);
        send_masked_extended_frame(sv[1], 0x81, (const uint8_t *)"x", 1, i == 0 ? 126 : 127);
        assert(cwist_websocket_receive(ws) == NULL);
        uint8_t close_frame[4];
        assert(read(sv[1], close_frame, sizeof(close_frame)) == (ssize_t)sizeof(close_frame));
        const uint8_t expected[] = {0x88, 0x02, 0x03, 0xEA};
        assert(memcmp(close_frame, expected, sizeof(expected)) == 0);
        cwist_websocket_destroy(ws);
        cwist_http_request_destroy(req);
        close(sv[0]);
        close(sv[1]);
    }

    const uint8_t bad_text[] = {0xC0, 0xAF};
    for (size_t fragmented = 0; fragmented < 2; fragmented++) {
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        ws = upgrade_for_frames(sv, &req);
        if (fragmented) {
            send_masked_frame(sv[1], 0x01, bad_text, 1);
            send_masked_frame(sv[1], 0x80, bad_text + 1, 1);
        } else {
            send_masked_frame(sv[1], 0x81, bad_text, sizeof(bad_text));
        }
        assert(cwist_websocket_receive(ws) == NULL);
        uint8_t close_frame[4];
        assert(read(sv[1], close_frame, sizeof(close_frame)) == (ssize_t)sizeof(close_frame));
        const uint8_t expected[] = {0x88, 0x02, 0x03, 0xEF};
        assert(memcmp(close_frame, expected, sizeof(expected)) == 0);
        cwist_websocket_destroy(ws);
        cwist_http_request_destroy(req);
        close(sv[0]);
        close(sv[1]);
    }

    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    ws = upgrade_for_frames(sv, &req);
    uint8_t boundary[126];
    memset(boundary, 'v', sizeof(boundary));
    send_masked_extended_frame(sv[1], 0x81, boundary, sizeof(boundary), 126);
    cwist_ws_frame *frame = cwist_websocket_receive(ws);
    assert(frame && frame->opcode == CWIST_WS_FRAME_TEXT && frame->payload_len == sizeof(boundary));
    assert(memcmp(frame->payload, boundary, sizeof(boundary)) == 0);
    cwist_websocket_frame_destroy(frame);
    cwist_websocket_destroy(ws);
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);
    puts("WebSocket frame validation tests passed.");
}

/* Write raw bytes from another thread after a delay, so the receiver sees
 * them in a later read than what was already queued. */
typedef struct {
    int fd;
    const uint8_t *data;
    size_t len;
} delayed_write_t;

static void *delayed_write_main(void *arg) {
    delayed_write_t *w = (delayed_write_t *)arg;
    usleep(100000);
    assert(write(w->fd, w->data, w->len) == (ssize_t)w->len);
    return NULL;
}

static void expect_close_1007(int fd) {
    uint8_t head0, body[8];
    size_t len;
    read_server_frame(fd, &head0, body, sizeof(body), &len);
    assert(head0 == 0x88 && len == 2 && body[0] == 0x03 && body[1] == 0xEF);
}

/* RFC 6455 section 8.1: invalid UTF-8 in a text message fails the
 * connection as soon as it arrives, not at the end of the message. */
static void test_utf8_fail_fast(void) {
    int sv[2];
    cwist_http_request *req;
    cwist_websocket *ws;
    /* alarm() turns a receive that waits for the rest of the message into
     * a test failure instead of a hang. */
    alarm(10);

    /* 1. Invalid fragment of a fragmented message; the final fragment never
     *    comes. */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    ws = upgrade_for_frames(sv, &req);
    static const uint8_t kosme[] = {0xce, 0xba, 0xe1, 0xbd, 0xb9, 0xcf, 0x83, 0xce, 0xbc, 0xce, 0xb5};
    static const uint8_t bad_cont[] = {0xf4, 0x90, 0x80, 0x80}; /* above U+10FFFF */
    send_masked_frame(sv[1], 0x01, kosme, sizeof(kosme));
    send_masked_frame(sv[1], 0x00, bad_cont, sizeof(bad_cont));
    assert(cwist_websocket_receive(ws) == NULL);
    assert(ws->is_closed);
    expect_close_1007(sv[1]);
    cwist_websocket_destroy(ws);
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);

    /* 2. Invalid byte inside a frame whose remaining payload never comes. */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    ws = upgrade_for_frames(sv, &req);
    uint8_t partial[2 + 4 + 3];
    partial[0] = 0x81;
    partial[1] = 0x80 | 20; /* announces 20 payload bytes, sends 3 */
    static const uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    memcpy(partial + 2, mask, 4);
    static const uint8_t head_bytes[3] = {'o', 'k', 0xff};
    for (size_t i = 0; i < 3; i++) partial[6 + i] = head_bytes[i] ^ mask[i % 4];
    assert(write(sv[1], partial, sizeof(partial)) == (ssize_t)sizeof(partial));
    assert(cwist_websocket_receive(ws) == NULL);
    expect_close_1007(sv[1]);
    cwist_websocket_destroy(ws);
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);

    /* 3. A valid sequence split across fragments is accepted. */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    ws = upgrade_for_frames(sv, &req);
    static const uint8_t euro_a[] = {0xe2, 0x82};
    static const uint8_t euro_b[] = {0xac};
    send_masked_frame(sv[1], 0x01, euro_a, sizeof(euro_a));
    send_masked_frame(sv[1], 0x80, euro_b, sizeof(euro_b));
    cwist_ws_frame *frame = cwist_websocket_receive(ws);
    assert(frame && frame->opcode == CWIST_WS_FRAME_TEXT && frame->payload_len == 3);
    assert(memcmp(frame->payload, "\xe2\x82\xac", 3) == 0);
    cwist_websocket_frame_destroy(frame);
    cwist_websocket_destroy(ws);
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);

    /* 4. A valid sequence split across reads of one frame is accepted. */
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    ws = upgrade_for_frames(sv, &req);
    uint8_t whole[2 + 4 + 3];
    whole[0] = 0x81;
    whole[1] = 0x80 | 3;
    memcpy(whole + 2, mask, 4);
    static const uint8_t euro[3] = {0xe2, 0x82, 0xac};
    for (size_t i = 0; i < 3; i++) whole[6 + i] = euro[i] ^ mask[i % 4];
    assert(write(sv[1], whole, 7) == 7); /* header, mask and 0xe2 */
    delayed_write_t rest = {.fd = sv[1], .data = whole + 7, .len = 2};
    pthread_t writer;
    assert(pthread_create(&writer, NULL, delayed_write_main, &rest) == 0);
    frame = cwist_websocket_receive(ws);
    assert(pthread_join(writer, NULL) == 0);
    assert(frame && frame->opcode == CWIST_WS_FRAME_TEXT && frame->payload_len == 3);
    assert(memcmp(frame->payload, euro, 3) == 0);
    cwist_websocket_frame_destroy(frame);
    cwist_websocket_destroy(ws);
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);

    alarm(0);
    puts("WebSocket UTF-8 fail-fast tests passed.");
}

static void test_repeated_connection_and_unmasked_close(void) {
    /* #1485: repeated Connection headers in forward order ("Upgrade" then "keep-alive"). */
    const char *raw_req = "GET /ws HTTP/1.1\r\n"
                          "Host: localhost\r\n"
                          "Connection: Upgrade\r\n"
                          "Connection: keep-alive\r\n"
                          "Upgrade: websocket\r\n"
                          "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                          "Sec-WebSocket-Version: 13\r\n\r\n";
    cwist_http_request *req = cwist_http_parse_request(raw_req);
    cwist_http_response *res = cwist_http_response_create();
    assert(req && res);
    assert(cwist_websocket_upgrade_response(req, res) == true);
    assert(res->status_code == CWIST_HTTP_SWITCHING_PROTOCOLS);
    cwist_http_response_destroy(res);

    /* #1486: unmasked client frame MUST close connection with 1002 and set is_closed. */
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    cwist_websocket *ws = cwist_websocket_upgrade(req, sv[0]);
    assert(ws != NULL);
    /* Drain the 101 Switching Protocols handshake response written by upgrade(). */
    char hs_buf[1024] = {0};
    size_t hs_len = 0;
    while (hs_len < sizeof(hs_buf) - 1) {
        ssize_t n = read(sv[1], hs_buf + hs_len, sizeof(hs_buf) - 1 - hs_len);
        assert(n > 0);
        hs_len += (size_t)n;
        hs_buf[hs_len] = '\0';
        if (strstr(hs_buf, "\r\n\r\n")) break;
    }

    uint8_t unmasked_text[2] = {0x81, 0x00}; /* FIN=1, TEXT, MASK=0, len=0 */
    assert(write(sv[1], unmasked_text, sizeof(unmasked_text)) == sizeof(unmasked_text));
    cwist_ws_frame *frame = cwist_websocket_receive(ws);
    assert(frame == NULL);
    assert(ws->is_closed == true);

    uint8_t close_reply[4] = {0};
    assert(read(sv[1], close_reply, sizeof(close_reply)) == 4);
    assert((close_reply[0] & 0x0F) == CWIST_WS_FRAME_CLOSE);
    assert(close_reply[1] == 2 && close_reply[2] == 0x03 && close_reply[3] == 0xEA);

    cwist_websocket_destroy(ws);
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);
    puts("WebSocket repeated Connection and unmasked 1002 close tests passed.");
}

/* --- RFC 7692 permessage-deflate ------------------------------------------ */

static void zlib_compress_msg(const uint8_t *in, size_t len, uint8_t *out, size_t *out_len) {
    z_stream z;
    memset(&z, 0, sizeof(z));
    assert(deflateInit2(&z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    z.next_in = (Bytef *)in;
    z.avail_in = (uInt)len;
    z.next_out = out;
    z.avail_out = (uInt)*out_len;
    assert(deflate(&z, Z_SYNC_FLUSH) == Z_OK);
    *out_len -= z.avail_out;
    assert(*out_len >= 4);
    assert(out[*out_len - 4] == 0x00 && out[*out_len - 3] == 0x00 &&
           out[*out_len - 2] == 0xff && out[*out_len - 1] == 0xff);
    *out_len -= 4;
    deflateEnd(&z);
}

static size_t zlib_decompress_msg(const uint8_t *in, size_t len, uint8_t *out, size_t cap) {
    z_stream z;
    memset(&z, 0, sizeof(z));
    assert(inflateInit2(&z, -15) == Z_OK);
    uint8_t *tmp = (uint8_t *)cwist_alloc(len + 4);
    assert(tmp);
    memcpy(tmp, in, len);
    tmp[len] = 0x00;
    tmp[len + 1] = 0x00;
    tmp[len + 2] = 0xff;
    tmp[len + 3] = 0xff;
    z.next_in = tmp;
    z.avail_in = (uInt)(len + 4);
    z.next_out = out;
    z.avail_out = (uInt)cap;
    int rc = inflate(&z, Z_SYNC_FLUSH);
    assert(rc == Z_OK || rc == Z_BUF_ERROR || rc == Z_STREAM_END);
    size_t got = cap - z.avail_out;
    cwist_free(tmp);
    inflateEnd(&z);
    return got;
}

static cwist_websocket *upgrade_deflate(int sv[2], cwist_http_request **out_req) {
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_header_add(&req->headers, "Connection", "Upgrade");
    cwist_http_header_add(&req->headers, "Upgrade", "websocket");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Version", "13");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Extensions",
                          "permessage-deflate; client_max_window_bits");
    req->client_fd = sv[0];
    cwist_websocket *ws = cwist_websocket_upgrade(req, sv[0]);
    assert(ws != NULL);

    char hs[1024];
    size_t hs_len = 0;
    while (hs_len < sizeof(hs) - 1) {
        ssize_t n = read(sv[1], hs + hs_len, sizeof(hs) - 1 - hs_len);
        assert(n > 0);
        hs_len += (size_t)n;
        hs[hs_len] = '\0';
        if (strstr(hs, "\r\n\r\n")) break;
    }
    assert(strstr(hs, "Sec-WebSocket-Extensions: permessage-deflate") != NULL);
    *out_req = req;
    return ws;
}

static void read_exact_fd(int fd, uint8_t *buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, buf + got, len - got);
        assert(n > 0);
        got += (size_t)n;
    }
}

static void test_permessage_deflate(void) {
    printf("Testing RFC 7692 permessage-deflate...\n");

    /* At least ws_deflate_min_bytes() (128) and compressible, so the server
     * sends it compressed (#1587). */
    const char *msg =
        "Hello, permessage-deflate! Hello, permessage-deflate! Hello, permessage-deflate! "
        "Hello, permessage-deflate! Hello, permessage-deflate! Hello, permessage-deflate!";
    size_t msg_len = strlen(msg);

    {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        cwist_http_request *req;
        cwist_websocket *ws = upgrade_deflate(sv, &req);

        /* Server -> client: the echoed message must carry RSV1 and decompress. */
        assert(cwist_websocket_send(ws, CWIST_WS_FRAME_TEXT, (const uint8_t *)msg, msg_len) == 0);
        uint8_t head[2];
        read_exact_fd(sv[1], head, 2);
        assert(head[0] == 0xC1); /* FIN|RSV1|TEXT */
        assert((head[1] & 0x80) == 0); /* server frames are unmasked */
        size_t plen = head[1] & 0x7F;
        assert(plen < 126);
        uint8_t payload[256];
        read_exact_fd(sv[1], payload, plen);
        uint8_t out[256];
        size_t got = zlib_decompress_msg(payload, plen, out, sizeof(out));
        assert(got == msg_len && memcmp(out, msg, got) == 0);

        /* Client -> server: a compressed frame is reassembled and decoded. */
        uint8_t cbuf[256];
        size_t clen = sizeof(cbuf);
        zlib_compress_msg((const uint8_t *)msg, msg_len, cbuf, &clen);
        send_masked_frame(sv[1], 0xC1, cbuf, clen); /* FIN|RSV1|TEXT */
        cwist_ws_frame *frame = cwist_websocket_receive(ws);
        assert(frame != NULL && frame->opcode == CWIST_WS_FRAME_TEXT);
        assert(frame->payload_len == msg_len && memcmp(frame->payload, msg, msg_len) == 0);
        cwist_websocket_frame_destroy(frame);

        /* Compressed fragmented message: RSV1 only on the first fragment. */
        size_t half = clen / 2;
        send_masked_frame(sv[1], 0x41, cbuf, half);             /* FIN=0|RSV1|TEXT */
        send_masked_frame(sv[1], 0x80, cbuf + half, clen - half); /* FIN=1|CONTINUATION */
        frame = cwist_websocket_receive(ws);
        assert(frame != NULL && frame->opcode == CWIST_WS_FRAME_TEXT);
        assert(frame->payload_len == msg_len && memcmp(frame->payload, msg, msg_len) == 0);
        cwist_websocket_frame_destroy(frame);

        cwist_websocket_destroy(ws);
        cwist_http_request_destroy(req);
        close(sv[0]);
        close(sv[1]);
    }

    {
        /* RSV1 is a protocol error when the extension was not negotiated. */
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        cwist_http_request *req;
        cwist_websocket *ws = upgrade_for_frames(sv, &req);
        send_masked_frame(sv[1], 0xC1, (const uint8_t *)"x", 1);
        assert(cwist_websocket_receive(ws) == NULL);
        cwist_websocket_destroy(ws);
        cwist_http_request_destroy(req);
        close(sv[0]);
        close(sv[1]);
    }

    printf("RFC 7692 permessage-deflate test passed.\n");
}

/* #1510: each protocol-error path in the blocking receive sends a Close with
 * the matching code, marks the connection closed (so send fails afterwards)
 * and drops the half-built message. */
static void test_protocol_errors_close(void) {
    printf("Testing blocking protocol-error paths send Close...\n");
    struct {
        const char *name;
        uint8_t raw[32];
        size_t raw_len;
        uint16_t code;
    } cases[] = {
        {"oversize data frame", {0x82, 0xFF, 0, 0, 0, 0, 0x01, 0, 0, 0x01, 1, 2, 3, 4}, 14, 1009},
        /* RFC 6455 section 5.2: the most significant bit of a 64-bit length
         * MUST be 0; a protocol error (1002), not a size one. Ported from
         * websockets/ws receiver.test.js (payload length > 2^53 - 1). */
        {"64-bit length with the top bit set",
         {0x82, 0xFF, 0x80, 0, 0, 0, 0, 0, 0, 0x01, 1, 2, 3, 4}, 14, 1002},
        {"control frame 126B", {0x89, 0xFE, 0x00, 0x7E, 1, 2, 3, 4}, 8, 1002},
        {"fragmented PING", {0x09, 0x80, 1, 2, 3, 4}, 6, 1002},
        {"continuation without start (FIN=1)", {0x80, 0x80, 1, 2, 3, 4}, 6, 1002},
        {"continuation without start (FIN=0)", {0x00, 0x80, 1, 2, 3, 4}, 6, 1002},
        /* FIN=0 TEXT, then a new FIN=0 BINARY while it is open. */
        {"data frame during fragmented message (FIN=0)",
         {0x01, 0x80, 1, 2, 3, 4, 0x02, 0x80, 1, 2, 3, 4}, 12, 1002},
        /* FIN=0 TEXT, then a new FIN=1 BINARY while it is open. */
        {"data frame during fragmented message (FIN=1)",
         {0x01, 0x80, 1, 2, 3, 4, 0x82, 0x80, 1, 2, 3, 4}, 12, 1002},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        cwist_http_request *req;
        cwist_websocket *ws = upgrade_for_frames(sv, &req);
        assert(write(sv[1], cases[i].raw, cases[i].raw_len) == (ssize_t)cases[i].raw_len);
        assert(cwist_websocket_receive(ws) == NULL);
        assert(ws->is_closed);
        assert(ws->frag_buf == NULL && ws->frag_len == 0);
        uint8_t head[4];
        read_exact_fd(sv[1], head, 4);
        if (head[0] != 0x88 || head[1] != 2 ||
            ((uint16_t)(head[2] << 8) | head[3]) != cases[i].code) {
            fprintf(stderr, "%s: got %02x %02x %02x %02x\n", cases[i].name, head[0], head[1],
                    head[2], head[3]);
            assert(0);
        }
        assert(cwist_websocket_send(ws, CWIST_WS_FRAME_TEXT, (const uint8_t *)"x", 1) == -1);
        assert(cwist_websocket_receive(ws) == NULL);
        cwist_websocket_destroy(ws);
        cwist_http_request_destroy(req);
        close(sv[0]);
        close(sv[1]);
        printf("  %s -> Close %u\n", cases[i].name, cases[i].code);
    }
}

/* #1506: inflated messages are capped at CWIST_WS_MAX_INFLATED_BYTES
 * (default 4 MiB), far below the 64 MiB wire cap: a few KB of DEFLATE that
 * expands past it closes with 1009 instead of allocating the whole thing. */
static void test_permessage_deflate_inflate_cap(void) {
    printf("Testing permessage-deflate inflated-size cap...\n");
    const size_t cap = 4u * 1024u * 1024u;
    uint8_t *plain = (uint8_t *)cwist_alloc(cap + 1);
    assert(plain);
    memset(plain, 'A', cap + 1);
    uint8_t *cbuf = (uint8_t *)cwist_alloc(65536);
    assert(cbuf);

    for (int over = 0; over <= 1; over++) {
        size_t n = cap + (size_t)over;
        size_t clen = 65536;
        zlib_compress_msg(plain, n, cbuf, &clen);
        assert(clen < 65536);
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        cwist_http_request *req;
        cwist_websocket *ws = upgrade_deflate(sv, &req);
        send_masked_extended_frame(sv[1], 0xC2, cbuf, clen, 126); /* FIN|RSV1|BINARY */
        cwist_ws_frame *frame = cwist_websocket_receive(ws);
        if (!over) {
            assert(frame && frame->payload_len == cap);
            assert(frame->payload[0] == 'A' && frame->payload[cap - 1] == 'A');
            assert(frame->payload[cap] == '\0');
            cwist_websocket_frame_destroy(frame);
            assert(!ws->is_closed);
        } else {
            assert(frame == NULL && ws->is_closed);
            uint8_t head[4];
            read_exact_fd(sv[1], head, 4);
            assert(head[0] == 0x88 && head[1] == 2 && head[2] == 0x03 && head[3] == 0xF1);
        }
        printf("  %zu-byte message from %zu wire bytes -> %s\n", n, clen,
               over ? "Close 1009" : "delivered");
        cwist_websocket_destroy(ws);
        cwist_http_request_destroy(req);
        close(sv[0]);
        close(sv[1]);
    }
    cwist_free(cbuf);
    cwist_free(plain);
}

static cwist_http_request *deflate_request(int fd) {
    cwist_http_request *req = cwist_http_request_create();
    assert(req);
    cwist_http_header_add(&req->headers, "Connection", "Upgrade");
    cwist_http_header_add(&req->headers, "Upgrade", "websocket");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Key", "dGhlIHNhbXBsZSBub25jZQ==");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Version", "13");
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Extensions", "permessage-deflate");
    req->client_fd = fd;
    return req;
}

/* Run cwist_websocket_upgrade_response() for @p fd; true when the 101
 * advertises permessage-deflate. */
static bool response_advertises_deflate(int fd) {
    cwist_http_request *req = deflate_request(fd);
    cwist_http_response *res = cwist_http_response_create();
    assert(res);
    assert(cwist_websocket_upgrade_response(req, res));
    bool adv = cwist_http_header_get(res->headers, "Sec-WebSocket-Extensions") != NULL;
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    return adv;
}

/* #1591: RFC 7692 sections 7.1.2.1 and 7.1.2.2 define the window bits as a
 * decimal integer without leading zeroes; section 7 says to decline an offer
 * with an invalid value. */
static void test_deflate_window_bits_leading_zero(void) {
    printf("Testing permessage-deflate window bits with a leading zero...\n");
    static const struct {
        const char *offer;
        bool accepted;
    } cases[] = {
        {"permessage-deflate; server_max_window_bits=9", true},
        {"permessage-deflate; server_max_window_bits=15", true},
        {"permessage-deflate; client_max_window_bits=8", true},
        {"permessage-deflate; server_max_window_bits=\"10\"", true},
        {"permessage-deflate; server_max_window_bits=09", false},
        {"permessage-deflate; client_max_window_bits=08", false},
        {"permessage-deflate; server_max_window_bits=\"09\"", false},
        {"permessage-deflate; client_max_window_bits=\"08\"", false},
        {"permessage-deflate; server_max_window_bits=010", false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        cwist_http_request *req = cwist_http_request_create();
        assert(req);
        cwist_http_header_add(&req->headers, "Sec-WebSocket-Extensions", cases[i].offer);
        ws_deflate_negotiation neg;
        ws_deflate_negotiate_request(req, &neg);
        if (neg.enabled != cases[i].accepted) {
            fprintf(stderr, "%s: enabled=%d\n", cases[i].offer, neg.enabled);
            assert(0);
        }
        cwist_http_request_destroy(req);
    }
}

/* #1507: the handshake-to-connection deflate hand-off. */
static void test_deflate_pending_handoff(void) {
    printf("Testing permessage-deflate pending hand-off...\n");
    signal(SIGPIPE, SIG_IGN);
    size_t base = ws_deflate_pending_count();

    /* No duplicates: fd A and fd A+1024 share a home slot. After A's entry
     * is taken, storing B again must overwrite B's entry, not add one. */
    const int a = 70001, b = 70001 + 1024;
    assert(response_advertises_deflate(a));
    assert(response_advertises_deflate(b));
    assert(ws_deflate_pending_count() == base + 2);
    assert(ws_deflate_pending_take(a, NULL));
    assert(response_advertises_deflate(b));
    assert(ws_deflate_pending_count() == base + 1);
    ws_deflate_pending_clear(b);
    assert(ws_deflate_pending_count() == base);

    /* A failed 101 send on the blocking upgrade leaves nothing behind. */
    {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        close(sv[1]);
        cwist_http_request *req = deflate_request(sv[0]);
        assert(cwist_websocket_upgrade(req, sv[0]) == NULL);
        assert(ws_deflate_pending_count() == base);
        cwist_http_request_destroy(req);
        close(sv[0]);
    }

    /* Fill the table with entries that are never taken. */
    int filled = 0;
    for (int fd = 100000; ws_deflate_pending_count() < 1024; fd++, filled++)
        assert(response_advertises_deflate(fd));

    /* Full table: the 101 must not advertise an extension it cannot set up. */
    assert(!response_advertises_deflate(200000));
    assert(!ws_deflate_pending_take(200000, NULL));

    /* The blocking upgrade carries the decision itself, so it still works
     * end to end with a full table. */
    {
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        cwist_http_request *req;
        cwist_websocket *ws = upgrade_deflate(sv, &req);
        const char *msg = "deflate with a full table";
        uint8_t cbuf[256];
        size_t clen = sizeof(cbuf);
        zlib_compress_msg((const uint8_t *)msg, strlen(msg), cbuf, &clen);
        send_masked_frame(sv[1], 0xC1, cbuf, clen);
        cwist_ws_frame *frame = cwist_websocket_receive(ws);
        assert(frame && frame->payload_len == strlen(msg) &&
               memcmp(frame->payload, msg, strlen(msg)) == 0);
        cwist_websocket_frame_destroy(frame);
        cwist_websocket_destroy(ws);
        cwist_http_request_destroy(req);
        close(sv[0]);
        close(sv[1]);
    }

    for (int i = 0; i < filled; i++) ws_deflate_pending_clear(100000 + i);
    assert(ws_deflate_pending_count() == base);
    printf("permessage-deflate pending hand-off test passed.\n");
}

/* #1587: short and incompressible messages go out uncompressed (RFC 7692
 * section 6 lets the sender choose per message), and a connection holds no
 * zlib stream between messages. */
static void test_deflate_per_message_choice(void) {
    printf("Testing permessage-deflate per-message choice and stream pool...\n");
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    cwist_http_request *req;
    cwist_websocket *ws = upgrade_deflate(sv, &req);

    /* Short: RSV1 clear, payload as is. */
    assert(cwist_websocket_send(ws, CWIST_WS_FRAME_TEXT, (const uint8_t *)"hi", 2) == 0);
    uint8_t head[4];
    read_exact_fd(sv[1], head, 2);
    assert(head[0] == 0x81 && head[1] == 2);
    read_exact_fd(sv[1], head, 2);
    assert(memcmp(head, "hi", 2) == 0);

    /* Incompressible (pseudo-random) and above the threshold: RSV1 clear. */
    uint8_t noise[200];
    uint32_t x = 0x12345678u;
    for (size_t i = 0; i < sizeof(noise); i++) {
        x = x * 1103515245u + 12345u;
        noise[i] = (uint8_t)(x >> 16);
    }
    assert(cwist_websocket_send(ws, CWIST_WS_FRAME_BINARY, noise, sizeof(noise)) == 0);
    read_exact_fd(sv[1], head, 4);
    assert(head[0] == 0x82 && head[1] == 126);
    assert(((size_t)head[2] << 8 | head[3]) == sizeof(noise));
    uint8_t back[sizeof(noise)];
    read_exact_fd(sv[1], back, sizeof(back));
    assert(memcmp(back, noise, sizeof(noise)) == 0);

    /* Short fragmented message: the caller's fragments, uncompressed. */
    cwist_ws_fragment frags[2] = {{(const uint8_t *)"ab", 2}, {(const uint8_t *)"cd", 2}};
    assert(cwist_websocket_send_fragments(ws, CWIST_WS_FRAME_TEXT, frags, 2) == 0);
    uint8_t f[4];
    read_exact_fd(sv[1], f, 4);
    assert(f[0] == 0x01 && f[1] == 2 && f[2] == 'a' && f[3] == 'b');
    read_exact_fd(sv[1], f, 4);
    assert(f[0] == 0x80 && f[1] == 2 && f[2] == 'c' && f[3] == 'd');

    /* Fragment length sum overflowing SIZE_MAX must fail before allocating (#1727). */
    cwist_ws_fragment overflow_frags[2] = {{(const uint8_t *)"a", SIZE_MAX - 1},
                                           {(const uint8_t *)"b", 2}};
    assert(cwist_websocket_send_fragments(ws, CWIST_WS_FRAME_BINARY, overflow_frags, 2) == -1);

    cwist_websocket_destroy(ws);
    cwist_http_request_destroy(req);
    close(sv[0]);
    close(sv[1]);

    /* Idle connections with deflate negotiated hold no zlib streams. */
    size_t before = ws_deflate_pool_streams();
    enum { N = 32 };
    int pairs[N][2];
    cwist_http_request *reqs[N];
    cwist_websocket *conns[N];
    for (int i = 0; i < N; i++) {
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pairs[i]) == 0);
        conns[i] = upgrade_deflate(pairs[i], &reqs[i]);
    }
    assert(ws_deflate_pool_streams() == before);
    /* Each sends one compressed message; the streams come from the pool. */
    char big[300];
    memset(big, 'z', sizeof(big));
    for (int i = 0; i < N; i++) {
        assert(cwist_websocket_send(conns[i], CWIST_WS_FRAME_TEXT, (const uint8_t *)big,
                                    sizeof(big)) == 0);
        uint8_t h[2];
        read_exact_fd(pairs[i][1], h, 2);
        assert(h[0] == 0xC1 && h[1] < 126);
        uint8_t body[128];
        read_exact_fd(pairs[i][1], body, h[1]);
    }
    /* One thread compressing at a time needs one stream per window size. */
    assert(ws_deflate_pool_streams() <= before + 1);
    for (int i = 0; i < N; i++) {
        cwist_websocket_destroy(conns[i]);
        cwist_http_request_destroy(reqs[i]);
        close(pairs[i][0]);
        close(pairs[i][1]);
    }
    printf("  short/incompressible sent raw; %d idle connections hold %zu streams\n", N,
           ws_deflate_pool_streams() - before);
}

/* Run @p fn in a forked child (env knobs are cached once per process, so
 * these run before any other test touches them). */
static void run_forked(void (*fn)(void)) {
    fflush(stdout);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        fn();
        fflush(stdout);
        _exit(0);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* #1587: CWIST_WS_DEFLATE=0 turns the extension off process-wide. */
static void deflate_env_off_child(void) {
    setenv("CWIST_WS_DEFLATE", "0", 1);
    cwist_http_request *req = cwist_http_request_create();
    assert(req);
    cwist_http_header_add(&req->headers, "Sec-WebSocket-Extensions", "permessage-deflate");
    ws_deflate_negotiation neg;
    ws_deflate_negotiate_request(req, &neg);
    assert(!neg.enabled);
    cwist_http_request_destroy(req);
    printf("CWIST_WS_DEFLATE=0 declines permessage-deflate: ok\n");
}

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Read one unmasked server frame with a deadline; returns its first byte and
 * copies up to 125 payload bytes. */
static uint8_t read_server_frame_timed(int fd, uint8_t *payload, size_t *len) {
    struct pollfd p = {.fd = fd, .events = POLLIN};
    assert(poll(&p, 1, 10000) == 1);
    uint8_t h[2];
    read_exact_fd(fd, h, 2);
    assert((h[1] & 0x80) == 0 && (h[1] & 0x7f) < 126);
    *len = h[1] & 0x7f;
    read_exact_fd(fd, payload, *len);
    return h[0];
}

typedef struct {
    int fd;
    int64_t until_ms;
    int pongs;
} pong_client_t;

/* Client that answers every keepalive Ping until until_ms, then sends a
 * text frame "done". */
static void *pong_client(void *arg) {
    pong_client_t *c = (pong_client_t *)arg;
    while (mono_ms() < c->until_ms) {
        struct pollfd p = {.fd = c->fd, .events = POLLIN};
        int wait = (int)(c->until_ms - mono_ms());
        if (wait <= 0) break;
        if (poll(&p, 1, wait) != 1) continue;
        uint8_t payload[128];
        size_t len;
        uint8_t h0 = read_server_frame_timed(c->fd, payload, &len);
        assert(h0 == 0x89);
        send_masked_frame(c->fd, 0x8A, payload, len);
        c->pongs++;
    }
    send_masked_frame(c->fd, 0x81, (const uint8_t *)"done", 4);
    return NULL;
}

/* #1577: blocking reads end after the idle timeout, the keepalive Ping keeps
 * a live peer open past it, and a send to a peer that stopped reading gives
 * up after the send timeout. */
static void blocking_timeouts_child(void) {
    setenv("CWIST_WS_IDLE_TIMEOUT_SEC", "2", 1);
    setenv("CWIST_WS_PING_INTERVAL_SEC", "1", 1);
    setenv("CWIST_WS_SEND_TIMEOUT_SEC", "1", 1);
    signal(SIGPIPE, SIG_IGN);

    {
        /* Silent peer: Pings go out, then Close 1001, then receive ends. */
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        cwist_http_request *req;
        cwist_websocket *ws = upgrade_for_frames(sv, &req);
        int64_t t0 = mono_ms();
        assert(cwist_websocket_receive(ws) == NULL);
        int64_t took = mono_ms() - t0;
        assert(ws->is_closed);
        assert(took >= 1800 && took < 6000);
        int pings = 0;
        uint8_t payload[128];
        size_t len;
        uint8_t h0;
        while ((h0 = read_server_frame_timed(sv[1], payload, &len)) == 0x89) {
            assert(len == 15 && memcmp(payload, "cwist-keepalive", 15) == 0);
            pings++;
        }
        assert(pings >= 1);
        assert(h0 == 0x88 && len == 2 && payload[0] == 0x03 && payload[1] == 0xE9);
        cwist_websocket_destroy(ws);
        cwist_http_request_destroy(req);
        close(sv[0]);
        close(sv[1]);
        printf("silent peer: %d Ping(s), Close 1001 after %lld ms: ok\n", pings,
               (long long)took);
    }
    {
        /* A peer that answers Pings stays open past the idle timeout, and
         * the handler never sees the keepalive Pongs. */
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        cwist_http_request *req;
        cwist_websocket *ws = upgrade_for_frames(sv, &req);
        pong_client_t c = {.fd = sv[1], .until_ms = mono_ms() + 4500, .pongs = 0};
        pthread_t t;
        assert(pthread_create(&t, NULL, pong_client, &c) == 0);
        cwist_ws_frame *frame = cwist_websocket_receive(ws);
        assert(pthread_join(t, NULL) == 0);
        assert(frame && frame->opcode == CWIST_WS_FRAME_TEXT && frame->payload_len == 4 &&
               memcmp(frame->payload, "done", 4) == 0);
        assert(c.pongs >= 3);
        assert(!ws->is_closed);
        cwist_websocket_frame_destroy(frame);
        cwist_websocket_destroy(ws);
        cwist_http_request_destroy(req);
        close(sv[0]);
        close(sv[1]);
        printf("live peer answering %d Pings kept open past the idle timeout: ok\n", c.pongs);
    }
    {
        /* Peer stops reading: the send gives up and the connection is closed. */
        int sv[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        int small = 4096;
        assert(setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) == 0);
        cwist_http_request *req;
        cwist_websocket *ws = upgrade_for_frames(sv, &req);
        size_t big_len = 4u * 1024u * 1024u;
        uint8_t *big = (uint8_t *)cwist_alloc(big_len);
        assert(big);
        memset(big, 'q', big_len);
        int64_t t0 = mono_ms();
        assert(cwist_websocket_send(ws, CWIST_WS_FRAME_BINARY, big, big_len) == -1);
        int64_t took = mono_ms() - t0;
        assert(took >= 800 && took < 6000);
        assert(ws->is_closed);
        assert(cwist_websocket_send(ws, CWIST_WS_FRAME_TEXT, (const uint8_t *)"x", 1) == -1);
        cwist_free(big);
        cwist_websocket_destroy(ws);
        cwist_http_request_destroy(req);
        close(sv[0]);
        close(sv[1]);
        printf("send to a stalled peer gave up after %lld ms: ok\n", (long long)took);
    }
}

/* Status of upgrade_response for a request with @p host and @p origin
 * (either may be NULL): 101, 403 or another failure status. */
/* Stands in for the HTTPS connection of a TLS request; only its presence
 * is read. */
static int g_fake_tls_conn;

static int origin_status_on(bool tls, const char *host, const char *origin,
                            const char *const *list, size_t count, bool use_list) {
    cwist_http_request *req = new_handshake_request();
    if (tls) req->https_conn = &g_fake_tls_conn;
    if (host) cwist_http_header_add(&req->headers, "Host", host);
    if (origin) cwist_http_header_add(&req->headers, "Origin", origin);
    cwist_http_response *res = cwist_http_response_create();
    bool ok = use_list ? cwist_websocket_upgrade_response_ex(req, res, list, count)
                       : cwist_websocket_upgrade_response(req, res);
    int status = ok ? 101 : (int)res->status_code;
    assert(!ok || res->status_code == 101);
    cwist_http_response_destroy(res);
    req->https_conn = NULL;
    cwist_http_request_destroy(req);
    return status;
}

/* A plain (http) request. */
static int origin_status(const char *host, const char *origin, const char *const *list,
                         size_t count, bool use_list) {
    return origin_status_on(false, host, origin, list, count, use_list);
}

/* Default Origin policy for upgrades without a list (follow-up to #1573):
 * same-origin for browsers, Origin-less clients accepted, "*" accepts all. */
static void test_default_origin_policy(void) {
    assert(origin_status("app.example", "https://evil.example", NULL, 0, false) == 403);
    assert(origin_status("app.example", "http://app.example", NULL, 0, false) == 101);
    assert(origin_status("app.example:8080", "http://app.example:8080", NULL, 0, false) == 101);
    assert(origin_status("app.example:8080", "http://app.example", NULL, 0, false) == 403);
    /* The scheme is the request's own: https only over TLS. */
    assert(origin_status("app.example", "https://app.example", NULL, 0, false) == 403);
    assert(origin_status_on(true, "app.example", "https://app.example", NULL, 0, false) == 101);
    assert(origin_status_on(true, "app.example", "http://app.example", NULL, 0, false) == 403);
    assert(origin_status_on(true, "app.example:8443", "https://app.example:8443", NULL, 0,
                            false) == 101);
    assert(origin_status_on(true, "app.example:8443", "http://app.example:8443", NULL, 0,
                            false) == 403);
    /* Default ports follow the scheme on either side. */
    assert(origin_status("app.example:80", "http://app.example", NULL, 0, false) == 101);
    assert(origin_status("app.example", "http://app.example:80", NULL, 0, false) == 101);
    assert(origin_status("app.example:443", "http://app.example", NULL, 0, false) == 403);
    assert(origin_status_on(true, "app.example:443", "https://app.example", NULL, 0, false) ==
           101);
    assert(origin_status_on(true, "app.example", "https://app.example:443", NULL, 0, false) ==
           101);
    assert(origin_status_on(true, "app.example:80", "https://app.example", NULL, 0, false) ==
           403);
    /* "*" and no Origin do not depend on the scheme. */
    static const char *const any_list[] = {"*"};
    assert(origin_status_on(true, "app.example", "http://evil.example", any_list, 1, true) ==
           101);
    assert(origin_status_on(true, "app.example", NULL, NULL, 0, false) == 101);
    assert(origin_status("app.example", "null", NULL, 0, false) == 403);
    assert(origin_status(NULL, "https://app.example", NULL, 0, false) == 403);
    assert(origin_status("app.example", NULL, NULL, 0, false) == 101);
    assert(origin_status(NULL, NULL, NULL, 0, false) == 101);
    /* _ex with NULL is the same default. */
    assert(origin_status("app.example", "https://evil.example", NULL, 0, true) == 403);
    /* "*" accepts any Origin and none; other lists keep rejecting none. */
    static const char *const any[] = {"*"};
    static const char *const one[] = {"https://ok.example"};
    assert(origin_status("app.example", "https://evil.example", any, 1, true) == 101);
    assert(origin_status("app.example", NULL, any, 1, true) == 101);
    assert(origin_status("app.example", NULL, one, 1, true) == 403);

    /* Direct cwist_websocket_upgrade(): 403 on the wire for a foreign page. */
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    cwist_http_request *req = new_handshake_request();
    cwist_http_header_add(&req->headers, "Host", "app.example");
    cwist_http_header_add(&req->headers, "Origin", "https://evil.example");
    assert(cwist_websocket_upgrade(req, sv[0]) == NULL);
    char reply[1024];
    ssize_t reply_len = read(sv[1], reply, sizeof(reply) - 1);
    assert(reply_len > 0);
    reply[reply_len] = '\0';
    assert(strstr(reply, "403 Forbidden") != NULL);
    close(sv[0]);
    close(sv[1]);
    cwist_http_request_destroy(req);
    printf("WebSocket default Origin policy tests passed.\n");
}

static void origin_env_any_child(void) {
    setenv("CWIST_WS_ALLOWED_ORIGINS", "*", 1);
    assert(origin_status("app.example", "https://evil.example", NULL, 0, false) == 101);
    assert(origin_status("app.example", NULL, NULL, 0, false) == 101);
    /* A caller's own list still wins. */
    static const char *const one[] = {"https://ok.example"};
    assert(origin_status("app.example", "https://evil.example", one, 1, true) == 403);
}

static void origin_env_list_child(void) {
    setenv("CWIST_WS_ALLOWED_ORIGINS", " https://ok.example , same-origin", 1);
    assert(origin_status("app.example", "https://evil.example", NULL, 0, false) == 403);
    assert(origin_status("app.example", "https://ok.example", NULL, 0, false) == 101);
    assert(origin_status("app.example", "http://app.example", NULL, 0, false) == 101);
    assert(origin_status("app.example", "https://app.example", NULL, 0, false) == 403);
    /* An explicit list keeps rejecting a request without Origin. */
    assert(origin_status("app.example", NULL, NULL, 0, false) == 403);
}

/* cwist_websocket_request(): the upgrade request stays readable after the
 * caller released its own copy, until the connection is destroyed. */
static void test_websocket_request_accessor(void) {
    assert(cwist_websocket_request(NULL) == NULL);
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    cwist_http_request *req = new_handshake_request();
    cwist_sstring_assign(req->path, "/chat");
    cwist_sstring_assign(req->query, "room=9");
    req->query_params = cwist_query_map_create();
    cwist_query_map_set(req->query_params, "room", "9");
    cwist_http_header_add(&req->headers, "X-Token", "t0k");
    cwist_websocket *ws = cwist_websocket_upgrade(req, sv[0]);
    assert(ws != NULL);
    cwist_http_request_destroy(req);
    const cwist_http_request *seen = cwist_websocket_request(ws);
    assert(seen != NULL && seen != req);
    assert(strcmp(seen->path->data, "/chat") == 0);
    assert(strcmp(seen->query->data, "room=9") == 0);
    assert(strcmp(cwist_query_map_get(seen->query_params, "room"), "9") == 0);
    assert(strcmp(cwist_http_header_get(seen->headers, "X-Token"), "t0k") == 0);
    assert(seen->method == CWIST_HTTP_GET && seen->client_fd == -1);
    cwist_websocket_destroy(ws);
    close(sv[0]);
    close(sv[1]);
    printf("cwist_websocket_request tests passed.\n");
}

/* #1912 item 4: blocking ws->frag_buf must be disowned from full-GC scope so
 * an interleaved control frame + scope flush does not free it prematurely. */
static void frag_buf_full_gc_child(void) {
    cwist_full_gc(true);
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    cwist_http_request *req = NULL;
    cwist_websocket *ws = upgrade_for_frames(sv, &req);
    assert(ws != NULL);
    cwist_http_request_destroy(req);

    /* Send FIN=0 TEXT fragment, interleaved PING, then FIN=1 CONTINUATION. */
    send_masked_frame(sv[1], 0x01, (const uint8_t *)"hello ", 6);
    send_masked_frame(sv[1], 0x89, (const uint8_t *)"p", 1);
    send_masked_frame(sv[1], 0x80, (const uint8_t *)"world", 5);

    cwist_ws_frame *ping = cwist_websocket_receive(ws);
    assert(ping != NULL && ping->opcode == CWIST_WS_FRAME_PING);
    cwist_websocket_frame_destroy(ping);

    /* Flush thread-local GC scope between frames; ws->frag_buf must survive. */
    cwist_gc_scope_flush(); /* cwist-ack: cwist_gc_scope_flush */

    cwist_ws_frame *msg = cwist_websocket_receive(ws);
    assert(msg != NULL && msg->opcode == CWIST_WS_FRAME_TEXT);
    assert(msg->payload_len == 11 && memcmp(msg->payload, "hello world", 11) == 0);
    cwist_websocket_frame_destroy(msg);

    cwist_websocket_destroy(ws);
    close(sv[0]);
    close(sv[1]);
    printf("blocking ws->frag_buf full-GC survival (#1912): ok\n");
}

/* #1931 item 4: ws_deflate truncated blocks, trailing BFINAL=1 data, header
 * order, quoted parameters, and client_max_window_bits=8 zlib interop. */
static void test_deflate_hardening_r10(void) {
    printf("Testing ws_deflate RFC 7692/6455 hardening (#1931)...\n");

    /* 1. Multi-header wire-order preference (req->headers is prepended). */
    {
        cwist_http_request *req = cwist_http_request_create();
        assert(req);
        cwist_http_header_add(&req->headers, "Sec-WebSocket-Extensions",
                              "permessage-deflate; server_max_window_bits=10");
        cwist_http_header_add(&req->headers, "Sec-WebSocket-Extensions",
                              "permessage-deflate; server_max_window_bits=15");
        ws_deflate_negotiation neg;
        ws_deflate_negotiate_request(req, &neg);
        assert(neg.enabled && neg.server_window_bits == 10);
        cwist_http_request_destroy(req);
    }

    /* 2. Quoted parameters containing commas must not split offers. */
    {
        cwist_http_request *req = cwist_http_request_create();
        assert(req);
        cwist_http_header_add(&req->headers, "Sec-WebSocket-Extensions",
                              "other-ext; param=\"foo, permessage-deflate, bar\"");
        ws_deflate_negotiation neg;
        ws_deflate_negotiate_request(req, &neg);
        assert(!neg.enabled);
        cwist_http_request_destroy(req);

        req = cwist_http_request_create();
        assert(req);
        cwist_http_header_add(&req->headers, "Sec-WebSocket-Extensions",
                              "other-ext; param=\"a,b\", permessage-deflate; "
                              "server_max_window_bits=11");
        ws_deflate_negotiate_request(req, &neg);
        assert(neg.enabled && neg.server_window_bits == 11);
        cwist_http_request_destroy(req);
    }

    /* 3. Truncated stored blocks and trailing bytes after BFINAL=1 rejected. */
    {
        ws_deflate_negotiation neg;
        memset(&neg, 0, sizeof(neg));
        neg.enabled = true;
        neg.server_window_bits = 15;
        neg.client_window_bits = 15;
        ws_deflate *d = ws_deflate_create(&neg);
        assert(d != NULL);

        size_t out_len = 99;
        bool too_big = false;

        /* Truncated stored block expecting 10 bytes, 0 payload bytes sent. */
        static const uint8_t trunc_10[] = {0x00, 0x0a, 0x00, 0xf5, 0xff};
        assert(ws_deflate_decompress(d, trunc_10, sizeof(trunc_10), 4096, &out_len, &too_big) ==
               NULL);
        assert(!too_big);

        /* Truncated stored block expecting exactly 4 bytes (matches sync tail length). */
        static const uint8_t trunc_4[] = {0x00, 0x04, 0x00, 0xfb, 0xff};
        assert(ws_deflate_decompress(d, trunc_4, sizeof(trunc_4), 4096, &out_len, &too_big) ==
               NULL);
        assert(!too_big);

        /* Truncated BFINAL=1 stored block expecting 4 bytes. */
        static const uint8_t trunc_final_4[] = {0x01, 0x04, 0x00, 0xfb, 0xff};
        assert(ws_deflate_decompress(d, trunc_final_4, sizeof(trunc_final_4), 4096, &out_len,
                                     &too_big) == NULL);

        /* Empty compressed payload (missing empty stored block header 0x00). */
        static const uint8_t empty_payload[1] = {0};
        assert(ws_deflate_decompress(d, empty_payload, 0, 4096, &out_len, &too_big) == NULL);

        /* Valid RFC 7692 empty message (0x00) still succeeds. */
        static const uint8_t valid_empty[] = {0x00};
        uint8_t *ok = ws_deflate_decompress(d, valid_empty, sizeof(valid_empty), 4096, &out_len,
                                            &too_big);
        assert(ok != NULL && out_len == 0);
        cwist_free(ok);

        /* Valid BFINAL=1 empty fixed block (0x03 0x00) succeeds; trailing bytes fail. */
        static const uint8_t valid_bfinal[] = {0x03, 0x00};
        ok = ws_deflate_decompress(d, valid_bfinal, sizeof(valid_bfinal), 4096, &out_len,
                                   &too_big);
        assert(ok != NULL && out_len == 0);
        cwist_free(ok);

        static const uint8_t trailing_bfinal[] = {0x03, 0x00, 0xde, 0xad};
        assert(ws_deflate_decompress(d, trailing_bfinal, sizeof(trailing_bfinal), 4096, &out_len,
                                     &too_big) == NULL);

        ws_deflate_destroy(d);
    }

    /* 4. client_max_window_bits=8 decompresses zlib -8 (upgraded to -9) streams
     * containing LZ77 back-references > 256 bytes. */
    {
        ws_deflate_negotiation neg;
        memset(&neg, 0, sizeof(neg));
        neg.enabled = true;
        neg.server_window_bits = 9;
        neg.client_window_bits = 8;
        ws_deflate *d = ws_deflate_create(&neg);
        assert(d != NULL);

        uint8_t plain[800];
        for (size_t i = 0; i < 400; i++) plain[i] = (uint8_t)('a' + (i % 23));
        memcpy(plain + 400, plain, 400); /* 400-byte distance match (> 256, <= 512) */

        /* zlib raw deflate upgrades windowBits 8 to 9; server inflate must
         * accept distances in 257..512 when client_max_window_bits=8. */
        z_stream z;
        memset(&z, 0, sizeof(z));
        assert(deflateInit2(&z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -9, 8, Z_DEFAULT_STRATEGY) ==
               Z_OK);
        uint8_t comp[1024];
        z.next_in = plain;
        z.avail_in = (uInt)sizeof(plain);
        z.next_out = comp;
        z.avail_out = (uInt)sizeof(comp);
        assert(deflate(&z, Z_SYNC_FLUSH) == Z_OK);
        size_t clen = sizeof(comp) - z.avail_out;
        assert(clen >= 4 && comp[clen - 4] == 0x00 && comp[clen - 3] == 0x00 &&
               comp[clen - 2] == 0xff && comp[clen - 1] == 0xff);
        clen -= 4;
        deflateEnd(&z);

        size_t out_len = 0;
        bool too_big = false;
        uint8_t *inflated = ws_deflate_decompress(d, comp, clen, 4096, &out_len, &too_big);
        assert(inflated != NULL && out_len == sizeof(plain));
        assert(memcmp(inflated, plain, sizeof(plain)) == 0);
        cwist_free(inflated);
        ws_deflate_destroy(d);
    }

    printf("ws_deflate RFC 7692/6455 hardening (#1931): ok\n");
}

int main() {
    run_forked(deflate_env_off_child);
    run_forked(frag_buf_full_gc_child);
    run_forked(blocking_timeouts_child);
    run_forked(origin_env_any_child);
    run_forked(origin_env_list_child);
    test_default_origin_policy();
    test_websocket_request_accessor();
    test_handshake_key_generation();
    test_handshake_rejects_bad_version();
    test_handshake_validation();
    test_handshake_protocol_errors();
    test_websocket_sequenced();
    test_orphan_continuation_rejected();
    test_reserved_opcodes_rejected();
    test_fragmentation_state();
    test_websocket_send_fragments();
    test_frame_validation();
    test_utf8_fail_fast();
    test_permessage_deflate();
    test_deflate_hardening_r10();
    test_protocol_errors_close();
    test_permessage_deflate_inflate_cap();
    test_deflate_pending_handoff();
    test_deflate_window_bits_leading_zero();
    test_deflate_per_message_choice();
    test_repeated_connection_and_unmasked_close();
    return 0;
}
