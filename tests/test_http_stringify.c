#include <cwist/net/http/http.h>
#include "../src/net/http/http_header_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(c)                                                  \
    do {                                                            \
        if (!(c)) {                                                 \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); \
            exit(1);                                                \
        }                                                           \
    } while (0)

static void require_ok(cwist_error_t err) {
    int ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    REQUIRE(ok);
}

static unsigned releases;
static void release_body(const void *ptr, size_t len, void *ctx) {
    (void)ptr;
    (void)len;
    (void)ctx;
    ++releases;
}

static void check_response(int custom, int pointer, int keep_alive, size_t body_len) {
    static const unsigned char body[] = {'a', 0, 'b', 0xff};
    cwist_http_response *res = cwist_http_response_create();
    REQUIRE(res != NULL);
    res->keep_alive = keep_alive != 0;
    releases = 0;
    if (pointer) {
        cwist_http_response_set_body_ptr_managed(res, body, body_len, release_body, NULL);
    } else {
        require_ok(cwist_sstring_assign_len(res->body, (const char *)body, body_len));
    }
    if (custom) {
        require_ok(cwist_http_header_add(&res->headers, "Date", "Sun, 13 Sep 2026 00:00:00 GMT"));
        require_ok(cwist_http_header_add(&res->headers, "X-Test", "marker"));
    }
    cwist_sstring *wire = cwist_http_stringify_response(res);
    REQUIRE(wire != NULL && wire->data != NULL);
    /* Independent wire boundary and payload oracle, not another serializer. */
    size_t header_len = 0;
    for (size_t i = 0; i + 4 <= wire->size; ++i) {
        if (memcmp(wire->data + i, "\r\n\r\n", 4) == 0) {
            header_len = i + 4;
            break;
        }
    }
    REQUIRE(header_len != 0);
    REQUIRE(wire->size == header_len + body_len);
    REQUIRE(memcmp(wire->data + header_len, body, body_len) == 0);
    REQUIRE(wire->data[wire->size] == '\0');
    REQUIRE(releases == 0);
    if (!custom) {
        char expected[128];
        int n = snprintf(expected, sizeof(expected), "HTTP/1.1 200 OK\r\nContent-Length: %zu",
                         body_len);
        REQUIRE(n > 0 && (size_t)n < sizeof(expected));
        REQUIRE(memcmp(wire->data, expected, (size_t)n) == 0);
        REQUIRE(strstr(wire->data, "\r\nDate: ") != NULL);
        char connection[64];
        n = snprintf(connection, sizeof(connection), "\r\nConnection: %s\r\n\r\n",
                     keep_alive ? "keep-alive" : "close");
        REQUIRE(n > 0 && (size_t)n < sizeof(connection));
        REQUIRE(memcmp(wire->data + header_len - (size_t)n, connection, (size_t)n) == 0);
    } else {
        REQUIRE(strstr(wire->data, "X-Test: marker\r\n") != NULL);
        REQUIRE(strstr(wire->data, "Date: Sun, 13 Sep 2026 00:00:00 GMT\r\n") != NULL);
    }
    cwist_sstring_destroy(wire);
    REQUIRE(releases == 0);
    cwist_http_response_destroy(res);
    REQUIRE(releases == (pointer ? 1u : 0u));
}

static void check_content_type(const char *content_type, const char *prefix) {
    cwist_http_response *res = cwist_http_response_create();
    REQUIRE(res != NULL);
    require_ok(cwist_sstring_assign(res->body, "{}"));
    require_ok(cwist_http_header_add(&res->headers, "Content-Type", content_type));
    cwist_sstring *wire = cwist_http_stringify_response(res);
    REQUIRE(wire != NULL);
    size_t prefix_len = strlen(prefix);
    REQUIRE(wire->size > prefix_len);
    REQUIRE(memcmp(wire->data, prefix, prefix_len) == 0);
    REQUIRE(strstr(wire->data, "\r\nDate: ") != NULL);
    REQUIRE(strstr(wire->data, "\r\nConnection: keep-alive\r\n\r\n{}") != NULL);
    cwist_sstring_destroy(wire);
    cwist_http_response_destroy(res);
}

static void check_borrowed_headers(void) {
    static const char cache[] = "public, max-age=60";
    cwist_http_response *res = cwist_http_response_create();
    REQUIRE(res != NULL);
    require_ok(cwist_http_response_header_add_borrowed(res, "Cache-Control", cache));
    REQUIRE(res->headers && res->headers->value->data == cache);
    REQUIRE(strcmp(cwist_http_header_get(res->headers, "Cache-Control"), cache) == 0);

    cwist_error_t err = cwist_http_response_header_add_borrowed(res, "X-Bad", "a\r\nX-Evil: 1");
    REQUIRE(!cwist_error_is_ok(&err));
    cwist_error_dispose(&err);
    err = cwist_http_response_header_add_borrowed(res, "X-Bad\n", "v");
    REQUIRE(!cwist_error_is_ok(&err));
    cwist_error_dispose(&err);
    err = cwist_http_response_header_add_borrowed(res, "X-Null", NULL);
    REQUIRE(!cwist_error_is_ok(&err));
    cwist_error_dispose(&err);
    err = cwist_http_response_header_add_borrowed(NULL, "X-Null", "v");
    REQUIRE(!cwist_error_is_ok(&err));
    cwist_error_dispose(&err);
    REQUIRE(res->headers->next == NULL);

    /* Overwriting a borrowed value detaches it; the borrowed source is untouched. */
    require_ok(cwist_sstring_assign(res->headers->value, "no-store"));
    REQUIRE(strcmp(cache, "public, max-age=60") == 0);

    require_ok(cwist_http_response_header_add_borrowed(res, "Accept-Ranges", "bytes"));
    require_ok(cwist_sstring_assign(res->body, "ok"));
    cwist_sstring *wire = cwist_http_stringify_response(res);
    REQUIRE(wire != NULL);
    REQUIRE(strstr(wire->data, "\r\nAccept-Ranges: bytes\r\n") != NULL);
    REQUIRE(strstr(wire->data, "\r\nCache-Control: no-store\r\n") != NULL);
    cwist_sstring_destroy(wire);
    cwist_http_response_destroy(res);
}

static void check_final_status_coercion(void) {
    /* RFC 9112 section 4 and RFC 9110 section 15 (#1348). */
    const int bad[] = {0, 99, 100, 101, 199, 1000, -5};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        cwist_http_response *res = cwist_http_response_create();
        REQUIRE(res != NULL);
        res->status_code = bad[i];
        require_ok(cwist_sstring_assign(res->body, "x"));
        cwist_sstring *wire = cwist_http_stringify_response(res);
        REQUIRE(wire != NULL);
        REQUIRE(strncmp(wire->data, "HTTP/1.1 500 Internal Server Error\r\n", 36) == 0);
        cwist_sstring_destroy(wire);
        cwist_http_response_destroy(res);
    }
    cwist_http_response *up = cwist_http_response_create();
    REQUIRE(up != NULL);
    up->status_code = 101;
    require_ok(cwist_http_header_add(&up->headers, "Upgrade", "websocket"));
    cwist_sstring *wire = cwist_http_stringify_response(up);
    REQUIRE(wire != NULL);
    REQUIRE(strncmp(wire->data, "HTTP/1.1 101 Switching Protocols\r\n", 34) == 0);
    cwist_sstring_destroy(wire);
    cwist_http_response_destroy(up);
}

static void check_cookie_field_preserves_existing(void) {
    /* #1701: rejected Cookie append must not drop existing Cookie header. */
    cwist_http_header_node *headers = NULL;
    require_ok(cwist_http_header_add_cookie_field(&headers, "a=1"));
    cwist_error_t err = cwist_http_header_add_cookie_field(&headers, "b=2\r\ninjected: 1");
    REQUIRE(!cwist_error_is_ok(&err));
    cwist_error_dispose(&err);
    const char *cookie = cwist_http_header_get(headers, "cookie");
    REQUIRE(cookie && strcmp(cookie, "a=1") == 0);
    require_ok(cwist_http_header_add_cookie_field(&headers, "b=2"));
    cookie = cwist_http_header_get(headers, "cookie");
    REQUIRE(cookie && strcmp(cookie, "a=1; b=2") == 0);
    cwist_http_header_free_all(headers);
}

int main(void) {
    REQUIRE(cwist_http_stringify_response(NULL) == NULL);
    cwist_http_response *overflow = cwist_http_response_create();
    REQUIRE(overflow != NULL);
    cwist_http_response_set_body_ptr(overflow, "x", SIZE_MAX);
    char *serialized = NULL;
    size_t serialized_len = 0;
    REQUIRE(cwist_http_response_serialize(overflow, &serialized, &serialized_len) == -1);
    REQUIRE(serialized == NULL && serialized_len == 0);
    cwist_http_response_destroy(overflow);
    check_response(0, 0, 1, 0);
    check_response(0, 0, 1, 4);
    check_response(0, 1, 1, 4);
    check_response(0, 0, 0, 4);
    check_response(1, 0, 1, 4);
    check_response(1, 1, 0, 4);
    check_content_type("text/plain",
                       "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2");
    check_content_type("application/json",
                       "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 2");
    check_borrowed_headers();
    check_final_status_coercion();
    check_cookie_field_preserves_existing();
    puts("test_http_stringify: 8 wire cases, borrowed headers, and NULL input passed");
    return 0;
}
