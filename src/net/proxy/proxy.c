/**
 * @file proxy.c
 * @brief Reverse proxy: rule table, request sanitizing and libcurl upstream.
 *
 * Front requests reach the proxy through the app router's internal fallback
 * hook, so a front app needs no routes. Every front protocol defers upstream
 * exchanges to a scheduler worker.
 */

#include <cwist/net/proxy/proxy.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/net/http/async.h>
#include <cwist/net/http/http.h>
#include <cwist/net/http/https.h>
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/shutdown.h>
#include <cwist/sys/job/scheduler.h>

#include "proxy_internal.h"
#include "transport_internal.h"
#include "../http/async_internal.h"
#include "../http/curl_global.h"
#include "../http/tls_info.h"
#include "../websocket/ws_utils.h"
#include "../../core/mem/gc_internal.h"
#include "../../sys/app/app_route_internal.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PROXY_DEFAULT_CONNECT_TIMEOUT_MS 5000
#define PROXY_DEFAULT_TIMEOUT_MS 30000
#define PROXY_DEFAULT_MAX_RESPONSE ((size_t)64 << 20)
/* Buffered upstream body growth: see cwist_proxy_body_grow(). */
#define PROXY_BODY_INITIAL_CAP ((size_t)4 << 10)
#define PROXY_BODY_GROW_MID ((size_t)1 << 20)
#define PROXY_BODY_GROW_HIGH ((size_t)8 << 20)
#define PROXY_DEFAULT_WORKERS 8
#define PROXY_QUEUE_CAPACITY 4096
#define PROXY_MAX_CONN_TOKENS 16
#define PROXY_MAX_FRONT_APPS CWIST_MULTIPORT_MAX_PORTS
#define PROXY_DEFAULT_HEALTH_COOLDOWN_MS 10000
#define PROXY_DEFAULT_HEALTH_FAIL_THRESHOLD 1U
#define PROXY_DEFAULT_HEALTH_CHECK_INTERVAL_MS 5000
#define PROXY_MAX_UPSTREAM_WEIGHT 10000U
/* Upstream group list when post-quantum key exchange is required. One name
 * both OpenSSL 3.5+ and BoringSSL builds of libcurl understand. */
#define PROXY_PQ_GROUPS "X25519MLKEM768"

#define PROXY_DEFAULTS                                                     \
    {.h2_enabled = false,                                                  \
     .h3_enabled = false,                                                  \
     .http_auto_promote = false,                                           \
     .cert_path = NULL,                                                    \
     .key_path = NULL,                                                     \
     .preserve_host = false,                                               \
     .connect_timeout_ms = PROXY_DEFAULT_CONNECT_TIMEOUT_MS,               \
     .timeout_ms = PROXY_DEFAULT_TIMEOUT_MS,                               \
     .max_response_bytes = PROXY_DEFAULT_MAX_RESPONSE,                     \
     .workers = PROXY_DEFAULT_WORKERS,                                     \
     .tls_auto_promote = false,                                            \
     .upstream_ca_path = NULL,                                             \
     .upstream_http_version = CWIST_PROXY_UPSTREAM_HTTP_AUTO,              \
     .health_cooldown_ms = PROXY_DEFAULT_HEALTH_COOLDOWN_MS,               \
     .health_fail_threshold = PROXY_DEFAULT_HEALTH_FAIL_THRESHOLD,         \
     .health_check_path = NULL,                                            \
     .health_check_interval_ms = PROXY_DEFAULT_HEALTH_CHECK_INTERVAL_MS}

cwist_proxy_config cwist_proxy = PROXY_DEFAULTS;

static uint64_t proxy_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* --- Rule table ------------------------------------------------------------ */

typedef struct proxy_upstream_health {
    _Atomic uint32_t consecutive_failures;
    _Atomic uint64_t unhealthy_until_ms;
    _Atomic bool active_unhealthy;
} proxy_upstream_health;

typedef struct proxy_upstream {
    char *target_base;   /* "http://host:port" or "https://host:port" */
    char *target_prefix; /* "" for "/", else "/v1" (no trailing slash) */
    unsigned int weight; /* >= 1 */
    size_t health_idx;
    proxy_upstream_health local_health;
} proxy_upstream;

typedef struct proxy_rule {
    unsigned short port; /* origin port (explicit or the scheme default) */
    bool tls;            /* origin scheme is https */
    bool any_host;       /* cwist_proxy_port_forward(): every Host on the port */
    char *host;          /* lowercase origin host; NULL only when any_host */
    char *prefix;        /* "/" or "/a/b" (no trailing slash) */
    size_t prefix_len;
    proxy_upstream *upstreams;
    size_t upstream_count;
    _Atomic size_t rr_cursor;
    size_t total_weight;
} proxy_rule;

static pthread_mutex_t g_proxy_rules_mu = PTHREAD_MUTEX_INITIALIZER;
static proxy_rule *g_proxy_rules;
static size_t g_proxy_rule_count;
static bool g_proxy_started;

/* Shared across forked worker processes via MAP_SHARED | MAP_ANONYMOUS so the
 * parent health-check thread and worker passive circuit breakers share state.
 * Allocated before fork() in cwist_proxy_listen(); NULL falls back to
 * proxy_upstream.local_health. */
static proxy_upstream_health *g_proxy_health_table;
static size_t g_proxy_health_count;
static size_t g_proxy_health_bytes;

static proxy_upstream_health *proxy_upstream_health_ptr(proxy_upstream *u) {
    if (g_proxy_health_table && u->health_idx < g_proxy_health_count) {
        return &g_proxy_health_table[u->health_idx];
    }
    return &u->local_health;
}

static const proxy_upstream_health *proxy_upstream_health_cptr(const proxy_upstream *u) {
    if (g_proxy_health_table && u->health_idx < g_proxy_health_count) {
        return &g_proxy_health_table[u->health_idx];
    }
    return &u->local_health;
}

static bool proxy_health_table_init_locked(void) {
    if (g_proxy_health_table) return true;
    size_t total = 0;
    for (size_t i = 0; i < g_proxy_rule_count; i++) {
        if (g_proxy_rules[i].upstream_count > SIZE_MAX - total) return false;
        total += g_proxy_rules[i].upstream_count;
    }
    if (total == 0) return true;
    if (total > SIZE_MAX / sizeof(proxy_upstream_health)) return false;
    size_t bytes = total * sizeof(proxy_upstream_health);
    void *shared = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) return false;

    proxy_upstream_health *table = (proxy_upstream_health *)shared;
    size_t idx = 0;
    for (size_t i = 0; i < g_proxy_rule_count; i++) {
        proxy_rule *r = &g_proxy_rules[i];
        for (size_t j = 0; j < r->upstream_count; j++) {
            proxy_upstream *u = &r->upstreams[j];
            u->health_idx = idx;
            atomic_init(&table[idx].consecutive_failures,
                        atomic_load_explicit(&u->local_health.consecutive_failures,
                                             memory_order_relaxed));
            atomic_init(&table[idx].unhealthy_until_ms,
                        atomic_load_explicit(&u->local_health.unhealthy_until_ms,
                                             memory_order_relaxed));
            atomic_init(&table[idx].active_unhealthy,
                        atomic_load_explicit(&u->local_health.active_unhealthy,
                                             memory_order_relaxed));
            idx++;
        }
    }
    g_proxy_health_table = table;
    g_proxy_health_count = total;
    g_proxy_health_bytes = bytes;
    return true;
}

static bool proxy_health_table_init(void) {
    pthread_mutex_lock(&g_proxy_rules_mu);
    bool ok = proxy_health_table_init_locked();
    pthread_mutex_unlock(&g_proxy_rules_mu);
    return ok;
}

static void proxy_health_table_fini_locked(void) {
    if (!g_proxy_health_table) return;
    for (size_t i = 0; i < g_proxy_rule_count; i++) {
        proxy_rule *r = &g_proxy_rules[i];
        for (size_t j = 0; j < r->upstream_count; j++) {
            proxy_upstream *u = &r->upstreams[j];
            if (u->health_idx < g_proxy_health_count) {
                const proxy_upstream_health *sh = &g_proxy_health_table[u->health_idx];
                atomic_store_explicit(
                    &u->local_health.consecutive_failures,
                    atomic_load_explicit(&sh->consecutive_failures, memory_order_relaxed),
                    memory_order_relaxed);
                atomic_store_explicit(
                    &u->local_health.unhealthy_until_ms,
                    atomic_load_explicit(&sh->unhealthy_until_ms, memory_order_acquire),
                    memory_order_release);
                atomic_store_explicit(
                    &u->local_health.active_unhealthy,
                    atomic_load_explicit(&sh->active_unhealthy, memory_order_acquire),
                    memory_order_release);
            }
        }
    }
    munmap(g_proxy_health_table, g_proxy_health_bytes);
    g_proxy_health_table = NULL;
    g_proxy_health_count = 0;
    g_proxy_health_bytes = 0;
}

static void proxy_health_table_fini(void) {
    pthread_mutex_lock(&g_proxy_rules_mu);
    proxy_health_table_fini_locked();
    pthread_mutex_unlock(&g_proxy_rules_mu);
}

/* Snapshot of cwist_proxy taken by cwist_proxy_listen(). */
static cwist_proxy_config g_proxy_cfg = PROXY_DEFAULTS;

static cwist_app *g_proxy_front_apps[PROXY_MAX_FRONT_APPS];
static size_t g_proxy_front_app_count;

static cwist_error_t proxy_result(int16_t code) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = code;
    return err;
}

static char *proxy_strndup(const char *s, size_t n) {
    char *out = (char *)cwist_alloc(n + 1);
    if (!out) return NULL;
    memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

static void proxy_upstream_free(proxy_upstream *u) {
    if (!u) return;
    cwist_free(u->target_base);
    cwist_free(u->target_prefix);
    memset(u, 0, sizeof(*u));
}

static void proxy_rule_free(proxy_rule *r) {
    cwist_free(r->host);
    cwist_free(r->prefix);
    if (r->upstreams) {
        for (size_t i = 0; i < r->upstream_count; i++) {
            proxy_upstream_free(&r->upstreams[i]);
        }
        cwist_free(r->upstreams);
    }
    memset(r, 0, sizeof(*r));
}

static bool proxy_parse_port(const char *s, size_t len, unsigned short *out) {
    if (len == 0 || len > 5) return false;
    unsigned long v = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (unsigned long)(s[i] - '0');
    }
    if (v == 0 || v > 65535) return false;
    *out = (unsigned short)v;
    return true;
}

/* reg-name / IPv4 characters, or a bracketed IPv6 literal. */
static bool proxy_host_is_valid(const char *h, size_t len) {
    if (len == 0 || len > 253) return false;
    if (h[0] == '[') {
        if (h[len - 1] != ']' || len < 3) return false;
        for (size_t i = 1; i + 1 < len; i++) {
            char c = h[i];
            if (!(isxdigit((unsigned char)c) || c == ':' || c == '.')) return false;
        }
        return true;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)h[i];
        if (!(isalnum(c) || c == '-' || c == '.' || c == '_')) return false;
    }
    return true;
}

/*
 * Parse "scheme://host[:port][/]" the way a browser address bar shows it.
 * The scheme is required for origins (it picks TLS and the default port) and
 * optional for targets (http). No path, query, fragment or userinfo.
 */
static bool proxy_parse_authority(const char *url, bool require_scheme, bool *tls_out,
                                  char **host_out, unsigned short *port_out,
                                  size_t *authority_len_out, const char **authority_out) {
    bool tls = false;
    const char *rest = url;
    if (strncasecmp(url, "http://", 7) == 0) {
        rest = url + 7;
    } else if (strncasecmp(url, "https://", 8) == 0) {
        tls = true;
        rest = url + 8;
    } else if (require_scheme || strstr(url, "://")) {
        return false;
    }
    size_t len = strlen(rest);
    if (len > 0 && rest[len - 1] == '/') len--; /* tolerate "http://h:1/" */
    if (len == 0) return false;
    for (size_t i = 0; i < len; i++) {
        if (rest[i] == '/' || rest[i] == '?' || rest[i] == '#' || rest[i] == '@') return false;
    }
    const char *colon = NULL;
    if (rest[0] == '[') {
        const char *close = memchr(rest, ']', len);
        if (!close) return false;
        if ((size_t)(close - rest) + 1 < len) {
            if (close[1] != ':') return false;
            colon = close + 1;
        }
    } else {
        colon = memchr(rest, ':', len);
    }
    size_t hlen = colon ? (size_t)(colon - rest) : len;
    if (!proxy_host_is_valid(rest, hlen)) return false;
    unsigned short port = tls ? 443 : 80;
    if (colon && !proxy_parse_port(colon + 1, len - hlen - 1, &port)) return false;
    if (host_out) {
        char *h = proxy_strndup(rest, hlen);
        if (!h) return false;
        for (size_t i = 0; i < hlen; i++) h[i] = (char)tolower((unsigned char)h[i]);
        *host_out = h;
    }
    if (tls_out) *tls_out = tls;
    if (port_out) *port_out = port;
    if (authority_out) *authority_out = rest;
    if (authority_len_out) *authority_len_out = len;
    return true;
}

/* "http://host:port", "https://host:port" or "host:port" -> "scheme://host:port". */
static char *proxy_parse_target(const char *target) {
    bool tls = false;
    const char *authority = NULL;
    size_t len = 0;
    if (!proxy_parse_authority(target, false, &tls, NULL, NULL, &len, &authority)) return NULL;
    const char *scheme = tls ? "https" : "http";
    size_t out_len = strlen(scheme) + 3 + len;
    char *out = (char *)cwist_alloc(out_len + 1);
    if (!out) return NULL;
    snprintf(out, out_len + 1, "%s://%.*s", scheme, (int)len, authority);
    return out;
}

/* Normalize a configured route prefix: leading '/', no trailing '/' except root. */
static char *proxy_normalize_route(const char *route) {
    if (!route || route[0] != '/') return NULL;
    if (!cwist_proxy_path_is_safe(route) || strchr(route, '%')) return NULL;
    size_t len = strlen(route);
    while (len > 1 && route[len - 1] == '/') len--;
    return proxy_strndup(route, len);
}

static cwist_error_t proxy_add_rule(proxy_rule r, const char *origin_route, const char *target,
                                    const char *target_route, bool allow_append,
                                    unsigned int weight) {
    if (weight == 0) weight = 1;
    if (weight > PROXY_MAX_UPSTREAM_WEIGHT) {
        proxy_rule_free(&r);
        return proxy_result(-1);
    }
    r.prefix = proxy_normalize_route(origin_route);
    char *target_base = proxy_parse_target(target);
    char *tp = proxy_normalize_route(target_route);
    if (!r.prefix || !target_base || !tp) {
        cwist_free(target_base);
        cwist_free(tp);
        proxy_rule_free(&r);
        return proxy_result(-1);
    }
    r.prefix_len = strlen(r.prefix);
    if (strcmp(tp, "/") == 0) tp[0] = '\0';

    proxy_upstream up;
    memset(&up, 0, sizeof(up));
    up.target_base = target_base;
    up.target_prefix = tp;
    up.weight = weight;
    up.health_idx = 0;
    atomic_init(&up.local_health.consecutive_failures, 0);
    atomic_init(&up.local_health.unhealthy_until_ms, 0);
    atomic_init(&up.local_health.active_unhealthy, false);

    pthread_mutex_lock(&g_proxy_rules_mu);
    int16_t rc = 0;
    proxy_rule *existing = NULL;
    if (g_proxy_started) {
        rc = -1;
    } else {
        for (size_t i = 0; i < g_proxy_rule_count; i++) {
            proxy_rule *o = &g_proxy_rules[i];
            if (o->port != r.port) continue;
            bool same_host =
                (o->any_host && r.any_host) || (o->host && r.host && strcmp(o->host, r.host) == 0);
            /* One listener cannot serve http:// and https:// origins at once. */
            if (o->tls != r.tls && !o->any_host && !r.any_host) {
                rc = -1;
                break;
            }
            if (same_host && strcmp(o->prefix, r.prefix) == 0) {
                if (allow_append) {
                    existing = o;
                } else {
                    rc = -1;
                }
                break;
            }
        }
    }
    if (rc == 0 && existing) {
        proxy_upstream *grown_up = (proxy_upstream *)cwist_realloc(
            existing->upstreams, (existing->upstream_count + 1) * sizeof(proxy_upstream));
        if (!grown_up) {
            rc = -1;
        } else {
            if (cwist_full_gc_enabled()) {
                cwist_gc_scope_disown(up.target_base);
                cwist_gc_scope_disown(up.target_prefix);
                cwist_gc_scope_disown(grown_up);
            }
            existing->upstreams = grown_up;
            existing->upstreams[existing->upstream_count++] = up;
            existing->total_weight += up.weight;
        }
        pthread_mutex_unlock(&g_proxy_rules_mu);
        proxy_rule_free(&r);
        if (rc != 0) proxy_upstream_free(&up);
        return proxy_result(rc);
    }
    if (rc == 0) {
        proxy_upstream *ups = (proxy_upstream *)cwist_alloc(sizeof(proxy_upstream));
        if (!ups) {
            rc = -1;
        } else {
            ups[0] = up;
            r.upstreams = ups;
            r.upstream_count = 1;
            atomic_init(&r.rr_cursor, 0);
            r.total_weight = up.weight;
            proxy_rule *grown = (proxy_rule *)cwist_realloc(
                g_proxy_rules, (g_proxy_rule_count + 1) * sizeof(proxy_rule));
            if (!grown) {
                rc = -1;
            } else {
                if (cwist_full_gc_enabled()) {
                    if (r.host) cwist_gc_scope_disown(r.host);
                    cwist_gc_scope_disown(r.prefix);
                    cwist_gc_scope_disown(up.target_base);
                    cwist_gc_scope_disown(up.target_prefix);
                    cwist_gc_scope_disown(ups);
                    cwist_gc_scope_disown(grown);
                }
                g_proxy_rules = grown;
                g_proxy_rules[g_proxy_rule_count++] = r;
            }
        }
    }
    pthread_mutex_unlock(&g_proxy_rules_mu);
    if (rc != 0) {
        if (!r.upstreams) proxy_upstream_free(&up);
        proxy_rule_free(&r);
    }
    return proxy_result(rc);
}

cwist_error_t cwist_proxy_route(const char *origin, const char *origin_route, const char *target,
                                const char *target_route) {
    if (!origin || !origin_route || !target || !target_route) return proxy_result(-1);
    proxy_rule r;
    memset(&r, 0, sizeof(r));
    if (!proxy_parse_authority(origin, true, &r.tls, &r.host, &r.port, NULL, NULL)) {
        return proxy_result(-1);
    }
    return proxy_add_rule(r, origin_route, target, target_route, false, 1);
}

cwist_error_t cwist_proxy_route_add_upstream(const char *origin, const char *origin_route,
                                             const char *target, const char *target_route,
                                             unsigned int weight) {
    if (!origin || !origin_route || !target || !target_route) return proxy_result(-1);
    proxy_rule r;
    memset(&r, 0, sizeof(r));
    if (!proxy_parse_authority(origin, true, &r.tls, &r.host, &r.port, NULL, NULL)) {
        return proxy_result(-1);
    }
    return proxy_add_rule(r, origin_route, target, target_route, true, weight);
}

cwist_error_t cwist_proxy_port_forward(unsigned short origin_port, unsigned short target_port) {
    if (origin_port == 0 || target_port == 0) return proxy_result(-1);
    char target[40];
    snprintf(target, sizeof(target), "http://127.0.0.1:%hu", target_port);
    proxy_rule r;
    memset(&r, 0, sizeof(r));
    r.port = origin_port;
    r.any_host = true;
    return proxy_add_rule(r, "/", target, "/", false, 1);
}

static cwist_error_t proxy_transport_register(int transport, unsigned short origin_port,
                                              const char *target_host, unsigned short target_port) {
    pthread_mutex_lock(&g_proxy_rules_mu);
    if (g_proxy_started) {
        pthread_mutex_unlock(&g_proxy_rules_mu);
        return proxy_result(-1);
    }
    cwist_error_t err = cwist_proxy_transport_add(transport, origin_port, target_host, target_port);
    pthread_mutex_unlock(&g_proxy_rules_mu);
    return err;
}

cwist_error_t cwist_proxy_tcp_forward(unsigned short origin_port, const char *target_host,
                                      unsigned short target_port) {
    return proxy_transport_register(CWIST_PROXY_TRANSPORT_TCP, origin_port, target_host,
                                    target_port);
}

cwist_error_t cwist_proxy_udp_forward(unsigned short origin_port, const char *target_host,
                                      unsigned short target_port) {
    return proxy_transport_register(CWIST_PROXY_TRANSPORT_UDP, origin_port, target_host,
                                    target_port);
}

/*
 * Split a Host header into its lowercase host and port. A Host without a port
 * means the scheme default, as a browser sends it. Returns false when the
 * Host is malformed; an absent Host yields an empty host.
 */
static bool proxy_host_key(const char *host, bool tls, char *out, size_t cap,
                           unsigned short *port_out) {
    out[0] = '\0';
    *port_out = tls ? 443 : 80;
    if (!host) return true;
    size_t len = strlen(host);
    const char *end = host + len;
    if (host[0] == '[') {
        const char *close = strchr(host, ']');
        if (!close) return false;
        end = close + 1;
        if (*end && *end != ':') return false;
    } else {
        const char *colon = strchr(host, ':');
        if (colon) end = colon;
    }
    /* An empty port ("host:") means the default one (RFC 3986 section 6.2.3). */
    if (*end == ':' && end[1] != '\0' && !proxy_parse_port(end + 1, strlen(end + 1), port_out))
        return false;
    size_t hlen = (size_t)(end - host);
    if (hlen == 0) return true;
    if (hlen >= cap || !proxy_host_is_valid(host, hlen)) return false;
    for (size_t i = 0; i < hlen; i++) out[i] = (char)tolower((unsigned char)host[i]);
    out[hlen] = '\0';
    return true;
}

/* Whether the origin URL of @p r is the one the client addressed. */
static bool proxy_origin_matches(const proxy_rule *r, const char *host) {
    if (r->any_host) return true;
    char hk[256];
    unsigned short hport;
    if (!proxy_host_key(host, r->tls, hk, sizeof(hk), &hport)) return false;
    return hport == r->port && strcmp(r->host, hk) == 0;
}

static bool proxy_prefix_matches(const proxy_rule *r, const char *path) {
    if (r->prefix_len == 1) return true; /* "/" */
    if (strncmp(path, r->prefix, r->prefix_len) != 0) return false;
    char next = path[r->prefix_len];
    return next == '\0' || next == '/';
}

/*
 * Caller holds g_proxy_rules_mu or rules are frozen once g_proxy_started is set.
 * On no match, *status_out is 421 when no origin on @p port is the addressed
 * one, or 404 when the origin matches but no route prefix does.
 */
static proxy_rule *proxy_find_rule(unsigned short port, const char *host, const char *path,
                                   int *status_out, size_t *rule_idx_out) {
    proxy_rule *best = NULL;
    size_t best_idx = 0;
    bool origin_seen = false;
    for (size_t i = 0; i < g_proxy_rule_count; i++) {
        proxy_rule *r = &g_proxy_rules[i];
        if (r->port != port || !proxy_origin_matches(r, host)) continue;
        origin_seen = true;
        if (!proxy_prefix_matches(r, path)) continue;
        /* A named origin beats the port-forward catch-all at equal length. */
        if (!best || r->prefix_len > best->prefix_len ||
            (r->prefix_len == best->prefix_len && !r->any_host && best->any_host)) {
            best = r;
            best_idx = i;
        }
    }
    if (!best && status_out) {
        *status_out = origin_seen ? CWIST_HTTP_NOT_FOUND : CWIST_HTTP_MISDIRECTED_REQUEST;
    }
    if (best && rule_idx_out) *rule_idx_out = best_idx;
    return best;
}

static bool proxy_upstream_is_healthy(const proxy_upstream *u, uint64_t now_ms) {
    const proxy_upstream_health *h = proxy_upstream_health_cptr(u);
    if (atomic_load_explicit(&h->active_unhealthy, memory_order_acquire)) return false;
    uint64_t until = atomic_load_explicit(&h->unhealthy_until_ms, memory_order_acquire);
    return until == 0 || now_ms >= until;
}

static void proxy_upstream_record_success(proxy_upstream *u) {
    if (!u) return;
    proxy_upstream_health *h = proxy_upstream_health_ptr(u);
    atomic_store_explicit(&h->consecutive_failures, 0, memory_order_relaxed);
    atomic_store_explicit(&h->unhealthy_until_ms, 0, memory_order_release);
}

static void proxy_upstream_record_failure(proxy_upstream *u) {
    if (!u) return;
    proxy_upstream_health *h = proxy_upstream_health_ptr(u);
    uint32_t thresh =
        g_proxy_cfg.health_fail_threshold ? (uint32_t)g_proxy_cfg.health_fail_threshold : 1U;
    uint32_t fails =
        atomic_fetch_add_explicit(&h->consecutive_failures, 1, memory_order_relaxed) + 1U;
    if (fails >= thresh) {
        int cooldown = g_proxy_cfg.health_cooldown_ms > 0 ? g_proxy_cfg.health_cooldown_ms
                                                          : PROXY_DEFAULT_HEALTH_COOLDOWN_MS;
        uint64_t until = proxy_monotonic_ms() + (uint64_t)cooldown;
        atomic_store_explicit(&h->unhealthy_until_ms, until, memory_order_release);
    }
}

static size_t proxy_rule_pick_upstream(proxy_rule *r, size_t start_override, bool use_rr) {
    if (!r || r->upstream_count <= 1) return 0;
    uint64_t now = proxy_monotonic_ms();
    size_t start_idx = 0;
    if (use_rr && r->total_weight > 0) {
        size_t slot =
            atomic_fetch_add_explicit(&r->rr_cursor, 1, memory_order_relaxed) % r->total_weight;
        for (size_t i = 0; i < r->upstream_count; i++) {
            if (slot < r->upstreams[i].weight) {
                start_idx = i;
                break;
            }
            slot -= r->upstreams[i].weight;
        }
    } else {
        start_idx = start_override % r->upstream_count;
    }
    for (size_t k = 0; k < r->upstream_count; k++) {
        size_t idx = (start_idx + k) % r->upstream_count;
        if (proxy_upstream_is_healthy(&r->upstreams[idx], now)) return idx;
    }
    return start_idx; /* all unhealthy: best-effort fallback */
}

static char *proxy_build_url_for(const proxy_rule *r, const proxy_upstream *u, const char *path,
                                 const char *query) {
    const char *rest = (r->prefix_len == 1) ? path : path + r->prefix_len;
    size_t blen = strlen(u->target_base);
    size_t tlen = strlen(u->target_prefix);
    size_t rlen = strlen(rest);
    size_t qlen = (query && query[0]) ? strlen(query) : 0;
    size_t total = blen + tlen + rlen + 1 + (qlen ? qlen + 1 : 0);
    char *url = (char *)cwist_alloc(total + 1);
    if (!url) return NULL;
    size_t off = 0;
    memcpy(url + off, u->target_base, blen);
    off += blen;
    memcpy(url + off, u->target_prefix, tlen);
    off += tlen;
    memcpy(url + off, rest, rlen);
    off += rlen;
    if (tlen + rlen == 0) url[off++] = '/';
    if (qlen) {
        url[off++] = '?';
        memcpy(url + off, query, qlen);
        off += qlen;
    }
    url[off] = '\0';
    return url;
}

static char *proxy_resolve_rule_and_url(unsigned short port, const char *host, const char *path,
                                        const char *query, int *status_out, size_t *rule_idx_out,
                                        size_t *upstream_idx_out) {
    if (status_out) *status_out = CWIST_HTTP_BAD_REQUEST;
    if (!path || !cwist_proxy_path_is_safe(path) || !cwist_proxy_query_is_safe(query)) {
        return NULL;
    }
    pthread_mutex_lock(&g_proxy_rules_mu);
    size_t ridx = 0;
    proxy_rule *r = proxy_find_rule(port, host, path, status_out, &ridx);
    char *url = NULL;
    if (r && r->upstream_count > 0) {
        size_t uidx = proxy_rule_pick_upstream(r, 0, true);
        url = proxy_build_url_for(r, &r->upstreams[uidx], path, query);
        if (rule_idx_out) *rule_idx_out = ridx;
        if (upstream_idx_out) *upstream_idx_out = uidx;
    }
    pthread_mutex_unlock(&g_proxy_rules_mu);
    return url;
}

char *cwist_proxy_resolve_url(unsigned short port, const char *host, const char *path,
                              const char *query, int *status_out) {
    return proxy_resolve_rule_and_url(port, host, path, query, status_out, NULL, NULL);
}

void cwist_proxy_test_record_upstream_result(unsigned short port, const char *host,
                                             const char *path, const char *target_base, bool ok) {
    if (!path || !target_base) return;
    pthread_mutex_lock(&g_proxy_rules_mu);
    proxy_rule *r = proxy_find_rule(port, host, path, NULL, NULL);
    if (r) {
        for (size_t i = 0; i < r->upstream_count; i++) {
            if (strcmp(r->upstreams[i].target_base, target_base) == 0) {
                if (ok) {
                    proxy_upstream_record_success(&r->upstreams[i]);
                    proxy_upstream_health *h = proxy_upstream_health_ptr(&r->upstreams[i]);
                    atomic_store_explicit(&h->active_unhealthy, false, memory_order_release);
                } else {
                    proxy_upstream_record_failure(&r->upstreams[i]);
                }
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_proxy_rules_mu);
}

bool cwist_proxy_test_init_shared_health(void) {
    return proxy_health_table_init();
}

void cwist_proxy_test_set_active_health(unsigned short port, const char *host, const char *path,
                                        const char *target_base, bool healthy) {
    if (!path || !target_base) return;
    pthread_mutex_lock(&g_proxy_rules_mu);
    proxy_rule *r = proxy_find_rule(port, host, path, NULL, NULL);
    if (r) {
        for (size_t i = 0; i < r->upstream_count; i++) {
            if (strcmp(r->upstreams[i].target_base, target_base) == 0) {
                proxy_upstream_health *h = proxy_upstream_health_ptr(&r->upstreams[i]);
                atomic_store_explicit(&h->active_unhealthy, !healthy, memory_order_release);
                if (healthy) proxy_upstream_record_success(&r->upstreams[i]);
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_proxy_rules_mu);
}

/*
 * Upstream for an authority-form CONNECT on @p port / @p host. A tunnel is a
 * byte pipe to the whole upstream, so only a rule that already exposes the
 * whole upstream qualifies: route prefix "/" and no target path prefix. A
 * rule limited to a path prefix, or an origin with no "/" rule, gets 403;
 * an unknown origin keeps 421.
 */
static char *proxy_resolve_connect_url(unsigned short port, const char *host, int *status_out) {
    *status_out = CWIST_HTTP_BAD_REQUEST;
    pthread_mutex_lock(&g_proxy_rules_mu);
    proxy_rule *r = proxy_find_rule(port, host, "/", status_out, NULL);
    char *url = NULL;
    if (r && r->upstream_count > 0) {
        size_t uidx = proxy_rule_pick_upstream(r, 0, true);
        const proxy_upstream *u = &r->upstreams[uidx];
        if (r->prefix_len == 1 && u->target_prefix[0] == '\0') {
            url = proxy_build_url_for(r, u, "/", NULL);
        } else {
            r = NULL;
        }
    } else {
        r = NULL;
    }
    if (!r && *status_out != CWIST_HTTP_MISDIRECTED_REQUEST) *status_out = CWIST_HTTP_FORBIDDEN;
    pthread_mutex_unlock(&g_proxy_rules_mu);
    return url;
}

/* --- Validation -------------------------------------------------------------- */

static int proxy_hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool cwist_proxy_path_is_safe(const char *path) {
    if (!path || path[0] != '/') return false;
    /* Walk segments, decoding only %2E so "%2e%2E" is caught as "..". */
    const char *p = path;
    while (*p) {
        /* p points at '/' */
        p++;
        size_t dots = 0;
        size_t seg_len = 0;
        while (*p && *p != '/') {
            unsigned char c = (unsigned char)*p;
            if (c <= 0x20 || c == 0x7f || c == '\\' || c == '#') return false;
            if (c == '%') {
                int hi = proxy_hexval(p[1]);
                int lo = hi < 0 ? -1 : proxy_hexval(p[2]);
                if (lo < 0) return false;
                int v = hi * 16 + lo;
                /* Encoded '/', '\', NUL and control bytes change meaning downstream. */
                if (v == '/' || v == '\\' || v < 0x20 || v == 0x7f) return false;
                if (v == '.') dots++;
                seg_len++;
                p += 3;
                continue;
            }
            if (c == '.') dots++;
            seg_len++;
            p++;
        }
        if (seg_len > 0 && dots == seg_len && seg_len <= 2) return false; /* "." / ".." */
    }
    return true;
}

bool cwist_proxy_query_is_safe(const char *query) {
    if (!query) return true;
    for (const unsigned char *p = (const unsigned char *)query; *p; p++) {
        if (*p <= 0x20 || *p == 0x7f || *p == '#') return false;
        if (*p == '%' && (proxy_hexval((char)p[1]) < 0 || proxy_hexval((char)p[2]) < 0))
            return false;
    }
    return true;
}

bool cwist_proxy_header_name_ok(const char *name) {
    if (!name || !name[0]) return false;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        if (isalnum(*p)) continue;
        if (!strchr("!#$%&'*+-.^_`|~", *p)) return false;
    }
    return true;
}

bool cwist_proxy_header_value_ok(const char *value) {
    if (!value) return false;
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        if ((*p < 0x20 && *p != '\t') || *p == 0x7f) return false;
    }
    return true;
}

/* --- Header filtering ---------------------------------------------------------- */

typedef struct proxy_conn_tokens {
    char tok[PROXY_MAX_CONN_TOKENS][64];
    size_t count;
} proxy_conn_tokens;

/* Collect the comma-separated tokens of every Connection header. */
static bool proxy_collect_connection_tokens(cwist_http_header_node *h, proxy_conn_tokens *out) {
    out->count = 0;
    for (; h; h = h->next) {
        if (!h->key || !h->key->data || strcasecmp(h->key->data, "connection") != 0) continue;
        const char *v = h->value && h->value->data ? h->value->data : "";
        while (*v) {
            while (*v == ' ' || *v == '\t' || *v == ',') v++;
            const char *s = v;
            while (*v && *v != ',') v++;
            const char *e = v;
            while (e > s && (e[-1] == ' ' || e[-1] == '\t')) e--;
            size_t n = (size_t)(e - s);
            if (n == 0) continue;
            if (n >= sizeof(out->tok[0]) || out->count == PROXY_MAX_CONN_TOKENS) return false;
            memcpy(out->tok[out->count], s, n);
            out->tok[out->count][n] = '\0';
            out->count++;
        }
    }
    return true;
}

static bool proxy_in_tokens(const proxy_conn_tokens *t, const char *name) {
    for (size_t i = 0; i < t->count; i++) {
        if (strcasecmp(t->tok[i], name) == 0) return true;
    }
    return false;
}

static bool proxy_in_list(const char *const *list, const char *name) {
    for (size_t i = 0; list[i]; i++) {
        if (strcasecmp(list[i], name) == 0) return true;
    }
    return false;
}

/* RFC 9110 section 7.6.1 hop-by-hop fields plus the de-facto ones. */
static const char *const k_proxy_hop_by_hop[] = {"connection",
                                                 "keep-alive",
                                                 "proxy-connection",
                                                 "te",
                                                 "trailer",
                                                 "transfer-encoding",
                                                 "upgrade",
                                                 "proxy-authorization",
                                                 "proxy-authenticate",
                                                 "http2-settings",
                                                 NULL};

/* Request fields the proxy owns or curl must compute. */
static const char *const k_proxy_req_drop[] = {"host",
                                               "content-length",
                                               "expect",
                                               "forwarded",
                                               "x-forwarded-for",
                                               "x-forwarded-host",
                                               "x-forwarded-proto",
                                               "x-real-ip",
                                               NULL};

/* --- Upstream exchange ------------------------------------------------------------ */

typedef struct proxy_job {
    cwist_async *async;
    char *url;
    char *req_path;  /* owned copy for multi-upstream failover URL rebuild */
    char *req_query; /* optional owned copy for failover URL rebuild */
    bool has_rule;
    size_t rule_idx;
    size_t upstream_idx;
    const char *method; /* static string */
    bool head;
    bool http10;
    struct curl_slist *headers;
    char *body; /* owned copy of req->body->data; disowned before worker submit */
    size_t body_len;
    unsigned short front_port;
    bool front_h3;
    /* Upstream TLS floor, derived from the front connection (https targets only). */
    long upstream_tls_min; /* CURL_SSLVERSION_* or CURL_SSLVERSION_DEFAULT */
    bool upstream_pq_only; /* offer only hybrid post-quantum key exchange */
    uint16_t front_tls_version;
    bool front_tls_pq;
} proxy_job;

static void proxy_job_free(proxy_job *job) {
    if (!job) return;
    cwist_free(job->url);
    cwist_free(job->req_path);
    cwist_free(job->req_query);
    cwist_free(job->body);
    curl_slist_free_all(job->headers);
    cwist_free(job);
}

typedef struct proxy_req_stream {
    const char *data;
    size_t len;
    size_t off;
} proxy_req_stream;

static size_t proxy_upstream_read_cb(char *buffer, size_t size, size_t nitems, void *instream) {
    proxy_req_stream *s = (proxy_req_stream *)instream;
    size_t cap = size * nitems;
    size_t rem = s->len - s->off;
    if (rem == 0 || cap == 0) return 0;
    size_t n = rem < cap ? rem : cap;
    memcpy(buffer, s->data + s->off, n);
    s->off += n;
    return n;
}

typedef struct proxy_upstream_res {
    int status;
    cwist_http_header_node *headers;
    char *body;
    size_t len;
    size_t cap;
    size_t max;
    bool too_big;
    bool bad_header;
    bool has_clen;
    size_t clen;
    bool has_te;
    size_t header_count;
    size_t header_bytes;
    bool can_stream;
    bool stream_started;
    bool stream_chunked;
    bool stream_error;
    bool bodyless;
    proxy_job *job;
    cwist_http_response *res;
} proxy_upstream_res;

static void proxy_apply_alt_svc(cwist_http_response *res, unsigned short port, bool front_h3);

static bool proxy_parse_clen(const char *s, size_t *out) {
    if (!s || !s[0]) return false;
    size_t v = 0;
    for (size_t i = 0; s[i]; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        size_t d = (size_t)(s[i] - '0');
        if (v > (SIZE_MAX - d) / 10) return false;
        v = v * 10 + d;
    }
    *out = v;
    return true;
}

static bool proxy_prepare_response(proxy_upstream_res *u, proxy_job *job, cwist_http_response *res,
                                   bool keep_clen) {
    proxy_conn_tokens tokens;
    if (!proxy_collect_connection_tokens(u->headers, &tokens)) return false;

    cwist_http_header_free_all(res->headers);
    res->headers = NULL;
    res->status_code = (cwist_http_status_t)u->status;
    bool clen_emitted = false;
    for (cwist_http_header_node *h = u->headers; h; h = h->next) {
        const char *k = h->key->data;
        if (proxy_in_list(k_proxy_hop_by_hop, k) || proxy_in_tokens(&tokens, k)) continue;
        if (strcasecmp(k, "alt-svc") == 0) continue;
        if (strcasecmp(k, "content-length") == 0) {
            if (!keep_clen || clen_emitted) continue;
            clen_emitted = true;
        }
        cwist_http_header_add(&res->headers, k, h->value->data);
    }
    cwist_http_header_free_all(u->headers);
    u->headers = NULL;
    cwist_http_header_add(&res->headers, "Via", "1.1 cwist");
    proxy_apply_alt_svc(res, job->front_port, job->front_h3);
    return true;
}

static size_t proxy_upstream_header_cb(char *ptr, size_t size, size_t nmemb, void *userp) {
    proxy_upstream_res *u = (proxy_upstream_res *)userp;
    size_t n = size * nmemb;
    size_t len = n;
    while (len > 0 && (ptr[len - 1] == '\n' || ptr[len - 1] == '\r')) len--;
    if (len == 0) {
        if (u->can_stream && !u->stream_started && !u->bad_header && !u->too_big &&
            u->status >= 200 && u->status <= 999) {
            u->bodyless = CWIST_HTTP_STATUS_FORBIDS_BODY(u->status) || u->job->head;
            bool fixed_clen = !u->bodyless && u->has_clen && !u->has_te;
            if (u->job->http10 && !u->bodyless && !fixed_clen) {
                /* HTTP/1.0 cannot use chunked framing, and non-chunked async
                 * streaming synthesizes Content-Length: 0 without a fixed
                 * Content-Length. Buffer the response so HTTP/1.0 emits the
                 * full body and accurate Content-Length. */
                u->can_stream = false;
                return n;
            }
            u->stream_chunked = !u->bodyless && !fixed_clen && !u->job->http10;
            bool keep_clen = u->job->head || u->status == 304 || fixed_clen;
            if (!proxy_prepare_response(u, u->job, u->res, keep_clen)) {
                u->bad_header = true;
                return 0;
            }
            if (!cwist_async_stream_start(u->job->async, u->res, u->stream_chunked)) {
                u->stream_error = true;
                return 0;
            }
            u->stream_started = true;
        }
        return n;
    }
    if (len > 5 && strncmp(ptr, "HTTP/", 5) == 0) {
        /* New status line (interim 1xx or the final one): restart the block. */
        cwist_http_header_free_all(u->headers);
        u->headers = NULL;
        u->header_count = 0;
        u->header_bytes = 0;
        u->has_clen = false;
        u->clen = 0;
        u->has_te = false;
        const char *sp = memchr(ptr, ' ', len);
        if (!sp || (size_t)(sp - ptr) + 4 > len) {
            u->bad_header = true;
            return n;
        }
        int code = 0;
        for (int i = 1; i <= 3; i++) {
            if (sp[i] < '0' || sp[i] > '9') {
                u->bad_header = true;
                return n;
            }
            code = code * 10 + (sp[i] - '0');
        }
        u->status = code;
        return n;
    }
    if (ptr[0] == ' ' || ptr[0] == '\t') { /* obs-fold */
        u->bad_header = true;
        return n;
    }
    if (u->header_count >= 200 || len > 16384 || u->header_bytes > 65536 - len) {
        u->too_big = true;
        return 0;
    }
    u->header_count++;
    u->header_bytes += len;
    const char *colon = memchr(ptr, ':', len);
    if (!colon || colon == ptr || (size_t)(colon - ptr) >= 256) {
        u->bad_header = true;
        return n;
    }
    char name[256];
    size_t nlen = (size_t)(colon - ptr);
    memcpy(name, ptr, nlen);
    name[nlen] = '\0';
    const char *v = colon + 1;
    const char *ve = ptr + len;
    while (v < ve && (*v == ' ' || *v == '\t')) v++;
    while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
    char *value = proxy_strndup(v, (size_t)(ve - v));
    if (!value) {
        u->bad_header = true;
        return n;
    }
    if (!cwist_proxy_header_name_ok(name) || !cwist_proxy_header_value_ok(value)) {
        u->bad_header = true;
    } else {
        bool skip_add = false;
        if (strcasecmp(name, "content-length") == 0) {
            size_t clen = 0;
            bool skip_body_limit =
                (u->job && u->job->head) || CWIST_HTTP_STATUS_FORBIDS_BODY(u->status);
            if (!proxy_parse_clen(value, &clen) || (u->has_clen && u->clen != clen)) {
                u->bad_header = true;
            } else if (!skip_body_limit && clen > u->max) {
                u->too_big = true;
                cwist_free(value);
                return 0;
            } else {
                if (u->has_clen) skip_add = true; /* collapse identical duplicates (RFC 9110 section 8.6) */
                u->has_clen = true;
                u->clen = clen;
            }
        } else if (strcasecmp(name, "transfer-encoding") == 0) {
            u->has_te = true;
        }
        if (!u->bad_header && !skip_add) cwist_http_header_add(&u->headers, name, value);
    }
    cwist_free(value);
    return n;
}

size_t cwist_proxy_body_grow(size_t cap, size_t need, size_t max) {
    if (need > max) return 0;
    if (cap >= need) return cap;
    size_t next = cap ? cap : PROXY_BODY_INITIAL_CAP;
    while (next < need) {
        size_t step;
        if (next < PROXY_BODY_GROW_MID) {
            step = next / 2; /* x1.5: most responses are small, keep slack low */
        } else if (next < PROXY_BODY_GROW_HIGH) {
            step = next; /* x2 */
        } else {
            step = next * 3; /* x4: a large transfer reaches its size in few reallocs */
            if (step / 3 != next) step = SIZE_MAX;
        }
        if (step == 0) step = 1;
        if (next > SIZE_MAX - step) {
            next = SIZE_MAX;
            break;
        }
        next += step;
    }
    return next > max ? max : next;
}

static size_t proxy_upstream_write_cb(void *data, size_t size, size_t nmemb, void *userp) {
    proxy_upstream_res *u = (proxy_upstream_res *)userp;
    size_t n = size * nmemb;
    if (n == 0) return 0;
    if (n > u->max - u->len) {
        u->too_big = true;
        return 0; /* aborts the transfer */
    }
    if (u->stream_started) {
        if (!u->bodyless && !u->stream_chunked && u->has_clen && !u->has_te &&
            u->len + n > u->clen) {
            u->stream_error = true;
            return 0;
        }
        u->len += n;
        if (u->bodyless) return n;
        if (!cwist_async_stream_write(u->job->async, data, n, u->stream_chunked)) {
            u->stream_error = true;
            return 0;
        }
        return n;
    }
    if (u->len + n > u->cap) {
        size_t cap = cwist_proxy_body_grow(u->cap, u->len + n, u->max);
        if (cap == 0) return 0;
        char *grown = (char *)cwist_realloc(u->body, cap);
        if (!grown) return 0;
        u->body = grown;
        u->cap = cap;
    }
    memcpy(u->body + u->len, data, n);
    u->len += n;
    return n;
}

static void proxy_body_free_cb(const void *ptr, size_t len, void *ctx) {
    (void)len;
    (void)ctx;
    cwist_free((void *)ptr);
}

static void proxy_set_text(cwist_http_response *res, int status, const char *msg) {
    cwist_http_header_free_all(res->headers);
    res->headers = NULL;
    res->status_code = (cwist_http_status_t)status;
    cwist_http_header_add(&res->headers, "Content-Type", "text/plain");
    cwist_sstring_assign(res->body, msg);
}

static void proxy_apply_alt_svc(cwist_http_response *res, unsigned short port, bool front_h3) {
    if (front_h3 || !g_proxy_cfg.h3_enabled) return;
    if (g_proxy_cfg.http_auto_promote) {
        char v[48];
        snprintf(v, sizeof(v), "h3=\":%hu\"; ma=86400", port);
        cwist_http_header_add(&res->headers, "Alt-Svc", v);
    } else {
        /* An explicit value also stops the TLS writers from injecting one. */
        cwist_http_header_add(&res->headers, "Alt-Svc", "clear");
    }
}

static pthread_once_t g_proxy_curl_key_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_proxy_curl_key;
static bool g_proxy_curl_key_ready;

static void proxy_curl_thread_dtor(void *ptr) {
    CURL *curl = (CURL *)ptr;
    if (curl) curl_easy_cleanup(curl);
}

static void proxy_curl_key_init(void) {
    if (pthread_key_create(&g_proxy_curl_key, proxy_curl_thread_dtor) == 0) {
        g_proxy_curl_key_ready = true;
    }
}

static CURL *proxy_curl_thread_get(void) {
    pthread_once(&g_proxy_curl_key_once, proxy_curl_key_init);
    if (!g_proxy_curl_key_ready) return NULL;
    CURL *curl = (CURL *)pthread_getspecific(g_proxy_curl_key);
    if (!curl) {
        curl = curl_easy_init();
        if (curl && pthread_setspecific(g_proxy_curl_key, curl) != 0) {
            curl_easy_cleanup(curl);
            return NULL;
        }
    }
    return curl;
}

static void proxy_curl_thread_cleanup_self(void) {
    pthread_once(&g_proxy_curl_key_once, proxy_curl_key_init);
    if (!g_proxy_curl_key_ready) return;
    CURL *curl = (CURL *)pthread_getspecific(g_proxy_curl_key);
    if (curl) {
        (void)pthread_setspecific(g_proxy_curl_key, NULL);
        curl_easy_cleanup(curl);
    }
}

static long proxy_upstream_http_version_for(const char *url) {
    if (g_proxy_cfg.upstream_http_version == CWIST_PROXY_UPSTREAM_HTTP2_PRIOR) {
        return (long)CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE;
    }
    if (g_proxy_cfg.upstream_http_version == CWIST_PROXY_UPSTREAM_HTTP_AUTO && url &&
        strncmp(url, "https://", 8) == 0) {
        return (long)CURL_HTTP_VERSION_2TLS;
    }
    return (long)CURL_HTTP_VERSION_1_1;
}

static void proxy_compute_upstream_tls_for_url(const char *url, uint16_t front_tls_version,
                                               bool front_tls_pq, long *tls_min_out,
                                               bool *pq_only_out) {
    *tls_min_out = CURL_SSLVERSION_DEFAULT;
    *pq_only_out = false;
    if (!url || strncmp(url, "https://", 8) != 0) return;
    if (g_proxy_cfg.tls_auto_promote) {
        *tls_min_out = CURL_SSLVERSION_TLSv1_3;
        *pq_only_out = true;
        return;
    }
    if (front_tls_version >= 0x0304) {
        *tls_min_out = CURL_SSLVERSION_TLSv1_3;
    } else if (front_tls_version == 0x0303) {
        *tls_min_out = CURL_SSLVERSION_TLSv1_2;
    }
    *pq_only_out = front_tls_pq;
}

/* Methods safe to send twice (RFC 9110 section 9.2.2). */
static bool proxy_method_is_idempotent(const char *method) {
    static const char *const idempotent[] = {"GET", "HEAD", "PUT", "DELETE", "OPTIONS", "TRACE"};
    for (size_t i = 0; i < sizeof(idempotent) / sizeof(idempotent[0]); i++) {
        if (strcmp(method, idempotent[i]) == 0) return true;
    }
    return false;
}

/* Run the upstream exchange and write the outcome into @p res. */
static void proxy_execute(proxy_job *job, cwist_http_response *res) {
    CURL *curl = proxy_curl_thread_get();
    if (!curl) {
        proxy_set_text(res, CWIST_HTTP_BAD_GATEWAY, "502 Bad Gateway");
        return;
    }

    proxy_rule *rule = NULL;
    size_t max_attempts = 1;
    if (job->has_rule && job->rule_idx < g_proxy_rule_count) {
        rule = &g_proxy_rules[job->rule_idx];
        if (rule->upstream_count > 1 && job->req_path) {
            max_attempts = rule->upstream_count < 4 ? rule->upstream_count : 4;
        }
    }

    size_t cur_up_idx = job->upstream_idx;
    size_t tried_up[4];
    size_t tried_count = 0;
    char *cur_url = job->url;
    char *owned_retry_url = NULL;
    long cur_tls_min = job->upstream_tls_min;
    bool cur_pq_only = job->upstream_pq_only;

    proxy_upstream_res u;
    memset(&u, 0, sizeof(u));
    CURLcode cc = CURLE_FAILED_INIT;

    for (size_t attempt = 0; attempt < max_attempts; attempt++) {
        curl_easy_reset(curl);

        memset(&u, 0, sizeof(u));
        u.max = g_proxy_cfg.max_response_bytes;
        u.can_stream = cwist_async_can_stream(job->async);
        u.job = job;
        u.res = res;

        proxy_req_stream rstream = {
            .data = job->body ? job->body : "",
            .len = job->body_len,
            .off = 0,
        };

        curl_easy_setopt(curl, CURLOPT_URL, cur_url);
#if LIBCURL_VERSION_NUM >= 0x075500 /* CURLOPT_PROTOCOLS_STR is an enum, not a macro */
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
        curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, proxy_upstream_http_version_for(cur_url));
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, (long)g_proxy_cfg.connect_timeout_ms);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, (long)g_proxy_cfg.timeout_ms);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, job->headers);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, proxy_upstream_header_cb);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &u);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, proxy_upstream_write_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &u);
        curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE,
                         (curl_off_t)g_proxy_cfg.max_response_bytes);
        if (cur_tls_min != CURL_SSLVERSION_DEFAULT) {
            curl_easy_setopt(curl, CURLOPT_SSLVERSION, cur_tls_min);
        }
        if (cur_pq_only) {
            /* Only hybrid groups on offer: an upstream without them fails the
             * handshake (502) instead of silently downgrading key exchange. */
            curl_easy_setopt(curl, CURLOPT_SSL_EC_CURVES, PROXY_PQ_GROUPS);
        }
        if (g_proxy_cfg.upstream_ca_path) {
            curl_easy_setopt(curl, CURLOPT_CAINFO, g_proxy_cfg.upstream_ca_path);
        }
        if (job->head) {
            curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
        } else if (job->body_len > 0 || strcmp(job->method, "POST") == 0 ||
                   strcmp(job->method, "PUT") == 0 || strcmp(job->method, "PATCH") == 0) {
            curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
            curl_easy_setopt(curl, CURLOPT_READFUNCTION, proxy_upstream_read_cb);
            curl_easy_setopt(curl, CURLOPT_READDATA, &rstream);
            curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, (curl_off_t)job->body_len);
            curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, job->method);
        } else if (strcmp(job->method, "GET") != 0) {
            curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, job->method);
        }

        cc = curl_easy_perform(curl);
        /* Drop references to job/stack state before the handle is reused. */
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, NULL);
        curl_easy_setopt(curl, CURLOPT_READDATA, NULL);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, NULL);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, NULL);

        /* The proxy itself stopped a response over its size limits, either in a
         * callback or through CURLOPT_MAXFILESIZE_LARGE. The peer did answer:
         * do not count a transport failure, and do not ask another peer. */
        if (cc == CURLE_FILESIZE_EXCEEDED) u.too_big = true;
        if (u.too_big) break;

        if (rule && cur_up_idx < rule->upstream_count) {
            if (cc == CURLE_OK && !u.bad_header && u.status >= 200 && u.status <= 999) {
                proxy_upstream_record_success(&rule->upstreams[cur_up_idx]);
            } else if (cc != CURLE_OK) {
                proxy_upstream_record_failure(&rule->upstreams[cur_up_idx]);
            }
        }

        if (cwist_async_is_streamed(job->async)) break;
        if (cc == CURLE_OK) break;
        if (!rule || attempt + 1 >= max_attempts) break;

        /* Once any of the request went out, the peer may have acted on it: only
         * an idempotent one may go to another peer. */
        long sent = 0;
        if (!proxy_method_is_idempotent(job->method) &&
            (curl_easy_getinfo(curl, CURLINFO_REQUEST_SIZE, &sent) != CURLE_OK || sent > 0)) {
            break;
        }

        /* Transport failure before any bytes streamed to client: fail over to
         * the next healthy peer on this route without retrying one already tried. */
        if (tried_count < sizeof(tried_up) / sizeof(tried_up[0])) {
            tried_up[tried_count++] = cur_up_idx;
        }
        size_t next_idx = proxy_rule_pick_upstream(rule, cur_up_idx + 1, false);
        bool already_tried = false;
        for (size_t i = 0; i < tried_count; i++) {
            if (tried_up[i] == next_idx) {
                already_tried = true;
                break;
            }
        }
        if (already_tried) break;
        char *next_url =
            proxy_build_url_for(rule, &rule->upstreams[next_idx], job->req_path, job->req_query);
        if (!next_url) break;
        cwist_http_header_free_all(u.headers);
        cwist_free(u.body);
        cwist_free(owned_retry_url);
        owned_retry_url = next_url;
        cur_url = owned_retry_url;
        cur_up_idx = next_idx;
        proxy_compute_upstream_tls_for_url(cur_url, job->front_tls_version, job->front_tls_pq,
                                           &cur_tls_min, &cur_pq_only);
    }

    cwist_free(owned_retry_url);

    if (cwist_async_is_streamed(job->async)) {
        bool ok = (cc == CURLE_OK) && !u.too_big && !u.bad_header && !u.stream_error &&
                  u.stream_started &&
                  (u.bodyless || u.stream_chunked || !u.has_clen || u.has_te || u.len == u.clen);
        cwist_http_header_free_all(u.headers);
        cwist_free(u.body);
        cwist_async_stream_finish(job->async, ok, ok && u.stream_chunked);
        return;
    }

    if (cc != CURLE_OK || u.too_big || u.bad_header || u.status < 200 || u.status > 999) {
        bool timeout = (cc == CURLE_OPERATION_TIMEDOUT);
        cwist_http_header_free_all(u.headers);
        cwist_free(u.body);
        if (timeout) {
            proxy_set_text(res, CWIST_HTTP_GATEWAY_TIMEOUT, "504 Gateway Timeout");
        } else {
            proxy_set_text(res, CWIST_HTTP_BAD_GATEWAY, "502 Bad Gateway");
        }
        return;
    }

    /* Keep Content-Length where no body follows it, so HEAD and 304 stay
     * truthful; elsewhere the front writer computes it from the body. */
    bool keep_clen = job->head || u.status == 304;
    if (!proxy_prepare_response(&u, job, res, keep_clen)) {
        cwist_http_header_free_all(u.headers);
        cwist_free(u.body);
        proxy_set_text(res, CWIST_HTTP_BAD_GATEWAY, "502 Bad Gateway");
        return;
    }

    /* Do not attach upstream body bytes for HEAD or bodyless statuses
     * (1xx, 204, 205, 304). */
    bool bodyless = job->head || CWIST_HTTP_STATUS_FORBIDS_BODY(u.status);
    if (u.len > 0 && !bodyless) {
        cwist_gc_scope_disown(u.body);
        cwist_http_response_set_body_ptr_managed(res, u.body, u.len, proxy_body_free_cb, NULL);
    } else {
        cwist_free(u.body);
    }
}

/* --- Scheduler (per process: workers may fork after setup) ------------------------- */

static pthread_mutex_t g_proxy_sched_mu = PTHREAD_MUTEX_INITIALIZER;
static cwist_scheduler_t *g_proxy_sched;
static pid_t g_proxy_sched_pid;
static pthread_once_t g_proxy_sched_atfork_once = PTHREAD_ONCE_INIT;

static pthread_mutex_t g_proxy_health_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_proxy_health_cv = PTHREAD_COND_INITIALIZER;
static pthread_t g_proxy_health_tid;
static bool g_proxy_health_running;
static bool g_proxy_health_stop_req;
static pid_t g_proxy_health_pid;

static void proxy_sched_atfork_prepare(void) {
    pthread_mutex_lock(&g_proxy_sched_mu);
    pthread_mutex_lock(&g_proxy_health_mu);
}

static void proxy_sched_atfork_parent(void) {
    pthread_mutex_unlock(&g_proxy_health_mu);
    pthread_mutex_unlock(&g_proxy_sched_mu);
}

static void proxy_sched_atfork_child(void) {
    /* Child inherits no scheduler or health-check threads. Unlock mutexes
     * locked by the forking thread in prepare before reinitializing them. */
    (void)pthread_mutex_unlock(&g_proxy_health_mu);
    (void)pthread_mutex_unlock(&g_proxy_sched_mu);
    (void)pthread_mutex_init(&g_proxy_sched_mu, NULL);
    (void)pthread_mutex_init(&g_proxy_health_mu, NULL);
    (void)pthread_cond_init(&g_proxy_health_cv, NULL);
    g_proxy_sched = NULL;
    g_proxy_sched_pid = 0;
    g_proxy_health_running = false;
    g_proxy_health_stop_req = false;
    g_proxy_health_pid = 0;
    if (g_proxy_curl_key_ready) (void)pthread_setspecific(g_proxy_curl_key, NULL);
}

static void proxy_sched_atfork_register(void) {
    (void)pthread_atfork(proxy_sched_atfork_prepare, proxy_sched_atfork_parent,
                         proxy_sched_atfork_child);
}

static cwist_scheduler_t *proxy_scheduler(void) {
    pthread_once(&g_proxy_sched_atfork_once, proxy_sched_atfork_register);
    pid_t pid = getpid();
    pthread_mutex_lock(&g_proxy_sched_mu);
    if (!g_proxy_sched || g_proxy_sched_pid != pid) {
        /* A scheduler inherited across fork has no threads; leak it. */
        g_proxy_sched = cwist_scheduler_create(g_proxy_cfg.workers, PROXY_QUEUE_CAPACITY);
        g_proxy_sched_pid = pid;
    }
    cwist_scheduler_t *s = g_proxy_sched;
    pthread_mutex_unlock(&g_proxy_sched_mu);
    return s;
}

static void proxy_scheduler_shutdown(void) {
    pid_t pid = getpid();
    pthread_mutex_lock(&g_proxy_sched_mu);
    cwist_scheduler_t *s = g_proxy_sched;
    pid_t owner_pid = g_proxy_sched_pid;
    g_proxy_sched = NULL;
    g_proxy_sched_pid = 0;
    pthread_mutex_unlock(&g_proxy_sched_mu);
    if (s && owner_pid == pid) {
        cwist_scheduler_destroy(s);
    }
    proxy_curl_thread_cleanup_self();
}

static void proxy_job_run(void *arg) {
    proxy_job *job = (proxy_job *)arg;
    cwist_async *a = job->async;
    cwist_http_response *res = cwist_http_response_create();
    if (!res) {
        cwist_async_abort(a, CWIST_HTTP_BAD_GATEWAY);
    } else {
        if (job->http10 && res->version) {
            cwist_sstring_assign(res->version, "HTTP/1.0");
            res->keep_alive = false;
        }
        proxy_execute(job, res);
        if (!cwist_async_is_streamed(a)) {
            if (!cwist_async_respond_with(a, res)) cwist_http_response_destroy(res);
        }
    }
    cwist_async_release(a);
    proxy_job_free(job);
}

/* --- Front dispatch ------------------------------------------------------------------ */

static bool proxy_is_front_app(cwist_app *app) {
    for (size_t i = 0; i < g_proxy_front_app_count; i++) {
        if (g_proxy_front_apps[i] == app) return true;
    }
    return false;
}

static const char *proxy_req_path(cwist_http_request *req) {
    return (req->path && req->path->data) ? req->path->data : "/";
}

/* Front apps have no routes of their own: the proxy answers every request,
 * including the 400/404/421 refusals. */
static bool proxy_fallback_match(cwist_app *app, cwist_http_request *req) {
    return app && req && proxy_is_front_app(app);
}

static bool proxy_append_header(struct curl_slist **list, const char *name, const char *value) {
    size_t n = strlen(name) + strlen(value) + 3;
    char *line = (char *)cwist_alloc(n);
    if (!line) return false;
    if (value[0]) {
        snprintf(line, n, "%s: %s", name, value);
    } else {
        snprintf(line, n, "%s;", name); /* curl syntax for an empty value */
    }
    struct curl_slist *next = curl_slist_append(*list, line);
    cwist_free(line);
    if (!next) return false;
    *list = next;
    return true;
}

static bool proxy_is_http_token(const char *s) {
    if (!s || !*s) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (isalnum(*p)) continue;
        if (!strchr("!#$%&'*+-.^_`|~", *p)) return false;
    }
    return true;
}

/* Format an RFC 7239 Forwarded header value:
 *   for=<client>;proto=<http|https>[;host=<host>]
 * IPv6 client literals are bracketed and quoted (RFC 7239 section 6), and any
 * host containing non-token characters (e.g. "host:port") is quoted. */
static bool proxy_format_forwarded(const char *ip, bool tls, const char *host, char *out,
                                   size_t cap) {
    size_t len = 0;
    int w = 0;
    if (ip && ip[0]) {
        if (strchr(ip, ':') != NULL) {
            w = snprintf(out, cap, "for=\"[%s]\"", ip);
        } else if (proxy_is_http_token(ip)) {
            w = snprintf(out, cap, "for=%s", ip);
        } else {
            w = snprintf(out, cap, "for=\"%s\"", ip);
        }
    } else {
        w = snprintf(out, cap, "for=unknown");
    }
    if (w < 0 || (size_t)w >= cap) return false;
    len = (size_t)w;

    w = snprintf(out + len, cap - len, ";proto=%s", tls ? "https" : "http");
    if (w < 0 || (size_t)w >= cap - len) return false;
    len += (size_t)w;

    if (host && host[0]) {
        if (proxy_is_http_token(host)) {
            w = snprintf(out + len, cap - len, ";host=%s", host);
            if (w < 0 || (size_t)w >= cap - len) return false;
            len += (size_t)w;
        } else {
            if (len + 8 >= cap) return false;
            memcpy(out + len, ";host=\"", 7);
            len += 7;
            for (const char *p = host; *p; p++) {
                if (*p == '"' || *p == '\\') {
                    if (len + 2 >= cap) return false;
                    out[len++] = '\\';
                }
                if (len + 2 >= cap) return false;
                out[len++] = *p;
            }
            if (len + 2 > cap) return false;
            out[len++] = '"';
            out[len] = '\0';
        }
    }
    return true;
}

static bool proxy_peer_ip(int fd, char *out, size_t cap) {
    if (fd < 0) return false;
    int type = 0;
    socklen_t tl = sizeof(type);
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl) != 0 || type != SOCK_STREAM) return false;
    struct sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    if (getpeername(fd, (struct sockaddr *)&ss, &sl) != 0) return false;
    if (ss.ss_family == AF_INET) {
        return inet_ntop(AF_INET, &((struct sockaddr_in *)&ss)->sin_addr, out, (socklen_t)cap);
    }
    if (ss.ss_family == AF_INET6) {
        const struct in6_addr *addr = &((struct sockaddr_in6 *)&ss)->sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(addr))
            return inet_ntop(AF_INET, (const unsigned char *)addr + 12, out, (socklen_t)cap);
        return inet_ntop(AF_INET6, addr, out, (socklen_t)cap);
    }
    return false;
}

/*
 * Upstream TLS policy. An http:// target terminates TLS here (stripped).
 * An https:// target keeps at least the front connection's level: the same
 * minimum version, and hybrid post-quantum key exchange only when the client
 * negotiated it. tls_auto_promote raises every https upstream to TLS 1.3 with
 * post-quantum key exchange regardless of the client.
 */
static void proxy_set_upstream_tls(cwist_http_request *req, proxy_job *job) {
    job->front_tls_version = 0;
    job->front_tls_pq = false;
    cwist_tls_info front;
    if (cwist_http_request_tls_info(req, &front)) {
        job->front_tls_version = front.version;
        job->front_tls_pq = cwist_tls_group_is_pq(front.group);
    }
    proxy_compute_upstream_tls_for_url(job->url, job->front_tls_version, job->front_tls_pq,
                                       &job->upstream_tls_min, &job->upstream_pq_only);
}

static bool proxy_handle_options_max_forwards(cwist_http_request *req, cwist_http_response *res);
static bool proxy_header_has_token(const cwist_http_header_node *head, const char *key,
                                   const char *wanted);

/* Return the sole Host header value in @p head. Sets *ok to false on
 * duplicate Host headers or invalid header-value characters. */
static const char *proxy_single_host_header(const cwist_http_header_node *head, bool *ok) {
    const char *host = NULL;
    *ok = true;
    for (const cwist_http_header_node *h = head; h; h = h->next) {
        if (!h->key || !h->key->data || strcasecmp(h->key->data, "host") != 0) continue;
        if (host) {
            *ok = false;
            return NULL;
        }
        host = (h->value && h->value->data) ? h->value->data : "";
    }
    if (host && !cwist_proxy_header_value_ok(host)) {
        *ok = false;
        return NULL;
    }
    return host;
}

/* Build the upstream request from @p req. Returns 0 to forward, -1 when @p res
 * was already answered locally (e.g. OPTIONS Max-Forwards), or an HTTP error
 * status code. */
static int proxy_build_job(cwist_http_request *req, cwist_http_response *res, proxy_job *job) {
    switch (req->method) {
        case CWIST_HTTP_GET: job->method = "GET"; break;
        case CWIST_HTTP_POST: job->method = "POST"; break;
        case CWIST_HTTP_PUT: job->method = "PUT"; break;
        case CWIST_HTTP_DELETE: job->method = "DELETE"; break;
        case CWIST_HTTP_PATCH: job->method = "PATCH"; break;
        case CWIST_HTTP_HEAD: job->method = "HEAD"; break;
        case CWIST_HTTP_OPTIONS: job->method = "OPTIONS"; break;
        case CWIST_HTTP_CONNECT: return CWIST_HTTP_METHOD_NOT_ALLOWED;
        default: return CWIST_HTTP_NOT_IMPLEMENTED;
    }
    job->head = (req->method == CWIST_HTTP_HEAD);
    job->http10 = req->version && req->version->data && strcmp(req->version->data, "HTTP/1.0") == 0;

    const char *path = proxy_req_path(req);
    const char *query = (req->query && req->query->data) ? req->query->data : NULL;
    if (!cwist_proxy_path_is_safe(path) || !cwist_proxy_query_is_safe(query)) {
        return CWIST_HTTP_BAD_REQUEST;
    }

    bool host_ok = false;
    const char *host = proxy_single_host_header(req->headers, &host_ok);
    if (!host_ok) return CWIST_HTTP_BAD_REQUEST;
    char hk[256];
    unsigned short hport;
    if (!proxy_host_key(host, req->app->use_ssl || job->front_h3, hk, sizeof(hk), &hport)) {
        return CWIST_HTTP_BAD_REQUEST;
    }

    const char *upgrade = cwist_http_header_get(req->headers, "upgrade");
    if ((upgrade && strcasestr(upgrade, "websocket")) ||
        proxy_header_has_token(req->headers, "upgrade", "websocket")) {
        return CWIST_HTTP_NOT_IMPLEMENTED;
    }

    unsigned short port = (unsigned short)req->app->port;
    job->front_port = port;
    int miss = CWIST_HTTP_NOT_FOUND;
    size_t ridx = 0, uidx = 0;
    job->url = proxy_resolve_rule_and_url(port, host, path, query, &miss, &ridx, &uidx);
    if (!job->url) return miss;
    job->has_rule = true;
    job->rule_idx = ridx;
    job->upstream_idx = uidx;
    if (ridx < g_proxy_rule_count && g_proxy_rules[ridx].upstream_count > 1) {
        job->req_path = cwist_strdup(path);
        if (!job->req_path) return CWIST_HTTP_INTERNAL_ERROR;
        if (query && query[0]) {
            job->req_query = cwist_strdup(query);
            if (!job->req_query) return CWIST_HTTP_INTERNAL_ERROR;
        }
    }
    if (proxy_handle_options_max_forwards(req, res)) return -1;
    proxy_set_upstream_tls(req, job);

    proxy_conn_tokens tokens;
    if (!proxy_collect_connection_tokens(req->headers, &tokens)) return CWIST_HTTP_BAD_REQUEST;

    for (cwist_http_header_node *h = req->headers; h; h = h->next) {
        if (!h->key || !h->key->data) continue;
        const char *k = h->key->data;
        const char *v = (h->value && h->value->data) ? h->value->data : "";
        if (k[0] == ':') continue; /* stray pseudo-header */
        if (!cwist_proxy_header_name_ok(k) || !cwist_proxy_header_value_ok(v)) {
            return CWIST_HTTP_BAD_REQUEST;
        }
        if (strncasecmp(k, "x-forwarded-", 12) == 0 || proxy_in_list(k_proxy_hop_by_hop, k) ||
            proxy_in_list(k_proxy_req_drop, k) || proxy_in_tokens(&tokens, k))
            continue;
        if (!proxy_append_header(&job->headers, k, v)) return CWIST_HTTP_INTERNAL_ERROR;
    }
    /* "Name:" tells curl not to add a default the client did not send. */
    static const char *const k_proxy_curl_defaults[] = {"Accept", "Content-Type", NULL};
    for (size_t i = 0; k_proxy_curl_defaults[i]; i++) {
        if (cwist_http_header_get(req->headers, k_proxy_curl_defaults[i])) continue;
        char marker[32];
        snprintf(marker, sizeof(marker), "%s:", k_proxy_curl_defaults[i]);
        struct curl_slist *next = curl_slist_append(job->headers, marker);
        if (!next) return CWIST_HTTP_INTERNAL_ERROR;
        job->headers = next;
    }
    struct curl_slist *next = curl_slist_append(job->headers, "Expect:");
    if (!next) return CWIST_HTTP_INTERNAL_ERROR;
    job->headers = next;

    if (g_proxy_cfg.preserve_host && host && host[0] &&
        !proxy_append_header(&job->headers, "Host", host)) {
        return CWIST_HTTP_INTERNAL_ERROR;
    }
    char ip[INET6_ADDRSTRLEN];
    bool have_ip = proxy_peer_ip(req->client_fd, ip, sizeof(ip));
    if (have_ip && !proxy_append_header(&job->headers, "X-Forwarded-For", ip)) {
        return CWIST_HTTP_INTERNAL_ERROR;
    }
    if (host && host[0] && !proxy_append_header(&job->headers, "X-Forwarded-Host", host)) {
        return CWIST_HTTP_INTERNAL_ERROR;
    }
    bool tls = req->app->use_ssl || job->front_h3;
    if (!proxy_append_header(&job->headers, "X-Forwarded-Proto", tls ? "https" : "http")) {
        return CWIST_HTTP_INTERNAL_ERROR;
    }
    char forwarded[512];
    if (!proxy_format_forwarded(have_ip ? ip : NULL, tls, host, forwarded, sizeof(forwarded)) ||
        !proxy_append_header(&job->headers, "Forwarded", forwarded)) {
        return CWIST_HTTP_INTERNAL_ERROR;
    }
    const char *via = "1.1 cwist";
    if (req->version && req->version->data && strcmp(req->version->data, "HTTP/2") == 0)
        via = "2 cwist";
    else if (req->version && req->version->data && strcmp(req->version->data, "HTTP/3") == 0)
        via = "3 cwist";
    if (!proxy_append_header(&job->headers, "Via", via)) return CWIST_HTTP_INTERNAL_ERROR;

    if (req->body && req->body->data && req->body->size > 0) {
        job->body = (char *)cwist_alloc(req->body->size);
        if (!job->body) return CWIST_HTTP_INTERNAL_ERROR;
        memcpy(job->body, req->body->data, req->body->size);
        job->body_len = req->body->size;
    }
    return 0;
}

/* --- WebSocket & CONNECT passthrough (raw tunnel, HTTP/1.1 cleartext & TLS) --
 *
 * A WebSocket upgrade or CONNECT tunnel cannot go through the curl HTTP
 * exchange: once established the connection is a bidirectional byte stream for
 * the life of the session. We dial the rule-resolved upstream with curl in
 * CONNECT_ONLY mode (which also performs TLS for https:// targets), complete
 * the handshake (replay the upgrade for WebSocket, or send 200 Connection
 * Established for CONNECT), then hand the client connection (raw fd for
 * cleartext, or cwist_https_connection/SSL for TLS HTTP/1.1) to a relay thread
 * that pumps bytes both ways until either side closes. Muxed HTTP/2 and HTTP/3
 * fronts return 501. */

typedef struct proxy_tunnel {
    int client_fd; /* owned by the relay once started */
    cwist_https_connection *client_tls; /* non-NULL if relay owns the cwist_https_connection */
    SSL *client_ssl; /* non-NULL on TLS HTTP/1.1 fronts */
    CURL *curl; /* CONNECT_ONLY upstream; owns the TLS/TCP socket */
    curl_socket_t up_fd;
} proxy_tunnel;

#define PROXY_CONNECT_MAX_TUNNELS 256
static atomic_size_t g_connect_tunnel_count;

static void proxy_tunnel_free(proxy_tunnel *t) {
    if (!t) return;
    if (t->client_tls) {
        cwist_https_close_connection(t->client_tls);
    } else if (t->client_ssl) {
        (void)SSL_shutdown(t->client_ssl);
        SSL_free(t->client_ssl);
        if (t->client_fd >= 0) close(t->client_fd);
    } else if (t->client_fd >= 0) {
        close(t->client_fd);
    }
    if (t->curl) curl_easy_cleanup(t->curl);
    cwist_curl_global_release();
    cwist_free(t);
    atomic_fetch_sub(&g_connect_tunnel_count, 1);
}

/* curl_easy_send the whole buffer (TLS-aware), waiting on EAGAIN. */
static bool proxy_tunnel_up_send(CURL *curl, curl_socket_t fd, const char *buf, size_t len) {
    size_t off = 0;
    uint64_t deadline = proxy_monotonic_ms() + 30000ULL;
    while (off < len) {
        size_t n = 0;
        CURLcode cc = curl_easy_send(curl, buf + off, len - off, &n);
        if (cc == CURLE_OK) {
            if (n == 0) return false;
            off += n;
        } else if (cc == CURLE_AGAIN) {
            uint64_t now = proxy_monotonic_ms();
            if (now >= deadline) return false;
            uint64_t rem = deadline - now;
            int wait_ms = rem > (uint64_t)INT_MAX ? INT_MAX : (int)rem;
            struct pollfd p = {.fd = fd, .events = POLLOUT};
            int pr = poll(&p, 1, wait_ms);
            if (pr < 0 && errno == EINTR) continue;
            if (pr <= 0) return false;
        } else {
            return false;
        }
    }
    return true;
}

static bool proxy_fd_write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    uint64_t deadline = proxy_monotonic_ms() + 30000ULL;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            uint64_t now = proxy_monotonic_ms();
            if (now >= deadline) return false;
            uint64_t rem = deadline - now;
            int wait_ms = rem > (uint64_t)INT_MAX ? INT_MAX : (int)rem;
            struct pollfd p = {.fd = fd, .events = POLLOUT};
            int pr = poll(&p, 1, wait_ms);
            if (pr < 0 && errno == EINTR) continue;
            if (pr <= 0) return false;
        } else {
            return false; /* n == 0 or hard error */
        }
    }
    return true;
}

typedef struct proxy_tunnel_buf {
    char data[16384];
    size_t off;
    size_t len;
} proxy_tunnel_buf;

static bool proxy_tunnel_flush_client(proxy_tunnel *t, proxy_tunnel_buf *b,
                                      uint64_t *last_active_ms, bool *want_read_out,
                                      bool *want_write_out) {
    if (want_read_out) *want_read_out = false;
    if (want_write_out) *want_write_out = false;
    if (t->client_ssl) {
        while (b->len > 0) {
            int chunk = b->len > (size_t)INT_MAX ? INT_MAX : (int)b->len;
            ERR_clear_error();
            int n = SSL_write(t->client_ssl, b->data + b->off, chunk);
            if (n > 0) {
                b->off += (size_t)n;
                b->len -= (size_t)n;
                if (b->len == 0) b->off = 0;
                *last_active_ms = proxy_monotonic_ms();
                continue;
            }
            int err = SSL_get_error(t->client_ssl, n);
            if (err == SSL_ERROR_WANT_READ) {
                if (want_read_out) *want_read_out = true;
                return true;
            }
            if (err == SSL_ERROR_WANT_WRITE) {
                if (want_write_out) *want_write_out = true;
                return true;
            }
            if (err == SSL_ERROR_SYSCALL && errno == EINTR) continue;
            return false;
        }
        return true;
    }
    while (b->len > 0) {
        ssize_t n = send(t->client_fd, b->data + b->off, b->len, MSG_NOSIGNAL);
        if (n > 0) {
            b->off += (size_t)n;
            b->len -= (size_t)n;
            if (b->len == 0) b->off = 0;
            *last_active_ms = proxy_monotonic_ms();
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (want_write_out) *want_write_out = true;
            return true;
        }
        return false;
    }
    return true;
}

static bool proxy_tunnel_flush_up(CURL *curl, proxy_tunnel_buf *b, uint64_t *last_active_ms) {
    while (b->len > 0) {
        size_t n = 0;
        CURLcode cc = curl_easy_send(curl, b->data + b->off, b->len, &n);
        if (cc == CURLE_OK) {
            if (n == 0) return false;
            b->off += n;
            b->len -= n;
            if (b->len == 0) b->off = 0;
            *last_active_ms = proxy_monotonic_ms();
            continue;
        }
        if (cc == CURLE_AGAIN) return true;
        return false;
    }
    return true;
}

static void proxy_tunnel_compact(proxy_tunnel_buf *b) {
    if (b->off > 0 && b->len > 0) {
        memmove(b->data, b->data + b->off, b->len);
        b->off = 0;
    } else if (b->len == 0) {
        b->off = 0;
    }
}

static void *proxy_tunnel_run(void *arg) {
    proxy_tunnel *t = (proxy_tunnel *)arg;
    static const uint64_t k_idle_ms = 120000ULL;
    bool client_rd_open = true;
    bool up_rd_open = true;
    bool client_wr_closed = false;
    bool up_wr_closed = false;
    bool up_may_have_more = false;
    bool client_wr_want_read = false;
    bool client_wr_want_write = false;
    bool client_rd_want_write = false;
    proxy_tunnel_buf c2u = {.off = 0, .len = 0};
    proxy_tunnel_buf u2c = {.off = 0, .len = 0};
    uint64_t last_active_ms = proxy_monotonic_ms();

    for (;;) {
        if (!client_rd_open && c2u.len == 0 && !up_wr_closed) {
            (void)shutdown(t->up_fd, SHUT_WR);
            up_wr_closed = true;
        }
        if (!up_rd_open && u2c.len == 0 && !client_wr_closed) {
            if (t->client_ssl) (void)SSL_shutdown(t->client_ssl);
            (void)shutdown(t->client_fd, SHUT_WR);
            client_wr_closed = true;
        }
        if (client_wr_closed && up_wr_closed) break;

        uint64_t now = proxy_monotonic_ms();
        if (now - last_active_ms >= k_idle_ms) break;
        uint64_t rem = k_idle_ms - (now - last_active_ms);
        int timeout_ms = rem > 1000ULL ? 1000 : (int)rem;

        struct pollfd fds[2] = {
            {.fd = t->client_fd, .events = 0},
            {.fd = t->up_fd, .events = 0},
        };
        bool client_wr_tls_retry =
            t->client_ssl && (client_wr_want_read || client_wr_want_write);
        bool can_read_client = client_rd_open && !up_wr_closed && c2u.len < sizeof(c2u.data);
        bool client_tls_pending =
            t->client_ssl && can_read_client && SSL_pending(t->client_ssl) > 0;
        if (can_read_client) {
            fds[0].events |= client_rd_want_write ? POLLOUT : POLLIN;
        }
        if (!client_wr_closed && u2c.len > 0) {
            fds[0].events |= client_wr_want_read ? POLLIN : POLLOUT;
        }
        if (fds[0].events == 0) fds[0].fd = -1;

        bool can_read_up =
            up_rd_open && !client_wr_closed && !client_wr_tls_retry && u2c.len < sizeof(u2c.data);
        if (can_read_up) {
            fds[1].events |= POLLIN;
        }
        if (!up_wr_closed && c2u.len > 0) {
            fds[1].events |= POLLOUT;
        }
        if (fds[1].events == 0) fds[1].fd = -1;
        if (fds[0].fd < 0 && fds[1].fd < 0) break;

        /* TLS records may leave already-decrypted bytes buffered inside curl
         * or SSL without socket POLLIN; poll non-blockingly when we have room. */
        if ((up_may_have_more && can_read_up) || client_tls_pending) timeout_ms = 0;

        int pr = poll(fds, 2, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0 && !(up_may_have_more && can_read_up) && !client_tls_pending) continue;

        /* Flush pending writes first so buffer space frees up for reads. */
        if (!client_wr_closed && u2c.len > 0 &&
            (fds[0].revents & ((client_wr_want_read ? POLLIN : POLLOUT) | POLLERR | POLLHUP))) {
            bool wr_want_read = false;
            bool wr_want_write = false;
            if (!proxy_tunnel_flush_client(t, &u2c, &last_active_ms, &wr_want_read,
                                           &wr_want_write)) {
                u2c.off = 0;
                u2c.len = 0;
                client_wr_closed = true;
                up_rd_open = false;
                up_may_have_more = false;
                client_wr_want_read = false;
                client_wr_want_write = false;
            } else {
                client_wr_want_read = wr_want_read;
                client_wr_want_write = wr_want_write;
            }
        }
        client_wr_tls_retry = t->client_ssl && (client_wr_want_read || client_wr_want_write);
        if (!up_wr_closed && c2u.len > 0 && (fds[1].revents & (POLLOUT | POLLERR | POLLHUP))) {
            if (!proxy_tunnel_flush_up(t->curl, &c2u, &last_active_ms)) {
                c2u.off = 0;
                c2u.len = 0;
                up_wr_closed = true;
                client_rd_open = false;
                (void)shutdown(t->client_fd, SHUT_RD);
            }
        }

        if (client_rd_open && !up_wr_closed && c2u.len < sizeof(c2u.data) &&
            (client_tls_pending ||
             (fds[0].revents & ((client_rd_want_write ? POLLOUT : POLLIN) | POLLHUP | POLLERR)))) {
            client_rd_want_write = false;
            proxy_tunnel_compact(&c2u);
            if (t->client_ssl) {
                for (;;) {
                    int space = (int)(sizeof(c2u.data) - c2u.len);
                    ERR_clear_error();
                    int n = SSL_read(t->client_ssl, c2u.data + c2u.len, space);
                    if (n > 0) {
                        c2u.len += (size_t)n;
                        last_active_ms = proxy_monotonic_ms();
                        break;
                    }
                    int err = SSL_get_error(t->client_ssl, n);
                    if (err == SSL_ERROR_ZERO_RETURN) {
                        client_rd_open = false;
                        break;
                    }
                    if (err == SSL_ERROR_WANT_READ) break;
                    if (err == SSL_ERROR_WANT_WRITE) {
                        client_rd_want_write = true;
                        break;
                    }
                    if (err == SSL_ERROR_SYSCALL && n == 0) {
                        client_rd_open = false;
                        break;
                    }
                    if (err == SSL_ERROR_SYSCALL && errno == EINTR) continue;
                    client_rd_open = false;
                    break;
                }
            } else {
                for (;;) {
                    ssize_t n =
                        recv(t->client_fd, c2u.data + c2u.len, sizeof(c2u.data) - c2u.len, 0);
                    if (n > 0) {
                        c2u.len += (size_t)n;
                        last_active_ms = proxy_monotonic_ms();
                        break;
                    }
                    if (n == 0) {
                        client_rd_open = false;
                        break;
                    }
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    client_rd_open = false;
                    break;
                }
            }
            if (c2u.len > 0 && !proxy_tunnel_flush_up(t->curl, &c2u, &last_active_ms)) {
                c2u.off = 0;
                c2u.len = 0;
                up_wr_closed = true;
                client_rd_open = false;
                (void)shutdown(t->client_fd, SHUT_RD);
            }
        }

        if (up_rd_open && !client_wr_closed && !client_wr_tls_retry &&
            u2c.len < sizeof(u2c.data) &&
            (up_may_have_more || (fds[1].revents & (POLLIN | POLLHUP | POLLERR)))) {
            proxy_tunnel_compact(&u2c);
            while (u2c.len < sizeof(u2c.data)) {
                size_t n = 0;
                CURLcode cc =
                    curl_easy_recv(t->curl, u2c.data + u2c.len, sizeof(u2c.data) - u2c.len, &n);
                if (cc == CURLE_OK) {
                    if (n == 0) {
                        up_rd_open = false;
                        up_may_have_more = false;
                        break;
                    }
                    u2c.len += n;
                    last_active_ms = proxy_monotonic_ms();
                    up_may_have_more = true;
                } else if (cc == CURLE_AGAIN) {
                    up_may_have_more = false;
                    break;
                } else {
                    up_rd_open = false;
                    up_may_have_more = false;
                    break;
                }
            }
            if (u2c.len > 0) {
                bool wr_want_read = false;
                bool wr_want_write = false;
                if (!proxy_tunnel_flush_client(t, &u2c, &last_active_ms, &wr_want_read,
                                               &wr_want_write)) {
                    u2c.off = 0;
                    u2c.len = 0;
                    client_wr_closed = true;
                    up_rd_open = false;
                    up_may_have_more = false;
                    client_wr_want_read = false;
                    client_wr_want_write = false;
                } else {
                    client_wr_want_read = wr_want_read;
                    client_wr_want_write = wr_want_write;
                }
            }
        }
    }
    proxy_tunnel_free(t);
    return NULL;
}

/* Dial @p url in CONNECT_ONLY mode, taking ownership of @p url. On success
 * holds one cwist_curl_global_acquire() reference owned by the caller. */
static bool proxy_tunnel_dial_url(char *url, long upstream_tls_min, bool upstream_pq_only,
                                  CURL **curl_out, curl_socket_t *up_fd_out) {
    cwist_curl_global_acquire();
    CURL *curl = curl_easy_init();
    if (!curl) {
        cwist_curl_global_release();
        cwist_free(url);
        return false;
    }
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, (long)g_proxy_cfg.connect_timeout_ms);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    if (upstream_tls_min != CURL_SSLVERSION_DEFAULT) {
        curl_easy_setopt(curl, CURLOPT_SSLVERSION, upstream_tls_min);
    }
    if (upstream_pq_only) {
        curl_easy_setopt(curl, CURLOPT_SSL_EC_CURVES, PROXY_PQ_GROUPS);
    }
    if (g_proxy_cfg.upstream_ca_path) {
        curl_easy_setopt(curl, CURLOPT_CAINFO, g_proxy_cfg.upstream_ca_path);
    }
    cwist_free(url); /* curl copied CURLOPT_URL */

    if (curl_easy_perform(curl) != CURLE_OK) {
        curl_easy_cleanup(curl);
        cwist_curl_global_release();
        return false;
    }
    curl_socket_t up_fd = CURL_SOCKET_BAD;
    if (curl_easy_getinfo(curl, CURLINFO_ACTIVESOCKET, &up_fd) != CURLE_OK ||
        up_fd == CURL_SOCKET_BAD) {
        curl_easy_cleanup(curl);
        cwist_curl_global_release();
        return false;
    }
    *curl_out = curl;
    *up_fd_out = up_fd;
    return true;
}

static bool proxy_tunnel_dial(cwist_http_request *req, char *url, CURL **curl_out,
                              curl_socket_t *up_fd_out) {
    proxy_job tls_probe;
    memset(&tls_probe, 0, sizeof(tls_probe));
    tls_probe.url = url;
    proxy_set_upstream_tls(req, &tls_probe);
    return proxy_tunnel_dial_url(url, tls_probe.upstream_tls_min, tls_probe.upstream_pq_only,
                                 curl_out, up_fd_out);
}

/* Reserve one of the PROXY_CONNECT_MAX_TUNNELS relay slots. Done before the
 * upstream dial (#1582), so a full proxy answers 503 at once instead of
 * blocking a worker on a dial whose tunnel it would refuse anyway. The slot
 * is released by proxy_tunnel_free() once a relay owns it, otherwise by
 * proxy_tunnel_unreserve(). */
static size_t proxy_tunnel_max(void) {
    static _Atomic size_t cached;
    size_t v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v == 0) {
        v = PROXY_CONNECT_MAX_TUNNELS;
        const char *env = getenv("CWIST_PROXY_CONNECT_MAX_TUNNELS");
        if (env && *env) {
            char *end = NULL;
            unsigned long parsed = strtoul(env, &end, 10);
            if (end && *end == '\0' && env[0] != '-' && parsed > 0 && parsed <= 65536)
                v = (size_t)parsed;
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v;
}

static bool proxy_tunnel_reserve(void) {
    size_t active = atomic_fetch_add(&g_connect_tunnel_count, 1) + 1;
    if (active > proxy_tunnel_max()) {
        atomic_fetch_sub(&g_connect_tunnel_count, 1);
        return false;
    }
    return true;
}

static void proxy_tunnel_unreserve(void) {
    atomic_fetch_sub(&g_connect_tunnel_count, 1);
}

/* Fail a tunnel attempt whose reserved slot is not used. Before any byte
 * went to the client this is an ordinary error response. After a CONNECT
 * 2xx every following byte is tunnel data (RFC 9110 section 9.3.6), so a
 * second response would be read as tunnel bytes: the connection is closed
 * without one instead (#1582). */
static void proxy_tunnel_fail(cwist_http_request *req, cwist_http_response *res, bool committed,
                              int status, const char *text) {
    proxy_tunnel_unreserve();
    if (committed) {
        /* An upgraded request gets no response; the serve loop closes it. */
        req->upgraded = true;
        req->keep_alive = false;
        res->keep_alive = false;
        return;
    }
    proxy_set_text(res, status, text);
}

/* Hand @p client_fd (plus optional TLS connection/SSL) and @p curl over to a
 * detached relay thread. The caller holds a slot from proxy_tunnel_reserve().
 * On success returns true and the relay owns the client side, @p curl, and the
 * tunnel slot. On failure returns false and the caller retains ownership. */
static bool proxy_tunnel_start_conn(int client_fd, cwist_https_connection *client_tls,
                                    SSL *client_ssl, const char *preread, size_t preread_len,
                                    CURL *curl, curl_socket_t up_fd, int *err_status) {
    if (preread && preread_len > 0) {
        if (!proxy_tunnel_up_send(curl, up_fd, preread, preread_len)) {
            if (err_status) *err_status = CWIST_HTTP_BAD_GATEWAY;
            return false;
        }
    }

    proxy_tunnel *t = (proxy_tunnel *)cwist_alloc(sizeof(*t));
    if (!t) {
        if (err_status) *err_status = CWIST_HTTP_INTERNAL_ERROR;
        return false;
    }
    cwist_gc_scope_disown(t);
    t->client_fd = client_fd;
    t->client_tls = client_tls;
    t->client_ssl = client_ssl;
    t->curl = curl;
    t->up_fd = up_fd;
    int fl = fcntl(t->client_fd, F_GETFL, 0);
    if (fl >= 0) fcntl(t->client_fd, F_SETFL, fl | O_NONBLOCK);

    pthread_t tid;
    if (pthread_create(&tid, NULL, proxy_tunnel_run, t) != 0) {
        cwist_free(t);
        if (err_status) *err_status = CWIST_HTTP_SERVICE_UNAVAILABLE;
        return false;
    }
    pthread_detach(tid);
    return true;
}

static bool proxy_tunnel_start_fd(int client_fd, const char *preread, size_t preread_len,
                                  CURL *curl, curl_socket_t up_fd, int *err_status) {
    return proxy_tunnel_start_conn(client_fd, NULL, NULL, preread, preread_len, curl, up_fd,
                                   err_status);
}

/* Hand @p req's client connection (cleartext or TLS HTTP/1.1) and @p curl over
 * to a detached relay thread. The caller holds a slot from
 * proxy_tunnel_reserve(); @p committed says a 2xx/101 already went to the client. */
static void proxy_tunnel_start(cwist_http_request *req, cwist_http_response *res, CURL *curl,
                               curl_socket_t up_fd, bool committed) {
    /* Flush any bytes the recv stash already read past the request head. */
    cwist_http_async_conn_t *aconn = (cwist_http_async_conn_t *)req->async_conn;
    cwist_https_connection *tls = (cwist_https_connection *)req->https_conn;
    const char *preread = NULL;
    size_t preread_len = 0;
    if (aconn && aconn->rbuf && aconn->len > 0) {
        preread = aconn->rbuf;
        preread_len = aconn->len;
    } else if (tls && tls->read_buf && tls->buf_len > 0) {
        preread = tls->read_buf;
        preread_len = tls->buf_len;
    }
    int cfd = tls ? tls->fd : req->client_fd;
    cwist_https_connection *owned_tls = (tls && aconn) ? tls : NULL;
    SSL *client_ssl = tls ? tls->ssl : NULL;

    int err_status = CWIST_HTTP_BAD_GATEWAY;
    bool disowned_tls =
        (owned_tls && cwist_full_gc_enabled()) ? cwist_conn_registry_disown(owned_tls) : false;
    bool started = proxy_tunnel_start_conn(cfd, owned_tls, client_ssl, preread, preread_len, curl,
                                           up_fd, &err_status);
    if (aconn && aconn->rbuf && aconn->len > 0) {
        aconn->len = 0;
        aconn->rbuf[0] = '\0';
    } else if (!owned_tls && tls && tls->read_buf && tls->buf_len > 0) {
        tls->buf_len = 0;
    }
    if (!started) {
        if (disowned_tls) cwist_conn_registry_adopt(owned_tls);
        curl_easy_cleanup(curl);
        cwist_curl_global_release();
        const char *msg = err_status == CWIST_HTTP_SERVICE_UNAVAILABLE ? "503 Service Unavailable"
                          : err_status == CWIST_HTTP_INTERNAL_ERROR    ? "500 Internal Server Error"
                                                                       : "502 Bad Gateway";
        proxy_tunnel_fail(req, res, committed, err_status, msg);
        return;
    }

    if (tls) {
        if (aconn) {
            aconn->https_conn = NULL;
            req->https_conn = NULL;
        } else {
            /* Classic HTTPS thread pool: https_pool_worker will still free the
             * cwist_https_connection wrapper; nulling ssl/fd hands them to the relay. */
            tls->ssl = NULL;
            tls->fd = -1;
        }
    }

    /* The relay owns the client connection now. Signal the serve loop to detach. */
    req->ws_async_handoff = true;
}

/* True when any header named @p key contains @p wanted as a comma-separated token. */
static bool proxy_header_has_token(const cwist_http_header_node *head, const char *key,
                                   const char *wanted) {
    size_t want_len = strlen(wanted);
    for (const cwist_http_header_node *h = head; h; h = h->next) {
        if (!h->key || !h->key->data || strcasecmp(h->key->data, key) != 0) continue;
        const char *v = (h->value && h->value->data) ? h->value->data : "";
        while (*v) {
            while (*v == ' ' || *v == '\t' || *v == ',') v++;
            const char *s = v;
            while (*v && *v != ',') v++;
            const char *e = v;
            while (e > s && (e[-1] == ' ' || e[-1] == '\t')) e--;
            if ((size_t)(e - s) == want_len && strncasecmp(s, wanted, want_len) == 0) return true;
        }
    }
    return false;
}

/* True when @p req arrived as a WebSocket upgrade (RFC 6455 section 4.1
 * requires GET). */
static bool proxy_req_is_ws_upgrade(cwist_http_request *req) {
    return req->method == CWIST_HTTP_GET &&
           proxy_header_has_token(req->headers, "upgrade", "websocket") &&
           proxy_header_has_token(req->headers, "connection", "upgrade");
}

/* True when the front connection is an HTTP/1.1 byte stream (cleartext or TLS
 * HTTP/1.1) that a WebSocket/CONNECT relay can take over. Muxed HTTP/2 and
 * HTTP/3 fronts return false (501 Not Implemented). */
static bool proxy_front_is_h1_tunnelable(cwist_http_request *req) {
    if (!req || !req->app) return false;
    if (req->h2_queue != NULL) return false;
    if (req->version && req->version->data &&
        (strcmp(req->version->data, "HTTP/2") == 0 || strcmp(req->version->data, "HTTP/3") == 0)) {
        return false;
    }
    if (req->https_conn != NULL) {
        cwist_https_connection *tls = (cwist_https_connection *)req->https_conn;
        return tls->ssl != NULL && tls->fd >= 0 && !cwist_https_connection_uses_http2(tls);
    }
    return !req->app->use_ssl;
}

/* Split "scheme://host[:port]/path?query" into its authority and origin-form
 * target. @p authority and @p target point into @p url / fallbacks; returns
 * false on a malformed URL. */
static bool proxy_url_split(const char *url, const char **authority_begin, size_t *authority_len,
                            const char **target) {
    const char *p = strstr(url, "://");
    if (!p) return false;
    p += 3;
    const char *slash = strchr(p, '/');
    *authority_begin = p;
    *authority_len = slash ? (size_t)(slash - p) : strlen(p);
    *target = slash ? slash : "/";
    return *authority_len > 0;
}

/* Build the upstream handshake request into @p out (NUL-terminated). Forwards
 * the client's headers (Host rewritten to the upstream authority, hop-by-hop
 * proxy fields dropped, Upgrade/Connection/Sec-WebSocket-* preserved) and adds
 * the X-Forwarded-* set. Returns the length, or 0 on overflow/error. */
static size_t proxy_ws_build_request(cwist_http_request *req, const char *target,
                                     const char *authority_begin, size_t authority_len,
                                     const char *client_host, const char *xff, bool front_tls,
                                     char *out, size_t cap) {
    const char *host_val = authority_begin;
    size_t host_len = authority_len;
    if (g_proxy_cfg.preserve_host && client_host && client_host[0]) {
        host_val = client_host;
        host_len = strlen(client_host);
    }
    if (host_len > INT_MAX) return 0;
    int w =
        snprintf(out, cap, "GET %s HTTP/1.1\r\nHost: %.*s\r\n", target, (int)host_len, host_val);
    if (w < 0 || (size_t)w >= cap) return 0;
    size_t len = (size_t)w;
    proxy_conn_tokens tokens;
    if (!proxy_collect_connection_tokens(req->headers, &tokens)) return 0;

    for (cwist_http_header_node *h = req->headers; h; h = h->next) {
        if (!h->key || !h->key->data) continue;
        const char *k = h->key->data;
        const char *v = (h->value && h->value->data) ? h->value->data : "";
        if (k[0] == ':') continue;
        if (strcasecmp(k, "host") == 0 || strcasecmp(k, "connection") == 0) continue;
        if (strncasecmp(k, "x-forwarded-", 12) == 0) continue; /* regenerated below */
        if (strcasecmp(k, "upgrade") != 0 && strncasecmp(k, "sec-websocket-", 14) != 0 &&
            (proxy_in_list(k_proxy_hop_by_hop, k) || proxy_in_list(k_proxy_req_drop, k) ||
             proxy_in_tokens(&tokens, k)))
            continue;
        if (!cwist_proxy_header_name_ok(k) || !cwist_proxy_header_value_ok(v)) return 0;
        w = snprintf(out + len, cap - len, "%s: %s\r\n", k, v);
        if (w < 0 || (size_t)w >= cap - len) return 0;
        len += (size_t)w;
    }

    w = snprintf(out + len, cap - len, "Connection: Upgrade\r\nVia: 1.1 cwist\r\n");
    if (w < 0 || (size_t)w >= cap - len) return 0;
    len += (size_t)w;
    if (xff && xff[0]) {
        w = snprintf(out + len, cap - len, "X-Forwarded-For: %s\r\n", xff);
        if (w < 0 || (size_t)w >= cap - len) return 0;
        len += (size_t)w;
    }
    if (client_host && client_host[0]) {
        w = snprintf(out + len, cap - len, "X-Forwarded-Host: %s\r\n", client_host);
        if (w < 0 || (size_t)w >= cap - len) return 0;
        len += (size_t)w;
    }
    w = snprintf(out + len, cap - len, "X-Forwarded-Proto: %s\r\n", front_tls ? "https" : "http");
    if (w < 0 || (size_t)w >= cap - len) return 0;
    len += (size_t)w;
    char forwarded[512];
    if (!proxy_format_forwarded(xff, front_tls, client_host, forwarded, sizeof(forwarded))) {
        return 0;
    }
    w = snprintf(out + len, cap - len, "Forwarded: %s\r\n\r\n", forwarded);
    if (w < 0 || (size_t)w >= cap - len) return 0;
    len += (size_t)w;
    return len;
}

/* --- Upstream WebSocket handshake response (#1604) ----------------------------
 *
 * The relay must not join the two streams until the upstream has accepted the
 * upgrade: otherwise a non-101 answer leaves the client with a raw pipe to the
 * upstream, and every later request on the connection skips the rule table,
 * the path and header checks and X-Forwarded-For. The proxy therefore reads
 * the upstream response head itself, bounded in size and in time
 * (cwist_proxy.timeout_ms), and only a 101 that passes the RFC 6455
 * section 4.1 checks starts the relay. */

#define PROXY_WS_HEAD_MAX ((size_t)16 << 10)
#define PROXY_WS_READ_CHUNK ((size_t)16 << 10)
#define PROXY_WS_GUID "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

typedef struct proxy_up_reader {
    CURL *curl;
    curl_socket_t fd;
    struct timespec deadline;
    char *buf;
    size_t len;
    size_t cap;
} proxy_up_reader;

enum { PROXY_UP_EOF = 0, PROXY_UP_ERROR = -1, PROXY_UP_TIMEOUT = -2 };

static int proxy_ms_until(const struct timespec *deadline) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long long ms = (long long)(deadline->tv_sec - now.tv_sec) * 1000 +
                   (deadline->tv_nsec - now.tv_nsec) / 1000000;
    if (ms <= 0) return 0;
    return ms > INT_MAX ? INT_MAX : (int)ms;
}

/* Receive more upstream bytes into @p r->buf, which never grows past @p max
 * bytes. Returns the byte count, PROXY_UP_EOF, PROXY_UP_TIMEOUT, or
 * PROXY_UP_ERROR (also when @p max is already reached). */
static long proxy_up_read_more(proxy_up_reader *r, size_t max) {
    if (r->len >= max) return PROXY_UP_ERROR;
    if (r->cap == r->len) {
        size_t need = max - r->len > PROXY_WS_READ_CHUNK ? r->len + PROXY_WS_READ_CHUNK : max;
        size_t cap = cwist_proxy_body_grow(r->cap, need, max);
        if (cap <= r->len) return PROXY_UP_ERROR;
        char *grown = (char *)cwist_realloc(r->buf, cap);
        if (!grown) return PROXY_UP_ERROR;
        r->buf = grown;
        r->cap = cap;
    }
    for (;;) {
        size_t n = 0;
        CURLcode cc = curl_easy_recv(r->curl, r->buf + r->len, r->cap - r->len, &n);
        if (cc == CURLE_OK) {
            if (n == 0) return PROXY_UP_EOF;
            r->len += n;
            return (long)n;
        }
        if (cc != CURLE_AGAIN) return PROXY_UP_ERROR;
        int ms = proxy_ms_until(&r->deadline);
        if (ms == 0) return PROXY_UP_TIMEOUT;
        struct pollfd p = {.fd = r->fd, .events = POLLIN};
        int pr = poll(&p, 1, ms);
        if (pr == 0) return PROXY_UP_TIMEOUT;
        if (pr < 0 && errno != EINTR) return PROXY_UP_ERROR;
    }
}

/* Offset just past the CRLFCRLF that ends the head at the start of @p buf,
 * or 0 when it has not arrived yet. */
static size_t proxy_head_end(const char *buf, size_t len) {
    for (size_t i = 3; i < len; i++) {
        if (buf[i] == '\n' && buf[i - 1] == '\r' && buf[i - 2] == '\n' && buf[i - 3] == '\r')
            return i + 1;
    }
    return 0;
}

/* Parse the response head @p buf[0, @p head_len) (ending in CRLFCRLF) into
 * its status code and a validated header list. Returns the status, or -1 on
 * a malformed head (RFC 9112 sections 4 and 5; obs-fold is rejected). */
static int proxy_parse_up_head(const char *buf, size_t head_len, cwist_http_header_node **headers) {
    *headers = NULL;
    if (head_len < 16 || memchr(buf, '\0', head_len) || memcmp(buf, "HTTP/1.", 7) != 0 ||
        (buf[7] != '0' && buf[7] != '1') || buf[8] != ' ')
        return -1;
    int status = 0;
    for (int i = 9; i < 12; i++) {
        if (buf[i] < '0' || buf[i] > '9') return -1;
        status = status * 10 + (buf[i] - '0');
    }
    if (status < 100 || (buf[12] != ' ' && buf[12] != '\r')) return -1;

    const char *end = buf + head_len - 2; /* the final empty line */
    const char *p = memchr(buf, '\n', head_len);
    if (!p) return -1;
    p++;
    size_t count = 0;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        if (!nl || nl == p || nl[-1] != '\r') goto bad;
        const char *le = nl - 1;
        if (p[0] == ' ' || p[0] == '\t' || ++count > 200) goto bad;
        const char *colon = memchr(p, ':', (size_t)(le - p));
        if (!colon || colon == p || (size_t)(colon - p) >= 256) goto bad;
        char name[256];
        memcpy(name, p, (size_t)(colon - p));
        name[colon - p] = '\0';
        const char *v = colon + 1;
        const char *ve = le;
        while (v < ve && (*v == ' ' || *v == '\t')) v++;
        while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
        char *value = proxy_strndup(v, (size_t)(ve - v));
        if (!value) goto bad;
        bool ok = cwist_proxy_header_name_ok(name) && cwist_proxy_header_value_ok(value);
        if (ok) cwist_http_header_add(headers, name, value);
        cwist_free(value);
        if (!ok) goto bad;
        p = nl + 1;
    }
    return status;
bad:
    cwist_http_header_free_all(*headers);
    *headers = NULL;
    return -1;
}

/* RFC 6455 section 4.1: the 101 must carry Upgrade: websocket, the
 * "upgrade" connection option, and the Sec-WebSocket-Accept derived from the
 * key the client sent. */
static bool proxy_ws_101_valid(cwist_http_header_node *up_headers, const char *client_key) {
    const char *upgrade = cwist_http_header_get(up_headers, "upgrade");
    if (!upgrade || strcasecmp(upgrade, "websocket") != 0) return false;
    proxy_conn_tokens tokens;
    if (!proxy_collect_connection_tokens(up_headers, &tokens) ||
        !proxy_in_tokens(&tokens, "upgrade"))
        return false;
    const char *accept = NULL;
    for (cwist_http_header_node *h = up_headers; h; h = h->next) {
        if (strcasecmp(h->key->data, "sec-websocket-accept") != 0) continue;
        if (accept) return false; /* repeated */
        accept = h->value->data;
    }
    if (!accept) return false;

    char combined[64 + sizeof(PROXY_WS_GUID)];
    int w = snprintf(combined, sizeof(combined), "%s%s", client_key, PROXY_WS_GUID);
    if (w < 0 || (size_t)w >= sizeof(combined)) return false;
    uint8_t hash[20];
    sha1((const uint8_t *)combined, (size_t)w, hash);
    size_t expected_len = 0;
    char *expected = base64_encode(hash, sizeof(hash), &expected_len);
    if (!expected) return false;
    bool ok = strcmp(expected, accept) == 0;
    cwist_free(expected);
    return ok;
}

/* Read the body of a non-101 handshake answer framed by @p headers (RFC 9112
 * section 6.3), starting at @p r->buf + @p off. On success the body sits at
 * @p r->buf + @p off and its length is stored in @p *body_len. Returns 0, or
 * PROXY_UP_TIMEOUT / PROXY_UP_ERROR. */
static int proxy_ws_read_body(proxy_up_reader *r, size_t off, int status,
                              cwist_http_header_node *headers, size_t *body_len) {
    *body_len = 0;
    if (CWIST_HTTP_STATUS_FORBIDS_BODY(status)) return 0;
    size_t limit = g_proxy_cfg.max_response_bytes;
    size_t max = off > SIZE_MAX - limit ? SIZE_MAX : off + limit;

    const char *te = NULL;
    bool have_clen = false;
    size_t clen = 0;
    for (cwist_http_header_node *h = headers; h; h = h->next) {
        if (strcasecmp(h->key->data, "transfer-encoding") == 0) {
            if (te) return PROXY_UP_ERROR;
            te = h->value->data;
        } else if (strcasecmp(h->key->data, "content-length") == 0) {
            size_t v = 0;
            if (!proxy_parse_clen(h->value->data, &v) || (have_clen && v != clen))
                return PROXY_UP_ERROR;
            have_clen = true;
            clen = v;
        }
    }
    if (te) {
        /* Only "chunked" as the final coding is delimited; anything else
         * runs to the end of the connection (RFC 9112 section 6.3). */
        size_t tl = strlen(te);
        while (tl > 0 && (te[tl - 1] == ' ' || te[tl - 1] == '\t')) tl--;
        bool chunked = tl >= 7 && strncasecmp(te + tl - 7, "chunked", 7) == 0 &&
                       (tl == 7 || te[tl - 8] == ',' || te[tl - 8] == ' ' || te[tl - 8] == '\t');
        if (chunked) {
            /* Decode in place: the output never overtakes the input. */
            size_t in = off, out = off;
            for (;;) {
                const char *nl = r->len > in ? memchr(r->buf + in, '\n', r->len - in) : NULL;
                if (!nl) {
                    long n = proxy_up_read_more(r, max);
                    if (n <= 0) return n == PROXY_UP_TIMEOUT ? PROXY_UP_TIMEOUT : PROXY_UP_ERROR;
                    continue;
                }
                size_t line_end = (size_t)(nl - r->buf) + 1;
                if (nl == r->buf + in || nl[-1] != '\r') return PROXY_UP_ERROR;
                size_t size = 0, i = in, digits = 0;
                for (; i < line_end - 2; i++, digits++) {
                    int d = proxy_hexval(r->buf[i]);
                    if (d < 0) break;
                    if (size > (limit >> 4)) return PROXY_UP_ERROR;
                    size = (size << 4) | (size_t)d;
                }
                if (digits == 0 ||
                    (i < line_end - 2 && r->buf[i] != ';' && r->buf[i] != ' ' && r->buf[i] != '\t'))
                    return PROXY_UP_ERROR;
                if (size == 0) {
                    /* Trailer section: skip to the empty line. */
                    size_t t = line_end;
                    for (;;) {
                        const char *tn = r->len > t ? memchr(r->buf + t, '\n', r->len - t) : NULL;
                        if (!tn) {
                            long n = proxy_up_read_more(r, max);
                            if (n <= 0)
                                return n == PROXY_UP_TIMEOUT ? PROXY_UP_TIMEOUT : PROXY_UP_ERROR;
                            continue;
                        }
                        size_t tl_end = (size_t)(tn - r->buf) + 1;
                        if (tl_end - t == 2 && r->buf[t] == '\r') break;
                        t = tl_end;
                    }
                    *body_len = out - off;
                    return 0;
                }
                if (size > limit - (out - off)) return PROXY_UP_ERROR;
                if (line_end > SIZE_MAX - 2 || size > SIZE_MAX - line_end - 2)
                    return PROXY_UP_ERROR;
                while (r->len < line_end + size + 2) {
                    long n = proxy_up_read_more(r, max);
                    if (n <= 0) return n == PROXY_UP_TIMEOUT ? PROXY_UP_TIMEOUT : PROXY_UP_ERROR;
                }
                if (r->buf[line_end + size] != '\r' || r->buf[line_end + size + 1] != '\n')
                    return PROXY_UP_ERROR;
                memmove(r->buf + out, r->buf + line_end, size);
                out += size;
                in = line_end + size + 2;
            }
        }
    } else if (have_clen) {
        if (clen > limit) return PROXY_UP_ERROR;
        while (r->len - off < clen) {
            long n = proxy_up_read_more(r, max);
            if (n <= 0) return n == PROXY_UP_TIMEOUT ? PROXY_UP_TIMEOUT : PROXY_UP_ERROR;
        }
        *body_len = clen;
        return 0;
    }
    /* Close-delimited. */
    for (;;) {
        long n = proxy_up_read_more(r, max);
        if (n == PROXY_UP_EOF) break;
        if (n < 0) return n == PROXY_UP_TIMEOUT ? PROXY_UP_TIMEOUT : PROXY_UP_ERROR;
    }
    *body_len = r->len - off;
    return 0;
}

enum { PROXY_WS_HS_101, PROXY_WS_HS_RESPONSE, PROXY_WS_HS_FAIL };

/* Read and validate the upstream answer to a replayed WebSocket upgrade.
 * On PROXY_WS_HS_101, @p out_buf/@p out_len hold the validated 101 head plus
 * any trailing upstream bytes, and the caller keeps ownership of @p curl and
 * the tunnel slot. On PROXY_WS_HS_RESPONSE, @p res is populated and @p curl
 * and the tunnel slot are already released. On PROXY_WS_HS_FAIL, @p curl and
 * the tunnel slot are already released and @p *fail_status_out is 502 or 504. */
static int proxy_ws_read_handshake(cwist_http_response *res, unsigned short front_port, CURL *curl,
                                   curl_socket_t up_fd, const char *client_key, char **out_buf,
                                   size_t *out_len, int *fail_status_out) {
    *out_buf = NULL;
    *out_len = 0;
    *fail_status_out = CWIST_HTTP_BAD_GATEWAY;

    proxy_up_reader r = {.curl = curl, .fd = up_fd, .buf = NULL, .len = 0, .cap = 0};
    clock_gettime(CLOCK_MONOTONIC, &r.deadline);
    r.deadline.tv_sec += g_proxy_cfg.timeout_ms / 1000;
    r.deadline.tv_nsec += (long)(g_proxy_cfg.timeout_ms % 1000) * 1000000L;
    if (r.deadline.tv_nsec >= 1000000000L) {
        r.deadline.tv_sec++;
        r.deadline.tv_nsec -= 1000000000L;
    }

    cwist_http_header_node *hdrs = NULL;
    int fail_status = CWIST_HTTP_BAD_GATEWAY;
    size_t head_len = 0;
    size_t interim = 0;
    int status;
    for (;;) {
        while ((head_len = proxy_head_end(r.buf, r.len)) == 0) {
            long n = proxy_up_read_more(&r, PROXY_WS_HEAD_MAX - interim);
            if (n <= 0) {
                if (n == PROXY_UP_TIMEOUT) fail_status = CWIST_HTTP_GATEWAY_TIMEOUT;
                goto fail;
            }
        }
        status = proxy_parse_up_head(r.buf, head_len, &hdrs);
        if (status < 0) goto fail;
        if (status == 101 || status >= 200) break;
        /* Interim 1xx (RFC 9110 section 15.2): drop it, keep reading. */
        cwist_http_header_free_all(hdrs);
        hdrs = NULL;
        interim += head_len;
        memmove(r.buf, r.buf + head_len, r.len - head_len);
        r.len -= head_len;
    }

    if (status == 101) {
        bool valid = proxy_ws_101_valid(hdrs, client_key);
        cwist_http_header_free_all(hdrs);
        hdrs = NULL;
        if (!valid) goto fail;
        *out_buf = r.buf;
        *out_len = r.len;
        return PROXY_WS_HS_101;
    }

    size_t body_len = 0;
    int rc = proxy_ws_read_body(&r, head_len, status, hdrs, &body_len);
    if (rc != 0) {
        if (rc == PROXY_UP_TIMEOUT) fail_status = CWIST_HTTP_GATEWAY_TIMEOUT;
        goto fail;
    }
    proxy_conn_tokens tokens;
    if (!proxy_collect_connection_tokens(hdrs, &tokens)) goto fail;

    curl_easy_cleanup(curl);
    cwist_curl_global_release();
    proxy_tunnel_unreserve();

    if (res) {
        res->keep_alive = false;
        cwist_http_header_free_all(res->headers);
        res->headers = NULL;
        res->status_code = (cwist_http_status_t)status;
        for (cwist_http_header_node *h = hdrs; h; h = h->next) {
            const char *k = h->key->data;
            if (proxy_in_list(k_proxy_hop_by_hop, k) || proxy_in_tokens(&tokens, k)) continue;
            if (strcasecmp(k, "alt-svc") == 0 || strcasecmp(k, "content-length") == 0) continue;
            cwist_http_header_add(&res->headers, k, h->value->data);
        }
        cwist_http_header_add(&res->headers, "Via", "1.1 cwist");
        proxy_apply_alt_svc(res, front_port, false);
        if (body_len > 0) {
            memmove(r.buf, r.buf + head_len, body_len);
            cwist_gc_scope_disown(r.buf);
            cwist_http_response_set_body_ptr_managed(res, r.buf, body_len, proxy_body_free_cb,
                                                     NULL);
            r.buf = NULL;
        }
    }
    cwist_http_header_free_all(hdrs);
    cwist_free(r.buf);
    return PROXY_WS_HS_RESPONSE;

fail:
    cwist_http_header_free_all(hdrs);
    cwist_free(r.buf);
    curl_easy_cleanup(curl);
    cwist_curl_global_release();
    proxy_tunnel_unreserve();
    *fail_status_out = fail_status;
    return PROXY_WS_HS_FAIL;
}

/* Inline fallback for proxy_ws_finish_handshake when cwist_async_defer() is
 * unavailable. Takes over @p curl and the tunnel slot. */
static void proxy_ws_finish_handshake(cwist_http_request *req, cwist_http_response *res, CURL *curl,
                                      curl_socket_t up_fd, const char *client_key) {
    char *up_buf = NULL;
    size_t up_len = 0;
    int fail_status = CWIST_HTTP_BAD_GATEWAY;
    int outcome = proxy_ws_read_handshake(res, (unsigned short)req->app->port, curl, up_fd,
                                          client_key, &up_buf, &up_len, &fail_status);
    if (outcome == PROXY_WS_HS_101) {
        /* Responses to earlier pipelined requests still sit in the C1M
         * coalesce buffer; they go out before the 101. */
        cwist_http_async_conn_t *aconn = (cwist_http_async_conn_t *)req->async_conn;
        bool flushed =
            !(aconn && aconn->olen > 0 &&
              cwist_http_coalesce_flush_blocking(req->client_fd, aconn) != 0);
        bool sent = false;
        if (flushed) {
            if (req->https_conn) {
                sent = cwist_https_write_raw((cwist_https_connection *)req->https_conn, up_buf,
                                             up_len) == 0;
            } else {
                sent = proxy_fd_write_all(req->client_fd, up_buf, up_len);
            }
        }
        cwist_free(up_buf);
        if (!sent) {
            /* Part of the 101 may be on the wire: close, do not answer again. */
            curl_easy_cleanup(curl);
            cwist_curl_global_release();
            proxy_tunnel_fail(req, res, true, 0, NULL);
            return;
        }
        proxy_tunnel_start(req, res, curl, up_fd, true);
        return;
    }
    req->keep_alive = false;
    res->keep_alive = false;
    if (outcome == PROXY_WS_HS_FAIL) {
        proxy_set_text(res, fail_status,
                       fail_status == CWIST_HTTP_GATEWAY_TIMEOUT ? "504 Gateway Timeout"
                                                                 : "502 Bad Gateway");
    }
}

/* Deferred CONNECT / WebSocket passthrough job (#1699). All blocking upstream
 * dialing, handshake reads, and client response writes run on proxy_scheduler()
 * instead of the C1M reactor worker thread. */
enum {
    PROXY_TUNNEL_STATE_PENDING = 0,
    PROXY_TUNNEL_STATE_COMMITTED = 1,
    PROXY_TUNNEL_STATE_LOST = 2,
};

typedef struct proxy_tunnel_job {
    _Atomic size_t refs;
    cwist_async *async;
    bool is_ws;
    _Atomic int claim_state;
    _Atomic bool fd_detached;
    int orig_client_fd;
    int relay_fd;
    unsigned short front_port;
    long upstream_tls_min;
    bool upstream_pq_only;
    char *url;
    char *ws_req;
    size_t ws_req_len;
    char client_key[65];
    char *client_preread;
    size_t client_preread_len;
} proxy_tunnel_job;

static bool proxy_tunnel_job_claim(proxy_tunnel_job *job) {
    int expected = PROXY_TUNNEL_STATE_PENDING;
    return atomic_compare_exchange_strong_explicit(&job->claim_state, &expected,
                                                   PROXY_TUNNEL_STATE_COMMITTED,
                                                   memory_order_acq_rel, memory_order_acquire);
}

static void proxy_tunnel_job_release(proxy_tunnel_job *job) {
    if (!job) return;
    if (atomic_fetch_sub_explicit(&job->refs, 1, memory_order_acq_rel) != 1) return;
    if (job->relay_fd >= 0) close(job->relay_fd);
    cwist_free(job->url);
    cwist_free(job->ws_req);
    cwist_free(job->client_preread);
    cwist_free(job);
}

/* Completion hook installed on the cwist_async handle before submission.
 * Runs inside cwist_async_deliver() strictly before cwist_async_complete()
 * touches a->client_fd. On a successful tunnel handoff (or partial 200/101
 * write), swap orig_client_fd to /dev/null so the HTTP layer's close path
 * neither drains tunnel bytes nor closes the relay's duplicate fd. */
static void proxy_tunnel_detach_hook(cwist_async *a, void *ctx) {
    (void)a;
    proxy_tunnel_job *job = (proxy_tunnel_job *)ctx;
    int expected = PROXY_TUNNEL_STATE_PENDING;
    if (atomic_compare_exchange_strong_explicit(&job->claim_state, &expected,
                                                PROXY_TUNNEL_STATE_LOST, memory_order_acq_rel,
                                                memory_order_acquire)) {
        /* Won the CAS before the worker claimed relay_fd for 101/200 output. */
    } else {
        int dn = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (dn >= 0 && dup2(dn, job->orig_client_fd) >= 0) {
            int fd_flags = fcntl(job->orig_client_fd, F_GETFD);
            if (fd_flags >= 0) (void)fcntl(job->orig_client_fd, F_SETFD, fd_flags | FD_CLOEXEC);
            atomic_store_explicit(&job->fd_detached, true, memory_order_release);
        } else if (job->relay_fd >= 0) {
            /* Prevent cwist_async_complete() from writing error bytes onto the
             * live socket after 200/101 was already sent. */
            (void)shutdown(job->relay_fd, SHUT_RDWR);
        }
        if (dn >= 0) close(dn);
    }
    proxy_tunnel_job_release(job);
}

static void proxy_tunnel_respond_error(cwist_async *a, int status, const char *text) {
    cwist_http_response *res = cwist_http_response_create();
    if (!res) {
        (void)cwist_async_abort(a, (cwist_http_status_t)status);
        return;
    }
    res->keep_alive = false;
    proxy_set_text(res, status, text);
    if (!cwist_async_respond_with(a, res)) cwist_http_response_destroy(res);
}

static void proxy_tunnel_job_finish_committed(proxy_tunnel_job *job, CURL *curl,
                                              curl_socket_t up_fd, bool claimed, bool start_relay) {
    cwist_async *a = job->async;
    bool won = claimed && cwist_async_abort(a, CWIST_HTTP_INTERNAL_ERROR);
    if (start_relay && won && atomic_load_explicit(&job->fd_detached, memory_order_acquire)) {
        if (proxy_tunnel_start_fd(job->relay_fd, job->client_preread, job->client_preread_len, curl,
                                  up_fd, NULL)) {
            /* Relay thread now owns relay_fd, curl, and the tunnel slot. */
            job->relay_fd = -1;
            return;
        }
    }
    curl_easy_cleanup(curl);
    cwist_curl_global_release();
    proxy_tunnel_unreserve();
}

static void proxy_tunnel_job_run(void *arg) {
    proxy_tunnel_job *job = (proxy_tunnel_job *)arg;
    cwist_async *a = job->async;

    /* Ensure app_serve_parsed_request() has flushed any coalesced pipelined
     * responses and released req/res before touching the socket or completing. */
    cwist_async_wait_dispatched(a);
    if (atomic_load_explicit(&job->claim_state, memory_order_acquire) == PROXY_TUNNEL_STATE_LOST) {
        proxy_tunnel_unreserve();
        cwist_async_release(a);
        proxy_tunnel_job_release(job);
        return;
    }

    char *url = job->url;
    job->url = NULL;
    CURL *curl = NULL;
    curl_socket_t up_fd = CURL_SOCKET_BAD;
    if (!proxy_tunnel_dial_url(url, job->upstream_tls_min, job->upstream_pq_only, &curl, &up_fd)) {
        proxy_tunnel_unreserve();
        proxy_tunnel_respond_error(a, CWIST_HTTP_BAD_GATEWAY, "502 Bad Gateway");
        cwist_async_release(a);
        proxy_tunnel_job_release(job);
        return;
    }

    if (job->is_ws) {
        if (!proxy_tunnel_up_send(curl, up_fd, job->ws_req, job->ws_req_len)) {
            curl_easy_cleanup(curl);
            cwist_curl_global_release();
            proxy_tunnel_unreserve();
            proxy_tunnel_respond_error(a, CWIST_HTTP_BAD_GATEWAY, "502 Bad Gateway");
            cwist_async_release(a);
            proxy_tunnel_job_release(job);
            return;
        }
        cwist_http_response *res = cwist_http_response_create();
        char *up_buf = NULL;
        size_t up_len = 0;
        int fail_status = CWIST_HTTP_BAD_GATEWAY;
        int outcome = proxy_ws_read_handshake(res, job->front_port, curl, up_fd, job->client_key,
                                              &up_buf, &up_len, &fail_status);
        if (outcome == PROXY_WS_HS_101) {
            if (res) cwist_http_response_destroy(res);
            bool claimed = proxy_tunnel_job_claim(job);
            bool sent = claimed && proxy_fd_write_all(job->relay_fd, up_buf, up_len);
            cwist_free(up_buf);
            proxy_tunnel_job_finish_committed(job, curl, up_fd, claimed, sent);
        } else if (outcome == PROXY_WS_HS_RESPONSE) {
            if (res) {
                if (!cwist_async_respond_with(a, res)) cwist_http_response_destroy(res);
            } else {
                (void)cwist_async_abort(a, CWIST_HTTP_BAD_GATEWAY);
            }
        } else {
            if (res) cwist_http_response_destroy(res);
            proxy_tunnel_respond_error(a, fail_status,
                                       fail_status == CWIST_HTTP_GATEWAY_TIMEOUT
                                           ? "504 Gateway Timeout"
                                           : "502 Bad Gateway");
        }
        cwist_async_release(a);
        proxy_tunnel_job_release(job);
        return;
    }

    static const char k_established[] = "HTTP/1.1 200 Connection Established\r\n\r\n";
    bool claimed = proxy_tunnel_job_claim(job);
    bool sent =
        claimed && proxy_fd_write_all(job->relay_fd, k_established, sizeof(k_established) - 1);
    proxy_tunnel_job_finish_committed(job, curl, up_fd, claimed, sent);
    cwist_async_release(a);
    proxy_tunnel_job_release(job);
}

/* Try to defer a validated, slot-reserved CONNECT or WebSocket passthrough
 * onto proxy_scheduler(). Returns true when handled (deferred or answered with
 * an error); returns false when cwist_async_defer() is unavailable and the
 * caller should fall back inline with @p url, @p ws_req, and the reserved slot. */
static bool proxy_tunnel_try_defer(cwist_http_request *req, cwist_http_response *res, bool is_ws,
                                   char *url, const char *ws_req, size_t ws_req_len,
                                   const char *client_key) {
    /* Classic HTTP/1.1 pool connections (req->async_conn == NULL) keep any
     * pipelined bytes past the request headers in app.c's carry buffer, which
     * cwist_async_complete() discards on abort. TLS fronts (req->https_conn)
     * hand off their SSL* state directly to the relay thread. Fall back inline
     * for both cases instead of raw-fd dup2 defer. */
    if (!req->async_conn || req->https_conn) return false;

    cwist_scheduler_t *sched = proxy_scheduler();
    if (!sched) {
        cwist_free(url);
        proxy_tunnel_unreserve();
        proxy_set_text(res, CWIST_HTTP_SERVICE_UNAVAILABLE, "503 Service Unavailable");
        return true;
    }

    proxy_tunnel_job *job = (proxy_tunnel_job *)cwist_alloc(sizeof(*job));
    if (!job) {
        cwist_free(url);
        proxy_tunnel_unreserve();
        proxy_set_text(res, CWIST_HTTP_SERVICE_UNAVAILABLE, "503 Service Unavailable");
        return true;
    }
    memset(job, 0, sizeof(*job));
    job->orig_client_fd = req->client_fd;
    job->relay_fd = -1;
    job->is_ws = is_ws;
    job->front_port = (unsigned short)req->app->port;

    proxy_job tls_probe;
    memset(&tls_probe, 0, sizeof(tls_probe));
    tls_probe.url = url;
    proxy_set_upstream_tls(req, &tls_probe);
    job->upstream_tls_min = tls_probe.upstream_tls_min;
    job->upstream_pq_only = tls_probe.upstream_pq_only;

    if (is_ws) {
        job->ws_req = (char *)cwist_alloc(ws_req_len + 1);
        if (!job->ws_req) {
            cwist_free(job);
            cwist_free(url);
            proxy_tunnel_unreserve();
            proxy_set_text(res, CWIST_HTTP_SERVICE_UNAVAILABLE, "503 Service Unavailable");
            return true;
        }
        memcpy(job->ws_req, ws_req, ws_req_len);
        job->ws_req[ws_req_len] = '\0';
        job->ws_req_len = ws_req_len;
        snprintf(job->client_key, sizeof(job->client_key), "%s", client_key);
    }

    cwist_http_async_conn_t *aconn = (cwist_http_async_conn_t *)req->async_conn;
    size_t preread_len = (aconn && aconn->rbuf && aconn->len > 0) ? aconn->len : 0;
    if (preread_len > 0) {
        job->client_preread = (char *)cwist_alloc(preread_len);
        if (!job->client_preread) {
            cwist_free(job->ws_req);
            cwist_free(job);
            cwist_free(url);
            proxy_tunnel_unreserve();
            proxy_set_text(res, CWIST_HTTP_SERVICE_UNAVAILABLE, "503 Service Unavailable");
            return true;
        }
        memcpy(job->client_preread, aconn->rbuf, preread_len);
        job->client_preread_len = preread_len;
    }

    job->relay_fd = fcntl(req->client_fd, F_DUPFD_CLOEXEC, 0);
    if (job->relay_fd < 0) {
        cwist_free(job->client_preread);
        cwist_free(job->ws_req);
        cwist_free(job);
        cwist_free(url);
        proxy_tunnel_unreserve();
        proxy_set_text(res, CWIST_HTTP_SERVICE_UNAVAILABLE, "503 Service Unavailable");
        return true;
    }

    req->keep_alive = false;
    res->keep_alive = false;
    cwist_async *a = cwist_async_defer(req, res);
    if (!a) {
        close(job->relay_fd);
        cwist_free(job->client_preread);
        cwist_free(job->ws_req);
        cwist_free(job);
        return false;
    }

    job->url = url;
    job->async = cwist_async_retain(a);
    atomic_init(&job->claim_state, PROXY_TUNNEL_STATE_PENDING);
    atomic_init(&job->refs, 2);
    if (!cwist_async_add_completion_hook(a, proxy_tunnel_detach_hook, job)) {
        proxy_tunnel_unreserve();
        cwist_async_release(a);
        close(job->relay_fd);
        cwist_free(job->url);
        cwist_free(job->ws_req);
        cwist_free(job->client_preread);
        cwist_free(job);
        (void)cwist_async_abort(a, CWIST_HTTP_SERVICE_UNAVAILABLE);
        return true;
    }
    if (aconn && aconn->rbuf && preread_len > 0) {
        aconn->len = 0;
        aconn->rbuf[0] = '\0';
    }
    cwist_gc_scope_disown(job->url);
    cwist_gc_scope_disown(job->ws_req);
    cwist_gc_scope_disown(job->client_preread);
    cwist_gc_scope_disown(job);
    if (!cwist_scheduler_submit(sched, proxy_tunnel_job_run, job)) {
        proxy_tunnel_unreserve();
        cwist_async_release(a);
        proxy_tunnel_job_release(job);
        (void)cwist_async_abort(a, CWIST_HTTP_SERVICE_UNAVAILABLE);
    }
    return true;
}

/* Attempt a WebSocket passthrough for @p req. Defers upstream dialing and
 * handshake completion onto proxy_scheduler() via cwist_async_defer(), falling
 * back inline only when no async completion path is available. */
static void proxy_ws_passthrough(cwist_http_request *req, cwist_http_response *res) {
    const char *path = proxy_req_path(req);
    const char *query = (req->query && req->query->data) ? req->query->data : NULL;
    if (!cwist_proxy_path_is_safe(path) || !cwist_proxy_query_is_safe(query)) {
        proxy_set_text(res, CWIST_HTTP_BAD_REQUEST, "400 Bad Request");
        return;
    }
    bool host_ok = false;
    const char *host = proxy_single_host_header(req->headers, &host_ok);
    if (!host_ok) {
        proxy_set_text(res, CWIST_HTTP_BAD_REQUEST, "400 Bad Request");
        return;
    }
    char hk[256];
    unsigned short hport = 0;
    if (!proxy_host_key(host, req->app->use_ssl, hk, sizeof(hk), &hport)) {
        proxy_set_text(res, CWIST_HTTP_BAD_REQUEST, "400 Bad Request");
        return;
    }
    /* RFC 6455 section 4.1: the upstream's 101 is checked against this key,
     * so an upgrade without one (or with duplicates) cannot be passed through. */
    const char *client_key = NULL;
    for (cwist_http_header_node *h = req->headers; h; h = h->next) {
        if (!h->key || !h->key->data || strcasecmp(h->key->data, "sec-websocket-key") != 0)
            continue;
        if (client_key) {
            proxy_set_text(res, CWIST_HTTP_BAD_REQUEST, "400 Bad Request");
            return;
        }
        client_key = (h->value && h->value->data) ? h->value->data : NULL;
        if (!client_key || !client_key[0] || strlen(client_key) > 64) {
            proxy_set_text(res, CWIST_HTTP_BAD_REQUEST, "400 Bad Request");
            return;
        }
    }
    if (!client_key) {
        proxy_set_text(res, CWIST_HTTP_BAD_REQUEST, "400 Bad Request");
        return;
    }

    int miss = CWIST_HTTP_NOT_FOUND;
    char *url = cwist_proxy_resolve_url((unsigned short)req->app->port, host, path, query, &miss);
    if (!url) {
        char msg[48];
        snprintf(msg, sizeof(msg), "%d %s", miss, cwist_http_status_reason(miss));
        proxy_set_text(res, miss, msg);
        return;
    }

    const char *authority_begin, *target;
    size_t authority_len;
    if (!proxy_url_split(url, &authority_begin, &authority_len, &target)) {
        cwist_free(url);
        proxy_set_text(res, CWIST_HTTP_BAD_GATEWAY, "502 Bad Gateway");
        return;
    }

    char xff[INET6_ADDRSTRLEN];
    int peer_fd =
        req->https_conn ? ((cwist_https_connection *)req->https_conn)->fd : req->client_fd;
    if (!proxy_peer_ip(peer_fd, xff, sizeof(xff))) xff[0] = '\0';

    char reqbuf[16384];
    size_t reqlen = proxy_ws_build_request(req, target, authority_begin, authority_len, host, xff,
                                           req->app->use_ssl, reqbuf, sizeof(reqbuf));
    if (reqlen == 0) {
        cwist_free(url);
        proxy_set_text(res, CWIST_HTTP_BAD_REQUEST, "400 Bad Request");
        return;
    }

    if (!proxy_tunnel_reserve()) {
        cwist_free(url);
        proxy_set_text(res, CWIST_HTTP_SERVICE_UNAVAILABLE, "503 Service Unavailable");
        return;
    }
    if (proxy_tunnel_try_defer(req, res, true, url, reqbuf, reqlen, client_key)) return;

    CURL *curl = NULL;
    curl_socket_t up_fd = CURL_SOCKET_BAD;
    if (!proxy_tunnel_dial(req, url, &curl, &up_fd)) {
        proxy_tunnel_fail(req, res, false, CWIST_HTTP_BAD_GATEWAY, "502 Bad Gateway");
        return;
    }
    if (!proxy_tunnel_up_send(curl, up_fd, reqbuf, reqlen)) {
        curl_easy_cleanup(curl);
        cwist_curl_global_release();
        proxy_tunnel_fail(req, res, false, CWIST_HTTP_BAD_GATEWAY, "502 Bad Gateway");
        return;
    }
    proxy_ws_finish_handshake(req, res, curl, up_fd, client_key);
}

/* Attempt a CONNECT tunnel passthrough for @p req. The upstream is resolved
 * strictly from the registered rule table (never from the client's target),
 * and only a rule that covers the whole upstream host may be tunnelled.
 * Defers upstream dialing and the 200 response write onto proxy_scheduler()
 * via cwist_async_defer(), falling back inline only when defer is unavailable. */
static void proxy_connect_passthrough(cwist_http_request *req, cwist_http_response *res) {
    const char *host = cwist_http_header_get(req->headers, "host");
    if (!host || !cwist_proxy_header_value_ok(host)) {
        proxy_set_text(res, CWIST_HTTP_BAD_REQUEST, "400 Bad Request");
        return;
    }
    char hk[256];
    unsigned short hport = 0;
    if (!proxy_host_key(host, req->app->use_ssl, hk, sizeof(hk), &hport) || hk[0] == '\0') {
        proxy_set_text(res, CWIST_HTTP_BAD_REQUEST, "400 Bad Request");
        return;
    }

    /* RFC 9110 section 9.3.6: the target is authority-form "host:port" only.
     * Origin-form ("/x"), absolute-form and "*" are rejected, and the
     * authority has to match Host. */
    const char *target = (req->path && req->path->data) ? req->path->data : "";
    const char *query =
        (req->query && req->query->data && req->query->size > 0) ? req->query->data : NULL;
    size_t tlen = strlen(target);
    if (tlen == 0 || target[0] == '/' || target[tlen - 1] == '/' || query != NULL ||
        strstr(target, "://")) {
        proxy_set_text(res, CWIST_HTTP_BAD_REQUEST, "400 Bad Request");
        return;
    }
    char *ahost = NULL;
    unsigned short aport = 0;
    size_t alen = 0;
    const char *abegin = NULL;
    if (!proxy_parse_authority(target, false, NULL, &ahost, &aport, &alen, &abegin)) {
        proxy_set_text(res, CWIST_HTTP_BAD_REQUEST, "400 Bad Request");
        return;
    }
    bool has_port = false;
    if (abegin[0] == '[') {
        const char *close = memchr(abegin, ']', alen);
        has_port = close && (size_t)(close - abegin) + 1 < alen && close[1] == ':';
    } else {
        has_port = memchr(abegin, ':', alen) != NULL;
    }
    bool match = has_port && strcmp(ahost, hk) == 0 && aport == hport;
    cwist_free(ahost);
    if (!match) {
        proxy_set_text(res, CWIST_HTTP_BAD_REQUEST, "400 Bad Request");
        return;
    }

    int miss = CWIST_HTTP_FORBIDDEN;
    char *url = proxy_resolve_connect_url((unsigned short)req->app->port, host, &miss);
    if (!url) {
        char msg[48];
        snprintf(msg, sizeof(msg), "%d %s", miss, cwist_http_status_reason(miss));
        proxy_set_text(res, miss, msg);
        return;
    }

    /* #1582: take the tunnel slot before dialing and before the 200. */
    if (!proxy_tunnel_reserve()) {
        cwist_free(url);
        proxy_set_text(res, CWIST_HTTP_SERVICE_UNAVAILABLE, "503 Service Unavailable");
        return;
    }
    if (proxy_tunnel_try_defer(req, res, false, url, NULL, 0, NULL)) return;

    CURL *curl = NULL;
    curl_socket_t up_fd = CURL_SOCKET_BAD;
    if (!proxy_tunnel_dial(req, url, &curl, &up_fd)) {
        proxy_tunnel_fail(req, res, false, CWIST_HTTP_BAD_GATEWAY, "502 Bad Gateway");
        return;
    }

    /* Responses to earlier pipelined requests still sit in the C1M
     * coalesce buffer; they go out before the 200 written directly below. */
    cwist_http_async_conn_t *aconn = (cwist_http_async_conn_t *)req->async_conn;
    if (aconn && aconn->olen > 0 &&
        cwist_http_coalesce_flush_blocking(req->client_fd, aconn) != 0) {
        curl_easy_cleanup(curl);
        cwist_curl_global_release();
        proxy_tunnel_fail(req, res, true, 0, NULL);
        return;
    }

    static const char k_established[] = "HTTP/1.1 200 Connection Established\r\n\r\n";
    bool established_ok = false;
    if (req->https_conn) {
        established_ok =
            cwist_https_write_raw((cwist_https_connection *)req->https_conn, k_established,
                                  sizeof(k_established) - 1) == 0;
    } else {
        established_ok =
            proxy_fd_write_all(req->client_fd, k_established, sizeof(k_established) - 1);
    }
    if (!established_ok) {
        /* Part of the 200 may be on the wire: close, do not answer again. */
        curl_easy_cleanup(curl);
        cwist_curl_global_release();
        proxy_tunnel_fail(req, res, true, 0, NULL);
        return;
    }

    proxy_tunnel_start(req, res, curl, up_fd, true);
}

static bool proxy_handle_options_max_forwards(cwist_http_request *req, cwist_http_response *res) {
    if (req->method != CWIST_HTTP_OPTIONS) return false;
    cwist_http_header_node *field = NULL;
    for (cwist_http_header_node *h = req->headers; h; h = h->next) {
        if (!h->key || !h->key->data || strcasecmp(h->key->data, "max-forwards") != 0) continue;
        if (field) {
            proxy_set_text(res, CWIST_HTTP_BAD_REQUEST, "400 Bad Request");
            return true;
        }
        field = h;
    }
    if (!field) return false;

    const char *value = field->value && field->value->data ? field->value->data : "";
    size_t parsed = 0;
    for (size_t i = 0; value[i]; i++) {
        unsigned char c = (unsigned char)value[i];
        if (c < '0' || c > '9' || parsed > (SIZE_MAX - 9) / 10) {
            proxy_set_text(res, CWIST_HTTP_BAD_REQUEST, "400 Bad Request");
            return true;
        }
        parsed = parsed * 10 + (size_t)(c - '0');
    }
    if (!value[0]) {
        proxy_set_text(res, CWIST_HTTP_BAD_REQUEST, "400 Bad Request");
        return true;
    }
    if (parsed == 0) {
        proxy_set_text(res, CWIST_HTTP_OK, "");
        cwist_http_header_add(&res->headers, "Allow",
                              "GET, HEAD, POST, PUT, DELETE, PATCH, OPTIONS");
        return true;
    }
    char decremented[32];
    snprintf(decremented, sizeof(decremented), "%zu", parsed - 1);
    cwist_sstring_assign(field->value, decremented);
    return false;
}

static void proxy_handler(cwist_http_request *req, cwist_http_response *res) {
    if (req->method == CWIST_HTTP_CONNECT) {
        if (proxy_front_is_h1_tunnelable(req)) {
            proxy_connect_passthrough(req, res);
        } else {
            proxy_set_text(res, CWIST_HTTP_NOT_IMPLEMENTED, "501 Not Implemented");
        }
        if (!req->ws_async_handoff) {
            req->keep_alive = false;
            res->keep_alive = false;
        }
        return;
    }
    if (proxy_req_is_ws_upgrade(req)) {
        if (proxy_front_is_h1_tunnelable(req)) {
            proxy_ws_passthrough(req, res);
        } else {
            /* HTTP/2 or HTTP/3 front: multiplexed stream cannot be relayed as a raw socket. */
            proxy_set_text(res, CWIST_HTTP_NOT_IMPLEMENTED, "501 Not Implemented");
        }
        return;
    }
    proxy_job *job = (proxy_job *)cwist_alloc(sizeof(*job));
    if (!job) {
        proxy_set_text(res, CWIST_HTTP_INTERNAL_ERROR, "500 Internal Server Error");
        return;
    }
    memset(job, 0, sizeof(*job));
    job->front_h3 = req->version && req->version->data && strcmp(req->version->data, "HTTP/3") == 0;
    int status = proxy_build_job(req, res, job);
    if (status < 0) {
        proxy_job_free(job);
        return;
    }
    if (status != 0) {
        proxy_job_free(job);
        char msg[48];
        snprintf(msg, sizeof(msg), "%d %s", status, cwist_http_status_reason(status));
        proxy_set_text(res, status, msg);
        return;
    }

    cwist_scheduler_t *sched = proxy_scheduler();
    if (!sched) {
        proxy_job_free(job);
        proxy_set_text(res, CWIST_HTTP_SERVICE_UNAVAILABLE, "503 Service Unavailable");
        return;
    }
    /* Every front protocol defers, HTTP/3 included (engine completion queue). */
    cwist_async *a = cwist_async_defer(req, res);
    if (!a) {
        /* No completion path for this exchange (allocation failure, or an
         * HTTP/3 loop without a queue): forward inline rather than fail. */
        proxy_execute(job, res);
        proxy_job_free(job);
        return;
    }
    job->async = cwist_async_retain(a);
    /* The job is released on a scheduler thread; keep this thread's full-GC
     * sweep away from it, and from the owned buffers it frees with it. */
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(job->url);
        if (job->req_path) cwist_gc_scope_disown(job->req_path);
        if (job->req_query) cwist_gc_scope_disown(job->req_query);
        if (job->body) cwist_gc_scope_disown(job->body);
        cwist_gc_scope_disown(job);
    }
    if (!cwist_scheduler_submit(sched, proxy_job_run, job)) {
        cwist_async_release(a);
        proxy_job_free(job);
        cwist_async_abort(a, CWIST_HTTP_SERVICE_UNAVAILABLE);
    }
}

/* --- Listener setup -------------------------------------------------------------------- */

static cwist_app *proxy_build_front_app(bool tls) {
    cwist_app *app = cwist_app_create();
    if (!app) return NULL;
    /* Before the TLS contexts exist, so both the TCP and the QUIC context
     * get hybrid post-quantum groups and TLS 1.3. */
    if (g_proxy_cfg.tls_auto_promote) cwist_app_use_pqc_layer(app, true);
    if (tls) {
        cwist_error_t e = cwist_app_use_https(app, g_proxy_cfg.cert_path, g_proxy_cfg.key_path);
        if (!cwist_error_is_ok(&e)) {
            fprintf(stderr, "cwist_proxy: TLS setup failed for %s\n", g_proxy_cfg.cert_path);
            cwist_app_destroy(app);
            return NULL;
        }
    }
    if (g_proxy_cfg.h2_enabled) {
        cwist_error_t e = tls ? cwist_app_use_https2(app, true) : cwist_app_use_http2(app, true);
        if (!cwist_error_is_ok(&e)) {
            fprintf(stderr, "cwist_proxy: HTTP/2 is not available in this build\n");
            cwist_app_destroy(app);
            return NULL;
        }
    }
    if (g_proxy_cfg.h3_enabled) {
        cwist_error_t e = tls ? cwist_app_use_https3(app, true) : cwist_app_use_http3(app, true);
        if (!cwist_error_is_ok(&e)) {
            fprintf(stderr, "cwist_proxy: HTTP/3 is not available in this build\n");
            cwist_app_destroy(app);
            return NULL;
        }
    }
    return app;
}

static void proxy_snapshot_config(void) {
    g_proxy_cfg = cwist_proxy;
    if (g_proxy_cfg.connect_timeout_ms <= 0)
        g_proxy_cfg.connect_timeout_ms = PROXY_DEFAULT_CONNECT_TIMEOUT_MS;
    if (g_proxy_cfg.timeout_ms <= 0) g_proxy_cfg.timeout_ms = PROXY_DEFAULT_TIMEOUT_MS;
    if (g_proxy_cfg.max_response_bytes == 0)
        g_proxy_cfg.max_response_bytes = PROXY_DEFAULT_MAX_RESPONSE;
    if (g_proxy_cfg.workers == 0) g_proxy_cfg.workers = PROXY_DEFAULT_WORKERS;
    if (g_proxy_cfg.health_cooldown_ms <= 0)
        g_proxy_cfg.health_cooldown_ms = PROXY_DEFAULT_HEALTH_COOLDOWN_MS;
    if (g_proxy_cfg.health_fail_threshold == 0)
        g_proxy_cfg.health_fail_threshold = PROXY_DEFAULT_HEALTH_FAIL_THRESHOLD;
    if (g_proxy_cfg.health_check_interval_ms <= 0)
        g_proxy_cfg.health_check_interval_ms = PROXY_DEFAULT_HEALTH_CHECK_INTERVAL_MS;
    if (!g_proxy_cfg.cert_path || !g_proxy_cfg.key_path) {
        g_proxy_cfg.cert_path = NULL;
        g_proxy_cfg.key_path = NULL;
    }
}

/* --- Active upstream health checker ----------------------------------------- */

/* g_proxy_health_{mu,cv,tid,running,stop_req,pid} are declared above alongside
 * the atfork handlers so forked children never inherit locked mutexes or join
 * the parent's thread ID. */

static size_t proxy_health_discard_cb(void *data, size_t size, size_t nmemb, void *userp) {
    (void)data;
    (void)userp;
    return size * nmemb;
}

static void *proxy_health_thread(void *arg) {
    (void)arg;
    const char *hpath = g_proxy_cfg.health_check_path;
    if (!hpath || !hpath[0]) return NULL;
    CURL *curl = curl_easy_init();
    if (!curl) return NULL;
    int probe_timeout = g_proxy_cfg.connect_timeout_ms < 2000 ? g_proxy_cfg.connect_timeout_ms : 2000;
    if (probe_timeout <= 0) probe_timeout = 1000;

    for (;;) {
        for (size_t i = 0; i < g_proxy_rule_count; i++) {
            proxy_rule *r = &g_proxy_rules[i];
            for (size_t j = 0; j < r->upstream_count; j++) {
                pthread_mutex_lock(&g_proxy_health_mu);
                bool stop = g_proxy_health_stop_req;
                pthread_mutex_unlock(&g_proxy_health_mu);
                if (stop) goto out;

                proxy_upstream *u = &r->upstreams[j];
                if (!u->target_base) continue;
                size_t ulen = strlen(u->target_base) + strlen(hpath) + 1;
                char *url = (char *)cwist_alloc(ulen);
                if (!url) continue;
                snprintf(url, ulen, "%s%s", u->target_base, hpath);

                curl_easy_reset(curl);
                curl_easy_setopt(curl, CURLOPT_URL, url);
#if LIBCURL_VERSION_NUM >= 0x075500 /* CURLOPT_PROTOCOLS_STR is an enum, not a macro */
                curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
                curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
                curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, proxy_upstream_http_version_for(url));
                curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
                curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
                curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, (long)probe_timeout);
                curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, (long)probe_timeout);
                curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, proxy_health_discard_cb);
                long upstream_tls_min = CURL_SSLVERSION_DEFAULT;
                bool upstream_pq_only = false;
                proxy_compute_upstream_tls_for_url(url, 0, false, &upstream_tls_min,
                                                   &upstream_pq_only);
                if (upstream_tls_min != CURL_SSLVERSION_DEFAULT) {
                    curl_easy_setopt(curl, CURLOPT_SSLVERSION, upstream_tls_min);
                }
                if (upstream_pq_only) {
                    curl_easy_setopt(curl, CURLOPT_SSL_EC_CURVES, PROXY_PQ_GROUPS);
                }
                if (g_proxy_cfg.upstream_ca_path) {
                    curl_easy_setopt(curl, CURLOPT_CAINFO, g_proxy_cfg.upstream_ca_path);
                }
                CURLcode cc = curl_easy_perform(curl);
                long code = 0;
                if (cc == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
                cwist_free(url);

                proxy_upstream_health *h = proxy_upstream_health_ptr(u);
                if (cc == CURLE_OK && code >= 200 && code < 400) {
                    atomic_store_explicit(&h->active_unhealthy, false, memory_order_release);
                    proxy_upstream_record_success(u);
                } else {
                    atomic_store_explicit(&h->active_unhealthy, true, memory_order_release);
                }
            }
        }

        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        long long add_ns = (long long)g_proxy_cfg.health_check_interval_ms * 1000000LL;
        ts.tv_sec += (time_t)(add_ns / 1000000000LL);
        ts.tv_nsec += (long)(add_ns % 1000000000LL);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_mutex_lock(&g_proxy_health_mu);
        while (!g_proxy_health_stop_req) {
            int rc = pthread_cond_timedwait(&g_proxy_health_cv, &g_proxy_health_mu, &ts);
            if (rc == ETIMEDOUT) break;
        }
        bool stop = g_proxy_health_stop_req;
        pthread_mutex_unlock(&g_proxy_health_mu);
        if (stop) break;
    }
out:
    curl_easy_cleanup(curl);
    return NULL;
}

static void proxy_health_start(void) {
    if (!g_proxy_cfg.health_check_path || g_proxy_cfg.health_check_path[0] != '/') return;
    if (!cwist_proxy_path_is_safe(g_proxy_cfg.health_check_path)) return;
    pthread_once(&g_proxy_sched_atfork_once, proxy_sched_atfork_register);
    pthread_mutex_lock(&g_proxy_health_mu);
    if (!g_proxy_health_running) {
        g_proxy_health_stop_req = false;
        if (pthread_create(&g_proxy_health_tid, NULL, proxy_health_thread, NULL) == 0) {
            g_proxy_health_running = true;
            g_proxy_health_pid = getpid();
        }
    }
    pthread_mutex_unlock(&g_proxy_health_mu);
}

static void proxy_health_stop(void) {
    pthread_mutex_lock(&g_proxy_health_mu);
    if (!g_proxy_health_running || g_proxy_health_pid != getpid()) {
        g_proxy_health_running = false;
        g_proxy_health_stop_req = false;
        g_proxy_health_pid = 0;
        pthread_mutex_unlock(&g_proxy_health_mu);
        return;
    }
    g_proxy_health_stop_req = true;
    pthread_cond_broadcast(&g_proxy_health_cv);
    pthread_mutex_unlock(&g_proxy_health_mu);
    pthread_join(g_proxy_health_tid, NULL);
    pthread_mutex_lock(&g_proxy_health_mu);
    g_proxy_health_running = false;
    g_proxy_health_stop_req = false;
    g_proxy_health_pid = 0;
    pthread_mutex_unlock(&g_proxy_health_mu);
}

static void proxy_clear_started(void) {
    pthread_mutex_lock(&g_proxy_rules_mu);
    g_proxy_started = false;
    pthread_mutex_unlock(&g_proxy_rules_mu);
}

int cwist_proxy_listen(void) {
    unsigned short ports[CWIST_MULTIPORT_MAX_PORTS];
    size_t port_count = 0;
    size_t transport_rule_count = cwist_proxy_transport_count();

    pthread_mutex_lock(&g_proxy_rules_mu);
    if (g_proxy_started || (g_proxy_rule_count == 0 && transport_rule_count == 0)) {
        pthread_mutex_unlock(&g_proxy_rules_mu);
        return -1;
    }
    for (size_t i = 0; i < g_proxy_rule_count; i++) {
        bool seen = false;
        for (size_t j = 0; j < port_count; j++) {
            if (ports[j] == g_proxy_rules[i].port) seen = true;
        }
        if (seen) continue;
        if (port_count == CWIST_MULTIPORT_MAX_PORTS) {
            pthread_mutex_unlock(&g_proxy_rules_mu);
            fprintf(stderr, "cwist_proxy: more than %d origin ports\n", CWIST_MULTIPORT_MAX_PORTS);
            return -1;
        }
        ports[port_count++] = g_proxy_rules[i].port;
    }
    /* The origin schemes decide TLS. Multiport sub-apps inherit the root's
     * TLS setup, so every named origin must share one scheme; port forwards
     * are scheme-agnostic and follow it (or the presence of a certificate). */
    bool has_http = false, has_https = false;
    for (size_t i = 0; i < g_proxy_rule_count; i++) {
        if (g_proxy_rules[i].any_host) continue;
        if (g_proxy_rules[i].tls) {
            has_https = true;
        } else {
            has_http = true;
        }
    }
    g_proxy_started = true;
    pthread_mutex_unlock(&g_proxy_rules_mu);

    proxy_snapshot_config();
    bool have_cert = g_proxy_cfg.cert_path != NULL;
    if (has_http && has_https) {
        fprintf(stderr,
                "cwist_proxy: http:// and https:// origins cannot be served together yet\n");
        proxy_clear_started();
        return -1;
    }
    if (has_https && !have_cert) {
        fprintf(stderr, "cwist_proxy: https:// origins need cwist_proxy.cert_path/key_path\n");
        proxy_clear_started();
        return -1;
    }
    if (has_http && have_cert) {
        fprintf(stderr, "cwist_proxy: certificate configured but every origin is http://\n");
        proxy_clear_started();
        return -1;
    }
    bool tls = has_https || (!has_http && have_cert);
    if (cwist_proxy_transport_start() != 0) {
        proxy_clear_started();
        return -1;
    }
    if (port_count == 0) {
        cwist_shutdown_install_handlers();
        while (atomic_load(&g_cwist_running)) usleep(100000);
        cwist_proxy_transport_stop();
        cwist_shutdown_restore_handlers();
        proxy_clear_started();
        return 0;
    }

    cwist_app *root = proxy_build_front_app(tls);
    if (!root) {
        cwist_proxy_transport_stop();
        proxy_clear_started();
        return -1;
    }
    root->port = ports[0];
    g_proxy_front_apps[0] = root;
    g_proxy_front_app_count = 1;
    for (size_t i = 1; i < port_count; i++) {
        cwist_app *sub = cwist_multiport_get_app(&root, ports[i]);
        if (!sub) {
            cwist_app_destroy(root);
            cwist_proxy_transport_stop();
            g_proxy_front_app_count = 0;
            proxy_clear_started();
            return -1;
        }
        g_proxy_front_apps[g_proxy_front_app_count++] = sub;
    }

    cwist_curl_global_acquire();
    cwist_app_internal_set_fallback(proxy_fallback_match, proxy_handler);
    /* Allocate shared health table before proxy_health_start() and fork() so
     * active probes and passive circuit breakers are shared across workers even
     * when health_check_path is NULL. */
    (void)proxy_health_table_init();
    proxy_health_start();

    int rc;
    if (port_count == 1) {
        rc = cwist_app_listen(root, ports[0]);
    } else {
        cwist_multiport_t extra = cwist_create_multiport_from_array(ports + 1, port_count - 1);
        rc = cwist_app_multiport(&root, ports[0], extra);
    }

    proxy_health_stop();
    cwist_proxy_transport_stop();
    cwist_app_internal_set_fallback(NULL, NULL);
    proxy_scheduler_shutdown();
    proxy_health_table_fini();
    g_proxy_front_app_count = 0;
    proxy_clear_started();
    cwist_app_destroy(root); /* also releases detached multiport sub-apps */
    cwist_curl_global_release();
    return rc;
}

void cwist_proxy_reset(void) {
    proxy_scheduler_shutdown();
    pthread_mutex_lock(&g_proxy_rules_mu);
    proxy_health_table_fini_locked();
    for (size_t i = 0; i < g_proxy_rule_count; i++) proxy_rule_free(&g_proxy_rules[i]);
    cwist_free(g_proxy_rules);
    g_proxy_rules = NULL;
    g_proxy_rule_count = 0;
    g_proxy_started = false;
    pthread_mutex_unlock(&g_proxy_rules_mu);
    cwist_proxy_transport_reset();
    cwist_proxy_config defaults = PROXY_DEFAULTS;
    cwist_proxy = defaults;
    g_proxy_cfg = defaults;
}
