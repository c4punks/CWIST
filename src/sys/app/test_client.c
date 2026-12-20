/** @file test_client.c
 * @brief test_client.c interface.
 */
#include <cwist/sys/app/test_client.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/sstring/sstring.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <ctype.h>
#include <stdbool.h>
#include <time.h>
#include <cwist/net/http/http.h>

/** @brief Duplicate a C string using cwist_alloc.
 * @param s Source string; may be NULL.
 * @return Newly allocated copy owned by the caller, or NULL if @p s is NULL or allocation fails.
 */
static char *clone_str(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = (char *)cwist_alloc(n);
    if (p) {
        memcpy(p, s, n);
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(p);
    }
    return p;
}

/** @brief Release a cookie and all strings it owns.
 * @param c Cookie to free; NULL is a no-op.
 */
static void free_cookie(cwist_test_client_cookie *c) {
    if (!c) return;
    cwist_free(c->name);
    cwist_free(c->value);
    cwist_free(c->path);
    cwist_free(c);
}

/** @brief Look up a cookie by name in a singly linked list.
 * @param head First node of the list.
 * @param name Cookie name to match; NULL matches nothing.
 * @return Matching node, or NULL if not found.
 */
static cwist_test_client_cookie *find_cookie(cwist_test_client_cookie *head, const char *name) {
    if (!name) return NULL;
    for (; head; head = head->next) {
        if (head->name && strcmp(head->name, name) == 0) return head;
    }
    return NULL;
}

/** @brief Look up a jar cookie by name and path (a cookie is keyed by both). */
static cwist_test_client_cookie *find_cookie_at(cwist_test_client_cookie *head, const char *name,
                                                const char *path) {
    for (; head; head = head->next) {
        if (!head->name || strcmp(head->name, name) != 0) continue;
        if ((!head->path && !path) || (head->path && path && strcmp(head->path, path) == 0))
            return head;
    }
    return NULL;
}

/** @brief RFC 6265 section 5.1.4 path-match; a cookie without a path (set by
 *         cwist_test_client_set_cookie() with NULL) matches every path. */
static bool cookie_path_matches(const char *cookie_path, const char *req_path) {
    if (!cookie_path || !*cookie_path) return true;
    if (!req_path || !*req_path) req_path = "/";
    size_t n = strlen(cookie_path);
    if (strncmp(req_path, cookie_path, n) != 0) return false;
    return req_path[n] == '\0' || cookie_path[n - 1] == '/' || req_path[n] == '/';
}

/** @brief RFC 6265 section 5.1.4 default-path of a request path (owned copy). */
static char *cookie_default_path(const char *req_path) {
    if (!req_path || req_path[0] != '/') return clone_str("/");
    const char *last = strrchr(req_path, '/');
    if (last == req_path) return clone_str("/");
    size_t n = (size_t)(last - req_path);
    char *out = (char *)cwist_alloc(n + 1);
    if (!out) return NULL;
    memcpy(out, req_path, n);
    out[n] = '\0';
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(out);
    return out;
}

static bool multipart_size_add(size_t *total, size_t amount);

/** @brief Build a Cookie header from the jar and ad-hoc pairs and add it to a request.
 * Does nothing if @p client or @p req is NULL, or if there are no valid cookies to send.
 * @param client Client owning the cookie jar.
 * @param req Request to receive the "Cookie" header.
 * @param adhoc Ad-hoc key/value pairs; may be NULL.
 * @param adhoc_count Number of entries in @p adhoc; NULL or empty-valued entries are skipped.
 */
static void cookie_jar_apply(cwist_test_client *client, cwist_http_request *req,
                             const cwist_test_client_kv *adhoc, size_t adhoc_count) {
    if (!client || !req) return;
    /* Send only cookies whose Path matches, as a browser does (#995). */
    const char *req_path = req->path && req->path->data ? req->path->data : "/";
#define JAR_SENDS(c) ((c)->name && (c)->value && cookie_path_matches((c)->path, req_path))
    size_t jar_count = 0;
    for (cwist_test_client_cookie *c = client->cookies; c; c = c->next) {
        if (JAR_SENDS(c)) jar_count++;
    }
    size_t valid_adhoc = 0;
    for (size_t i = 0; i < adhoc_count; i++) {
        if (adhoc && adhoc[i].key && adhoc[i].value) valid_adhoc++;
    }
    if (jar_count == 0 && valid_adhoc == 0) return;

    size_t buf_len = 0;
    for (cwist_test_client_cookie *c = client->cookies; c; c = c->next) {
        if (!JAR_SENDS(c)) continue;
        if (!multipart_size_add(&buf_len, strlen(c->name)) ||
            !multipart_size_add(&buf_len, 1) || !multipart_size_add(&buf_len, strlen(c->value)) ||
            !multipart_size_add(&buf_len, 2))
            return;
    }
    for (size_t i = 0; i < adhoc_count; i++) {
        if (!adhoc || !adhoc[i].key || !adhoc[i].value) continue;
        if (!multipart_size_add(&buf_len, strlen(adhoc[i].key)) ||
            !multipart_size_add(&buf_len, 1) ||
            !multipart_size_add(&buf_len, strlen(adhoc[i].value)) ||
            !multipart_size_add(&buf_len, 2))
            return;
    }

    if (buf_len == SIZE_MAX) return;
    char *cookie_header CWIST_DEFER_FREE = (char *)cwist_alloc(buf_len + 1);
    if (!cookie_header) return;
    cookie_header[0] = '\0';

    size_t pos = 0;
    for (cwist_test_client_cookie *c = client->cookies; c; c = c->next) {
        if (!JAR_SENDS(c)) continue;
        if (pos > 0) cookie_header[pos++] = ';';
        if (pos > 0) cookie_header[pos++] = ' ';
        pos += (size_t)snprintf(cookie_header + pos, buf_len + 1 - pos, "%s=%s", c->name, c->value);
    }
    for (size_t i = 0; i < adhoc_count; i++) {
        if (!adhoc || !adhoc[i].key || !adhoc[i].value) continue;
        if (pos > 0) cookie_header[pos++] = ';';
        if (pos > 0) cookie_header[pos++] = ' ';
        pos += (size_t)snprintf(cookie_header + pos, buf_len + 1 - pos, "%s=%s", adhoc[i].key,
                                adhoc[i].value);
    }
    cwist_http_header_add(&req->headers, "Cookie", cookie_header);
#undef JAR_SENDS
}

/** @brief Strip leading and trailing whitespace from a string in place.
 * @param s Mutable null-terminated string.
 * @return Pointer to the first non-whitespace character (within @p s).
 */
static char *trim(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = '\0';
    return s;
}

/** @brief Remove a cookie by name from the jar, if present.
 * @param client Client owning the cookie jar.
 * @param name Cookie name.
 */
static void cookie_jar_remove(cwist_test_client *client, const char *name, const char *path) {
    cwist_test_client_cookie *target = find_cookie_at(client->cookies, name, path);
    for (cwist_test_client_cookie **pp = &client->cookies; *pp; pp = &(*pp)->next) {
        if (*pp == target) {
            cwist_test_client_cookie *dead = *pp;
            *pp = dead->next;
            free_cookie(dead);
            return;
        }
    }
}

/** @brief Update the cookie jar from Set-Cookie headers in a response.
 * Cookies are keyed by name and path; a Set-Cookie without Path gets the
 * request's default-path. Adds new cookies to the head of the list; an existing
 * name/path pair gets its value replaced. A cookie with Max-Age <= 0, or with an Expires
 * date in the past and no Max-Age, is removed (RFC 6265 section 5.2.1, 5.2.2 and
 * 5.3). Malformed Set-Cookie headers are ignored.
 * @param client Client owning the cookie jar.
 * @param res Response whose headers are scanned; NULL is a no-op.
 * @param req_path Path of the request that got @p res (for the default-path).
 */
static void cookie_jar_update(cwist_test_client *client, cwist_http_response *res,
                              const char *req_path) {
    if (!client || !res) return;
    for (cwist_http_header_node *h = res->headers; h; h = h->next) {
        if (!h->key || !h->key->data || !h->value || !h->value->data ||
            strcasecmp(h->key->data, "Set-Cookie") != 0)
            continue;
        char *buf = clone_str(h->value->data);
        if (!buf) continue;
        char *saveptr = NULL;
        char *name_val = strtok_r(buf, ";", &saveptr);
        if (!name_val) {
            cwist_free(buf);
            continue;
        }
        name_val = trim(name_val);
        char *eq = strchr(name_val, '=');
        if (!eq) {
            cwist_free(buf);
            continue;
        }
        *eq = '\0';
        char *name = clone_str(trim(name_val));
        char *value = clone_str(trim(eq + 1));
        if (!name || !value) {
            cwist_free(name);
            cwist_free(value);
            cwist_free(buf);
            continue;
        }
        char *path = NULL;
        bool has_max_age = false, expired = false, expires_past = false;
        char *rest = strtok_r(NULL, ";", &saveptr);
        while (rest) {
            rest = trim(rest);
            if (strncasecmp(rest, "Path=", 5) == 0 && !path) {
                path = clone_str(trim(rest + 5));
            } else if (strncasecmp(rest, "Max-Age=", 8) == 0) {
                /* RFC 6265 section 5.2.2: digits with an optional leading
                 * '-'; anything else is ignored. */
                const char *v = trim(rest + 8);
                const char *d = *v == '-' ? v + 1 : v;
                if (*d && strspn(d, "0123456789") == strlen(d)) {
                    has_max_age = true;
                    expired = *v == '-' || strspn(d, "0") == strlen(d);
                }
            } else if (strncasecmp(rest, "Expires=", 8) == 0) {
                time_t when = cwist_http_parse_date(trim(rest + 8));
                expires_past = when != (time_t)-1 && when <= time(NULL);
            }
            rest = strtok_r(NULL, ";", &saveptr);
        }
        /* No (or a relative) Path: the request's default-path (RFC 6265
         * section 5.2.4). */
        if (!path || path[0] != '/') {
            cwist_free(path);
            path = cookie_default_path(req_path);
            if (!path) {
                cwist_free(name);
                cwist_free(value);
                cwist_free(buf);
                continue;
            }
        }
        /* Max-Age wins over Expires (RFC 6265 section 5.3, step 3). */
        if (has_max_age ? expired : expires_past) {
            cookie_jar_remove(client, name, path);
            cwist_free(name);
            cwist_free(value);
            cwist_free(path);
            cwist_free(buf);
            continue;
        }
        cwist_test_client_cookie *c = find_cookie_at(client->cookies, name, path);
        if (c) {
            cwist_free(c->value);
            c->value = value;
            cwist_free(path);
            cwist_free(name);
        } else {
            c = (cwist_test_client_cookie *)cwist_alloc(sizeof(*c));
            if (c) {
                if (cwist_full_gc_enabled()) cwist_gc_scope_disown(c);
                c->name = name;
                c->value = value;
                c->path = path;
                c->next = client->cookies;
                client->cookies = c;
            } else {
                cwist_free(name);
                cwist_free(value);
                cwist_free(path);
            }
        }
        cwist_free(buf);
    }
}

/** @brief Create a test HTTP client bound to an app.
 * @param app App to dispatch requests to; must not be NULL.
 * @return Newly allocated client with an empty cookie jar, or NULL on invalid input or
 *         allocation failure. Free with cwist_test_client_destroy().
 */
cwist_test_client *cwist_test_client_create(cwist_app *app) {
    if (!app) return NULL;
    cwist_test_client *client = (cwist_test_client *)cwist_alloc(sizeof(cwist_test_client));
    if (!client) return NULL;
    client->app = app;
    client->cookies = NULL;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(client);
    return client;
}

/** @brief Destroy a test client and free all its cookies.
 * @param client Client to destroy; NULL is a no-op.
 */
void cwist_test_client_destroy(cwist_test_client *client) {
    if (!client) return;
    cwist_test_client_clear_cookies(client);
    cwist_free(client);
}

/** @brief Build and dispatch an HTTP request through the client.
 * Splits any query string off @p path, applies options (body, content type, headers,
 * ad-hoc cookies), adds jar cookies, dispatches to the app, and updates the cookie jar
 * from the response. The request object is destroyed before returning.
 * @param client Client to send through.
 * @param method HTTP method to use.
 * @param path Request path, optionally containing a "?query" suffix; must not be NULL.
 * @param opts Optional request options; NULL means no body, headers, or ad-hoc cookies.
 * @return Newly allocated response owned by the caller (free with
 *         cwist_http_response_destroy()), or NULL on invalid input or allocation failure.
 */
static cwist_http_response *do_request(cwist_test_client *client, cwist_http_method_t method,
                                       const char *path,
                                       const cwist_test_client_request_options *opts) {
    if (!client || !client->app || !path) return NULL;
    cwist_http_request *req = cwist_http_request_create();
    if (!req) return NULL;
    req->method = method;

    const char *query = opts && opts->query_string ? opts->query_string : NULL;
    const char *hash = strchr(path, '?');
    if (hash) {
        size_t path_len = (size_t)(hash - path);
        char *path_only CWIST_DEFER_FREE = (char *)cwist_alloc(path_len + 1);
        if (!path_only) {
            cwist_http_request_destroy(req);
            return NULL;
        }
        memcpy(path_only, path, path_len);
        path_only[path_len] = '\0';
        cwist_sstring_assign(req->path, path_only);
        query = hash + 1;
    } else {
        cwist_sstring_assign(req->path, (char *)path);
    }
    if (query) {
        cwist_sstring_assign(req->query, (char *)query);
        if (!req->query_params) req->query_params = cwist_query_map_create();
        cwist_query_map_clear(req->query_params);
        cwist_query_map_parse(req->query_params, query);
    }

    const char *body = opts ? opts->body : NULL;
    const char *content_type = opts ? opts->content_type : NULL;

    if (body) {
        if (opts && opts->body_len > 0) {
            cwist_sstring_assign_len(req->body, (char *)body, opts->body_len);
        } else {
            cwist_sstring_assign(req->body, (char *)body);
        }
    }
    if (content_type) cwist_http_header_add(&req->headers, "Content-Type", content_type);

    if (opts && opts->headers) {
        for (size_t i = 0; i < opts->header_count; i++) {
            if (opts->headers[i].key && opts->headers[i].value)
                cwist_http_header_add(&req->headers, opts->headers[i].key, opts->headers[i].value);
        }
    }

    cookie_jar_apply(client, req, opts ? opts->cookies : NULL, opts ? opts->cookie_count : 0);

    cwist_http_response *res = cwist_http_response_create();
    if (!res) {
        cwist_http_request_destroy(req);
        return NULL;
    }
    cwist_app_dispatch(client->app, req, res);
    cookie_jar_update(client, res, req->path ? req->path->data : NULL);
    cwist_http_request_destroy(req);
    return res;
}

/** @brief Send a request with explicit method and options.
 * @param client Client to send through.
 * @param method HTTP method to use.
 * @param path Request path, optionally containing a "?query" suffix.
 * @param opts Optional request options (body, headers, content type, ad-hoc cookies).
 * @return Response owned by the caller, or NULL on failure. See do_request().
 */
cwist_http_response *cwist_test_client_request_ex(cwist_test_client *client,
                                                  cwist_http_method_t method, const char *path,
                                                  const cwist_test_client_request_options *opts) {
    return do_request(client, method, path, opts);
}

/** @brief Send a GET request.
 * @param client Client to send through.
 * @param path Request path, optionally containing a "?query" suffix.
 * @return Response owned by the caller, or NULL on failure. See do_request().
 */
cwist_http_response *cwist_test_client_get(cwist_test_client *client, const char *path) {
    return do_request(client, CWIST_HTTP_GET, path, NULL);
}

/** @brief Send a POST request with a plain-text body.
 * @param client Client to send through.
 * @param path Request path.
 * @param body Null-terminated request body; may be NULL.
 * @return Response owned by the caller, or NULL on failure. See do_request().
 */
cwist_http_response *cwist_test_client_post(cwist_test_client *client, const char *path,
                                            const char *body) {
    cwist_test_client_request_options opts = {0};
    opts.body = body;
    return do_request(client, CWIST_HTTP_POST, path, &opts);
}

/** @brief Send a POST request with a JSON body and application/json content type.
 * @param client Client to send through.
 * @param path Request path.
 * @param json_body Null-terminated JSON body; may be NULL.
 * @return Response owned by the caller, or NULL on failure. See do_request().
 */
cwist_http_response *cwist_test_client_post_json(cwist_test_client *client, const char *path,
                                                 const char *json_body) {
    cwist_test_client_request_options opts = {0};
    opts.body = json_body;
    opts.content_type = "application/json";
    return do_request(client, CWIST_HTTP_POST, path, &opts);
}

/** @brief Send a PUT request with a plain-text body.
 * @param client Client to send through.
 * @param path Request path.
 * @param body Null-terminated request body; may be NULL.
 * @return Response owned by the caller, or NULL on failure. See do_request().
 */
cwist_http_response *cwist_test_client_put(cwist_test_client *client, const char *path,
                                           const char *body) {
    cwist_test_client_request_options opts = {0};
    opts.body = body;
    return do_request(client, CWIST_HTTP_PUT, path, &opts);
}

/** @brief Send a DELETE request.
 * @param client Client to send through.
 * @param path Request path.
 * @return Response owned by the caller, or NULL on failure. See do_request().
 */
cwist_http_response *cwist_test_client_delete(cwist_test_client *client, const char *path) {
    return do_request(client, CWIST_HTTP_DELETE, path, NULL);
}

/** @brief Send a PATCH request with a plain-text body.
 * @param client Client to send through.
 * @param path Request path.
 * @param body Null-terminated request body; may be NULL.
 * @return Response owned by the caller, or NULL on failure. See do_request().
 */
cwist_http_response *cwist_test_client_patch(cwist_test_client *client, const char *path,
                                             const char *body) {
    cwist_test_client_request_options opts = {0};
    opts.body = body;
    return do_request(client, CWIST_HTTP_PATCH, path, &opts);
}

static bool multipart_size_add(size_t *total, size_t amount) {
    if (amount > SIZE_MAX - *total) return false;
    *total += amount;
    return true;
}

/** @brief Send a POST request with a single-file multipart/form-data body.
 * Builds the multipart body with a fixed boundary, including Content-Disposition and
 * Content-Type headers for the file part. The body buffer is freed before returning.
 * @param client Client to send through.
 * @param path Request path.
 * @param field_name Form field name for the file part; must not be NULL.
 * @param file_name File name for the Content-Disposition header; must not be NULL.
 * @param content_type MIME type of the file data; must not be NULL.
 * @param data Raw file bytes; must not be NULL.
 * @param data_len Length of @p data in bytes.
 * @return Response owned by the caller, or NULL on invalid input or allocation failure.
 */
cwist_http_response *cwist_test_client_post_multipart(cwist_test_client *client, const char *path,
                                                      const char *field_name, const char *file_name,
                                                      const char *content_type, const char *data,
                                                      size_t data_len) {
    if (!client || !client->app || !path || !field_name || !file_name || !content_type || !data)
        return NULL;
    const char *boundary = "CWISTTestClientBoundary7MA4YWxkTrZu0gW";
    size_t boundary_len = strlen(boundary);

    size_t body_len = 0;
    const size_t amounts[] = {2,
                              boundary_len,
                              2,
                              38,
                              strlen(field_name),
                              25,
                              strlen(file_name),
                              16,
                              strlen(content_type),
                              4,
                              data_len,
                              2,
                              boundary_len,
                              2,
                              2};
    for (size_t i = 0; i < sizeof(amounts) / sizeof(amounts[0]); i++) {
        if (!multipart_size_add(&body_len, amounts[i])) return NULL;
    }
    if (body_len == SIZE_MAX) return NULL;
    char *body = (char *)cwist_alloc(body_len + 1);
    if (!body) return NULL;

    size_t pos = 0;
    pos += (size_t)snprintf(body + pos, body_len + 1 - pos, "--%s\r\n", boundary);
    pos += (size_t)snprintf(body + pos, body_len + 1 - pos,
                            "Content-Disposition: form-data; name=\"%s\"; filename=\"%s\"\r\n",
                            field_name, file_name);
    pos +=
        (size_t)snprintf(body + pos, body_len + 1 - pos, "Content-Type: %s\r\n\r\n", content_type);
    memcpy(body + pos, data, data_len);
    pos += data_len;
    pos += (size_t)snprintf(body + pos, body_len + 1 - pos, "\r\n--%s--\r\n", boundary);
    body[pos] = '\0';

    char ct[256];
    snprintf(ct, sizeof(ct), "multipart/form-data; boundary=%s", boundary);

    cwist_test_client_request_options opts = {0};
    opts.body = body;
    opts.body_len = pos; /* bytes written; body_len is only an upper bound */
    opts.content_type = ct;
    cwist_http_response *res = do_request(client, CWIST_HTTP_POST, path, &opts);
    cwist_free(body);
    return res;
}

/** @brief Set or replace a cookie in the client's jar.
 * A cookie with the same name gets its value replaced (and path, if @p path is given);
 * otherwise a new cookie is prepended to the jar. Strings are copied.
 * @param client Client owning the jar; NULL is a no-op.
 * @param name Cookie name; must not be NULL.
 * @param value Cookie value; NULL clears the stored value.
 * @param path Cookie path; NULL leaves the path unchanged for existing cookies or stores
 *             no path for new ones.
 */
void cwist_test_client_set_cookie(cwist_test_client *client, const char *name, const char *value,
                                  const char *path) {
    if (!client || !name) return;
    cwist_test_client_cookie *c = find_cookie(client->cookies, name);
    if (c) {
        char *new_value = value ? clone_str(value) : NULL;
        char *new_path = path ? clone_str(path) : NULL;
        if ((value && !new_value) || (path && !new_path)) {
            cwist_free(new_value);
            cwist_free(new_path);
            return;
        }
        cwist_free(c->value);
        c->value = new_value;
        if (path) {
            cwist_free(c->path);
            c->path = new_path;
        }
    } else {
        c = (cwist_test_client_cookie *)cwist_alloc(sizeof(*c));
        if (!c) return;
        c->name = clone_str(name);
        c->value = value ? clone_str(value) : NULL;
        c->path = path ? clone_str(path) : NULL;
        if (!c->name || (value && !c->value) || (path && !c->path)) {
            cwist_free(c->name);
            cwist_free(c->value);
            cwist_free(c->path);
            cwist_free(c);
            return;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(c);
        c->next = client->cookies;
        client->cookies = c;
    }
}

/** @brief Get the value of a cookie from the client's jar.
 * @param client Client owning the jar; NULL yields NULL.
 * @param name Cookie name to look up.
 * @return Cookie value, or NULL if not found or on invalid input. The returned pointer
 *         is owned by the client and must not be freed.
 */
const char *cwist_test_client_get_cookie(cwist_test_client *client, const char *name) {
    if (!client || !name) return NULL;
    cwist_test_client_cookie *c = find_cookie(client->cookies, name);
    return c ? c->value : NULL;
}

/** @brief Remove and free all cookies in the client's jar.
 * @param client Client owning the jar; NULL is a no-op.
 */
void cwist_test_client_clear_cookies(cwist_test_client *client) {
    if (!client) return;
    cwist_test_client_cookie *c = client->cookies;
    while (c) {
        cwist_test_client_cookie *next = c->next;
        free_cookie(c);
        c = next;
    }
    client->cookies = NULL;
}
