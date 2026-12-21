/**
 * @file test_middleware_jwt.c
 * @brief Unit tests for JWT middleware secret deduplication and case-insensitive bearer parsing.
 */

#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/middleware.h>
#include <cwist/security/jwt/jwt.h>
#include <cwist/net/http/http.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/sys/metrics/metrics.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <assert.h>

/* Minimal stubs for unused handlers in middleware.c */
cwist_metrics_registry_t *cwist_metrics_registry(void) {
    return NULL;
}
void cwist_metric_inc(cwist_metrics_registry_t *reg, cwist_metric_id_t id) {
    (void)reg;
    (void)id;
}
void cwist_metric_add(cwist_metrics_registry_t *reg, cwist_metric_id_t id, uintmax_t delta) {
    (void)reg;
    (void)id;
    (void)delta;
}
cwist_sstring *cwist_get_client_ip_from_fd(int fd) {
    (void)fd;
    return NULL;
}
cwist_sstring *cwist_http_request_client_ip(const cwist_http_request *req) {
    (void)req;
    return NULL;
}
const char *cwist_http_method_to_string(cwist_http_method_t m) {
    (void)m;
    return "GET";
}

/* Minimal HTTP header / request / response helpers */
cwist_error_t cwist_http_header_add(cwist_http_header_node **head, const char *key,
                                    const char *value) {
    cwist_http_header_node *node = cwist_alloc(sizeof(*node));
    node->key = cwist_sstring_create();
    cwist_sstring_assign(node->key, key);
    node->value = cwist_sstring_create();
    cwist_sstring_assign(node->value, value);
    node->next = *head;
    *head = node;
    cwist_error_t err;
    memset(&err, 0, sizeof(err));
    return err;
}

char *cwist_http_header_get(cwist_http_header_node *headers, const char *key) {
    for (cwist_http_header_node *curr = headers; curr; curr = curr->next) {
        if (curr->key && curr->key->data && strcasecmp(curr->key->data, key) == 0) {
            return curr->value ? curr->value->data : NULL;
        }
    }
    return NULL;
}

static void free_headers(cwist_http_header_node *head) {
    while (head) {
        cwist_http_header_node *next = head->next;
        if (head->key) cwist_sstring_destroy(head->key);
        if (head->value) cwist_sstring_destroy(head->value);
        cwist_free(head);
        head = next;
    }
}

static bool s_handler_reached = false;

static void dummy_next(cwist_http_request *req, cwist_http_response *res) {
    (void)res;
    s_handler_reached = true;
    const cwist_jwt_claims *claims = cwist_mw_jwt_get_claims(req);
    assert(claims != NULL);
    assert(strcmp(cwist_jwt_claims_get(claims, "sub"), "alice") == 0);
}

static void test_jwt_middleware_secret_dedup(void) {
    printf("test_jwt_middleware_secret_dedup...\n");

    /* cwist_mw_jwt_auth copies the secret, so stack buffers are fine. */
    char secret1[32];
    char secret2[32];
    strcpy(secret1, "secret_xyz");
    strcpy(secret2, "secret_xyz");
    assert(&secret1[0] != &secret2[0]); /* Different pointers with identical content */

    cwist_middleware_func mw1 = cwist_mw_jwt_auth(secret1);
    cwist_middleware_func mw2 = cwist_mw_jwt_auth(secret2);

    assert(mw1 != NULL);
    assert(mw2 != NULL);
    /* Should be deduplicated to the exact same wrapper function */
    assert(mw1 == mw2);
}

static void test_jwt_middleware_bearer_case_and_whitespace(void) {
    printf("test_jwt_middleware_bearer_case_and_whitespace...\n");

    const char *secret = "jwt_test_secret";
    cwist_middleware_func mw = cwist_mw_jwt_auth(secret);
    assert(mw != NULL);

    char *token = cwist_jwt_sign("{\"sub\":\"alice\"}", secret, 3600);
    assert(token != NULL);

    /* Test 1: Standard "Bearer <token>" */
    cwist_http_request req1;
    cwist_http_response res1;
    memset(&req1, 0, sizeof(req1));
    memset(&res1, 0, sizeof(res1));
    res1.body = cwist_sstring_create();

    char auth_val[512];
    snprintf(auth_val, sizeof(auth_val), "Bearer %s", token);
    cwist_http_header_add(&req1.headers, "Authorization", auth_val);

    s_handler_reached = false;
    mw(&req1, &res1, dummy_next);
    assert(s_handler_reached == true);
    assert(res1.status_code == 0 || res1.status_code == CWIST_HTTP_OK);

    free_headers(req1.headers);
    free_headers(res1.headers);
    cwist_sstring_destroy(res1.body);

    /* Test 2: Lowercase "bearer   <token>" with extra spaces */
    cwist_http_request req2;
    cwist_http_response res2;
    memset(&req2, 0, sizeof(req2));
    memset(&res2, 0, sizeof(res2));
    res2.body = cwist_sstring_create();

    snprintf(auth_val, sizeof(auth_val), "bearer   %s", token);
    cwist_http_header_add(&req2.headers, "Authorization", auth_val);

    s_handler_reached = false;
    mw(&req2, &res2, dummy_next);
    assert(s_handler_reached == true);

    free_headers(req2.headers);
    free_headers(res2.headers);
    cwist_sstring_destroy(res2.body);

    /* Test 3: Invalid scheme "Basic <token>" */
    cwist_http_request req3;
    cwist_http_response res3;
    memset(&req3, 0, sizeof(req3));
    memset(&res3, 0, sizeof(res3));
    res3.body = cwist_sstring_create();

    snprintf(auth_val, sizeof(auth_val), "Basic %s", token);
    cwist_http_header_add(&req3.headers, "Authorization", auth_val);

    s_handler_reached = false;
    mw(&req3, &res3, dummy_next);
    assert(s_handler_reached == false);
    assert(res3.status_code == CWIST_HTTP_UNAUTHORIZED);
    const char *challenge = cwist_http_header_get(res3.headers, "WWW-Authenticate");
    assert(challenge && strcmp(challenge, "Bearer realm=\"api\", error=\"invalid_request\"") == 0);

    free_headers(req3.headers);
    free_headers(res3.headers);
    cwist_sstring_destroy(res3.body);

    cwist_http_request req4 = {0};
    cwist_http_response res4 = {0};
    res4.body = cwist_sstring_create();
    s_handler_reached = false;
    mw(&req4, &res4, dummy_next);
    assert(!s_handler_reached && res4.status_code == CWIST_HTTP_UNAUTHORIZED);
    challenge = cwist_http_header_get(res4.headers, "WWW-Authenticate");
    assert(challenge && strcmp(challenge, "Bearer realm=\"api\"") == 0);
    free_headers(req4.headers);
    free_headers(res4.headers);
    cwist_sstring_destroy(res4.body);

    cwist_http_request req5 = {0};
    cwist_http_response res5 = {0};
    res5.body = cwist_sstring_create();
    cwist_http_header_add(&req5.headers, "Authorization", "Bearer not-a-valid-token");
    s_handler_reached = false;
    mw(&req5, &res5, dummy_next);
    assert(!s_handler_reached && res5.status_code == CWIST_HTTP_UNAUTHORIZED);
    challenge = cwist_http_header_get(res5.headers, "WWW-Authenticate");
    assert(challenge && strcmp(challenge, "Bearer realm=\"api\", error=\"invalid_token\"") == 0);
    free_headers(req5.headers);
    free_headers(res5.headers);
    cwist_sstring_destroy(res5.body);

    cwist_free(token);
}

/* The middleware keeps its own copy of the secret: the caller's buffer can
 * be overwritten or freed after registration (a binding passes a temporary
 * string). It used to keep the pointer and verify against whatever the
 * buffer held later. */
static void test_jwt_middleware_copies_secret(void) {
    printf("test_jwt_middleware_copies_secret...\n");
    static const char secret[] = "a-secret-that-lives-in-a-temporary-buffer";
    char *temp = cwist_alloc(sizeof(secret));
    assert(temp != NULL);
    memcpy(temp, secret, sizeof(secret));
    cwist_middleware_func mw = cwist_mw_jwt_auth(temp);
    assert(mw != NULL);
    memset(temp, 'x', sizeof(secret) - 1);
    cwist_free(temp);

    /* Registering the same value again finds the stored copy. */
    char again[sizeof(secret)];
    memcpy(again, secret, sizeof(secret));
    assert(cwist_mw_jwt_auth(again) == mw);

    char *token = cwist_jwt_sign("{\"sub\":\"alice\"}", secret, 3600);
    assert(token != NULL);
    cwist_http_request req;
    cwist_http_response res;
    memset(&req, 0, sizeof(req));
    memset(&res, 0, sizeof(res));
    res.body = cwist_sstring_create();
    char auth_val[512];
    snprintf(auth_val, sizeof(auth_val), "Bearer %s", token);
    cwist_http_header_add(&req.headers, "Authorization", auth_val);
    s_handler_reached = false;
    mw(&req, &res, dummy_next);
    assert(s_handler_reached == true);
    free_headers(req.headers);
    free_headers(res.headers);
    cwist_sstring_destroy(res.body);
    cwist_free(token);
}

/* #1508: an empty secret must not produce a working middleware. */
static void test_jwt_middleware_empty_secret(void) {
    printf("test_jwt_middleware_empty_secret...\n");
    assert(cwist_mw_jwt_auth("") == NULL);
}

static void plain_next(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    s_handler_reached = true;
    res->status_code = CWIST_HTTP_OK;
}

static void test_cors_config_middleware(void) {
    printf("test_cors_config_middleware...\n");

    /* Invalid configurations rejected */
    const char *wild[] = {"*"};
    assert(cwist_mw_cors_config(NULL, 1, false, NULL, NULL, 60) == NULL);
    assert(cwist_mw_cors_config(wild, 0, false, NULL, NULL, 60) == NULL);
    assert(cwist_mw_cors_config(wild, 1, true, NULL, NULL, 60) == NULL); /* wildcard + creds */
    const char *crlf[] = {"https://ok.example\r\nX-Evil: 1"};
    assert(cwist_mw_cors_config(crlf, 1, false, NULL, NULL, 60) == NULL);

    /* Deep copy + multi-origin + credentials + custom methods/headers/max-age */
    char o1[32] = "https://app.example";
    char o2[32] = "https://admin.example";
    char methods[32] = "GET, POST";
    char headers[64] = "X-Custom, Authorization";
    const char *origins[] = {o1, o2};
    cwist_middleware_func mw = cwist_mw_cors_config(origins, 2, true, methods, headers, 600);
    assert(mw != NULL);

    /* Deduplication returns same wrapper */
    assert(cwist_mw_cors_config(origins, 2, true, methods, headers, 600) == mw);

    /* Mutating caller buffers must not affect stored config */
    memset(o1, 'x', strlen(o1));
    memset(o2, 'x', strlen(o2));
    memset(methods, 'x', strlen(methods));
    memset(headers, 'x', strlen(headers));

    /* Preflight for second allowed origin */
    cwist_http_request req = {0};
    cwist_http_response res = {0};
    res.body = cwist_sstring_create();
    req.method = CWIST_HTTP_OPTIONS;
    cwist_http_header_add(&req.headers, "Origin", "https://admin.example");
    cwist_http_header_add(&req.headers, "Access-Control-Request-Method", "POST");
    s_handler_reached = false;
    mw(&req, &res, plain_next);
    assert(!s_handler_reached);
    assert(res.status_code == CWIST_HTTP_NO_CONTENT);
    assert(strcmp(cwist_http_header_get(res.headers, "Access-Control-Allow-Origin"),
                  "https://admin.example") == 0);
    assert(strcmp(cwist_http_header_get(res.headers, "Vary"), "Origin") == 0);
    assert(strcmp(cwist_http_header_get(res.headers, "Access-Control-Allow-Credentials"),
                  "true") == 0);
    assert(strcmp(cwist_http_header_get(res.headers, "Access-Control-Allow-Methods"),
                  "GET, POST") == 0);
    assert(strcmp(cwist_http_header_get(res.headers, "Access-Control-Allow-Headers"),
                  "X-Custom, Authorization") == 0);
    assert(strcmp(cwist_http_header_get(res.headers, "Access-Control-Max-Age"), "600") == 0);
    free_headers(req.headers);
    free_headers(res.headers);
    cwist_sstring_destroy(res.body);

    /* Simple GET for first allowed origin */
    memset(&req, 0, sizeof(req));
    memset(&res, 0, sizeof(res));
    res.body = cwist_sstring_create();
    req.method = CWIST_HTTP_GET;
    cwist_http_header_add(&req.headers, "Origin", "https://app.example");
    s_handler_reached = false;
    mw(&req, &res, plain_next);
    assert(s_handler_reached && res.status_code == CWIST_HTTP_OK);
    assert(strcmp(cwist_http_header_get(res.headers, "Access-Control-Allow-Origin"),
                  "https://app.example") == 0);
    assert(strcmp(cwist_http_header_get(res.headers, "Access-Control-Allow-Credentials"),
                  "true") == 0);
    free_headers(req.headers);
    free_headers(res.headers);
    cwist_sstring_destroy(res.body);

    /* Disallowed origin gets no CORS headers */
    memset(&req, 0, sizeof(req));
    memset(&res, 0, sizeof(res));
    res.body = cwist_sstring_create();
    req.method = CWIST_HTTP_GET;
    cwist_http_header_add(&req.headers, "Origin", "https://evil.example");
    s_handler_reached = false;
    mw(&req, &res, plain_next);
    assert(s_handler_reached);
    assert(cwist_http_header_get(res.headers, "Access-Control-Allow-Origin") == NULL);
    free_headers(req.headers);
    free_headers(res.headers);
    cwist_sstring_destroy(res.body);
}

static void test_rate_limit_headers(void) {
    printf("test_rate_limit_headers...\n");
    cwist_mw_rate_limit_reset();
    cwist_middleware_func rl = cwist_mw_rate_limit_ip(2);
    assert(rl != NULL);

    for (int i = 0; i < 3; i++) {
        cwist_http_request req = {0};
        cwist_http_response res = {0};
        res.body = cwist_sstring_create();
        s_handler_reached = false;
        rl(&req, &res, plain_next);

        const char *limit = cwist_http_header_get(res.headers, "X-RateLimit-Limit");
        const char *rem = cwist_http_header_get(res.headers, "X-RateLimit-Remaining");
        const char *reset = cwist_http_header_get(res.headers, "X-RateLimit-Reset");
        assert(limit && strcmp(limit, "2") == 0);
        assert(rem != NULL);
        assert(reset != NULL && reset[0] != '\0');
        if (i == 0) {
            assert(s_handler_reached && res.status_code == CWIST_HTTP_OK);
            assert(strcmp(rem, "1") == 0);
        } else if (i == 1) {
            assert(s_handler_reached && res.status_code == CWIST_HTTP_OK);
            assert(strcmp(rem, "0") == 0);
        } else {
            assert(!s_handler_reached && res.status_code == 429);
            assert(strcmp(rem, "0") == 0);
            assert(cwist_http_header_get(res.headers, "Retry-After") != NULL);
        }

        free_headers(res.headers);
        cwist_sstring_destroy(res.body);
    }
    cwist_mw_rate_limit_reset();
}

int main(void) {
    test_jwt_middleware_empty_secret();
    test_jwt_middleware_secret_dedup();
    test_jwt_middleware_copies_secret();
    test_jwt_middleware_bearer_case_and_whitespace();
    test_cors_config_middleware();
    test_rate_limit_headers();
    printf("All test_middleware_jwt tests passed!\n");
    return 0;
}
