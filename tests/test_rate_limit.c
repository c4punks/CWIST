/**
 * @file test_rate_limit.c
 * @brief Unit tests for token-bucket rate limiting middleware.
 */

#include <cwist/sys/app/middleware.h>
#include <cwist/net/http/http.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

static int test_peer_fd(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(listener, 1) == 0);
    socklen_t addr_len = sizeof(addr);
    assert(getsockname(listener, (struct sockaddr *)&addr, &addr_len) == 0);
    int client = socket(AF_INET, SOCK_STREAM, 0);
    assert(client >= 0);
    assert(connect(client, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    int peer = accept(listener, NULL, NULL);
    assert(peer >= 0);
    close(client);
    close(listener);
    return peer;
}

static void dummy_next(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    res->status_code = CWIST_HTTP_OK;
}

void test_rate_limit_blocks_after_burst(void) {
    printf("test_rate_limit_blocks_after_burst...\n");
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->client_fd = test_peer_fd();
    assert(req->client_fd >= 0);

    cwist_middleware_func mw = cwist_mw_rate_limit_ip(2); /* 2 req/min */
    mw(req, res, dummy_next);
    assert(res->status_code == CWIST_HTTP_OK);
    mw(req, res, dummy_next);
    assert(res->status_code == CWIST_HTTP_OK);
    mw(req, res, dummy_next); /* 3rd should be blocked */
    assert(res->status_code == 429);

    close(req->client_fd);
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
    cwist_mw_rate_limit_reset();
    printf("  OK\n");
}

void test_rate_limit_respects_param(void) {
    printf("test_rate_limit_respects_param...\n");
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->client_fd = test_peer_fd();
    assert(req->client_fd >= 0);

    cwist_middleware_func mw = cwist_mw_rate_limit_ip(1); /* 1 req/min */
    mw(req, res, dummy_next);
    assert(res->status_code == CWIST_HTTP_OK);
    mw(req, res, dummy_next); /* 2nd blocked immediately */
    assert(res->status_code == 429);

    close(req->client_fd);
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
    printf("  OK\n");
}

void test_rate_limit_instances_are_independent(void) {
    printf("test_rate_limit_instances_are_independent...\n");
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->client_fd = test_peer_fd();
    assert(req->client_fd >= 0);
    cwist_middleware_func first = cwist_mw_rate_limit_ip(1);
    cwist_middleware_func second = cwist_mw_rate_limit_ip(1);
    assert(first && second && first != second);

    first(req, res, dummy_next);
    assert(res->status_code == CWIST_HTTP_OK);
    second(req, res, dummy_next);
    assert(res->status_code == CWIST_HTTP_OK);
    first(req, res, dummy_next);
    assert(res->status_code == 429);
    second(req, res, dummy_next);
    assert(res->status_code == 429);

    close(req->client_fd);
    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
    cwist_mw_rate_limit_reset();
    printf("  OK\n");
}

#if defined(__linux__)
static int test_peer_fd_ip(const char *ip_str) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    struct sockaddr_in laddr = {.sin_family = AF_INET};
    assert(inet_pton(AF_INET, "127.0.0.1", &laddr.sin_addr) == 1);
    assert(bind(listener, (struct sockaddr *)&laddr, sizeof(laddr)) == 0);
    assert(listen(listener, 1) == 0);
    socklen_t addr_len = sizeof(laddr);
    assert(getsockname(listener, (struct sockaddr *)&laddr, &addr_len) == 0);

    int client = socket(AF_INET, SOCK_STREAM, 0);
    assert(client >= 0);
    struct sockaddr_in caddr = {.sin_family = AF_INET};
    assert(inet_pton(AF_INET, ip_str, &caddr.sin_addr) == 1);
    assert(bind(client, (struct sockaddr *)&caddr, sizeof(caddr)) == 0);
    assert(connect(client, (struct sockaddr *)&laddr, sizeof(laddr)) == 0);

    int peer = accept(listener, NULL, NULL);
    assert(peer >= 0);
    close(client);
    close(listener);
    return peer;
}

static void test_rate_limit_saturation_preserves_active_bucket(void) {
    printf("test_rate_limit_saturation_preserves_active_bucket...\n");
    cwist_middleware_func mw = cwist_mw_rate_limit_ip(1); /* 1 req/min */
    cwist_middleware_func other = cwist_mw_rate_limit_ip(1);
    assert(mw && other && mw != other);

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();

    /* Exhaust the victim IP bucket on both limiter slots. */
    req->client_fd = test_peer_fd_ip("127.0.0.1");
    res->status_code = 0;
    mw(req, res, dummy_next);
    assert(res->status_code == CWIST_HTTP_OK);
    res->status_code = 0;
    mw(req, res, dummy_next);
    assert(res->status_code == 429);
    res->status_code = 0;
    other(req, res, dummy_next);
    assert(res->status_code == CWIST_HTTP_OK);
    res->status_code = 0;
    other(req, res, dummy_next);
    assert(res->status_code == 429);
    close(req->client_fd);

    /* Saturate the first slot with > 1024 distinct active source IPs. */
    for (int i = 0; i < 1030; i++) {
        char ip[32];
        snprintf(ip, sizeof(ip), "127.1.%d.%d", i / 250, (i % 250) + 1);
        req->client_fd = test_peer_fd_ip(ip);
        res->status_code = 0;
        mw(req, res, dummy_next);
        close(req->client_fd);
    }

    /* Extra unseen IPs past 1024 share the overflow bucket and get 429. */
    req->client_fd = test_peer_fd_ip("127.2.0.1");
    res->status_code = 0;
    mw(req, res, dummy_next);
    assert(res->status_code == 429);
    close(req->client_fd);

    /* Victim IP must remain throttled on both slots. */
    req->client_fd = test_peer_fd_ip("127.0.0.1");
    res->status_code = 0;
    mw(req, res, dummy_next);
    assert(res->status_code == 429);
    res->status_code = 0;
    other(req, res, dummy_next);
    assert(res->status_code == 429);
    close(req->client_fd);

    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
    cwist_mw_rate_limit_reset();
    printf("  OK\n");
}
#endif

void test_rate_limit_null_ip_fallback(void) {
    printf("test_rate_limit_null_ip_fallback...\n");
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->client_fd = -1; /* cwist_http_request_client_ip returns NULL */

    cwist_middleware_func mw = cwist_mw_rate_limit_ip(2);
    res->status_code = 0;
    mw(req, res, dummy_next);
    assert(res->status_code == CWIST_HTTP_OK);
    res->status_code = 0;
    mw(req, res, dummy_next);
    assert(res->status_code == CWIST_HTTP_OK);
    res->status_code = 0;
    mw(req, res, dummy_next); /* 3rd blocked by shared "unknown" bucket */
    assert(res->status_code == 429);

    cwist_http_request_destroy(req);
    cwist_http_response_destroy(res);
    cwist_mw_rate_limit_reset();
    printf("  OK\n");
}

int main(void) {
    test_rate_limit_blocks_after_burst();
    test_rate_limit_respects_param();
    test_rate_limit_instances_are_independent();
    test_rate_limit_null_ip_fallback();
#if defined(__linux__)
    test_rate_limit_saturation_preserves_active_bucket();
#endif
    printf("All rate limit tests passed.\n");
    return 0;
}
