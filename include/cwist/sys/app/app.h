/**
 * @file app.h
 * @brief Core Application Structure and Lifecycle Management.
 */

#ifndef __CWIST_APP_H__
#define __CWIST_APP_H__

#include <cwist/net/http/http.h>
#include <cwist/net/http/https.h>
#include <cwist/core/db/sql.h>
#include <cwist/core/db/pool.h>
#include <cwist/net/redis/cwist_redis.h>
#include <cwist/net/grpc/grpc.h>
#include <cwist/sys/job/scheduler.h>
#include <cwist/sys/err/cwist_err.h>
#include <cwist/core/macros.h>
#include <cwist/sys/app/big_dumb_reply.h>
#include <ttak/mem_tree/mem_tree.h>

#include <cwist/net/websocket/websocket.h>
#include <cwist/net/websocket/websocket_async.h>

/* Forward declaration for auto-mounted RDBMS runtime */
struct cwist_rdbms_runtime;

/**
 * @brief Function pointer type for HTTP route handlers.
 * @param req Pointer to the HTTP request object.
 * @param res Pointer to the HTTP response object.
 */
typedef void (*cwist_handler_func)(cwist_http_request *req, cwist_http_response *res);

/**
 * @brief Route handler that also receives the context it was registered with.
 *
 * Registered through the `_ex` routing functions (cwist_app_get_ex() and
 * friends). @p user_ctx comes first, matching cwist_http2_request_handler_func.
 * @param user_ctx The pointer passed at registration.
 * @param req Pointer to the HTTP request object.
 * @param res Pointer to the HTTP response object.
 */
typedef void (*cwist_handler_ex_func)(void *user_ctx, cwist_http_request *req,
                                      cwist_http_response *res);

/**
 * @brief Releases a route's user context once the route no longer needs it.
 * @param user_ctx The pointer passed at registration.
 */
typedef void (*cwist_handler_ctx_destroy_func)(void *user_ctx);

/**
 * @brief Function pointer type for WebSocket handlers.
 * @param ws Pointer to the WebSocket context.
 */
typedef void (*cwist_ws_handler_func)(cwist_websocket *ws);

/**
 * @brief Function pointer type for error handlers.
 */
typedef void (*cwist_error_handler_func)(cwist_http_request *req, cwist_http_response *res,
                                         cwist_http_status_t status);

/**
 * @brief WebSocket handler that also receives the context it was registered with.
 *
 * Registered through cwist_app_ws_ex() and cwist_app_ws_opt_ex(). @p user_ctx
 * comes first, matching cwist_handler_ex_func.
 * @param user_ctx The pointer passed at registration.
 * @param ws Pointer to the WebSocket context.
 */
typedef void (*cwist_ws_handler_ex_func)(void *user_ctx, cwist_websocket *ws);

/**
 * @brief Error handler that also receives the context it was registered with.
 *
 * Registered through cwist_app_set_error_handler_ex() and
 * cwist_app_register_error_handler_ex().
 * @param user_ctx The pointer passed at registration.
 * @param req Request that produced the error.
 * @param res Response to fill in.
 * @param status Status code being reported.
 */
typedef void (*cwist_error_handler_ex_func)(void *user_ctx, cwist_http_request *req,
                                            cwist_http_response *res,
                                            cwist_http_status_t status);

/**
 * @brief Callback function type for handling WebTransport sessions over HTTP/3.
 *
 * @param req    Parsed HTTP request object (CONNECT with :protocol=webtransport).
 * @param res    HTTP response object to be populated (e.g., 200 OK to accept).
 * @param stream Opaque CWIST WebTransport session handle.
 */
typedef void (*cwist_webtransport_handler_func)(cwist_http_request *req, cwist_http_response *res,
                                                void *stream);

typedef struct cwist_error_handler_entry {
    cwist_http_status_t status_code;
    cwist_error_handler_func handler;
    struct cwist_error_handler_entry *next;
} cwist_error_handler_entry;

/** @brief RDBMS provider auto-detection result */
typedef enum cwist_rdbms_provider {
    CWIST_RDBMS_NONE = 0,
    CWIST_RDBMS_POSTGRES,
    CWIST_RDBMS_MYSQL,
    CWIST_RDBMS_MARIADB,
    CWIST_RDBMS_ORACLE,
    CWIST_RDBMS_MSSQL,
} cwist_rdbms_provider_t;

/**
 * @brief Get the human-readable display name for an RDBMS provider.
 * @param provider Provider enum value.
 * @return Display name string (e.g. "PostgreSQL", "MySQL", "OracleDB", "MS-SQL").
 */
const char *cwist_rdbms_provider_name(cwist_rdbms_provider_t provider);

/** @brief Mounted RDBMS runtime state */
typedef struct cwist_rdbms_runtime {
    cwist_rdbms_provider_t provider; /**< Detected provider */
    int port;                        /**< Target TCP port */
    char *host;                      /**< Target host (owned) */
    bool ready;                      /**< True when runtime is usable */
} cwist_rdbms_runtime;

/**
 * @brief Probe a TCP port for an RDBMS wire protocol.
 * @param port TCP port to probe.
 * @return Detected provider, or CWIST_RDBMS_UNKNOWN.
 */
cwist_rdbms_provider_t cwist_rdbms_probe_port(int port);

/**
 * @brief Mount an RDBMS runtime for the given provider and port.
 * @param app      Application context.
 * @param provider Detected provider.
 * @param port     Target port.
 * @return true on success, false on failure.
 */
bool cwist_rdbms_mount_runtime(cwist_app *app, cwist_rdbms_provider_t provider, int port);

/**
 * @brief Middleware type that receives req/res pair and the next stage in the chain.
 */
typedef void (*cwist_middleware_func)(cwist_http_request *req, cwist_http_response *res,
                                      cwist_handler_func next);

/**
 * @brief Extended middleware type that also receives a user context.
 *
 * This is the target type for language bindings that need to pass a closure
 * and its destructor through the C middleware chain.
 */
typedef void (*cwist_middleware_func_ex)(cwist_http_request *req, cwist_http_response *res,
                                          cwist_handler_func next, void *user_ctx);

/** @brief Destructor for a middleware user context. */
typedef void (*cwist_middleware_ctx_destroy_func)(void *user_ctx);

typedef void (*cwist_https_request_handler_func)(cwist_https_connection *conn, void *ctx);

/**
 * @brief Linked list node for middleware chain.
 */
typedef struct cwist_middleware_node {
    cwist_middleware_func func;
    cwist_middleware_func_ex func_ex;
    void *user_ctx;
    cwist_middleware_ctx_destroy_func destroy;
    bool is_ex;
    struct cwist_middleware_node *next;
} cwist_middleware_node;

typedef struct cwist_route_table cwist_route_table;
typedef struct cwist_static_dir cwist_static_dir;
typedef struct cwist_config cwist_config;
typedef struct cwist_logger cwist_logger;

/**
 * @brief Main Application Context.
 *
 * Manages routing, middleware, database connections, memory pools,
 * and caching strategies (BDR).
 */
typedef struct cwist_app {
    int port;
    bool use_ssl;
    bool use_http2;   ///< Cleartext HTTP/2 (h2c)
    bool use_http3;   ///< Ephemeral (Zero-config) HTTP/3
    bool use_https2;  ///< TLS HTTP/2 (h2)
    bool use_https3;  ///< TLS HTTP/3
    char *cert_path;
    char *key_path;
    cwist_https_request_handler_func https_request_handler;

    cwist_middleware_node *middlewares; ///< Head of the middleware chain.

    cwist_route_table *router; ///< Router definition.
    cwist_static_dir *static_dirs; ///< Static directory mappings.

    cwist_error_handler_func error_handler; ///< Global fallback error handler.
    cwist_error_handler_entry *error_handlers; ///< Per-status-code error handlers.

    struct cwist_config *config; ///< Application configuration.
    struct cwist_logger *logger; ///< Application logger.

    cwist_https_context *ssl_ctx; ///< SSL context when TLS is enabled.
    struct cwist_http3_context *h3_ctx; ///< HTTP/3 QUIC Context.
    cwist_db *db; ///< Shared database handle.
    char *db_path; ///< Database path (if set).
    bool nuke_enabled; ///< True when NUKE DB integration is active.

    /** @brief Max memory space for static file pool (0 = auto-detected * 2) */
    size_t max_mem_space;
    /** @brief Memory manager for static asset caching and hot-reloading */
    struct cwist_fix_server_mem *mem_manager;

    /** @brief Big Dumb Reply context for auto-caching high-latency endpoints */
    cwist_bdr_t *bdr_ctx;

    /** @brief Mounted RDBMS runtime (auto-detected PostgreSQL/MySQL/MariaDB) */
    struct cwist_rdbms_runtime *rdbms;

    /** @brief PQC Layer enabled flag */
    bool pqc_layer_enabled;
    /** @brief Explicit TLS groups override (NULL = automatic) */
    char *tls_groups;

    /** @brief WebTransport session handler */
    cwist_webtransport_handler_func wt_handler;

    /** @brief Session signing secret (HMAC-SHA256). */
    char *session_secret;
    /** @brief Session cookie name. */
    char *session_name;
    /** @brief Session cookie max-age in seconds. */
    int session_max_age;

    /** @brief Database connection pool (when enabled). */
    void *db_pool;

    /** @brief Redis connection pool (when enabled). */
    void *redis_pool;

    /** @brief Background job scheduler (when enabled). */
    void *scheduler;

    /** @brief Unary gRPC route registry. */
    void *grpc_routes;

    /** @brief Content-hashed in-memory assets (see <cwist/sys/app/assets.h>). */
    void *assets;
} cwist_app;

/** --- Memory Management --- */

/**
 * @brief Represents a file loaded into the fixed memory pool.
 */
typedef struct cwist_file_t {
    char *path;       ///< Relative path (URL path)
    char *fs_path;    ///< Full filesystem path
    void *data;       ///< Pointer to memory-tracked file contents
    size_t size;      ///< Size of the file in bytes
    time_t last_mod;  ///< Last modification time
    char etag[40];          ///< Precomputed ETag for conditional requests
    char last_mod_hdr[30];  ///< Precomputed HTTP-date (29 chars + NUL)
    ttak_mem_node_t *node; ///< Tracking node for libttak lifecycle
} cwist_file_t;

/**
 * @brief Fixed Server Memory Manager.
 *
 * Pre-allocates a large contiguous block of memory to serve static files
 * via Zero-Copy pointer passing. Supports hot-reloading on file change.
 */
typedef struct cwist_fix_server_mem {
    size_t total_capacity;     ///< Total capacity (defaults to sum of files * 2)
    size_t current_used;       ///< Bytes accounted for by active files

    cwist_file_t *files;       ///< Array of tracked files
    size_t file_count;
    size_t files_capacity;     ///< Capacity of the files array

    uint64_t retire_grace_ns;  ///< Delay before recycling replaced buffers
    ttak_mem_tree_t file_tree; ///< Lifetime tracking tree for file buffers

    pthread_mutex_t lock;
    pthread_t watcher_thread;
    bool watcher_running;
    int check_interval_ms;
} cwist_fix_server_mem;

/** --- API --- */

/**
 * @brief Creates a new CWIST application instance.
 * @return Pointer to the allocated app, or NULL on failure.
 */
cwist_app *cwist_app_create(void);

/**
 * @brief Enables embedded Swagger UI interactive documentation page.
 * @param app Pointer to the app.
 * @param mount_path URL route path to serve Swagger UI (e.g. "/swagger" or "/docs").
 * @param openapi_json_path Path to the generated openapi.json file on disk.
 */
void cwist_app_enable_swagger(cwist_app *app, const char *mount_path,
                              const char *openapi_json_path);

/**
 * @brief Destroys the application and frees all resources.
 * @param app Pointer to the app to destroy.
 */
void cwist_app_destroy(cwist_app *app);

/**
 * @brief Sets the maximum memory space for the static file pool.
 * @param app Pointer to the app.
 * @param size Size in bytes (Use macros like CWIST_MIB(64)).
 */
void cwist_app_set_max_memspace(cwist_app *app, size_t size);

/** @name Middleware */
/** @{ */
/**
 * @brief Append @p mw to the middleware chain.
 *
 * A NULL @p mw (for example a middleware factory that failed) is treated as a
 * fatal configuration error: it is logged, every request through @p app is
 * answered with 500, and cwist_app_listen()/cwist_app_listen_ex()/
 * cwist_app_multiport() refuse to start. Without this a failed
 * cwist_mw_jwt_auth() would silently leave routes unauthenticated.
 *
 * The chain runs for routes, assets and static files, and also for the
 * 400, 404 and 405 answers CWIST gives when nothing serves the request, so
 * access logs, request IDs, metrics, rate limits and CORS preflights see
 * those too. Requests the HTTP parser rejects before a request exists (a
 * malformed request line or header, a query with an invalid escape) are
 * answered without running it.
 */
void cwist_app_use(cwist_app *app, cwist_middleware_func mw);

/**
 * @brief Append an extended middleware to the application chain.
 *
 * Exactly one of @p mw or @p mw_ex must be non-NULL.  The user context is
 * passed to @p mw_ex on every invocation; @p destroy is called once when the
 * application is destroyed or, if registration fails, before this returns.
 * Multiport sub-apps share the context without owning it.
 *
 * @param app     Application context.
 * @param mw      Legacy middleware function (may be NULL if @p mw_ex is set).
 * @param mw_ex   Extended middleware function with user context (may be NULL if @p mw is set).
 * @param user_ctx Opaque context for @p mw_ex.
 * @param destroy  Destructor for @p user_ctx.
 * @return INT16 0 on success; INT16 -1 when @p app is NULL, not exactly one
 *         of @p mw and @p mw_ex is set, or the node could not be allocated.
 */
cwist_error_t cwist_app_use_ex(cwist_app *app, cwist_middleware_func mw,
                               cwist_middleware_func_ex mw_ex, void *user_ctx,
                               cwist_middleware_ctx_destroy_func destroy);
/** @} */

/** @name Error Handling Configuration */
/** @{ */
void cwist_app_set_error_handler(cwist_app *app, cwist_error_handler_func handler);
void cwist_app_register_error_handler(cwist_app *app, cwist_http_status_t status,
                                      cwist_error_handler_func handler);

/**
 * @brief Install the global error handler with a user context.
 *
 * Context-carrying form of cwist_app_set_error_handler(). The handler runs
 * for the framework-generated errors (400 for an unusable request target,
 * 404, 405) when no per-status handler matches. It replaces any global
 * handler installed before, by either function; a replaced context is
 * released with its destructor. A later cwist_app_set_error_handler() call
 * (or a direct assignment to cwist_app.error_handler) takes precedence over
 * this one.
 *
 * Ownership of @p user_ctx passes to the app. When @p destroy is not NULL it
 * runs exactly once with @p user_ctx: when the app is destroyed, when the
 * global handler is replaced, or immediately if the call fails. Multiport
 * sub-apps share the context without owning it.
 *
 * @param app Application being configured.
 * @param handler Handler to install; NULL removes the context-carrying
 *        global handler (and releases its context).
 * @param user_ctx Opaque pointer passed to @p handler (may be NULL).
 * @param destroy Optional destructor for @p user_ctx.
 * @return INT16 0 on success; INT16 -1 when @p app is NULL or memory ran out.
 */
cwist_error_t cwist_app_set_error_handler_ex(cwist_app *app, cwist_error_handler_ex_func handler,
                                             void *user_ctx,
                                             cwist_handler_ctx_destroy_func destroy);

/**
 * @brief Install an error handler for one status code with a user context.
 *
 * Context-carrying form of cwist_app_register_error_handler(). It replaces
 * any handler registered for @p status before, by either function; a replaced
 * context is released with its destructor. Per-status handlers take
 * precedence over the global one. Ownership of @p user_ctx follows the rules
 * of cwist_app_set_error_handler_ex().
 *
 * @param app Application being configured.
 * @param status Status code the handler is for.
 * @param handler Handler to install (must not be NULL).
 * @param user_ctx Opaque pointer passed to @p handler (may be NULL).
 * @param destroy Optional destructor for @p user_ctx.
 * @return INT16 0 on success; INT16 -1 when @p app or @p handler is NULL or
 *         memory ran out.
 */
cwist_error_t cwist_app_register_error_handler_ex(cwist_app *app, cwist_http_status_t status,
                                                  cwist_error_handler_ex_func handler,
                                                  void *user_ctx,
                                                  cwist_handler_ctx_destroy_func destroy);
/** @} */

/**
 * @brief Configures the Big Dumb Reply guardrails.
 * @param app Target app.
 * @param max_bytes Maximum bytes to keep in RAM (0 = keep default).
 * @param max_entry_age_sec Retire cached replies older than this (<=0 keeps default).
 * @param revalidate_hits Force refresh after this many hits (0 = keep default).
 */
void cwist_app_configure_bdr(cwist_app *app, size_t max_bytes, time_t max_entry_age_sec,
                             uint64_t revalidate_hits);

cwist_error_t cwist_app_use_https(cwist_app *app, const char *cert_path, const char *key_path);

/**
 * @brief Hot-reload the TLS certificate chain and key without restarting the
 *        listener.
 *
 * Builds and validates a new SSL_CTX from @p cert_path/@p key_path and swaps
 * it into the application's live HTTPS context (and the HTTP/3 context when
 * HTTPS/3 is enabled): established connections and in-progress handshakes
 * finish on the old certificate, new handshakes present the new one. The
 * shared session-ticket key (STEK) is carried over, so session resumption
 * survives the reload; see docs/decisions/0002-tls-hot-reload.md.
 *
 * Safe to call from any thread while the app is serving. In the pre-fork
 * multi-worker model (CWIST_WORKERS > 1) each worker process holds its own
 * copy of the context, so call it in every worker (e.g. from a SIGHUP
 * handler installed in each process).
 *
 * @param app Application configured with cwist_app_use_https().
 * @param cert_path Path to the new PEM certificate chain.
 * @param key_path Path to the new PEM private key.
 * @return err.error.err_i16 == 0 on success; on failure the previous
 *         certificate keeps serving and the stored paths stay unchanged.
 */
cwist_error_t cwist_app_reload_tls(cwist_app *app, const char *cert_path, const char *key_path);
cwist_error_t cwist_app_use_https2(cwist_app *app, bool enabled);
cwist_error_t cwist_app_use_https3(cwist_app *app, bool enabled);

/**
 * @brief Enable HTTP/2 cleartext (h2c) over standard TCP.
 * @param app Application context.
 * @param enabled True to enable h2c.
 * @return cwist_error_t Status.
 */
cwist_error_t cwist_app_use_http2(cwist_app *app, bool enabled);

/**
 * @brief Enable HTTP/3 (QUIC) without manual SSL configuration.
 * Auto-generates an ephemeral self-signed certificate internally.
 * @param app Application context.
 * @param enabled True to enable zero-config HTTP/3.
 * @return cwist_error_t Status.
 */
cwist_error_t cwist_app_use_http3(cwist_app *app, bool enabled);

/**
 * @brief The HTTP/3 server context of an application.
 *
 * Gives code that treats cwist_app as opaque the context behind the
 * `h3_ctx` field, for the http3.h configuration calls the app has no
 * wrapper for (datagrams, server push, 0-RTT).
 *
 * Ownership and lifetime: borrowed; the app owns the context. It exists
 * from the call that enabled HTTP/3 (cwist_app_use_http3() or
 * cwist_app_use_https3()), not only once the listener runs, and it is
 * destroyed by cwist_app_destroy(). Every later cwist_app_use_http3(),
 * cwist_app_use_https3() or cwist_app_use_https() call destroys it and
 * creates a new one, so fetch the pointer after the last of those calls
 * and do not keep it across them. Never pass it to
 * cwist_http3_destroy_context() or cwist_http3_server_loop().
 *
 * What may be called on it, and from which thread:
 * - Before cwist_app_listen(), on the thread that configures the app: the
 *   setters cwist_http3_set_early_data(), cwist_http3_set_early_data_guard(),
 *   cwist_http3_set_push_enabled(), cwist_http3_set_datagram_enabled(),
 *   cwist_http3_set_datagram_callback(),
 *   cwist_http3_set_datagram_conn_callback() and
 *   cwist_webtransport_set_new_stream_handler(). They write plain fields
 *   that the server loop reads without synchronization, some of them only
 *   when it starts, so do not call them while the app is listening.
 *   cwist_app_use_webtransport() sets the WebTransport handler.
 * - While the app is listening, from any thread:
 *   cwist_http3_reload_context(), which cwist_app_reload_tls() also calls.
 * - After cwist_app_listen() returned: cwist_http3_last_close_error().
 *
 * cwist_app_listen() forks worker processes, and each worker serves its own
 * copy of the context; a multiport listener (cwist_app_multiport())
 * serves a separate context that copies these settings when it starts.
 * State the loop writes, such as the last close error, is therefore only
 * visible in the process that served the connection.
 *
 * @param app Application.
 * @return The context, or NULL when @p app is NULL, HTTP/3 is not enabled
 *         on it, its context could not be created, or HTTP/3 is compiled
 *         out (CWIST_HTTP3=0).
 */
struct cwist_http3_context *cwist_app_http3_context(cwist_app *app);

/**
 * @brief Enable WebTransport over HTTP/3 on the application.
 *
 * This registers a WebTransport session handler.  The application must
 * also enable HTTP/3 (via cwist_app_use_http3 or cwist_app_use_https3)
 * for WebTransport to function.
 *
 * @param app     Application context.
 * @param handler WebTransport session handler.
 */
void cwist_app_use_webtransport(cwist_app *app, cwist_webtransport_handler_func handler);

/**
 * @brief Enable Post-Quantum Cryptography (PQC) hybrid key exchange layer.
 * @param app Application context.
 * @param enabled True to enable PQC hybrid TLS groups and force TLS 1.3.
 */
void cwist_app_use_pqc_layer(cwist_app *app, bool enabled);

/**
 * @brief Override TLS groups explicitly.
 * @param app Application context.
 * @param groups Colon-separated group list (e.g., "X25519MLKEM768:X25519:P-256").
 *        Pass NULL to reset to automatic selection.
 */
void cwist_app_set_tls_groups(cwist_app *app, const char *groups);

cwist_error_t cwist_app_use_db(cwist_app *app, const char *db_path);
cwist_error_t cwist_app_use_nuke_db(cwist_app *app, const char *db_path, int sync_interval_ms);
cwist_db *cwist_app_get_db(cwist_app *app);

/**
 * @brief Open a SQLite connection pool and attach it to the application.
 * @param app       Application context.
 * @param db_path   SQLite database path (or ":memory:").
 * @param max_conns Maximum number of connections in the pool (>= 1).
 */
cwist_error_t cwist_app_use_db_pool(cwist_app *app, const char *db_path, size_t max_conns);

/**
 * @brief Return the application's database connection pool.
 */
cwist_db_pool_t *cwist_app_get_db_pool(cwist_app *app);

/**
 * @brief Configure a Redis connection pool for the application.
 * @param app       Application context.
 * @param host      Redis server host.
 * @param port      Redis server port.
 * @param max_conns Maximum number of pooled connections (>= 1).
 */
cwist_error_t cwist_app_use_redis(cwist_app *app, const char *host, int port, size_t max_conns);

/**
 * @brief Return the application's Redis connection pool.
 */
cwist_redis_pool_t *cwist_app_get_redis_pool(cwist_app *app);

/**
 * @brief Configure a background job scheduler for the application.
 * @param app           Application context.
 * @param worker_count  Number of background worker threads (>= 1).
 * @param queue_capacity Capacity hint for the underlying job queue.
 */
cwist_error_t cwist_app_use_scheduler(cwist_app *app, size_t worker_count, size_t queue_capacity);

/**
 * @brief Return the application's background job scheduler.
 */
cwist_scheduler_t *cwist_app_get_scheduler(cwist_app *app);

/**
 * @brief Auto-detect and mount an RDBMS runtime by probing a TCP port.
 *
 * Connects to 127.0.0.1:@p port, probes the wire protocol, detects the
 * provider (PostgreSQL, MySQL, or MariaDB), and mounts a data runtime.
 *
 * @param app  Application context.
 * @param port Target TCP port for RDBMS probe.
 * @return true when provider detected and runtime mounted; false otherwise.
 */
bool cwist_app_auto_rdbms(cwist_app *app, int port);

#define cwist_use_https2(enabled) cwist_app_use_https2((app), (enabled))
#define cwist_use_https3(enabled) cwist_app_use_https3((app), (enabled))
#define cwist_use_http2(enabled) cwist_app_use_http2((app), (enabled))
#define cwist_use_http3(enabled) cwist_app_use_http3((app), (enabled))

/** @name Routing */
/** @{ */
/**
 * @brief Registers a GET route handler.
 */
void cwist_app_get(cwist_app *app, const char *path, cwist_handler_func handler);
void cwist_app_post(cwist_app *app, const char *path, cwist_handler_func handler);
void cwist_app_put(cwist_app *app, const char *path, cwist_handler_func handler);
void cwist_app_delete(cwist_app *app, const char *path, cwist_handler_func handler);
void cwist_app_patch(cwist_app *app, const char *path, cwist_handler_func handler);
void cwist_app_ws(cwist_app *app, const char *path, cwist_ws_handler_func handler);

/**
 * @brief Registers a GET route whose handler receives a user context.
 *
 * Behaves like cwist_app_get() (exact and `:param` paths, middleware, every
 * transport), but the handler is called as `handler(user_ctx, req, res)`.
 * This lets a caller bind state to a route without globals, for example a
 * closure from a language binding.
 *
 * Ownership of @p user_ctx passes to the app on every call. When @p destroy
 * is not NULL it is called exactly once with @p user_ctx:
 * - when the app is destroyed;
 * - when the same method and path (one without `:param` segments) is
 *   registered again, by any routing function, before the new registration
 *   takes over (unless it passes the same non-NULL @p user_ctx);
 * - immediately, if the registration fails.
 * Multiport sub-apps share the context without owning it. Pass NULL for
 * @p destroy to keep ownership with the caller.
 *
 * @param app Application being configured.
 * @param path Route path; may contain `:param` segments.
 * @param handler Handler invoked for matching requests.
 * @param user_ctx Opaque pointer passed to @p handler (may be NULL).
 * @param destroy Optional destructor for @p user_ctx.
 * @return INT16 0 on success; INT16 -1 when @p app, @p path or @p handler is
 *         NULL or the route could not be allocated.
 */
cwist_error_t cwist_app_get_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                               void *user_ctx, cwist_handler_ctx_destroy_func destroy);
/** @brief POST counterpart of cwist_app_get_ex(). */
cwist_error_t cwist_app_post_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                                void *user_ctx, cwist_handler_ctx_destroy_func destroy);
/** @brief PUT counterpart of cwist_app_get_ex(). */
cwist_error_t cwist_app_put_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                               void *user_ctx, cwist_handler_ctx_destroy_func destroy);
/** @brief DELETE counterpart of cwist_app_get_ex(). */
cwist_error_t cwist_app_delete_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                                  void *user_ctx, cwist_handler_ctx_destroy_func destroy);
/** @brief PATCH counterpart of cwist_app_get_ex(). */
cwist_error_t cwist_app_patch_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                                 void *user_ctx, cwist_handler_ctx_destroy_func destroy);

/**
 * @brief Register a callback-shaped non-blocking WebSocket endpoint (C1M mode).
 *
 * On the C1M reactor path each complete message is delivered through
 * on_message without blocking the worker.  In classic mode (thread pool) a
 * route registered only through this function answers 501 Not Implemented;
 * use cwist_app_ws() for the blocking handler API there.
 */
void cwist_app_ws_async(cwist_app *app, const char *path, cwist_ws_on_message_t on_message,
                        void *user_data);

/**
 * @brief cwist_app_ws_async() with open and close notification and an owned
 *        context.
 *
 * Registers a reactor-driven WebSocket route (C1M mode; classic mode
 * answers 501, as for cwist_app_ws_async()). For every connection the
 * callbacks run on the reactor thread that owns it, in this order:
 * @p on_open once, @p on_message once per complete message, @p on_close
 * once. All three receive @p user_data.
 *
 * @p on_close runs exactly once for every connection for which @p on_open
 * ran, or would have run when @p on_open is NULL: at teardown after the
 * close handshake, a protocol error, a peer disconnect or an idle timeout,
 * and also when the connection fails right after the upgrade. It is the
 * last callback of the connection; the cwist_websocket_async pointer is
 * invalid once it returns. A connection whose upgrade was refused (403,
 * 426, a middleware answer) or whose state could not be allocated never
 * existed: neither hook runs for it. A connection that is still open when
 * the server stops is not torn down, so its @p on_close does not run; close
 * the connections first (cwist_websocket_async_close()) when that matters.
 *
 * Ownership of @p user_data follows cwist_app_get_ex(): when @p destroy is
 * not NULL it is called as `destroy(user_data)` exactly once, when the app
 * is destroyed, when the same path is registered again as any GET or
 * WebSocket route (unless the new registration passes the same non-NULL
 * pointer), or before this call returns when it fails. The route's
 * connections do not keep @p user_data alive: callbacks of a connection
 * that is still open keep receiving the pointer after the route was
 * replaced, so replace a route or destroy the app only after its
 * connections have closed and the server has stopped. Multiport sub-apps
 * share the context without owning it.
 *
 * Thread safety: register before cwist_app_listen(). The callbacks of one
 * connection never overlap, but connections live on different reactor
 * threads, so @p user_data is used from several threads at once and needs
 * its own synchronization. @p destroy runs on the thread that destroys the
 * app or registers the replacement.
 *
 * cwist_app_ws_allow_origins() and cwist_app_ws_set_deflate() work on the
 * route, and middleware runs on its upgrade request.
 *
 * @param app Application being configured.
 * @param path Route path; copied.
 * @param on_open Optional open hook.
 * @param on_message Message callback; must not be NULL. It owns the frame
 *        and releases it with cwist_websocket_frame_destroy().
 * @param on_close Optional close hook.
 * @param user_data Pointer passed to the callbacks; may be NULL.
 * @param destroy Releases @p user_data; may be NULL (the caller keeps
 *        ownership and the pointer must outlive the app's connections).
 * @return INT16 0 on success; INT16 -1 (after releasing the context) when
 *         @p app, @p path or @p on_message is NULL, the route cannot be
 *         allocated, or WebSocket support is compiled out (CWIST_WS=0).
 */
cwist_error_t cwist_app_ws_async_ex(cwist_app *app, const char *path, cwist_ws_on_open_t on_open,
                                    cwist_ws_on_message_t on_message,
                                    cwist_ws_on_close_t on_close, void *user_data,
                                    cwist_handler_ctx_destroy_func destroy);

/**
 * @brief Restrict the Origin header values a WebSocket route accepts.
 *
 * A browser sends the page's origin with every WebSocket handshake and
 * attaches the site's cookies, so a route that trusts cookies should accept
 * only its own pages (RFC 6455 section 10.2). Middleware registered with
 * cwist_app_use() runs on the upgrade request before this check.
 *
 * Each entry is an exact origin such as "https://app.example.com" or
 * "http://localhost:5173", "same-origin", which accepts an Origin with the
 * request's scheme (https on TLS, http otherwise) whose host and port equal
 * the request's Host header (a default port may be omitted), or "*", which
 * accepts any Origin and a handshake without one. With a list set, a handshake without
 * an Origin header, or with one not on the list, gets 403 (unless the list
 * has "*"). Routes without a list use CWIST_WS_ALLOWED_ORIGINS (the same
 * entries, comma-separated) when it is set. When neither is set, a
 * handshake with an Origin must be same-origin and one without Origin is
 * accepted: browsers always send Origin, while clients that send none
 * (CLI tools, servers) carry no browser cookies for a foreign page.
 * X-Forwarded-Proto is not trusted: behind a TLS-terminating proxy the
 * request is plain, so list the page's https origin explicitly.
 *
 * The strings are copied. Call after the route was registered with
 * cwist_app_ws(), cwist_app_ws_opt() or cwist_app_ws_async(); pass NULL and
 * 0 to drop the route's list again.
 *
 * @return true when the route exists and the list was stored.
 */
bool cwist_app_ws_allow_origins(cwist_app *app, const char *path, const char *const *origins,
                                size_t count);

/**
 * @brief Turn RFC 7692 permessage-deflate on or off for one WebSocket route.
 *
 * Default on (unless CWIST_WS_DEFLATE turns it off process-wide). A route
 * that carries secrets next to attacker-chosen text can turn compression off
 * to avoid length side channels. Call after the route was registered.
 *
 * @return true when the route exists.
 */
bool cwist_app_ws_set_deflate(cwist_app *app, const char *path, bool enabled);
void cwist_app_get_opt(cwist_app *app, const char *path, cwist_handler_func handler,
                       cwist_endpoint_opt_t opts);
void cwist_app_post_opt(cwist_app *app, const char *path, cwist_handler_func handler,
                        cwist_endpoint_opt_t opts);
void cwist_app_put_opt(cwist_app *app, const char *path, cwist_handler_func handler,
                       cwist_endpoint_opt_t opts);
void cwist_app_delete_opt(cwist_app *app, const char *path, cwist_handler_func handler,
                          cwist_endpoint_opt_t opts);
void cwist_app_patch_opt(cwist_app *app, const char *path, cwist_handler_func handler,
                         cwist_endpoint_opt_t opts);
void cwist_app_ws_opt(cwist_app *app, const char *path, cwist_ws_handler_func handler,
                      cwist_endpoint_opt_t opts);

/**
 * @brief Register a WebSocket route whose handler receives a user context.
 *
 * Behaves like cwist_app_ws(), but the handler is called as
 * `handler(user_ctx, ws)`. Ownership of @p user_ctx follows the rules of
 * cwist_app_get_ex(). On the C1M path the blocking handler runs on its own
 * thread and may still be running when cwist_app_destroy() releases the
 * context, exactly as a cwist_app_ws() handler may outlive the app; stop the
 * server and let WebSocket handlers return before destroying the app.
 *
 * @param app Application being configured.
 * @param path GET route that should upgrade to WebSocket.
 * @param handler WebSocket handler invoked after a successful upgrade.
 * @param user_ctx Opaque pointer passed to @p handler (may be NULL).
 * @param destroy Optional destructor for @p user_ctx.
 * @return INT16 0 on success; INT16 -1 when @p app, @p path or @p handler is
 *         NULL, the route could not be allocated, or WebSocket support is
 *         compiled out (CWIST_WS=0).
 */
cwist_error_t cwist_app_ws_ex(cwist_app *app, const char *path, cwist_ws_handler_ex_func handler,
                              void *user_ctx, cwist_handler_ctx_destroy_func destroy);

/**
 * @brief cwist_app_ws_ex() with explicit endpoint options.
 *
 * @p opts 0 means CWIST_ENDPOINT_DEFAULT, as for cwist_app_ws_opt().
 */
cwist_error_t cwist_app_ws_opt_ex(cwist_app *app, const char *path,
                                  cwist_ws_handler_ex_func handler, cwist_endpoint_opt_t opts,
                                  void *user_ctx, cwist_handler_ctx_destroy_func destroy);

/**
 * @brief Register an HTTP route with a user context, endpoint options and an
 * optional name.
 *
 * The general form of the routing functions: it covers what the `_ex`,
 * `_opt` and `_named` families do separately, so a caller can combine a
 * closure with endpoint options and a name for cwist_url_for(). The handler
 * is called as `handler(user_ctx, req, res)`. Ownership of @p user_ctx follows
 * the rules of cwist_app_get_ex().
 *
 * @param app Application being configured.
 * @param method HTTP method of the route (CWIST_HTTP_GET, ...). CWIST_HTTP_UNKNOWN
 *        is rejected.
 * @param path Route path; may contain `:param` segments.
 * @param name Route name for cwist_url_for(), or NULL. The string is copied.
 * @param opts Endpoint flags; 0 means CWIST_ENDPOINT_DEFAULT.
 * @param handler Handler invoked for matching requests.
 * @param user_ctx Opaque pointer passed to @p handler (may be NULL).
 * @param destroy Optional destructor for @p user_ctx.
 * @return INT16 0 on success; INT16 -1 when @p app, @p path or @p handler is
 *         NULL, @p method is out of range, or the route could not be allocated.
 */
cwist_error_t cwist_app_route_ex(cwist_app *app, cwist_http_method_t method, const char *path,
                                 const char *name, cwist_endpoint_opt_t opts,
                                 cwist_handler_ex_func handler, void *user_ctx,
                                 cwist_handler_ctx_destroy_func destroy);

void cwist_app_enable_metrics(cwist_app *app);
void cwist_app_enable_healthz(cwist_app *app);

void cwist_app_get_named(cwist_app *app, const char *path, const char *name,
                         cwist_handler_func handler);
void cwist_app_post_named(cwist_app *app, const char *path, const char *name,
                          cwist_handler_func handler);
void cwist_app_put_named(cwist_app *app, const char *path, const char *name,
                         cwist_handler_func handler);
void cwist_app_delete_named(cwist_app *app, const char *path, const char *name,
                            cwist_handler_func handler);
void cwist_app_patch_named(cwist_app *app, const char *path, const char *name,
                           cwist_handler_func handler);
char *cwist_url_for(cwist_app *app, const char *name, cwist_query_map *params);

/**
 * @brief Serves a directory of static files at a URL prefix.
 * Files are loaded into the fixed memory pool for Zero-Copy serving.
 * @param app Pointer to the app.
 * @param url_prefix URL prefix (e.g., "/static").
 * @param directory Local filesystem path.
 * @note A directory serves its index.html; a directory path without the
 *       trailing slash is redirected (301) to the slash form first.
 * @note Names that start with "." (".env", ".git", ...) are answered with 404
 *       and are not cached, except ".well-known"; set
 *       CWIST_STATIC_ALLOW_DOTFILES=1 to serve them.
 */
cwist_error_t cwist_app_static(cwist_app *app, const char *url_prefix, const char *directory);

/**
 * @brief Serves a directory of static files at a URL prefix with custom Cache-Control.
 * Files are loaded into the fixed memory pool for Zero-Copy serving.
 * @param app Pointer to the app.
 * @param url_prefix URL prefix (e.g., "/static").
 * @param directory Local filesystem path.
 * @param cache_control Cache-Control directive string (e.g., "public, max-age=31536000,
 * immutable"). Pass NULL to use the default "max-age=3600".
 */
cwist_error_t cwist_app_static_with_cache(cwist_app *app, const char *url_prefix,
                                          const char *directory, const char *cache_control);
/** @} */

/** @name Startup */
/** @{ */

#ifndef CWIST_MULTIPORT_MAX_PORTS
#define CWIST_MULTIPORT_MAX_PORTS 64
#endif

/**
 * @brief Counted multiport descriptor created from a normal C array.
 */
typedef struct cwist_multiport_t {
    unsigned short ports[CWIST_MULTIPORT_MAX_PORTS]; ///< Additional TCP ports.
    size_t count; ///< Number of valid entries in ports.
    bool valid; ///< False when construction failed, e.g. too many ports.
} cwist_multiport_t;

/**
 * @brief Create a counted multiport descriptor from an explicit pointer and length.
 * @param ports Source port array.
 * @param count Number of elements in ports.
 * @return Counted descriptor accepted by cwist_app_multiport().
 */
cwist_multiport_t cwist_create_multiport_from_array(const unsigned short *ports, size_t count);

/**
 * @brief Create a counted multiport descriptor from a real C array.
 * @param ports Real C array, not a decayed pointer.
 */
#define cwist_create_multiport(ports) \
    cwist_create_multiport_from_array((ports), sizeof(ports) / sizeof((ports)[0]))

void cwist_app_http_handler(int client_fd, void *ctx);
cwist_async_action_t cwist_app_http_handler_async(int client_fd, cwist_http_async_conn_t *conn);

/**
 * @brief Apply CWIST_PROFILE preset env-var defaults.
 *
 * Reads CWIST_PROFILE and uses setenv(overwrite=0) to fill in defaults for
 * the relevant tuning variables before cwist_app_listen() reads them.
 * Recognized values: "performance", "lowmem", "lowlat", "default". An unset
 * (or empty) CWIST_PROFILE is treated as "default": C1M mode on and reactor
 * drain chunk 8. Called automatically by cwist_app_listen(); exposed here so
 * tests and tools can invoke it directly before any env-var caches are
 * populated.
 */
void cwist_apply_profile(void);

/**
 * @brief Serve @p app on @p port until SIGTERM, SIGINT or
 * cwist_shutdown_request(); blocks the calling thread.
 *
 * CWIST_WORKERS (default: one per online core) and CWIST_C1M_MODE select the
 * worker count and server mode; with more than one worker it forks and
 * returns in each worker. Same as cwist_app_listen_ex(app, port, 0, -1).
 */
int cwist_app_listen(cwist_app *app, int port);

/**
 * @brief cwist_app_listen() with the worker count and server mode given
 * explicitly.
 * @param workers_override Worker processes (1 serves without forking); 0 or
 *        less reads CWIST_WORKERS.
 * @param c1m_override 1 for the reactor server, which joins its handler
 *        threads before returning; 0 for the classic pool; negative reads
 *        CWIST_C1M_MODE. Ignored on WASI.
 * @return 0 after a graceful shutdown, -1 if the server could not start.
 */
int cwist_app_listen_ex(cwist_app *app, int port, int workers_override, int c1m_override);

/**
 * @brief Start one app facade across a public port and counted backend port list.
 * @param app_ref Address of the cwist_app pointer (use: cwist_app_multiport(&app, 443, ports)).
 * @param public_port Primary public TCP port.
 * @param ports Additional TCP ports created by cwist_create_multiport().
 * @return 0 after graceful shutdown, or -1 on validation/bind failure.
 */
int cwist_app_multiport(cwist_app **app_ref, unsigned short public_port, cwist_multiport_t ports);

/**
 * @brief Detach one additional multiport port into its own tunable application.
 * @param app_ref Address of the root cwist_app pointer.
 * @param port Additional port to detach. The public/default port is rejected by
 * cwist_app_multiport().
 * @return Detached sub-application for per-port tuning, or NULL on allocation failure.
 */
cwist_app *cwist_multiport_get_app(cwist_app **app_ref, unsigned short port);
/** @} */

/**
 * @brief Dispatch a request internally through the app's router and middleware.
 * Used by the test client and advanced integrations.
 */
void cwist_app_dispatch(cwist_app *app, cwist_http_request *req, cwist_http_response *res);

/**
 * @brief Run the full router/middleware/handler pipeline on a raw HTTP/1.x
 * request held in a memory buffer, with no socket or event loop involved.
 *
 * The response is serialized (status line + headers + body) into a freshly
 * allocated buffer; the caller frees @p res_buf with cwist_free().  The
 * exchange uses Connection: close semantics.  This is the in-memory entry
 * point for embedded transports (e.g. WASM / Service Worker hosts).
 *
 * @return 0 on success; -1 when the request is malformed or the response
 * cannot be serialized (e.g. a file-streaming body).
 */
int cwist_app_dispatch_memory(cwist_app *app, const char *req_buf, size_t req_len, char **res_buf,
                              size_t *res_len);

/** --- WASM boundary streaming (issue #93 Phase 3) -------------------------
 *
 * Streaming here means the *boundary*, not a streaming handler API: the
 * request body may be fed incrementally (large uploads without one giant
 * contiguous host buffer) and the serialized response is delivered through
 * a caller-supplied chunk callback instead of one returned buffer, so hosts
 * can consume it incrementally (e.g. pipe it into a JS ReadableStream).
 * The handler itself still builds the response body in memory; a true
 * chunked producer API inside handlers is a separate, larger change.
 */

/** Chunk sink for cwist_app_dispatch_stream().  Receives the serialized
 * response bytes in order: the head (status line + headers) first, then the
 * body in slices of at most CWIST_STREAM_CHUNK bytes.  Return 0 to continue,
 * nonzero to abort the dispatch (the remaining bytes are dropped and the
 * dispatch returns -2). */
typedef int (*cwist_stream_write_fn)(void *ctx, const char *data, size_t len);

/** Maximum slice size passed to cwist_stream_write_fn() for the body. */
#define CWIST_STREAM_CHUNK (64 * 1024)

/**
 * @brief Like cwist_app_dispatch_memory(), but streams the serialized
 * response through @p write_fn instead of returning one buffer.
 * @param app Application to dispatch against.
 * @param req_buf Serialized HTTP/1.1 request (head + body, as the wire form).
 * @param req_len Length of @p req_buf.
 * @param write_fn Chunk sink; must not be NULL.
 * @param write_ctx Opaque argument passed to every write_fn call.
 * @return 0 when the full response was delivered; -1 on dispatch/serialize
 * failure; -2 when the sink aborted.
 */
int cwist_app_dispatch_stream(cwist_app *app, const char *req_buf, size_t req_len,
                              cwist_stream_write_fn write_fn, void *write_ctx);

/** Opaque incremental request assembly handle.  Feeding a body chunk by
 * chunk lets hosts avoid materializing one contiguous buffer for large
 * uploads; chunks are copied once into the internally assembled wire
 * buffer, which dispatch sends without a further reassembly copy. */
typedef struct cwist_stream_req cwist_stream_req_t;

/**
 * @brief Begin an incremental request: @p head is the serialized request
 * line plus headers (everything up to and including the terminating CRLF
 * of the header block).  The body length is taken from Content-Length
 * (required for fed bodies; Transfer-Encoding: chunked is not reassembled).
 * @return Handle on success, NULL on allocation failure.
 */
cwist_stream_req_t *cwist_stream_req_begin(const char *head, size_t head_len);

/**
 * @brief Feed one body chunk.  Chunks may be any size and may split
 * anywhere; reassembly is the implementation's job.  Feeding more bytes
 * than the declared Content-Length is an error.
 * @return 0 on success, -1 on overflow/malformed state.
 */
int cwist_stream_req_feed(cwist_stream_req_t *req, const char *chunk, size_t len);

/**
 * @brief Declare the body complete.  The fed byte count must equal the
 * declared Content-Length (or both be zero for a bodyless request).
 * @return 0 on success, -1 on a short body.
 */
int cwist_stream_req_end(cwist_stream_req_t *req);

/**
 * @brief Dispatch a completed incremental request with a streaming
 * response.  Takes ownership of @p req regardless of outcome.
 * @return As cwist_app_dispatch_stream(); -1 also when cwist_stream_req_end()
 * has not succeeded (the fed body is incomplete).
 */
int cwist_stream_req_dispatch(cwist_stream_req_t *req, cwist_app *app,
                              cwist_stream_write_fn write_fn, void *write_ctx);

/**
 * @brief Release an incremental request that will not be dispatched.
 *
 * For a handle from cwist_stream_req_begin() that was abandoned, for
 * example because the upload was cancelled or a cwist_stream_req_feed() or
 * cwist_stream_req_end() call failed. Frees the handle and the bytes
 * assembled so far.
 *
 * Ownership: the caller owns the handle from cwist_stream_req_begin() until
 * it passes it to exactly one of cwist_stream_req_dispatch(), which always
 * consumes it (also when it returns an error), or this function. Do not
 * call this after cwist_stream_req_dispatch(), and do not use the handle
 * after either call.
 *
 * Thread safety: a handle is not synchronized; use it from one thread at a
 * time. Different handles are independent.
 *
 * @param req Handle to release; NULL is a no-op.
 */
void cwist_stream_req_destroy(cwist_stream_req_t *req);

#endif
