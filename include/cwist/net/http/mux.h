/**
 * @file mux.h
 * @brief HTTP request multiplexer (router).
 */

#ifndef __CWIST_MUX_H__
#define __CWIST_MUX_H__

#include <cwist/net/http/http.h>
#include <cwist/sys/app/app.h>
#include <cwist/core/sstring/sstring.h>
#include <stdint.h>

/** --- Mux Router --- */

typedef void (*cwist_http_handler_func)(cwist_http_request *req, cwist_http_response *res);

typedef struct cwist_mux_middleware_node {
    cwist_middleware_func func;
    struct cwist_mux_middleware_node *next;
} cwist_mux_middleware_node;

typedef struct cwist_mux_route {
    cwist_http_method_t method;
    cwist_sstring *path;
    cwist_http_handler_func handler;
    uint64_t signature_hi;
    uint64_t signature_lo;
    bool is_parametric; ///< True if path contains parameters like :id
    bool is_wildcard;   ///< True if path ends with *
    cwist_mux_middleware_node *middleware; ///< Per-route middleware chain
    struct cwist_mux_route *bucket_next; ///< Used for exact matches
    struct cwist_mux_route *param_next;  ///< Used for parametric routes
    struct cwist_mux_route *next;        ///< Used for global cleanup
} cwist_mux_route;

typedef struct cwist_mux_router {
    size_t bucket_count;
    cwist_mux_route **buckets;
    cwist_mux_route *routes;
    cwist_mux_route *param_routes; ///< Head of the parametric routes list
    cwist_mux_route *wildcard_routes; ///< Head of wildcard routes list
} cwist_mux_router;

typedef struct cwist_mux_group {
    cwist_mux_router *router;
    char *prefix;
} cwist_mux_group;

/** @name Lifecycle */
/** @{ */

/**
 * @brief Create a new router.
 */
cwist_mux_router *cwist_mux_router_create(void);

/**
 * @brief Destroy a router and all its routes.
 */
void cwist_mux_router_destroy(cwist_mux_router *router);

/** @} */

/** @name Route Management */
/** @{ */

/**
 * @brief Register a route handler.
 */
void cwist_mux_handle(cwist_mux_router *router, cwist_http_method_t method, const char *path,
                      cwist_http_handler_func handler);

/**
 * @brief Register a route whose handler receives a context pointer.
 *
 * Like cwist_mux_handle(), but the handler is called as
 * `handler(user_ctx, req, res)`. Per-route middleware attached with
 * cwist_mux_route_use() runs before it, as for a plain route.
 *
 * Ownership: when @p destroy is not NULL the router owns @p user_ctx and
 * calls `destroy(user_ctx)` exactly once: from cwist_mux_router_destroy(),
 * or before this function returns when the registration fails. A router has
 * no call that removes or replaces a single route, so there is no earlier
 * release; registering the same method and path again adds a second route
 * and both contexts live until the router is destroyed. With @p destroy
 * NULL the caller keeps ownership and @p user_ctx must outlive the router.
 *
 * The public `handler` field of the cwist_mux_route created here is NULL:
 * dispatch such a route through cwist_mux_serve(), not by calling
 * `route->handler` on the result of cwist_mux_find_route().
 *
 * Thread safety: like cwist_mux_handle(), not synchronized. Register routes
 * before any thread serves requests through the router. The handler runs on
 * whichever thread calls cwist_mux_serve(), possibly several at once, so
 * @p user_ctx must tolerate that. @p destroy runs on the thread that calls
 * cwist_mux_router_destroy() (or this function, on failure).
 *
 * @param router Router that will own the route.
 * @param method HTTP method to match.
 * @param path Route path; copied.
 * @param handler Context-carrying handler; must not be NULL.
 * @param user_ctx Pointer passed to @p handler; may be NULL.
 * @param destroy Releases @p user_ctx; may be NULL.
 * @return true when the route was registered; false (after releasing the
 *         context) when @p router, @p path or @p handler is NULL or an
 *         allocation fails.
 */
bool cwist_mux_handle_ex(cwist_mux_router *router, cwist_http_method_t method, const char *path,
                         cwist_handler_ex_func handler, void *user_ctx,
                         cwist_handler_ctx_destroy_func destroy);

/**
 * @brief Find a matching route.
 */
cwist_mux_route *cwist_mux_find_route(cwist_mux_router *router, cwist_http_method_t method,
                                      const char *path);

/** @} */

/** @name Route Groups */
/** @{ */

/**
 * @brief Create a route group with a path prefix.
 */
cwist_mux_group *cwist_mux_group_create(cwist_mux_router *router, const char *prefix);

/**
 * @brief Destroy a route group.
 */
void cwist_mux_group_destroy(cwist_mux_group *group);

/**
 * @brief Register a handler inside a group.
 *
 * The group prefix and @p path are joined with exactly one '/', whatever
 * slashes either side has: "/api/" + "/users" and "/api" + "users" both
 * register "/api/users".
 */
void cwist_mux_group_handle(cwist_mux_group *group, cwist_http_method_t method, const char *path,
                            cwist_http_handler_func handler);

/**
 * @brief Register a context-carrying handler inside a group.
 *
 * cwist_mux_handle_ex() on the group's router, with the group prefix and
 * @p path joined as cwist_mux_group_handle() joins them. Ownership, lifetime
 * and thread safety of @p user_ctx are those of cwist_mux_handle_ex(): the
 * router (not the group) owns the context, so cwist_mux_group_destroy()
 * does not release it.
 *
 * @return true when the route was registered; false (after releasing the
 *         context) when @p group, @p path or @p handler is NULL or an
 *         allocation fails.
 */
bool cwist_mux_group_handle_ex(cwist_mux_group *group, cwist_http_method_t method,
                               const char *path, cwist_handler_ex_func handler, void *user_ctx,
                               cwist_handler_ctx_destroy_func destroy);

/** @} */

/** @name Per-Route Middleware */
/** @{ */

/**
 * @brief Attach middleware to a specific route.
 *
 * Middleware runs in registration order (the first one attached runs
 * first), the same order as cwist_app_use().
 */
void cwist_mux_route_use(cwist_mux_route *route, cwist_middleware_func mw);

/** @} */

/** @name Dispatch */
/** @{ */
/**
 * @brief Dispatches an HTTP request through the router.
 * @return True if a route was found and executed, false otherwise (404).
 */
bool cwist_mux_serve(cwist_mux_router *router, cwist_http_request *req, cwist_http_response *res);

/** @} */

#endif
