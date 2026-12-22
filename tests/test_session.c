#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/app.h>
#include <cwist/sys/session/session_manager.h>
#include <cwist/net/http/session.h>
#include <cwist/net/http/http.h>
#include <cwist/net/http/cookie.h>
#include <cwist/net/http/async.h>
#include <cwist/core/mem/gc.h>
#include "../src/net/http/async_internal.h"
#include "../src/net/http/session_internal.h"
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <assert.h>
#include <errno.h>
#include <unistd.h>

#ifdef CWIST_TEST_WRAP
static int entropy_read_mode;
static int entropy_read_calls;

ssize_t __real_read(int fd, void *buf, size_t count);
ssize_t __wrap_read(int fd, void *buf, size_t count) {
    if (!entropy_read_mode) return __real_read(fd, buf, count);
    if (entropy_read_calls++ == 0) {
        errno = EINTR;
        return -1;
    }
    size_t chunk = count > 3 ? 3 : count;
    return __real_read(fd, buf, chunk);
}
#endif

static void test_entropy_short_reads(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
#ifdef CWIST_TEST_WRAP
    entropy_read_mode = 1;
    entropy_read_calls = 0;
#endif
    assert(cwist_app_use_session(app, NULL) == 0);
#ifdef CWIST_TEST_WRAP
    entropy_read_mode = 0;
#endif
    assert(app->session_secret && strlen(app->session_secret) == 64);
    cwist_app_destroy(app);
}

#ifdef CWIST_TEST_WRAP
static int fail_alloc;
void *__real_cwist_alloc(size_t size);
void *__wrap_cwist_alloc(size_t size) {
    if (fail_alloc) return NULL;
    return __real_cwist_alloc(size);
}

static const char *fail_json_key;
cJSON *__real_cJSON_AddStringToObject(cJSON *object, const char *name, const char *string);
cJSON *__wrap_cJSON_AddStringToObject(cJSON *object, const char *name, const char *string) {
    if (fail_json_key && name && strcmp(name, fail_json_key) == 0) return NULL;
    return __real_cJSON_AddStringToObject(object, name, string);
}
#endif

#ifdef CWIST_TEST_WRAP
static void test_session_allocation_failures(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_use_session(app, "secret") == 0);
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    cwist_session_t *session = cwist_session_start(app, req, res);
    assert(session != NULL);

    fail_alloc = 1;
    assert(cwist_session_set(session, "role", "admin") == -1);
    fail_alloc = 0;
    assert(cwist_session_get(session, "role") == NULL);
    assert(cwist_session_commit(session, res) == 0);
    assert(cwist_session_set(session, "role", "admin") == 0);
    fail_json_key = "role";
    assert(cwist_session_commit(session, res) == -1);
    fail_json_key = NULL;
    assert(cwist_http_header_get(res->headers, "Set-Cookie") == NULL);

    cwist_session_destroy(session);
    req->session = NULL;
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    cwist_app_destroy(app);
}

static void test_session_start_map_allocation_failure(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    fail_alloc = 2;
    assert(cwist_session_start(app, req, res) == NULL);
    fail_alloc = 0;
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    cwist_app_destroy(app);
}
#endif

static int header_contains(cwist_http_header_node *headers, const char *key, const char *value) {
    cwist_http_header_node *curr = headers;
    while (curr) {
        if (curr->key && curr->value && strcasecmp(curr->key->data, key) == 0 &&
            strstr(curr->value->data, value) != NULL) {
            return 1;
        }
        curr = curr->next;
    }
    return 0;
}

static void session_cookie_value(cwist_http_response *res, char *out, size_t out_size) {
    const char *set_cookie = cwist_http_header_get(res->headers, "Set-Cookie");
    assert(set_cookie != NULL);
    const char *eq = strchr(set_cookie, '=');
    const char *semi = eq ? strchr(eq, ';') : NULL;
    assert(eq != NULL);
    size_t len = semi ? (size_t)(semi - eq - 1) : strlen(eq + 1);
    assert(len < out_size);
    memcpy(out, eq + 1, len);
    out[len] = '\0';
}

static void session_set_cookie(cwist_http_request *req, const char *value) {
    char header[8192];
    snprintf(header, sizeof(header), "cwist_session=%s", value);
    cwist_http_header_add(&req->headers, "Cookie", header);
}

static void test_session_expiry_and_revocation(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_use_session(app, "expiry-secret") == 0);
    cwist_app_set_session_max_age(app, 1);

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    cwist_session_t *session = cwist_session_start(app, req, res);
    assert(session != NULL);
    assert(cwist_session_set(session, "role", "admin") == 0);
    assert(cwist_session_commit(session, res) == 0);
    char revoked[4096];
    session_cookie_value(res, revoked, sizeof(revoked));
    cwist_session_invalidate(session);
    assert(cwist_session_commit(session, res) == 0);

    cwist_http_request *replayed = cwist_http_request_create();
    cwist_http_response *replay_res = cwist_http_response_create();
    session_set_cookie(replayed, revoked);
    cwist_session_t *replayed_session = cwist_session_start(app, replayed, replay_res);
    assert(replayed_session != NULL);
    assert(cwist_session_get(replayed_session, "role") == NULL);
    cwist_session_destroy(replayed_session);
    replayed->session = NULL;
    cwist_http_response_destroy(replay_res);
    cwist_http_request_destroy(replayed);
    cwist_session_destroy(session);
    req->session = NULL;
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    char decoded[4096];
    assert(cwist_cookie_decode(revoked, decoded, sizeof(decoded)) >= 0);
    size_t decoded_len = strlen(decoded);
    assert(decoded_len > 2 && decoded[decoded_len - 1] == '=');
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const char *last = strchr(alphabet, decoded[decoded_len - 2]);
    assert(last != NULL);
    size_t index = (size_t)(last - alphabet);
    decoded[decoded_len - 2] = alphabet[(index & 0x3c) | ((index + 1) & 3)];
    char *noncanonical = cwist_cookie_encode(decoded);
    assert(noncanonical != NULL);
    replayed = cwist_http_request_create();
    replay_res = cwist_http_response_create();
    session_set_cookie(replayed, noncanonical);
    replayed_session = cwist_session_start(app, replayed, replay_res);
    assert(cwist_session_get(replayed_session, "role") == NULL);
    cwist_session_destroy(replayed_session);
    replayed->session = NULL;
    free(noncanonical);
    cwist_http_response_destroy(replay_res);
    cwist_http_request_destroy(replayed);

    req = cwist_http_request_create();
    res = cwist_http_response_create();
    session = cwist_session_start(app, req, res);
    assert(cwist_session_set(session, "role", "admin") == 0);
    assert(cwist_session_commit(session, res) == 0);
    char expired[4096];
    session_cookie_value(res, expired, sizeof(expired));
    assert(strcmp(revoked, expired) != 0);
    sleep(2);

    replayed = cwist_http_request_create();
    replay_res = cwist_http_response_create();
    session_set_cookie(replayed, expired);
    replayed_session = cwist_session_start(app, replayed, replay_res);
    assert(cwist_session_get(replayed_session, "role") == NULL);
    cwist_session_destroy(replayed_session);
    replayed->session = NULL;
    cwist_http_response_destroy(replay_res);
    cwist_http_request_destroy(replayed);
    cwist_session_destroy(session);
    req->session = NULL;
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    cwist_app_destroy(app);
    puts("[session] expiry and revocation OK");
}

static void test_session_create_and_commit(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_use_session(app, "my-super-secret-key") == 0);

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    assert(req != NULL && res != NULL);

    cwist_session_t *session = cwist_session_start(app, req, res);
    assert(session != NULL);
    assert(cwist_session_set(session, "user_id", "42") == 0);
    assert(cwist_session_commit(session, res) == 0);

    assert(header_contains(res->headers, "Set-Cookie", "cwist_session="));
    assert(header_contains(res->headers, "Set-Cookie", "HttpOnly"));
    assert(!header_contains(res->headers, "Set-Cookie", "Secure"));

    cwist_session_destroy(session);
    req->session = NULL;
    app->use_ssl = true;
    cwist_http_response *secure_res = cwist_http_response_create();
    cwist_session_t *secure_session = cwist_session_start(app, req, secure_res);
    assert(secure_session != NULL);
    assert(cwist_session_set(secure_session, "user_id", "42") == 0);
    assert(cwist_session_commit(secure_session, secure_res) == 0);
    assert(header_contains(secure_res->headers, "Set-Cookie", "Secure"));
    cwist_http_response_destroy(secure_res);

    /* Delete removes one key; invalidate clears the cookie on the next commit. */
    assert(cwist_session_set(secure_session, "to_delete", "val") == 0);
    cwist_session_delete(secure_session, "to_delete");
    assert(cwist_session_get(secure_session, "to_delete") == NULL);
    assert(strcmp(cwist_session_get(secure_session, "user_id"), "42") == 0);
    cwist_session_invalidate(secure_session);
    cwist_http_response *cleared_res = cwist_http_response_create();
    assert(cleared_res != NULL);
    assert(cwist_session_commit(secure_session, cleared_res) == 0);
    assert(header_contains(cleared_res->headers, "Set-Cookie", "cwist_session=;"));
    assert(header_contains(cleared_res->headers, "Set-Cookie", "Max-Age=0"));
    cwist_http_response_destroy(cleared_res);

    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    cwist_app_destroy(app);
    printf("[session] create and commit OK\n");
}

static void test_session_round_trip(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_use_session(app, "another-secret") == 0);
    cwist_app_set_session_name(app, "session2");

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    cwist_session_t *session = cwist_session_start(app, req, res);
    assert(cwist_session_set(session, "role", "admin") == 0);
    assert(cwist_session_commit(session, res) == 0);

    const char *cookie_value = NULL;
    cwist_http_header_node *curr = res->headers;
    while (curr) {
        if (curr->key && strcasecmp(curr->key->data, "Set-Cookie") == 0) {
            cookie_value = curr->value->data;
            break;
        }
        curr = curr->next;
    }
    assert(cookie_value != NULL);

    const char *eq = strchr(cookie_value, '=');
    assert(eq != NULL);
    const char *semi = strchr(eq, ';');
    char value[4096];
    size_t len = semi ? (size_t)(semi - (eq + 1)) : strlen(eq + 1);
    assert(len < sizeof(value));
    memcpy(value, eq + 1, len);
    value[len] = '\0';

    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    cwist_http_request *req2 = cwist_http_request_create();
    cwist_http_response *res2 = cwist_http_response_create();
    char cookie_header[8192];
    snprintf(cookie_header, sizeof(cookie_header), "session2=%s", value);
    cwist_http_header_add(&req2->headers, "Cookie", cookie_header);

    cwist_session_t *session2 = cwist_session_start(app, req2, res2);
    assert(session2 != NULL);
    const char *role = cwist_session_get(session2, "role");
    assert(role != NULL && strcmp(role, "admin") == 0);

    cwist_http_response_destroy(res2);
    cwist_http_request_destroy(req2);
    cwist_app_destroy(app);
    printf("[session] round trip OK\n");
}

static void test_session_large_round_trip(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_use_session(app, "large-session-secret") == 0);

    /* #998: a session cookie larger than browsers keep is refused. */
    {
        char *huge = malloc(5001);
        assert(huge != NULL);
        memset(huge, 'x', 5000);
        huge[5000] = '\0';
        cwist_http_request *hreq = cwist_http_request_create();
        cwist_http_response *hres = cwist_http_response_create();
        cwist_session_t *hs = cwist_session_start(app, hreq, hres);
        assert(hs != NULL);
        assert(cwist_session_set(hs, "large", huge) == 0);
        assert(cwist_session_commit(hs, hres) == -1);
        assert(cwist_http_header_get(hres->headers, "Set-Cookie") == NULL);
        free(huge);
        cwist_http_response_destroy(hres);
        cwist_http_request_destroy(hreq);
    }

    size_t len = 2500;
    char *large = malloc(len + 1);
    assert(large != NULL);
    for (size_t i = 0; i < len; i++) large[i] = (char)('a' + i % 26);
    large[len] = '\0';

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    cwist_session_t *session = cwist_session_start(app, req, res);
    assert(session != NULL);
    assert(cwist_session_set(session, "large", large) == 0);
    assert(cwist_session_commit(session, res) == 0);

    const char *set_cookie = cwist_http_header_get(res->headers, "Set-Cookie");
    assert(set_cookie != NULL);
    const char *eq = strchr(set_cookie, '=');
    const char *semi = eq ? strchr(eq, ';') : NULL;
    assert(eq && semi && (size_t)(semi - eq) > len);
    size_t cookie_len = (size_t)(semi - eq - 1);
    char *cookie_header = malloc(cookie_len + 32);
    assert(cookie_header != NULL);
    snprintf(cookie_header, cookie_len + 32, "cwist_session=%.*s", (int)cookie_len, eq + 1);

    cwist_http_request *req2 = cwist_http_request_create();
    cwist_http_response *res2 = cwist_http_response_create();
    cwist_http_header_add(&req2->headers, "Cookie", cookie_header);
    cwist_session_t *session2 = cwist_session_start(app, req2, res2);
    assert(session2 != NULL);
    const char *loaded = cwist_session_get(session2, "large");
    assert(loaded != NULL && strlen(loaded) == len && memcmp(loaded, large, len) == 0);

    free(cookie_header);
    free(large);
    cwist_http_response_destroy(res2);
    cwist_http_request_destroy(req2);
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    cwist_app_destroy(app);
    printf("[session] large round trip OK\n");
}

static cwist_session_t *detached_by_handler;
static void detach_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)res;
    assert(req->session != NULL);
    assert(cwist_session_set(req->session, "user", "bob") == 0);
    detached_by_handler = cwist_session_detach(req);
    assert(detached_by_handler != NULL && req->session == NULL);
}

/* cwist_session_detach(): the request gives up its session, the caller owns
 * it past the request, commits it itself and destroys it. */
static void test_session_detach(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_use_session(app, "detach-secret-detach-secret-0123") == 0);

    assert(cwist_session_detach(NULL) == NULL);
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    assert(cwist_session_detach(req) == NULL);

    cwist_session_t *session = cwist_session_start(app, req, res);
    assert(session != NULL && req->session == session);
    assert(cwist_session_set(session, "role", "admin") == 0);
    assert(cwist_session_detach(req) == session);
    assert(req->session == NULL);
    assert(cwist_session_detach(req) == NULL);

    /* The request dies; the session does not (ASan checks both ways). */
    cwist_http_request_destroy(req);
    const char *role = cwist_session_get(session, "role");
    assert(role != NULL && strcmp(role, "admin") == 0);
    assert(cwist_session_set(session, "late", "yes") == 0);

    /* Still commits, to any response of the same app. */
    assert(cwist_session_commit(session, res) == 0);
    char cookie[4096];
    session_cookie_value(res, cookie, sizeof(cookie));
    assert(cookie[0] != '\0');
    cwist_http_response_destroy(res);
    cwist_session_destroy(session);

    cwist_http_request *req2 = cwist_http_request_create();
    cwist_http_response *res2 = cwist_http_response_create();
    session_set_cookie(req2, cookie);
    cwist_session_t *loaded = cwist_session_start(app, req2, res2);
    assert(loaded != NULL);
    const char *late = cwist_session_get(loaded, "late");
    assert(late != NULL && strcmp(late, "yes") == 0);
    cwist_http_response_destroy(res2);
    cwist_http_request_destroy(req2);

    /* Under the session middleware: a handler that detaches is not
     * committed by the middleware, so no cookie is written for it. */
    cwist_middleware_func mw = cwist_mw_session(app);
    assert(mw != NULL);
    cwist_http_request *req3 = cwist_http_request_create();
    cwist_http_response *res3 = cwist_http_response_create();
    req3->app = app;
    detached_by_handler = NULL;
    mw(req3, res3, detach_handler);
    assert(detached_by_handler != NULL && req3->session == NULL);
    assert(cwist_http_header_get(res3->headers, "Set-Cookie") == NULL);
    cwist_http_request_destroy(req3);
    role = cwist_session_get(detached_by_handler, "user");
    assert(role != NULL && strcmp(role, "bob") == 0);
    /* The owner commits it when it wants the cookie. */
    assert(cwist_session_commit(detached_by_handler, res3) == 0);
    assert(cwist_http_header_get(res3->headers, "Set-Cookie") != NULL);
    cwist_session_destroy(detached_by_handler);
    cwist_http_response_destroy(res3);

    cwist_app_destroy(app);
    printf("[session] detach OK\n");
}

static void test_session_invalid_signature(void) {
    cwist_app *app = cwist_app_create();
    assert(cwist_app_use_session(app, "secret-a") == 0);

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    cwist_http_header_add(&req->headers, "Cookie", "cwist_session=ZW1wdHk.invalidsig");

    cwist_session_t *session = cwist_session_start(app, req, res);
    assert(cwist_session_get(session, "x") == NULL);

    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    cwist_app_destroy(app);
    printf("[session] invalid signature rejected OK\n");
}

static void test_session_repeated_commit_revokes_every_cookie(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_use_session(app, "stable-jti-secret") == 0);

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    cwist_session_t *session = cwist_session_start(app, req, res);
    assert(session != NULL);
    assert(cwist_session_set(session, "role", "admin") == 0);
    assert(cwist_session_commit(session, res) == 0);
    char first[4096];
    session_cookie_value(res, first, sizeof(first));

    assert(cwist_session_set(session, "role", "admin") == 0);
    assert(cwist_session_commit(session, res) == 0);
    char second[4096];
    session_cookie_value(res, second, sizeof(second));

    cwist_http_response *idle_res = cwist_http_response_create();
    assert(cwist_session_commit(session, idle_res) == 0);
    assert(cwist_http_header_get(idle_res->headers, "Set-Cookie") == NULL);
    cwist_http_response_destroy(idle_res);

    cwist_session_invalidate(session);
    assert(cwist_session_commit(session, res) == 0);
    const char *cookies[] = {first, second};
    for (size_t i = 0; i < 2; i++) {
        cwist_http_request *replayed = cwist_http_request_create();
        cwist_http_response *replay_res = cwist_http_response_create();
        session_set_cookie(replayed, cookies[i]);
        cwist_session_t *loaded = cwist_session_start(app, replayed, replay_res);
        assert(loaded != NULL);
        assert(cwist_session_get(loaded, "role") == NULL);
        cwist_session_destroy(loaded);
        replayed->session = NULL;
        cwist_http_response_destroy(replay_res);
        cwist_http_request_destroy(replayed);
    }

    cwist_session_destroy(session);
    req->session = NULL;
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    cwist_app_destroy(app);
    puts("[session] repeated commits revoke every cookie OK");
}

static void test_session_secret_reconfiguration(void) {
    cwist_app *app = cwist_app_create();
    assert(cwist_app_use_session(app, "initial-secret-12345") == 0);
    assert(app->session_secret != NULL);
    assert(strcmp(app->session_secret, "initial-secret-12345") == 0);

    /* Self-aliasing reconfiguration with exact pointer (Issue #767) */
    assert(cwist_app_use_session(app, app->session_secret) == 0);
    assert(app->session_secret != NULL);
    assert(strcmp(app->session_secret, "initial-secret-12345") == 0);

    /* Self-aliasing reconfiguration with interior pointer */
    assert(cwist_app_use_session(app, app->session_secret + 8) == 0);
    assert(app->session_secret != NULL);
    assert(strcmp(app->session_secret, "secret-12345") == 0);

    /* Reconfiguration with a new distinct secret */
    assert(cwist_app_use_session(app, "replacement-secret") == 0);
    assert(strcmp(app->session_secret, "replacement-secret") == 0);

    /* Reconfiguration generating a random secret */
    assert(cwist_app_use_session(app, NULL) == 0);
    assert(app->session_secret != NULL);
    assert(strlen(app->session_secret) > 0);

    cwist_app_destroy(app);
    printf("[session] secret reconfiguration OK\n");
}

static void deferred_next(cwist_http_request *req, cwist_http_response *res) {
    assert(cwist_session_set(req->session, "seen", "1") == 0);
    cwist_async_defer(req, res);
}

static char deferred_cookie[4096];

static void capture_deferred_cookie(cwist_async *a, void *ctx) {
    (void)ctx;
    cwist_http_response *res = cwist_async_final_response(a);
    const char *cookie = cwist_http_header_get(res->headers, "Set-Cookie");
    snprintf(deferred_cookie, sizeof(deferred_cookie), "%s", cookie ? cookie : "");
}

static void test_session_deferred_commit(void) {
    cwist_app *app = cwist_app_create();
    assert(cwist_app_use_session(app, "deferred-session-secret") == 0);
    cwist_middleware_func mw = cwist_mw_session(app);
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    req->app = app;
    cwist_full_gc(true);
    mw(req, res, deferred_next);
    cwist_async *a = res->async;
    assert(a != NULL);
    assert(cwist_async_add_completion_hook(a, capture_deferred_cookie, NULL));
    cwist_async_dispatch_ack(a);
    cwist_http_response *final_res = cwist_http_response_create();
    assert(final_res != NULL);
    assert(cwist_async_respond_with(a, final_res));
    cwist_full_gc(false);
    assert(deferred_cookie[0] != '\0');
    cwist_app_destroy(app);
}

/* #958: an untouched session writes no cookie. #957: invalidating a
 * __Host- session deletes it with the attributes it was issued with. */
static void test_session_untouched_and_prefixed_logout(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_use_session(app, "untouched-secret") == 0);

    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    cwist_session_t *session = cwist_session_start(app, req, res);
    assert(session != NULL);
    assert(cwist_session_get(session, "anything") == NULL);
    assert(cwist_session_commit(session, res) == 0);
    assert(cwist_http_header_get(res->headers, "Set-Cookie") == NULL);
    cwist_session_destroy(session);
    req->session = NULL;
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    app->use_ssl = true;
    cwist_app_set_session_name(app, "__Host-session");
    req = cwist_http_request_create();
    res = cwist_http_response_create();
    session = cwist_session_start(app, req, res);
    assert(cwist_session_set(session, "user", "alice") == 0);
    assert(cwist_session_commit(session, res) == 0);
    assert(header_contains(res->headers, "Set-Cookie", "__Host-session="));
    char issued[4096];
    session_cookie_value(res, issued, sizeof(issued));
    cwist_session_destroy(session);
    req->session = NULL;
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    req = cwist_http_request_create();
    res = cwist_http_response_create();
    char header[8192];
    snprintf(header, sizeof(header), "__Host-session=%s", issued);
    cwist_http_header_add(&req->headers, "Cookie", header);
    session = cwist_session_start(app, req, res);
    assert(session != NULL);
    assert(cwist_session_get(session, "user") != NULL);
    cwist_session_invalidate(session);
    assert(cwist_session_commit(session, res) == 0);
    const char *cleared = cwist_http_header_get(res->headers, "Set-Cookie");
    assert(cleared != NULL);
    assert(strncmp(cleared, "__Host-session=;", 16) == 0);
    assert(strstr(cleared, "Max-Age=0") && strstr(cleared, "Path=/") && strstr(cleared, "Secure") &&
           strstr(cleared, "HttpOnly"));
    cwist_session_destroy(session);
    req->session = NULL;
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    app->use_ssl = false;
    cwist_app_destroy(app);
    printf("[session] untouched session and __Host- logout OK\n");
}

/* Issue a committed session for @p app and return its cookie in @p out. */
static void revocation_issue(cwist_app *app, char *out, size_t out_size, bool invalidate) {
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    cwist_session_t *session = cwist_session_start(app, req, res);
    assert(session != NULL);
    assert(cwist_session_set(session, "role", "admin") == 0);
    assert(cwist_session_commit(session, res) == 0);
    session_cookie_value(res, out, out_size);
    if (invalidate) cwist_session_invalidate(session);
    cwist_session_destroy(session);
    req->session = NULL;
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
}

/* True when replaying @p cookie against @p app yields the stored data. */
static bool revocation_cookie_live(cwist_app *app, const char *cookie) {
    cwist_http_request *req = cwist_http_request_create();
    cwist_http_response *res = cwist_http_response_create();
    session_set_cookie(req, cookie);
    cwist_session_t *session = cwist_session_start(app, req, res);
    assert(session != NULL);
    const char *role = cwist_session_get(session, "role");
    bool live = role && strcmp(role, "admin") == 0;
    cwist_session_destroy(session);
    req->session = NULL;
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    return live;
}

/* #1555: the revocation set is hashed, capped and pruned on expiry. */
static void test_session_revocation_set_bounded(void) {
    assert(cwist_session_revocation_count() == 0);

    /* Many revocations all stay effective below the cap (exercises rehash). */
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_use_session(app, "revocation-secret") == 0);
    enum { MANY = 3000 };
    static char cookies[MANY][512];
    for (int i = 0; i < MANY; i++) revocation_issue(app, cookies[i], sizeof(cookies[i]), true);
    assert(cwist_session_revocation_count() == MANY);
    for (int i = 0; i < MANY; i += 97) assert(!revocation_cookie_live(app, cookies[i]));
    assert(!revocation_cookie_live(app, cookies[MANY - 1]));
    char live[512];
    revocation_issue(app, live, sizeof(live), false);
    assert(revocation_cookie_live(app, live));

    /* A second app's revocations survive the first app's teardown. */
    cwist_app *other = cwist_app_create();
    assert(other != NULL);
    assert(cwist_app_use_session(other, "revocation-secret") == 0);
    char other_revoked[512];
    revocation_issue(other, other_revoked, sizeof(other_revoked), true);
    assert(cwist_session_revocation_count() == MANY + 1);
    cwist_app_destroy(app);
    assert(cwist_session_revocation_count() == 1);
    assert(!revocation_cookie_live(other, other_revoked));
    cwist_app_destroy(other);
    assert(cwist_session_revocation_count() == 0);

    /* At the cap the soonest-expiring revocation is evicted first. */
    size_t old_max = cwist_session_revocation_set_max(8);
    app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_use_session(app, "revocation-cap-secret") == 0);
    enum { CAPPED = 20 };
    static char capped[CAPPED][512];
    for (int i = 0; i < CAPPED; i++) {
        cwist_app_set_session_max_age(app, 1000 + i * 10);
        revocation_issue(app, capped[i], sizeof(capped[i]), true);
        assert(cwist_session_revocation_count() <= 8);
    }
    assert(cwist_session_revocation_count() == 8);
    for (int i = CAPPED - 8; i < CAPPED; i++) assert(!revocation_cookie_live(app, capped[i]));
    assert(revocation_cookie_live(app, capped[0]));
    cwist_app_destroy(app);
    cwist_session_revocation_set_max(old_max);
    assert(cwist_session_revocation_count() == 0);

    /* Expired revocations are pruned on the next lookup. */
    app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_use_session(app, "revocation-expiry-secret") == 0);
    cwist_app_set_session_max_age(app, 1);
    char short_lived[512];
    revocation_issue(app, short_lived, sizeof(short_lived), true);
    assert(cwist_session_revocation_count() == 1);
    sleep(2);
    assert(!revocation_cookie_live(app, short_lived));
    cwist_app_set_session_max_age(app, 3600);
    char fresh[512];
    revocation_issue(app, fresh, sizeof(fresh), false);
    assert(revocation_cookie_live(app, fresh));
    assert(cwist_session_revocation_count() == 0);
    cwist_app_destroy(app);
    puts("[session] bounded hashed revocation set OK");
}

typedef struct {
    cwist_app *app;
} session_race_ctx_t;

static void *session_race_worker(void *arg) {
    session_race_ctx_t *ctx = (session_race_ctx_t *)arg;
    for (int i = 0; i < 16; i++) {
        cwist_http_request *req = cwist_http_request_create();
        cwist_http_response *res = cwist_http_response_create();
        assert(req && res);
        cwist_session_t *s = cwist_session_start(ctx->app, req, res);
        assert(s != NULL);
        cwist_session_set(s, "k", "v");
        assert(cwist_session_commit(s, res) == 0);
        cwist_http_request_destroy(req);
        cwist_http_response_destroy(res);
    }
    return NULL;
}

static void test_session_concurrent_lazy_init(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    session_race_ctx_t ctx = {.app = app};
    pthread_t threads[8];
    for (size_t i = 0; i < 8; i++) {
        assert(pthread_create(&threads[i], NULL, session_race_worker, &ctx) == 0);
    }
    for (size_t i = 0; i < 8; i++) {
        assert(pthread_join(threads[i], NULL) == 0);
    }
    assert(app->session_secret != NULL);
    assert(app->session_name != NULL);
    assert(app->session_max_age > 0);
    cwist_app_destroy(app);
    puts("[session] concurrent lazy init OK");
}

static int g_shared_dtor_calls = 0;
static void shared_payload_dtor(void *p) {
    (void)p;
    g_shared_dtor_calls++;
}

static void test_session_shared_refcount_and_overflow(void) {
    g_shared_dtor_calls = 0;
    uint32_t *payload = (uint32_t *)session_shared_alloc(sizeof(uint32_t), shared_payload_dtor);
    assert(payload != NULL);
    *payload = 0x12345678u;
    session_shared_inc(payload);
    session_shared_dec(payload);
    assert(g_shared_dtor_calls == 0);
    assert(*payload == 0x12345678u);
    session_shared_dec(payload);
    assert(g_shared_dtor_calls == 1);

    /* #1870: session_shared_inc() at UINT32_MAX must abort rather than silently
     * skipping increment and risking a premature free / UAF. */
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        void *p = session_shared_alloc(16, NULL);
        if (!p) _exit(2);
        struct session_rc_header *hdr =
            (struct session_rc_header *)((uint8_t *)p - sizeof(struct session_rc_header));
        hdr->ref_count = UINT32_MAX;
        session_shared_inc(p);
        _exit(0);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    puts("[session] shared refcount and UINT32_MAX overflow abort OK");
}

static void test_session_split_cookie_headers(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_use_session(app, "split-cookie-session-secret-0123") == 0);

    cwist_http_request *req1 = cwist_http_request_create();
    cwist_http_response *res1 = cwist_http_response_create();
    cwist_session_t *s1 = cwist_session_start(app, req1, res1);
    assert(s1 != NULL);
    assert(cwist_session_set(s1, "user", "h2alice") == 0);
    assert(cwist_session_commit(s1, res1) == 0);

    char cookie[4096];
    session_cookie_value(res1, cookie, sizeof(cookie));
    assert(cookie[0] != '\0');

    cwist_http_request *req2 = cwist_http_request_create();
    cwist_http_response *res2 = cwist_http_response_create();
    cwist_http_header_add(&req2->headers, "Cookie", "csrf_token=dummy");
    char second_cookie[4200];
    snprintf(second_cookie, sizeof(second_cookie), "cwist_session=%s", cookie);
    cwist_http_header_add(&req2->headers, "Cookie", second_cookie);
    cwist_session_t *s2 = cwist_session_start(app, req2, res2);
    assert(s2 != NULL);
    const char *u = cwist_session_get(s2, "user");
    assert(u != NULL && strcmp(u, "h2alice") == 0);

    cwist_http_response_destroy(res2);
    cwist_http_request_destroy(req2);
    cwist_http_response_destroy(res1);
    cwist_http_request_destroy(req1);
    cwist_app_destroy(app);
    puts("[session] split HTTP/2 Cookie header nodes OK");
}

/* #1916: cwist_session_invalidate() clears live data and revoked session_id
 * immediately, allows same-request re-creation via cwist_session_set(), and
 * HTTPS default cookies consistently issue, load, and delete __Host-cwist_session. */
static void test_session_invalidate_recreate_and_https_host_prefix(void) {
    cwist_app *app = cwist_app_create();
    assert(app != NULL);
    assert(cwist_app_use_session(app, "r10-session-secret") == 0);
    app->use_ssl = true;

    /* 1. Commit on HTTPS with default name issues __Host-cwist_session. */
    cwist_http_request *req1 = cwist_http_request_create();
    cwist_http_response *res1 = cwist_http_response_create();
    cwist_session_t *s1 = cwist_session_start(app, req1, res1);
    assert(s1 != NULL);
    assert(cwist_session_set(s1, "user", "alice") == 0);
    assert(cwist_session_set(s1, "role", "admin") == 0);
    assert(cwist_session_commit(s1, res1) == 0);
    const char *set_hdr = cwist_http_header_get(res1->headers, "Set-Cookie");
    assert(set_hdr != NULL);
    assert(strncmp(set_hdr, "__Host-cwist_session=", 21) == 0);
    assert(strstr(set_hdr, "Secure") && strstr(set_hdr, "Path=/") && strstr(set_hdr, "HttpOnly"));

    char cookie_val[4096];
    session_cookie_value(res1, cookie_val, sizeof(cookie_val));
    assert(cookie_val[0] != '\0');
    cwist_http_response_destroy(res1);
    cwist_http_request_destroy(req1);

    /* 2. Load __Host-cwist_session, invalidate -> immediate clear of data & id. */
    cwist_http_request *req2 = cwist_http_request_create();
    cwist_http_response *res2 = cwist_http_response_create();
    char hdr[4200];
    snprintf(hdr, sizeof(hdr), "__Host-cwist_session=%s", cookie_val);
    cwist_http_header_add(&req2->headers, "Cookie", hdr);
    cwist_session_t *s2 = cwist_session_start(app, req2, res2);
    assert(s2 != NULL);
    assert(strcmp(cwist_session_get(s2, "user"), "alice") == 0);
    const char *old_id = cwist_session_internal_id(s2);
    assert(old_id != NULL && old_id[0] != '\0');
    char saved_old_id[128];
    snprintf(saved_old_id, sizeof(saved_old_id), "%s", old_id);

    cwist_session_invalidate(s2);
    assert(cwist_session_get(s2, "user") == NULL);
    assert(cwist_session_get(s2, "role") == NULL);
    assert(cwist_session_internal_id(s2) == NULL);

    /* Commit deletes __Host-cwist_session (not unprefixed cwist_session). */
    assert(cwist_session_commit(s2, res2) == 0);
    const char *del_hdr = cwist_http_header_get(res2->headers, "Set-Cookie");
    assert(del_hdr != NULL);
    assert(strncmp(del_hdr, "__Host-cwist_session=;", 22) == 0);
    assert(strstr(del_hdr, "Max-Age=0") && strstr(del_hdr, "Secure"));
    cwist_http_response_destroy(res2);
    cwist_http_request_destroy(req2);

    /* 3. Invalidate-then-login in the same request issues a fresh cookie & new jti. */
    cwist_http_request *req3 = cwist_http_request_create();
    cwist_http_response *res3 = cwist_http_response_create();
    cwist_session_t *s3 = cwist_session_start(app, req3, res3);
    assert(cwist_session_set(s3, "user", "olduser") == 0);
    assert(cwist_session_set(s3, "role", "superadmin") == 0);
    assert(cwist_session_commit(s3, res3) == 0);
    char old_cookie2[4096];
    session_cookie_value(res3, old_cookie2, sizeof(old_cookie2));
    cwist_http_response_destroy(res3);
    cwist_http_request_destroy(req3);

    cwist_http_request *req4 = cwist_http_request_create();
    cwist_http_response *res4 = cwist_http_response_create();
    snprintf(hdr, sizeof(hdr), "__Host-cwist_session=%s", old_cookie2);
    cwist_http_header_add(&req4->headers, "Cookie", hdr);
    cwist_session_t *s4 = cwist_session_start(app, req4, res4);
    assert(s4 != NULL && strcmp(cwist_session_get(s4, "user"), "olduser") == 0);
    char prev_id[128];
    snprintf(prev_id, sizeof(prev_id), "%s", cwist_session_internal_id(s4));

    cwist_session_invalidate(s4);
    assert(cwist_session_get(s4, "role") == NULL);
    assert(cwist_session_set(s4, "user", "newuser") == 0);
    assert(cwist_session_commit(s4, res4) == 0);
    const char *new_hdr = cwist_http_header_get(res4->headers, "Set-Cookie");
    assert(new_hdr != NULL);
    assert(strncmp(new_hdr, "__Host-cwist_session=", 21) == 0);
    assert(strstr(new_hdr, "Max-Age=0") == NULL);
    const char *new_id = cwist_session_internal_id(s4);
    assert(new_id != NULL && strcmp(new_id, prev_id) != 0);
    char new_cookie[4096];
    session_cookie_value(res4, new_cookie, sizeof(new_cookie));
    cwist_http_response_destroy(res4);
    cwist_http_request_destroy(req4);

    /* Old cookie is revoked; new cookie loads cleanly without stale 'role'. */
    cwist_http_request *req5 = cwist_http_request_create();
    cwist_http_response *res5 = cwist_http_response_create();
    snprintf(hdr, sizeof(hdr), "__Host-cwist_session=%s", old_cookie2);
    cwist_http_header_add(&req5->headers, "Cookie", hdr);
    cwist_session_t *s5 = cwist_session_start(app, req5, res5);
    assert(cwist_session_get(s5, "user") == NULL);
    cwist_http_response_destroy(res5);
    cwist_http_request_destroy(req5);

    cwist_http_request *req6 = cwist_http_request_create();
    cwist_http_response *res6 = cwist_http_response_create();
    snprintf(hdr, sizeof(hdr), "__Host-cwist_session=%s", new_cookie);
    cwist_http_header_add(&req6->headers, "Cookie", hdr);
    cwist_session_t *s6 = cwist_session_start(app, req6, res6);
    assert(s6 != NULL);
    assert(strcmp(cwist_session_get(s6, "user"), "newuser") == 0);
    assert(cwist_session_get(s6, "role") == NULL);
    cwist_http_response_destroy(res6);
    cwist_http_request_destroy(req6);

    app->use_ssl = false;
    cwist_app_destroy(app);
    puts("[session] invalidate/recreate and HTTPS __Host- prefix OK");
}

int main(void) {
    test_entropy_short_reads();
#ifdef CWIST_TEST_WRAP
    test_session_start_map_allocation_failure();
    test_session_allocation_failures();
#endif
    test_session_untouched_and_prefixed_logout();
    test_session_deferred_commit();
    test_session_repeated_commit_revokes_every_cookie();
    test_session_create_and_commit();
    test_session_round_trip();
    test_session_detach();
    test_session_large_round_trip();
    test_session_invalid_signature();
    test_session_expiry_and_revocation();
    test_session_secret_reconfiguration();
    test_session_revocation_set_bounded();
    test_session_concurrent_lazy_init();
    test_session_shared_refcount_and_overflow();
    test_session_split_cookie_headers();
    test_session_invalidate_recreate_and_https_host_prefix();
    printf("All session tests passed.\n");
    return 0;
}
