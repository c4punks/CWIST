/**
 * @file test_cookie.c
 * @brief Unit tests for HTTP cookie parsing, encoding, decoding, and header generation.
 */

#include <cwist/net/http/cookie.h>
#include <cwist/net/http/http.h>
#include <cwist/net/http/query.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

static void test_cookie_encode(void) {
    printf("Testing cookie encode...\n");
    char *encoded = cwist_cookie_encode("hello world; test=1");
    assert(encoded != NULL);
    assert(strstr(encoded, "%20") != NULL);
    assert(strstr(encoded, "%3B") != NULL);
    assert(strstr(encoded, "%3D") != NULL);
    free(encoded);

    /* Clean alphanumeric should not change */
    char *clean = cwist_cookie_encode("abc-123_xyz.~");
    assert(clean != NULL);
    assert(strcmp(clean, "abc-123_xyz.~") == 0);
    free(clean);
    printf("  Passed encode.\n");
}

static void test_cookie_decode(void) {
    printf("Testing cookie decode...\n");
    char out[128];

    /* Percent escapes are decoded and literal plus signs are preserved. */
    int len = cwist_cookie_decode("hello+world%21%2A", out, sizeof(out));
    assert(len == 13);
    assert(strcmp(out, "hello+world!*") == 0);

    /* Lowercase hex */
    len = cwist_cookie_decode("%2fpath%2fa", out, sizeof(out));
    assert(len == 7);
    assert(strcmp(out, "/path/a") == 0);

    /* Incomplete/malformed percent sequences treated safely as literal */
    len = cwist_cookie_decode("abc%1gdef%", out, sizeof(out));
    assert(len > 0);
    assert(strcmp(out, "abc%1gdef%") == 0);

    /* Small buffer overflow protection */
    char small[4];
    int rc = cwist_cookie_decode("toolongstring", small, sizeof(small));
    assert(rc == -1);

    /* Encoded NUL rejection (Issue #768) */
    assert(cwist_cookie_decode("expected%00ignored", out, sizeof(out)) == -1);
    assert(cwist_cookie_decode("%00", out, sizeof(out)) == -1);
    assert(cwist_cookie_decode("prefix%00", out, sizeof(out)) == -1);

    printf("  Passed decode.\n");
}

static void test_cookie_parse_and_get(void) {
    printf("Testing cookie parse and get...\n");
    cwist_query_map *map = cwist_query_map_create();
    assert(map != NULL);

    const char *header =
        "session_id=s%20123; user=alice; theme=dark; ; =empty;   spaced   =value  ";
    cwist_cookie_parse(map, header);

    const char *session = cwist_cookie_get(map, "session_id");
    assert(session != NULL && strcmp(session, "s 123") == 0);

    const char *user = cwist_cookie_get(map, "user");
    assert(user != NULL && strcmp(user, "alice") == 0);

    const char *theme = cwist_cookie_get(map, "theme");
    assert(theme != NULL && strcmp(theme, "dark") == 0);

    const char *spaced = cwist_cookie_get(map, "spaced");
    assert(spaced != NULL && strcmp(spaced, "value") == 0); /* RFC 6265 5.2 (#1675) */

    /* Empty name or missing cookies should return NULL */
    assert(cwist_cookie_get(map, "") == NULL);
    assert(cwist_cookie_get(map, "missing") == NULL);

    cwist_cookie_parse(map, "session_id=tossed; quoted=\"value\"; base64=a+b/c=");
    assert(strcmp(cwist_cookie_get(map, "session_id"), "s 123") == 0);
    assert(strcmp(cwist_cookie_get(map, "quoted"), "value") == 0);
    assert(strcmp(cwist_cookie_get(map, "base64"), "a+b/c=") == 0);

    /* Encoded NUL cookie value is rejected and not stored (Issue #768) */
    cwist_cookie_parse(map, "evil=expected%00ignored");
    assert(cwist_cookie_get(map, "evil") == NULL);

    cwist_query_map_destroy(map);
    printf("  Passed parse and get.\n");
}

static void test_cookie_set_and_delete(void) {
    printf("Testing cookie set and delete...\n");
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);

    cwist_cookie_options opts = {
        .path = "/api",
        .domain = "example.com",
        .max_age_seconds = 3600,
        .http_only = true,
        .secure = true,
        .same_site = "Lax",
    };

    int rc = cwist_cookie_set(res, "auth_token", "xyz 789", &opts);
    assert(rc == 0);

    const char *set_cookie = cwist_http_header_get(res->headers, "Set-Cookie");
    assert(set_cookie != NULL);
    assert(strstr(set_cookie, "auth_token=xyz%20789") != NULL);
    assert(strstr(set_cookie, "Path=/api") != NULL);
    assert(strstr(set_cookie, "Domain=example.com") != NULL);
    assert(strstr(set_cookie, "Max-Age=3600") != NULL);
    assert(strstr(set_cookie, "HttpOnly") != NULL);
    assert(strstr(set_cookie, "Secure") != NULL);
    assert(strstr(set_cookie, "SameSite=Lax") != NULL);

    /* Delete cookie */
    cwist_http_response *del_res = cwist_http_response_create();
    assert(del_res != NULL);
    rc = cwist_cookie_delete(del_res, "auth_token");
    assert(rc == 0);

    const char *del_cookie = cwist_http_header_get(del_res->headers, "Set-Cookie");
    assert(del_cookie != NULL);
    assert(strstr(del_cookie, "auth_token=;") != NULL);
    assert(strstr(del_cookie, "Max-Age=0") != NULL);

    cwist_http_response *session_res = cwist_http_response_create();
    assert(session_res != NULL);
    cwist_cookie_options session_opts = {0};
    assert(cwist_cookie_set(session_res, "pref", "dark", &session_opts) == 0);
    const char *session_cookie = cwist_http_header_get(session_res->headers, "Set-Cookie");
    assert(session_cookie != NULL && strstr(session_cookie, "Max-Age") == NULL);

    cwist_http_response_destroy(session_res);
    cwist_http_response_destroy(res);
    cwist_http_response_destroy(del_res);
    printf("  Passed set and delete.\n");
}

static void test_cookie_large_value_and_attributes(void) {
    printf("Testing large cookie values and attributes...\n");
    size_t len = 5000;
    char *value = malloc(len + 1);
    char *path = malloc(len + 1);
    assert(value && path);
    memset(value, 'v', len);
    memset(path, 'p', len);
    value[len] = path[len] = '\0';

    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    cwist_cookie_options opts = {.path = path, .max_age_seconds = -1};
    assert(cwist_cookie_set(res, "large", value, &opts) == 0);
    const char *header = cwist_http_header_get(res->headers, "Set-Cookie");
    assert(header != NULL);
    assert(strncmp(header, "large=", 6) == 0);
    assert(memcmp(header + 6, value, len) == 0);
    const char *path_attr = strstr(header, "; Path=");
    assert(path_attr != NULL);
    assert(memcmp(path_attr + 7, path, len) == 0);

    cwist_http_response_destroy(res);
    free(value);
    free(path);
    printf("  Passed large cookie values and attributes.\n");
}

static void test_cookie_rejects_invalid_attributes(void) {
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    assert(cwist_cookie_set(res, "bad name", "value", NULL) == -1);
    assert(cwist_cookie_set(res, "bad\r\nname", "value", NULL) == -1);
    assert(cwist_cookie_delete(res, "bad\r\nname") == -1);

    cwist_cookie_options opts = {.path = "/; HttpOnly"};
    assert(cwist_cookie_set(res, "session", "value", &opts) == -1);
    opts.path = "/\r\n";
    assert(cwist_cookie_set(res, "session", "value", &opts) == -1);
    opts.path = "/valid";
    opts.domain = "example.com; Secure";
    assert(cwist_cookie_set(res, "session", "value", &opts) == -1);
    opts.domain = "example.com";
    opts.same_site = "Invalid";
    assert(cwist_cookie_set(res, "session", "value", &opts) == -1);
    opts.same_site = "Strict";
    assert(cwist_cookie_set(res, "session", "value", &opts) == 0);

    cwist_http_response_destroy(res);
    printf("  Passed invalid cookie attribute rejection.\n");
}

static void test_cookie_scopes_and_prefixes(void) {
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    cwist_cookie_options opts = {.path = "/api", .domain = "example.com", .same_site = "None"};
    assert(cwist_cookie_set(res, "session", "value", &opts) == -1);
    opts.secure = true;
    assert(cwist_cookie_set(res, "session", "value", &opts) == 0);
    assert(cwist_cookie_delete_ex(res, "session", &opts) == 0);
    const char *deleted = cwist_http_header_get(res->headers, "Set-Cookie");
    assert(deleted && strstr(deleted, "Path=/api") && strstr(deleted, "Domain=example.com") &&
           strstr(deleted, "Max-Age=0") && strstr(deleted, "Secure"));

    cwist_cookie_options insecure = {0};
    assert(cwist_cookie_set(res, "__Secure-id", "value", &insecure) == -1);
    insecure.secure = true;
    assert(cwist_cookie_set(res, "__Secure-id", "value", &insecure) == 0);
    cwist_cookie_options host = {.path = "/", .secure = true};
    assert(cwist_cookie_set(res, "__Host-id", "value", &host) == 0);
    host.domain = "example.com";
    assert(cwist_cookie_set(res, "__Host-id", "value", &host) == -1);
    host.domain = NULL;
    host.path = "/api";
    assert(cwist_cookie_set(res, "__Host-id", "value", &host) == -1);
    assert(cwist_cookie_delete(res, "__Host-id") == -1);
    cwist_http_response_destroy(res);
}

/* #1675: whitespace around the value is trimmed like around the name. */
static void test_cookie_value_trimmed(void) {
    cwist_query_map *map = cwist_query_map_create();
    assert(map);
    cwist_cookie_parse(map, " a = 1 ;b=\t\"q\" ; c=x y");
    assert(strcmp(cwist_cookie_get(map, "a"), "1") == 0);
    assert(strcmp(cwist_cookie_get(map, "b"), "q") == 0);
    assert(strcmp(cwist_cookie_get(map, "c"), "x y") == 0);
    cwist_query_map_destroy(map);
    printf("Passed cookie value trimming.\n");
}

static void test_cookie_set_ex(void) {
    printf("Testing cwist_cookie_set_ex (Expires and CHIPS Partitioned)...\n");
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);

    /* Expires only (without Partitioned) works with NULL opts. */
    cwist_error_t err =
        cwist_cookie_set_ex(res, "legacy", "v1", NULL, "Wed, 21 Oct 2026 07:28:00 GMT", false);
    assert(cwist_error_is_ok(&err));
    const char *hdr = cwist_http_header_get(res->headers, "Set-Cookie");
    assert(hdr != NULL);
    assert(strstr(hdr, "legacy=v1") != NULL);
    assert(strstr(hdr, "; Expires=Wed, 21 Oct 2026 07:28:00 GMT") != NULL);
    assert(strstr(hdr, "Partitioned") == NULL);

    /* CHIPS Partitioned requires Secure: NULL opts or secure=false must fail. */
    err = cwist_cookie_set_ex(res, "part_no_opts", "v", NULL, NULL, true);
    assert(!cwist_error_is_ok(&err));

    cwist_cookie_options insecure_opts = {.path = "/", .http_only = true, .secure = false};
    err = cwist_cookie_set_ex(res, "part_insecure", "v", &insecure_opts, NULL, true);
    assert(!cwist_error_is_ok(&err));

    /* Invalid Expires (empty, semicolon injection, CR/LF) must fail. */
    cwist_cookie_options secure_opts = {
        .path = "/",
        .http_only = true,
        .secure = true,
        .same_site = "None",
    };
    err = cwist_cookie_set_ex(res, "bad_exp", "v", &secure_opts, "", false);
    assert(!cwist_error_is_ok(&err));
    err = cwist_cookie_set_ex(res, "bad_exp", "v", &secure_opts,
                              "Wed, 21 Oct 2026 07:28:00 GMT; Path=/evil", false);
    assert(!cwist_error_is_ok(&err));
    err = cwist_cookie_set_ex(res, "bad_exp", "v", &secure_opts,
                              "Wed, 21 Oct 2026 07:28:00 GMT\r\nX-Injected: 1", false);
    assert(!cwist_error_is_ok(&err));

    /* Valid Expires + CHIPS Partitioned with Secure. */
    cwist_http_response *chips_res = cwist_http_response_create();
    assert(chips_res != NULL);
    err = cwist_cookie_set_ex(chips_res, "__Host-chips", "tok 1", &secure_opts,
                              "Wed, 21 Oct 2026 07:28:00 GMT", true);
    assert(cwist_error_is_ok(&err));
    const char *chips_hdr = cwist_http_header_get(chips_res->headers, "Set-Cookie");
    assert(chips_hdr != NULL);
    assert(strstr(chips_hdr, "__Host-chips=tok%201") != NULL);
    assert(strstr(chips_hdr, "; Path=/") != NULL);
    assert(strstr(chips_hdr, "; Expires=Wed, 21 Oct 2026 07:28:00 GMT") != NULL);
    assert(strstr(chips_hdr, "; HttpOnly") != NULL);
    assert(strstr(chips_hdr, "; Secure") != NULL);
    assert(strstr(chips_hdr, "; SameSite=None") != NULL);
    assert(strstr(chips_hdr, "; Partitioned") != NULL);

    cwist_http_response_destroy(chips_res);
    cwist_http_response_destroy(res);
    printf("  Passed cwist_cookie_set_ex.\n");
}

int main(void) {
    test_cookie_value_trimmed();
    test_cookie_encode();
    test_cookie_decode();
    test_cookie_parse_and_get();
    test_cookie_set_and_delete();
    test_cookie_large_value_and_attributes();
    test_cookie_rejects_invalid_attributes();
    test_cookie_scopes_and_prefixes();
    test_cookie_set_ex();
    printf("All cookie tests passed!\n");
    return 0;
}
