/**
 * @file main.c
 * @brief JWT authentication using the app-level API.
 *
 * No manual socket or HTTP framing code — just route handlers.
 */

#include <cwist/app.h>
#include <cwist/security/jwt/jwt.h>
#include <cwist/core/utils/json_builder.h>
#include <cwist/core/mem/alloc.h>
#include <cjson/cJSON.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MIN_JWT_SECRET_LEN 32

static const char *g_jwt_secret = NULL;
static const char *g_demo_user = NULL;
static const char *g_demo_pass = NULL;

static bool ct_streq(const char *a, const char *b) {
    if (!a || !b) return false;
    size_t la = strlen(a);
    size_t lb = strlen(b);
    size_t max_len = la > lb ? la : lb;
    unsigned char diff = (unsigned char)(la != lb);
    for (size_t i = 0; i < max_len; i++) {
        unsigned char ca = i < la ? (unsigned char)a[i] : 0;
        unsigned char cb = i < lb ? (unsigned char)b[i] : 0;
        diff |= (unsigned char)(ca ^ cb);
    }
    return diff == 0;
}

/* POST /login - verify credentials and issue a token */
static void login(cwist_http_request *req, cwist_http_response *res) {
    cwist_json_builder *jb = cwist_json_builder_create();
    cwist_json_begin_object(jb);

    if (!req->body || !req->body->data) {
        cwist_json_add_string(jb, "error", "missing credentials");
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        goto done;
    }

    cJSON *in = cJSON_Parse(req->body->data);
    if (!in) {
        cwist_json_add_string(jb, "error", "bad json");
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        goto done;
    }

    cJSON *user = cJSON_GetObjectItem(in, "username");
    cJSON *pass = cJSON_GetObjectItem(in, "password");
    bool ok = (cJSON_IsString(user) && user->valuestring &&
               cJSON_IsString(pass) && pass->valuestring &&
               ct_streq(user->valuestring, g_demo_user) &&
               ct_streq(pass->valuestring, g_demo_pass));
    cJSON_Delete(in);
    if (!ok) {
        cwist_json_add_string(jb, "error", "invalid credentials");
        res->status_code = CWIST_HTTP_UNAUTHORIZED;
        goto done;
    }

    cJSON *claims_json = cJSON_CreateObject();
    cJSON_AddStringToObject(claims_json, "sub", "1");
    cJSON_AddStringToObject(claims_json, "user", g_demo_user);
    char *payload = cJSON_PrintUnformatted(claims_json);
    cJSON_Delete(claims_json);
    if (!payload) {
        cwist_json_add_string(jb, "error", "token generation failed");
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        goto done;
    }

    char *token = cwist_jwt_sign(payload, g_jwt_secret, 3600);
    cJSON_free(payload);
    if (token) {
        cwist_json_add_string(jb, "token", token);
        cwist_free(token);
        res->status_code = CWIST_HTTP_OK;
    } else {
        cwist_json_add_string(jb, "error", "token generation failed");
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
    }

done:
    cwist_json_end_object(jb);
    cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    cwist_sstring_assign(res->body, (char *)cwist_json_get_raw(jb));
    cwist_json_builder_destroy(jb);
}

/* GET /profile - protected endpoint, requires Bearer token */
static void profile(cwist_http_request *req, cwist_http_response *res) {
    cwist_json_builder *jb = cwist_json_builder_create();
    cwist_json_begin_object(jb);

    char *auth = cwist_http_header_get(req->headers, "Authorization");
    if (!auth || strncmp(auth, "Bearer ", 7) != 0) {
        cwist_json_add_string(jb, "error", "missing or malformed Authorization header");
        res->status_code = CWIST_HTTP_UNAUTHORIZED;
        goto done;
    }

    cwist_jwt_claims *claims = cwist_jwt_verify(auth + 7, g_jwt_secret);
    if (!claims) {
        cwist_json_add_string(jb, "error", "invalid or expired token");
        res->status_code = CWIST_HTTP_UNAUTHORIZED;
        goto done;
    }

    const char *user = cwist_jwt_claims_get(claims, "user");
    cwist_json_add_string(jb, "user", user ? user : "unknown");
    cwist_json_add_string(jb, "message", "Welcome to your profile!");
    cwist_jwt_claims_destroy(claims);
    res->status_code = CWIST_HTTP_OK;

done:
    cwist_json_end_object(jb);
    cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    cwist_sstring_assign(res->body, (char *)cwist_json_get_raw(jb));
    cwist_json_builder_destroy(jb);
}

int main(void) {
    g_jwt_secret = getenv("CWIST_JWT_SECRET");
    if (!g_jwt_secret || strlen(g_jwt_secret) < MIN_JWT_SECRET_LEN) {
        fprintf(stderr, "Error: CWIST_JWT_SECRET must be set to at least %d bytes\n",
                MIN_JWT_SECRET_LEN);
        return 1;
    }
    g_demo_user = getenv("CWIST_DEMO_USER");
    g_demo_pass = getenv("CWIST_DEMO_PASS");
    if (!g_demo_user || !g_demo_user[0] || !g_demo_pass || !g_demo_pass[0]) {
        fprintf(stderr, "Error: CWIST_DEMO_USER and CWIST_DEMO_PASS must be set\n");
        return 1;
    }

    cwist_app *app = cwist_app_create();
    cwist_app_post(app, "/login", login);
    cwist_app_get(app, "/profile", profile);
    cwist_app_listen(app, 8084);
    cwist_app_destroy(app);
    return 0;
}
