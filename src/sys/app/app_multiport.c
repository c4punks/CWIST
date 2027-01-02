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
#include <cwist/sys/metrics/metrics.h>

static void cwist_multiport_h3_copy_tunables(cwist_http3_context *dst,
                                             const cwist_http3_context *src);

#if defined(CWIST_PLATFORM_HOSTED)
_Thread_local _Atomic int *cwist_app_priv_tls_tracked_fd = NULL;
_Thread_local pthread_mutex_t *cwist_app_priv_tls_tracked_fd_mu = NULL;
#endif

#ifndef __EMSCRIPTEN__
/* Default open-file soft-limit target: covers C1M's one-fd-per-connection
 * budget with headroom. Overridable via CWIST_FD_LIMIT_TARGET for
 * deployments that need a different budget (a smaller container quota, or a
 * larger one for a workload with more fds-per-connection than plain HTTP -
 * e.g. proxying, or per-connection log/temp files). */
#define CWIST_DEFAULT_FD_LIMIT_TARGET ((rlim_t)1050000)

/**
 * @brief Tune system resource limits to handle high concurrency loads.
 */
static void cwist_app_tune_system(void) {
#ifdef CWIST_PLATFORM_NO_PROC
    /* WASI preview1 has no rlimit; fd budgeting is the host's concern. */
#else
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        fprintf(stderr, "[CWIST] Cannot read file limits: %s\n", strerror(errno));
        return;
    }
    /* Keep the hard limit. Increase the soft limit only, up to a tunable
     * target - CWIST_FD_LIMIT_TARGET overrides the default when set to a
     * valid positive integer; any other value (unset, empty, non-numeric,
     * trailing garbage, zero or negative) falls back to the default rather
     * than silently using 0 or a partially-parsed number. */
    rlim_t target = CWIST_DEFAULT_FD_LIMIT_TARGET;
    const char *fd_limit_env = getenv("CWIST_FD_LIMIT_TARGET");
    if (fd_limit_env && fd_limit_env[0]) {
        char *end = NULL;
        errno = 0;
        long parsed = strtol(fd_limit_env, &end, 10);
        if (errno == 0 && end && *end == '\0' && parsed > 0) {
            target = (rlim_t)parsed;
        } else {
            fprintf(stderr,
                    "[CWIST] Ignoring invalid CWIST_FD_LIMIT_TARGET=\"%s\" (using default %llu)\n",
                    fd_limit_env, (unsigned long long)CWIST_DEFAULT_FD_LIMIT_TARGET);
        }
    }
    if (rl.rlim_max != RLIM_INFINITY && target > rl.rlim_max) {
        target = rl.rlim_max;
    }
    if (rl.rlim_cur < target) {
        rl.rlim_cur = target;
        if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
            fprintf(stderr, "[CWIST] Cannot increase file limit: %s\n", strerror(errno));
            return;
        }
    }
    printf("[CWIST] Open file soft limit: %llu\n", (unsigned long long)rl.rlim_cur);
#endif
}
#endif


#if defined(CWIST_PLATFORM_HOSTED)
static pthread_mutex_t g_app_tls_reload_mu = PTHREAD_MUTEX_INITIALIZER;
#ifdef CWIST_HTTP3
static int cwist_multiport_h3_collect_contexts(cwist_app *app, cwist_http3_context ***out,
                                               size_t *out_count);
#endif
#endif

/**
 * @brief Hot-reload the TLS certificate pair on every live TLS context of the
 *        application. See the public contract in app.h.
 */
cwist_error_t cwist_app_reload_tls(cwist_app *app, const char *cert_path, const char *key_path) {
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

    pthread_mutex_lock(&g_app_tls_reload_mu);

    if (!app->use_ssl || !app->ssl_ctx) {
        pthread_mutex_unlock(&g_app_tls_reload_mu);
        err.error.err_i16 = -1;
        return err;
    }

    /* Duplicate paths up front so allocation failure cannot leave TLS contexts
     * out of sync with app->cert_path / app->key_path, and so callers may pass
     * app->cert_path / app->key_path directly when reloading in place. */
    char *new_cert = cwist_strdup(cert_path);
    char *new_key = cwist_strdup(key_path);
    if (!new_cert || !new_key) {
        cwist_free(new_cert);
        cwist_free(new_key);
        pthread_mutex_unlock(&g_app_tls_reload_mu);
        err.error.err_i16 = -1;
        return err;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(new_cert);
        cwist_gc_scope_disown(new_key);
    }

#ifdef CWIST_HTTP3
    cwist_http3_context **mp_ctxs = NULL;
    size_t mp_count = 0;
    if (app->use_https3) {
        if (cwist_multiport_h3_collect_contexts(app, &mp_ctxs, &mp_count) != 0) {
            cwist_free(new_cert);
            cwist_free(new_key);
            pthread_mutex_unlock(&g_app_tls_reload_mu);
            err.error.err_i16 = -1;
            return err;
        }
    }
#endif

    const char *old_cert = app->cert_path;
    const char *old_key = app->key_path;
    (void)old_cert;
    (void)old_key;

    err = cwist_https_reload_context(app->ssl_ctx, new_cert, new_key, app);
    if (!cwist_error_is_ok(&err)) {
#ifdef CWIST_HTTP3
        cwist_free(mp_ctxs);
#endif
        cwist_free(new_cert);
        cwist_free(new_key);
        pthread_mutex_unlock(&g_app_tls_reload_mu);
        return err;
    }

    /* HTTPS/3 keeps its own SSL_CTX for the QUIC engine (and multiport H3
     * fan-out listeners each keep their own); swap all of them together and
     * roll back on partial failure so TCP and QUIC never diverge. */
#ifdef CWIST_HTTP3
    if (app->use_https3) {
        bool main_h3_reloaded = false;
        size_t mp_reloaded = 0;
        if (app->h3_ctx) {
            err = cwist_http3_reload_context(app->h3_ctx, new_cert, new_key);
            if (!cwist_error_is_ok(&err)) {
                goto rollback_h3;
            }
            main_h3_reloaded = true;
        }
        for (; mp_reloaded < mp_count; mp_reloaded++) {
            err = cwist_http3_reload_context(mp_ctxs[mp_reloaded], new_cert, new_key);
            if (!cwist_error_is_ok(&err)) {
                goto rollback_h3;
            }
        }
        cwist_free(mp_ctxs);
        goto commit_paths;

    rollback_h3:
        if (old_cert && old_key) {
            for (size_t i = 0; i < mp_reloaded; i++) {
                cwist_error_t rb = cwist_http3_reload_context(mp_ctxs[i], old_cert, old_key);
                cwist_error_dispose(&rb);
            }
            if (main_h3_reloaded && app->h3_ctx) {
                cwist_error_t rb = cwist_http3_reload_context(app->h3_ctx, old_cert, old_key);
                cwist_error_dispose(&rb);
            }
            cwist_error_t rb = cwist_https_reload_context(app->ssl_ctx, old_cert, old_key, app);
            cwist_error_dispose(&rb);
        }
        cwist_free(mp_ctxs);
        cwist_free(new_cert);
        cwist_free(new_key);
        pthread_mutex_unlock(&g_app_tls_reload_mu);
        return err;
    }
    cwist_free(mp_ctxs);
commit_paths:
#endif

    cwist_free(app->cert_path);
    cwist_free(app->key_path);
    app->cert_path = new_cert;
    app->key_path = new_key;
    pthread_mutex_unlock(&g_app_tls_reload_mu);
    return err;
#endif
}


/* Live socket sink for producer streams on HTTP/1 (#1590): each
 * cwist_http_response_stream_write() goes to the client as it is made
 * instead of collecting the whole body in stream_buf until the handler
 * returns. The first call carries the head. Over TLS the bytes go through
 * the connection's SSL object. */
typedef struct {
    int fd;
    cwist_http_async_conn_t *aconn; /* C1M connection, or NULL (classic) */
    void *tls;                      /* cwist_https_connection, or NULL */
    bool head_only;                 /* HEAD: write the head, drop the body */
    bool head_written;
} app_stream_sink_t;

static int app_stream_sink_write(void *ctx, const char *data, size_t len) {
    app_stream_sink_t *sink = (app_stream_sink_t *)ctx;
    bool is_head = !sink->head_written;
    sink->head_written = true;
    if (!is_head && sink->head_only) return 0;
    /* Responses coalesced for earlier pipelined requests go out first. */
    if (sink->aconn && sink->aconn->olen > 0 &&
        cwist_http_coalesce_flush_blocking(sink->fd, sink->aconn) != 0)
        return -1;
#ifndef CWIST_PLATFORM_NO_PROC
    if (sink->tls)
        return cwist_https_write_raw((cwist_https_connection *)sink->tls, data, len) == 0 ? 0 : -1;
#endif
    return cwist_http_write_raw(sink->fd, data, len) == 0 ? 0 : -1;
}

/* Finish a producer stream that went out through @p sink while the handler
 * ran: write the terminator (or the head when nothing was written) and
 * detach the sink. Returns true when the response was streamed, so the
 * caller must not send it again; *keep_out says whether the connection may
 * carry another request. */
static bool app_stream_sink_finish(cwist_http_request *req, cwist_http_response *res,
                                   bool *keep_out) {
    if (res->stream_sink != app_stream_sink_write) return false;
    bool streamed = res->stream_mode && !req->upgraded;
    if (streamed && !res->stream_ended) (void)cwist_http_response_stream_end(res);
    res->stream_sink = NULL;
    res->stream_sink_ctx = NULL;
    if (!streamed) return false;
    *keep_out = req->keep_alive && res->keep_alive && !res->stream_failed && res->stream_ended &&
                atomic_load(&g_cwist_running);
    return true;
}

#if !defined(__EMSCRIPTEN__) && !defined(CWIST_PLATFORM_NO_SOCKETS)
/* Everything below up to the multiport section is socket serving machinery:
 * TLS/plain connection handlers, h2/h3 bridges, async flush paths. */
static void static_http2_route_bridge(void *user_ctx, cwist_http_request *req,
                                      cwist_http_response *res) {
    cwist_app *app = (cwist_app *)user_ctx;
    if (!app || !req || !res) return;
    req->app = app;
    req->db = app->db;
    cwist_app_priv_internal_route_handler(app, req, res);
}

#ifdef CWIST_HTTP3
static void static_http3_route_bridge(void *user_ctx, cwist_http_request *req,
                                      cwist_http_response *res) {
    cwist_app *app = (cwist_app *)user_ctx;
    if (!app || !req || !res) return;
    req->app = app;
    req->db = app->db;
    cwist_app_priv_internal_route_handler(app, req, res);
    /* A defer was routed to the engine's completion queue by
     * cwist_async_defer() (http3.c brackets this call); acknowledge it so the
     * completion may take req/res. http3.c detaches them from the stream. */
    cwist_async *deferred = cwist_async_dispatch_take(res);
    if (deferred) cwist_async_dispatch_ack(deferred);
}
#endif

#ifndef CWIST_PLATFORM_NO_PROC
/* TLS connection handlers: BoringSSL is not linked on WASI, and the only
 * call sites (cwist_app_listen's SSL branch, multiport) are compiled out
 * there. */
static void static_ssl_handler(cwist_https_connection *conn, void *ctx) {
    cwist_app *app = (cwist_app *)ctx;
    if (!app || !conn) return;

    if (cwist_https_connection_uses_http2(conn)) {
        cwist_app_priv_static_ssl_http2_handler(conn, ctx);
        return;
    }

    cwist_app_priv_static_ssl_http1_handler(conn, ctx);
}

/* Optional hook for applications that need to take ownership of a
 * TLS-upgraded connection (e.g. reverse-session hijacking). The no-op
 * default lives in src/net/http/https_upgrade_hook.c and is overridden by
 * any strong definition from the embedding application at static link
 * time. Return true to detach the fd/ssl from cwist so they are not closed
 * after the response is sent. */
bool cwist_https_upgrade_handler(cwist_https_connection *conn, cwist_http_request *req,
                                 cwist_http_response *res);

void cwist_app_priv_static_ssl_http1_handler(cwist_https_connection *conn, void *ctx) {
    cwist_app *app = (cwist_app *)ctx;
    if (cwist_https_reactor_handoff(conn, cwist_app_http_handler_async, app)) return;

    /* HTTP/1.1 keep-alive loop: previously every request paid a full TCP
     * accept + TLS handshake + teardown because the connection closed after
     * a single response. cwist_https_receive_request bounds each header read
     * with CWIST_HTTP_HEADERS_TIMEOUT_MS, so idle keep-alive connections are
     * reaped automatically. */
    while (true) {
        /* Nothing to read: hand the connection to the park set instead of
         * holding this pool thread in the header read's poll(). */
        if (cwist_https_conn_idle(conn) &&
            cwist_https_park(conn, cwist_https_idle_timeout_ms(), CWIST_HTTPS_PARK_HTTP1))
            return;
        cwist_http_request *req = cwist_https_receive_request(conn);
        if (!req) return;
        req->app = app;
        req->db = app->db;
        req->https_conn = conn;

        cwist_http_response *res = cwist_http_response_create_in_arena(req->arena);
        if (!res) {
            cwist_http_request_destroy(req);
            return;
        }
        app_stream_sink_t stream_sink = {.fd = conn->fd,
                                         .tls = conn,
                                         .head_only = req->method == CWIST_HTTP_HEAD};
        res->stream_sink = app_stream_sink_write;
        res->stream_sink_ctx = &stream_sink;
        cwist_app_priv_internal_route_handler(app, req, res);

        /* Deferred-response handoff: ownership of req/res and conn moved to cwist_async */
        cwist_async *deferred = cwist_async_dispatch_take(res);
        if (deferred) {
            /* The sink context lives on this stack frame. */
            res->stream_sink = NULL;
            res->stream_sink_ctx = NULL;
            cwist_async_dispatch_ack(deferred);
            return;
        }

        bool stream_keep = false;
        if (app_stream_sink_finish(req, res, &stream_keep)) {
            cwist_http_response_destroy(res);
            cwist_http_request_destroy(req);
            if (!stream_keep) return;
            continue;
        }

        /* A WebSocket ran on this connection (wss): it is finished, and no
         * HTTP response follows. */
        if (req->ws_async_handoff) {
            cwist_http_response_destroy(res);
            cwist_http_request_destroy(req);
            return;
        }

        bool keep_alive = req->keep_alive && res->keep_alive;
        res->keep_alive = keep_alive;
        bool upgraded = req->upgraded;

        /* During shutdown, answer in flight but mark the connection as
         * closing so the client does not race another request onto it. */
        if (!atomic_load(&g_cwist_running)) {
            res->keep_alive = false;
            keep_alive = false;
        }

        if (req->method == CWIST_HTTP_HEAD) {
            cwist_https_send_response_head(conn, res);
        } else {
            cwist_https_send_response(conn, res);
        }

        bool detached = false;
        if (upgraded) {
            detached = cwist_https_upgrade_handler(conn, req, res);
            if (detached) {
                conn->ssl = NULL;
                conn->fd = -1;
            }
        }

        cwist_http_response_destroy(res);
        cwist_http_request_destroy(req);

        if (!keep_alive || upgraded) return;
    }
}

void cwist_app_priv_static_ssl_http2_handler(cwist_https_connection *conn, void *ctx) {
    cwist_app *app = (cwist_app *)ctx;
    if (!cwist_https_connection_uses_http2(conn)) {
        cwist_app_priv_static_ssl_http1_handler(conn, ctx);
        return;
    }

    cwist_error_t err = cwist_http2_serve_connection_ex(conn, app, static_http2_route_bridge,
                                                        cwist_grpc_http2_hooks());
    if (err.errtype == CWIST_ERR_JSON && err.error.err_json) {
        cJSON_Delete(err.error.err_json);
    }
}
#endif /* __wasi__ (TLS handlers need BoringSSL) */

/**
 * @brief Map a request parse failure to the RFC 9110/9112 error status the
 * client must see before close; 0 means close quietly (EOF/OOM).
 */
static int app_parse_error_status(cwist_http_parse_error_t perr) {
    switch (perr) {
        case CWIST_HTTP_PARSE_MALFORMED: return 400;
        case CWIST_HTTP_PARSE_BODY_TOO_LARGE: return 413;
        case CWIST_HTTP_PARSE_EXPECT_FAILED: return 417;
        case CWIST_HTTP_PARSE_HEADER_OVERFLOW: return 431;
        case CWIST_HTTP_PARSE_URI_TOO_LONG: return 414;
        case CWIST_HTTP_PARSE_TE_UNSUPPORTED: return 501;
        case CWIST_HTTP_PARSE_VERSION_UNSUPPORTED: return 505;
        case CWIST_HTTP_PARSE_METHOD_NOT_IMPLEMENTED: return 501;
        default: return 0;
    }
}

static void app_maybe_send_parse_error(int client_fd, cwist_http_parse_error_t perr) {
    int status = app_parse_error_status(perr);
    if (status > 0) {
        cwist_http_send_error_response(client_fd, status, NULL);
    }
}

/* Async variant: the error goes through the coalescing stash so it cannot
 * overtake responses buffered earlier in the same batch turn. */
static void app_maybe_send_parse_error_async(cwist_http_async_conn_t *conn,
                                             cwist_http_parse_error_t perr) {
    int status = app_parse_error_status(perr);
    if (status > 0) {
        (void)cwist_http_coalesce_error_response(conn, status);
    }
}

/* Flush the coalescing stash at a batch-turn exit.  A parked remainder owns
 * fd/conn from here (it re-arms or closes after draining), so the caller
 * must leave both untouched. */
static cwist_async_action_t app_async_flush_exit(int client_fd, cwist_http_async_conn_t *conn,
                                                 cwist_async_action_t action, bool keep_alive) {
    static _Atomic long dbg_parked;
    int d = cwist_async_debug_enabled();
    cwist_coalesce_flush_status_t fs = cwist_http_coalesce_flush(client_fd, conn, keep_alive);
    if (fs == CWIST_COALESCE_FLUSH_PARKED) {
        if (d) {
            long n = atomic_fetch_add(&dbg_parked, 1) + 1;
            if (n <= 5 || n % 10000 == 0)
                fprintf(stderr, "[async] flush-parked fd=%d total=%ld\n", client_fd, n);
        }
        return CWIST_ASYNC_DEFER;
    }
    if (fs == CWIST_COALESCE_FLUSH_ERROR) return CWIST_ASYNC_CLOSE;
    return action;
}

#ifndef CWIST_PLATFORM_NO_SOCKETS
/* --- Big Dumb Reply privacy rules (issue #706) ---------------------------
 * The reply cache is keyed by method + path only, so it must never hold or
 * replay a response that depends on who is asking.  A request is treated as
 * caller-specific when it carries credentials (Cookie, Authorization); a
 * response when it sets a cookie or its Cache-Control forbids shared reuse
 * (private, no-store, no-cache). */

/** @brief True when @p headers contain a header named @p name. */
static bool app_bdr_has_header(cwist_http_header_node *headers, const char *name) {
    return cwist_http_header_get(headers, name) != NULL;
}

/** @brief True when the request carries credentials or custom auth/security
 *         headers that make its reply per-caller or security-sensitive. */
static bool app_bdr_request_is_private(const cwist_http_request *req) {
    static const char *const private_headers[] = {
        "Cookie",        "Authorization", "Proxy-Authorization", "X-API-Key",
        "X-Auth-Token",  "X-Access-Token", "X-CSRF-Token",       "X-XSRF-Token",
    };
    for (size_t i = 0; i < sizeof(private_headers) / sizeof(private_headers[0]); i++) {
        if (app_bdr_has_header(req->headers, private_headers[i])) return true;
    }
    return false;
}

/** @brief Send an entire cached BDR blob, closing on error or short write. */
static int app_bdr_send_all(int fd, const void *buf, size_t len, bool nonblocking) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
#ifndef CWIST_BAREMETAL
        if (n < 0 && nonblocking && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = {.fd = fd, .events = POLLOUT};
            int pr = poll(&pfd, 1, 5000);
            if (pr > 0 && (pfd.revents & POLLOUT)) continue;
            return -1;
        }
#else
        (void)nonblocking;
#endif
        return -1;
    }
    return 0;
}

/**
 * @brief True when the request asks for part of a representation or makes
 * it conditional, so its reply (206, 304, 412, ...) depends on headers the
 * cache key does not hold (#1551).
 */
static bool app_bdr_request_is_conditional(const cwist_http_request *req) {
    static const char *const names[] = {"Range",    "If-Range",          "If-None-Match",
                                        "If-Match", "If-Modified-Since", "If-Unmodified-Since"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (app_bdr_has_header(req->headers, names[i])) return true;
    }
    return false;
}

/* Longest host + path cache key; longer requests are not cached. */
#define APP_BDR_KEY_MAX 1024

/**
 * @brief Build the cache key for a request: the lower-cased Host followed by
 * the origin-form path ("example.com:8080/index.html"), so virtual hosts
 * served by one app do not share replies (#1551).
 *
 * The host may only hold authority characters (no '/', so the first '/'
 * always starts the path).
 *
 * @return Key length, or 0 when the request must not use the cache (no or
 *         unusual Host, a path that is not origin-form, or a key that does
 *         not fit @p cap).
 */
static size_t app_bdr_build_key(char *out, size_t cap, const char *host, size_t host_len,
                                const char *path, size_t path_len) {
    if (!host || host_len == 0 || !path || path_len == 0 || path[0] != '/') return 0;
    if (host_len >= cap || path_len >= cap - host_len) return 0;
    for (size_t i = 0; i < host_len; i++) {
        unsigned char c = (unsigned char)host[i];
        if (!isalnum(c) && !strchr("-._~:[]", c)) return 0;
        out[i] = (char)tolower(c);
    }
    memcpy(out + host_len, path, path_len);
    out[host_len + path_len] = '\0';
    return host_len + path_len;
}

/** @brief cwist_bdr key for a parsed request (see app_bdr_build_key()). */
static size_t app_bdr_request_key(const cwist_http_request *req, char *out, size_t cap) {
    const char *host = cwist_http_header_get(req->headers, "Host");
    if (!host || !req->path || !req->path->data) return 0;
    return app_bdr_build_key(out, cap, host, strlen(host), req->path->data, req->path->size);
}

/**
 * @brief True when one Cache-Control value names private, no-store or no-cache.
 *
 * Directives are comma separated and matched case-insensitively; a directive
 * with an argument (e.g. private="Set-Cookie") still counts.
 */
static bool app_bdr_cache_control_forbids(const char *value) {
    static const char *const forbidden[] = {"private", "no-store", "no-cache"};
    const char *p = value;
    while (p && *p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        const char *tok = p;
        while (*p && *p != ',' && *p != '=' && *p != ' ' && *p != '\t') p++;
        size_t tlen = (size_t)(p - tok);
        for (size_t i = 0; i < sizeof(forbidden) / sizeof(forbidden[0]); i++) {
            if (tlen == strlen(forbidden[i]) && strncasecmp(tok, forbidden[i], tlen) == 0) {
                return true;
            }
        }
        /* Skip the rest of this directive, including a quoted argument. */
        bool quoted = false;
        while (*p && (quoted || *p != ',')) {
            if (*p == '"') quoted = !quoted;
            p++;
        }
    }
    return false;
}

/** @brief True when the response must not be stored in the shared reply cache. */
static bool app_bdr_response_is_private(const cwist_http_response *res) {
    for (cwist_http_header_node *h = res->headers; h; h = h->next) {
        if (!h->key || !h->key->data) continue;
        if (strcasecmp(h->key->data, "Set-Cookie") == 0) return true;
        if (strcasecmp(h->key->data, "Cache-Control") == 0 && h->value && h->value->data &&
            app_bdr_cache_control_forbids(h->value->data)) {
            return true;
        }
    }
    return false;
}

/** @brief What the classic ingress fast path needs from a raw header block. */
typedef struct {
    const char *host; ///< Host value (OWS trimmed), NULL when absent
    size_t host_len;
    bool close;       ///< Connection carries the "close" option
} app_bdr_raw_info_t;

/** @brief True when a Connection value [p, end) lists the "close" option. */
static bool app_bdr_connection_has_close(const char *p, const char *end) {
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == ',')) p++;
        const char *tok = p;
        while (p < end && *p != ',' && *p != ' ' && *p != '\t' && *p != '\r') p++;
        if (p - tok == 5 && strncasecmp(tok, "close", 5) == 0) return true;
        while (p < end && *p != ',') p++;
    }
    return false;
}

/**
 * @brief Whether a raw request must go through the full parser instead of
 * the classic ingress fast path, which looks up the cache before the request
 * is parsed; otherwise collect its Host and Connection: close.
 *
 * True for a caller-specific request (the raw-buffer form of
 * app_bdr_request_is_private()), for a ranged or conditional one (the form
 * of app_bdr_request_is_conditional(): every If-* field), for a request
 * line that is not HTTP/1.1, and for a missing or repeated Host.  Also
 * true for a request that announces a body: the fast path consumes the
 * header block only, so a request with Content-Length or Transfer-Encoding
 * has to be framed by the parser, otherwise its body bytes would be read
 * as the next request.
 * @param buf Start of the request (request line first).
 * @param hdr_end Position of the CRLFCRLF that ends the header block.
 * @param info Receives Host and the close option when false is returned.
 */
static bool app_bdr_raw_request_needs_parser(const char *buf, const char *hdr_end,
                                             app_bdr_raw_info_t *info) {
    info->host = NULL;
    info->host_len = 0;
    info->close = false;
    const char *line = memchr(buf, '\n', (size_t)(hdr_end - buf));
    if (!line || line - buf < 15 || memcmp(buf, "GET ", 4) != 0 ||
        memcmp(line - 10, " HTTP/1.1\r", 10) != 0)
        return true;
    const char *target_start = buf + 4;
    const char *target_end = line - 10;
    size_t target_len = (size_t)(target_end - target_start);
    if (target_start >= target_end || *target_start != '/') return true;
    if (!cwist_http_origin_target_is_valid(target_start, target_len) ||
        cwist_http_path_needs_normalize(target_start, target_len))
        return true;

    const char *block_end = hdr_end + 2; /* past the final header line's CRLF */
    const char *cur = line + 1;
    while (cur < block_end) {
        const char *eol = memchr(cur, '\n', (size_t)(block_end - cur));
        if (!eol || eol == cur || eol[-1] != '\r') return true;
        const char *line_end = eol - 1; /* points to '\r' */
        size_t line_len = (size_t)(line_end - cur);
        const char *colon = memchr(cur, ':', line_len);
        if (!colon || colon == cur) return true;
        for (const char *p = cur; p < colon; p++) {
            unsigned char c = (unsigned char)*p;
            /* RFC 9110 section 5.6.2 token characters only (rejects whitespace,
             * obs-fold, embedded CR/NUL, and non-token bytes). */
            if (!(isalnum(c) || c == '!' || c == '#' || c == '$' || c == '%' || c == '&' ||
                  c == '\'' || c == '*' || c == '+' || c == '-' || c == '.' || c == '^' ||
                  c == '_' || c == '`' || c == '|' || c == '~')) {
                return true;
            }
        }
        for (const char *p = colon + 1; p < line_end; p++) {
            unsigned char c = (unsigned char)*p;
            /* Reject bare CR, NUL, other CTL bytes (except HTAB), and DEL. */
            if ((c < 0x20 && c != '\t') || c == 0x7f) return true;
        }
        if ((line_len >= 7 && strncasecmp(cur, "Cookie:", 7) == 0) ||
            (line_len >= 14 && strncasecmp(cur, "Authorization:", 14) == 0) ||
            (line_len >= 20 && strncasecmp(cur, "Proxy-Authorization:", 20) == 0) ||
            (line_len >= 10 && strncasecmp(cur, "X-API-Key:", 10) == 0) ||
            (line_len >= 13 && strncasecmp(cur, "X-Auth-Token:", 13) == 0) ||
            (line_len >= 15 && strncasecmp(cur, "X-Access-Token:", 15) == 0) ||
            (line_len >= 13 && strncasecmp(cur, "X-CSRF-Token:", 13) == 0) ||
            (line_len >= 13 && strncasecmp(cur, "X-XSRF-Token:", 13) == 0) ||
            (line_len >= 15 && strncasecmp(cur, "Content-Length:", 15) == 0) ||
            (line_len >= 18 && strncasecmp(cur, "Transfer-Encoding:", 18) == 0) ||
            (line_len >= 7 && strncasecmp(cur, "Expect:", 7) == 0) ||
            (line_len >= 8 && strncasecmp(cur, "Upgrade:", 8) == 0) ||
            (line_len >= 6 && strncasecmp(cur, "Range:", 6) == 0) ||
            (line_len >= 3 && strncasecmp(cur, "If-", 3) == 0)) {
            return true;
        }
        if (line_len >= 5 && strncasecmp(cur, "Host:", 5) == 0) {
            if (info->host) return true; /* repeated Host: let the parser reject it */
            const char *v = cur + 5;
            const char *e = line_end;
            while (v < e && (*v == ' ' || *v == '\t')) v++;
            while (e > v && (e[-1] == ' ' || e[-1] == '\t')) e--;
            if (v == e) return true;
            info->host = v;
            info->host_len = (size_t)(e - v);
        } else if (line_len >= 11 && strncasecmp(cur, "Connection:", 11) == 0) {
            if (app_bdr_connection_has_close(cur + 11, line_end)) info->close = true;
        }
        cur = eol + 1;
    }
    return !info->host;
}
#endif

/**
 * @brief Route and respond to one fully parsed HTTP/1.1 request.
 * Shared by the blocking keep-alive loop and the event-driven async path.
 */
typedef enum {
    APP_SERVE_CLOSE = 0, /* Close the connection. */
    APP_SERVE_KEEPALIVE, /* Connection stays open. */
    APP_SERVE_DEFERRED, /* Handler deferred via cwist_async_defer; skip everything. */
    APP_SERVE_DETACH /* Upgraded fd handed to another owner (WS async); do not close or re-arm. */
} app_serve_result_t;

#ifndef CWIST_PLATFORM_NO_SOCKETS
/* Socket-server request serving: preview1 hosts dispatch in memory instead. */
/* carry/carry_len: bytes the classic handler already read past @p req (its
 * stack buffer dies when it returns on a defer); NULL/0 on the C1M path,
 * whose receive stash outlives the turn. */
static app_serve_result_t app_serve_parsed_request(cwist_app *app, int client_fd,
                                                   cwist_http_request *req, const char *carry,
                                                   size_t carry_len) {
    /* Credentialed requests neither read nor teach the shared cache (#706),
     * nor do ranged or conditional ones (#1551), nor requests on apps with
     * registered middleware (#1861) so rate limiters, WAF, custom auth, and
     * observability middleware cannot be bypassed. The key is Host + path. */
    char bdr_key[APP_BDR_KEY_MAX];
    size_t bdr_key_len = 0;
    bool req_http11 = req->version && req->version->size == 8 &&
                      memcmp(req->version->data, "HTTP/1.1", 8) == 0;
    if (app->bdr_ctx && !app->middlewares && req->method == CWIST_HTTP_GET && req_http11 &&
        (!req->query || req->query->size == 0) && !app_bdr_request_is_private(req) &&
        !app_bdr_request_is_conditional(req)) {
        /* Normalize before building bdr_key so equivalent spellings like
         * "/1/../fixed" share one canonical key and cannot thrash BDR. */
        if (cwist_http_request_path_normalize(req->path) == 0) {
            bdr_key_len = app_bdr_request_key(req, bdr_key, sizeof(bdr_key));
        }
    }

    // --- Big Dumb Reply (Read) ---
    if (bdr_key_len > 0) {
        size_t cached_len = 0;
        bdr_blob_t *bdr_pin = NULL;
        const void *cached_blob;
        if (req->async_conn) {
            /* Keep-alive connections repeat the same route: the per-connection
             * cursor turns the lookup into a content-compare + epoch-validated
             * entry reuse instead of a SipHash + bucket walk per request. */
            cwist_http_async_conn_t *aconn = req->async_conn;
            cached_blob = cwist_bdr_get_pinned_cursor(app->bdr_ctx, "GET", bdr_key, bdr_key_len,
                                                      &cached_len, &bdr_pin, &aconn->bdr_cursor);
        } else {
            cached_blob = cwist_bdr_get_pinned(app->bdr_ctx, "GET", bdr_key, &cached_len, &bdr_pin);
        }
        if (cached_blob && cached_len > 0) {
            bool keep_alive = req->keep_alive;
            if (req->async_conn) {
                cwist_http_async_conn_t *aconn = req->async_conn;
                if (cached_len > CWIST_HTTP_COALESCE_MAX ||
                    aconn->olen + cached_len > CWIST_HTTP_COALESCE_MAX) {
                    /* Non-blocking speculative write + parked POLLOUT remainder
                     * so a slow reader never stalls the C1M reactor thread or
                     * holds an EBR pin across poll() (#1893). */
                    cwist_async_send_status_t as_st = cwist_http_send_raw_async(
                        client_fd, aconn, cached_blob, cached_len, keep_alive);
                    cwist_bdr_unpin(bdr_pin);
                    cwist_http_request_destroy(req);
                    if (as_st == CWIST_ASYNC_SEND_DEFERRED) return APP_SERVE_DEFERRED;
                    if (as_st == CWIST_ASYNC_SEND_KEEPALIVE) return APP_SERVE_KEEPALIVE;
                    return APP_SERVE_CLOSE;
                }
                if (cwist_http_coalesce_append(aconn, cached_blob, cached_len) != 0) {
                    cwist_bdr_unpin(bdr_pin);
                    cwist_http_request_destroy(req);
                    return APP_SERVE_CLOSE;
                }
            } else {
                if (app_bdr_send_all(client_fd, cached_blob, cached_len, false) != 0) {
                    cwist_bdr_unpin(bdr_pin);
                    cwist_http_request_destroy(req);
                    return APP_SERVE_CLOSE;
                }
            }
            cwist_bdr_unpin(bdr_pin);
            cwist_http_request_destroy(req);
            return keep_alive ? APP_SERVE_KEEPALIVE : APP_SERVE_CLOSE;
        }
        if (bdr_pin) cwist_bdr_unpin(bdr_pin);
    }
    // -----------------------------

    /* Share the request arena: saves one arena create/destroy per request and
     * the response is always destroyed just before the request below. */
    cwist_http_response *res = cwist_http_response_create_in_arena(req->arena);
    if (!res) {
        cwist_http_request_destroy(req);
        return APP_SERVE_CLOSE;
    }

    struct timespec start, end;
    uint64_t duration_ms = 0;
    if (bdr_key_len > 0) {
        clock_gettime(CLOCK_MONOTONIC, &start);
    }

    app_stream_sink_t stream_sink = {.fd = client_fd,
                                     .aconn = (cwist_http_async_conn_t *)req->async_conn,
                                     .tls = req->https_conn,
                                     .head_only = req->method == CWIST_HTTP_HEAD};
    res->stream_sink = app_stream_sink_write;
    res->stream_sink_ctx = &stream_sink;

    cwist_app_priv_internal_route_handler(app, req, res);

    /* Deferred-response handoff: ownership of req/res (and the connection)
     * moved to the cwist_async completion path.  Skip the send, BDR learning,
     * and both destroys; ack before returning so the completion may free.
     * The completion writes out-of-band, so coalesced responses buffered
     * from earlier requests in this turn must drain first to preserve
     * response order -- do that before the ack, because once the completion
     * may run it owns the fd/conn.  On flush failure the connection is dead,
     * but req/res ownership already moved to the cwist_async, so closing
     * here would leave the completion holding a dangling conn/fd (UAF, and
     * the response bytes could land on an unrelated fd reuse).  Hand the
     * teardown to the completion instead: ack, then abort it; the abort
     * response send fails on the dead connection and the completion's
     * send-response path closes the conn, which owns close in all outcomes. */
    cwist_async *deferred = cwist_async_dispatch_take(res);
    if (deferred) {
        /* The sink context lives on this stack frame. */
        res->stream_sink = NULL;
        res->stream_sink_ctx = NULL;
        cwist_http_async_conn_t *aconn = (cwist_http_async_conn_t *)req->async_conn;
        bool broken =
            aconn && aconn->olen > 0 && cwist_http_coalesce_flush_blocking(client_fd, aconn) != 0;
        /* Before the ack: afterwards the completion may already re-arm. */
        if (carry_len > 0) cwist_async_set_carry(deferred, carry, carry_len);
        bool detach_tls = aconn && req->https_conn;
        if (detach_tls) aconn->https_conn = NULL;
        cwist_async_dispatch_ack(deferred);
        if (broken) cwist_async_abort(deferred, CWIST_HTTP_INTERNAL_ERROR);
        return detach_tls ? APP_SERVE_DETACH : APP_SERVE_DEFERRED;
    }

    /* WebSocket async handoff (issue #181): the 101 was sent and the fd was
     * handed to the reactor-driven WS path inside cwist_app_priv_internal_route_handler.
     * The HTTP layer must neither close nor re-arm it. When the 101 send was
     * deferred to a parked writer, return APP_SERVE_DEFERRED so aconn remains
     * owned by the parked write until completion. */
    if (req->ws_async_handoff) {
#if defined(CWIST_WS) && defined(CWIST_PLATFORM_HOSTED)
        bool send_deferred = cwist_app_priv_ws_send_deferred;
        cwist_app_priv_ws_send_deferred = false;
#else
        bool send_deferred = false;
#endif
        cwist_http_response_destroy(res);
        cwist_http_request_destroy(req);
        return send_deferred ? APP_SERVE_DEFERRED : APP_SERVE_DETACH;
    }

    /* A producer stream went out through the sink while the handler ran:
     * finish it (terminator, or the head when nothing was written) and do
     * not send the response again. */
    {
        bool keep = false;
        if (app_stream_sink_finish(req, res, &keep)) {
            cwist_http_response_destroy(res);
            cwist_http_request_destroy(req);
            return keep ? APP_SERVE_KEEPALIVE : APP_SERVE_CLOSE;
        }
    }

    /* Route opts are populated during cwist_app_priv_internal_route_handler(); resolve
     * CWIST_ENDPOINT_FIXED here so fixed endpoints are learned on request 1. */
    bool endpoint_fixed = cwist_endpoint_has(req->endpoint_opts, CWIST_ENDPOINT_FIXED);
    if (bdr_key_len > 0 && !endpoint_fixed) {
        clock_gettime(CLOCK_MONOTONIC, &end);
        duration_ms = (end.tv_sec - start.tv_sec) * 1000 + (end.tv_nsec - start.tv_nsec) / 1000000;
    }

    bool handler_closed_conn = req->keep_alive && !res->keep_alive;
    const char *resp_conn = cwist_http_header_get(res->headers, "Connection");
    if (resp_conn && app_bdr_connection_has_close(resp_conn, resp_conn + strlen(resp_conn))) {
        handler_closed_conn = true;
    }
    bool keep_alive = req->keep_alive && res->keep_alive && !handler_closed_conn;
    res->keep_alive = keep_alive;
    bool upgraded = req->upgraded;

    /* During shutdown, answer in flight but mark the connection as closing
     * so the client does not race another request onto it. */
    bool server_running = atomic_load(&g_cwist_running);
    if (!server_running) {
        res->keep_alive = false;
        keep_alive = false;
    }

#ifndef CWIST_PLATFORM_NO_PROC
    if (upgraded && req->https_conn && req->async_conn) {
        cwist_http_async_conn_t *aconn = (cwist_http_async_conn_t *)req->async_conn;
        cwist_https_connection *https = (cwist_https_connection *)req->https_conn;
        if (aconn->olen > 0 && cwist_http_coalesce_flush_blocking(client_fd, aconn) != 0) {
            cwist_http_response_destroy(res);
            cwist_http_request_destroy(req);
            return APP_SERVE_CLOSE;
        }
        cwist_error_t send_err = req->method == CWIST_HTTP_HEAD
                                     ? cwist_https_send_response_head(https, res)
                                     : cwist_https_send_response(https, res);
        bool detached =
            cwist_error_is_ok(&send_err) && cwist_https_upgrade_handler(https, req, res);
        cwist_error_dispose(&send_err);
        if (detached) {
            https->ssl = NULL;
            https->fd = -1;
            aconn->https_conn = NULL;
            cwist_https_close_connection(https);
        }
        cwist_http_response_destroy(res);
        cwist_http_request_destroy(req);
        return detached ? APP_SERVE_DETACH : APP_SERVE_CLOSE;
    }
#endif

    if (!upgraded) {
        // --- Big Dumb Reply (Learn) ---
        /* Serialize before sending: the send releases a pointer body (and
         * a file stream), so a reply stringified afterwards has lost its
         * body bytes while an explicit Content-Length still announces them
         * (#1550). Shared by both C1M and classic paths (#1861). */
        if (bdr_key_len > 0) {
            bool endpoint_file = cwist_endpoint_has(req->endpoint_opts, CWIST_ENDPOINT_FILE);

            uint64_t threshold = (uint64_t)app->bdr_ctx->latency_threshold_ms;

            /* A response that declares Vary differs by request headers the
             * path-keyed cache cannot see (e.g. fragment vs full page), so
             * replaying it for another request would be wrong.  The same
             * holds for credentialed requests and for responses that set a
             * cookie or forbid shared caching (#706).  A file stream or a
             * streamed (chunked) body is not held in memory, so it cannot
             * be captured into a blob.  Only a 200 to an HTTP/1.1 request
             * is replayed to every caller of the key: a 206, 304 or error
             * (even a transient 5xx) must not stand in for it (#1551). */
            bool varies = cwist_http_header_get(res->headers, "Vary") != NULL;
            bool http11 = req->version && req->version->size == 8 &&
                          memcmp(req->version->data, "HTTP/1.1", 8) == 0;
            if (res->status_code == CWIST_HTTP_OK && http11 && server_running &&
                !handler_closed_conn && !endpoint_file && !varies && !res->use_file_stream &&
                !res->stream_mode && (endpoint_fixed || duration_ms > threshold) &&
                !app_bdr_response_is_private(res)) {
                /* Serialize shared BDR blobs with keep-alive so a single
                 * client sending Connection: close never poisons the cached
                 * wire image for keep-alive callers (#1893). */
                bool saved_keep_alive = res->keep_alive;
                res->keep_alive = true;
                cwist_sstring *bdr_learned = cwist_http_stringify_response(res);
                res->keep_alive = saved_keep_alive;
                /* Publish to BDR before writing bytes to the client socket so
                 * an immediate follow-up request from the same client cannot
                 * race ahead of cwist_bdr_put() on another worker thread under
                 * CPU load. */
                if (bdr_learned) {
                    if (endpoint_fixed) {
                        cwist_bdr_put_fixed(app->bdr_ctx, "GET", bdr_key, bdr_learned->data,
                                            bdr_learned->size);
                    } else {
                        cwist_bdr_put(app->bdr_ctx, "GET", bdr_key, bdr_learned->data,
                                      bdr_learned->size);
                    }
                    cwist_sstring_destroy(bdr_learned);
                }
            }
        }

        if (req->async_conn) {
            cwist_http_async_conn_t *aconn = (cwist_http_async_conn_t *)req->async_conn;
            cwist_async_send_status_t as_st =
                aconn->https_conn
                    ? cwist_http_send_response_async(client_fd, res, aconn, keep_alive,
                                                     req->method == CWIST_HTTP_HEAD)
                    : cwist_http_send_response_coalesced(client_fd, res, aconn, keep_alive,
                                                         req->method == CWIST_HTTP_HEAD);
            cwist_http_response_destroy(res);
            cwist_http_request_destroy(req);
            if (as_st == CWIST_ASYNC_SEND_DEFERRED) return APP_SERVE_DEFERRED;
            if (as_st == CWIST_ASYNC_SEND_KEEPALIVE) return APP_SERVE_KEEPALIVE;
            return APP_SERVE_CLOSE;
        }

        /* RFC 9110 section 9.3.2: HEAD replies carry the GET headers (Content-Length
         * included) but no body bytes, for every route. */
        cwist_error_t send_err = (req->method == CWIST_HTTP_HEAD)
                                     ? cwist_http_send_response_head(client_fd, res)
                                     : cwist_http_send_response(client_fd, res);
        if (send_err.error.err_i16 < 0) {
            cwist_http_response_destroy(res);
            cwist_http_request_destroy(req);
            return APP_SERVE_CLOSE;
        }
        // ------------------------------
    }

    keep_alive = keep_alive && res->keep_alive;
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    return (keep_alive && !upgraded) ? APP_SERVE_KEEPALIVE : APP_SERVE_CLOSE;
}
#endif /* __wasi__ */

/**
 * @brief Event-driven HTTP/1.1 handler for the C1M reactor path.
 * Drains the socket without blocking and serves a bounded request batch.
 * Remaining buffered work is posted so other ready connections can run.
 */
#define CWIST_HTTP_REQUESTS_PER_TURN_DEFAULT 16
#define CWIST_HTTP_REQUESTS_PER_TURN_MAX 1024

/* Requests served per reactor callback before yielding to other connections.
 * CWIST_HTTP_BATCH overrides the default; values are clamped to [1, 1024]. */
static unsigned int app_http_requests_per_turn(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *env = getenv("CWIST_HTTP_BATCH");
        long parsed = env ? strtol(env, NULL, 10) : 0;
        if (parsed < 1) parsed = CWIST_HTTP_REQUESTS_PER_TURN_DEFAULT;
        if (parsed > CWIST_HTTP_REQUESTS_PER_TURN_MAX) parsed = CWIST_HTTP_REQUESTS_PER_TURN_MAX;
        v = (int)parsed;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (unsigned int)v;
}

/* Yield granularity inside one batch: after this many served requests, if
 * pipelined bytes remain buffered the loop exits early and the continuation
 * path (cwist_http_async_rearm, http.c) reposts the connection so other
 * ready connections run first.  Defaults to the full batch (legacy behavior);
 * CWIST_HTTP_YIELD_BATCH overrides, clamped to [1, 1024]. */
static unsigned int app_http_yield_batch(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *env = getenv("CWIST_HTTP_YIELD_BATCH");
        long parsed = env ? strtol(env, NULL, 10) : 0;
        if (parsed < 1) parsed = app_http_requests_per_turn();
        if (parsed > CWIST_HTTP_REQUESTS_PER_TURN_MAX) parsed = CWIST_HTTP_REQUESTS_PER_TURN_MAX;
        v = (int)parsed;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (unsigned int)v;
}

#ifndef CWIST_PLATFORM_NO_SOCKETS
static bool app_h2c_preface_candidate(const char *buf, size_t len) {
    static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    if (!buf || len < sizeof(preface) - 1) return false;
    if (memcmp(buf, preface, sizeof(preface) - 1) == 0) return true;

    /* Empty lines before an HTTP/1 request-line are ignored (RFC 9112
     * section 2.2), so they must not make the request look like h2c. */
    size_t start = 0;
    while (start + 1 < len && buf[start] == '\r' && buf[start + 1] == '\n') start += 2;
    buf += start;
    len -= start;

    for (size_t i = 0; i + 1 < len; ++i) {
        if (buf[i] != '\r' || buf[i + 1] != '\n') continue;
        size_t line_len = i;
        /* A request-target that begins with "/" or "*" makes the line an
         * HTTP/1 request-line even when its version field is absent or broken
         * (e.g. "GET /\r\n", "GET / HTTX/1.1\r\n").  Route it to the HTTP/1
         * parser so the client gets the 400/505 it is owed instead of an h2c
         * GOAWAY for what is really a malformed HTTP/1 request (#1499). */
        const char *line_sp = memchr(buf, ' ', line_len);
        if (line_sp && (size_t)(line_sp - buf) + 1 < line_len &&
            (line_sp[1] == '/' || line_sp[1] == '*'))
            return false;
        if (line_len >= 9 && buf[line_len - 9] == ' ') {
            const char *version = buf + line_len - 8;
            /* An HTTP/1-style request-line is HTTP/1, whatever its version:
             * the HTTP/1 parser answers a major other than 1 with 505 (RFC
             * 9110 section 15.6.6). Only the h2 preface ("PRI * HTTP/2.0")
             * and lines that are not request-lines go to the h2c path. */
            if (memcmp(version, "HTTP/", 5) == 0 && version[5] >= '0' && version[5] <= '9' &&
                version[6] == '.' && version[7] >= '0' && version[7] <= '9' &&
                !(line_len >= 4 && memcmp(buf, "PRI ", 4) == 0))
                return false;
        }
        return true;
    }
    return false;
}

/* h2c connections are served by the HTTPS pool, as TLS HTTP/2 is: a pool
 * thread runs the session while it is busy and an idle session is parked,
 * holding no thread (#1584). */
static void app_h2c_pool_handler(cwist_https_connection *conn, void *ctx) {
    cwist_http2_serve_connection_ex(conn, (cwist_app *)ctx, static_http2_route_bridge,
                                    cwist_grpc_http2_hooks());
}

/* GOAWAY(INTERNAL_ERROR) for an h2c connection the server cannot take. */
static void app_h2c_refuse(int client_fd) {
    static const unsigned char goaway[] = {0x00, 0x00, 0x08, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00,
                                           0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02};
#ifdef MSG_NOSIGNAL
    (void)send(client_fd, goaway, sizeof(goaway), MSG_NOSIGNAL | MSG_DONTWAIT);
#else
    (void)send(client_fd, goaway, sizeof(goaway), MSG_DONTWAIT);
#endif
    close(client_fd);
}

cwist_async_action_t cwist_app_http_handler_async(int client_fd, cwist_http_async_conn_t *conn) {
    cwist_app *app = (cwist_app *)conn->user_ctx;
    static _Atomic long dbg_fill_fail, dbg_fatal, dbg_serve_close;
    /* getenv walks the whole environ vector; cache it instead of paying a
     * scan on every event.  The racy recompute is benign (same result). */
    static _Atomic int dbg_cached = -1;
    int d = atomic_load_explicit(&dbg_cached, memory_order_relaxed);
    if (d < 0) {
        d = getenv("CWIST_ASYNC_DEBUG") != NULL;
        atomic_store_explicit(&dbg_cached, d, memory_order_relaxed);
    }
    const bool dbg = (d != 0);

    if (cwist_http_async_conn_fill(conn) != 0) {
        if (dbg) {
            long n = atomic_fetch_add(&dbg_fill_fail, 1) + 1;
            if (n <= 5 || n % 10000 == 0)
                fprintf(stderr,
                        "[async] fill-fail fd=%d total=%ld fatal=%ld serve=%ld errno=%d len=%zu\n",
                        client_fd, n, atomic_load(&dbg_fatal), atomic_load(&dbg_serve_close), errno,
                        conn->len);
        }
        return CWIST_ASYNC_CLOSE;
    }

    /* h2c preface: hand the whole connection, with the bytes already read,
     * to the HTTPS pool. Serving HTTP/2 inline would pin this reactor while
     * the session lives, and every other connection on the loop would stall
     * behind it. The pool owns the fd from here (DETACH: the reactor never
     * touches it again, and the inflight slot is released, as for a TLS
     * connection the pool serves). */
    if (!conn->https_conn && app->use_http2 && app_h2c_preface_candidate(conn->rbuf, conn->len)) {
        if (!cwist_https_serve_cleartext(client_fd, conn->rbuf, conn->len, app_h2c_pool_handler,
                                         app))
            app_h2c_refuse(client_fd);
        return CWIST_ASYNC_DETACH;
    }

    /* One pipeline must not monopolize this reactor's other connections. */
    const unsigned int yield_batch = app_http_yield_batch();
    for (unsigned int handled = 0; handled < app_http_requests_per_turn(); ++handled) {
        cwist_http_request *req = NULL;
        cwist_http_parse_error_t perr = CWIST_HTTP_PARSE_OK;
        cwist_recv_status_t st = cwist_http_receive_request_nb(conn, &req, &perr);
        if (st == CWIST_RECV_NEED_MORE) {
            /* EOF with no complete frame must close, not wait or repost. */
            return app_async_flush_exit(client_fd, conn,
                                        conn->peer_eof ? CWIST_ASYNC_CLOSE : CWIST_ASYNC_REARM,
                                        !conn->peer_eof);
        }
        if (st == CWIST_RECV_FATAL) {
            app_maybe_send_parse_error_async(conn, perr);
            if (dbg) {
                long n = atomic_fetch_add(&dbg_fatal, 1) + 1;
                if (n <= 5 || n % 10000 == 0)
                    fprintf(stderr, "[async] recv-fatal fd=%d total=%ld len=%zu\n", client_fd, n,
                            conn->len);
            }
            return app_async_flush_exit(client_fd, conn, CWIST_ASYNC_CLOSE, false);
        }
        req->client_fd = client_fd;
        req->app = app;
        req->db = app->db;
        req->async_conn = conn;
        req->https_conn = conn->https_conn;
        app_serve_result_t sr = app_serve_parsed_request(app, client_fd, req, NULL, 0);
        /* Deferred: buffered coalesced responses from this turn already
         * drained inside app_serve_parsed_request, before the defer was
         * acked; the completion path owns the fd/conn now (it re-arms or
         * closes, including the flush-failure abort). Nothing to do here. */
        if (sr == APP_SERVE_DEFERRED) {
            return CWIST_ASYNC_DEFER;
        }
        if (sr == APP_SERVE_DETACH) {
            /* fd ownership moved (WebSocket async upgrade, issue #181); the
             * HTTP layer must not close or re-arm it. */
            return CWIST_ASYNC_DETACH;
        }
        if (sr == APP_SERVE_CLOSE) {
            if (dbg) {
                long n = atomic_fetch_add(&dbg_serve_close, 1) + 1;
                if (n <= 5 || n % 10000 == 0)
                    fprintf(stderr, "[async] serve-close fd=%d total=%ld\n", client_fd, n);
            }
            return app_async_flush_exit(client_fd, conn, CWIST_ASYNC_CLOSE, false);
        }
        /* Cooperative yield: buffered pipelined bytes cannot wait for a read
         * event, but serving the whole turn inline serializes every other
         * connection on this reactor.  Exit to the continuation path below,
         * which reposts this connection so it resumes after the ready CQEs. */
        if ((handled + 1) % yield_batch == 0 && conn->len > 0) break;
    }
    if (conn->len > 0) {
        /* Buffered work cannot wait for another read event. The continuation
         * owns fd/conn on success; rearm closes both on failure.  A parked
         * flush owns them instead and re-arms after draining. */
        cwist_coalesce_flush_status_t fs = cwist_http_coalesce_flush(client_fd, conn, true);
        if (fs == CWIST_COALESCE_FLUSH_ERROR) return CWIST_ASYNC_CLOSE;
        if (fs == CWIST_COALESCE_FLUSH_PARKED) {
#ifdef CWIST_PFC_TESTING
            /* Same park counter as app_async_flush_exit: this continuation
             * flush can produce PARKED too (issue #172). The seam has no
             * in-tree caller; declare it so an external harness compiling
             * this file with -DCWIST_PFC_TESTING does not rely on an
             * implicit declaration. */
            extern void cwist_pfc_test_parked(void);
            cwist_pfc_test_parked();
#endif
            return CWIST_ASYNC_DEFER;
        }
        cwist_http_async_rearm(client_fd, conn->reactor, conn);
        return CWIST_ASYNC_DEFER;
    }
    return app_async_flush_exit(
        client_fd, conn, conn->peer_eof ? CWIST_ASYNC_CLOSE : CWIST_ASYNC_REARM, !conn->peer_eof);
}
#endif /* CWIST_PLATFORM_NO_SOCKETS */

#ifndef CWIST_PLATFORM_NO_SOCKETS
void cwist_app_priv_tracked_fd_detach(_Atomic int *tracked_fd, pthread_mutex_t *tracked_fd_mu) {
    if (!tracked_fd || !tracked_fd_mu) return;
    pthread_mutex_lock(tracked_fd_mu);
    atomic_exchange_explicit(tracked_fd, -1, memory_order_acq_rel);
    pthread_mutex_unlock(tracked_fd_mu);
}

bool cwist_app_priv_tracked_fd_attach(_Atomic int *tracked_fd, pthread_mutex_t *tracked_fd_mu,
                                  int client_fd) {
    if (!atomic_load(&g_cwist_running)) return false;
    if (!tracked_fd || !tracked_fd_mu) return true;
    pthread_mutex_lock(tracked_fd_mu);
    bool running = atomic_load(&g_cwist_running) != 0;
    if (running) {
        atomic_store_explicit(tracked_fd, client_fd, memory_order_release);
    }
    pthread_mutex_unlock(tracked_fd_mu);
    return running;
}

static void app_http_handler_run_tracked(int client_fd, cwist_app *app, const char *initial,
                                         size_t initial_len, _Atomic int *tracked_fd,
                                         pthread_mutex_t *tracked_fd_mu);

static void app_http_handler_run(int client_fd, cwist_app *app, const char *initial,
                                 size_t initial_len) {
    app_http_handler_run_tracked(client_fd, app, initial, initial_len, NULL, NULL);
}

void cwist_app_http_handler(int client_fd, void *ctx) {
    app_http_handler_run(client_fd, (cwist_app *)ctx, NULL, 0);
}

void cwist_app_http_handler_resume(int client_fd, void *ctx) {
    cwist_http_carry *carry = (cwist_http_carry *)ctx;
    if (!carry) {
        close(client_fd);
        return;
    }
    app_http_handler_run(client_fd, carry->app, carry->bytes, carry->len);
    free(carry);
}

static void app_http_handler_run_tracked(int client_fd, cwist_app *app, const char *initial,
                                         size_t initial_len, _Atomic int *tracked_fd,
                                         pthread_mutex_t *tracked_fd_mu) {
    /* A resumed connection is already HTTP/1.1; never sniff an h2c preface. */
    if (app->use_http2 && initial_len == 0) {
        char peek_buf[64];
        ssize_t peeked = recv(client_fd, peek_buf, sizeof(peek_buf), MSG_PEEK);
        if (peeked > 0 && app_h2c_preface_candidate(peek_buf, (size_t)peeked)) {
            /* The preface is still in the socket (MSG_PEEK). */
            cwist_app_priv_tracked_fd_detach(tracked_fd, tracked_fd_mu);
            if (cwist_https_serve_cleartext(client_fd, NULL, 0, app_h2c_pool_handler, app)) return;
            if (!cwist_app_priv_tracked_fd_attach(tracked_fd, tracked_fd_mu, client_fd)) {
                close(client_fd);
                return;
            }
            /* No HTTPS pool in this process: serve on this thread. */
            cwist_https_connection conn = {.fd = client_fd,
                                           .ssl = NULL,
                                           .negotiated_http2 = true,
                                           .negotiated_protocol = CWIST_HTTPS_PROTOCOL_HTTP2};
            cwist_http2_serve_connection_ex(&conn, app, static_http2_route_bridge,
                                            cwist_grpc_http2_hooks());
            cwist_app_priv_tracked_fd_detach(tracked_fd, tracked_fd_mu);
            close(client_fd);
            return;
        }
    }

    /* Stack buffer: the ingress read path allocates nothing. Aligned to a
     * 64-byte cache line. */
    _Alignas(64) char read_buf[CWIST_HTTP_READ_BUFFER_SIZE];
    size_t buf_len = 0;
    read_buf[0] = '\0';
    if (initial_len > 0) {
        /* The carry came out of this same buffer size, minus the NUL slot. */
        if (initial_len > sizeof(read_buf) - 1) {
            cwist_app_priv_tracked_fd_detach(tracked_fd, tracked_fd_mu);
            close(client_fd);
            return;
        }
        memcpy(read_buf, initial, initial_len);
        buf_len = initial_len;
        read_buf[buf_len] = '\0';
    }

    while (true) {
        // --- Zero-Alloc Ingress Fast-Path for Cached / Fixed BDR Endpoints ---
        if (app->bdr_ctx && !app->middlewares) {
            while (true) {
                if (buf_len == 0) {
                    /* Keep-alive wait for the next request: a shutting-down
                     * classic pool closes idle connections (http_live.h). */
                    if (!cwist_http_live_idle_enter()) {
                        cwist_app_priv_tracked_fd_detach(tracked_fd, tracked_fd_mu);
                        close(client_fd);
                        return;
                    }
                    ssize_t bytes = recv(client_fd, read_buf, sizeof(read_buf) - 1, 0);
                    cwist_http_live_idle_leave();
                    if (bytes <= 0) {
                        if (bytes < 0 && errno == EINTR) continue;
                        cwist_app_priv_tracked_fd_detach(tracked_fd, tracked_fd_mu);
                        close(client_fd);
                        return;
                    }
                    buf_len = (size_t)bytes;
                    read_buf[buf_len] = '\0';
                }

                char *hdr_end = (char *)cwist_simd_find_crlfcrlf(read_buf, buf_len);
                app_bdr_raw_info_t raw_info;
                if (hdr_end &&
                    (read_buf[0] == 'G' && read_buf[1] == 'E' && read_buf[2] == 'T' &&
                     read_buf[3] == ' ') &&
                    !app_bdr_raw_request_needs_parser(read_buf, hdr_end, &raw_info)) {
                    const char *path_start = read_buf + 4;
                    const char *path_end =
                        (const char *)memchr(path_start, ' ', (size_t)(hdr_end - path_start));
                    if (path_end) {
                        /* Same Host + path key as the parsed path. */
                        char path_tmp[512];
                        size_t plen = (size_t)(path_end - path_start);
                        size_t key_len =
                            memchr(path_start, '?', plen)
                                ? 0
                                : app_bdr_build_key(path_tmp, sizeof(path_tmp), raw_info.host,
                                                    raw_info.host_len, path_start, plen);
                        if (key_len > 0) {
                            size_t cached_len = 0;
                            /* Pinned for the whole write: an unpinned blob
                             * can be retired while send() still reads it. */
                            bdr_blob_t *bdr_pin = NULL;
                            const unsigned char *cached_blob = cwist_bdr_get_pinned(
                                app->bdr_ctx, "GET", path_tmp, &cached_len, &bdr_pin);
                            if (cached_blob && cached_len > 0) {
                                size_t sent = 0;
                                while (sent < cached_len) {
                                    ssize_t sret = send(client_fd, cached_blob + sent,
                                                        cached_len - sent, MSG_NOSIGNAL);
                                    if (sret < 0 && errno == EINTR) continue;
                                    if (sret <= 0) break;
                                    sent += (size_t)sret;
                                }
                                cwist_bdr_unpin(bdr_pin);
                                /* A reply cut short cannot be followed by
                                 * another one on this connection, and a
                                 * request that sent "Connection: close"
                                 * ends it (#1551). */
                                if (sent < cached_len || raw_info.close) {
                                    cwist_app_priv_tracked_fd_detach(tracked_fd, tracked_fd_mu);
                                    close(client_fd);
                                    return;
                                }
                                size_t consumed = (size_t)(hdr_end + 4 - read_buf);
                                if (buf_len > consumed) {
                                    memmove(read_buf, read_buf + consumed, buf_len - consumed);
                                    buf_len -= consumed;
                                    read_buf[buf_len] = '\0';
                                } else {
                                    buf_len = 0;
                                    read_buf[0] = '\0';
                                }
                                continue;
                            }
                            if (bdr_pin) cwist_bdr_unpin(bdr_pin);
                        }
                    }
                }
                break;
            }
        }

        cwist_http_parse_error_t perr = CWIST_HTTP_PARSE_OK;
        cwist_http_request *req =
            cwist_http_receive_request(client_fd, read_buf, sizeof(read_buf), &buf_len, &perr);
        if (!req) {
            app_maybe_send_parse_error(client_fd, perr);
            break;
        }
        req->client_fd = client_fd;
        req->app = app;
        req->db = app->db;

        /* app_serve_parsed_request() may hand the fd off to an async or WS
         * owner that closes it concurrently; stop exposing it to reap first. */
        cwist_app_priv_tracked_fd_detach(tracked_fd, tracked_fd_mu);
#if defined(CWIST_PLATFORM_HOSTED)
        _Atomic int *prev_tracked_fd = cwist_app_priv_tls_tracked_fd;
        pthread_mutex_t *prev_tracked_fd_mu = cwist_app_priv_tls_tracked_fd_mu;
        cwist_app_priv_tls_tracked_fd = tracked_fd;
        cwist_app_priv_tls_tracked_fd_mu = tracked_fd_mu;
#endif
        app_serve_result_t sr = app_serve_parsed_request(app, client_fd, req, read_buf, buf_len);
#if defined(CWIST_PLATFORM_HOSTED)
        cwist_app_priv_tls_tracked_fd = prev_tracked_fd;
        cwist_app_priv_tls_tracked_fd_mu = prev_tracked_fd_mu;
#endif
        if (sr == APP_SERVE_DEFERRED) {
            /* The async completion owns the fd now; it re-arms on the pool
             * (keep-alive) or closes, resuming with any pipelined bytes
             * copied onto the handle.  Do not close here. */
            return;
        }
        if (sr == APP_SERVE_DETACH) {
            /* fd ownership moved to another subsystem (e.g. the reverse
             * proxy's raw tunnel relay for a WebSocket upgrade). That owner
             * closes it; the HTTP layer must not close or re-arm it. */
            return;
        }
        if (sr == APP_SERVE_CLOSE) {
            break;
        }
        if (!cwist_app_priv_tracked_fd_attach(tracked_fd, tracked_fd_mu, client_fd)) {
            break;
        }
    }

    cwist_app_priv_tracked_fd_detach(tracked_fd, tracked_fd_mu);
    close(client_fd);
}

static int cwist_app_make_socket(struct sockaddr_storage *addr, const char *address, uint16_t port,
                                 uint16_t backlog) {
#ifdef __wasi__
    return cwist_make_socket_ipv4((struct sockaddr_in *)addr, address, port, backlog);
#else
    return cwist_make_socket_dual((struct sockaddr_in6 *)addr, address, port, backlog);
#endif
}
#endif /* CWIST_PLATFORM_NO_SOCKETS (socket serving machinery) */
#endif /* __EMSCRIPTEN__ (socket serving machinery) */

#if defined(CWIST_PLATFORM_HOSTED)
/* Multiport listeners are socket/UDP machinery; WASM hosts never bind. */
#ifndef CWIST_MULTIPORT_MAX_PORTS
#define CWIST_MULTIPORT_MAX_PORTS 64
#endif

typedef struct cwist_multiport_slot {
    unsigned short port;
    cwist_app *app;
    bool detached;
    struct cwist_multiport_slot *next;
} cwist_multiport_slot;

typedef struct cwist_multiport_h3_listener {
    unsigned short port;
    int udp_fd;
    pthread_t thread;
    bool thread_started;
    bool running;
    cwist_app *app;
    cwist_http3_context *ctx;
} cwist_multiport_h3_listener;

typedef struct cwist_multiport_group {
    cwist_app *root;
    unsigned short public_port;
    cwist_multiport_slot *slots;
    cwist_multiport_h3_listener h3_listeners[CWIST_MULTIPORT_MAX_PORTS];
    size_t h3_listener_count;
    struct cwist_multiport_group *next;
} cwist_multiport_group;

static pthread_mutex_t g_cwist_multiport_groups_mu = PTHREAD_MUTEX_INITIALIZER;
static cwist_multiport_group *g_cwist_multiport_groups = NULL;

/**
 * @brief Build a counted multiport descriptor from an explicit pointer and length.
 * @param ports Source port array. A zero value stops copying for compatibility.
 * @param count Number of source elements.
 * @return Counted multiport descriptor with valid=false on construction failure.
 */
cwist_multiport_t cwist_create_multiport_from_array(const unsigned short *ports, size_t count) {
    cwist_multiport_t result;
    memset(&result, 0, sizeof(result));
    result.valid = false;

    if (count > CWIST_MULTIPORT_MAX_PORTS) {
        return result;
    }
    if (!ports && count > 0) {
        return result;
    }

    for (size_t i = 0; i < count; i++) {
        if (ports[i] == 0) {
            break;
        }
        result.ports[result.count++] = ports[i];
    }

    result.valid = true;
    return result;
}

/**
 * @brief The root app of a detached multiport sub-app, or NULL.
 * @param app App to look up.
 */
cwist_app *cwist_app_priv_multiport_root_of(cwist_app *app) {
    cwist_app *root = NULL;
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    for (cwist_multiport_group *group = g_cwist_multiport_groups; group; group = group->next) {
        for (cwist_multiport_slot *slot = group->slots; slot; slot = slot->next) {
            if (slot->detached && slot->app == app) {
                root = group->root;
                break;
            }
        }
        if (root) break;
    }
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
    return root;
}

/**
 * @brief Find the multiport group attached to a root app.
 * Caller must hold g_cwist_multiport_groups_mu.
 * @param root Root application pointer.
 * @return Existing group, or NULL when none exists.
 */
static cwist_multiport_group *cwist_multiport_find_group_locked(cwist_app *root) {
    cwist_multiport_group *group = g_cwist_multiport_groups;
    while (group) {
        if (group->root == root) return group;
        group = group->next;
    }
    return NULL;
}

/**
 * @brief Get or create the multiport group for a root app.
 * @param root Root application pointer.
 * @return Group object, or NULL on allocation failure.
 */
static cwist_multiport_group *cwist_multiport_get_group(cwist_app *root) {
    if (!root) return NULL;
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    cwist_multiport_group *group = cwist_multiport_find_group_locked(root);
    if (group) {
        pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
        return group;
    }

    group = (cwist_multiport_group *)cwist_alloc(sizeof(*group));
    if (!group) {
        pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
        return NULL;
    }
    memset(group, 0, sizeof(*group));
    group->root = root;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(group);
    group->next = g_cwist_multiport_groups;
    g_cwist_multiport_groups = group;
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
    return group;
}

/**
 * @brief Find a per-port multiport slot.
 * Caller must hold g_cwist_multiport_groups_mu.
 * @param group Group to inspect.
 * @param port TCP port to match.
 * @return Matching slot, or NULL.
 */
static cwist_multiport_slot *cwist_multiport_find_slot_locked(cwist_multiport_group *group,
                                                              unsigned short port) {
    if (!group) return NULL;
    cwist_multiport_slot *slot = group->slots;
    while (slot) {
        if (slot->port == port) return slot;
        slot = slot->next;
    }
    return NULL;
}

/**
 * @brief Remove references to an app from every multiport group.
 * @param app Application being destroyed or detached externally.
 */
void cwist_app_priv_multiport_unlink_app(cwist_app *app) {
    if (!app) return;
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    cwist_multiport_group *group = g_cwist_multiport_groups;
    while (group) {
        cwist_multiport_slot **link = &group->slots;
        while (*link) {
            cwist_multiport_slot *slot = *link;
            if (slot->app == app) {
                *link = slot->next;
                cwist_free(slot);
                continue;
            }
            link = &slot->next;
        }
        group = group->next;
    }
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
}

/**
 * @brief Stop every HTTP/3 fan-out listener attached to a multiport group.
 * @param group Multiport group that owns the listener array.
 */
static void cwist_multiport_h3_stop_group(cwist_multiport_group *group) {
    if (!group) return;
    size_t count = group->h3_listener_count;
    for (size_t i = 0; i < count; i++) {
        cwist_multiport_h3_listener *listener = &group->h3_listeners[i];
        if (listener->ctx) {
            __atomic_store_n(&listener->ctx->running, 0, __ATOMIC_RELEASE);
        }
        /* Join before close: the listener thread may be inside recvmmsg() on
         * udp_fd, and closing under it races with the read. The loop notices
         * ctx->running within its poll timeout and exits on its own. */
        if (listener->thread_started) {
            pthread_join(listener->thread, NULL);
            listener->thread_started = false;
            listener->running = false;
        }
        if (listener->udp_fd >= 0) {
            close(listener->udp_fd);
            listener->udp_fd = -1;
        }
    }
#ifdef CWIST_HTTP3
    cwist_http3_context *to_destroy[CWIST_MULTIPORT_MAX_PORTS];
    size_t destroy_count = 0;
    pthread_mutex_lock(&g_app_tls_reload_mu);
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    for (size_t i = 0; i < group->h3_listener_count; i++) {
        cwist_multiport_h3_listener *listener = &group->h3_listeners[i];
        if (listener->ctx && destroy_count < CWIST_MULTIPORT_MAX_PORTS) {
            to_destroy[destroy_count++] = listener->ctx;
        }
        listener->ctx = NULL;
    }
    group->h3_listener_count = 0;
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
    pthread_mutex_unlock(&g_app_tls_reload_mu);
    for (size_t i = 0; i < destroy_count; i++) {
        cwist_http3_destroy_context(to_destroy[i]);
    }
#else
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    group->h3_listener_count = 0;
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
#endif
}

#ifdef CWIST_HTTP3
/**
 * @brief Collect all live multiport HTTP/3 contexts owned by @p app.
 * Caller must hold g_app_tls_reload_mu so collected contexts cannot be
 * destroyed concurrently by cwist_multiport_h3_stop_group().
 */
static int cwist_multiport_h3_collect_contexts(cwist_app *app, cwist_http3_context ***out,
                                               size_t *out_count) {
    *out = NULL;
    *out_count = 0;
    if (!app) return 0;
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    size_t n = 0;
    for (cwist_multiport_group *g = g_cwist_multiport_groups; g; g = g->next) {
        for (size_t i = 0; i < g->h3_listener_count; i++) {
            if (g->h3_listeners[i].app == app && g->h3_listeners[i].ctx) n++;
        }
    }
    if (n == 0) {
        pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
        return 0;
    }
    cwist_http3_context **arr = (cwist_http3_context **)cwist_alloc(n * sizeof(*arr));
    if (!arr) {
        pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
        return -1;
    }
    size_t idx = 0;
    for (cwist_multiport_group *g = g_cwist_multiport_groups; g; g = g->next) {
        for (size_t i = 0; i < g->h3_listener_count; i++) {
            if (g->h3_listeners[i].app == app && g->h3_listeners[i].ctx) {
                arr[idx++] = g->h3_listeners[i].ctx;
            }
        }
    }
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
    *out = arr;
    *out_count = idx;
    return 0;
}
#endif

/**
 * @brief Destroy sub-apps owned by a root multiport group and remove that group.
 * @param root Root application being destroyed.
 */
void cwist_app_priv_multiport_destroy_owned_subapps(cwist_app *root) {
    if (!root) return;
    cwist_multiport_group *victim = NULL;
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    cwist_multiport_group **link = &g_cwist_multiport_groups;
    while (*link) {
        cwist_multiport_group *group = *link;
        if (group->root != root) {
            link = &group->next;
            continue;
        }
        *link = group->next;
        victim = group;
        break;
    }
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
    if (!victim) return;

    cwist_multiport_h3_stop_group(victim);

    cwist_multiport_slot *slot = victim->slots;
    while (slot) {
        cwist_multiport_slot *next = slot->next;
        if (slot->detached && slot->app && slot->app != root) {
            cwist_app *sub_app = slot->app;
            slot->app = NULL;
            cwist_app_destroy(sub_app);
        }
        cwist_free(slot);
        slot = next;
    }

    cwist_free(victim);
}


/**
 * @brief Clone middleware nodes while preserving callback order.
 * @param src Source middleware list.
 * @param ok Receives false on allocation failure.
 * @return Cloned list, or NULL for an empty source or on OOM.
 */
static cwist_middleware_node *cwist_middleware_clone(cwist_middleware_node *src, bool *ok) {
    if (ok) *ok = true;
    cwist_middleware_node *head = NULL;
    cwist_middleware_node **tail = &head;
    while (src) {
        cwist_middleware_node *node = (cwist_middleware_node *)cwist_alloc(sizeof(*node));
        if (!node) {
            while (head) {
                cwist_middleware_node *next = head->next;
                cwist_free(head);
                head = next;
            }
            if (ok) *ok = false;
            return NULL;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(node);
        node->func = src->func;
        /* Like a cloned route, a cloned extended middleware shares the source's
         * context without owning it: the source app releases it once. */
        node->func_ex = src->func_ex;
        node->user_ctx = src->user_ctx;
        node->destroy = NULL;
        node->is_ex = src->is_ex;
        node->next = NULL;
        *tail = node;
        tail = &node->next;
        src = src->next;
    }
    return head;
}

/**
 * @brief Clone per-status error handlers.
 * @param src Source error-handler list.
 * @param ok Receives false on allocation failure.
 * @return Cloned list, or NULL for an empty source or on OOM.
 */
static cwist_error_handler_entry *cwist_error_handlers_clone(cwist_error_handler_entry *src,
                                                             bool *ok) {
    if (ok) *ok = true;
    cwist_error_handler_entry *head = NULL;
    cwist_error_handler_entry **tail = &head;
    while (src) {
        cwist_error_handler_entry *entry = (cwist_error_handler_entry *)cwist_alloc(sizeof(*entry));
        if (!entry) {
            while (head) {
                cwist_error_handler_entry *next = head->next;
                cwist_free(head);
                head = next;
            }
            if (ok) *ok = false;
            return NULL;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(entry);
        entry->status_code = src->status_code;
        entry->handler = src->handler;
        entry->next = NULL;
        *tail = entry;
        tail = &entry->next;
        src = src->next;
    }
    return head;
}

/**
 * @brief Clone static directory mappings into an independent list.
 * @param src Source static-dir list.
 * @param ok Receives false on allocation failure.
 * @return Cloned list, or NULL for an empty source or on OOM.
 */
static cwist_static_dir *cwist_static_dirs_clone(cwist_static_dir *src, bool *ok) {
    if (ok) *ok = true;
    cwist_static_dir *head = NULL;
    cwist_static_dir **tail = &head;
    while (src) {
        cwist_static_dir *entry = (cwist_static_dir *)cwist_alloc(sizeof(*entry));
        if (!entry) goto oom;
        entry->url_prefix = cwist_strdup(src->url_prefix);
        entry->fs_root = cwist_strdup(src->fs_root);
        entry->cache_control = src->cache_control ? cwist_strdup(src->cache_control) : NULL;
        entry->next = NULL;
        if (!entry->url_prefix || !entry->fs_root ||
            (src->cache_control && !entry->cache_control)) {
            cwist_free(entry->url_prefix);
            cwist_free(entry->fs_root);
            cwist_free(entry->cache_control);
            cwist_free(entry);
            goto oom;
        }
        if (cwist_full_gc_enabled()) {
            cwist_gc_scope_disown(entry);
            cwist_gc_scope_disown(entry->url_prefix);
            cwist_gc_scope_disown(entry->fs_root);
            cwist_gc_scope_disown(entry->cache_control);
        }
        *tail = entry;
        tail = &entry->next;
        src = src->next;
    }
    return head;

oom:
    while (head) {
        cwist_static_dir *next = head->next;
        cwist_free(head->url_prefix);
        cwist_free(head->fs_root);
        cwist_free(head->cache_control);
        cwist_free(head);
        head = next;
    }
    if (ok) *ok = false;
    return NULL;
}

/**
 * @brief Fork a root app into an independent sub-app for one port.
 * @param src Root application to clone.
 * @return Tunable sub-application, or NULL on failure.
 */
static cwist_app *cwist_app_clone_for_multiport(cwist_app *src) {
    if (!src) return NULL;
    cwist_app *dst = cwist_app_create();
    if (!dst) return NULL;

    cwist_route_table *router = cwist_app_priv_route_table_clone(src->router);
    if (!router) {
        cwist_app_destroy(dst);
        return NULL;
    }
    cwist_app_priv_route_table_destroy(dst->router);
    dst->router = router;

    dst->port = src->port;
    dst->use_http2 = src->use_http2;
    dst->use_https2 = src->use_https2;
    dst->use_http3 = src->use_http3;
    dst->use_https3 = src->use_https3;
    dst->error_handler = src->error_handler;
    dst->max_mem_space = src->max_mem_space;
    dst->pqc_layer_enabled = src->pqc_layer_enabled;
    if (!src->bdr_ctx) {
        cwist_app_configure_bdr(dst, 0, 0, 0);
    }
    if (src->tls_groups) {
        dst->tls_groups = cwist_strdup(src->tls_groups);
        if (!dst->tls_groups) {
            cwist_app_destroy(dst);
            return NULL;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(dst->tls_groups);
    }
    dst->wt_handler = src->wt_handler;

    bool clone_ok = false;
    dst->middlewares = cwist_middleware_clone(src->middlewares, &clone_ok);
    if (!clone_ok) {
        cwist_app_destroy(dst);
        return NULL;
    }
    dst->error_handlers = cwist_error_handlers_clone(src->error_handlers, &clone_ok);
    if (!clone_ok) {
        cwist_app_destroy(dst);
        return NULL;
    }
    dst->static_dirs = cwist_static_dirs_clone(src->static_dirs, &clone_ok);
    if (!clone_ok) {
        cwist_app_destroy(dst);
        return NULL;
    }
    if (cwist_assets_clone(&dst->assets, src->assets) != 0) {
        cwist_app_destroy(dst);
        return NULL;
    }
    if (cwist_grpc_routes_clone(dst, src) != 0) {
        cwist_app_destroy(dst);
        return NULL;
    }

    if (src->use_ssl && src->cert_path && src->key_path) {
        dst->use_https2 = src->use_https2;
        dst->use_https3 = src->use_https3;
        cwist_error_t err = cwist_app_use_https(dst, src->cert_path, src->key_path);
        bool ok = cwist_error_is_ok(&err);
        cwist_error_dispose(&err);
        if (!ok) {
            cwist_app_destroy(dst);
            return NULL;
        }
    }
    if (src->use_http3) {
        cwist_error_t err = cwist_app_use_http3(dst, true);
        bool ok = cwist_error_is_ok(&err);
        cwist_error_dispose(&err);
#ifdef CWIST_HTTP3
        if (!ok) {
            cwist_app_destroy(dst);
            return NULL;
        }
#else
        (void)ok;
#endif
    }
    if (src->h3_ctx && dst->h3_ctx) {
        cwist_multiport_h3_copy_tunables(dst->h3_ctx, src->h3_ctx);
    }
    if (src->db_path && !src->nuke_enabled) {
        cwist_error_t err = cwist_app_use_db(dst, src->db_path);
        bool ok = cwist_error_is_ok(&err);
        cwist_error_dispose(&err);
        if (!ok) {
            cwist_app_destroy(dst);
            return NULL;
        }
    }
    /* The cloned session middleware reads its settings from req->app, so a
     * detached port needs the root's secret, cookie name and max age, or it
     * generates its own secret and rejects the root's sessions (#999). The
     * DB and Redis pools are reached through the root by the getters. */
    if (src->session_secret && cwist_app_use_session(dst, src->session_secret) != 0) {
        cwist_app_destroy(dst);
        return NULL;
    }
    if (src->session_name) cwist_app_set_session_name(dst, src->session_name);
    if (src->session_max_age > 0) cwist_app_set_session_max_age(dst, src->session_max_age);
    cwist_app_priv_refresh_https_request_handler(dst);
    return dst;
}

/**
 * @brief Detach one additional multiport port into an independent sub-app.
 * @param app_ref Address of the root app pointer.
 * @param port Additional TCP port to detach.
 * @return Detached sub-app for per-port tuning, or NULL on failure.
 */
cwist_app *cwist_multiport_get_app(cwist_app **app_ref, unsigned short port) {
    cwist_app *root = app_ref ? *app_ref : NULL;
    if (!root || port == 0 || port == (unsigned short)root->port) return NULL;

    cwist_multiport_group *group = cwist_multiport_get_group(root);
    if (!group) return NULL;

    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    cwist_multiport_slot *slot = cwist_multiport_find_slot_locked(group, port);
    if (slot) {
        cwist_app *existing = slot->detached ? slot->app : NULL;
        pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
        return existing;
    }
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);

    cwist_app *sub_app = cwist_app_clone_for_multiport(root);
    if (!sub_app) return NULL;
    sub_app->port = port;

    slot = (cwist_multiport_slot *)cwist_alloc(sizeof(*slot));
    if (!slot) {
        cwist_app_destroy(sub_app);
        return NULL;
    }
    slot->port = port;
    slot->app = sub_app;
    slot->detached = true;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(slot);

    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    cwist_multiport_slot *raced = cwist_multiport_find_slot_locked(group, port);
    if (raced) {
        cwist_app *existing = raced->detached ? raced->app : NULL;
        pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
        cwist_free(slot);
        cwist_app_destroy(sub_app);
        return existing;
    }
    slot->next = group->slots;
    group->slots = slot;
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
    return sub_app;
}

typedef struct cwist_multiport_http_client {
    _Atomic int client_fd;
    pthread_mutex_t fd_mu;
    cwist_app *app;
    pthread_t tid;
    _Atomic bool done;
    struct cwist_multiport_http_client *next;
} cwist_multiport_http_client;

#define CWIST_MULTIPORT_MAX_CLEAR_CLIENTS_DEFAULT 256u
#define CWIST_MULTIPORT_MAX_CLEAR_CLIENTS_LIMIT 4096u

static pthread_mutex_t g_multiport_clients_mu = PTHREAD_MUTEX_INITIALIZER;
static cwist_multiport_http_client *g_multiport_clients = NULL;
static size_t g_multiport_client_count = 0;

static size_t cwist_multiport_max_clear_clients(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *env = getenv("CWIST_MULTIPORT_MAX_CLIENTS");
        long parsed = env ? strtol(env, NULL, 10) : 0;
        if (parsed < 1) parsed = (long)CWIST_MULTIPORT_MAX_CLEAR_CLIENTS_DEFAULT;
        if ((unsigned long)parsed > CWIST_MULTIPORT_MAX_CLEAR_CLIENTS_LIMIT)
            parsed = (long)CWIST_MULTIPORT_MAX_CLEAR_CLIENTS_LIMIT;
        v = (int)parsed;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (size_t)v;
}

static void *cwist_multiport_http_client_thread(void *arg) {
    cwist_multiport_http_client *client = (cwist_multiport_http_client *)arg;
    if (!client) return NULL;
    int fd = atomic_load_explicit(&client->client_fd, memory_order_acquire);
    if (fd >= 0) {
        app_http_handler_run_tracked(fd, client->app, NULL, 0, &client->client_fd, &client->fd_mu);
    }
    atomic_store_explicit(&client->done, true, memory_order_release);
    return NULL;
}

static void cwist_multiport_reap_clear_clients(bool join_all) {
    pthread_mutex_lock(&g_multiport_clients_mu);
    cwist_multiport_http_client **pp = &g_multiport_clients;
    while (*pp) {
        cwist_multiport_http_client *client = *pp;
        bool done = atomic_load_explicit(&client->done, memory_order_acquire);
        if (!done && !join_all) {
            pp = &client->next;
            continue;
        }
        *pp = client->next;
        if (g_multiport_client_count > 0) g_multiport_client_count--;
        if (!done) {
            pthread_mutex_lock(&client->fd_mu);
            int fd = atomic_load_explicit(&client->client_fd, memory_order_acquire);
            if (fd >= 0) {
                shutdown(fd, SHUT_RDWR);
            }
            pthread_mutex_unlock(&client->fd_mu);
        }
        pthread_mutex_unlock(&g_multiport_clients_mu);
        pthread_join(client->tid, NULL);
        pthread_mutex_destroy(&client->fd_mu);
        cwist_free(client);
        pthread_mutex_lock(&g_multiport_clients_mu);
        pp = &g_multiport_clients;
    }
    pthread_mutex_unlock(&g_multiport_clients_mu);
}

static int cwist_multiport_add_port(unsigned short *ports, size_t *count, unsigned short port) {
    if (!ports || !count || port == 0) return -1;
    for (size_t i = 0; i < *count; i++) {
        if (ports[i] == port) return 0;
    }
    if (*count >= CWIST_MULTIPORT_MAX_PORTS) return -1;
    ports[*count] = port;
    (*count)++;
    return 0;
}

static int cwist_multiport_set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/**
 * @brief Back off after an accept() failure caused by resource exhaustion.
 *
 * EMFILE, ENFILE, ENOBUFS and ENOMEM leave the pending connection in the
 * backlog, so the listener stays readable and retrying at once spins this
 * thread at 100% CPU without serving anyone. Sleep briefly instead and let
 * the caller go back to poll().
 * @param err errno value from accept().
 * @return true when @p err was a resource error and the caller backed off.
 */
static bool cwist_multiport_accept_backoff(int err) {
    switch (err) {
        case EMFILE:
        case ENFILE:
        case ENOBUFS:
        case ENOMEM: {
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 100L * 1000L * 1000L}; /* 100 ms */
            nanosleep(&ts, NULL);
            return true;
        }
        default: return false;
    }
}

static void cwist_multiport_close_all(struct pollfd *pfds, size_t count) {
    if (!pfds) return;
    for (size_t i = 0; i < count; i++) {
        if (pfds[i].fd >= 0) {
            close(pfds[i].fd);
            pfds[i].fd = -1;
        }
    }
}

static int cwist_multiport_start_clear_client(int client_fd, cwist_app *app) {
    cwist_multiport_reap_clear_clients(false);
    size_t max_clients = cwist_multiport_max_clear_clients();

    pthread_mutex_lock(&g_multiport_clients_mu);
    if (g_multiport_client_count >= max_clients) {
        pthread_mutex_unlock(&g_multiport_clients_mu);
        static const char busy[] =
            "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        (void)send(client_fd, busy, sizeof(busy) - 1, MSG_NOSIGNAL);
        close(client_fd);
        return -1;
    }
    pthread_mutex_unlock(&g_multiport_clients_mu);

    cwist_multiport_http_client *payload =
        (cwist_multiport_http_client *)cwist_alloc(sizeof(*payload));
    if (!payload) {
        close(client_fd);
        return -1;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(payload);

    atomic_init(&payload->client_fd, client_fd);
    pthread_mutex_init(&payload->fd_mu, NULL);
    payload->app = app;
    atomic_store_explicit(&payload->done, false, memory_order_relaxed);
    payload->next = NULL;

    pthread_mutex_lock(&g_multiport_clients_mu);
    if (g_multiport_client_count >= max_clients ||
        pthread_create(&payload->tid, NULL, cwist_multiport_http_client_thread, payload) != 0) {
        pthread_mutex_unlock(&g_multiport_clients_mu);
        pthread_mutex_destroy(&payload->fd_mu);
        close(client_fd);
        cwist_free(payload);
        return -1;
    }
    payload->next = g_multiport_clients;
    g_multiport_clients = payload;
    g_multiport_client_count++;
    pthread_mutex_unlock(&g_multiport_clients_mu);
    return 0;
}

/**
 * @brief Check whether a counted multiport descriptor contains a port.
 * @param ports Counted multiport descriptor.
 * @param port TCP port to find.
 * @return true when the port is present.
 */
static bool cwist_multiport_contains(cwist_multiport_t ports, unsigned short port) {
    for (size_t i = 0; i < ports.count; i++) {
        if (ports.ports[i] == port) return true;
    }
    return false;
}

/**
 * @brief Resolve the app assigned to a bound port.
 * @param group Multiport group for the root app.
 * @param root Root app used by non-detached ports.
 * @param port Bound TCP port.
 * @return Detached sub-app for the port, or root when not detached.
 */
static cwist_app *cwist_multiport_bound_app(cwist_multiport_group *group, cwist_app *root,
                                            unsigned short port) {
    cwist_app *resolved = root;
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    cwist_multiport_slot *slot = cwist_multiport_find_slot_locked(group, port);
    if (slot && slot->detached && slot->app) {
        resolved = slot->app;
    }
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
    return resolved;
}

/**
 * @brief Copy HTTP/3 tunables from one context into another fresh context.
 * @param dst Destination runtime context.
 * @param src Source template context.
 */
static void cwist_multiport_h3_copy_tunables(cwist_http3_context *dst,
                                             const cwist_http3_context *src) {
    if (!dst || !src) return;
    dst->push_enabled = src->push_enabled;
    dst->early_data_enabled = src->early_data_enabled;
    dst->allow_migration = src->allow_migration;
    dst->datagram_enabled = src->datagram_enabled;
    dst->datagram_cb = src->datagram_cb;
    dst->datagram_user_ctx = src->datagram_user_ctx;
    dst->datagram_conn_cb = src->datagram_conn_cb;
    dst->datagram_conn_user_ctx = src->datagram_conn_user_ctx;
    dst->wt_handler = src->wt_handler;
    dst->idle_timeout_ms = src->idle_timeout_ms;
    dst->handshake_timeout_ms = src->handshake_timeout_ms;
    dst->ping_period_ms = src->ping_period_ms;
    dst->noprogress_timeout_ms = src->noprogress_timeout_ms;
}

#ifdef CWIST_HTTP3
/**
 * @brief Create a fresh HTTP/3 context for one multiport UDP listener.
 * @param app Application whose protocol settings should be copied.
 * @param out Receives the newly allocated HTTP/3 context.
 * @return Tagged CWIST error describing success or failure.
 */
static cwist_error_t cwist_multiport_h3_context_create(cwist_app *app, cwist_http3_context **out) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !out) {
        err.error.err_i16 = -1;
        return err;
    }
    *out = NULL;

    if (app->use_https3) {
        if (!app->cert_path || !app->key_path) {
            err.error.err_i16 = -1;
            return err;
        }
        err = cwist_http3_init_context(out, app->cert_path, app->key_path);
    } else if (app->use_http3) {
        err = cwist_http3_init_context_ephemeral(out);
    } else {
        err.error.err_i16 = 0;
        return err;
    }

    if (cwist_error_is_ok(&err) && *out) {
        if (app->h3_ctx) {
            cwist_multiport_h3_copy_tunables(*out, app->h3_ctx);
        }
        if (cwist_app_priv_apply_pqc_to_http3_ctx(app, *out) != 0) {
            cwist_http3_destroy_context(*out);
            *out = NULL;
            err.error.err_i16 = CWIST_FAILURE;
        }
    }
    return err;
}

/**
 * @brief Bind a UDP socket for one HTTP/3 multiport listener.
 * @param port UDP port to bind.
 * @return UDP socket fd on success, or -1 on failure.
 */
static int cwist_multiport_bind_udp(unsigned short port) {
    int udp_fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (udp_fd < 0) return -1;

    struct sockaddr_in6 udp_addr;
    memset(&udp_addr, 0, sizeof(udp_addr));
    udp_addr.sin6_family = AF_INET6;
    udp_addr.sin6_addr = in6addr_any;
    udp_addr.sin6_port = htons(port);

    int opt = 1;
    setsockopt(udp_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    opt = 0;
    setsockopt(udp_fd, IPPROTO_IPV6, IPV6_V6ONLY, &opt, sizeof(opt));
    opt = 1;
#ifdef SO_REUSEPORT
    if (cwist_reuseport_enabled()) {
        setsockopt(udp_fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
    }
#endif
    int rcvbuf = 2 * 1024 * 1024;
    int sndbuf = 2 * 1024 * 1024;
    setsockopt(udp_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    setsockopt(udp_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    if (bind(udp_fd, (struct sockaddr *)&udp_addr, sizeof(udp_addr)) != 0) {
        close(udp_fd);
        return -1;
    }
    return udp_fd;
}

/**
 * @brief Run one HTTP/3 multiport listener thread.
 * @param arg Pointer to cwist_multiport_h3_listener.
 * @return Always NULL.
 */
static void *cwist_multiport_h3_thread(void *arg) {
    cwist_multiport_h3_listener *listener = (cwist_multiport_h3_listener *)arg;
    if (!listener || !listener->ctx || !listener->app) return NULL;
    cwist_http3_server_loop(listener->udp_fd, listener->ctx, static_http3_route_bridge,
                            listener->app);
    listener->running = false;
    return NULL;
}
#endif /* CWIST_HTTP3 (multiport fan-out context, UDP bind, listener thread) */

/**
 * @brief Start one HTTP/3 UDP fan-out listener for a bound port.
 * @param group Multiport group that owns the listener slot.
 * @param app Application assigned to the port.
 * @param port UDP/TCP port number.
 * @return 0 on success, or -1 on failure.
 */
static int cwist_multiport_h3_start_one(cwist_multiport_group *group, cwist_app *app,
                                        unsigned short port) {
#ifdef CWIST_HTTP3
    if (!group || !app || (!app->use_http3 && !app->use_https3)) return 0;
    if (group->h3_listener_count >= CWIST_MULTIPORT_MAX_PORTS) return -1;

    cwist_multiport_h3_listener *listener = &group->h3_listeners[group->h3_listener_count];
    memset(listener, 0, sizeof(*listener));
    listener->port = port;
    listener->udp_fd = -1;
    listener->app = app;

    cwist_error_t err = cwist_multiport_h3_context_create(app, &listener->ctx);
    bool ctx_ok = cwist_error_is_ok(&err) && listener->ctx != NULL;
    cwist_error_dispose(&err);
    if (!ctx_ok) {
        if (listener->ctx) {
            cwist_http3_destroy_context(listener->ctx);
            listener->ctx = NULL;
        }
        return -1;
    }

    listener->udp_fd = cwist_multiport_bind_udp(port);
    if (listener->udp_fd < 0) {
        cwist_http3_destroy_context(listener->ctx);
        listener->ctx = NULL;
        return -1;
    }

    if (pthread_create(&listener->thread, NULL, cwist_multiport_h3_thread, listener) != 0) {
        close(listener->udp_fd);
        listener->udp_fd = -1;
        cwist_http3_destroy_context(listener->ctx);
        listener->ctx = NULL;
        return -1;
    }

    listener->thread_started = true;
    listener->running = true;
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    group->h3_listener_count++;
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
    if (__atomic_load_n(&g_cwist_udp_fd, __ATOMIC_SEQ_CST) < 0) {
        __atomic_store_n(&g_cwist_udp_fd, listener->udp_fd, __ATOMIC_SEQ_CST);
    }
    printf("CWIST multiport HTTP/3 fan-out listening on UDP port %hu\n", port);
#else
    /* HTTP/3 compiled out (CWIST_HTTP3=0): no fan-out listeners to start. */
    (void)group;
    (void)app;
    (void)port;
#endif
    return 0;
}

/**
 * @brief Start HTTP/3 UDP fan-out listeners for every bound multiport app.
 * @param group Multiport group.
 * @param root Root application.
 * @param bind_ports Bound TCP port list.
 * @param port_count Number of entries in bind_ports.
 * @return 0 on success, or -1 on any listener failure.
 */
static int cwist_multiport_h3_start_all(cwist_multiport_group *group, cwist_app *root,
                                        const unsigned short *bind_ports, size_t port_count) {
    if (!group || !root || !bind_ports) return -1;
    cwist_multiport_h3_stop_group(group);
    for (size_t i = 0; i < port_count; i++) {
        cwist_app *port_app = cwist_multiport_bound_app(group, root, bind_ports[i]);
        if (cwist_multiport_h3_start_one(group, port_app, bind_ports[i]) != 0) {
            cwist_multiport_h3_stop_group(group);
            return -1;
        }
    }
    return 0;
}

/**
 * @brief Validate protocol combinations for a port-bound application.
 * @param app Application assigned to the port.
 * @param port Port number used for diagnostics.
 * @return 0 when valid, or -1 when invalid.
 */
static int cwist_multiport_validate_port_app(cwist_app *app, unsigned short port) {
    if (!app) return -1;
    if (cwist_app_priv_config_has_null_middleware(app)) {
        fprintf(stderr, "Port %hu invalid: cwist_app_use() was given a NULL middleware.\n",
                port);
        return -1;
    }
    if (app->use_ssl && app->use_http2) {
        fprintf(stderr, "Port %hu invalid: cleartext HTTP/2 cannot share a TLS listener.\n", port);
        return -1;
    }
    if (!app->use_ssl && app->use_https2) {
        fprintf(stderr, "Port %hu invalid: HTTPS/2 requires cwist_app_use_https.\n", port);
        return -1;
    }
    if (app->use_ssl && !app->ssl_ctx) {
        fprintf(stderr, "Port %hu invalid: SSL enabled but context not initialized.\n", port);
        return -1;
    }
    if (app->use_http3 && app->use_https3) {
        fprintf(stderr,
                "Port %hu invalid: ephemeral HTTP/3 and TLS HTTP/3 cannot both be enabled.\n",
                port);
        return -1;
    }
    if (app->use_https3 && (!app->cert_path || !app->key_path)) {
        fprintf(stderr, "Port %hu invalid: HTTPS/3 requires certificate and key paths.\n", port);
        return -1;
    }
    return 0;
}

/**
 * @brief Check whether any bound app needs the HTTPS worker pool.
 * @param group Multiport group.
 * @param root Root application.
 * @param bind_ports Bound port list.
 * @param port_count Number of entries in bind_ports.
 * @return true when at least one assigned app uses TLS over TCP.
 */
static bool cwist_multiport_needs_https_pool(cwist_multiport_group *group, cwist_app *root,
                                             const unsigned short *bind_ports, size_t port_count) {
    for (size_t i = 0; i < port_count; i++) {
        cwist_app *port_app = cwist_multiport_bound_app(group, root, bind_ports[i]);
        /* TLS, or cleartext HTTP/2, which the HTTPS pool serves too. */
        if (port_app && (port_app->use_ssl || port_app->use_http2)) return true;
    }
    return false;
}

/**
 * @brief Facade listener that serves one cwist_app over multiple TCP ports.
 *
 * The additional ports are counted in cwist_multiport_t so callers can pass a
 * normal C array through cwist_create_multiport().
 */
static int cwist_app_multiport_serve(cwist_app **app_ref, unsigned short public_port,
                                     cwist_multiport_t ports) {
    cwist_app_tune_system();

    cwist_app *app = app_ref ? *app_ref : NULL;
    if (!app || public_port == 0 || !ports.valid) return -1;
    app->port = public_port;

    cwist_multiport_group *group = cwist_multiport_get_group(app);
    if (!group) return -1;
    group->public_port = public_port;

    for (cwist_multiport_slot *slot = group->slots; slot; slot = slot->next) {
        if (slot->detached && slot->port == public_port) {
            fprintf(stderr, "cwist_multiport_get_app cannot detach the public/default port %hu.\n",
                    public_port);
            return -1;
        }
        if (slot->detached && !cwist_multiport_contains(ports, slot->port)) {
            fprintf(
                stderr,
                "Detached multiport sub-app port %hu is not present in the multiport descriptor.\n",
                slot->port);
            return -1;
        }
    }

    if (app->use_ssl && app->use_http2) {
        fprintf(stderr,
                "Assertion failed: Cannot use cleartext HTTP/2 and HTTPS on the same port.\n");
        return -1;
    }
    if (!app->use_ssl && app->use_https2) {
        fprintf(
            stderr,
            "Assertion failed: Cannot use HTTPS/2 without configuring SSL via cwist_app_use_https.\n");
        return -1;
    }
    if (app->use_ssl && !app->ssl_ctx) {
        fprintf(stderr, "SSL enabled but context not initialized.\n");
        return -1;
    }

    unsigned short bind_ports[CWIST_MULTIPORT_MAX_PORTS];
    size_t port_count = 0;
    if (cwist_multiport_add_port(bind_ports, &port_count, public_port) != 0) {
        return -1;
    }
    for (size_t i = 0; i < ports.count; i++) {
        if (cwist_multiport_add_port(bind_ports, &port_count, ports.ports[i]) != 0) {
            fprintf(stderr, "cwist_app_multiport supports up to %d total ports.\n",
                    CWIST_MULTIPORT_MAX_PORTS);
            return -1;
        }
    }

    for (size_t i = 0; i < port_count; i++) {
        cwist_app *port_app = cwist_multiport_bound_app(group, app, bind_ports[i]);
        if (cwist_multiport_validate_port_app(port_app, bind_ports[i]) != 0) {
            return -1;
        }
    }
    bool needs_https_pool = cwist_multiport_needs_https_pool(group, app, bind_ports, port_count);

    struct pollfd pfds[CWIST_MULTIPORT_MAX_PORTS];
    for (size_t i = 0; i < port_count; i++) {
        pfds[i].fd = -1;
        pfds[i].events = POLLIN;
        pfds[i].revents = 0;
    }

    for (size_t i = 0; i < port_count; i++) {
        struct sockaddr_storage addr;
        int fd = cwist_app_make_socket(&addr, "0.0.0.0", bind_ports[i], 32768);
        if (fd < 0) {
            perror("Failed to bind multiport listener");
            cwist_multiport_close_all(pfds, i);
            return -1;
        }
        if (cwist_multiport_set_nonblocking(fd) != 0) {
            perror("Failed to set multiport listener non-blocking");
            close(fd);
            cwist_multiport_close_all(pfds, i);
            return -1;
        }
        pfds[i].fd = fd;
        printf("CWIST multiport facade listening on TCP port %hu\n", bind_ports[i]);
    }

    if (cwist_multiport_h3_start_all(group, app, bind_ports, port_count) != 0) {
        fprintf(stderr, "Failed to initialize multiport HTTP/3 fan-out.\n");
        cwist_multiport_close_all(pfds, port_count);
        return -1;
    }

    if (needs_https_pool && https_pool_init() != 0) {
        fprintf(stderr, "Failed to initialize HTTPS worker pool.\n");
        cwist_multiport_h3_stop_group(group);
        cwist_multiport_close_all(pfds, port_count);
        return -1;
    }

    if (!app->mem_manager) {
        cwist_app_priv_mem_init(app);
    }
    if (app->mem_manager &&
        !__atomic_load_n(&app->mem_manager->watcher_running, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&app->mem_manager->watcher_running, true, __ATOMIC_RELEASE);
        if (pthread_create(&app->mem_manager->watcher_thread, NULL, cwist_app_priv_mem_watcher, app) != 0) {
            __atomic_store_n(&app->mem_manager->watcher_running, false, __ATOMIC_RELEASE);
            app->mem_manager->watcher_thread = 0;
        }
    }

    __atomic_store_n(&g_cwist_listen_fd, pfds[0].fd, __ATOMIC_SEQ_CST);
    printf("CWIST App running on %zu TCP ports via multiport facade (SSL: %s)\n", port_count,
           app->use_ssl ? "On" : "Off");

    while (atomic_load(&g_cwist_running)) {
        int ready = poll(pfds, (nfds_t)port_count, 1000);
        if (ready < 0) {
            if (errno == EINTR) continue;
            perror("cwist_app_multiport poll");
            break;
        }
        if (ready == 0) {
            cwist_multiport_reap_clear_clients(false);
            continue;
        }

        for (size_t i = 0; i < port_count; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;

            while (atomic_load(&g_cwist_running)) {
                struct sockaddr_in peer;
                socklen_t peer_len = sizeof(peer);
                int client_fd = accept(pfds[i].fd, (struct sockaddr *)&peer, &peer_len);
                if (client_fd < 0) {
                    int accept_err = errno;
                    if (accept_err == EAGAIN || accept_err == EWOULDBLOCK || accept_err == EINTR)
                        break;
                    if (accept_err == EBADF || accept_err == EINVAL || accept_err == ENOTSOCK) {
                        atomic_store(&g_cwist_running, 0);
                        break;
                    }
                    if (cwist_multiport_accept_backoff(accept_err)) break;
                    continue;
                }

                /* The listeners are non-blocking. On macOS and the BSDs an
                 * accepted socket inherits that, and the blocking handlers
                 * below would end the connection on the first EAGAIN, before
                 * the request arrived. Linux never inherits it. */
                int client_fl = fcntl(client_fd, F_GETFL, 0);
                if (client_fl >= 0 && (client_fl & O_NONBLOCK))
                    fcntl(client_fd, F_SETFL, client_fl & ~O_NONBLOCK);

                int nodelay = 1;
                setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

                cwist_app *port_app = cwist_multiport_bound_app(group, app, bind_ports[i]);
                if (port_app->use_ssl) {
                    https_pool_submit(client_fd, port_app->ssl_ctx, static_ssl_handler, port_app);
                } else {
                    cwist_multiport_start_clear_client(client_fd, port_app);
                }
            }
        }
        cwist_multiport_reap_clear_clients(false);
    }

    /* cwist_shutdown_request() takes g_cwist_listen_fd and closes it. Take
     * it back here first: if shutdown already closed pfds[0].fd, that number
     * may belong to a file another thread opened since, so it must not be
     * closed (or polled) again below. */
    if (__atomic_exchange_n(&g_cwist_listen_fd, -1, __ATOMIC_SEQ_CST) != pfds[0].fd) {
        pfds[0].fd = -1;
    }
    cwist_multiport_reap_clear_clients(true);
    if (needs_https_pool) {
        https_pool_destroy();
    }
    cwist_multiport_h3_stop_group(group);
    cwist_multiport_close_all(pfds, port_count);
    __atomic_store_n(&g_cwist_udp_fd, -1, __ATOMIC_SEQ_CST);

    if (app->mem_manager) {
        __atomic_store_n(&app->mem_manager->watcher_running, false, __ATOMIC_RELEASE);
        if (app->mem_manager->watcher_thread) {
            pthread_join(app->mem_manager->watcher_thread, NULL);
            app->mem_manager->watcher_thread = 0;
        }
    }

    printf("[CWIST] Multiport facade shutdown complete.\n");
    return 0;
}

int cwist_app_multiport(cwist_app **app_ref, unsigned short public_port, cwist_multiport_t ports) {
    signal(SIGPIPE, SIG_IGN);
    cwist_shutdown_install_handlers();
    int rc = cwist_app_multiport_serve(app_ref, public_port, ports);
    cwist_shutdown_restore_handlers();
    return rc;
}
#endif /* __EMSCRIPTEN__ (multiport) */

#if defined(CWIST_PLATFORM_HOSTED)
struct h3_thread_payload {
    int udp_fd;
    cwist_app *app;
};

static void *h3_server_thread_func(void *arg) {
#ifdef CWIST_HTTP3
    struct h3_thread_payload *payload = arg;
    cwist_http3_server_loop(payload->udp_fd, payload->app->h3_ctx, static_http3_route_bridge,
                            payload->app);
    free(payload);
#else
    /* HTTP/3 compiled out (CWIST_HTTP3=0). */
    (void)arg;
#endif
    return NULL;
}
#endif /* __EMSCRIPTEN__ */

/**
 * @brief Apply a CWIST_PROFILE preset before the per-variable env reads in
 * cwist_app_listen().  Each setenv() call uses overwrite=0 so any variable
 * already present in the caller's environment takes precedence.
 *
 * Profiles:
 *   performance - maximize request throughput: C1M enabled, glibc arena cap,
 *                 tighter reactor drain chunk (8 events between post drains),
 *                 larger per-turn HTTP batch so a hot connection yields less.
 *   lowmem      - minimize resident memory: C1M enabled, glibc arena capped,
 *                 worker count capped at 2 so total RSS scales with fewer
 *                 processes (throughput trades off against memory).
 *   lowlat      - minimize per-request latency: classic thread-pool mode,
 *                 sub-millisecond median at moderate concurrency.
 *   default     - C1M enabled with reactor drain chunk 8; also applied when
 *                 CWIST_PROFILE is unset, so the built-in app baseline uses
 *                 the tighter drain chunk instead of the reactor's 64-event
 *                 fallback. Explicit env vars still win (overwrite=0).
 */
void cwist_apply_profile(void) {
    const char *profile = getenv("CWIST_PROFILE");
    if (!profile || profile[0] == '\0' || strcmp(profile, "default") == 0) {
        setenv("CWIST_C1M_MODE", "1", 0);
        setenv("CWIST_REACTOR_DRAIN_CHUNK", "8", 0);
        return;
    }

    if (strcmp(profile, "performance") == 0) {
        setenv("CWIST_C1M_MODE", "1", 0);
        setenv("CWIST_MALLOC_ARENA_MAX", "1", 0);
        setenv("CWIST_REACTOR_DRAIN_CHUNK", "8", 0);
        setenv("CWIST_HTTP_BATCH", "64", 0);
        printf("[CWIST] profile: performance\n");
    } else if (strcmp(profile, "lowmem") == 0) {
        setenv("CWIST_C1M_MODE", "1", 0);
        setenv("CWIST_MALLOC_ARENA_MAX", "1", 0);
        setenv("CWIST_WORKERS", "2", 0);
        printf("[CWIST] profile: lowmem\n");
    } else if (strcmp(profile, "lowlat") == 0) {
        setenv("CWIST_C1M_MODE", "0", 0);
        printf("[CWIST] profile: lowlat\n");
    } else {
        fprintf(stderr, "[CWIST] unknown CWIST_PROFILE value \"%s\"; using defaults\n", profile);
        setenv("CWIST_C1M_MODE", "1", 0);
        setenv("CWIST_REACTOR_DRAIN_CHUNK", "8", 0);
    }
}

/**
 * @brief Initialize runtime services and enter the HTTP or HTTPS server loop.
 * @param app Application instance to run.
 * @param port TCP port to bind.
 * @return 0 on success, or -1 when initialization, bind, or worker shutdown fails.
 */
int cwist_app_listen(cwist_app *app, int port) {
    return cwist_app_listen_ex(app, port, 0, -1);
}

#if !defined(__EMSCRIPTEN__) && !defined(CWIST_PLATFORM_NO_SOCKETS)
static int app_listen_serve(cwist_app *app, int port, int workers_override, int c1m_override);
#endif

int cwist_app_listen_ex(cwist_app *app, int port, int workers_override, int c1m_override) {
#if defined(__EMSCRIPTEN__) || defined(CWIST_PLATFORM_NO_SOCKETS)
    (void)port;
    (void)workers_override;
    (void)c1m_override;
    if (app) app->port = port;
    return -1; /* WASM hosts drive requests through cwist_app_dispatch_memory() */
#else
#ifndef CWIST_PLATFORM_NO_PROC
    // Ignore SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif
    /* SIGTERM/SIGINT request a graceful stop only while this server runs:
     * the caller's own handlers are back in place when it returns, on every
     * path (including in forked workers, which also return here). */
    cwist_shutdown_install_handlers();
    int rc = app_listen_serve(app, port, workers_override, c1m_override);
    cwist_shutdown_restore_handlers();
    return rc;
#endif
}

#if !defined(__EMSCRIPTEN__) && !defined(CWIST_PLATFORM_NO_SOCKETS)
/* Body of cwist_app_listen_ex() between installing and restoring the
 * shutdown signal handlers. */
static int app_listen_serve(cwist_app *app, int port, int workers_override, int c1m_override) {
    cwist_app_tune_system();
    cwist_apply_profile();
    if (!app) return -1;
    app->port = port;

    if (cwist_app_priv_config_has_null_middleware(app)) {
        fprintf(stderr, "[CWIST] refusing to listen: cwist_app_use() was given a NULL "
                        "middleware, so a configured protection (auth, rate limit, ...) "
                        "is missing.\n");
        return -1;
    }

    // Validate protocol combinations for the same port
    if (app->use_ssl) {
        if (app->use_http2) {
            fprintf(stderr,
                    "[CWIST] Invalid protocol configuration: Cannot use cleartext HTTP/2 and HTTPS on the same port.\n");
            return -1;
        }
#ifdef CWIST_PLATFORM_NO_PROC
        fprintf(stderr, "TLS is not available on WASI (no BoringSSL); serve cleartext.\n");
        return -1;
#else
        if (!app->ssl_ctx) {
            fprintf(stderr, "SSL enabled but context not initialized.\n");
            return -1;
        }
#endif
    } else {
        if (app->use_https2) {
            fprintf(
                stderr,
                "[CWIST] Invalid protocol configuration: Cannot use HTTPS/2 without configuring SSL via cwist_app_use_https.\n");
            return -1;
        }
    }

    if (app->use_http3 && app->use_https3) {
        fprintf(
            stderr,
            "[CWIST] Invalid protocol configuration: Cannot use both ephemeral HTTP/3 and TLS HTTP/3 simultaneously on the same port.\n");
        return -1;
    }

    /* Create the shared TCP listen socket before forking workers.
     * With SO_REUSEPORT each worker process gets its own accept queue and the
     * kernel load-balances incoming connections.  Creating it here avoids the
     * previous anti-pattern where workers forked before binding and inherited
     * threads that do not exist in the child. */
    struct sockaddr_storage addr;
    int server_fd = cwist_app_make_socket(&addr, "0.0.0.0", port, 32768);
    if (server_fd < 0) {
        perror("Failed to bind port");
        return -1;
    }
    if (port == 0) {
        struct sockaddr_storage bound_addr;
        socklen_t bound_len = sizeof(bound_addr);
        if (getsockname(server_fd, (struct sockaddr *)&bound_addr, &bound_len) == 0) {
            if (bound_addr.ss_family == AF_INET) {
                port = ntohs(((struct sockaddr_in *)&bound_addr)->sin_port);
            } else if (bound_addr.ss_family == AF_INET6) {
                port = ntohs(((struct sockaddr_in6 *)&bound_addr)->sin6_port);
            }
            app->port = port;
        }
    }
    __atomic_store_n(&g_cwist_listen_fd, server_fd, __ATOMIC_SEQ_CST);

    /* Bind the HTTP/3 UDP socket before forking as well.  The thread that
     * services it is started per-process after the fork. */
    int udp_fd = -1;
#if defined(CWIST_HTTP3) && !defined(CWIST_PLATFORM_NO_PROC)
    if (app->h3_ctx && (app->use_http3 || app->use_https3)) {
        udp_fd = cwist_multiport_bind_udp(port);
        if (udp_fd < 0) perror("Failed to bind UDP port for HTTP/3");
    }
#endif

    // Fork worker processes before any threads are created.
    int workers = 1;
    const char *workers_env = getenv("CWIST_WORKERS");
    if (workers_override > 0) {
        workers = workers_override;
    } else if (workers_env) {
        if (strcmp(workers_env, "auto") == 0) {
            long cores = get_cpu_cores();
            workers = (cores > 0) ? (int)cores : 1;
        } else {
            char *end = NULL;
            long v = strtol(workers_env, &end, 10);
            workers = (end != workers_env && *end == '\0' && v >= 1 && v <= INT_MAX) ? (int)v : 1;
        }
    } else {
        // Default: one worker process per online core. PR #333 retuned this
        // to cores/3 citing a p99 win at moderate concurrency on a dedicated
        // 12-core box, but the retune failed the latency regression gate on
        // every CI run afterwards (5/5 runs across three CPU models, mean
        // latency 2-3x the same-CPU median; the 100 prior runs at
        // one-per-core had never failed). Local A/B on a 4-core taskset
        // emulation of the CI runner (wrk -t4 -c400, 10s after warmup):
        // 4 workers = 1.12ms mean / ~192k rps, 2 workers = 1.9-2.3ms mean /
        // ~205k rps - the retune buys ~5% throughput for ~1.8x mean latency
        // at high connection counts, and on shared CI vCPUs the latency cost
        // is larger still. CWIST's default profile is the ultra-low-latency
        // classic pool; deployments that prefer fewer, busier workers can
        // set CWIST_WORKERS explicitly.
        long cores = get_cpu_cores();
        workers = (cores > 0) ? (int)cores : 1;
    }
    if (workers < 1) workers = 1;

#if defined(__GLIBC__)
    /* Experimental (issue #25, ROADMAP.md v3.5): cap glibc's per-process
     * arena count before forking, so the setting is inherited by every
     * worker. mallopt() state is plain process memory, not something a
     * live fork() can "share back" afterward - COW means a child's first
     * write to any inherited page (which malloc always does) forks its own
     * private copy immediately, so there's no way to keep multiple
     * processes pointed at one mutable arena. What *is* achievable is
     * capping how many arenas each process can independently accumulate:
     * by default glibc lets internal thread contention grow up to
     * ncpus*8 arenas *per process* (each worker here forks before
     * creating its own watcher/HTTP-3 threads, so every worker can hit
     * that ceiling independently) - with N worker processes that's a
     * multiplicative blow-up, and each extra arena is its own mmap'd
     * region that adds directly to RSS. CWIST_MALLOC_ARENA_MAX=1 forces
     * every worker down to its single main arena regardless of how many
     * threads it spins up afterward. Unset by default: preserves today's
     * behavior exactly. Measured against the mimalloc A/B in that issue
     * and adopted (PR #35, merged) after winning on every metric - the CI
     * benchmark job keeps confirming that decision on every run, this is
     * not an open question anymore, just still opt-in rather than a
     * default so existing deployments' behavior never changes silently. */
    const char *arena_max_env = getenv("CWIST_MALLOC_ARENA_MAX");
    if (arena_max_env && arena_max_env[0]) {
        char *end = NULL;
        long arena_max = strtol(arena_max_env, &end, 10);
        if (end && *end == '\0' && arena_max >= 0 && arena_max <= INT_MAX) {
            mallopt(M_ARENA_MAX, (int)arena_max);
        }
    }
#endif

    /* Prime libttak's TSC calibration before forking workers. calibrate_tsc()
     * sleeps for 10 ms (timing.c) and is triggered lazily by the first
     * ttak_get_tick_count_ns() call - which used to arrive with the first
     * request's arena creation inside each worker process, adding ~10 ms to
     * that worker's first request. The calibrated g_tsc_freq_ghz/g_tsc_scale
     * globals are plain process memory, so fork children inherit the values
     * copy-on-write and never repeat the sleep. */
#ifndef CWIST_PLATFORM_NO_PROC
    (void)ttak_get_tick_count_ns();
#endif
    /* Create the shared metrics registry before forking, so all workers
     * count into one set of values (#1672). */
    (void)cwist_metrics_registry();

    bool is_worker_child = false;
    pid_t worker_pids[workers > 1 ? workers - 1 : 1];
    size_t worker_count = 0;
#ifndef CWIST_PLATFORM_NO_PROC
    int child_idx = 0;
    pid_t master_pid = getpid();
    for (int i = 1; i < workers; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            is_worker_child = true;
            child_idx = i;
#if defined(__linux__)
            /* A worker must not outlive its master. The master stops its
             * workers on a graceful shutdown, but if it is killed outright
             * (SIGKILL, a crash) the workers would keep the port and serve
             * as orphans. Ask the kernel for a SIGTERM, which runs the same
             * graceful stop, when the master dies; check once in case it
             * died before the request took effect. */
            prctl(PR_SET_PDEATHSIG, SIGTERM);
            if (getppid() != master_pid) raise(SIGTERM);
#endif
            break;
        } else if (pid < 0) {
            perror("fork worker failed");
            break;
        } else {
            worker_pids[worker_count++] = pid;
        }
    }

#if defined(__linux__) && defined(_GNU_SOURCE)
    /* Keep each worker inside its inherited affinity mask (including sparse IDs). */
    if (workers > 1 && cwist_app_pin_worker((size_t)(is_worker_child ? child_idx : 0)) < 0) {
        /* On failure, retain the inherited mask rather than guessing a CPU ID. */
        perror("worker CPU affinity");
    }
#endif

    if (is_worker_child) {
        __atomic_store_n(&g_cwist_listen_fd, -1, __ATOMIC_SEQ_CST);
        close(server_fd);
        server_fd = cwist_app_make_socket(&addr, "0.0.0.0", port, 32768);
        if (server_fd < 0) {
            perror("Worker failed to bind port");
            if (udp_fd >= 0) {
                close(udp_fd);
                udp_fd = -1;
            }
            return -1;
        }
        __atomic_store_n(&g_cwist_listen_fd, server_fd, __ATOMIC_SEQ_CST);
        if (udp_fd >= 0) {
            close(udp_fd);
            udp_fd = -1;
        }
    }
#else
    (void)addr;
#endif /* __wasi__ (single process) */

    /* The static cache owns a libttak cleanup thread as well as the watcher.
     * Initialize it only after all worker forks so no child inherits mutexes
     * or a pthread handle whose owning thread exists only in the parent. */
#ifndef CWIST_PLATFORM_NO_PROC
    if (!app->mem_manager) {
        cwist_app_priv_mem_init(app);
    }

    // Per-process threads start here.  Each worker gets its own watcher and
    // HTTP/3 thread, so fork-after-thread deadlock is avoided.
    if (app->mem_manager &&
        !__atomic_load_n(&app->mem_manager->watcher_running, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&app->mem_manager->watcher_running, true, __ATOMIC_RELEASE);
        if (pthread_create(&app->mem_manager->watcher_thread, NULL, cwist_app_priv_mem_watcher, app) != 0) {
            __atomic_store_n(&app->mem_manager->watcher_running, false, __ATOMIC_RELEASE);
            app->mem_manager->watcher_thread = 0;
        }
    }

    pthread_t h3_tid = 0;
    bool h3_thread_started = false;
    if (udp_fd >= 0) {
        struct h3_thread_payload *h3_p = malloc(sizeof(*h3_p));
        if (h3_p) {
            h3_p->udp_fd = udp_fd;
            h3_p->app = app;
            if (pthread_create(&h3_tid, NULL, h3_server_thread_func, h3_p) == 0) {
                h3_thread_started = true;
                __atomic_store_n(&g_cwist_udp_fd, udp_fd, __ATOMIC_SEQ_CST);
                printf("HTTP/3 (QUIC) enabled on UDP port %d\n", port);
            } else {
                free(h3_p);
                close(udp_fd);
                udp_fd = -1;
            }
        } else {
            close(udp_fd);
            udp_fd = -1;
        }
    }

#endif /* __wasi__ (no static-cache thread, watcher, or H3 thread) */
    printf("CWIST App running on port %d (SSL: %s) [Event-driven, workers=%d, pid=%d]\n", port,
           app->use_ssl ? "On" : "Off", workers, (int)getpid());

    // Check config for non-blocking scale mode (default enabled)
    const char *c1m = getenv("CWIST_C1M_MODE");
#ifdef CWIST_PLATFORM_NO_PROC
    /* The C1M reactor is epoll/eventfd-based; WASI hosts run the blocking
     * accept loop instead. */
    bool use_c1m = false;
#else
    bool use_c1m = true;
#endif
    if (c1m_override < 0 && c1m) {
        if (c1m[0] == '0' || strcmp(c1m, "false") == 0) {
            use_c1m = false;
        }
    }
#ifndef CWIST_PLATFORM_NO_PROC
    if (c1m_override >= 0) use_c1m = c1m_override != 0;
#else
    (void)c1m_override;
#endif
    bool serve_failed = false;
    if (use_c1m) {
        cwist_async_server_loop(server_fd, app);
    } else {
#ifdef CWIST_PLATFORM_NO_PROC
        if (app->use_ssl) {
            fprintf(stderr, "TLS is not available on WASI (no BoringSSL); serve cleartext.\n");
            serve_failed = true;
        } else {
            /* Single-threaded host: no pool, no epoll - the blocking accept
             * fallback in cwist_http_server_loop() handles one connection at a
             * time, which is what a WASM socket grant can drive anyway. */
            cwist_server_config config = {
                .use_forking = false, .use_threading = false, .use_epoll = false};
            cwist_http_server_loop(server_fd, &config, cwist_app_http_handler, app);
        }
#else
        if (app->use_ssl) {
            if (!app->ssl_ctx) {
                fprintf(stderr, "SSL enabled but context not initialized.\n");
                serve_failed = true;
            } else {
                cwist_https_server_loop(server_fd, app->ssl_ctx, static_ssl_handler, app);
            }
        } else {
            cwist_server_config config = {
                .use_forking = false, .use_threading = true, .use_epoll = false};
            /* h2c sessions go to the HTTPS pool (#1584); without it they are
             * served on the classic pool thread. */
            bool h2c_pool = app->use_http2 && https_pool_init() == 0;
            cwist_http_server_loop(server_fd, &config, cwist_app_http_handler, app);
            if (h2c_pool) https_pool_destroy();
        }
#endif
    }

    /* Graceful shutdown cleanup */
    if (__atomic_exchange_n(&g_cwist_listen_fd, -1, __ATOMIC_SEQ_CST) == server_fd &&
        server_fd >= 0) {
        close(server_fd);
    }
    __atomic_store_n(&g_cwist_udp_fd, -1, __ATOMIC_SEQ_CST);
#if defined(CWIST_WS) && defined(CWIST_PLATFORM_HOSTED)
    /* Shut down and join all C1M blocking WebSocket threads before returning
     * so cwist_app_destroy() cannot free route user_ctx while handlers run. */
    cwist_app_priv_ws_blocking_reap(app, true);
#endif

    if (app->h3_ctx) {
        __atomic_store_n(&app->h3_ctx->running, 0, __ATOMIC_RELEASE);
    }
#ifndef CWIST_PLATFORM_NO_PROC
    if (h3_thread_started) {
        pthread_join(h3_tid, NULL);
    }
    if (udp_fd >= 0) {
        close(udp_fd);
        udp_fd = -1;
    }
#endif

    if (app->mem_manager) {
        __atomic_store_n(&app->mem_manager->watcher_running, false, __ATOMIC_RELEASE);
#ifndef CWIST_PLATFORM_NO_PROC
        if (app->mem_manager->watcher_thread) {
            pthread_join(app->mem_manager->watcher_thread, NULL);
            app->mem_manager->watcher_thread = 0;
        }
#endif
    }

    /* Safety net after the real drain (async_server_drain() waited while the
     * worker reactors were still alive): the pools are torn down at this
     * point, so anything still counted here can only be a leftover the
     * teardown already released. Exit as soon as nothing remains instead of
     * sleeping out the timeout on every shutdown. */
    if ((is_worker_child || workers == 1) && g_cwist_drain_timeout_sec > 0) {
        for (int i = 0; i < g_cwist_drain_timeout_sec * 10; i++) {
            if (cwist_http_inflight_count() <= 0) break;
            usleep(100 * 1000);
        }
    }

    int worker_result = serve_failed ? -1 : 0;
    /* Parent process reaps worker children so they do not become zombies. */
#ifndef CWIST_PLATFORM_NO_PROC
    if (!is_worker_child && workers > 1) {
        /* SIGTERM is delivered to the supervisor only.  Ask every worker to
         * leave its inherited accept loop before waiting for it; otherwise a
         * supervisor shutdown can block indefinitely. */
        for (size_t i = 0; i < worker_count; i++) {
            kill(worker_pids[i], SIGTERM);
        }
        for (size_t i = 0; i < worker_count; i++) {
            int status;
            pid_t reaped;
            do {
                reaped = waitpid(worker_pids[i], &status, 0);
            } while (reaped < 0 && errno == EINTR);
            if (reaped < 0) {
                perror("waitpid worker");
                worker_result = -1;
            } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                fprintf(stderr, "Worker %d exited abnormally (status=%d)\n", (int)worker_pids[i],
                        status);
                worker_result = -1;
            }
        }
    }
#else
    (void)worker_pids;
    (void)worker_count;
#endif /* __wasi__ (no child processes) */

    printf("[CWIST] Shutdown complete.\n");

    return worker_result;
}
#endif
