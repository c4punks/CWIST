#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/csrf.h>
#include <cwist/net/http/http.h>
#include <cwist/net/http/session.h>
#include <openssl/hmac.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>

static int next_called = 0;

static void test_next(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    (void)res;
    next_called = 1;
}

static int response_has_set_cookie(cwist_http_response *res, const char *name) {
    cwist_http_header_node *curr = res->headers;
    while (curr) {
        if (curr->key && curr->value && strcasecmp(curr->key->data, "Set-Cookie") == 0 &&
            strncmp(curr->value->data, name, strlen(name)) == 0) {
            return 1;
        }
        curr = curr->next;
    }
    return 0;
}

static void test_csrf_safe_issues_cookie(void) {
    cwist_app *app = cwist_app_create();
    cwist_middleware_func mw = cwist_mw_csrf(app);

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->method = CWIST_HTTP_GET;

    next_called = 0;
    mw(req, res, test_next);

    assert(next_called == 1);
    assert(response_has_set_cookie(res, "csrf_token"));
    assert(req->csrf_token != NULL);

    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    cwist_app_destroy(app);
    printf("[csrf] safe GET issues cookie OK\n");
}

static void test_csrf_unsafe_missing_rejected(void) {
    cwist_app *app = cwist_app_create();
    cwist_middleware_func mw = cwist_mw_csrf(app);

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->method = CWIST_HTTP_POST;

    next_called = 0;
    mw(req, res, test_next);

    assert(next_called == 0);
    assert(res->status_code == CWIST_HTTP_FORBIDDEN);

    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    cwist_app_destroy(app);
    printf("[csrf] unsafe without cookie rejected OK\n");
}

static void test_csrf_unsafe_with_token_accepted(void) {
    cwist_app *app = cwist_app_create();
    cwist_middleware_func mw = cwist_mw_csrf(app);

    /* First GET to obtain a token. */
    cwist_http_request *req_get = cwist_http_request_create();
    cwist_http_response *res_get = cwist_http_response_create();
    req_get->method = CWIST_HTTP_GET;
    mw(req_get, res_get, test_next);
    const char *token = cwist_csrf_token(req_get);
    assert(token != NULL);

    /* Now POST with matching token in form body. */
    cwist_http_request *req_post = cwist_http_request_create();
    cwist_http_response *res_post = cwist_http_response_create();
    req_post->method = CWIST_HTTP_POST;

    char cookie_header[256];
    snprintf(cookie_header, sizeof(cookie_header), "csrf_token=%s", token);
    cwist_http_header_add(&req_post->headers, "Cookie", cookie_header);

    char body[512];
    snprintf(body, sizeof(body), "_csrf=%s&foo=bar", token);
    cwist_sstring_assign(req_post->body, body);

    next_called = 0;
    mw(req_post, res_post, test_next);

    assert(next_called == 1);
    assert(res_post->status_code == CWIST_HTTP_OK);

    cwist_http_response_destroy(res_get);
    cwist_http_request_destroy(req_get);
    cwist_http_response_destroy(res_post);
    cwist_http_request_destroy(req_post);
    cwist_app_destroy(app);
    printf("[csrf] unsafe with matching token accepted OK\n");
}

static void test_csrf_multipart_form_token(void) {
    cwist_app *app = cwist_app_create();
    cwist_middleware_func mw = cwist_mw_csrf(app);
    cwist_http_request *seed = cwist_http_request_create();
    cwist_http_response *seed_res = cwist_http_response_create();
    seed->method = CWIST_HTTP_GET;
    mw(seed, seed_res, test_next);
    const char *token = cwist_csrf_token(seed);
    assert(token != NULL);

    cwist_http_request *post = cwist_http_request_create();
    cwist_http_response *post_res = cwist_http_response_create();
    post->method = CWIST_HTTP_POST;
    char cookie[192];
    snprintf(cookie, sizeof(cookie), "csrf_token=%s", token);
    cwist_http_header_add(&post->headers, "Cookie", cookie);
    cwist_http_header_add(&post->headers, "Content-Type",
                          "multipart/form-data; boundary=CsrfBoundary");
    char body[1024];
    snprintf(body, sizeof(body),
             "--CsrfBoundary\r\nContent-Disposition: form-data; name=\"_csrf\"\r\n\r\n"
             "%s\r\n--CsrfBoundary--\r\n",
             token);
    cwist_sstring_assign(post->body, body);
    next_called = 0;
    mw(post, post_res, test_next);
    assert(next_called == 1);

    cwist_http_response_destroy(seed_res);
    cwist_http_request_destroy(seed);
    cwist_http_response_destroy(post_res);
    cwist_http_request_destroy(post);
    cwist_app_destroy(app);
    printf("[csrf] multipart form token accepted OK\n");
}

static void test_csrf_url_encoded_header_and_rejection(void) {
    cwist_app *app = cwist_app_create();
    cwist_middleware_func mw = cwist_mw_csrf(app);
    cwist_http_request *seed = cwist_http_request_create();
    cwist_http_response *seed_res = cwist_http_response_create();
    seed->method = CWIST_HTTP_GET;
    mw(seed, seed_res, test_next);
    const char *token = cwist_csrf_token(seed);
    assert(token && strlen(token) == 129);
    cwist_http_request *post = cwist_http_request_create();
    cwist_http_response *post_res = cwist_http_response_create();
    post->method = CWIST_HTTP_POST;
    char cookie[192];
    snprintf(cookie, sizeof(cookie), "csrf_token=%s", token);
    cwist_http_header_add(&post->headers, "Cookie", cookie);
    cwist_http_header_add(&post->headers, "X-CSRF-Token", token);
    next_called = 0;
    mw(post, post_res, test_next);
    assert(next_called == 1);
    cwist_http_response_destroy(post_res);
    cwist_http_request_destroy(post);
    post = cwist_http_request_create();
    post_res = cwist_http_response_create();
    post->method = CWIST_HTTP_POST;
    cwist_http_header_add(&post->headers, "Cookie", cookie);
    cwist_sstring_assign(post->body, "_csrf=wrong");
    next_called = 0;
    mw(post, post_res, test_next);
    assert(next_called == 0 && post_res->status_code == CWIST_HTTP_FORBIDDEN);
    cwist_http_response_destroy(post_res);
    cwist_http_request_destroy(post);
    const char *malformed[] = {"_csrf=%", "_csrf=%A", "_csrf=%GG", "_csrf=%00"};
    for (size_t i = 0; i < sizeof(malformed) / sizeof(malformed[0]); i++) {
        post = cwist_http_request_create();
        post_res = cwist_http_response_create();
        post->method = CWIST_HTTP_POST;
        cwist_http_header_add(&post->headers, "Cookie", cookie);
        cwist_sstring_assign(post->body, malformed[i]);
        next_called = 0;
        mw(post, post_res, test_next);
        assert(next_called == 0 && post_res->status_code == CWIST_HTTP_FORBIDDEN);
        cwist_http_response_destroy(post_res);
        cwist_http_request_destroy(post);
    }
    cwist_http_response_destroy(seed_res);
    cwist_http_request_destroy(seed);
    cwist_app_destroy(app);
}

static void test_csrf_rejects_unsigned_cookie(void) {
    cwist_app *app = cwist_app_create();
    cwist_middleware_func mw = cwist_mw_csrf(app);
    cwist_http_request *post = cwist_http_request_create();
    cwist_http_response *post_res = cwist_http_response_create();
    post->method = CWIST_HTTP_POST;
    cwist_http_header_add(&post->headers, "Cookie", "csrf_token=x");
    cwist_sstring_assign(post->body, "_csrf=x");
    next_called = 0;
    mw(post, post_res, test_next);
    assert(next_called == 0 && post_res->status_code == CWIST_HTTP_FORBIDDEN);
    const char *set_cookie = cwist_http_header_get(post_res->headers, "Set-Cookie");
    assert(set_cookie && strstr(set_cookie, "; Secure") != NULL);
    cwist_http_response_destroy(post_res);
    cwist_http_request_destroy(post);
    cwist_app_destroy(app);
    printf("[csrf] unsigned cookie rejected OK\n");
}

static void test_csrf_session_binding_and_origin_checks(void) {
    cwist_app *app = cwist_app_create();
    app->session_secret = strdup("test-shared-secret");
    cwist_middleware_func mw = cwist_mw_csrf(app);

    /* Mint token bound to session A. */
    cwist_http_request *req_a = cwist_http_request_create();
    cwist_http_response *res_a = cwist_http_response_create();
    req_a->method = CWIST_HTTP_GET;
    cwist_http_header_add(&req_a->headers, "Cookie", "cwist_session=sessionA");
    mw(req_a, res_a, test_next);
    const char *tok_a = cwist_csrf_token(req_a);
    assert(tok_a && strlen(tok_a) == 129);

    /* Matching session A + matching Origin + same-origin Sec-Fetch-Site passes. */
    cwist_http_request *ok_req = cwist_http_request_create();
    cwist_http_response *ok_res = cwist_http_response_create();
    ok_req->method = CWIST_HTTP_POST;
    char cookie_a[256];
    snprintf(cookie_a, sizeof(cookie_a), "cwist_session=sessionA; csrf_token=%s", tok_a);
    cwist_http_header_add(&ok_req->headers, "Cookie", cookie_a);
    cwist_http_header_add(&ok_req->headers, "X-CSRF-Token", tok_a);
    cwist_http_header_add(&ok_req->headers, "Host", "example.com");
    cwist_http_header_add(&ok_req->headers, "Origin", "https://example.com");
    cwist_http_header_add(&ok_req->headers, "Sec-Fetch-Site", "same-origin");
    next_called = 0;
    mw(ok_req, ok_res, test_next);
    assert(next_called == 1 && ok_res->status_code == CWIST_HTTP_OK);
    cwist_http_response_destroy(ok_res);
    cwist_http_request_destroy(ok_req);

    /* Replaying session A's token under session B is rejected. */
    cwist_http_request *req_b = cwist_http_request_create();
    cwist_http_response *res_b = cwist_http_response_create();
    req_b->method = CWIST_HTTP_POST;
    char cookie_b[256];
    snprintf(cookie_b, sizeof(cookie_b), "cwist_session=sessionB; csrf_token=%s", tok_a);
    cwist_http_header_add(&req_b->headers, "Cookie", cookie_b);
    cwist_http_header_add(&req_b->headers, "X-CSRF-Token", tok_a);
    next_called = 0;
    mw(req_b, res_b, test_next);
    assert(next_called == 0 && res_b->status_code == CWIST_HTTP_FORBIDDEN);
    cwist_http_response_destroy(res_b);
    cwist_http_request_destroy(req_b);

    /* Replaying session A's token without a session cookie is rejected. */
    cwist_http_request *req_nosess = cwist_http_request_create();
    cwist_http_response *res_nosess = cwist_http_response_create();
    req_nosess->method = CWIST_HTTP_POST;
    char cookie_only[256];
    snprintf(cookie_only, sizeof(cookie_only), "csrf_token=%s", tok_a);
    cwist_http_header_add(&req_nosess->headers, "Cookie", cookie_only);
    cwist_http_header_add(&req_nosess->headers, "X-CSRF-Token", tok_a);
    next_called = 0;
    mw(req_nosess, res_nosess, test_next);
    assert(next_called == 0 && res_nosess->status_code == CWIST_HTTP_FORBIDDEN);
    cwist_http_response_destroy(res_nosess);
    cwist_http_request_destroy(req_nosess);

    /* Sec-Fetch-Site: cross-site rejected. */
    cwist_http_request *sfs_req = cwist_http_request_create();
    cwist_http_response *sfs_res = cwist_http_response_create();
    sfs_req->method = CWIST_HTTP_POST;
    cwist_http_header_add(&sfs_req->headers, "Cookie", cookie_a);
    cwist_http_header_add(&sfs_req->headers, "X-CSRF-Token", tok_a);
    cwist_http_header_add(&sfs_req->headers, "Sec-Fetch-Site", "cross-site");
    next_called = 0;
    mw(sfs_req, sfs_res, test_next);
    assert(next_called == 0 && sfs_res->status_code == CWIST_HTTP_FORBIDDEN);
    cwist_http_response_destroy(sfs_res);
    cwist_http_request_destroy(sfs_req);

    /* Origin mismatch and Origin: null rejected. */
    const char *bad_origins[] = {"https://evil.example", "null", "javascript://example.com"};
    for (size_t i = 0; i < sizeof(bad_origins) / sizeof(bad_origins[0]); i++) {
        cwist_http_request *orig_req = cwist_http_request_create();
        cwist_http_response *orig_res = cwist_http_response_create();
        orig_req->method = CWIST_HTTP_POST;
        cwist_http_header_add(&orig_req->headers, "Cookie", cookie_a);
        cwist_http_header_add(&orig_req->headers, "X-CSRF-Token", tok_a);
        cwist_http_header_add(&orig_req->headers, "Host", "example.com");
        cwist_http_header_add(&orig_req->headers, "Origin", bad_origins[i]);
        next_called = 0;
        mw(orig_req, orig_res, test_next);
        assert(next_called == 0 && orig_res->status_code == CWIST_HTTP_FORBIDDEN);
        cwist_http_response_destroy(orig_res);
        cwist_http_request_destroy(orig_req);
    }

    /* Token signed with raw session_secret (no domain separation) is rejected. */
    {
        char nonce[65];
        memset(nonce, 'a', 64);
        nonce[64] = '\0';
        unsigned char raw_dig[32];
        unsigned int raw_len = 0;
        assert(HMAC(EVP_sha256(), app->session_secret, (int)strlen(app->session_secret),
                    (const unsigned char *)nonce, 64, raw_dig, &raw_len) &&
               raw_len == 32);
        static const char hex[] = "0123456789abcdef";
        char raw_tok[130];
        memcpy(raw_tok, nonce, 64);
        raw_tok[64] = '.';
        for (size_t i = 0; i < 32; i++) {
            raw_tok[65 + 2 * i] = hex[raw_dig[i] >> 4];
            raw_tok[65 + 2 * i + 1] = hex[raw_dig[i] & 15U];
        }
        raw_tok[129] = '\0';
        cwist_http_request *raw_req = cwist_http_request_create();
        cwist_http_response *raw_res = cwist_http_response_create();
        raw_req->method = CWIST_HTTP_POST;
        char raw_cookie[256];
        snprintf(raw_cookie, sizeof(raw_cookie), "csrf_token=%s", raw_tok);
        cwist_http_header_add(&raw_req->headers, "Cookie", raw_cookie);
        cwist_http_header_add(&raw_req->headers, "X-CSRF-Token", raw_tok);
        next_called = 0;
        mw(raw_req, raw_res, test_next);
        assert(next_called == 0 && raw_res->status_code == CWIST_HTTP_FORBIDDEN);
        cwist_http_response_destroy(raw_res);
        cwist_http_request_destroy(raw_req);
    }

    cwist_http_response_destroy(res_a);
    cwist_http_request_destroy(req_a);
    cwist_app_destroy(app);
    printf("[csrf] session binding and origin checks OK\n");
}

static void test_csrf_multi_cookie_headers_and_rotation(void) {
    cwist_app *app = cwist_app_create();
    app->session_secret = strdup("h2-multi-cookie-secret");
    cwist_middleware_func mw = cwist_mw_csrf(app);

    /* Issue token when session cookie is in a separate Cookie header node (HTTP/2). */
    cwist_http_request *seed = cwist_http_request_create();
    cwist_http_response *seed_res = cwist_http_response_create();
    seed->app = app;
    seed->method = CWIST_HTTP_GET;
    cwist_http_header_add(&seed->headers, "Cookie", "other=1");
    cwist_http_header_add(&seed->headers, "Cookie", "cwist_session=sessH2");
    next_called = 0;
    mw(seed, seed_res, test_next);
    assert(next_called == 1);
    const char *tok = cwist_csrf_token(seed);
    assert(tok && strlen(tok) == 129);

    /* POST with csrf_token and cwist_session split across separate Cookie nodes. */
    cwist_http_request *post = cwist_http_request_create();
    cwist_http_response *post_res = cwist_http_response_create();
    post->app = app;
    post->method = CWIST_HTTP_POST;
    char csrf_cookie[256];
    snprintf(csrf_cookie, sizeof(csrf_cookie), "csrf_token=%s", tok);
    cwist_http_header_add(&post->headers, "Cookie", "cwist_session=sessH2");
    cwist_http_header_add(&post->headers, "Cookie", csrf_cookie);
    cwist_http_header_add(&post->headers, "X-CSRF-Token", tok);
    next_called = 0;
    mw(post, post_res, test_next);
    assert(next_called == 1 && post_res->status_code == CWIST_HTTP_OK);

    /* Rotate token on the active request/response. */
    cwist_error_t bad_err = cwist_csrf_rotate_token(NULL, post_res);
    assert(!cwist_error_is_ok(&bad_err));
    bad_err = cwist_csrf_rotate_token(post, NULL);
    assert(!cwist_error_is_ok(&bad_err));

    cwist_error_t rot_err = cwist_csrf_rotate_token(post, post_res);
    assert(cwist_error_is_ok(&rot_err));
    assert(response_has_set_cookie(post_res, "csrf_token="));
    const char *rotated = cwist_csrf_token(post);
    assert(rotated && strlen(rotated) == 129 && strcmp(rotated, tok) != 0);

    /* Rotated token validates on a subsequent POST with split Cookie headers. */
    cwist_http_request *post2 = cwist_http_request_create();
    cwist_http_response *post2_res = cwist_http_response_create();
    post2->app = app;
    post2->method = CWIST_HTTP_POST;
    snprintf(csrf_cookie, sizeof(csrf_cookie), "csrf_token=%s", rotated);
    cwist_http_header_add(&post2->headers, "Cookie", csrf_cookie);
    cwist_http_header_add(&post2->headers, "Cookie", "cwist_session=sessH2");
    cwist_http_header_add(&post2->headers, "X-CSRF-Token", rotated);
    next_called = 0;
    mw(post2, post2_res, test_next);
    assert(next_called == 1 && post2_res->status_code == CWIST_HTTP_OK);

    /* Wrong session in second Cookie node rejects rotated token. */
    cwist_http_request *post3 = cwist_http_request_create();
    cwist_http_response *post3_res = cwist_http_response_create();
    post3->app = app;
    post3->method = CWIST_HTTP_POST;
    cwist_http_header_add(&post3->headers, "Cookie", csrf_cookie);
    cwist_http_header_add(&post3->headers, "Cookie", "cwist_session=wrongSess");
    cwist_http_header_add(&post3->headers, "X-CSRF-Token", rotated);
    next_called = 0;
    mw(post3, post3_res, test_next);
    assert(next_called == 0 && post3_res->status_code == CWIST_HTTP_FORBIDDEN);

    cwist_http_response_destroy(post3_res);
    cwist_http_request_destroy(post3);
    cwist_http_response_destroy(post2_res);
    cwist_http_request_destroy(post2);
    cwist_http_response_destroy(post_res);
    cwist_http_request_destroy(post);
    cwist_http_response_destroy(seed_res);
    cwist_http_request_destroy(seed);
    cwist_app_destroy(app);
    printf("[csrf] multi-cookie headers and token rotation OK\n");
}

static void extract_set_cookie_val(cwist_http_response *res, const char *name, char *out,
                                   size_t out_cap) {
    out[0] = '\0';
    size_t nlen = strlen(name);
    for (cwist_http_header_node *curr = res->headers; curr; curr = curr->next) {
        if (curr->key && curr->value && strcasecmp(curr->key->data, "Set-Cookie") == 0 &&
            strncmp(curr->value->data, name, nlen) == 0 && curr->value->data[nlen] == '=') {
            const char *val = curr->value->data + nlen + 1;
            const char *semi = strchr(val, ';');
            size_t len = semi ? (size_t)(semi - val) : strlen(val);
            if (len >= out_cap) len = out_cap - 1;
            memcpy(out, val, len);
            out[len] = '\0';
        }
    }
}

static void login_rotate_handler(cwist_http_request *req, cwist_http_response *res) {
    assert(req->session != NULL);
    assert(cwist_session_set(req->session, "uid", "42") == 0);
    cwist_error_t err = cwist_csrf_rotate_token(req, res);
    assert(cwist_error_is_ok(&err));
    res->status_code = CWIST_HTTP_OK;
    next_called = 1;
}

static void logout_rotate_handler(cwist_http_request *req, cwist_http_response *res) {
    assert(req->session != NULL);
    cwist_session_invalidate(req->session);
    cwist_error_t err = cwist_csrf_rotate_token(req, res);
    assert(cwist_error_is_ok(&err));
    res->status_code = CWIST_HTTP_OK;
    next_called = 1;
}

static cwist_middleware_func g_chain_csrf_mw = NULL;
static cwist_handler_func g_chain_leaf = NULL;
static void session_to_csrf_bridge(cwist_http_request *req, cwist_http_response *res) {
    g_chain_csrf_mw(req, res, g_chain_leaf);
}

static void test_csrf_rotate_login_and_logout_with_session(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_use_session(app, "csrf-session-rotate-secret-012345") == 0);
    cwist_middleware_func sess_mw = cwist_mw_session(app);
    cwist_middleware_func csrf_mw = cwist_mw_csrf(app);
    g_chain_csrf_mw = csrf_mw;

    /* 1. Anonymous GET seeds initial CSRF token. */
    cwist_http_request *get_req = cwist_http_request_create();
    cwist_http_response *get_res = cwist_http_response_create();
    get_req->app = app;
    get_req->method = CWIST_HTTP_GET;
    g_chain_leaf = test_next;
    next_called = 0;
    sess_mw(get_req, get_res, session_to_csrf_bridge);
    assert(next_called == 1);
    char anon_tok[256];
    extract_set_cookie_val(get_res, "csrf_token", anon_tok, sizeof(anon_tok));
    assert(strlen(anon_tok) == 129);
    cwist_http_response_destroy(get_res);
    cwist_http_request_destroy(get_req);

    /* 2. Login POST sets session data + rotates CSRF before commit. */
    cwist_http_request *login_req = cwist_http_request_create();
    cwist_http_response *login_res = cwist_http_response_create();
    login_req->app = app;
    login_req->method = CWIST_HTTP_POST;
    char hdr[512];
    snprintf(hdr, sizeof(hdr), "csrf_token=%s", anon_tok);
    cwist_http_header_add(&login_req->headers, "Cookie", hdr);
    cwist_http_header_add(&login_req->headers, "X-CSRF-Token", anon_tok);
    g_chain_leaf = login_rotate_handler;
    next_called = 0;
    sess_mw(login_req, login_res, session_to_csrf_bridge);
    assert(next_called == 1 && login_res->status_code == CWIST_HTTP_OK);
    char sess_cookie[4096];
    char login_tok[256];
    extract_set_cookie_val(login_res, "cwist_session", sess_cookie, sizeof(sess_cookie));
    extract_set_cookie_val(login_res, "csrf_token", login_tok, sizeof(login_tok));
    assert(sess_cookie[0] != '\0' && strlen(login_tok) == 129 && strcmp(login_tok, anon_tok) != 0);
    cwist_http_response_destroy(login_res);
    cwist_http_request_destroy(login_req);

    /* 3. Authenticated POST with split H2 Cookie headers succeeds, then logs out + rotates CSRF. */
    cwist_http_request *logout_req = cwist_http_request_create();
    cwist_http_response *logout_res = cwist_http_response_create();
    logout_req->app = app;
    logout_req->method = CWIST_HTTP_POST;
    snprintf(hdr, sizeof(hdr), "csrf_token=%s", login_tok);
    cwist_http_header_add(&logout_req->headers, "Cookie", hdr);
    char sess_hdr[4200];
    snprintf(sess_hdr, sizeof(sess_hdr), "cwist_session=%s", sess_cookie);
    cwist_http_header_add(&logout_req->headers, "Cookie", sess_hdr);
    cwist_http_header_add(&logout_req->headers, "X-CSRF-Token", login_tok);
    g_chain_leaf = logout_rotate_handler;
    next_called = 0;
    sess_mw(logout_req, logout_res, session_to_csrf_bridge);
    assert(next_called == 1 && logout_res->status_code == CWIST_HTTP_OK);
    char post_logout_tok[256];
    extract_set_cookie_val(logout_res, "csrf_token", post_logout_tok, sizeof(post_logout_tok));
    assert(strlen(post_logout_tok) == 129 && strcmp(post_logout_tok, login_tok) != 0);
    cwist_http_response_destroy(logout_res);
    cwist_http_request_destroy(logout_req);

    /* 4. Subsequent anonymous POST with post-logout rotated CSRF token succeeds. */
    cwist_http_request *anon_post = cwist_http_request_create();
    cwist_http_response *anon_post_res = cwist_http_response_create();
    anon_post->app = app;
    anon_post->method = CWIST_HTTP_POST;
    snprintf(hdr, sizeof(hdr), "csrf_token=%s", post_logout_tok);
    cwist_http_header_add(&anon_post->headers, "Cookie", hdr);
    cwist_http_header_add(&anon_post->headers, "X-CSRF-Token", post_logout_tok);
    g_chain_leaf = test_next;
    next_called = 0;
    sess_mw(anon_post, anon_post_res, session_to_csrf_bridge);
    assert(next_called == 1 && anon_post_res->status_code == CWIST_HTTP_OK);
    cwist_http_response_destroy(anon_post_res);
    cwist_http_request_destroy(anon_post);

    cwist_app_destroy(app);
    printf("[csrf] login/logout rotation with session middleware OK\n");
}

static void test_csrf_origin_default_ports(void) {
    cwist_app *app = cwist_app_create();
    cwist_middleware_func mw = cwist_mw_csrf(app);

    cwist_http_request *seed = cwist_http_request_create();
    cwist_http_response *seed_res = cwist_http_response_create();
    seed->method = CWIST_HTTP_GET;
    mw(seed, seed_res, test_next);
    const char *tok = cwist_csrf_token(seed);
    assert(tok != NULL);
    char cookie[256];
    snprintf(cookie, sizeof(cookie), "csrf_token=%s", tok);

    struct {
        const char *origin;
        const char *host;
        bool expect_ok;
    } cases[] = {
        {"https://example.com", "example.com:443", true},
        {"https://example.com:443", "example.com", true},
        {"http://example.com", "example.com:80", true},
        {"http://example.com:80", "example.com", true},
        {"https://[::1]:443", "[::1]", true},
        {"https://[::1]", "[::1]:443", true},
        {"https://example.com", "example.com:80", false},
        {"http://example.com:443", "example.com", false},
        {"https://example.com:8443", "example.com", false},
        {"https://example.com:443", "other.example:443", false},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        cwist_http_request *req = cwist_http_request_create();
        cwist_http_response *res = cwist_http_response_create();
        req->app = app;
        req->method = CWIST_HTTP_POST;
        cwist_http_header_add(&req->headers, "Cookie", cookie);
        cwist_http_header_add(&req->headers, "X-CSRF-Token", tok);
        cwist_http_header_add(&req->headers, "Origin", cases[i].origin);
        cwist_http_header_add(&req->headers, "Host", cases[i].host);
        next_called = 0;
        mw(req, res, test_next);
        if (cases[i].expect_ok) {
            assert(next_called == 1 && res->status_code == CWIST_HTTP_OK);
        } else {
            assert(next_called == 0 && res->status_code == CWIST_HTTP_FORBIDDEN);
        }
        cwist_http_response_destroy(res);
        cwist_http_request_destroy(req);
    }

    cwist_http_response_destroy(seed_res);
    cwist_http_request_destroy(seed);
    cwist_app_destroy(app);
    printf("[csrf] default port normalization OK\n");
}

int main(void) {
    test_csrf_safe_issues_cookie();
    test_csrf_unsafe_missing_rejected();
    test_csrf_unsafe_with_token_accepted();
    test_csrf_multipart_form_token();
    test_csrf_url_encoded_header_and_rejection();
    test_csrf_rejects_unsigned_cookie();
    test_csrf_session_binding_and_origin_checks();
    test_csrf_multi_cookie_headers_and_rotation();
    test_csrf_rotate_login_and_logout_with_session();
    test_csrf_origin_default_ports();
    printf("All CSRF tests passed.\n");
    return 0;
}
