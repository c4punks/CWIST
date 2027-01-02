#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include <sched.h>
#if defined(__linux__) && defined(_GNU_SOURCE)
#include "worker_affinity.h"
#endif
#include "assets_internal.h"
#include "../file_confine.h"
#include "routes_internal.h"
#include "app_route_internal.h"
/* Application headers (external) */
#include <cwist/sys/app/app.h>
#include <cwist/openapi.h>
#include <cwist/net/http/session.h>
#include <cwist/sys/app/config.h>
#include <cwist/sys/app/logger.h>
#include <cwist/sys/app/shutdown.h>
#include <cwist/sys/app/big_dumb_reply.h>
/* WASM/WASI header (external) */
#include <cwist/sys/wasi.h>
/* Healthz header (external) */
#include <cwist/sys/health/healthz.h>
/* Network headers (external) */
#include <cwist/net/http/http.h>
#include <cwist/net/http/async.h>
#include <cwist/net/http/https.h>
#include <cwist/net/http/http2.h>
#include <cwist/net/grpc/grpc.h>
#include <cwist/net/http/http3.h>
#ifdef CWIST_HTTP3
#include "../../net/http/http3_global.h"
#endif
#include <cwist/net/http/async_server.h>

/* Network headers (internal) */
#include "../../net/http/async_internal.h"
#include "../../net/http/http_header_internal.h"
#include "../../net/http/http_live.h"
#include "../../net/http/https_internal.h"
#include "../../net/http/path_decode.h"
#include "../../net/http/session_internal.h"
#include "../../net/http/sockopts.h"
#include "../../net/http/simd_parser.h"
#include "../../net/websocket/ws_async_internal.h"
#include "../../net/websocket/ws_tls.h"
/* I/O headers (internal) */
#include "../io/async_debug.h"
/* Core headers */
#include <cwist/core/sstring/sstring.h>
#include <cwist/core/db/nuke_db.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/utils/json_builder.h>
/* Libttak headers */
#include <ttak/mem/mem.h>
#include <ttak/timing/timing.h>
#include <ttak/priority/scheduler.h>
#include <ttak/async/sched.h>

/* Standard C libraries & POSIX & etc */
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <strings.h>
#include <limits.h>
#include <stdatomic.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#include <unistd.h>
#include <cwist/sys/platform.h>
#if defined(CWIST_PLATFORM_HOSTED)
#include <sys/wait.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#include <signal.h>
#endif
#include <errno.h>
#include <fcntl.h>
#ifndef CWIST_BAREMETAL /* newlib ships no poll/inet/dirent headers */
#include <poll.h>
#endif
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#ifndef CWIST_BAREMETAL
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <dirent.h>
#endif
#include <sys/stat.h>
#ifndef CWIST_PLATFORM_NO_PROC
#include <sys/resource.h>
#endif
#include <time.h>
#include <pthread.h>
#include "app_internal.h"

static bool cwist_route_table_insert(cwist_route_table *table, const char *path, const char *name,
                                     cwist_http_method_t method, const cwist_route_target *target,
                                     cwist_endpoint_opt_t opts);
static cwist_route_entry *cwist_route_table_match_params(cwist_route_table *table,
                                                         cwist_http_request *req,
                                                         cwist_http_method_t method);
static bool match_path(const char *pattern, const char *actual, cwist_query_map *params);
static void execute_chain(cwist_app *app, cwist_http_request *req, cwist_http_response *res,
                          cwist_handler_func final_handler, void *handler_data);

/**
 * @brief Detect whether a route pattern contains colon-prefixed path parameters.
 * @param path Route pattern to inspect.
 * @return true when the path contains parameter segments.
 */
static bool route_has_params(const char *path) {
    if (!path) return false;
    return strchr(path, ':') != NULL;
}

/**
 * @brief Hash a method/path pair into the fixed route-table bucket space.
 * @param method HTTP method associated with the route.
 * @param path Route path string.
 * @param bucket_count Number of buckets in the route table.
 * @return Bucket index for the route.
 */
static size_t cwist_route_hash(cwist_http_method_t method, const char *path, size_t path_len,
                               size_t bucket_count) {
    const unsigned long long FNV_OFFSET = 1469598103934665603ULL;
    const unsigned long long FNV_PRIME = 1099511628211ULL;
    unsigned long long hash = FNV_OFFSET ^ (unsigned long long)method;
    const unsigned char *ptr = (const unsigned char *)path;
    for (size_t i = 0; i < path_len; i++) {
        hash ^= (unsigned long long)ptr[i];
        hash *= FNV_PRIME;
    }
    return (size_t)(hash % bucket_count);
}

/* Run and forget an entry's context destructor, if it owns one. */
static void cwist_route_entry_release_ctx(cwist_route_entry *entry) {
    if (entry->ctx_destroy) entry->ctx_destroy(entry->user_ctx);
    entry->user_ctx = NULL;
    entry->ctx_destroy = NULL;
}

static void cwist_route_entry_set_target(cwist_route_entry *entry,
                                         const cwist_route_target *target) {
    entry->handler = target->handler;
    entry->handler_ex = target->handler_ex;
    entry->user_ctx = target->user_ctx;
    entry->ctx_destroy = target->ctx_destroy;
    entry->ws_handler = target->ws_handler;
    entry->ws_handler_ex = target->ws_handler_ex;
    entry->ws_async_on_message = target->ws_async_on_message;
    entry->ws_async_on_open = target->ws_async_on_open;
    entry->ws_async_on_close = target->ws_async_on_close;
    entry->ws_async_user_data = target->ws_async_on_message ? target->user_ctx : NULL;
    entry->ws_async_max_message_bytes = target->ws_async_max_message_bytes;
    entry->ws_async_subprotocol = target->ws_async_subprotocol;
}

static cwist_route_entry *cwist_route_entry_create(const char *path, const char *name,
                                                   cwist_http_method_t method,
                                                   const cwist_route_target *target,
                                                   cwist_endpoint_opt_t opts) {
    cwist_route_entry *entry = (cwist_route_entry *)cwist_alloc(sizeof(cwist_route_entry));
    if (!entry) return NULL;
    entry->path = cwist_strdup(path ? path : "/");
    entry->name = name ? cwist_strdup(name) : NULL;
    if (!entry->path || (name && !entry->name)) {
        cwist_free(entry->path);
        cwist_free(entry->name);
        cwist_free(entry);
        return NULL;
    }
    entry->path_len = strlen(entry->path);
    entry->method = method;
    cwist_route_entry_set_target(entry, target);
    entry->ws_policy = target->ws_policy;
    entry->ws_policy_owned = false;
    entry->opts = opts;
    entry->has_params = route_has_params(entry->path);
    entry->next = NULL;
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(entry);
        cwist_gc_scope_disown(entry->path);
        cwist_gc_scope_disown(entry->name);
    }
    return entry;
}

/**
 * @brief Destroy one route entry, its owned strings, and its owned context.
 * @param entry Route entry to release.
 */
static void cwist_ws_route_policy_clear_origins(cwist_ws_route_policy *p) {
    for (size_t i = 0; i < p->origin_count; i++) cwist_free(p->origins[i]);
    cwist_free(p->origins);
    p->origins = NULL;
    p->origin_count = 0;
    p->has_origins = false;
}

static void cwist_route_entry_free(cwist_route_entry *entry) {
    if (!entry) return;
    if (entry->ws_policy_owned && entry->ws_policy) {
        cwist_ws_route_policy_clear_origins(entry->ws_policy);
        cwist_free(entry->ws_policy);
    }
    cwist_route_entry_release_ctx(entry);
    cwist_free(entry->path);
    cwist_free(entry->name);
    cwist_free(entry);
}

cwist_route_table *cwist_app_priv_route_table_create(void) {
    cwist_route_table *table = (cwist_route_table *)cwist_alloc(sizeof(cwist_route_table));
    if (!table) return NULL;
    table->bucket_count = CWIST_ROUTE_BUCKETS;
    table->buckets =
        (cwist_route_entry **)cwist_alloc_array(table->bucket_count, sizeof(cwist_route_entry *));
    if (!table->buckets) {
        cwist_free(table);
        return NULL;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(table);
        cwist_gc_scope_disown(table->buckets);
    }
    table->param_routes = NULL;
    table->error_ex = NULL;
    return table;
}

static void error_ex_entry_free(cwist_error_handler_ex_entry *e) {
    if (e->destroy) e->destroy(e->user_ctx);
    cwist_free(e);
}

/* Unlink and release the context-carrying handler for @p status, or the
 * global one. */
void cwist_app_priv_error_ex_remove(cwist_route_table *table, bool global, cwist_http_status_t status) {
    if (!table) return;
    for (cwist_error_handler_ex_entry **link = &table->error_ex; *link; link = &(*link)->next) {
        cwist_error_handler_ex_entry *e = *link;
        if (e->global == global && (global || e->status_code == status)) {
            *link = e->next;
            error_ex_entry_free(e);
            return;
        }
    }
}

cwist_error_handler_ex_entry *cwist_app_priv_error_ex_find(const cwist_route_table *table, bool global,
                                                   cwist_http_status_t status) {
    if (!table) return NULL;
    for (cwist_error_handler_ex_entry *e = table->error_ex; e; e = e->next) {
        if (e->global == global && (global || e->status_code == status)) return e;
    }
    return NULL;
}

/* Takes ownership of user_ctx: on failure the destructor runs here. */
bool cwist_app_priv_error_ex_put(cwist_route_table *table, bool global, cwist_http_status_t status,
                         cwist_error_handler_ex_func handler, void *user_ctx,
                         cwist_handler_ctx_destroy_func destroy) {
    cwist_error_handler_ex_entry *e =
        (cwist_error_handler_ex_entry *)cwist_alloc(sizeof(*e));
    if (!e) {
        if (destroy) destroy(user_ctx);
        return false;
    }
    e->global = global;
    e->status_code = status;
    e->handler = handler;
    e->user_ctx = user_ctx;
    e->destroy = destroy;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(e);
    cwist_error_handler_ex_entry *old = cwist_app_priv_error_ex_find(table, global, status);
    if (old && user_ctx && old->user_ctx == user_ctx) old->destroy = NULL;
    cwist_app_priv_error_ex_remove(table, global, status);
    e->next = table->error_ex;
    table->error_ex = e;
    return true;
}

/**
 * @brief Destroy the route table, including static and parameterized route chains.
 * @param table Route table to release.
 */
void cwist_app_priv_route_table_destroy(cwist_route_table *table) {
    if (!table) return;
    for (size_t i = 0; i < table->bucket_count; i++) {
        cwist_route_entry *curr = table->buckets[i];
        while (curr) {
            cwist_route_entry *next = curr->next;
            cwist_route_entry_free(curr);
            curr = next;
        }
    }
    cwist_free(table->buckets);

    cwist_route_entry *param = table->param_routes;
    while (param) {
        cwist_route_entry *next = param->next;
        cwist_route_entry_free(param);
        param = next;
    }
    while (table->error_ex) {
        cwist_error_handler_ex_entry *next = table->error_ex->next;
        error_ex_entry_free(table->error_ex);
        table->error_ex = next;
    }
    cwist_free(table);
}

/**
 * @brief Add a route, or replace the target of an existing exact route.
 *
 * The table takes ownership of target->user_ctx when target->ctx_destroy is
 * set; on failure the destructor runs before returning, so the caller never
 * has to clean up a context it handed over.
 * @return true when the route is in the table.
 */
static bool cwist_route_table_insert(cwist_route_table *table, const char *path, const char *name,
                                     cwist_http_method_t method, const cwist_route_target *target,
                                     cwist_endpoint_opt_t opts) {
    cwist_route_entry *entry =
        (table && path) ? cwist_route_entry_create(path, name, method, target, opts) : NULL;
    if (!entry) {
        if (target->ctx_destroy) target->ctx_destroy(target->user_ctx);
        return false;
    }

    if (entry->has_params) {
        cwist_route_entry *curr = table->param_routes;
        while (curr) {
            if (curr->method == method && strcmp(curr->path, entry->path) == 0) {
                if (!target->user_ctx || curr->user_ctx != target->user_ctx) {
                    cwist_route_entry_release_ctx(curr);
                }
                cwist_route_entry_set_target(curr, target);
                curr->opts = opts;
                if (entry->name) {
                    cwist_free(curr->name);
                    curr->name = entry->name;
                    entry->name = NULL;
                }
                entry->ctx_destroy = NULL;
                cwist_route_entry_free(entry);
                return true;
            }
            curr = curr->next;
        }
        entry->next = table->param_routes;
        table->param_routes = entry;
        return true;
    }

    size_t idx = cwist_route_hash(method, entry->path, entry->path_len, table->bucket_count);
    cwist_route_entry **bucket = &table->buckets[idx];
    cwist_route_entry *curr = *bucket;
    while (curr) {
        if (!curr->has_params && curr->method == method && strcmp(curr->path, entry->path) == 0) {
            /* Re-registering the same non-NULL context keeps it alive; anything else
             * releases the old one before the new target takes over. */
            if (!target->user_ctx || curr->user_ctx != target->user_ctx) {
                cwist_route_entry_release_ctx(curr);
            }
            cwist_route_entry_set_target(curr, target);
            curr->opts = opts;
            /* The replacement entry never owned the context now in curr. */
            entry->ctx_destroy = NULL;
            cwist_route_entry_free(entry);
            return true;
        }
        curr = curr->next;
    }

    entry->next = *bucket;
    *bucket = entry;
    return true;
}

cwist_route_entry *cwist_app_priv_route_table_lookup(cwist_route_table *table,
                                                   cwist_http_method_t method, const char *path) {
    if (!table || !path) return NULL;
    /* One scan of the path: length feeds both the hash and the compare. */
    size_t path_len = strlen(path);
    size_t idx = cwist_route_hash(method, path, path_len, table->bucket_count);
    cwist_route_entry *curr = table->buckets[idx];

    uint64_t path_u64 = 0;
    const bool use_fast_path = (path_len <= 8);
    if (use_fast_path) {
        memcpy(&path_u64, path, path_len); // Safe copy
    }

    while (curr) {
        if (curr->method == method) {
            if (use_fast_path) {
                /* Length is cached on the entry; immutable after insert. */
                if (curr->path_len == path_len) {
                    uint64_t curr_u64 = 0;
                    memcpy(&curr_u64, curr->path, curr->path_len);
                    if (path_u64 == curr_u64) return curr;
                }
            } else {
                if (curr->path_len == path_len && memcmp(curr->path, path, path_len) == 0) {
                    return curr;
                }
            }
        }
        curr = curr->next;
    }
    return NULL;
}

static cwist_route_entry *cwist_route_table_match_params(cwist_route_table *table,
                                                         cwist_http_request *req,
                                                         cwist_http_method_t method) {
    if (!table || !req || !req->path || !req->path->data) return NULL;
    cwist_route_entry *curr = table->param_routes;
    while (curr) {
        if (curr->method == method) {
            if (!req->path_params) {
                /* Probe without capturing: no heap alloc, no map clearing per
                 * candidate. Only a confirmed match pays for the params map. */
                if (match_path(curr->path, req->path->data, NULL)) {
                    req->path_params = cwist_query_map_create();
                    if (!req->path_params) return NULL;
                    match_path(curr->path, req->path->data, req->path_params);
                    return curr;
                }
            } else if (match_path(curr->path, req->path->data, req->path_params)) {
                return curr;
            }
        }
        curr = curr->next;
    }
    return NULL;
}

static bool cwist_route_table_path_allows(cwist_route_table *table, const char *path,
                                          cwist_http_method_t method) {
    if (cwist_app_priv_route_table_lookup(table, method, path)) return true;
    for (cwist_route_entry *route = table->param_routes; route; route = route->next) {
        if (route->method == method && match_path(route->path, path, NULL)) return true;
    }
    return false;
}


/**
 * @brief Advance the middleware chain or invoke the final route handler.
 * @param req Active request object.
 * @param res Active response object.
 */
static void mw_next_wrapper(cwist_http_request *req, cwist_http_response *res) {
    mw_executor_ctx *ctx = (mw_executor_ctx *)req->private_data;
    if (!ctx) return;

    if (ctx->current_mw_node) {
        cwist_middleware_node *node = ctx->current_mw_node;
        // Advance the chain for the next "next" call
        ctx->current_mw_node = node->next;
        if (node->is_ex) {
            node->func_ex(req, res, mw_next_wrapper, node->user_ctx);
        } else {
            node->func(req, res, mw_next_wrapper);
        }
    } else if (ctx->final_handler) {
        ctx->final_handler(req, res);
    }
}

/**
 * @brief Execute the application's middleware list around one final route handler.
 * @param app Application whose middleware chain should run.
 * @param req Active request object.
 * @param res Active response object.
 * @param final_handler Route handler to invoke after middleware.
 * @param handler_data Reserved handler payload slot.
 */
static void execute_chain(cwist_app *app, cwist_http_request *req, cwist_http_response *res,
                          cwist_handler_func final_handler, void *handler_data) {
    mw_executor_ctx ctx = {app->middlewares, final_handler, handler_data};
    req->private_data = &ctx;
    if (__builtin_expect(!app->middlewares, 1)) {
        /* No middleware: still expose the executor ctx so final handlers
         * (e.g. the static-file handler) can reach handler_data. */
        if (final_handler) final_handler(req, res);
    } else {
        mw_next_wrapper(req, res);
    }
    req->private_data = NULL;
}


static void add_route_named(cwist_app *app, const char *path, const char *name,
                            cwist_http_method_t method, cwist_handler_func handler,
                            cwist_endpoint_opt_t opts) {
    if (!app || !app->router || !path) return;
    if (opts == 0) {
        opts = CWIST_ENDPOINT_DEFAULT;
    }
    const cwist_route_target target = {.handler = handler};
    cwist_route_table_insert(app->router, path, name, method, &target, opts);
}

/* Shared body of the cwist_app_*_ex() registrations. The context is owned by
 * the route table from here on, including on every failure path. */
static cwist_error_t add_route_ex(cwist_app *app, const char *path, cwist_http_method_t method,
                                  cwist_handler_ex_func handler, void *user_ctx,
                                  cwist_handler_ctx_destroy_func destroy) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !app->router || !handler) {
        if (destroy) destroy(user_ctx);
        err.error.err_i16 = -1;
        return err;
    }
    const cwist_route_target target = {
        .handler_ex = handler, .user_ctx = user_ctx, .ctx_destroy = destroy};
    /* On failure the table has already released the context. */
    bool ok =
        cwist_route_table_insert(app->router, path, NULL, method, &target, CWIST_ENDPOINT_DEFAULT);
    err.error.err_i16 = ok ? 0 : -1;
    return err;
}

cwist_error_t cwist_app_get_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                               void *user_ctx, cwist_handler_ctx_destroy_func destroy) {
    return add_route_ex(app, path, CWIST_HTTP_GET, handler, user_ctx, destroy);
}

cwist_error_t cwist_app_post_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                                void *user_ctx, cwist_handler_ctx_destroy_func destroy) {
    return add_route_ex(app, path, CWIST_HTTP_POST, handler, user_ctx, destroy);
}

cwist_error_t cwist_app_put_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                               void *user_ctx, cwist_handler_ctx_destroy_func destroy) {
    return add_route_ex(app, path, CWIST_HTTP_PUT, handler, user_ctx, destroy);
}

cwist_error_t cwist_app_delete_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                                  void *user_ctx, cwist_handler_ctx_destroy_func destroy) {
    return add_route_ex(app, path, CWIST_HTTP_DELETE, handler, user_ctx, destroy);
}

cwist_error_t cwist_app_patch_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                                 void *user_ctx, cwist_handler_ctx_destroy_func destroy) {
    return add_route_ex(app, path, CWIST_HTTP_PATCH, handler, user_ctx, destroy);
}

static void add_route(cwist_app *app, const char *path, cwist_http_method_t method,
                      cwist_handler_func handler, cwist_endpoint_opt_t opts) {
    add_route_named(app, path, NULL, method, handler, opts);
}

/**
 * @brief Register a GET handler with default endpoint options.
 * @param app Application being configured.
 * @param path Exact route path.
 * @param handler HTTP handler invoked for matching requests.
 */
void cwist_app_get(cwist_app *app, const char *path, cwist_handler_func handler) {
    add_route(app, path, CWIST_HTTP_GET, handler, CWIST_ENDPOINT_DEFAULT);
}


void cwist_app_get_named(cwist_app *app, const char *path, const char *name,
                         cwist_handler_func handler) {
    add_route_named(app, path, name, CWIST_HTTP_GET, handler, CWIST_ENDPOINT_DEFAULT);
}

/**
 * @brief Register a POST handler with default endpoint options.
 * @param app Application being configured.
 * @param path Exact route path.
 * @param handler HTTP handler invoked for matching requests.
 */
void cwist_app_post(cwist_app *app, const char *path, cwist_handler_func handler) {
    add_route(app, path, CWIST_HTTP_POST, handler, CWIST_ENDPOINT_DEFAULT);
}

bool cwist_app_post_checked(cwist_app *app, const char *path, cwist_handler_func handler) {
    if (!app || !app->router || !path) return false;
    const cwist_route_target target = {.handler = handler};
    return cwist_route_table_insert(app->router, path, NULL, CWIST_HTTP_POST, &target,
                                    CWIST_ENDPOINT_DEFAULT);
}

void cwist_app_put(cwist_app *app, const char *path, cwist_handler_func handler) {
    add_route(app, path, CWIST_HTTP_PUT, handler, CWIST_ENDPOINT_DEFAULT);
}

void cwist_app_delete(cwist_app *app, const char *path, cwist_handler_func handler) {
    add_route(app, path, CWIST_HTTP_DELETE, handler, CWIST_ENDPOINT_DEFAULT);
}

void cwist_app_patch(cwist_app *app, const char *path, cwist_handler_func handler) {
    add_route(app, path, CWIST_HTTP_PATCH, handler, CWIST_ENDPOINT_DEFAULT);
}

void cwist_app_post_named(cwist_app *app, const char *path, const char *name,
                          cwist_handler_func handler) {
    add_route_named(app, path, name, CWIST_HTTP_POST, handler, CWIST_ENDPOINT_DEFAULT);
}

void cwist_app_put_named(cwist_app *app, const char *path, const char *name,
                         cwist_handler_func handler) {
    add_route_named(app, path, name, CWIST_HTTP_PUT, handler, CWIST_ENDPOINT_DEFAULT);
}

void cwist_app_delete_named(cwist_app *app, const char *path, const char *name,
                            cwist_handler_func handler) {
    add_route_named(app, path, name, CWIST_HTTP_DELETE, handler, CWIST_ENDPOINT_DEFAULT);
}

void cwist_app_patch_named(cwist_app *app, const char *path, const char *name,
                           cwist_handler_func handler) {
    add_route_named(app, path, name, CWIST_HTTP_PATCH, handler, CWIST_ENDPOINT_DEFAULT);
}

/**
 * @brief Register a WebSocket upgrade endpoint with default options.
 * @param app Application being configured.
 * @param path Exact GET route that should upgrade to WebSocket.
 * @param handler WebSocket handler invoked after a successful upgrade.
 */
void cwist_app_ws(cwist_app *app, const char *path, cwist_ws_handler_func handler) {
#ifdef CWIST_WS
    if (!app || !app->router || !path) return;
    const cwist_route_target target = {.ws_handler = handler};
    cwist_route_table_insert(app->router, path, NULL, CWIST_HTTP_GET, &target,
                             CWIST_ENDPOINT_DEFAULT);
#else
    /* WebSocket compiled out (CWIST_WS=0): registration is a no-op. */
    (void)app;
    (void)path;
    (void)handler;
#endif
}

/**
 * @brief Register a callback-shaped non-blocking WebSocket endpoint (C1M mode).
 * @param app Application being configured.
 * @param path Exact GET route that should upgrade to WebSocket.
 * @param on_message Callback invoked per complete message on the reactor path.
 * @param user_data Opaque pointer forwarded to the callback.
 */
void cwist_app_ws_async(cwist_app *app, const char *path, cwist_ws_on_message_t on_message,
                        void *user_data) {
    (void)cwist_app_internal_ws_async(app, path, on_message, NULL, NULL, user_data, 0);
}

#ifdef CWIST_WS
/* Register an async WebSocket route. Takes ownership of @p user_data when
 * @p destroy is set: on failure the destructor has run. */
static bool app_ws_async_insert(cwist_app *app, const char *path, cwist_ws_on_message_t on_message,
                                cwist_ws_on_open_t on_open, cwist_ws_on_close_t on_close,
                                void *user_data, cwist_handler_ctx_destroy_func destroy,
                                size_t max_message_bytes, const char *subprotocol) {
    if (!app || !app->router || !path || !on_message) {
        if (destroy) destroy(user_data);
        return false;
    }
    const cwist_route_target target = {.user_ctx = user_data,
                                       .ctx_destroy = destroy,
                                       .ws_async_on_message = on_message,
                                       .ws_async_on_open = on_open,
                                       .ws_async_on_close = on_close,
                                       .ws_async_max_message_bytes = max_message_bytes,
                                       .ws_async_subprotocol = subprotocol};
    /* On failure the table has already released the context. */
    return cwist_route_table_insert(app->router, path, NULL, CWIST_HTTP_GET, &target,
                                    CWIST_ENDPOINT_DEFAULT);
}

/* The WebSocket layer reports a failure right after on_open through
 * on_close only when an on_open was given. A route with just on_close gets
 * this one, so its on_close still runs for every connection that opened. */
static void app_ws_async_open_noop(cwist_websocket_async *ws, void *user_data) {
    (void)ws;
    (void)user_data;
}
#endif

bool cwist_app_internal_ws_async(cwist_app *app, const char *path, cwist_ws_on_message_t on_message,
                                 cwist_ws_on_open_t on_open, cwist_ws_on_close_t on_close,
                                 void *user_data, size_t max_message_bytes) {
#ifdef CWIST_WS
    return app_ws_async_insert(app, path, on_message, on_open, on_close, user_data, NULL,
                               max_message_bytes, NULL);
#else
    (void)app;
    (void)path;
    (void)on_message;
    (void)on_open;
    (void)on_close;
    (void)user_data;
    (void)max_message_bytes;
    return false;
#endif
}

bool cwist_app_internal_ws_async_proto(cwist_app *app, const char *path,
                                       cwist_ws_on_message_t on_message,
                                       cwist_ws_on_open_t on_open, cwist_ws_on_close_t on_close,
                                       void *user_data, cwist_handler_ctx_destroy_func destroy,
                                       const char *subprotocol) {
#ifdef CWIST_WS
    return app_ws_async_insert(app, path, on_message, on_open, on_close, user_data, destroy, 0,
                               subprotocol);
#else
    (void)app;
    (void)path;
    (void)on_message;
    (void)on_open;
    (void)on_close;
    (void)subprotocol;
    if (destroy) destroy(user_data);
    return false;
#endif
}

cwist_error_t cwist_app_ws_async_ex(cwist_app *app, const char *path, cwist_ws_on_open_t on_open,
                                    cwist_ws_on_message_t on_message,
                                    cwist_ws_on_close_t on_close, void *user_data,
                                    cwist_handler_ctx_destroy_func destroy) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
#ifdef CWIST_WS
    if (!on_open && on_close) on_open = app_ws_async_open_noop;
    if (app_ws_async_insert(app, path, on_message, on_open, on_close, user_data, destroy, 0,
                            NULL))
        err.error.err_i16 = 0;
#else
    /* WebSocket compiled out (CWIST_WS=0): nothing can be registered. */
    (void)app;
    (void)path;
    (void)on_open;
    (void)on_message;
    (void)on_close;
    if (destroy) destroy(user_data);
#endif
    return err;
}

/* Forwards to the inline helper so the two can never disagree. */
bool cwist_endpoint_has_extern(cwist_endpoint_opt_t opts, cwist_endpoint_opt_t flag) {
    return cwist_endpoint_has(opts, flag);
}

/**
 * @brief Register a GET handler with explicit endpoint options.
 * @param app Application being configured.
 * @param path Exact route path.
 * @param handler HTTP handler invoked for matching requests.
 * @param opts Endpoint flags controlling cache and transport behavior.
 */
void cwist_app_get_opt(cwist_app *app, const char *path, cwist_handler_func handler,
                       cwist_endpoint_opt_t opts) {
    add_route(app, path, CWIST_HTTP_GET, handler, opts);
}

/**
 * @brief Register a POST handler with explicit endpoint options.
 * @param app Application being configured.
 * @param path Exact route path.
 * @param handler HTTP handler invoked for matching requests.
 * @param opts Endpoint flags controlling cache and transport behavior.
 */
void cwist_app_post_opt(cwist_app *app, const char *path, cwist_handler_func handler,
                        cwist_endpoint_opt_t opts) {
    add_route(app, path, CWIST_HTTP_POST, handler, opts);
}

void cwist_app_put_opt(cwist_app *app, const char *path, cwist_handler_func handler,
                       cwist_endpoint_opt_t opts) {
    add_route(app, path, CWIST_HTTP_PUT, handler, opts);
}

void cwist_app_delete_opt(cwist_app *app, const char *path, cwist_handler_func handler,
                          cwist_endpoint_opt_t opts) {
    add_route(app, path, CWIST_HTTP_DELETE, handler, opts);
}

void cwist_app_patch_opt(cwist_app *app, const char *path, cwist_handler_func handler,
                         cwist_endpoint_opt_t opts) {
    add_route(app, path, CWIST_HTTP_PATCH, handler, opts);
}

/**
 * @brief Register a WebSocket route with explicit endpoint options.
 * @param app Application being configured.
 * @param path Exact GET route that should upgrade to WebSocket.
 * @param handler WebSocket handler invoked after a successful upgrade.
 * @param opts Endpoint flags associated with the route.
 */
cwist_error_t cwist_app_ws_opt_ex(cwist_app *app, const char *path,
                                  cwist_ws_handler_ex_func handler, cwist_endpoint_opt_t opts,
                                  void *user_ctx, cwist_handler_ctx_destroy_func destroy) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
#ifdef CWIST_WS
    if (!app || !app->router || !path || !handler) {
        if (destroy) destroy(user_ctx);
        return err;
    }
    const cwist_route_target target = {
        .ws_handler_ex = handler, .user_ctx = user_ctx, .ctx_destroy = destroy};
    /* On failure the table has already released the context. */
    if (cwist_route_table_insert(app->router, path, NULL, CWIST_HTTP_GET, &target,
                                 opts ? opts : CWIST_ENDPOINT_DEFAULT))
        err.error.err_i16 = 0;
#else
    /* WebSocket compiled out (CWIST_WS=0): nothing can be registered. */
    (void)app;
    (void)path;
    (void)handler;
    (void)opts;
    if (destroy) destroy(user_ctx);
#endif
    return err;
}

cwist_error_t cwist_app_ws_ex(cwist_app *app, const char *path, cwist_ws_handler_ex_func handler,
                              void *user_ctx, cwist_handler_ctx_destroy_func destroy) {
    return cwist_app_ws_opt_ex(app, path, handler, CWIST_ENDPOINT_DEFAULT, user_ctx, destroy);
}

cwist_error_t cwist_app_route_ex(cwist_app *app, cwist_http_method_t method, const char *path,
                                 const char *name, cwist_endpoint_opt_t opts,
                                 cwist_handler_ex_func handler, void *user_ctx,
                                 cwist_handler_ctx_destroy_func destroy) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    if (!app || !app->router || !path || !handler || (int)method < 0 ||
        method >= CWIST_HTTP_UNKNOWN) {
        if (destroy) destroy(user_ctx);
        return err;
    }
    const cwist_route_target target = {
        .handler_ex = handler, .user_ctx = user_ctx, .ctx_destroy = destroy};
    if (cwist_route_table_insert(app->router, path, name, method, &target,
                                 opts ? opts : CWIST_ENDPOINT_DEFAULT))
        err.error.err_i16 = 0;
    return err;
}

void cwist_app_ws_opt(cwist_app *app, const char *path, cwist_ws_handler_func handler,
                      cwist_endpoint_opt_t opts) {
#ifdef CWIST_WS
    if (!app || !app->router || !path) return;
    if (opts == 0) {
        opts = CWIST_ENDPOINT_DEFAULT;
    }
    const cwist_route_target target = {.ws_handler = handler};
    cwist_route_table_insert(app->router, path, NULL, CWIST_HTTP_GET, &target, opts);
#else
    /* WebSocket compiled out (CWIST_WS=0): registration is a no-op. */
    (void)app;
    (void)path;
    (void)handler;
    (void)opts;
#endif
}

#ifdef CWIST_WS
/* The WebSocket route registered for exactly @p path, exact or `:param`. */
static cwist_route_entry *app_find_ws_route(cwist_app *app, const char *path) {
    if (!app || !app->router || !path) return NULL;
    cwist_route_entry *e = cwist_app_priv_route_table_lookup(app->router, CWIST_HTTP_GET, path);
    if (e && strcmp(e->path, path) != 0) e = NULL;
    if (!e) {
        for (cwist_route_entry *p = app->router->param_routes; p; p = p->next) {
            if (p->method == CWIST_HTTP_GET && strcmp(p->path, path) == 0) {
                e = p;
                break;
            }
        }
    }
    if (!e || (!e->ws_handler && !e->ws_handler_ex && !e->ws_async_on_message)) return NULL;
    return e;
}

/* The route's own policy, created on first use. */
static cwist_ws_route_policy *app_ws_route_policy(cwist_route_entry *e) {
    if (e->ws_policy && e->ws_policy_owned) return e->ws_policy;
    cwist_ws_route_policy *p = (cwist_ws_route_policy *)cwist_alloc(sizeof(*p));
    if (!p) return NULL;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(p);
    memset(p, 0, sizeof(*p));
    const cwist_ws_route_policy *shared = e->ws_policy;
    if (shared) {
        p->no_deflate = shared->no_deflate;
        if (shared->has_origins) {
            p->origins = (char **)cwist_alloc_array(
                shared->origin_count ? shared->origin_count : 1, sizeof(char *));
            if (!p->origins) {
                cwist_free(p);
                return NULL;
            }
            if (cwist_full_gc_enabled()) cwist_gc_scope_disown(p->origins);
            p->has_origins = true;
            for (size_t i = 0; i < shared->origin_count; i++) {
                p->origins[i] = cwist_strdup(shared->origins[i]);
                if (!p->origins[i]) {
                    cwist_ws_route_policy_clear_origins(p);
                    cwist_free(p);
                    return NULL;
                }
                if (cwist_full_gc_enabled()) cwist_gc_scope_disown(p->origins[i]);
                p->origin_count = i + 1;
            }
        }
    }
    e->ws_policy = p;
    e->ws_policy_owned = true;
    return p;
}
#endif /* CWIST_WS */

bool cwist_app_ws_allow_origins(cwist_app *app, const char *path, const char *const *origins,
                                size_t count) {
#ifdef CWIST_WS
    if (count > 0 && !origins) return false;
    for (size_t i = 0; i < count; i++)
        if (!origins[i]) return false;
    cwist_route_entry *e = app_find_ws_route(app, path);
    if (!e) return false;
    char **copy = NULL;
    if (origins) {
        copy = (char **)cwist_alloc_array(count ? count : 1, sizeof(char *));
        if (!copy) return false;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);
        for (size_t i = 0; i < count; i++) {
            copy[i] = cwist_strdup(origins[i]);
            if (!copy[i]) {
                for (size_t j = 0; j < i; j++) cwist_free(copy[j]);
                cwist_free(copy);
                return false;
            }
            if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy[i]);
        }
    }
    cwist_ws_route_policy *p = app_ws_route_policy(e);
    if (!p) {
        for (size_t i = 0; i < count; i++) cwist_free(copy[i]);
        cwist_free(copy);
        return false;
    }
    cwist_ws_route_policy_clear_origins(p);
    if (origins) {
        p->origins = copy;
        p->origin_count = count;
        p->has_origins = true;
    }
    return true;
#else
    (void)app;
    (void)path;
    (void)origins;
    (void)count;
    return false;
#endif
}

bool cwist_app_ws_set_deflate(cwist_app *app, const char *path, bool enabled) {
#ifdef CWIST_WS
    cwist_route_entry *e = app_find_ws_route(app, path);
    if (!e) return false;
    cwist_ws_route_policy *p = app_ws_route_policy(e);
    if (!p) return false;
    p->no_deflate = !enabled;
    return true;
#else
    (void)app;
    (void)path;
    (void)enabled;
    return false;
#endif
}

static bool match_path(const char *pattern, const char *actual, cwist_query_map *params) {
    if (params) {
        cwist_query_map_clear(params);
    }

    const char *p = pattern;
    const char *a = actual;
    for (;;) {
        while (*p == '/') p++;
        while (*a == '/') a++;
        if (*p == '\0' || *a == '\0') return *p == '\0' && *a == '\0';

        const char *p_slash = strchr(p, '/');
        const size_t p_len = p_slash ? (size_t)(p_slash - p) : strlen(p);
        const char *a_slash = strchr(a, '/');
        const size_t a_len = a_slash ? (size_t)(a_slash - a) : strlen(a);

        if (p[0] == ':') {
            char *val = NULL;
            if (cwist_http_path_segment_decode(a, a_len, params ? &val : NULL) != 0) return false;
            if (params) {
                char key[256];
                const size_t klen = (p_len - 1 < 255) ? p_len - 1 : 255;
                memcpy(key, p + 1, klen);
                key[klen] = '\0';
                cwist_query_map_set(params, key, val);
                cwist_free(val);
            }
        } else if (p_len != a_len || memcmp(p, a, p_len) != 0) {
            return false;
        }

        p += p_len;
        a += a_len;
    }
}

static cwist_route_entry *cwist_route_table_find_by_name(cwist_route_table *table,
                                                         const char *name) {
    if (!table || !name) return NULL;
    for (size_t i = 0; i < table->bucket_count; i++) {
        cwist_route_entry *curr = table->buckets[i];
        while (curr) {
            if (curr->name && strcmp(curr->name, name) == 0) return curr;
            curr = curr->next;
        }
    }
    cwist_route_entry *curr = table->param_routes;
    while (curr) {
        if (curr->name && strcmp(curr->name, name) == 0) return curr;
        curr = curr->next;
    }
    return NULL;
}

/** Append @p value percent-encoded as one path segment (RFC 3986 unreserved
 * characters pass through, every other byte becomes %XX). */
static bool url_for_append_encoded(cwist_sstring *out, const char *value) {
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *v = (const unsigned char *)value; *v; v++) {
        char buf[3];
        size_t n = 1;
        if (isalnum(*v) || *v == '-' || *v == '.' || *v == '_' || *v == '~') {
            buf[0] = (char)*v;
        } else {
            buf[0] = '%';
            buf[1] = hex[*v >> 4];
            buf[2] = hex[*v & 0x0f];
            n = 3;
        }
        cwist_error_t err = cwist_sstring_append_len(out, buf, n);
        bool ok = cwist_error_is_ok(&err);
        cwist_error_dispose(&err);
        if (!ok) return false;
    }
    return true;
}

char *cwist_url_for(cwist_app *app, const char *name, cwist_query_map *params) {
    if (!app || !app->router || !name) return NULL;
    cwist_route_entry *entry = cwist_route_table_find_by_name(app->router, name);
    if (!entry) return NULL;
    const char *path = entry->path;
    if (!params || !entry->has_params) {
        return cwist_strdup(path);
    }
    /* Copy the pattern verbatim (leading and trailing '/' included) and
     * replace each ":name" segment with its percent-encoded value, so a
     * value can never add path segments, a query, or a fragment. */
    cwist_sstring *result = cwist_sstring_create();
    if (!result) return NULL;
    bool ok = true;
    const char *p = path;
    while (*p && ok) {
        const char *seg_end = strchr(p, '/');
        size_t seg_len = seg_end ? (size_t)(seg_end - p) : strlen(p);
        const char *val = NULL;
        if (seg_len > 1 && p[0] == ':') {
            char name[256];
            if (seg_len - 1 < sizeof(name)) {
                memcpy(name, p + 1, seg_len - 1);
                name[seg_len - 1] = '\0';
                val = cwist_query_map_get(params, name);
            }
        }
        if (val) {
            ok = url_for_append_encoded(result, val);
        } else {
            cwist_error_t err = cwist_sstring_append_len(result, p, seg_len);
            ok = cwist_error_is_ok(&err);
            cwist_error_dispose(&err);
        }
        p += seg_len;
        if (*p == '/' && ok) {
            cwist_error_t err = cwist_sstring_append_len(result, "/", 1);
            ok = cwist_error_is_ok(&err);
            cwist_error_dispose(&err);
            p++;
        }
    }
    char *out = ok && result->data ? cwist_strdup(result->data) : NULL;
    cwist_sstring_destroy(result);
    return out;
}


#if defined(CWIST_WS) && defined(CWIST_PLATFORM_HOSTED)
#define CWIST_WS_BLOCKING_MAX_THREADS_DEFAULT 256u
#define CWIST_WS_BLOCKING_MAX_THREADS_LIMIT 4096u

typedef struct app_ws_blocking {
    cwist_app *app;
    cwist_websocket *ws;
    cwist_ws_handler_func handler;
    cwist_ws_handler_ex_func handler_ex;
    void *user_ctx;
    cwist_https_connection *tls; /* wss: the TLS connection, owned here */
    pthread_t tid;
    _Atomic int fd;              /* live socket fd while handler runs, -1 once closing */
    pthread_mutex_t fd_mu;       /* synchronizes shutdown(fd) with close(fd) */
    _Atomic bool done;           /* true once thread is about to exit */
    struct app_ws_blocking *next;
} app_ws_blocking_t;

static pthread_mutex_t g_ws_blocking_mu = PTHREAD_MUTEX_INITIALIZER;
static app_ws_blocking_t *g_ws_blocking_list = NULL;
static size_t g_ws_blocking_count = 0;

static size_t app_ws_blocking_max_threads(void) {
    const char *env = getenv("CWIST_WS_BLOCKING_MAX_THREADS");
    if (env && env[0]) {
        char *end = NULL;
        long parsed = strtol(env, &end, 10);
        if (end && *end == '\0' && parsed >= 1) {
            if ((unsigned long)parsed > CWIST_WS_BLOCKING_MAX_THREADS_LIMIT)
                return CWIST_WS_BLOCKING_MAX_THREADS_LIMIT;
            return (size_t)parsed;
        }
    }
    return CWIST_WS_BLOCKING_MAX_THREADS_DEFAULT;
}

static void app_ws_blocking_close(cwist_websocket *ws, cwist_https_connection *tls, int fd) {
    if (ws) cwist_websocket_destroy(ws);
    if (tls)
        cwist_https_close_connection(tls); /* also closes fd */
    else
        cwist_ws_internal_close_fd(fd);
}

void cwist_app_priv_ws_blocking_reap(cwist_app *app, bool shutdown_all) {
    pthread_mutex_lock(&g_ws_blocking_mu);
    if (shutdown_all) {
        for (app_ws_blocking_t *h = g_ws_blocking_list; h; h = h->next) {
            if (app && h->app != app) continue;
            if (!atomic_load_explicit(&h->done, memory_order_acquire)) {
                pthread_mutex_lock(&h->fd_mu);
                int fd = atomic_load_explicit(&h->fd, memory_order_acquire);
                if (fd >= 0) shutdown(fd, SHUT_RDWR);
                pthread_mutex_unlock(&h->fd_mu);
            }
        }
    }
    app_ws_blocking_t **pp = &g_ws_blocking_list;
    while (*pp) {
        app_ws_blocking_t *h = *pp;
        bool done = atomic_load_explicit(&h->done, memory_order_acquire);
        bool match = !app || h->app == app;
        if (!done && (!shutdown_all || !match)) {
            pp = &h->next;
            continue;
        }
        *pp = h->next;
        if (g_ws_blocking_count > 0) g_ws_blocking_count--;
        if (!done) {
            pthread_mutex_lock(&h->fd_mu);
            int fd = atomic_load_explicit(&h->fd, memory_order_acquire);
            if (fd >= 0) shutdown(fd, SHUT_RDWR);
            pthread_mutex_unlock(&h->fd_mu);
        }
        pthread_mutex_unlock(&g_ws_blocking_mu);
        pthread_join(h->tid, NULL);
        pthread_mutex_destroy(&h->fd_mu);
        cwist_free(h);
        pthread_mutex_lock(&g_ws_blocking_mu);
        pp = &g_ws_blocking_list;
    }
    pthread_mutex_unlock(&g_ws_blocking_mu);
}

static void *app_ws_blocking_main(void *arg) {
    app_ws_blocking_t *h = (app_ws_blocking_t *)arg;
    int fd = h->ws->fd;
    if (atomic_load(&g_cwist_running)) {
        if (h->handler_ex)
            h->handler_ex(h->user_ctx, h->ws);
        else
            h->handler(h->ws);
    }
    pthread_mutex_lock(&h->fd_mu);
    atomic_store_explicit(&h->fd, -1, memory_order_release);
    pthread_mutex_unlock(&h->fd_mu);
    app_ws_blocking_close(h->ws, h->tls, fd);
    h->ws = NULL;
    h->tls = NULL;
    atomic_store_explicit(&h->done, true, memory_order_release);
    return NULL;
}

/**
 * @brief Upgrade a C1M connection for a blocking cwist_app_ws() handler and
 * run the handler on a dedicated, tracked thread.
 *
 * The thread owns the fd from here on: req->ws_async_handoff tells the HTTP
 * layer to release the connection shell without closing or re-arming it.
 * Bytes already read past the upgrade request are a protocol error, because
 * the client must wait for the 101 before sending frames (RFC 6455
 * section 4.1); such a request gets 400 and no upgrade.
 */
static void app_ws_blocking_handoff(cwist_http_request *req, cwist_http_response *res,
                                    const cwist_route_entry *route,
                                    const cwist_ws_upgrade_policy *policy) {
    cwist_http_async_conn_t *aconn = (cwist_http_async_conn_t *)req->async_conn;
    if (aconn->len > 0) {
        /* The validation call parked a deflate decision for this fd (#1507). */
        cwist_ws_internal_forget_upgrade(req->client_fd);
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->body, "WebSocket Upgrade Failed");
        res->keep_alive = false;
        return;
    }

    cwist_app_priv_ws_blocking_reap(NULL, false);
    size_t max_threads = app_ws_blocking_max_threads();
    pthread_mutex_lock(&g_ws_blocking_mu);
    if (!atomic_load(&g_cwist_running) || g_ws_blocking_count >= max_threads) {
        pthread_mutex_unlock(&g_ws_blocking_mu);
        cwist_ws_internal_forget_upgrade(req->client_fd);
        res->status_code = CWIST_HTTP_SERVICE_UNAVAILABLE;
        cwist_sstring_assign(res->body, "Service Unavailable");
        res->keep_alive = false;
        return;
    }
    g_ws_blocking_count++;
    pthread_mutex_unlock(&g_ws_blocking_mu);

    if (aconn->olen > 0 && cwist_http_coalesce_flush_blocking(req->client_fd, aconn) != 0) {
        pthread_mutex_lock(&g_ws_blocking_mu);
        if (g_ws_blocking_count > 0) g_ws_blocking_count--;
        pthread_mutex_unlock(&g_ws_blocking_mu);
        cwist_ws_internal_forget_upgrade(req->client_fd);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        res->keep_alive = false;
        return;
    }
    app_ws_blocking_t *h = cwist_alloc(sizeof(*h));
    if (!h) {
        pthread_mutex_lock(&g_ws_blocking_mu);
        if (g_ws_blocking_count > 0) g_ws_blocking_count--;
        pthread_mutex_unlock(&g_ws_blocking_mu);
        cwist_ws_internal_forget_upgrade(req->client_fd);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        res->keep_alive = false;
        return;
    }
    int fd = req->client_fd;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    /* On TLS (wss) the thread also takes the HTTPS connection. */
    cwist_https_connection *tls = (cwist_https_connection *)aconn->https_conn;
    aconn->https_conn = NULL;
    req->https_conn = NULL;
    cwist_websocket *ws =
        tls ? cwist_ws_internal_upgrade_tls(req, tls, policy) : cwist_ws_internal_upgrade(req, fd, policy);
    /* From here the HTTP layer must not touch the fd: either the 101 went
     * out and the thread owns it, or the upgrade failed and it is closed. */
    req->async_conn = NULL;
    req->ws_async_handoff = true;
    req->upgraded = true;
    if (!ws) {
        pthread_mutex_lock(&g_ws_blocking_mu);
        if (g_ws_blocking_count > 0) g_ws_blocking_count--;
        pthread_mutex_unlock(&g_ws_blocking_mu);
        cwist_free(h);
        app_ws_blocking_close(NULL, tls, fd);
        return;
    }
    h->app = req->app;
    h->ws = ws;
    h->handler = route->ws_handler;
    h->handler_ex = route->ws_handler_ex;
    h->user_ctx = route->user_ctx;
    h->tls = tls;
    atomic_init(&h->fd, fd);
    pthread_mutex_init(&h->fd_mu, NULL);
    atomic_init(&h->done, false);
    h->next = NULL;
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(h);
        cwist_gc_scope_disown(ws);
    }

    pthread_mutex_lock(&g_ws_blocking_mu);
    int rc = pthread_create(&h->tid, NULL, app_ws_blocking_main, h);
    if (rc != 0) {
        if (g_ws_blocking_count > 0) g_ws_blocking_count--;
        pthread_mutex_unlock(&g_ws_blocking_mu);
        /* No thread: close with 1011 (internal error) rather than block the
         * reactor in the handler. */
        static const uint8_t code[2] = {0x03, 0xF3};
        cwist_websocket_send(ws, CWIST_WS_FRAME_CLOSE, code, sizeof(code));
        app_ws_blocking_close(ws, tls, fd);
        pthread_mutex_destroy(&h->fd_mu);
        cwist_free(h);
        return;
    }
    h->next = g_ws_blocking_list;
    g_ws_blocking_list = h;
    if (!atomic_load(&g_cwist_running)) {
        pthread_mutex_lock(&h->fd_mu);
        int cur_fd = atomic_load_explicit(&h->fd, memory_order_acquire);
        if (cur_fd >= 0) shutdown(cur_fd, SHUT_RDWR);
        pthread_mutex_unlock(&h->fd_mu);
    }
    pthread_mutex_unlock(&g_ws_blocking_mu);
}
#endif

void cwist_app_priv_internal_route_handler(cwist_app *app, cwist_http_request *req,
                                   cwist_http_response *res);

void cwist_app_dispatch(cwist_app *app, cwist_http_request *req, cwist_http_response *res) {
    if (!app || !req || !res) return;
    req->app = app;
    req->db = app->db;
    cwist_app_priv_internal_route_handler(app, req, res);
}

int cwist_app_dispatch_memory(cwist_app *app, const char *req_buf, size_t req_len, char **res_buf,
                              size_t *res_len) {
    if (!app || !req_buf || !res_buf || !res_len) return -1;
    *res_buf = NULL;
    *res_len = 0;

    cwist_http_request *req = cwist_http_parse_request_len(req_buf, req_len);
    if (!req) return -1;

    cwist_http_response *res = cwist_http_response_create();
    if (!res) {
        cwist_http_request_destroy(req);
        return -1;
    }
    cwist_app_dispatch(app, req, res);
    cwist_http_request_destroy(req);

    /* Producer streams finalize at dispatch return when the handler did not
     * end them explicitly (terminator only; no sink is attached here). */
    if (res->stream_mode && !res->stream_ended) cwist_http_response_stream_end(res);

    /* One-shot buffer exchange: Connection: close semantics. */
    res->keep_alive = false;
    int rc = cwist_http_response_serialize(res, res_buf, res_len);
    cwist_http_response_destroy(res);
    return rc;
}

/* --- WASM boundary streaming (issue #93 Phase 3) -------------------------- */

/* Cap on the body bytes preallocated from the declared Content-Length.
 * Feeds beyond this grow the buffer on demand so a bogus huge declaration
 * cannot force a huge allocation at begin() time. */
#define CWIST_STREAM_REQ_EAGER_MAX ((size_t)1 << 20)

struct cwist_stream_req {
    /* Head and body share one contiguous buffer: the head sits at
     * [0, head_len) and fed body bytes are appended after it, so each
     * chunk is copied exactly once into its final wire position. */
    char *wire;
    size_t head_len;
    size_t content_length; /* parsed from Content-Length; 0 when absent */
    size_t body_len;
    size_t wire_cap;
    bool complete; /* set by a successful cwist_stream_req_end() */
};

/* Scan the head block for Content-Length with the main HTTP/1 parser's rules
 * (RFC 9112 section 6.3): the value is digits only after trimming OWS, every
 * copy must carry the same value, and Transfer-Encoding is refused because
 * this API frames bodies by Content-Length alone; accepting both is the
 * classic request smuggling setup.
 * Returns the declared length, 0 when absent, -1 on malformed or ambiguous
 * framing. */
static long cwist_stream_parse_content_length(const char *head, size_t head_len) {
    const char *p = head;
    const char *end = head + head_len;
    bool first_line = true;
    bool seen = false;
    long value = 0;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *line_end = eol ? eol : end;
        const char *le = line_end;
        if (le > p && le[-1] == '\r') le--;
        if (first_line) {
            first_line = false;
        } else if (le > p) {
            const char *colon = memchr(p, ':', (size_t)(le - p));
            if (colon) {
                size_t name_len = (size_t)(colon - p);
                const char *v = colon + 1;
                const char *ve = le;
                while (v < ve && (*v == ' ' || *v == '\t')) v++;
                while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
                if (name_len == 17 && strncasecmp(p, "transfer-encoding", 17) == 0) return -1;
                if (name_len == 14 && strncasecmp(p, "content-length", 14) == 0) {
                    if (v == ve) return -1;
                    long n = 0;
                    for (const char *d = v; d < ve; d++) {
                        if (*d < '0' || *d > '9') return -1;
                        if (n > (LONG_MAX - 9) / 10) return -1;
                        n = n * 10 + (*d - '0');
                    }
                    if (seen && n != value) return -1;
                    seen = true;
                    value = n;
                }
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    return value;
}

cwist_stream_req_t *cwist_stream_req_begin(const char *head, size_t head_len) {
    if (!head || head_len == 0) return NULL;
    cwist_stream_req_t *r = cwist_alloc(sizeof(*r));
    if (!r) return NULL;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(r);
    long cl = cwist_stream_parse_content_length(head, head_len);
    if (cl < 0) {
        cwist_free(r);
        return NULL;
    }
    r->head_len = head_len;
    r->content_length = (size_t)cl;
    r->body_len = 0;
    /* Eagerly reserve the declared body when it is modest; larger bodies
     * grow on feed so a bogus Content-Length cannot force a big allocation. */
    size_t eager = (size_t)cl < CWIST_STREAM_REQ_EAGER_MAX ? (size_t)cl : 0;
    r->wire_cap = head_len + eager;
    r->wire = cwist_alloc(r->wire_cap);
    if (!r->wire) {
        cwist_free(r);
        return NULL;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(r->wire);
    memcpy(r->wire, head, head_len);
    r->complete = false;
    return r;
}

int cwist_stream_req_feed(cwist_stream_req_t *r, const char *chunk, size_t len) {
    if (!r || (!chunk && len > 0)) return -1;
    if (len > r->content_length - r->body_len) return -1; /* overflow of declared length */
    if (len == 0) return 0;
    size_t used = r->head_len + r->body_len;
    if (len > r->wire_cap - used) {
        if (len > SIZE_MAX - used) return -1;
        size_t need = used + len;
        size_t ncap = r->wire_cap ? r->wire_cap : 4096;
        while (ncap < need) {
            if (ncap > SIZE_MAX / 2) {
                ncap = need;
                break;
            }
            ncap *= 2;
        }
        char *nb = cwist_alloc(ncap);
        if (!nb) return -1;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
        memcpy(nb, r->wire, used);
        cwist_free(r->wire);
        r->wire = nb;
        r->wire_cap = ncap;
    }
    memcpy(r->wire + used, chunk, len);
    r->body_len += len;
    return 0;
}

int cwist_stream_req_end(cwist_stream_req_t *r) {
    if (!r) return -1;
    if (r->body_len != r->content_length) return -1;
    r->complete = true;
    return 0;
}

void cwist_stream_req_destroy(cwist_stream_req_t *r) {
    if (!r) return;
    cwist_free(r->wire);
    cwist_free(r);
}

int cwist_stream_req_dispatch(cwist_stream_req_t *r, cwist_app *app, cwist_stream_write_fn write_fn,
                              void *write_ctx) {
    if (!r) return -1;
    int rc;
    if (!app || !write_fn || !r->complete) {
        rc = -1;
    } else {
        rc =
            cwist_app_dispatch_stream(app, r->wire, r->head_len + r->body_len, write_fn, write_ctx);
    }
    cwist_stream_req_destroy(r);
    return rc;
}

int cwist_app_dispatch_stream(cwist_app *app, const char *req_buf, size_t req_len,
                              cwist_stream_write_fn write_fn, void *write_ctx) {
    if (!app || !req_buf || !write_fn) return -1;

    cwist_http_request *req = cwist_http_parse_request_len(req_buf, req_len);
    if (!req) return -1;

    cwist_http_response *res = cwist_http_response_create();
    if (!res) {
        cwist_http_request_destroy(req);
        return -1;
    }
    /* Attach the sink before dispatch: producer writes stream head-first
     * and chunk-by-chunk while the handler is still running. */
    res->stream_sink = write_fn;
    res->stream_sink_ctx = write_ctx;
    cwist_app_dispatch(app, req, res);
    cwist_http_request_destroy(req);
    res->keep_alive = false;

    if (res->stream_mode) {
        /* Finalize an un-ended stream (flushes the terminator through the
         * sink), then detach: everything already travelled to write_fn. */
        if (!res->stream_ended) cwist_http_response_stream_end(res);
        res->stream_sink = NULL;
        /* Read the flag before the destroy, which releases res. */
        bool stream_failed = res->stream_failed;
        cwist_http_response_destroy(res);
        return stream_failed ? -2 : 0;
    }
    res->stream_sink = NULL;

    if (res->use_file_stream) {
        /* File-stream bodies are not resident memory; the streaming boundary
         * handles the same in-memory shapes as dispatch_memory. */
        cwist_http_response_destroy(res);
        return -1;
    }

    char head_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    size_t head_len = cwist_http_serialize_headers(res, head_buf, sizeof(head_buf));
    if (head_len == 0 || head_len >= sizeof(head_buf)) {
        cwist_http_response_destroy(res);
        return -1;
    }
    if (write_fn(write_ctx, head_buf, head_len) != 0) {
        cwist_http_response_destroy(res);
        return -2;
    }

    const void *body_ptr = NULL;
    size_t body_len = 0;
    if (res->is_ptr_body) {
        body_ptr = res->ptr_body;
        body_len = res->ptr_body_len;
    } else if (res->body && res->body->data) {
        body_ptr = res->body->data;
        body_len = res->body->size;
    }
    int rc = 0;
    size_t off = 0;
    while (off < body_len) {
        size_t n = body_len - off;
        if (n > CWIST_STREAM_CHUNK) n = CWIST_STREAM_CHUNK;
        if (write_fn(write_ctx, (const char *)body_ptr + off, n) != 0) {
            rc = -2;
            break;
        }
        off += n;
    }
    cwist_http_response_destroy(res);
    return rc;
}

// Internal Router Logic
/**
 * @brief Serve a content-hashed in-memory asset resolved by cwist_assets_match().
 */
static void cwist_asset_handler(cwist_http_request *req, cwist_http_response *res) {
    mw_executor_ctx *ctx = (mw_executor_ctx *)req->private_data;
    cwist_assets_respond(req, res, ctx ? (const cwist_asset_match *)ctx->handler_data : NULL);
}

/* Final handler for cwist_app_*_ex() routes: execute_route() passes the route
 * entry as handler_data, which the middleware executor keeps reachable. */
static void cwist_route_ex_handler(cwist_http_request *req, cwist_http_response *res) {
    mw_executor_ctx *ctx = (mw_executor_ctx *)req->private_data;
    cwist_route_entry *route = ctx ? (cwist_route_entry *)ctx->handler_data : NULL;
    if (route && route->handler_ex) route->handler_ex(route->user_ctx, req, res);
}

/* RFC 9110 section 8.3: content SHOULD come with Content-Type, and without
 * one a recipient MAY assume application/octet-stream. Label a route
 * response the application left untyped with that type, so recipients are
 * told what they could otherwise only guess. Only buffered content of a
 * known, non-zero length counts: a HEAD answer keeps the GET body until it
 * is written, so both carry the same fields (section 9.3.2); 1xx, 204, 205
 * and 304 carry no content; streamed and deferred responses are left alone
 * (their head may already be out). Proxied responses do not pass through
 * here, so an upstream's missing Content-Type is forwarded as it is. */
static void app_default_content_type(cwist_http_response *res) {
    if (!res || cwist_async_res_deferred(res) || res->stream_mode ||
        CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code))
        return;
    size_t len = res->use_file_stream ? res->file_stream_len
                 : res->is_ptr_body   ? res->ptr_body_len
                 : res->body          ? res->body->size
                                      : 0;
    if (len == 0 || cwist_http_header_get(res->headers, "Content-Type")) return;
    (void)cwist_http_response_header_add_borrowed(res, "Content-Type", "application/octet-stream");
}

static void execute_route(cwist_app *app, cwist_http_request *req, cwist_http_response *res,
                          cwist_route_entry *route) {
    if (route->handler_ex) {
        execute_chain(app, req, res, cwist_route_ex_handler, route);
    } else {
        execute_chain(app, req, res, route->handler, NULL);
    }
    app_default_content_type(res);
}

static cwist_app_fallback_match_fn g_app_fallback_match;
static cwist_handler_func g_app_fallback_handler;

void cwist_app_internal_set_fallback(cwist_app_fallback_match_fn match,
                                     cwist_handler_func handler) {
    __atomic_store_n(&g_app_fallback_handler, handler, __ATOMIC_RELEASE);
    __atomic_store_n(&g_app_fallback_match, match, __ATOMIC_RELEASE);
}

/**
 * @brief Whether a GET for this request's path would be served from static
 *        storage (in-memory assets or a static directory mapping).
 *
 * Used to answer other methods on such paths with 405 and an Allow header
 * instead of 404 (RFC 9110 section 15.5.6).
 */
static bool app_path_served_as_file(cwist_app *app, cwist_http_request *req) {
    if (req->method == CWIST_HTTP_GET || req->method == CWIST_HTTP_HEAD) return false;
    cwist_http_method_t method = req->method;
    req->method = CWIST_HTTP_GET;
    cwist_asset_match asset_match = {0};
    bool served = cwist_assets_match(app, req, &asset_match);
    if (!served) {
        cwist_static_request_info static_info = {0};
        served = cwist_app_priv_prepare_static(app, req, &static_info);
    }
    req->method = method;
    return served;
}

/** @brief Methods every CWIST server dispatches, advertised for OPTIONS *. */
static const char app_server_allow[] = "GET, HEAD, POST, PUT, DELETE, PATCH, OPTIONS";

#ifdef CWIST_WS
/* Upgrade policy for @p route: its own Origin list, else none, which the
 * WebSocket layer resolves to CWIST_WS_ALLOWED_ORIGINS or the same-origin
 * default; and its deflate switch. */
static void app_ws_policy_for(const cwist_route_entry *route, cwist_ws_upgrade_policy *out) {
    memset(out, 0, sizeof(*out));
    const cwist_ws_route_policy *p = route->ws_policy;
    if (p && p->has_origins) {
        out->allowed_origins = (const char *const *)p->origins;
        out->origin_count = p->origin_count;
    }
    out->no_deflate = p && p->no_deflate;
}

/* Upgrade one request on a WebSocket route. Runs as the final handler of
 * the middleware chain, so middleware sees (and can reject) the upgrade
 * request like any other request on the route (#1573). */
#if defined(CWIST_PLATFORM_HOSTED)
static void app_ws_call(const cwist_route_entry *route, cwist_websocket *ws) {
    if (route->ws_handler_ex)
        route->ws_handler_ex(route->user_ctx, ws);
    else
        route->ws_handler(ws);
}
#endif

#if defined(CWIST_PLATFORM_HOSTED)
/* True when the comma-separated Sec-WebSocket-Protocol value @p offered
 * lists @p protocol (RFC 6455 section 4.1: tokens, compared exactly). */
static bool app_ws_subprotocol_offered(const char *offered, const char *protocol) {
    size_t want = strlen(protocol);
    const char *p = offered;
    while (p && *p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        if ((size_t)(end - start) == want && memcmp(start, protocol, want) == 0) return true;
    }
    return false;
}

/* Build the 101 for an async route. A route with a subprotocol refuses a
 * client that did not offer it (400) and names it in the 101. */
static bool app_ws_async_upgrade_response(cwist_http_request *req, cwist_http_response *res,
                                          const cwist_route_entry *route,
                                          const cwist_ws_upgrade_policy *policy) {
    const char *proto = route->ws_async_subprotocol;
    if (proto && !app_ws_subprotocol_offered(
                     cwist_http_header_get(req->headers, "Sec-WebSocket-Protocol"), proto)) {
        char body[128];
        snprintf(body, sizeof(body), "%s subprotocol required", proto);
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->body, body);
        return false;
    }
    if (!cwist_ws_internal_upgrade_response_parked(req, res, policy)) {
        if (res->status_code != CWIST_HTTP_FORBIDDEN &&
            res->status_code != CWIST_HTTP_UPGRADE_REQUIRED) {
            res->status_code = CWIST_HTTP_BAD_REQUEST;
            cwist_sstring_assign(res->body, "WebSocket Upgrade Failed");
        }
        return false;
    }
    if (!proto) return true;
    cwist_error_t err = cwist_http_header_add(&res->headers, "Sec-WebSocket-Protocol", proto);
    bool added = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    if (!added) {
        /* Not a 101 any more: drop the parked deflate decision (#1507). */
        cwist_ws_internal_forget_upgrade(req->client_fd);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_sstring_assign(res->status_text, "Internal Server Error");
    }
    return added;
}
#endif

#if defined(CWIST_PLATFORM_HOSTED)
_Thread_local bool cwist_app_priv_ws_send_deferred = false;
#endif

static void app_ws_dispatch(cwist_http_request *req, cwist_http_response *res,
                            cwist_route_entry *route) {
    cwist_ws_upgrade_policy policy;
    app_ws_policy_for(route, &policy);
#if !defined(CWIST_PLATFORM_HOSTED)
    (void)policy;
#else
    cwist_app_priv_ws_send_deferred = false;
#endif
    if (route->ws_async_on_message && req->async_conn) {
#if defined(CWIST_PLATFORM_HOSTED)
        /* C1M path (issue #181): the route handler runs on the reactor
         * thread, so invoking a blocking ws_handler here would park the
         * whole worker in recv().  Complete the upgrade, send the 101
         * through the coalesced writer, then hand the fd to the
         * reactor-driven callback-shaped WebSocket path. */
        cwist_http_async_conn_t *aconn = (cwist_http_async_conn_t *)req->async_conn;
        /* Avoid deferring a 101 behind prior buffered responses (#1994):
         * once cwist_http_send_response_coalesced() parks with keep_alive=false
         * the upgrade would be dropped and the socket closed after emitting 101.
         * Try a non-blocking drain on cleartext; on TLS or remaining backlog
         * return 503 instead so the client keeps its prior responses and can retry. */
        if (aconn->olen > CWIST_HTTP_COALESCE_MAX - CWIST_HTTP_MAX_HEADER_SIZE) {
            bool fatal_err = false;
            if (!aconn->https_conn) {
                int sflags = 0;
#if defined(MSG_NOSIGNAL)
                sflags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
                sflags |= MSG_DONTWAIT;
#endif
                size_t off = 0;
                while (off < aconn->olen) {
                    ssize_t n = send(req->client_fd, aconn->obuf + off, aconn->olen - off, sflags);
                    if (n > 0) {
                        off += (size_t)n;
                        continue;
                    }
                    if (n < 0 && errno == EINTR) continue;
                    if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) fatal_err = true;
                    break;
                }
                if (off > 0) {
                    size_t left = aconn->olen - off;
                    if (left > 0) memmove(aconn->obuf, aconn->obuf + off, left);
                    aconn->olen = left;
                }
            }
            if (aconn->olen > 0) {
                res->status_code = CWIST_HTTP_SERVICE_UNAVAILABLE;
                cwist_sstring_assign(res->status_text, "Service Unavailable");
                cwist_sstring_assign(res->body, "Service Unavailable");
                res->keep_alive = !fatal_err;
                return;
            }
        }
        if (app_ws_async_upgrade_response(req, res, route, &policy)) {
            /* res->keep_alive = false ensures a deferred parked write does not
             * re-arm as HTTP/1.1 after 101, while keep_alive = true keeps
             * CWIST_ASYNC_SEND_KEEPALIVE distinct from errors on the common
             * coalesced path. */
            res->keep_alive = false;
            cwist_async_send_status_t send_st =
                cwist_http_send_response_coalesced(req->client_fd, res, aconn, true, false);
            if (send_st != CWIST_ASYNC_SEND_KEEPALIVE ||
                cwist_http_coalesce_flush_blocking(req->client_fd, aconn) != 0) {
                cwist_ws_internal_forget_upgrade(req->client_fd);
                if (send_st == CWIST_ASYNC_SEND_DEFERRED) {
                    cwist_app_priv_ws_send_deferred = true;
                } else {
                    cwist_https_connection *tls = (cwist_https_connection *)aconn->https_conn;
                    aconn->https_conn = NULL;
                    req->https_conn = NULL;
                    app_ws_blocking_close(NULL, tls, req->client_fd);
                }
                req->async_conn = NULL;
                req->ws_async_handoff = true;
                req->upgraded = true;
                return;
            }
            req->upgraded = true;
            /* On TLS (wss) the WebSocket takes the HTTPS connection too:
             * its frames are read and written through the same SSL. */
            void *tls = aconn->https_conn;
            aconn->https_conn = NULL;
            req->https_conn = NULL;
            cwist_websocket_async *attached =
                tls ? cwist_websocket_async_attach_tls(
                          req->client_fd, tls, cwist_ws_internal_async_tls_ops(), aconn->reactor,
                          route->ws_async_on_message, route->ws_async_on_open,
                          route->ws_async_on_close, route->ws_async_user_data,
                          (const uint8_t *)aconn->rbuf, aconn->len,
                          route->ws_async_max_message_bytes, req)
                    : cwist_websocket_async_attach_full(
                          req->client_fd, aconn->reactor, route->ws_async_on_message,
                          route->ws_async_on_open, route->ws_async_on_close,
                          route->ws_async_user_data, (const uint8_t *)aconn->rbuf,
                          aconn->len, route->ws_async_max_message_bytes, req);
            if (attached) {
                /* Bytes already read past the upgrade request were
                 * copied into the WS stash by attach.  The HTTP layer
                 * releases the connection shell (without closing the fd)
                 * when the C1M loop reports CWIST_ASYNC_DETACH on
                 * req->ws_async_handoff; the WS async state owns the fd
                 * from here on. */
                req->async_conn = NULL;
                req->ws_async_handoff = true;
            } else {
                /* 101 already sent and attach closed the fd; detach so
                 * the HTTP layer only releases the connection shell. */
                req->async_conn = NULL;
                req->ws_async_handoff = true;
            }
        }
#endif
    } else if (route->ws_handler || route->ws_handler_ex) {
#if !defined(CWIST_PLATFORM_HOSTED)
        /* WebSocket upgrades need a live socket; in-memory dispatch has none. */
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->body, "WebSocket Upgrade Failed");
#else
        if (req->client_fd >= 0) {
            /* Validate first: cwist_websocket_upgrade() writes its own
             * 426/403 rejection, and the app would then send a second
             * response to the same request (RFC 9112 section 9.3). */
            cwist_http_response *check = cwist_http_response_create();
            bool valid = check && cwist_ws_internal_upgrade_response_parked(req, check, &policy);
            if (valid && req->async_conn) {
                /* C1M: the route handler runs on the reactor thread with
                 * a non-blocking fd, so the blocking handler would see
                 * EAGAIN at once and end the connection. Run it on its
                 * own thread instead. */
                app_ws_blocking_handoff(req, res, route, &policy);
                cwist_http_response_destroy(check);
                return;
            }
            if (valid && req->https_conn) {
                /* Classic HTTPS (wss): upgrade and run the handler over
                 * TLS on this pool thread. The connection ends with the
                 * handler; ws_async_handoff stops the HTTPS loop from
                 * sending a response after it. */
                cwist_websocket *tws =
                    cwist_ws_internal_upgrade_tls(req, req->https_conn, &policy);
                if (tws) {
                    app_ws_call(route, tws);
                    cwist_websocket_destroy(tws);
                }
                req->ws_async_handoff = true;
                cwist_http_response_destroy(check);
                return;
            }
            cwist_websocket *ws =
                valid ? cwist_ws_internal_upgrade(req, req->client_fd, &policy) : NULL;
            if (ws) {
                /* Re-expose the socket while the blocking WS handler owns this
                 * thread so multiport graceful shutdown can wake recv() via
                 * shutdown(fd, SHUT_RDWR) before joining the thread. */
                if (cwist_app_priv_tracked_fd_attach(cwist_app_priv_tls_tracked_fd, cwist_app_priv_tls_tracked_fd_mu,
                                          req->client_fd)) {
                    app_ws_call(route, ws);
                    cwist_app_priv_tracked_fd_detach(cwist_app_priv_tls_tracked_fd, cwist_app_priv_tls_tracked_fd_mu);
                }
                cwist_websocket_destroy(ws);
                /* The HTTP layer closes the fd: send FIN and drain first
                 * so that close does not reset the connection. */
                cwist_ws_internal_finish_fd(req->client_fd);
            } else if (check && !valid &&
                       (check->status_code == CWIST_HTTP_UPGRADE_REQUIRED ||
                        check->status_code == CWIST_HTTP_FORBIDDEN)) {
                res->status_code = check->status_code;
                cwist_sstring_assign_len(res->body, check->body->data, check->body->size);
                static const char *const copied[] = {"Sec-WebSocket-Version", "Upgrade",
                                                     "Connection"};
                for (size_t i = 0; i < sizeof(copied) / sizeof(copied[0]); i++) {
                    const char *v = cwist_http_header_get(check->headers, copied[i]);
                    if (v) cwist_http_header_add(&res->headers, copied[i], v);
                }
            } else if (!req->upgraded) {
                res->status_code = CWIST_HTTP_BAD_REQUEST;
                cwist_sstring_assign(res->body, "WebSocket Upgrade Failed");
            }
            if (check) cwist_http_response_destroy(check);
        }
#endif
    } else if (route->ws_async_on_message) {
        /* Callback-shaped WS routes are C1M-only; classic mode keeps the
         * blocking cwist_websocket_receive() API via cwist_app_ws(). */
        res->status_code = CWIST_HTTP_NOT_IMPLEMENTED;
        cwist_sstring_assign(res->status_text, "Not Implemented");
        cwist_sstring_assign(res->body, "WebSocket async handler requires C1M mode");
    }
}

static void app_ws_route_final(cwist_http_request *req, cwist_http_response *res) {
    mw_executor_ctx *ctx = (mw_executor_ctx *)req->private_data;
    cwist_route_entry *route = ctx ? (cwist_route_entry *)ctx->handler_data : NULL;
    if (route && res) app_ws_dispatch(req, res, route);
}
#endif

/* Final handler for requests no route, asset or static file serves (#1673):
 * the 400/404/405 answers run inside the middleware chain, so access logs,
 * request IDs, metrics, rate limits and CORS preflights (#1667) see them. */
typedef struct {
    cwist_app *app;
    cwist_http_status_t status;
    const char *allow; /* Allow header for 405, or NULL */
} app_unrouted_t;

static void app_unrouted_final(cwist_http_request *req, cwist_http_response *res) {
    mw_executor_ctx *ctx = (mw_executor_ctx *)req->private_data;
    const app_unrouted_t *u = ctx ? (const app_unrouted_t *)ctx->handler_data : NULL;
    if (!u || !res) return;
    res->status_code = u->status;
    if (u->status == CWIST_HTTP_BAD_REQUEST) res->keep_alive = false;
    if (u->allow) cwist_http_header_add(&res->headers, "Allow", u->allow);
    if (cwist_app_priv_run_error_handler(u->app, req, res, u->status)) return;
    switch (u->status) {
        case CWIST_HTTP_BAD_REQUEST:
            cwist_http_response_set_body_ptr(res, "400 Bad Request", sizeof("400 Bad Request") - 1);
            break;
        case CWIST_HTTP_METHOD_NOT_ALLOWED:
            cwist_http_response_header_add_borrowed(res, "Content-Type", "text/plain");
            cwist_http_response_set_body_ptr(res, "405 Method Not Allowed",
                                             sizeof("405 Method Not Allowed") - 1);
            break;
        case CWIST_HTTP_NOT_FOUND:
            cwist_http_response_header_add_borrowed(res, "Content-Type", "text/plain");
            cwist_http_response_set_body_ptr(res, "404 Not Found", 13);
            break;
        default:
            cwist_http_response_set_body_ptr(res, "500 Internal Server Error",
                                             sizeof("500 Internal Server Error") - 1);
            break;
    }
}

void cwist_app_priv_internal_route_handler(cwist_app *app, cwist_http_request *req,
                                   cwist_http_response *res) {
    if (!req || !app || !app->router) return;

    req->endpoint_opts = CWIST_ENDPOINT_DEFAULT;
    if (res) {
        res->endpoint_opts = req->endpoint_opts;
        res->keep_alive = req->keep_alive;
        if (req->version && req->version->data)
            cwist_sstring_borrow(res->version, req->version->data, req->version->size);
        if (req->method == CWIST_HTTP_UNKNOWN) {
            res->status_code = CWIST_HTTP_NOT_IMPLEMENTED;
            /* RFC 9110 section 8.3: content SHOULD come with Content-Type. */
            cwist_http_response_header_add_borrowed(res, "Content-Type", "text/plain");
            cwist_sstring_assign(res->body, "Method Not Implemented");
            return;
        }
    }

    /* Route, run middleware and serve files on one canonical path (#1553):
     * "//x", "/./x", "/y/../x" and "/%78" all become "/x" here, so an exact
     * route's middleware cannot be skipped by respelling the target. */
    int norm = cwist_http_request_path_normalize(req->path);
    if (norm != 0) {
        cwist_http_status_t status =
            norm == -1 ? CWIST_HTTP_BAD_REQUEST : CWIST_HTTP_INTERNAL_ERROR;
        if (!res) return;
        res->keep_alive = false;
        if (status == CWIST_HTTP_BAD_REQUEST) {
            app_unrouted_t unrouted = {app, status, NULL};
            execute_chain(app, req, res, app_unrouted_final, &unrouted);
            res->keep_alive = false;
            return;
        }
        res->status_code = status;
        if (!cwist_app_priv_run_error_handler(app, req, res, status))
            cwist_http_response_set_body_ptr(res, "500 Internal Server Error",
                                             sizeof("500 Internal Server Error") - 1);
        return;
    }

    const char *path = (req->path && req->path->data) ? req->path->data : "/";
    cwist_route_entry *found_route = cwist_app_priv_route_table_lookup(app->router, req->method, path);
    if (!found_route) {
        found_route = cwist_route_table_match_params(app->router, req, req->method);
    }
    if (!found_route && req->method == CWIST_HTTP_HEAD) {
        found_route = cwist_app_priv_route_table_lookup(app->router, CWIST_HTTP_GET, path);
        if (!found_route) {
            found_route = cwist_route_table_match_params(app->router, req, CWIST_HTTP_GET);
        }
    }

    if (found_route) {
        req->endpoint_opts = found_route->opts ? found_route->opts : CWIST_ENDPOINT_DEFAULT;
        if (res) res->endpoint_opts = req->endpoint_opts;
#ifdef CWIST_WS
        if (found_route->ws_handler || found_route->ws_handler_ex ||
            found_route->ws_async_on_message) {
            /* Middleware runs on the upgrade request too (#1573). */
            execute_chain(app, req, res, app_ws_route_final, found_route);
        } else {
            execute_route(app, req, res, found_route);
        }
#else
        /* WebSocket compiled out (CWIST_WS=0): ws routes can never register,
         * so every matched route is a plain HTTP route. */
        execute_route(app, req, res, found_route);
#endif
        return;
    }

    cwist_app_fallback_match_fn fb_match = __atomic_load_n(&g_app_fallback_match, __ATOMIC_ACQUIRE);
    if (fb_match && fb_match(app, req)) {
        cwist_handler_func fb = __atomic_load_n(&g_app_fallback_handler, __ATOMIC_ACQUIRE);
        if (fb) {
            execute_chain(app, req, res, fb, NULL);
            return;
        }
    }

    /* RFC 9110 section 9.3.7: OPTIONS with the asterisk-form target asks
     * about the server as a whole (a route registered for "*" wins above). */
    if (req->method == CWIST_HTTP_OPTIONS && strcmp(path, "*") == 0) {
        res->status_code = CWIST_HTTP_NO_CONTENT;
        cwist_http_header_add(&res->headers, "Allow", app_server_allow);
        cwist_sstring_assign(res->body, "");
        return;
    }

    /* In-memory assets need no filesystem, so unlike static directories they
     * are served on WASM hosts too. */
    cwist_asset_match asset_match = {0};
    if (cwist_assets_match(app, req, &asset_match)) {
        req->endpoint_opts = CWIST_ENDPOINT_FILE;
        if (res) res->endpoint_opts = req->endpoint_opts;
        execute_chain(app, req, res, cwist_asset_handler, &asset_match);
        return;
    }

    cwist_static_request_info static_info = {0};
    if (cwist_app_priv_prepare_static(app, req, &static_info)) {
#if defined(CWIST_PLATFORM_HOSTED)
        req->endpoint_opts = CWIST_ENDPOINT_FILE;
        if (res) res->endpoint_opts = req->endpoint_opts;
        execute_chain(app, req, res, cwist_app_priv_static_handler, &static_info);
        return;
#else
        /* Unreachable: cwist_app_priv_prepare_static() always declines on WASM hosts,
         * and the filesystem-backed handler is not compiled in. Guarded so
         * the native-only handler reference stays out of the WASM link. */
        return;
#endif
    }

    bool allowed[CWIST_HTTP_UNKNOWN] = {0};
    for (int method = 0; method < CWIST_HTTP_UNKNOWN; method++) {
        allowed[method] =
            cwist_route_table_path_allows(app->router, path, (cwist_http_method_t)method);
    }
    if (!allowed[CWIST_HTTP_GET] && app_path_served_as_file(app, req))
        allowed[CWIST_HTTP_GET] = true;
    if (allowed[CWIST_HTTP_GET]) allowed[CWIST_HTTP_HEAD] = true;
    char allow[128] = {0};
    size_t allow_len = 0;
    for (int method = 0; method < CWIST_HTTP_UNKNOWN; method++) {
        if (!allowed[method]) continue;
        const char *name = cwist_http_method_to_string((cwist_http_method_t)method);
        size_t name_len = strlen(name);
        if (allow_len + name_len + 2 >= sizeof(allow)) {
            allow_len = 0;
            break;
        }
        if (allow_len) {
            memcpy(allow + allow_len, ", ", 2);
            allow_len += 2;
        }
        memcpy(allow + allow_len, name, name_len);
        allow_len += name_len;
        allow[allow_len] = '\0';
    }
    app_unrouted_t unrouted = {app, allow_len ? CWIST_HTTP_METHOD_NOT_ALLOWED : CWIST_HTTP_NOT_FOUND,
                               allow_len ? allow : NULL};
    execute_chain(app, req, res, app_unrouted_final, &unrouted);
}


#if defined(CWIST_PLATFORM_HOSTED)
/**
 * @brief Clone a route table into an independent table.
 * @param src Source route table.
 * @return Deep-cloned table, or NULL on failure.
 */
/* A cloned route shares the source's user context but never owns it: the
 * source app outlives its multiport sub-apps and releases the context once. */
static cwist_route_target cwist_route_clone_target(const cwist_route_entry *entry) {
    cwist_route_target target = {.handler = entry->handler,
                                 .handler_ex = entry->handler_ex,
                                 .user_ctx = entry->user_ctx,
                                 .ctx_destroy = NULL,
                                 .ws_handler = entry->ws_handler,
                                 .ws_handler_ex = entry->ws_handler_ex,
                                 .ws_async_on_message = entry->ws_async_on_message,
                                 .ws_async_on_open = entry->ws_async_on_open,
                                 .ws_async_on_close = entry->ws_async_on_close,
                                 .ws_async_max_message_bytes =
                                     entry->ws_async_max_message_bytes,
                                 .ws_async_subprotocol = entry->ws_async_subprotocol,
                                 .ws_policy = entry->ws_policy};
    return target;
}

static bool cwist_route_is_http(const cwist_route_entry *entry) {
    return !entry->ws_handler && !entry->ws_handler_ex && !entry->ws_async_on_message;
}

void cwist_app_foreach_route(cwist_app *app, cwist_route_visit_fn visit, void *ctx) {
    if (!app || !app->router || !visit) return;
    cwist_route_table *table = app->router;
    for (size_t i = 0; i < table->bucket_count; i++) {
        for (cwist_route_entry *entry = table->buckets[i]; entry; entry = entry->next) {
            if (cwist_route_is_http(entry)) visit(ctx, entry->method, entry->path);
        }
    }
    for (cwist_route_entry *entry = table->param_routes; entry; entry = entry->next) {
        if (cwist_route_is_http(entry)) visit(ctx, entry->method, entry->path);
    }
}

cwist_route_table *cwist_app_priv_route_table_clone(cwist_route_table *src) {
    if (!src) return cwist_app_priv_route_table_create();
    cwist_route_table *dst = cwist_app_priv_route_table_create();
    if (!dst) return NULL;

    for (size_t i = 0; i < src->bucket_count; i++) {
        for (cwist_route_entry *entry = src->buckets[i]; entry; entry = entry->next) {
            cwist_route_target target = cwist_route_clone_target(entry);
            if (!cwist_route_table_insert(dst, entry->path, entry->name, entry->method, &target,
                                          entry->opts)) {
                cwist_app_priv_route_table_destroy(dst);
                return NULL;
            }
        }
    }
    for (cwist_route_entry *entry = src->param_routes; entry; entry = entry->next) {
        cwist_route_target target = cwist_route_clone_target(entry);
        if (!cwist_route_table_insert(dst, entry->path, entry->name, entry->method, &target,
                                      entry->opts)) {
            cwist_app_priv_route_table_destroy(dst);
            return NULL;
        }
    }
    /* Shared, not owned, like a cloned route's context. */
    for (const cwist_error_handler_ex_entry *e = src->error_ex; e; e = e->next) {
        if (!cwist_app_priv_error_ex_put(dst, e->global, e->status_code, e->handler, e->user_ctx, NULL)) {
            cwist_app_priv_route_table_destroy(dst);
            return NULL;
        }
    }
    return dst;
}

#endif /* CWIST_PLATFORM_HOSTED */
