#ifndef CWIST_APP_INTERNAL_H
#define CWIST_APP_INTERNAL_H

/* Internal declarations shared across src/sys/app/app*.c.
 * Amalgamation-safe: every cross-TU symbol is prefixed with cwist_app_priv_. */

#include "assets_internal.h"
#include "../file_confine.h"
#include "routes_internal.h"
#include "app_route_internal.h"
#include "shutdown_internal.h"
#include <cwist/sys/app/app.h>
#include <cwist/net/http/http.h>
#include <cwist/net/http/https.h>
#include <cwist/net/http/http3.h>
#include "../../net/websocket/ws_async_internal.h"
#include <ttak/mem/mem.h>
#include <ttak/timing/timing.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define CWIST_ROUTE_BUCKETS 127
#define CWIST_STATIC_RETIRE_NS TT_SECOND(5)

#if defined(CWIST_PLATFORM_HOSTED)
/**
 * @brief Read the current libttak tick count used for static-file retirement deadlines.
 * @return Monotonic tick value compatible with libttak memory APIs.
 */
static inline uint64_t cwist_app_mem_now(void) {
    return ttak_get_tick_count();
}
#endif

#if defined(CWIST_PLATFORM_HOSTED)
/* The static-file memory cache rides on libttak's mem tree and a watcher
 * thread; WASM hosts get neither (cwist_prepare_static() always declines). */
/* Private state behind the public cwist_fix_server_mem (#1576). The public
 * struct is the first member, so app->mem_manager still points at it and
 * its layout is unchanged. last_use[i] is the LRU stamp of files[i]; both
 * arrays move together. All of it is guarded by mem->lock. */
typedef struct {
    cwist_fix_server_mem pub;
    uint64_t *last_use;
    uint64_t use_clock;
} cwist_static_cache_t;

static inline cwist_static_cache_t *cwist_static_cache_of(cwist_fix_server_mem *mem) {
    return (cwist_static_cache_t *)mem;
}

#endif /* CWIST_PLATFORM_HOSTED */

typedef struct cwist_route_entry {
    char *path;
    size_t path_len;  ///< Cached strlen(path); immutable after insert.
    char *name;
    bool has_params;
    cwist_http_method_t method;
    cwist_handler_func handler;
    cwist_handler_ex_func handler_ex; ///< Set instead of handler by the _ex routes.
    void *user_ctx;                   ///< Passed to handler_ex.
    /** Releases user_ctx; NULL when this entry does not own it (caller-owned,
     *  or a multiport clone sharing the root app's context). */
    cwist_handler_ctx_destroy_func ctx_destroy;
    cwist_ws_handler_func ws_handler;
    cwist_ws_handler_ex_func ws_handler_ex; ///< Set instead of ws_handler; called with user_ctx.
    cwist_ws_on_message_t ws_async_on_message;
    cwist_ws_on_open_t ws_async_on_open;
    cwist_ws_on_close_t ws_async_on_close;
    void *ws_async_user_data;
    size_t ws_async_max_message_bytes;
    /** Subprotocol an async route requires and answers with (a string
     *  with static storage), or NULL. */
    const char *ws_async_subprotocol;
    /** Origin list and deflate switch of a WebSocket route, or NULL for the
     *  defaults (#1573, #1587). */
    struct cwist_ws_route_policy *ws_policy;
    bool ws_policy_owned; ///< False in multiport clones, which share it.
    cwist_endpoint_opt_t opts;
    struct cwist_route_entry *next;
} cwist_route_entry;

typedef struct cwist_ws_route_policy {
    char **origins; ///< Copied allow-list; NULL when has_origins is false.
    size_t origin_count;
    bool has_origins;
    bool no_deflate;
} cwist_ws_route_policy;

/** Handler half of a route registration: exactly one of handler, handler_ex,
 *  ws_handler, ws_handler_ex or ws_async_on_message is set. user_ctx and
 *  ctx_destroy belong to handler_ex, ws_handler_ex or the async callbacks. */
typedef struct {
    cwist_handler_func handler;
    cwist_handler_ex_func handler_ex;
    void *user_ctx;
    cwist_handler_ctx_destroy_func ctx_destroy;
    cwist_ws_handler_func ws_handler;
    cwist_ws_handler_ex_func ws_handler_ex;
    /** Async WebSocket route: on_message set, the hooks optional. Its
     *  callbacks receive user_ctx, which ctx_destroy releases when set. */
    cwist_ws_on_message_t ws_async_on_message;
    cwist_ws_on_open_t ws_async_on_open;
    cwist_ws_on_close_t ws_async_on_close;
    size_t ws_async_max_message_bytes;
    const char *ws_async_subprotocol;
    /** Shared (not owned) WebSocket policy, for multiport clones. */
    cwist_ws_route_policy *ws_policy;
} cwist_route_target;

/** Context-carrying error handler. cwist_app and cwist_error_handler_entry
 *  are public structs with a frozen layout, so these live in the app's
 *  (opaque) route table instead. */
typedef struct cwist_error_handler_ex_entry {
    bool global; ///< Global handler; status_code is then unused.
    cwist_http_status_t status_code;
    cwist_error_handler_ex_func handler;
    void *user_ctx;
    cwist_handler_ctx_destroy_func destroy; ///< NULL when not owned (multiport clone).
    struct cwist_error_handler_ex_entry *next;
} cwist_error_handler_ex_entry;

struct cwist_route_table {
    size_t bucket_count;
    cwist_route_entry **buckets;
    cwist_route_entry *param_routes;
    cwist_error_handler_ex_entry *error_ex;
};

struct cwist_static_dir {
    char *url_prefix;
    char *fs_root;
    char *cache_control;
    struct cwist_static_dir *next;
};

typedef struct {
    cwist_middleware_node *current_mw_node;
    cwist_handler_func final_handler;
    void *handler_data;
} mw_executor_ctx;

typedef struct {
    cwist_static_dir *mapping;
    const char *relative_ptr;
    bool use_index;
} cwist_static_request_info;

/* --- Cross-file internal declarations --- */

/* app.c */
bool cwist_app_priv_run_error_handler(cwist_app *app, cwist_http_request *req,
                                      cwist_http_response *res, cwist_http_status_t status);
bool cwist_app_priv_config_has_null_middleware(const cwist_app *app);
#if defined(CWIST_PLATFORM_HOSTED)
void cwist_app_priv_refresh_https_request_handler(cwist_app *app);
int cwist_app_priv_apply_pqc_to_http3_ctx(const cwist_app *app, cwist_http3_context *ctx);
#endif

/* app_static_mem.c */
bool cwist_app_priv_prepare_static(cwist_app *app, cwist_http_request *req,
                                   cwist_static_request_info *info);
char *cwist_app_priv_normalize_prefix(const char *prefix);
char *cwist_app_priv_normalize_directory(const char *directory);
#if defined(CWIST_PLATFORM_HOSTED)
void cwist_app_priv_static_handler(cwist_http_request *req, cwist_http_response *res);
void cwist_app_priv_mem_init(cwist_app *app);
void *cwist_app_priv_mem_watcher(void *arg);
#endif

/* app_routes.c */
cwist_route_table *cwist_app_priv_route_table_create(void);
void cwist_app_priv_route_table_destroy(cwist_route_table *table);
cwist_route_entry *cwist_app_priv_route_table_lookup(cwist_route_table *table,
                                                     cwist_http_method_t method, const char *path);
void cwist_app_priv_error_ex_remove(cwist_route_table *table, bool global,
                                    cwist_http_status_t status);
cwist_error_handler_ex_entry *cwist_app_priv_error_ex_find(const cwist_route_table *table,
                                                           bool global,
                                                           cwist_http_status_t status);
bool cwist_app_priv_error_ex_put(cwist_route_table *table, bool global, cwist_http_status_t status,
                                 cwist_error_handler_ex_func handler, void *user_ctx,
                                 cwist_handler_ctx_destroy_func destroy);
void cwist_app_priv_internal_route_handler(cwist_app *app, cwist_http_request *req,
                                           cwist_http_response *res);
#if defined(CWIST_WS) && defined(CWIST_PLATFORM_HOSTED)
extern _Thread_local bool cwist_app_priv_ws_send_deferred;
void cwist_app_priv_ws_blocking_reap(cwist_app *app, bool shutdown_all);
#endif
#if defined(CWIST_PLATFORM_HOSTED)
cwist_route_table *cwist_app_priv_route_table_clone(cwist_route_table *src);
#endif

/* app_multiport.c */
#if defined(CWIST_PLATFORM_HOSTED)
extern _Thread_local _Atomic int *cwist_app_priv_tls_tracked_fd;
extern _Thread_local pthread_mutex_t *cwist_app_priv_tls_tracked_fd_mu;
void cwist_app_priv_static_ssl_http1_handler(cwist_https_connection *conn, void *ctx);
void cwist_app_priv_static_ssl_http2_handler(cwist_https_connection *conn, void *ctx);
void cwist_app_priv_multiport_destroy_owned_subapps(cwist_app *root);
void cwist_app_priv_multiport_unlink_app(cwist_app *app);
cwist_app *cwist_app_priv_multiport_root_of(cwist_app *app);
#endif
#ifndef CWIST_PLATFORM_NO_SOCKETS
void cwist_app_priv_tracked_fd_detach(_Atomic int *tracked_fd, pthread_mutex_t *tracked_fd_mu);
bool cwist_app_priv_tracked_fd_attach(_Atomic int *tracked_fd, pthread_mutex_t *tracked_fd_mu,
                                      int client_fd);
#endif

#endif /* CWIST_APP_INTERNAL_H */
