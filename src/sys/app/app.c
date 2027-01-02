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

#include <limits.h>
#include <errno.h>

#if defined(CWIST_PLATFORM_HOSTED)
void cwist_app_priv_refresh_https_request_handler(cwist_app *app) {
    if (!app) return;
    app->https_request_handler =
        app->use_https2 ? cwist_app_priv_static_ssl_http2_handler : cwist_app_priv_static_ssl_http1_handler;
}

/* The PQC layer used to reach only the TCP TLS context, so HTTP/3 kept
 * classical key exchange even with cwist_app_use_pqc_layer(). QUIC is
 * TLS 1.3 already; only the group list needs applying. */
int cwist_app_priv_apply_pqc_to_http3_ctx(const cwist_app *app, cwist_http3_context *ctx) {
#if defined(CWIST_HTTP3) && !defined(CWIST_TLS_MBEDTLS)
    if (!app || !ctx) return 0;
    if (!app->pqc_layer_enabled && !app->tls_groups) return 0;
    const char *groups = app->tls_groups ? app->tls_groups : "X25519MLKEM768:X25519:P-256";
    int rc = cwist_http3_internal_set_tls_groups(ctx, groups);
    if (rc != 0) {
        fprintf(stderr, "PQC layer: HTTP/3 rejected TLS groups %s\n", groups);
    }
    return rc;
#else
    (void)app;
    (void)ctx;
    return 0;
#endif
}

static void cwist_app_apply_pqc_to_http3(cwist_app *app) {
    if (!app) return;
    cwist_app_priv_apply_pqc_to_http3_ctx(app, app->h3_ctx);
}

#ifdef CWIST_HTTP3
static cwist_error_t cwist_app_build_http3_context(const cwist_app *app, const char *cert_path,
                                                   const char *key_path, bool https3, bool http3,
                                                   cwist_http3_context **out) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    *out = NULL;
    if (https3 && cert_path && key_path) {
        err = cwist_http3_init_context(out, cert_path, key_path);
    } else if (http3) {
        err = cwist_http3_init_context_ephemeral(out);
    } else {
        err.error.err_i16 = https3 ? -1 : 0;
        return err;
    }
    if (!cwist_error_is_ok(&err)) return err;

    if (app->wt_handler) cwist_http3_set_webtransport_handler(*out, app->wt_handler);
    return err;
}

static void cwist_app_replace_http3_context(cwist_app *app, cwist_http3_context *next) {
    cwist_http3_context *old = app->h3_ctx;
    app->h3_ctx = next;
    cwist_http3_destroy_context(old);
}
#endif

/* Prepare QUIC first so a failure on either transport leaves both unchanged.
 * The caller publishes the new paths, flags and handler only on success. */
static cwist_error_t cwist_app_refresh_https_context(cwist_app *app, const char *cert_path,
                                                     const char *key_path,
                                                     cwist_https_options options, bool refresh_h3) {
    cwist_error_t err;
#ifdef CWIST_HTTP3
    cwist_http3_context *next = NULL;
    if (refresh_h3) {
        err = cwist_app_build_http3_context(app, cert_path, key_path, options.enable_http3,
                                            app->use_http3, &next);
        if (!cwist_error_is_ok(&err)) return err;
        if (cwist_app_priv_apply_pqc_to_http3_ctx(app, next) != 0) {
            cwist_http3_destroy_context(next);
            err.error.err_i16 = CWIST_FAILURE;
            return err;
        }
    }
#else
    (void)refresh_h3;
#endif
    if (app->ssl_ctx) {
        err = cwist_https_reconfigure_context(app->ssl_ctx, cert_path, key_path, options, app);
    } else {
        err = cwist_https_init_context_with_options(&app->ssl_ctx, cert_path, key_path, &options,
                                                    app);
    }
#ifdef CWIST_HTTP3
    if (refresh_h3) {
        if (cwist_error_is_ok(&err)) {
            cwist_app_replace_http3_context(app, next);
        } else {
            cwist_http3_destroy_context(next);
        }
    }
#endif
    return err;
}
#endif /* CWIST_PLATFORM_HOSTED */


cwist_app *cwist_app_create(void) {
    cwist_app *app = (cwist_app *)cwist_alloc(sizeof(cwist_app));
    if (!app) return NULL;

    app->port = 8080;
    app->use_ssl = false;
    app->use_http2 = false;
    app->use_http3 = false;
    app->use_https2 = false;
    app->use_https3 = false;
    app->cert_path = NULL;
    app->key_path = NULL;
    app->https_request_handler = NULL;
    app->router = cwist_app_priv_route_table_create();
    if (!app->router) {
        cwist_free(app);
        return NULL;
    }
    app->middlewares = NULL;
    app->ssl_ctx = NULL;
    app->h3_ctx = NULL;
    app->error_handler = NULL;
    app->error_handlers = NULL;
    app->static_dirs = NULL;
    app->config = cwist_config_create();
    app->logger = cwist_logger_create("cwist");
    app->db = NULL;
    app->db_path = NULL;
    app->nuke_enabled = false;
    app->max_mem_space = 0;
    app->mem_manager = NULL;
    app->bdr_ctx = cwist_bdr_create();
    app->pqc_layer_enabled = false;
    app->tls_groups = NULL;
    app->wt_handler = NULL;

    app->session_secret = NULL;
    app->session_name = NULL;
    app->session_max_age = 0;
    app->db_pool = NULL;
    app->redis_pool = NULL;
    app->scheduler = NULL;
    app->grpc_routes = NULL;

#if defined(CWIST_PLATFORM_HOSTED)
    cwist_app_priv_refresh_https_request_handler(app);
#endif

    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(app);
    return app;
}

/* Shared body of cwist_app_use() and cwist_app_use_ex(). The context is owned
 * by the chain from here on, including on every failure path, as with the
 * cwist_app_*_ex() routes. */
static bool add_middleware(cwist_app *app, cwist_middleware_func mw, cwist_middleware_func_ex mw_ex,
                           void *user_ctx, cwist_middleware_ctx_destroy_func destroy) {
    bool valid = app && (mw != NULL) != (mw_ex != NULL);
    cwist_middleware_node *node = valid ? cwist_alloc(sizeof(cwist_middleware_node)) : NULL;
    if (!node) {
        if (destroy) destroy(user_ctx);
        return false;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(node);
    node->func = mw;
    node->func_ex = mw_ex;
    node->user_ctx = user_ctx;
    node->destroy = destroy;
    node->is_ex = mw_ex != NULL;
    node->next = NULL;

    if (!app->middlewares) {
        app->middlewares = node;
    } else {
        cwist_middleware_node *curr = app->middlewares;
        while (curr->next) curr = curr->next;
        curr->next = node;
    }
    return true;
}

/**
 * @brief Append a middleware callback to the application's execution chain.
 * @param app Application being configured.
 * @param mw Middleware callback to append.
 */
/* Stand-in for a middleware that could not be created (#1504). Factories
 * such as cwist_mw_jwt_auth() and cwist_mw_rate_limit_ip() return NULL on bad
 * input or exhausted slots, and cwist_app_use() returns void, so
 * `cwist_app_use(app, cwist_mw_jwt_auth(getenv("JWT_SECRET")))` used to start
 * a server without the protection. The stand-in fails every request closed
 * with 500, and cwist_app_priv_config_has_null_middleware() makes the listeners refuse to
 * start. It lives in the chain itself so no public struct changes. */
static void app_null_middleware_guard(cwist_http_request *req, cwist_http_response *res,
                                      cwist_handler_func next) {
    (void)req;
    (void)next;
    if (!res) return;
    res->status_code = CWIST_HTTP_INTERNAL_ERROR;
    if (res->body) cwist_sstring_assign(res->body, "Internal Server Error");
}

/* True when cwist_app_use() was handed a NULL middleware on @p app. */
bool cwist_app_priv_config_has_null_middleware(const cwist_app *app) {
    if (!app) return false;
    for (const cwist_middleware_node *n = app->middlewares; n; n = n->next) {
        if (!n->is_ex && n->func == app_null_middleware_guard) return true;
    }
    return false;
}

void cwist_app_use(cwist_app *app, cwist_middleware_func mw) {
    if (app && !mw) {
        fprintf(stderr,
                "[CWIST] FATAL CONFIG: cwist_app_use() got a NULL middleware (a middleware "
                "factory failed, e.g. missing JWT secret or exhausted slots). Every request "
                "will be answered with 500 and cwist_app_listen() will refuse to start.\n");
        mw = app_null_middleware_guard;
    }
    add_middleware(app, mw, NULL, NULL, NULL);
}

/**
 * @brief Append an extended middleware callback to the application's execution chain.
 * @param app     Application being configured.
 * @param mw      Legacy middleware function (may be NULL if @p mw_ex is set).
 * @param mw_ex   Extended middleware function with user context (may be NULL if @p mw is set).
 * @param user_ctx Opaque context for @p mw_ex.
 * @param destroy  Destructor for @p user_ctx.
 * @return INT16 0 on success, -1 on failure (the context is already released).
 */
cwist_error_t cwist_app_use_ex(cwist_app *app, cwist_middleware_func mw,
                               cwist_middleware_func_ex mw_ex, void *user_ctx,
                               cwist_middleware_ctx_destroy_func destroy) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = add_middleware(app, mw, mw_ex, user_ctx, destroy) ? 0 : -1;
    return err;
}

/**
 * @brief Override the static file memory budget used by cwist_mem_init().
 * @param app Application being configured.
 * @param size Maximum bytes reserved for static payload caching.
 */
void cwist_app_set_max_memspace(cwist_app *app, size_t size) {
    if (app) app->max_mem_space = size;
}

/**
 * @brief Install a custom HTTP error callback.
 * @param app Application being configured.
 * @param handler Handler invoked for framework-generated errors such as 404 responses.
 */
void cwist_app_set_error_handler(cwist_app *app, cwist_error_handler_func handler) {
    if (!app) return;
    cwist_app_priv_error_ex_remove(app->router, true, (cwist_http_status_t)0);
    app->error_handler = handler;
}

cwist_error_t cwist_app_set_error_handler_ex(cwist_app *app, cwist_error_handler_ex_func handler,
                                             void *user_ctx,
                                             cwist_handler_ctx_destroy_func destroy) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    if (!app || !app->router) {
        if (destroy) destroy(user_ctx);
        return err;
    }
    if (!handler) {
        cwist_app_priv_error_ex_remove(app->router, true, (cwist_http_status_t)0);
        if (destroy) destroy(user_ctx);
        err.error.err_i16 = 0;
        return err;
    }
    if (!cwist_app_priv_error_ex_put(app->router, true, (cwist_http_status_t)0, handler, user_ctx, destroy))
        return err;
    app->error_handler = NULL;
    err.error.err_i16 = 0;
    return err;
}

void cwist_app_register_error_handler(cwist_app *app, cwist_http_status_t status,
                                      cwist_error_handler_func handler) {
    if (!app || !handler) return;
    cwist_error_handler_entry *curr = app->error_handlers;
    while (curr) {
        if (curr->status_code == status) {
            cwist_app_priv_error_ex_remove(app->router, false, status);
            curr->handler = handler;
            return;
        }
        curr = curr->next;
    }
    cwist_error_handler_entry *entry =
        (cwist_error_handler_entry *)cwist_alloc(sizeof(cwist_error_handler_entry));
    if (!entry) return;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(entry);
    cwist_app_priv_error_ex_remove(app->router, false, status);
    entry->status_code = status;
    entry->handler = handler;
    entry->next = app->error_handlers;
    app->error_handlers = entry;
}

cwist_error_t cwist_app_register_error_handler_ex(cwist_app *app, cwist_http_status_t status,
                                                  cwist_error_handler_ex_func handler,
                                                  void *user_ctx,
                                                  cwist_handler_ctx_destroy_func destroy) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    if (!app || !app->router || !handler) {
        if (destroy) destroy(user_ctx);
        return err;
    }
    if (!cwist_app_priv_error_ex_put(app->router, false, status, handler, user_ctx, destroy)) return err;
    for (cwist_error_handler_entry **link = &app->error_handlers; *link; link = &(*link)->next) {
        cwist_error_handler_entry *e = *link;
        if (e->status_code == status) {
            *link = e->next;
            cwist_free(e);
            break;
        }
    }
    err.error.err_i16 = 0;
    return err;
}

/* Run the application's error handler for @p status, if one is installed.
 * Per-status handlers come before the global one; a plain handler comes
 * before a context-carrying one, which only matters when the caller assigned
 * cwist_app.error_handler directly. */
bool cwist_app_priv_run_error_handler(cwist_app *app, cwist_http_request *req,
                                        cwist_http_response *res, cwist_http_status_t status) {
    if (!app) return false;
    for (cwist_error_handler_entry *curr = app->error_handlers; curr; curr = curr->next) {
        if (curr->status_code == status) {
            if (!curr->handler) return false;
            curr->handler(req, res, status);
            return true;
        }
    }
    const cwist_error_handler_ex_entry *ex = cwist_app_priv_error_ex_find(app->router, false, status);
    if (!ex && app->error_handler) {
        app->error_handler(req, res, status);
        return true;
    }
    if (!ex) ex = cwist_app_priv_error_ex_find(app->router, true, status);
    if (!ex) return false;
    ex->handler(ex->user_ctx, req, res, status);
    return true;
}

/**
 * @brief Configure the Big Dumb Reply cache thresholds for the application.
 * @param app Application whose BDR context should be tuned.
 * @param max_bytes Maximum total cache footprint.
 * @param max_entry_age_sec Maximum age for cached entries.
 * @param revalidate_hits Hit count that forces revalidation.
 */
void cwist_app_configure_bdr(cwist_app *app, size_t max_bytes, time_t max_entry_age_sec,
                             uint64_t revalidate_hits) {
    if (!app) return;
    if (max_bytes == 0) {
        if (app->bdr_ctx) {
            cwist_bdr_destroy(app->bdr_ctx);
            app->bdr_ctx = NULL;
        }
        return;
    }
    if (!app->bdr_ctx) {
        app->bdr_ctx = cwist_bdr_create();
        if (!app->bdr_ctx) return;
    }
    cwist_bdr_set_limits(app->bdr_ctx, max_bytes, max_entry_age_sec, revalidate_hits);
}

/**
 * @brief Release every resource owned by the application object.
 * @param app Application instance to destroy.
 */

void cwist_app_destroy(cwist_app *app) {
    if (!app) return;
#if defined(CWIST_PLATFORM_HOSTED)
    cwist_app_priv_multiport_destroy_owned_subapps(app);
    cwist_app_priv_multiport_unlink_app(app);
#endif
    if (app->cert_path) cwist_free(app->cert_path);
    if (app->key_path) cwist_free(app->key_path);
    if (app->tls_groups) cwist_free(app->tls_groups);
#if defined(CWIST_PLATFORM_HOSTED)
    if (app->ssl_ctx) cwist_https_destroy_context(app->ssl_ctx);
#ifdef CWIST_HTTP3
    if (app->h3_ctx) cwist_http3_destroy_context(app->h3_ctx);
#endif
#endif

    cwist_app_priv_route_table_destroy(app->router);

    cwist_middleware_node *curr_m = app->middlewares;
    while (curr_m) {
        cwist_middleware_node *next = curr_m->next;
        if (curr_m->destroy) curr_m->destroy(curr_m->user_ctx);
        cwist_free(curr_m);
        curr_m = next;
    }

    cwist_error_handler_entry *curr_e = app->error_handlers;
    while (curr_e) {
        cwist_error_handler_entry *next = curr_e->next;
        cwist_free(curr_e);
        curr_e = next;
    }

    if (app->config) cwist_config_destroy(app->config);
    if (app->logger) cwist_logger_destroy(app->logger);
    if (app->rdbms) {
        cwist_rdbms_runtime *rt = app->rdbms;
        if (rt->host) cwist_free(rt->host);
        cwist_free(rt);
    }

    cwist_static_dir *curr_s = app->static_dirs;
    while (curr_s) {
        cwist_static_dir *next = curr_s->next;
        cwist_free(curr_s->url_prefix);
        cwist_free(curr_s->fs_root);
        cwist_free(curr_s->cache_control);
        cwist_free(curr_s);
        curr_s = next;
    }

#if defined(CWIST_PLATFORM_HOSTED)
    if (app->mem_manager) {
        __atomic_store_n(&app->mem_manager->watcher_running, false, __ATOMIC_RELEASE);
        // If thread was started, join it.
        // Note: In simple destroy we might not have started it or might be crashing, but try join.
        if (app->mem_manager->watcher_thread) {
            pthread_join(app->mem_manager->watcher_thread, NULL);
        }
        pthread_mutex_destroy(&app->mem_manager->lock);

        for (size_t i = 0; i < app->mem_manager->file_count; i++) {
            cwist_free(app->mem_manager->files[i].path);
            cwist_free(app->mem_manager->files[i].fs_path);
        }
        cwist_free(app->mem_manager->files);
        /* Leave nodes attached so ttak_mem_tree_destroy() joins its cleanup
         * thread and frees every remaining payload buffer via ttak_mem_free(). */
        ttak_mem_tree_destroy(&app->mem_manager->file_tree);
        cwist_static_cache_t *cache = cwist_static_cache_of(app->mem_manager);
        cwist_free(cache->last_use);
        cwist_free(cache);
    }
#endif /* __EMSCRIPTEN__ */

    if (app->bdr_ctx) {
        cwist_bdr_destroy(app->bdr_ctx);
    }
    cwist_assets_destroy(app->assets);
    app->assets = NULL;

#if defined(CWIST_PLATFORM_HOSTED) && defined(CWIST_DB)
    if (app->nuke_enabled) {
        cwist_nuke_close();
    }

    if (app->db) {
        // If nuke was used, app->db->conn was shared with nuke.
        // But nuke_close already closed its handles.
        // However, cwist_db_close will try to close it again if we are not careful.
        // Actually, NukeDB is a global singleton currently, so it's a bit messy.
        // If nuke_enabled is true, we should probably NOT call cwist_db_close(app->db)
        // OR we should make sure it's safe.
        // Based on cwist_db_close implementation, it calls sqlite3_close.
        if (app->nuke_enabled) {
            // Just free the wrapper, don't close the conn as Nuke already did it.
            ttak_mem_free(app->db);
        } else {
            cwist_db_close(app->db);
        }
        app->db = NULL;
    }
#endif /* __EMSCRIPTEN__ */
    if (app->db_path) {
        cwist_free(app->db_path);
    }

    cwist_session_app_destroy(app);
    if (app->session_secret) cwist_free(app->session_secret);
    if (app->session_name) cwist_free(app->session_name);

#if defined(CWIST_PLATFORM_HOSTED)
#ifdef CWIST_DB
    if (app->db_pool) {
        cwist_db_pool_destroy((cwist_db_pool_t *)app->db_pool);
    }
#endif
    if (app->redis_pool) {
        cwist_redis_pool_destroy((cwist_redis_pool_t *)app->redis_pool);
    }
    if (app->scheduler) {
        cwist_scheduler_destroy((cwist_scheduler_t *)app->scheduler);
    }
    cwist_grpc_routes_destroy(app);
#endif /* __EMSCRIPTEN__ */

    cwist_free(app);
}


/**
 * @brief Enable TLS for the application using the supplied certificate pair.
 * @param app Application being configured.
 * @param cert_path PEM certificate chain path.
 * @param key_path PEM private key path.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_app_use_https(cwist_app *app, const char *cert_path, const char *key_path) {
#if !defined(CWIST_PLATFORM_HOSTED)
    (void)cert_path;
    (void)key_path;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1; /* TLS needs BoringSSL sockets; native builds only */
    (void)app;
    return err;
#else
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !cert_path || !key_path) {
        err.error.err_i16 = -1;
        return err;
    }

    /* The supplied paths may be the app's current paths. */
    char *new_cert = cwist_strdup(cert_path);
    char *new_key = cwist_strdup(key_path);
    if (!new_cert || !new_key) {
        cwist_free(new_cert);
        cwist_free(new_key);
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(new_cert);
        cwist_gc_scope_disown(new_key);
    }

    cwist_https_options options = {.enable_http2 = app->use_https2,
                                   .enable_http3 = app->use_https3};
    err = cwist_app_refresh_https_context(app, new_cert, new_key, options,
                                          app->use_https3 || app->use_http3);
    if (!cwist_error_is_ok(&err)) {
        cwist_free(new_cert);
        cwist_free(new_key);
        return err;
    }
    cwist_free(app->cert_path);
    cwist_free(app->key_path);
    app->cert_path = new_cert;
    app->key_path = new_key;
    app->use_ssl = true;
    return err;
#endif
}


void cwist_app_use_pqc_layer(cwist_app *app, bool enabled) {
    if (!app) return;
    app->pqc_layer_enabled = enabled;
#if defined(CWIST_PLATFORM_HOSTED)
    cwist_app_apply_pqc_to_http3(app);
#endif
}

void cwist_app_set_tls_groups(cwist_app *app, const char *groups) {
    if (!app) return;
    if (app->tls_groups) {
        cwist_free(app->tls_groups);
        app->tls_groups = NULL;
    }
    if (groups) {
        app->tls_groups = cwist_strdup(groups);
        if (app->tls_groups && cwist_full_gc_enabled()) {
            cwist_gc_scope_disown(app->tls_groups);
        }
    }
#if defined(CWIST_PLATFORM_HOSTED)
    cwist_app_apply_pqc_to_http3(app);
#endif
}

cwist_error_t cwist_app_use_https2(cwist_app *app, bool enabled) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app) {
        err.error.err_i16 = -1;
        return err;
    }

#if !defined(CWIST_PLATFORM_HOSTED)
    (void)enabled;
    err.error.err_i16 = -1; /* HTTP/2 transport is native-only */
    return err;
#else
    err.error.err_i16 = 0;
    if (app->use_ssl) {
        cwist_https_options options = {.enable_http2 = enabled, .enable_http3 = app->use_https3};
        err = cwist_app_refresh_https_context(app, app->cert_path, app->key_path, options, false);
        if (!cwist_error_is_ok(&err)) return err;
    }
    app->use_https2 = enabled;
    cwist_app_priv_refresh_https_request_handler(app);
    return err;
#endif
}

cwist_error_t cwist_app_use_https3(cwist_app *app, bool enabled) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app) {
        err.error.err_i16 = -1;
        return err;
    }

#if !defined(CWIST_PLATFORM_HOSTED) || !defined(CWIST_HTTP3)
    (void)enabled;
    err.error.err_i16 = -1; /* HTTP/3 transport is native-only, or compiled out (CWIST_HTTP3=0) */
    return err;
#else
    err.error.err_i16 = 0;
    if (app->use_ssl) {
        cwist_https_options options = {.enable_http2 = app->use_https2, .enable_http3 = enabled};
        err = cwist_app_refresh_https_context(app, app->cert_path, app->key_path, options, true);
        if (!cwist_error_is_ok(&err)) return err;
    }
    app->use_https3 = enabled;
    return err;
#endif
}

cwist_error_t cwist_app_use_http2(cwist_app *app, bool enabled) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app) {
        err.error.err_i16 = -1;
        return err;
    }

    app->use_http2 = enabled;
    err.error.err_i16 = 0;
    return err;
}

cwist_error_t cwist_app_use_http3(cwist_app *app, bool enabled) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app) {
        err.error.err_i16 = -1;
        return err;
    }

#if !defined(CWIST_PLATFORM_HOSTED) || !defined(CWIST_HTTP3)
    (void)enabled;
    err.error.err_i16 = -1; /* HTTP/3 transport is native-only, or compiled out (CWIST_HTTP3=0) */
    return err;
#else
    cwist_http3_context *next = NULL;
    err = cwist_app_build_http3_context(app, app->cert_path, app->key_path, app->use_https3,
                                        enabled, &next);
    if (!cwist_error_is_ok(&err)) return err;
    if (cwist_app_priv_apply_pqc_to_http3_ctx(app, next) != 0) {
        cwist_http3_destroy_context(next);
        err.error.err_i16 = CWIST_FAILURE;
        return err;
    }
    cwist_app_replace_http3_context(app, next);
    app->use_http3 = enabled;
    return err;
#endif
}

struct cwist_http3_context *cwist_app_http3_context(cwist_app *app) {
    return app ? app->h3_ctx : NULL;
}

void cwist_app_use_webtransport(cwist_app *app, cwist_webtransport_handler_func handler) {
    if (!app) return;
    app->wt_handler = handler;
#if defined(CWIST_PLATFORM_HOSTED) && defined(CWIST_HTTP3)
    if (app->h3_ctx) {
        cwist_http3_set_webtransport_handler(app->h3_ctx, handler);
    }
#endif
}

/**
 * @brief Open a SQLite database and attach it as the shared application handle.
 * @param app Application being configured.
 * @param db_path Filesystem path or SQLite URI to open.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_app_use_db(cwist_app *app, const char *db_path) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !db_path) {
        err.error.err_i16 = -1;
        return err;
    }

#if !defined(CWIST_PLATFORM_HOSTED) || !defined(CWIST_DB)
    err.error.err_i16 =
        -1; /* SQLite lives outside the minimal WASM core, or is compiled out (CWIST_DB=0) */
    return err;
#else
    cwist_db *db = NULL;
    err = cwist_db_open(&db, db_path);
    if (err.error.err_i16 < 0) {
        return err;
    }

    if (app->nuke_enabled) {
        cwist_nuke_close();
    }
    if (app->db) {
        if (app->nuke_enabled) {
            ttak_mem_free(app->db);
        } else {
            cwist_db_close(app->db);
        }
        app->db = NULL;
    }
    if (app->db_path) {
        cwist_free(app->db_path);
        app->db_path = NULL;
    }

    app->db = db;
    app->db_path = cwist_strdup(db_path);
    if (app->db_path && cwist_full_gc_enabled()) cwist_gc_scope_disown(app->db_path);
    app->nuke_enabled = false;
    return err;
#endif
}

/**
 * @brief Enable NUKE DB and fall back to standard SQLite when RAM bootstrap fails.
 * @param app Application being configured.
 * @param db_path On-disk database file to mirror into memory.
 * @param sync_interval_ms Synchronization interval forwarded to NUKE DB.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_app_use_nuke_db(cwist_app *app, const char *db_path, int sync_interval_ms) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !db_path) {
        err.error.err_i16 = -1;
        return err;
    }

#if !defined(CWIST_PLATFORM_HOSTED) || !defined(CWIST_DB)
    (void)sync_interval_ms;
    err.error.err_i16 =
        -1; /* NUKE DB needs native libttak memory, or is compiled out (CWIST_DB=0) */
    return err;
#else
    int nuke_rc = cwist_nuke_init(db_path, sync_interval_ms);
    if (nuke_rc == CWIST_NUKE_ERR_LOW_MEMORY) {
        fprintf(
            stderr,
            "[CWIST] Nuke DB disabled for '%s' (insufficient RAM). Falling back to standard SQLite.\n",
            db_path);
        return cwist_app_use_db(app, db_path);
    } else if (nuke_rc != CWIST_NUKE_OK) {
        err.error.err_i16 = -1;
        return err;
    }

    if (app->db) {
        if (app->nuke_enabled)
            ttak_mem_free(app->db);
        else
            cwist_db_close(app->db);
        app->db = NULL;
    }
    if (app->db_path) {
        cwist_free(app->db_path);
    }

    app->db = (cwist_db *)ttak_mem_alloc_safe(sizeof(cwist_db), __TTAK_UNSAFE_MEM_FOREVER__,
                                              cwist_app_mem_now(), false, false, true, true,
                                              TTAK_MEM_DEFAULT);
    if (!app->db) {
        cwist_nuke_close();
        err.error.err_i16 = -1;
        return err;
    }
    app->db->conn = cwist_nuke_get_db();
    app->db_path = cwist_strdup(db_path);
    if (app->db_path && cwist_full_gc_enabled()) cwist_gc_scope_disown(app->db_path);
    app->nuke_enabled = true;

    err.error.err_i16 = 0;
    return err;
#endif
}

/**
 * @brief Return the active shared database wrapper for the application.
 * @param app Application whose database handle should be queried.
 * @return Database wrapper, or NULL when no database is configured.
 */
cwist_db *cwist_app_get_db(cwist_app *app) {
    if (!app) return NULL;
#if defined(CWIST_PLATFORM_HOSTED) && defined(CWIST_DB)
    if (app->nuke_enabled) {
        app->db->conn = cwist_nuke_get_db();
    }
#endif
    return app->db;
}

cwist_error_t cwist_app_use_db_pool(cwist_app *app, const char *db_path, size_t max_conns) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !db_path || max_conns == 0) {
        err.error.err_i16 = -1;
        return err;
    }
#if !defined(CWIST_PLATFORM_HOSTED) || !defined(CWIST_DB)
    (void)db_path;
    (void)max_conns;
    err.error.err_i16 =
        -1; /* connection pools need native sockets/threads, or are compiled out (CWIST_DB=0) */
    return err;
#else
    if (app->db_pool) {
        cwist_db_pool_destroy((cwist_db_pool_t *)app->db_pool);
    }
    app->db_pool = cwist_db_pool_create(db_path, max_conns);
    if (!app->db_pool) {
        err.error.err_i16 = -1;
        return err;
    }
    err.error.err_i16 = 0;
    return err;
#endif
}

cwist_db_pool_t *cwist_app_get_db_pool(cwist_app *app) {
    if (!app) return NULL;
    /* A detached multiport sub-app uses (but does not own) its root's pool
     * (#999). */
#if defined(CWIST_PLATFORM_HOSTED)
    if (!app->db_pool) {
        cwist_app *root = cwist_app_priv_multiport_root_of(app);
        if (root) return (cwist_db_pool_t *)root->db_pool;
    }
#endif
    return (cwist_db_pool_t *)app->db_pool;
}

cwist_error_t cwist_app_use_redis(cwist_app *app, const char *host, int port, size_t max_conns) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !host || port <= 0 || max_conns == 0) {
        err.error.err_i16 = -1;
        return err;
    }
#if !defined(CWIST_PLATFORM_HOSTED)
    (void)host;
    (void)port;
    (void)max_conns;
    err.error.err_i16 = -1; /* Redis needs native sockets */
    return err;
#else
    if (app->redis_pool) {
        cwist_redis_pool_destroy((cwist_redis_pool_t *)app->redis_pool);
    }
    app->redis_pool = cwist_redis_pool_create(host, port, max_conns);
    if (!app->redis_pool) {
        err.error.err_i16 = -1;
        return err;
    }
    err.error.err_i16 = 0;
    return err;
#endif
}

cwist_redis_pool_t *cwist_app_get_redis_pool(cwist_app *app) {
    if (!app) return NULL;
#if defined(CWIST_PLATFORM_HOSTED)
    if (!app->redis_pool) {
        cwist_app *root = cwist_app_priv_multiport_root_of(app);
        if (root) return (cwist_redis_pool_t *)root->redis_pool;
    }
#endif
    return (cwist_redis_pool_t *)app->redis_pool;
}

cwist_error_t cwist_app_use_scheduler(cwist_app *app, size_t worker_count, size_t queue_capacity) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || worker_count == 0) {
        err.error.err_i16 = -1;
        return err;
    }
#if !defined(CWIST_PLATFORM_HOSTED)
    (void)worker_count;
    (void)queue_capacity;
    err.error.err_i16 = -1; /* worker pools need native threads */
    return err;
#else
    if (app->scheduler) {
        cwist_scheduler_destroy((cwist_scheduler_t *)app->scheduler);
    }
    app->scheduler = cwist_scheduler_create(worker_count, queue_capacity);
    if (!app->scheduler) {
        err.error.err_i16 = -1;
        return err;
    }
    err.error.err_i16 = 0;
    return err;
#endif
}

cwist_scheduler_t *cwist_app_get_scheduler(cwist_app *app) {
    if (!app) return NULL;
    return (cwist_scheduler_t *)app->scheduler;
}

/**
 * @brief Register a filesystem directory to be served beneath a URL prefix.
 * @param app Application being configured.
 * @param url_prefix Request-path prefix such as "/static".
 * @param directory Filesystem directory that backs the mapping.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_app_static(cwist_app *app, const char *url_prefix, const char *directory) {
    return cwist_app_static_with_cache(app, url_prefix, directory, NULL);
}

/**
 * @brief Register a filesystem directory with a custom Cache-Control header.
 * @param app Application being configured.
 * @param url_prefix Request-path prefix such as "/static".
 * @param directory Filesystem directory that backs the mapping.
 * @param cache_control Value for the Cache-Control header (e.g. "public, max-age=86400"),
 *        or NULL for the default "max-age=3600".
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_app_static_with_cache(cwist_app *app, const char *url_prefix,
                                          const char *directory, const char *cache_control) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !url_prefix || !directory) {
        err.error.err_i16 = -1;
        return err;
    }

    char *normalized = cwist_app_priv_normalize_prefix(url_prefix);
    if (!normalized) {
        err.error.err_i16 = -1;
        return err;
    }

    char *resolved = cwist_app_priv_normalize_directory(directory);
    if (!resolved) {
        cwist_free(normalized);
        err.error.err_i16 = -1;
        return err;
    }

    cwist_static_dir *entry = (cwist_static_dir *)cwist_alloc(sizeof(cwist_static_dir));
    if (!entry) {
        cwist_free(normalized);
        cwist_free(resolved);
        err.error.err_i16 = -1;
        return err;
    }

    entry->url_prefix = normalized;
    entry->fs_root = resolved;
    entry->cache_control = cache_control ? cwist_strdup(cache_control) : NULL;
    if (cache_control && !entry->cache_control) {
        cwist_free(normalized);
        cwist_free(resolved);
        cwist_free(entry);
        err.error.err_i16 = -1;
        return err;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(entry);
        cwist_gc_scope_disown(normalized);
        if (entry->cache_control) cwist_gc_scope_disown(entry->cache_control);
    }
    entry->next = app->static_dirs;
    app->static_dirs = entry;

    err.error.err_i16 = 0;
    return err;
}


#include <cwist/sys/metrics/metrics.h>

static void cwist_metrics_route_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_metrics_serve_http(res);
}

void cwist_app_enable_metrics(cwist_app *app) {
    if (!app) return;
    cwist_app_get(app, "/metrics", cwist_metrics_route_handler);
}

static void cwist_healthz_route_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_app_healthz(res);
}

static void cwist_liveness_route_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    if (!res) return;
    cwist_error_t err = cwist_sstring_assign(res->body, "{\"status\":\"alive\"}");
    if (!cwist_error_is_ok(&err)) {
        cwist_error_dispose(&err);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_error_dispose(&err);

    err = cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    if (!cwist_error_is_ok(&err)) {
        cwist_error_dispose(&err);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_error_dispose(&err);

    res->status_code = CWIST_HTTP_OK;
}

static void cwist_readiness_route_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_app_healthz(res);
}

void cwist_app_enable_healthz(cwist_app *app) {
    if (!app) return;
    cwist_app_get(app, "/healthz", cwist_healthz_route_handler);
    cwist_app_get(app, "/live", cwist_liveness_route_handler);
    cwist_app_get(app, "/ready", cwist_readiness_route_handler);
}


typedef struct {
    char *json_path;
} cwist_swagger_ctx_t;

static void cwist_swagger_ctx_destroy(void *ctx) {
    cwist_swagger_ctx_t *sctx = (cwist_swagger_ctx_t *)ctx;
    if (!sctx) return;
    cwist_free(sctx->json_path);
    cwist_free(sctx);
}

static void cwist_swagger_html_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    static const char html[] =
        "<!DOCTYPE html>\n<html>\n<head>\n"
        "<title>CWIST Swagger UI</title>\n"
        "<link rel=\"stylesheet\" "
        "href=\"https://unpkg.com/swagger-ui-dist@5.17.14/swagger-ui.css\" "
        "crossorigin=\"anonymous\" referrerpolicy=\"no-referrer\" />\n"
        "</head>\n<body>\n"
        "<div id=\"swagger-ui\"></div>\n"
        "<script src=\"https://unpkg.com/swagger-ui-dist@5.17.14/swagger-ui-bundle.js\" "
        "crossorigin=\"anonymous\" referrerpolicy=\"no-referrer\"></script>\n"
        "<script>\n"
        "window.onload = () => {\n"
        "  SwaggerUIBundle({\n"
        "    url: '/openapi.json',\n"
        "    dom_id: '#swagger-ui',\n"
        "  });\n"
        "};\n"
        "</script>\n"
        "</body>\n</html>\n";
    cwist_error_t body_err = cwist_sstring_assign(res->body, (char *)html);
    if (!cwist_error_is_ok(&body_err)) {
        cwist_error_dispose(&body_err);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_error_dispose(&body_err);
    cwist_error_t header_err =
        cwist_http_header_add(&res->headers, "Content-Type", "text/html; charset=utf-8");
    if (!cwist_error_is_ok(&header_err)) {
        cwist_error_dispose(&header_err);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_error_dispose(&header_err);
    res->status_code = CWIST_HTTP_OK;
}

static void cwist_swagger_json_handler(void *user_ctx, cwist_http_request *req,
                                       cwist_http_response *res) {
    (void)req;
    const cwist_swagger_ctx_t *sctx = (const cwist_swagger_ctx_t *)user_ctx;
    const char *path = (sctx && sctx->json_path) ? sctx->json_path : "openapi.json";
    FILE *f = fopen(path, "rb");
    if (!f) {
        res->status_code = 404;
        cwist_sstring_assign(res->body, (char *)"{\"error\":\"openapi.json not found\"}");
        cwist_http_header_add(&res->headers, "Content-Type", "application/json");
        return;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        goto server_error;
    }
    long sz = ftell(f);
    if (sz < 0 || (unsigned long)sz > (unsigned long)SIZE_MAX - 1 ||
        fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        goto server_error;
    }
    char *buf = (char *)cwist_alloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        goto server_error;
    }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (rd != (size_t)sz) {
        cwist_free(buf);
        goto server_error;
    }
    buf[rd] = '\0';
    cwist_error_t body_err = cwist_sstring_assign(res->body, buf);
    cwist_free(buf);
    if (!cwist_error_is_ok(&body_err)) {
        cwist_error_dispose(&body_err);
        goto server_error;
    }
    cwist_error_dispose(&body_err);
    cwist_error_t header_err = cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    if (!cwist_error_is_ok(&header_err)) {
        cwist_error_dispose(&header_err);
        goto server_error;
    }
    cwist_error_dispose(&header_err);
    return;

server_error:
    res->status_code = CWIST_HTTP_INTERNAL_ERROR;
}

void cwist_app_enable_swagger(cwist_app *app, const char *mount_path,
                              const char *openapi_json_path) {
    if (!app) return;
    if (openapi_json_path && strnlen(openapi_json_path, PATH_MAX) >= PATH_MAX) {
        fprintf(stderr, "[CWIST] Swagger openapi_json_path exceeds PATH_MAX.\n");
        return;
    }
    const char *mp = mount_path ? mount_path : "/docs";
    cwist_app_get(app, mp, cwist_swagger_html_handler);

    /* Preserve an existing /openapi.json route (e.g. from cwist_app_enable_openapi()). */
    if (cwist_app_priv_route_table_lookup(app->router, CWIST_HTTP_GET, "/openapi.json") != NULL) {
        return;
    }
    if (!openapi_json_path) {
        /* When no static spec path is given, reuse the dynamic OpenAPI handler. */
        cwist_app_enable_openapi(app, "/openapi.json", NULL);
        return;
    }

    cwist_swagger_ctx_t *sctx = (cwist_swagger_ctx_t *)cwist_alloc(sizeof(*sctx));
    if (!sctx) return;
    sctx->json_path = cwist_strdup(openapi_json_path);
    if (!sctx->json_path) {
        cwist_free(sctx);
        return;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(sctx);
        cwist_gc_scope_disown(sctx->json_path);
    }
    /* cwist_app_get_ex() invokes cwist_swagger_ctx_destroy() on failure. */
    cwist_error_t err = cwist_app_get_ex(app, "/openapi.json", cwist_swagger_json_handler, sctx,
                                         cwist_swagger_ctx_destroy);
    cwist_error_dispose(&err);
}
