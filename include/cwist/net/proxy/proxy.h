/**
 * @file proxy.h
 * @brief Reverse proxy: forward HTTP/1.1, HTTP/2 and HTTP/3 requests to
 *        HTTP/1.1 and HTTP/2 upstreams with weighted load balancing and
 *        health checks.
 *
 * Rules are registered process-wide, then cwist_proxy_listen() builds one
 * front application per origin port and serves them:
 *
 * @code
 * cwist_proxy.h2_enabled = true;
 * cwist_proxy.h3_enabled = true;
 * cwist_proxy.http_auto_promote = true;
 * cwist_proxy_route("http://api.example.com:8080", "/api", "http://127.0.0.1:3000", "/v1");
 * cwist_proxy_port_forward(8081, 4000);
 * return cwist_proxy_listen();
 * @endcode
 *
 * Security defaults (not configurable in this version):
 *  - The upstream comes only from a registered rule, never from the request.
 *  - Requests are parsed and re-serialized; raw bytes are never forwarded.
 *    Header names must be tokens and values must not contain CR, LF or NUL,
 *    whichever protocol they arrived on.
 *  - Hop-by-hop headers, and every header the Connection header names, are
 *    dropped in both directions.
 *  - X-Forwarded-For/-Host/-Proto, X-Real-IP and Forwarded sent by the client
 *    are discarded; the proxy writes its own X-Forwarded-* values.
 *  - Paths with dot segments, encoded slashes or backslashes, malformed
 *    percent escapes or control bytes are rejected with 400.
 *  - Upstream redirects are returned to the client, never followed, and
 *    upstream TLS certificates are verified.
 *
 * Every front protocol (HTTP/1.1, h2, HTTP/3) is forwarded off the serving
 * thread through cwist_async_defer(); the QUIC engine keeps serving other
 * streams while an upstream answers.
 *
 * On HTTP/1.1 fronts (cleartext and TLS), response headers and body chunks
 * stream to the client as they arrive from the upstream (bounded by
 * cwist_proxy_config::max_response_bytes); HTTP/2 and HTTP/3 fronts assemble
 * the response on the worker before handing it to the connection thread.
 * WebSocket upgrades and CONNECT tunnels pass through as raw byte relays on
 * HTTP/1.1 fronts (cleartext and TLS) and return 501 on HTTP/2 and HTTP/3 fronts.
 * A CONNECT target must be authority-form "host:port" matching Host
 * (RFC 9110 section 9.3.6), and a tunnel is opened only when the matching
 * rule covers the whole upstream: origin route "/" mapped to target route
 * "/". A rule limited to a path prefix answers 403 without dialing.
 * A WebSocket relay starts only after the upstream answered 101 with a
 * Sec-WebSocket-Accept matching the client's key (RFC 6455 section 4.1);
 * any other answer reaches the client as a normal response and the
 * connection is closed.
 * Raw TCP and UDP rules provide transport-level forwarding for protocols such
 * as Redis, NATS, Memcached, DNS, NTP and Syslog.
 */

#ifndef CWIST_NET_PROXY_PROXY_H
#define CWIST_NET_PROXY_PROXY_H

#include <cwist/sys/err/cwist_err.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Upstream HTTP protocol negotiation policy.
 */
typedef enum cwist_proxy_upstream_http {
    /** Negotiate HTTP/2 via ALPN for https:// upstreams (falling back to
     *  HTTP/1.1 when unsupported); use HTTP/1.1 for http:// upstreams. */
    CWIST_PROXY_UPSTREAM_HTTP_AUTO = 0,
    /** Force HTTP/1.1 for all upstreams. */
    CWIST_PROXY_UPSTREAM_HTTP1_1 = 1,
    /** Use HTTP/2 prior knowledge (h2c on http://, h2 on https://). */
    CWIST_PROXY_UPSTREAM_HTTP2_PRIOR = 2,
} cwist_proxy_upstream_http_t;

/**
 * @brief Process-wide proxy settings, read by cwist_proxy_listen().
 *
 * Change fields before cwist_proxy_listen(); later changes are not applied.
 */
typedef struct cwist_proxy_config {
    /** Serve HTTP/2: h2 over TLS (ALPN), h2c prior knowledge in cleartext. */
    bool h2_enabled;
    /** Serve HTTP/3 on the origin port's UDP side (ephemeral cert without TLS). */
    bool h3_enabled;
    /**
     * Let HTTP/1.1 (and HTTP/2) clients move to the newest enabled protocol:
     * responses advertise `Alt-Svc: h3=":<port>"` when h3 is enabled, and TLS
     * listeners offer h2 through ALPN when h2 is enabled. When false, proxied
     * responses carry `Alt-Svc: clear`, so only clients that already target
     * HTTP/3 use it. Cleartext h2c Upgrade is not offered (RFC 9113 deprecates it).
     */
    bool http_auto_promote;
    /** PEM certificate chain; required by https:// origins, forbidden with http:// ones. */
    const char *cert_path;
    /** PEM private key matching cert_path. */
    const char *key_path;
    /** Send the client's Host upstream instead of the target authority. */
    bool preserve_host;
    /** Upstream connect timeout in milliseconds (default 5000). */
    int connect_timeout_ms;
    /** Whole upstream exchange timeout in milliseconds (default 30000). Also
     *  bounds the wait for the upstream's answer to a WebSocket upgrade. */
    int timeout_ms;
    /** Largest upstream response body accepted, in bytes (default 64 MiB). */
    size_t max_response_bytes;
    /** Upstream worker threads per process (default 8). */
    size_t workers;
    /**
     * Promote TLS to hybrid post-quantum key exchange (X25519MLKEM768, TLS 1.3)
     * on both sides: front listeners (TCP and QUIC) prefer it, and every
     * https:// upstream must negotiate it or the request fails with 502.
     * When false, an https:// upstream keeps the client's level instead: the
     * same minimum TLS version, and post-quantum key exchange only when the
     * client negotiated it. http:// targets always terminate TLS here.
     */
    bool tls_auto_promote;
    /** PEM CA bundle for verifying https:// upstreams; NULL uses the system store. */
    const char *upstream_ca_path;
    /** Upstream HTTP version policy (default CWIST_PROXY_UPSTREAM_HTTP_AUTO). */
    cwist_proxy_upstream_http_t upstream_http_version;
    /** Cooldown in milliseconds before a failed upstream is retried (default 10000). */
    int health_cooldown_ms;
    /** Consecutive upstream transport failures before marking unhealthy (default 1). */
    unsigned int health_fail_threshold;
    /** Optional active health-check path (e.g. "/healthz"); NULL disables active probes. */
    const char *health_check_path;
    /** Active health-check interval in milliseconds when health_check_path is set (default 5000). */
    int health_check_interval_ms;
} cwist_proxy_config;

/** @brief Settings applied by cwist_proxy_listen(). */
extern cwist_proxy_config cwist_proxy;

/**
 * @brief Forward requests for an origin route to a target route.
 *
 * @param origin       The origin as the browser address bar shows it:
 *                     "http://api.example.com:8080" or "https://api.example.com"
 *                     (port defaults to 80/443 by scheme). Scheme and host are
 *                     required. The proxy listens on the port on every interface
 *                     and serves a request only when its Host names this origin
 *                     exactly (host case-insensitive, port explicit or the scheme
 *                     default), so "http://localhost:8080" does not answer for
 *                     "127.0.0.1:8080". Other Hosts get 421 Misdirected Request.
 * @param origin_route Path prefix on the origin, e.g. "/api". It matches "/api"
 *                     and "/api/..." but not "/apix". "/" matches every path.
 * @param target       Upstream as "http://host:port", "https://host:port" or
 *                     "host:port" (http). No path, query or userinfo.
 * @param target_route Path prefix that replaces @p origin_route upstream, e.g.
 *                     "/v1" sends "/api/users?x=1" to "/v1/users?x=1".
 * @return err_i16 0 on success; -1 on invalid arguments, a duplicate rule, an
 *         http:// and https:// origin on the same port, allocation failure, or
 *         after cwist_proxy_listen() has started.
 *
 * The longest matching origin_route wins; an origin that matches but has no
 * matching route answers 404. All origins currently share one scheme: the
 * listeners are either all TLS or all cleartext.
 */
cwist_error_t cwist_proxy_route(const char *origin, const char *origin_route, const char *target,
                                const char *target_route);

/**
 * @brief Register an upstream target (or add another weighted peer) for an
 *        origin route.
 *
 * Unlike cwist_proxy_route(), calling this multiple times for the same
 * (origin, origin_route) appends another upstream backend to the route's
 * load-balancer pool instead of failing with a duplicate-rule error.
 * Requests are distributed across healthy upstreams using weighted
 * round-robin; failed upstreams are marked unhealthy for
 * cwist_proxy.health_cooldown_ms and requests fail over to healthy peers.
 * A POST, PATCH or other non-idempotent request fails over only when none of it
 * was sent (e.g. connection refused), so no request is processed twice
 * (RFC 9110 section 9.2.2). Otherwise the client gets 502 or 504, or a closed
 * connection if a streamed response had already started.
 *
 * @param origin       Origin URL (same rules as cwist_proxy_route()).
 * @param origin_route Origin path prefix.
 * @param target       Upstream authority ("http://host:port", "https://host:port", or "host:port").
 * @param target_route Target path prefix.
 * @param weight       Relative selection weight (>= 1; 0 defaults to 1; max 10000).
 * @return err_i16 0 on success; -1 on invalid arguments, scheme mismatch on
 *         the port, allocation failure, or after cwist_proxy_listen() has started.
 */
cwist_error_t cwist_proxy_route_add_upstream(const char *origin, const char *origin_route,
                                             const char *target, const char *target_route,
                                             unsigned int weight);

/**
 * @brief Forward every Host and path on @p origin_port to 127.0.0.1:@p target_port.
 *
 * The one rule that ignores the Host header: use it for a plain port-to-port
 * hop. A cwist_proxy_route() origin on the same port takes precedence over it
 * at equal prefix length. The port is TLS when the named origins are https://
 * or, with no named origins, when a certificate is configured.
 */
cwist_error_t cwist_proxy_port_forward(unsigned short origin_port, unsigned short target_port);

/**
 * @brief Forward a raw TCP listener to a registered upstream.
 *
 * The relay is byte-transparent and supports bidirectional half-close. It can
 * carry TLS, Redis, NATS, Memcached, databases and other TCP protocols without
 * HTTP parsing. One listener is allowed per origin port.
 *
 * @param origin_port Local port to bind on every interface.
 * @param target_host Upstream hostname or IP address resolved per connection.
 * @param target_port Upstream TCP port.
 * @return err_i16 0 on success; -1 on invalid arguments, a duplicate listener,
 *         allocation failure, or after cwist_proxy_listen() has started.
 */
cwist_error_t cwist_proxy_tcp_forward(unsigned short origin_port, const char *target_host,
                                      unsigned short target_port);

/**
 * @brief Forward a raw UDP listener to a registered upstream.
 *
 * Each client address gets a bounded, idle-expiring upstream session. Datagram
 * boundaries are preserved for DNS, NTP, Syslog and other UDP protocols.
 *
 * @param origin_port Local port to bind on every interface.
 * @param target_host Upstream hostname or IP address resolved per session.
 * @param target_port Upstream UDP port.
 * @return err_i16 0 on success; -1 on invalid arguments, a duplicate listener,
 *         allocation failure, or after cwist_proxy_listen() has started.
 */
cwist_error_t cwist_proxy_udp_forward(unsigned short origin_port, const char *target_host,
                                      unsigned short target_port);

/**
 * @brief Serve every registered origin port until shutdown; blocks.
 *
 * One HTTP port is served by cwist_app_listen() (reactor or classic pool, per
 * CWIST_C1M_MODE); several HTTP ports share cwist_app_multiport(). Raw TCP and
 * UDP rules run alongside HTTP rules and may also be used without HTTP rules.
 * @return 0 after a graceful shutdown, -1 when nothing is registered or the
 *         listeners could not start.
 */
int cwist_proxy_listen(void);

/**
 * @brief Drop every rule and restore the default cwist_proxy settings.
 *
 * Must not run while cwist_proxy_listen() is serving.
 */
void cwist_proxy_reset(void);

#ifdef __cplusplus
}
#endif

#endif
