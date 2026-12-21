#define _POSIX_C_SOURCE 200809L
#include <cwist/net/http/mux.h>
#include <cwist/net/http/http.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include "path_decode.h"
#include "http_header_internal.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <math.h>

/**
 * @file mux.c
 * @brief Fixed-bucket HTTP route dispatch using a lightweight path signature.
 */

#define CWIST_MUX_DEFAULT_BUCKETS 4099

typedef struct {
    uint64_t hi;
    uint64_t lo;
} cwist_mux_signature;

/* Every route is allocated here as a mux_route_ex. cwist_mux_route is a
 * public struct with a frozen layout, so the context of a
 * cwist_mux_handle_ex() route lives behind it; base must stay first.
 * handler_ex is NULL for a plain cwist_mux_handle() route. */
typedef struct {
    cwist_mux_route base;
    cwist_handler_ex_func handler_ex;
    void *user_ctx;
    cwist_handler_ctx_destroy_func destroy;
} mux_route_ex;

/* Call the handler of a route found in the router's lists. */
static void mux_route_call(cwist_mux_route *route, cwist_http_request *req,
                           cwist_http_response *res) {
    mux_route_ex *ex = (mux_route_ex *)route;
    if (ex->handler_ex)
        ex->handler_ex(ex->user_ctx, req, res);
    else
        route->handler(req, res);
}

/**
 * @brief Derive the lookup signature for an HTTP method and path pair.
 * @param method HTTP verb associated with the route.
 * @param path Route path to normalise and hash. NULL is treated as the root.
 * @return Two-lane signature suitable for bucket selection and fast equality checks.
 */
static cwist_mux_signature cwist_mux_signature_from_path(cwist_http_method_t method,
                                                         const char *path) {
    uint64_t hi = 14695981039346656037ULL;
    uint64_t lo = 0xcbf29ce484222325ULL;

    const uint64_t prime_hi = 1099511628211ULL;        /* FNV Prime 64 */
    const uint64_t prime_lo = 0x9e3779b185ebca87ULL;   /* SplitMix Prime */

    /* 1. Method hashing (single pass) */
    const uint8_t *m_ptr = (const uint8_t *)&method;
    for (size_t i = 0; i < sizeof(method); ++i) {
        hi = (hi ^ m_ptr[i]) * prime_hi;
        lo = (lo ^ m_ptr[i]) * prime_lo;
    }

    /* 2. Path normalization and single-pass hashing */
    if (!path) {
        path = "/";
    }

    size_t seg_count = 0;
    const char *cursor = path;

    while (*cursor) {
        while (*cursor == '/') {
            cursor++;
        }
        if (!*cursor) {
            break;
        }

        const char *start = cursor;
        while (*cursor && *cursor != '/') {
            cursor++;
        }

        /* Inject normalized segment delimiter '/' */
        hi = (hi ^ '/') * prime_hi;
        lo = (lo ^ '/') * prime_lo;

        /* Hash segment bytes */
        for (const char *p = start; p < cursor; ++p) {
            uint8_t b = (uint8_t)*p;
            hi = (hi ^ b) * prime_hi;
            lo = (lo ^ b) * prime_lo;
        }
        seg_count++;
    }

    /* Handle root path ('/') or empty path */
    if (seg_count == 0) {
        hi = (hi ^ '/') * prime_hi;
        lo = (lo ^ '/') * prime_lo;
    }

    return (cwist_mux_signature){.hi = hi, .lo = lo};
}

/**
 * @brief Select the bucket that should hold a specific route signature.
 * @param router Router whose bucket array is being indexed.
 * @param sig Signature produced for the route or request path.
 * @return Stable bucket index in the router's fixed bucket array.
 */
static size_t cwist_mux_bucket_index(const cwist_mux_router *router,
                                     const cwist_mux_signature *sig) {
    uint64_t hash = sig->hi ^ (sig->lo + 0x9e3779b97f4a7c15ULL);

    /* SplitMix64-style finalizer to maximize avalanche effect. */
    hash ^= hash >> 30;
    hash *= 0xbf58476d1ce4e5b9ULL;
    hash ^= hash >> 27;
    hash *= 0x94d049bb133111ebULL;
    hash ^= hash >> 31;

    return (size_t)(hash % router->bucket_count);
}

/* --- Mux Router Implementation --- */

/**
 * @brief Create an empty mux router with the default bucket fan-out.
 * @return Newly allocated router, or NULL when allocation fails.
 */
cwist_mux_router *cwist_mux_router_create(void) {
    cwist_mux_router *router = (cwist_mux_router *)cwist_alloc(sizeof(cwist_mux_router));
    if (!router) return NULL;
    router->bucket_count = CWIST_MUX_DEFAULT_BUCKETS;
    router->buckets =
        (cwist_mux_route **)cwist_alloc_array(router->bucket_count, sizeof(cwist_mux_route *));
    if (!router->buckets) {
        cwist_free(router);
        return NULL;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(router);
        cwist_gc_scope_disown(router->buckets);
    }
    memset(router->buckets, 0, router->bucket_count * sizeof(cwist_mux_route *));
    router->routes = NULL;
    router->param_routes = NULL;
    router->wildcard_routes = NULL;
    return router;
}

/**
 * @brief Destroy a mux router and all registered route records.
 * @param router Router to destroy. NULL is ignored.
 */
void cwist_mux_router_destroy(cwist_mux_router *router) {
    if (!router) return;
    cwist_mux_route *curr = router->routes;
    while (curr) {
        cwist_mux_route *next = curr->next;
        cwist_sstring_destroy(curr->path);
        cwist_mux_middleware_node *mw = curr->middleware;
        while (mw) {
            cwist_mux_middleware_node *mw_next = mw->next;
            cwist_free(mw);
            mw = mw_next;
        }
        mux_route_ex *ex = (mux_route_ex *)curr;
        if (ex->destroy) ex->destroy(ex->user_ctx);
        cwist_free(curr);
        curr = next;
    }
    cwist_free(router->buckets);
    cwist_free(router);
}

/**
 * @brief Count literal path segments (separated by '/') before the trailing '*'.
 */
static size_t mux_wildcard_segment_depth(const char *path, size_t len) {
    size_t depth = 0;
    size_t prefix_len = (len > 0 && path[len - 1] == '*') ? len - 1 : len;
    for (size_t i = 0; i < prefix_len; i++) {
        if (path[i] == '/') depth++;
    }
    return depth;
}

/**
 * @brief Compare two wildcard routes for specificity ordering.
 *
 * Deeper paths win over shallower ones (e.g., "/users/:id/files/<star>" before
 * "/users/<star>"), non-parametric wildcards win over parametric ones at the same
 * depth (e.g., "/users/me/<star>" before "/users/:user_id/<star>"), and longer literal
 * prefixes win on ties. Equal specificity preserves registration order (#959).
 */
static bool mux_wildcard_comes_before(const cwist_mux_route *existing, size_t new_depth,
                                      bool new_parametric, size_t new_len) {
    if (!existing || !existing->path || !existing->path->data) return false;
    size_t ex_len = strlen(existing->path->data);
    size_t ex_depth = mux_wildcard_segment_depth(existing->path->data, ex_len);
    if (ex_depth != new_depth) return ex_depth > new_depth;
    if (existing->is_parametric != new_parametric) return !existing->is_parametric;
    return ex_len >= new_len;
}

/**
 * @brief Register a method/path pair with a plain or a context-carrying handler.
 * @param router Router that will own the route metadata.
 * @param method HTTP method to match.
 * @param path Route path.
 * @param handler Plain handler, or NULL when @p handler_ex is given.
 * @param handler_ex Context-carrying handler, or NULL.
 * @param user_ctx Context passed to @p handler_ex.
 * @param destroy Releases @p user_ctx when the router is destroyed; may be NULL.
 * @return true when the route was added. On false nothing was registered
 *         and the caller still owns @p user_ctx.
 */
static bool mux_add_route(cwist_mux_router *router, cwist_http_method_t method, const char *path,
                          cwist_http_handler_func handler, cwist_handler_ex_func handler_ex,
                          void *user_ctx, cwist_handler_ctx_destroy_func destroy) {
    if (!router || !path || (!handler && !handler_ex)) return false;

    mux_route_ex *ex = (mux_route_ex *)cwist_alloc(sizeof(*ex));
    if (!ex) return false;
    cwist_mux_route *route = &ex->base;

    route->method = method;
    route->path = cwist_sstring_create();
    if (!route->path) {
        cwist_free(ex);
        return false;
    }
    cwist_error_t assign_err = cwist_sstring_assign(route->path, (char *)path);
    if (!cwist_error_is_ok(&assign_err)) {
        cwist_error_dispose(&assign_err);
        cwist_sstring_destroy(route->path);
        cwist_free(ex);
        return false;
    }
    cwist_error_dispose(&assign_err);
    route->handler = handler;
    route->signature_hi = 0;
    route->signature_lo = 0;
    ex->handler_ex = handler_ex;
    ex->user_ctx = user_ctx;
    ex->destroy = destroy;
    route->bucket_next = NULL;
    route->param_next = NULL;
    route->middleware = NULL;
    route->is_wildcard = false;
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(ex);
        if (!route->path->borrows_buffer) cwist_gc_scope_disown(route->path->data);
        if (route->path->owns_storage) cwist_gc_scope_disown(route->path);
    }
    route->next = router->routes;
    router->routes = route;

    size_t path_len = strlen(path);
    route->is_parametric = false;
    for (const char *p = path; *p; p++) {
        if (*p == ':' && (p == path || p[-1] == '/')) {
            route->is_parametric = true;
            break;
        }
    }
    route->is_wildcard = (path_len > 0 && path[path_len - 1] == '*');

    if (route->is_wildcard) {
        /* Most specific first: deeper prefixes, then non-parametric over
         * parametric at the same depth, then longer prefixes, preserving
         * registration order on ties (#959, #1868). */
        size_t new_depth = mux_wildcard_segment_depth(path, path_len);
        cwist_mux_route **link = &router->wildcard_routes;
        while (*link &&
               mux_wildcard_comes_before(*link, new_depth, route->is_parametric, path_len))
            link = &(*link)->param_next;
        route->param_next = *link;
        *link = route;
    } else if (route->is_parametric) {
        /* Registration order, like cwist_app_use() and per-route middleware. */
        cwist_mux_route **link = &router->param_routes;
        while (*link) link = &(*link)->param_next;
        *link = route;
    } else {
        cwist_mux_signature signature = cwist_mux_signature_from_path(method, path);
        route->signature_hi = signature.hi;
        route->signature_lo = signature.lo;

        size_t idx = cwist_mux_bucket_index(router, &signature);
        route->bucket_next = router->buckets[idx];
        router->buckets[idx] = route;
    }
    return true;
}

/**
 * @brief Register a concrete method/path pair inside the mux buckets.
 * @param router Router that will own the route metadata.
 * @param method HTTP method to match.
 * @param path Exact request path to dispatch.
 * @param handler Callback to invoke for a matching request.
 */
void cwist_mux_handle(cwist_mux_router *router, cwist_http_method_t method, const char *path,
                      cwist_http_handler_func handler) {
    (void)mux_add_route(router, method, path, handler, NULL, NULL, NULL);
}

bool cwist_mux_handle_ex(cwist_mux_router *router, cwist_http_method_t method, const char *path,
                         cwist_handler_ex_func handler, void *user_ctx,
                         cwist_handler_ctx_destroy_func destroy) {
    if (handler && mux_add_route(router, method, path, NULL, handler, user_ctx, destroy))
        return true;
    if (destroy) destroy(user_ctx);
    return false;
}

/**
 * @brief Match a request path against a route template containing `:param` segments.
 * @param route_tmpl Route template with `:name` placeholders for variable segments.
 * @param req_path Request path to test against the template.
 * @param out_params On match, receives an allocated query map with extracted parameters
 *                 (NULL when the template had no parameters). Pass NULL to validate without
 *                 capturing. Left untouched on mismatch; partial maps are freed internally.
 * @return true when the path matches the template exactly (trailing slash ignored), otherwise
 * false.
 * @retval true  On match, *out_params owns the extracted parameter map (caller-owned).
 * @retval false On mismatch, *out_params is unchanged.
 */
static bool match_parametric_route(const char *route_tmpl, const char *req_path,
                                   cwist_query_map **out_params) {
    const char *t = route_tmpl;
    const char *p = req_path;
    cwist_query_map *params = NULL;

    while (*t && *p) {
        if (*t == ':' && (t == route_tmpl || t[-1] == '/')) {
            t++;
            const char *t_next = strchr(t, '/');
            size_t t_len = t_next ? (size_t)(t_next - t) : strlen(t);
            const char *p_next = strchr(p, '/');
            size_t p_len = p_next ? (size_t)(p_next - p) : strlen(p);
            char *param_value = NULL;
            if (t_len >= 256 ||
                cwist_http_path_segment_decode(p, p_len, out_params ? &param_value : NULL) != 0) {
                if (params) cwist_query_map_destroy(params);
                return false;
            }
            if (out_params) {
                char param_name[256] = {0};
                memcpy(param_name, t, t_len);
                if (!params) params = cwist_query_map_create();
                if (params) cwist_query_map_set(params, param_name, param_value);
                cwist_free(param_value);
            }

            t += t_len;
            p += p_len;
        } else if (*t == *p) {
            t++;
            p++;
        } else {
            if (params) cwist_query_map_destroy(params);
            return false;
        }
    }

    if (*t == '/' && *(t + 1) == '\0') t++;
    if (*p == '/' && *(p + 1) == '\0') p++;

    if (*t == '\0' && *p == '\0') {
        if (out_params) *out_params = params;
        return true;
    }

    if (params) cwist_query_map_destroy(params);
    return false;
}

/**
 * @brief Compare a static route path with a request path.
 * @details One trailing '/' is ignored on either side (but "/" itself stays
 *          the root), the same rule match_parametric_route() applies, so
 *          "/users" matches "/users/" exactly like "/users/:id" matches
 *          "/users/5/" (#960).
 */
static bool mux_static_path_eq(const char *route_path, const char *req_path) {
    size_t a = strlen(route_path);
    size_t b = strlen(req_path);
    if (a > 1 && route_path[a - 1] == '/') a--;
    if (b > 1 && req_path[b - 1] == '/') b--;
    return a == b && memcmp(route_path, req_path, a) == 0;
}

/**
 * @brief Test whether a request path matches a wildcard route template.
 *
 * Supports both plain prefix wildcards (e.g. "/static/<star>") and combined
 * parametric + wildcard templates (e.g. "/users/:id/<star>"). Any `:param`
 * segments appearing before the trailing '*' are matched segment-by-segment
 * and optionally extracted into @p out_params.
 *
 * @param route_tmpl Route template; only templates ending in '*' are treated as wildcards.
 * @param req_path Request path to test.
 * @param out_params Optional output parameter map (may be NULL). Left untouched on mismatch.
 * @return true when the template ends in '*' and req_path matches the prefix before '*'.
 */
static bool match_wildcard_route(const char *route_tmpl, const char *req_path,
                                 cwist_query_map **out_params) {
    size_t len = strlen(route_tmpl);
    if (len == 0 || route_tmpl[len - 1] != '*') return false;

    const char *star = route_tmpl + len - 1;
    const char *t = route_tmpl;
    const char *p = req_path;
    cwist_query_map *params = NULL;

    while (t < star && *p) {
        if (*t == ':' && (t == route_tmpl || t[-1] == '/')) {
            t++;
            const char *t_next = strchr(t, '/');
            const char *t_end = (t_next && t_next < star) ? t_next : star;
            size_t t_len = (size_t)(t_end - t);
            const char *p_next = strchr(p, '/');
            size_t p_len = p_next ? (size_t)(p_next - p) : strlen(p);
            char *param_value = NULL;
            if (t_len == 0 || t_len >= 256 || p_len == 0 ||
                cwist_http_path_segment_decode(p, p_len, out_params ? &param_value : NULL) != 0) {
                if (params) cwist_query_map_destroy(params);
                return false;
            }
            if (out_params) {
                char param_name[256] = {0};
                memcpy(param_name, t, t_len);
                if (!params) params = cwist_query_map_create();
                if (params) cwist_query_map_set(params, param_name, param_value);
                cwist_free(param_value);
            }
            t += t_len;
            p += p_len;
        } else if (*t == *p) {
            t++;
            p++;
        } else {
            if (params) cwist_query_map_destroy(params);
            return false;
        }
    }

    if (t == star) {
        if (out_params) *out_params = params;
        return true;
    }

    if (params) cwist_query_map_destroy(params);
    return false;
}

/**
 * @brief Advance the middleware chain: invoke the next middleware or the terminal handler.
 * @param req Request carrying the chain state in req->route_middleware_state.
 * @param res Response object forwarded to the current middleware or handler.
 * @note The chain state is a stack-allocated struct owned by run_middleware_chain;
 *       this must only be called while that function is on the stack.
 */
typedef struct {
    cwist_mux_middleware_node *current;
    cwist_mux_route *route;
} mux_chain_state;

static void mux_chain_next(cwist_http_request *req, cwist_http_response *res) {
    mux_chain_state *state = (mux_chain_state *)req->route_middleware_state;
    if (!state) return;
    if (state->current) {
        cwist_mux_middleware_node *mw = state->current;
        state->current = mw->next;
        mw->func(req, res, mux_chain_next);
    } else {
        mux_route_call(state->route, req, res);
    }
}

/**
 * @brief Run a route's middleware chain followed by its handler, in order.
 * @param route Matched route; its middleware list runs first.
 * @param req Request to process; req->route_middleware_state is set to point at the
 *            chain state for the duration of the call and cleared to NULL afterwards.
 * @param res Response object forwarded through the chain.
 * @note The chain state lives on the stack of this function; middleware callbacks
 *       must not retain req->route_middleware_state beyond the synchronous call.
 */
static void run_middleware_chain(cwist_mux_route *route, cwist_http_request *req,
                                 cwist_http_response *res) {
    mux_chain_state state = {.current = route->middleware, .route = route};
    req->route_middleware_state = &state;
    mux_chain_next(req, res);
    req->route_middleware_state = NULL;
}

/**
 * @brief Look up a registered route for a method/path pair without dispatching to it.
 * @param router Router whose exact, parametric, and wildcard routes are searched.
 * @param method HTTP method to match.
 * @param path Request path to resolve; NULL is treated as the root.
 * @return Matching route record, or NULL when no route matches.
 */
cwist_mux_route *cwist_mux_find_route(cwist_mux_router *router, cwist_http_method_t method,
                                      const char *path) {
    if (!router || !path) return NULL;
    /* Look up the canonical spelling, as cwist_mux_serve() routes it. */
    char *canonical CWIST_DEFER_FREE = NULL;
    size_t path_len = strlen(path);
    if (cwist_http_path_needs_normalize(path, path_len)) {
        canonical = (char *)cwist_alloc(path_len + 1);
        size_t canonical_len = 0;
        if (!canonical || cwist_http_path_normalize(path, path_len, canonical, &canonical_len) != 0)
            return NULL;
        path = canonical;
    }
    cwist_mux_signature signature = cwist_mux_signature_from_path(method, path);
    size_t idx = cwist_mux_bucket_index(router, &signature);
    cwist_mux_route *curr = router->buckets[idx];
    while (curr) {
        if (curr->method == method && curr->signature_hi == signature.hi &&
            curr->signature_lo == signature.lo && curr->path && curr->path->data &&
            mux_static_path_eq(curr->path->data, path)) {
            return curr;
        }
        curr = curr->bucket_next;
    }
    curr = router->param_routes;
    while (curr) {
        if (curr->method == method && curr->path && curr->path->data) {
            cwist_query_map *dummy = NULL;
            if (match_parametric_route(curr->path->data, path, &dummy)) {
                if (dummy) cwist_query_map_destroy(dummy);
                return curr;
            }
        }
        curr = curr->param_next;
    }
    curr = router->wildcard_routes;
    while (curr) {
        if (curr->method == method && curr->path && curr->path->data &&
            match_wildcard_route(curr->path->data, path, NULL)) {
            return curr;
        }
        curr = curr->param_next;
    }
    return NULL;
}

/* --- Route Groups --- */

/**
 * @brief Create a route group that registers all its handlers under a shared path prefix.
 * @param router Router that will own the routes registered through the group.
 * @param prefix Path prefix prepended to every route path registered on the group.
 * @return Newly allocated group, or NULL when an argument is NULL or allocation fails.
 */
cwist_mux_group *cwist_mux_group_create(cwist_mux_router *router, const char *prefix) {
    if (!router || !prefix) return NULL;
    cwist_mux_group *group = (cwist_mux_group *)cwist_alloc(sizeof(cwist_mux_group));
    if (!group) return NULL;
    group->router = router;
    group->prefix = (char *)cwist_alloc(strlen(prefix) + 1);
    if (!group->prefix) {
        cwist_free(group);
        return NULL;
    }
    strcpy(group->prefix, prefix);
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(group);
        cwist_gc_scope_disown(group->prefix);
    }
    return group;
}

/**
 * @brief Destroy a route group and its stored prefix string.
 * @param group Group to destroy. NULL is ignored.
 * @note Only the group record is freed; routes registered through the group remain
 *       owned by the router and are released by cwist_mux_router_destroy().
 */
void cwist_mux_group_destroy(cwist_mux_group *group) {
    if (!group) return;
    cwist_free(group->prefix);
    cwist_free(group);
}

/**
 * @brief Join a group's prefix and a route path with exactly one '/'.
 * @return Newly allocated full path (free with cwist_free()), or NULL on
 *         allocation failure.
 */
static char *mux_group_full_path(const cwist_mux_group *group, const char *path) {
    /* Join with exactly one '/': "/api/" + "/users" and "/api" + "users"
     * both give "/api/users". Joining verbatim produced "/api//users" or
     * "/apiusers", which no request can reach (#983). */
    size_t prefix_len = strlen(group->prefix);
    while (prefix_len > 0 && group->prefix[prefix_len - 1] == '/') prefix_len--;
    while (*path == '/') path++;
    size_t path_len = strlen(path);
    /* Optional leading '/', the prefix, one separator, the path, NUL. */
    char *full_path = (char *)cwist_alloc(prefix_len + path_len + 3);
    if (!full_path) return NULL;
    size_t pos = 0;
    if (prefix_len > 0 && group->prefix[0] != '/') full_path[pos++] = '/';
    memcpy(full_path + pos, group->prefix, prefix_len);
    pos += prefix_len;
    full_path[pos++] = '/';
    memcpy(full_path + pos, path, path_len);
    pos += path_len;
    full_path[pos] = '\0';
    return full_path;
}

/**
 * @brief Register a method/path handler on the router, prefixed by the group's prefix.
 * @param group Group supplying the path prefix and target router.
 * @param method HTTP method to match.
 * @param path Route path relative to the group prefix; the two are joined with exactly one '/'.
 * @param handler Callback to invoke for a matching request.
 * @note Invalid arguments (NULL group, router, path, or handler) are silently ignored,
 *       as is an allocation failure while building the full path.
 */
void cwist_mux_group_handle(cwist_mux_group *group, cwist_http_method_t method, const char *path,
                            cwist_http_handler_func handler) {
    if (!group || !group->router || !path || !handler) return;
    char *full_path CWIST_DEFER_FREE = mux_group_full_path(group, path);
    if (!full_path) return;
    cwist_mux_handle(group->router, method, full_path, handler);
}

bool cwist_mux_group_handle_ex(cwist_mux_group *group, cwist_http_method_t method,
                               const char *path, cwist_handler_ex_func handler, void *user_ctx,
                               cwist_handler_ctx_destroy_func destroy) {
    char *full_path CWIST_DEFER_FREE =
        (group && group->router && path && handler) ? mux_group_full_path(group, path) : NULL;
    if (!full_path) {
        if (destroy) destroy(user_ctx);
        return false;
    }
    /* Releases the context itself when it fails. */
    return cwist_mux_handle_ex(group->router, method, full_path, handler, user_ctx, destroy);
}

/* --- Per-Route Middleware --- */

/**
 * @brief Attach a middleware callback to a route, applied only when that route is served.
 * @param route Route to attach the middleware to. NULL is ignored.
 * @param mw Middleware function to prepend to the route's chain. NULL is ignored.
 * @note Middleware runs in most-recently-added-first order because each node is
 *       prepended to the head of the list. An allocation failure is silently ignored.
 */
void cwist_mux_route_use(cwist_mux_route *route, cwist_middleware_func mw) {
    if (!route || !mw) return;
    cwist_mux_middleware_node *node =
        (cwist_mux_middleware_node *)cwist_alloc(sizeof(cwist_mux_middleware_node));
    if (!node) return;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(node);
    node->func = mw;
    node->next = NULL;
    /* Append, so per-route middleware runs in registration order like
     * cwist_app_use(); prepending ran the last-registered one first. */
    cwist_mux_middleware_node **tail = &route->middleware;
    while (*tail) tail = &(*tail)->next;
    *tail = node;
}

/**
 * @brief Attempt to dispatch an incoming request through the mux table.
 * @param router Router containing registered exact-match handlers.
 * @param req Parsed HTTP request with method and path information.
 * @param res HTTP response object passed through to the matched handler.
 * @return true when a route was found and its handler was executed, otherwise false.
 */
static bool mux_serve_method(cwist_mux_router *router, cwist_http_request *req,
                             cwist_http_response *res, cwist_http_method_t method) {
    const char *path = (req->path && req->path->data) ? req->path->data : "/";
    cwist_mux_signature signature = cwist_mux_signature_from_path(method, path);
    size_t idx = cwist_mux_bucket_index(router, &signature);
    cwist_mux_route *curr = router->buckets[idx];

    while (curr) {
        if (curr->method == method && curr->signature_hi == signature.hi &&
            curr->signature_lo == signature.lo && curr->path && curr->path->data &&
            mux_static_path_eq(curr->path->data, path)) {
            if (curr->middleware) {
                run_middleware_chain(curr, req, res);
            } else {
                mux_route_call(curr, req, res);
            }
            return true;
        }
        curr = curr->bucket_next;
    }

    curr = router->param_routes;
    while (curr) {
        if (curr->method == method && curr->path && curr->path->data) {
            cwist_query_map *extracted_params = NULL;
            if (match_parametric_route(curr->path->data, path, &extracted_params)) {
                if (extracted_params) {
                    if (req->path_params) cwist_query_map_destroy(req->path_params);
                    req->path_params = extracted_params;
                }
                if (curr->middleware) {
                    run_middleware_chain(curr, req, res);
                } else {
                    mux_route_call(curr, req, res);
                }
                return true;
            }
        }
        curr = curr->param_next;
    }

    curr = router->wildcard_routes;
    while (curr) {
        if (curr->method == method && curr->path && curr->path->data) {
            cwist_query_map *extracted_params = NULL;
            if (match_wildcard_route(curr->path->data, path,
                                     curr->is_parametric ? &extracted_params : NULL)) {
                if (extracted_params) {
                    if (req->path_params) cwist_query_map_destroy(req->path_params);
                    req->path_params = extracted_params;
                }
                if (curr->middleware) {
                    run_middleware_chain(curr, req, res);
                } else {
                    mux_route_call(curr, req, res);
                }
                return true;
            }
        }
        curr = curr->param_next;
    }
    return false;
}

static bool mux_method_not_allowed(cwist_mux_router *router, const char *path,
                                   cwist_http_response *res) {
    bool allowed[CWIST_HTTP_UNKNOWN] = {0};
    for (cwist_mux_route *route = router->routes; route; route = route->next) {
        if (!route->path || !route->path->data || route->method >= CWIST_HTTP_UNKNOWN) continue;
        bool match = route->is_wildcard
                         ? match_wildcard_route(route->path->data, path, NULL)
                         : route->is_parametric
                               ? match_parametric_route(route->path->data, path, NULL)
                               : mux_static_path_eq(route->path->data, path);
        if (match) allowed[route->method] = true;
    }
    if (allowed[CWIST_HTTP_GET]) allowed[CWIST_HTTP_HEAD] = true;

    char allow[128] = {0};
    size_t len = 0;
    for (int method = 0; method < CWIST_HTTP_UNKNOWN; method++) {
        if (!allowed[method]) continue;
        const char *name = cwist_http_method_to_string((cwist_http_method_t)method);
        size_t name_len = strlen(name);
        if (len + name_len + 2 >= sizeof(allow)) return false;
        if (len) {
            memcpy(allow + len, ", ", 2);
            len += 2;
        }
        memcpy(allow + len, name, name_len);
        len += name_len;
        allow[len] = '\0';
    }
    if (!len) return false;
    cwist_error_t err = cwist_http_header_add(&res->headers, "Allow", allow);
    if (!cwist_error_is_ok(&err)) {
        cwist_error_dispose(&err);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_http_response_set_body_ptr(res, "500 Internal Server Error",
                                         sizeof("500 Internal Server Error") - 1);
        return true;
    }
    cwist_error_dispose(&err);
    res->status_code = CWIST_HTTP_METHOD_NOT_ALLOWED;
    /* RFC 9110 section 8.3: content SHOULD come with Content-Type. */
    cwist_http_response_header_add_borrowed(res, "Content-Type", "text/plain");
    cwist_http_response_set_body_ptr(res, "405 Method Not Allowed",
                                     sizeof("405 Method Not Allowed") - 1);
    return true;
}

bool cwist_mux_serve(cwist_mux_router *router, cwist_http_request *req, cwist_http_response *res) {
    if (!router || !req || !res) return false;
    /* Match on the canonical path (#1553); see cwist_http_path_normalize(). */
    int norm = cwist_http_request_path_normalize(req->path);
    if (norm != 0) {
        res->status_code = norm == -1 ? CWIST_HTTP_BAD_REQUEST : CWIST_HTTP_INTERNAL_ERROR;
        res->keep_alive = false;
        if (norm == -1)
            cwist_http_response_set_body_ptr(res, "400 Bad Request", sizeof("400 Bad Request") - 1);
        else
            cwist_http_response_set_body_ptr(res, "500 Internal Server Error",
                                             sizeof("500 Internal Server Error") - 1);
        return true;
    }
    if (mux_serve_method(router, req, res, req->method)) return true;
    if (req->method == CWIST_HTTP_HEAD &&
        mux_serve_method(router, req, res, CWIST_HTTP_GET)) {
        return true;
    }
    const char *path = (req->path && req->path->data) ? req->path->data : "/";
    return mux_method_not_allowed(router, path, res);
}
