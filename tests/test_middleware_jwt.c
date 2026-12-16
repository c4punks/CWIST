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

int main(void) {
    test_jwt_middleware_empty_secret();
    test_jwt_middleware_secret_dedup();
    test_jwt_middleware_copies_secret();
    test_jwt_middleware_bearer_case_and_whitespace();
    printf("All test_middleware_jwt tests passed!\n");
    return 0;
}
