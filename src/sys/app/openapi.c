/**
 * @file openapi.c
 * @brief Runtime OpenAPI 3.1 endpoint (#408).
 *
 * cwist_app_enable_openapi() mounts a GET route whose context is the app's
 * document state: metadata plus cwist_openapi_annotate() entries.  Every
 * request walks the live route table, so a route added anywhere shows up with
 * its path and method; annotations only add a summary and tags.
 *
 * The route owns the state and frees it with the app.  A small registry maps
 * the app back to its state so cwist_openapi_annotate() can find it.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/openapi.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cjson/cJSON.h>
#include <pthread.h>
#include <string.h>
#include <strings.h>

#include "routes_internal.h"

typedef struct openapi_note {
    cwist_http_method_t method;
    char *path;
    char *summary;
    char *tags;
    struct openapi_note *next;
} openapi_note;

typedef struct openapi_doc {
    cwist_app *app;
    char *json_path;
    char *title;
    char *version;
    char *description;
    char *server_url;
    openapi_note *notes;
    struct openapi_doc *next;
} openapi_doc;

static openapi_doc *g_docs;
static pthread_mutex_t g_docs_mu = PTHREAD_MUTEX_INITIALIZER;

static char *dup_or_null(const char *s) {
    return s ? cwist_strdup(s) : NULL;
}

static cwist_http_method_t method_from_string(const char *method) {
    static const cwist_http_method_t all[] = {
        CWIST_HTTP_GET,  CWIST_HTTP_POST, CWIST_HTTP_PUT,     CWIST_HTTP_DELETE,
        CWIST_HTTP_PATCH, CWIST_HTTP_HEAD, CWIST_HTTP_OPTIONS,
    };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (strcasecmp(method, cwist_http_method_to_string(all[i])) == 0) return all[i];
    }
    return CWIST_HTTP_UNKNOWN;
}

/* Caller holds g_docs_mu. */
static openapi_doc *find_doc(const cwist_app *app) {
    for (openapi_doc *d = g_docs; d; d = d->next) {
        if (d->app == app) return d;
    }
    return NULL;
}

static const openapi_note *find_note(const openapi_doc *doc, cwist_http_method_t method,
                                     const char *path) {
    for (const openapi_note *n = doc->notes; n; n = n->next) {
        if (n->method == method && strcmp(n->path, path) == 0) return n;
    }
    return NULL;
}

static void doc_destroy(void *ctx) {
    openapi_doc *doc = ctx;
    pthread_mutex_lock(&g_docs_mu);
    for (openapi_doc **p = &g_docs; *p; p = &(*p)->next) {
        if (*p == doc) {
            *p = doc->next;
            break;
        }
    }
    pthread_mutex_unlock(&g_docs_mu);

    while (doc->notes) {
        openapi_note *n = doc->notes;
        doc->notes = n->next;
        cwist_free(n->path);
        cwist_free(n->summary);
        cwist_free(n->tags);
        cwist_free(n);
    }
    cwist_free(doc->json_path);
    cwist_free(doc->title);
    cwist_free(doc->version);
    cwist_free(doc->description);
    cwist_free(doc->server_url);
    cwist_free(doc);
}

/* "/users/:id" -> "/users/{id}", with one required path parameter per segment.
 * A trailing '*' (a mux wildcard route: "/static/" followed by '*') becomes the path
 * parameter {wildcard}: OpenAPI path templating has no wildcard, and a literal
 * '*' would be read as part of the URL. */
static bool openapi_add_param(cJSON *params, const char *name, const char *description) {
    cJSON *p = cJSON_CreateObject();
    cJSON *schema = p ? cJSON_AddObjectToObject(p, "schema") : NULL;
    bool ok = p && schema && cJSON_AddStringToObject(p, "name", name) &&
              cJSON_AddStringToObject(p, "in", "path") &&
              cJSON_AddBoolToObject(p, "required", 1) &&
              cJSON_AddStringToObject(schema, "type", "string");
    if (ok && description) ok = cJSON_AddStringToObject(p, "description", description) != NULL;
    if (!ok || !cJSON_AddItemToArray(params, p)) {
        cJSON_Delete(p);
        return false;
    }
    return true;
}

static char *openapi_path(const char *route, cJSON *params, bool *invalid) {
    if (invalid) *invalid = false;
    if (!params) return NULL;
    size_t len = strlen(route);
    char *out = cwist_alloc(len * 2 + sizeof("{wildcard}"));
    if (!out) return NULL;
    char *w = out;
    for (const char *r = route; *r;) {
        if (*r == '*' && r[1] == '\0') {
            memcpy(w, "{wildcard}", 10);
            w += 10;
            r++;
            if (!openapi_add_param(params, "wildcard", "Rest of the request path; may contain '/'.")) {
                cwist_free(out);
                return NULL;
            }
            continue;
        }
        if (*r != ':' || (r != route && r[-1] != '/')) {
            *w++ = *r++;
            continue;
        }
        const char *name = ++r;
        while (*r && *r != '/') r++;
        if (r == name) {
            /* Bare "/:" segment has an empty parameter name; skip this route. */
            if (invalid) *invalid = true;
            cwist_free(out);
            return NULL;
        }
        *w++ = '{';
        memcpy(w, name, (size_t)(r - name));
        w += r - name;
        *w++ = '}';

        char *pname = cwist_strndup(name, (size_t)(r - name));
        bool ok = pname && openapi_add_param(params, pname, NULL);
        cwist_free(pname);
        if (!ok) {
            cwist_free(out);
            return NULL;
        }
    }
    *w = '\0';
    return out;
}

typedef struct {
    const openapi_doc *doc;
    cJSON *paths;
    cJSON *wildcards; /* keys of the paths that come from a route ending in '*' */
    bool oom;
} build_ctx;

/* Length of the "{name}" parameter at @p p, or 0. */
static size_t template_param_len(const char *p) {
    if (*p != '{') return 0;
    size_t n = strcspn(p, "/");
    return n > 2 && p[n - 1] == '}' ? n : 0;
}

static bool same_template(const char *a, const char *b) {
    while (*a && *b) {
        size_t na = template_param_len(a), nb = template_param_len(b);
        if (na && nb) {
            a += na;
            b += nb;
        } else if (*a++ != *b++) {
            return false;
        }
    }
    return *a == *b;
}

/* OpenAPI 3.1 treats "/users/{id}" and "/users/{uid}" as one path, which may
 * appear only once. Find that path under any parameter names and give @p params
 * the names it uses. A '*' spans several segments, so a route that ends in one
 * only matches another such route. Returns NULL with *oom unset when there is
 * none. */
static cJSON *find_same_template(const build_ctx *b, const char *path, bool wildcard,
                                 cJSON *params, bool *oom) {
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, b->paths) {
        if (cJSON_HasObjectItem(b->wildcards, item->string) == wildcard &&
            same_template(item->string, path))
            break;
    }
    if (!item) return NULL;

    cJSON *param = params->child;
    for (const char *p = item->string; *p && param; p++) {
        size_t n = template_param_len(p);
        if (n == 0) continue;
        char *name = cwist_strndup(p + 1, n - 2);
        cJSON *value = name ? cJSON_CreateString(name) : NULL;
        cwist_free(name);
        if (!value || !cJSON_ReplaceItemInObjectCaseSensitive(param, "name", value)) {
            cJSON_Delete(value);
            *oom = true;
            return NULL;
        }
        param = param->next;
        p += n - 1;
    }
    return item;
}

static void add_operation(void *ctx, cwist_http_method_t method, const char *route) {
    build_ctx *b = ctx;
    if (method == CWIST_HTTP_CONNECT || method == CWIST_HTTP_UNKNOWN) return;
    if (method == CWIST_HTTP_GET && strcmp(route, b->doc->json_path) == 0) return;

    cJSON *params = cJSON_CreateArray();
    bool invalid = false;
    char *path = params ? openapi_path(route, params, &invalid) : NULL;
    if (!path) {
        if (invalid) {
            cJSON_Delete(params);
            return;
        }
        goto oom;
    }
    cJSON *item = cJSON_GetObjectItemCaseSensitive(b->paths, path);
    size_t route_len = strlen(route);
    bool wildcard = route_len > 0 && route[route_len - 1] == '*';
    bool rename_oom = false;
    if (!item) item = find_same_template(b, path, wildcard, params, &rename_oom);
    if (rename_oom) {
        cwist_free(path);
        goto oom;
    }
    if (!item) {
        item = cJSON_AddObjectToObject(b->paths, path);
        if (wildcard && !cJSON_AddTrueToObject(b->wildcards, path)) item = NULL;
    }
    cwist_free(path);

    char verb[16];
    snprintf(verb, sizeof(verb), "%s", cwist_http_method_to_string(method));
    for (char *c = verb; *c; c++) *c = (char)(*c | 0x20);

    if (item && cJSON_GetObjectItemCaseSensitive(item, verb)) {
        /* Avoid emitting duplicate JSON keys when conflicting routes map to
         * the same templated path and HTTP verb. */
        cJSON_Delete(params);
        return;
    }

    cJSON *op = item ? cJSON_AddObjectToObject(item, verb) : NULL;
    if (!op) goto oom;
    const openapi_note *note = find_note(b->doc, method, route);
    if (note && note->summary && !cJSON_AddStringToObject(op, "summary", note->summary)) goto oom;
    if (note && note->tags) {
        cJSON *tags = cJSON_AddArrayToObject(op, "tags");
        char *list = cwist_strdup(note->tags);
        if (!tags || !list) {
            cwist_free(list);
            goto oom;
        }
        char *save = NULL;
        for (char *t = strtok_r(list, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
            while (*t == ' ') t++;
            if (*t) {
                cJSON *tag = cJSON_CreateString(t);
                if (!tag || !cJSON_AddItemToArray(tags, tag)) {
                    cJSON_Delete(tag);
                    cwist_free(list);
                    goto oom;
                }
            }
        }
        cwist_free(list);
    }
    if (cJSON_GetArraySize(params) > 0) {
        if (!cJSON_AddItemToObject(op, "parameters", params)) goto oom;
        params = NULL;
    }
    cJSON_Delete(params);
    cJSON *responses = cJSON_AddObjectToObject(op, "responses");
    cJSON *ok = responses ? cJSON_AddObjectToObject(responses, "200") : NULL;
    if (!ok || !cJSON_AddStringToObject(ok, "description", "OK")) goto oom;
    return;

oom:
    cJSON_Delete(params);
    b->oom = true;
}

static void openapi_handler(void *ctx, cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    const openapi_doc *doc = ctx;

    cJSON *root = cJSON_CreateObject();
    if (!root) goto oom;
    if (!cJSON_AddStringToObject(root, "openapi", "3.1.0")) goto oom;
    cJSON *info = cJSON_AddObjectToObject(root, "info");
    if (!info || !cJSON_AddStringToObject(info, "title", doc->title ? doc->title : "CWIST API") ||
        !cJSON_AddStringToObject(info, "version", doc->version ? doc->version : "1.0.0") ||
        (doc->description && !cJSON_AddStringToObject(info, "description", doc->description)))
        goto oom;
    cJSON *server = cJSON_CreateObject();
    cJSON *servers = cJSON_AddArrayToObject(root, "servers");
    if (!server || !servers || !cJSON_AddStringToObject(server, "url", doc->server_url ? doc->server_url : "/") ||
        !cJSON_AddItemToArray(servers, server)) {
        cJSON_Delete(server);
        goto oom;
    }

    build_ctx b = {.doc = doc,
                   .paths = cJSON_AddObjectToObject(root, "paths"),
                   .wildcards = cJSON_CreateObject(),
                   .oom = false};
    if (!b.paths || !b.wildcards) {
        cJSON_Delete(b.wildcards);
        goto oom;
    }
    pthread_mutex_lock(&g_docs_mu);
    cwist_app_foreach_route(doc->app, add_operation, &b);
    pthread_mutex_unlock(&g_docs_mu);
    cJSON_Delete(b.wildcards);
    if (b.oom) goto oom;

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_error_t body_err = cwist_sstring_assign(res->body, json);
    cJSON_free(json);
    if (!cwist_error_is_ok(&body_err)) {
        cwist_error_dispose(&body_err);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_error_dispose(&body_err);
    res->status_code = CWIST_HTTP_OK;
    cwist_error_t header_err = cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    if (!cwist_error_is_ok(&header_err)) {
        cwist_error_dispose(&header_err);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_error_dispose(&header_err);
    return;

oom:
    cJSON_Delete(root);
    res->status_code = CWIST_HTTP_INTERNAL_ERROR;
}

void cwist_app_enable_openapi(cwist_app *app, const char *json_path,
                              const cwist_openapi_meta_t *meta) {
    if (!app) return;
    pthread_mutex_lock(&g_docs_mu);
    bool enabled = find_doc(app) != NULL;
    pthread_mutex_unlock(&g_docs_mu);
    if (enabled) return;

    openapi_doc *doc = cwist_alloc(sizeof(*doc));
    if (!doc) return;
    doc->app = app;
    doc->json_path = cwist_strdup(json_path ? json_path : "/openapi.json");
    if (meta) {
        doc->title = dup_or_null(meta->title);
        doc->version = dup_or_null(meta->version);
        doc->description = dup_or_null(meta->description);
        doc->server_url = dup_or_null(meta->server_url);
    }
    if (!doc->json_path) {
        cwist_free(doc->title);
        cwist_free(doc->version);
        cwist_free(doc->description);
        cwist_free(doc->server_url);
        cwist_free(doc);
        return;
    }

    pthread_mutex_lock(&g_docs_mu);
    if (find_doc(app) != NULL) {
        pthread_mutex_unlock(&g_docs_mu);
        cwist_free(doc->json_path);
        cwist_free(doc->title);
        cwist_free(doc->version);
        cwist_free(doc->description);
        cwist_free(doc->server_url);
        cwist_free(doc);
        return;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(doc);
        cwist_gc_scope_disown(doc->json_path);
        cwist_gc_scope_disown(doc->title);
        cwist_gc_scope_disown(doc->version);
        cwist_gc_scope_disown(doc->description);
        cwist_gc_scope_disown(doc->server_url);
    }
    doc->next = g_docs;
    g_docs = doc;
    pthread_mutex_unlock(&g_docs_mu);

    /* cwist_app_get_ex() invokes doc_destroy() itself on every failure path. */
    cwist_error_t err = cwist_app_get_ex(app, doc->json_path, openapi_handler, doc, doc_destroy);
    cwist_error_dispose(&err);
}

void cwist_openapi_annotate(cwist_app *app, const char *method, const char *path,
                            const char *summary, const char *tags) {
    if (!app || !method || !path) return;
    cwist_http_method_t m = method_from_string(method);
    if (m == CWIST_HTTP_UNKNOWN) return;

    pthread_mutex_lock(&g_docs_mu);
    openapi_doc *doc = find_doc(app);
    openapi_note *note = doc ? (openapi_note *)find_note(doc, m, path) : NULL;
    if (doc && !note && (note = cwist_alloc(sizeof(*note)))) {
        note->method = m;
        note->path = cwist_strdup(path);
        if (!note->path) {
            cwist_free(note);
            note = NULL;
        } else {
            if (cwist_full_gc_enabled()) {
                cwist_gc_scope_disown(note);
                cwist_gc_scope_disown(note->path);
            }
            note->next = doc->notes;
            doc->notes = note;
        }
    }
    if (note) {
        cwist_free(note->summary);
        cwist_free(note->tags);
        note->summary = dup_or_null(summary);
        note->tags = dup_or_null(tags);
        if (cwist_full_gc_enabled()) {
            cwist_gc_scope_disown(note->summary);
            cwist_gc_scope_disown(note->tags);
        }
    }
    pthread_mutex_unlock(&g_docs_mu);
}
