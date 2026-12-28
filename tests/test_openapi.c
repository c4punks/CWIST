/**
 * @file test_openapi.c
 * @brief Runtime OpenAPI endpoint: the served document parses, carries the
 *        metadata and annotations, and follows the live route table.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/openapi.h>
#include <cwist/sys/app/test_client.h>
#include <cjson/cJSON.h>
#include <stdio.h>
#include <string.h>

#ifdef CWIST_TEST_WRAP
static int fail_assign;
cwist_error_t __real_cwist_sstring_assign(cwist_sstring *str, const char *data);
cwist_error_t __wrap_cwist_sstring_assign(cwist_sstring *str, const char *data) {
    if (fail_assign && data && strncmp(data, "{\"openapi\"", 10) == 0)
        return (cwist_error_t){.errtype = CWIST_ERR_INT16, .error.err_i16 = -1};
    return __real_cwist_sstring_assign(str, data);
}
#endif

#define FAIL_IF(cond, msg)                      \
    do {                                        \
        if (cond) {                             \
            fprintf(stderr, "FAIL: %s\n", msg); \
            return 1;                           \
        }                                       \
    } while (0)

static void users_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring_assign(res->body, "[]");
    res->status_code = CWIST_HTTP_OK;
}

static void tag_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_sstring_assign(res->body, "tag");
    res->status_code = CWIST_HTTP_OK;
}

static cJSON *fetch_spec(cwist_test_client *client, const char *path) {
    cwist_http_response *res = cwist_test_client_get(client, path);
    if (!res) return NULL;
    cJSON *doc = NULL;
    if (res->status_code == CWIST_HTTP_OK && res->body && res->body->data)
        doc = cJSON_Parse(res->body->data);
    cwist_http_response_destroy(res);
    return doc;
}

static const char *str_at(const cJSON *obj, const char *key) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

int main(void) {
    cwist_app *app = cwist_app_create();
    FAIL_IF(!app, "app create");

    cwist_openapi_meta_t meta = {
        .title = "Test \"API\"",
        .version = "2.3.4",
        .description = "Unit test spec",
    };
    cwist_app_enable_openapi(app, "/spec.json", &meta);
    CWIST_OPENAPI_GET(app, "/users", users_handler);
    cwist_openapi_annotate(app, "GET", "/users", "List users", "users,public");

    cwist_test_client *client = cwist_test_client_create(app);
    FAIL_IF(!client, "client create");

    cJSON *doc = fetch_spec(client, "/spec.json");
    FAIL_IF(!doc, "spec is served as valid JSON");
    FAIL_IF(!str_at(doc, "openapi") || strcmp(str_at(doc, "openapi"), "3.1.0") != 0,
            "openapi version");

    const cJSON *info = cJSON_GetObjectItemCaseSensitive(doc, "info");
    FAIL_IF(!str_at(info, "title") || strcmp(str_at(info, "title"), "Test \"API\"") != 0,
            "title round-trips through escaping");
    FAIL_IF(!str_at(info, "version") || strcmp(str_at(info, "version"), "2.3.4") != 0,
            "info.version");

    const cJSON *paths = cJSON_GetObjectItemCaseSensitive(doc, "paths");
    const cJSON *get = cJSON_GetObjectItemCaseSensitive(
        cJSON_GetObjectItemCaseSensitive(paths, "/users"), "get");
    FAIL_IF(!get, "annotated operation present");
    FAIL_IF(!str_at(get, "summary") || strcmp(str_at(get, "summary"), "List users") != 0,
            "operation summary");
    const cJSON *tags = cJSON_GetObjectItemCaseSensitive(get, "tags");
    FAIL_IF(cJSON_GetArraySize(tags) != 2, "two tags");
    FAIL_IF(strcmp(cJSON_GetArrayItem(tags, 1)->valuestring, "public") != 0, "second tag");
    FAIL_IF(cJSON_GetObjectItemCaseSensitive(paths, "/spec.json"), "spec route not listed");
    cJSON_Delete(doc);

    /* Routes added later, unannotated, show up on the next request; a path
     * parameter becomes a templated path with a parameter object. */
    cwist_app_post(app, "/users", users_handler);
    cwist_app_get(app, "/users/:id", users_handler);
    doc = fetch_spec(client, "/spec.json");
    FAIL_IF(!doc, "spec after adding routes");
    paths = cJSON_GetObjectItemCaseSensitive(doc, "paths");
    const cJSON *users = cJSON_GetObjectItemCaseSensitive(paths, "/users");
    FAIL_IF(!cJSON_GetObjectItemCaseSensitive(users, "get") ||
                !cJSON_GetObjectItemCaseSensitive(users, "post"),
            "GET and POST share one path item");
    const cJSON *by_id = cJSON_GetObjectItemCaseSensitive(
        cJSON_GetObjectItemCaseSensitive(paths, "/users/{id}"), "get");
    FAIL_IF(!by_id, "templated path");
    const cJSON *param = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(by_id, "parameters"), 0);
    FAIL_IF(!str_at(param, "name") || strcmp(str_at(param, "name"), "id") != 0 ||
                strcmp(str_at(param, "in"), "path") != 0,
            "path parameter");
    cJSON_Delete(doc);

    /* A wildcard route becomes a {wildcard} path parameter, not a literal '*'. */
    cwist_app_get(app, "/static/*", users_handler);
    doc = fetch_spec(client, "/spec.json");
    FAIL_IF(!doc, "spec after adding wildcard route");
    paths = cJSON_GetObjectItemCaseSensitive(doc, "paths");
    FAIL_IF(cJSON_GetObjectItemCaseSensitive(paths, "/static/*"), "literal wildcard path");
    const cJSON *wild = cJSON_GetObjectItemCaseSensitive(
        cJSON_GetObjectItemCaseSensitive(paths, "/static/{wildcard}"), "get");
    FAIL_IF(!wild, "wildcard templated path");
    param = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(wild, "parameters"), 0);
    FAIL_IF(!str_at(param, "name") || strcmp(str_at(param, "name"), "wildcard") != 0 ||
                strcmp(str_at(param, "in"), "path") != 0,
            "wildcard path parameter");
    cJSON_Delete(doc);

    /* #1870: re-registering param routes must not emit duplicate JSON keys,
     * and bare "/:" empty parameter segments must be skipped cleanly. */
    cwist_app_get(app, "/users/:id", users_handler);
    cwist_app_get(app, "/users/:id", users_handler);
    cwist_app_get(app, "/bad/:", users_handler);
    cwist_app_get(app, "/bad/:/tail", users_handler);
    {
        cwist_http_response *raw = cwist_test_client_get(client, "/spec.json");
        FAIL_IF(!raw || raw->status_code != CWIST_HTTP_OK || !raw->body || !raw->body->data,
                "spec remains 200 OK after duplicate param and bare /: routes");
        const char *u_item = strstr(raw->body->data, "\"/users/{id}\":{");
        FAIL_IF(!u_item, "templated /users/{id} present");
        const char *first_get = strstr(u_item, "\"get\":");
        FAIL_IF(!first_get, "first get key present");
        const char *next_path = strstr(first_get + 6, "\"/");
        const char *second_get = strstr(first_get + 6, "\"get\":");
        FAIL_IF(second_get && (!next_path || second_get < next_path),
                "duplicate get key emitted for /users/{id}");
        FAIL_IF(strstr(raw->body->data, "{}") != NULL, "empty {} parameter template emitted");
        cwist_http_response_destroy(raw);
    }

    /* Paths that differ only in parameter names are identical in OpenAPI, so
     * they share one path item and its parameter names. */
    cwist_app *same = cwist_app_create();
    FAIL_IF(!same, "same-template app create");
    cwist_app_enable_openapi(same, "/spec.json", &meta);
    cwist_app_get(same, "/orgs/:org/users/:id", users_handler);
    cwist_app_delete(same, "/orgs/:o/users/:uid", users_handler);
    cwist_app_put(same, "/orgs/:org/teams/:id", users_handler);
    cwist_app_get(same, "/files/:name", users_handler);
    cwist_app_post(same, "/files/*", users_handler);
    cwist_test_client *same_client = cwist_test_client_create(same);
    FAIL_IF(!same_client, "same-template client create");
    doc = fetch_spec(same_client, "/spec.json");
    FAIL_IF(!doc, "same-template spec");
    paths = cJSON_GetObjectItemCaseSensitive(doc, "paths");
    FAIL_IF(cJSON_GetArraySize(paths) != 4, "identical templates share one path item");
    const cJSON *shared = NULL, *p_item = NULL;
    cJSON_ArrayForEach(p_item, paths) {
        if (strstr(p_item->string, "/users/")) shared = p_item;
    }
    FAIL_IF(!shared, "shared path item present");
    const char *verbs[] = {"get", "delete"};
    for (size_t i = 0; i < 2; i++) {
        const cJSON *op = cJSON_GetObjectItemCaseSensitive(shared, verbs[i]);
        FAIL_IF(!op, "shared path item has both operations");
        const cJSON *params = cJSON_GetObjectItemCaseSensitive(op, "parameters");
        FAIL_IF(cJSON_GetArraySize(params) != 2, "two path parameters");
        const char *first = str_at(cJSON_GetArrayItem(params, 0), "name");
        const char *second = str_at(cJSON_GetArrayItem(params, 1), "name");
        FAIL_IF(!first || !second, "path parameters have names");
        char want[64];
        snprintf(want, sizeof(want), "/orgs/{%s}/users/{%s}", first, second);
        FAIL_IF(strcmp(want, shared->string) != 0, "parameter names match the path");
    }
    cJSON_Delete(doc);

    /* With the same method too, only the route the router matches is listed. */
    cwist_app_get(same, "/tags/:id", users_handler);
    cwist_app_get(same, "/tags/:tag", tag_handler);
    cwist_openapi_annotate(same, "GET", "/tags/:id", "By id", NULL);
    cwist_openapi_annotate(same, "GET", "/tags/:tag", "By tag", NULL);
    /* A parameter that happens to be called "wildcard" is an ordinary one. */
    cwist_app_get(same, "/notes/:wildcard", users_handler);
    cwist_app_post(same, "/notes/:id", users_handler);
    cwist_app_get(same, "/dirs/:id/*", users_handler);
    cwist_app_post(same, "/dirs/:dir/*", users_handler);
    cwist_http_response *tag = cwist_test_client_get(same_client, "/tags/x");
    FAIL_IF(!tag || !tag->body || !tag->body->data || strcmp(tag->body->data, "tag") != 0,
            "the later route is the one served");
    cwist_http_response_destroy(tag);
    doc = fetch_spec(same_client, "/spec.json");
    FAIL_IF(!doc, "same-method spec");
    paths = cJSON_GetObjectItemCaseSensitive(doc, "paths");
    FAIL_IF(cJSON_GetArraySize(paths) != 7, "one more path item per template");
    FAIL_IF(cJSON_GetObjectItemCaseSensitive(paths, "/tags/{id}"), "shadowed route not listed");
    const cJSON *by_tag = cJSON_GetObjectItemCaseSensitive(
        cJSON_GetObjectItemCaseSensitive(paths, "/tags/{tag}"), "get");
    FAIL_IF(!str_at(by_tag, "summary") || strcmp(str_at(by_tag, "summary"), "By tag") != 0,
            "the served route is the one listed");
    cJSON_Delete(doc);
    cwist_test_client_destroy(same_client);
    cwist_app_destroy(same);

    /* #1870: cwist_app_enable_swagger() pins Swagger UI version and preserves
     * an existing dynamic /openapi.json registered by cwist_app_enable_openapi(). */
    cwist_app *sw = cwist_app_create();
    FAIL_IF(!sw, "swagger app create");
    cwist_app_get(sw, "/items", users_handler);
    cwist_app_enable_openapi(sw, "/openapi.json", &meta);
    cwist_app_enable_swagger(sw, "/docs", "/nonexistent/should-not-overwrite.json");
    cwist_test_client *sw_client = cwist_test_client_create(sw);
    FAIL_IF(!sw_client, "swagger client create");
    {
        cwist_http_response *html = cwist_test_client_get(sw_client, "/docs");
        FAIL_IF(!html || html->status_code != CWIST_HTTP_OK || !html->body || !html->body->data,
                "swagger html served");
        FAIL_IF(!strstr(html->body->data, "swagger-ui-dist@5.17.14/"),
                "swagger UI asset version is pinned");
        cwist_http_response_destroy(html);
    }
    doc = fetch_spec(sw_client, "/openapi.json");
    FAIL_IF(!doc, "existing dynamic /openapi.json preserved when swagger is enabled");
    FAIL_IF(!cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(doc, "paths"),
                                              "/items"),
            "preserved dynamic /openapi.json lists live routes");
    cJSON_Delete(doc);
    cwist_test_client_destroy(sw_client);
    cwist_app_destroy(sw);

    /* Calling cwist_app_enable_swagger() with NULL path enables dynamic OpenAPI. */
    cwist_app *sw2 = cwist_app_create();
    FAIL_IF(!sw2, "swagger2 app create");
    cwist_app_get(sw2, "/ping", users_handler);
    cwist_app_enable_swagger(sw2, "/docs", NULL);
    cwist_test_client *sw2_client = cwist_test_client_create(sw2);
    doc = fetch_spec(sw2_client, "/openapi.json");
    FAIL_IF(!doc, "swagger with NULL spec path serves dynamic /openapi.json");
    FAIL_IF(!cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(doc, "paths"),
                                              "/ping"),
            "dynamic /openapi.json lists /ping");
    cJSON_Delete(doc);
    cwist_test_client_destroy(sw2_client);
    cwist_app_destroy(sw2);

    /* A second app keeps its own document. */
    cwist_app *other = cwist_app_create();
    FAIL_IF(!other, "second app");
    cwist_app_enable_openapi(other, NULL, NULL);
    cwist_test_client *other_client = cwist_test_client_create(other);
    doc = fetch_spec(other_client, "/openapi.json");
    FAIL_IF(!doc, "default path and metadata");
    FAIL_IF(strcmp(str_at(cJSON_GetObjectItemCaseSensitive(doc, "info"), "title"), "CWIST API") != 0,
            "default title");
    FAIL_IF(cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(doc, "paths")) != 0,
            "other app's routes do not leak in");
    cJSON_Delete(doc);
    cwist_test_client_destroy(other_client);
    cwist_app_destroy(other);

#ifdef CWIST_TEST_WRAP
    cwist_http_request *failed_req = cwist_http_request_create();
    failed_req->method = CWIST_HTTP_GET;
    cwist_sstring_assign(failed_req->path, "/spec.json");
    cwist_http_response *failed = cwist_http_response_create();
    fail_assign = 1;
    cwist_app_dispatch(app, failed_req, failed);
    fail_assign = 0;
    FAIL_IF(!failed || failed->status_code != CWIST_HTTP_INTERNAL_ERROR,
            "response allocation failure returns 500");
    cwist_http_response_destroy(failed);
    cwist_http_request_destroy(failed_req);
#endif

    cwist_test_client_destroy(client);
    cwist_app_destroy(app);
    printf("test_openapi: OK\n");
    return 0;
}
