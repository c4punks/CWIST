/**
 * The reverse proxy: process-wide rules, then `proxyListen` serves every
 * registered origin port until `cwist.shutdown()`.
 *
 * The rules and settings are one set per process (that is the C design),
 * so these are free functions. Register everything from one thread before
 * `proxyListen`; rules cannot change while it is serving.
 */
module cwist.proxy;

import cwist.base;
import cwist.c;

/**
 * Proxy settings. Numeric fields left at 0 and paths left null keep the C
 * default (connect timeout 5000 ms, exchange timeout 30000 ms, 64 MiB
 * response bodies, 8 upstream workers, system CA store).
 */
struct ProxyConfig
{
    bool http2; /// serve h2 over TLS, h2c prior knowledge in cleartext
    bool http3; /// serve HTTP/3 on the UDP side of each origin port
    bool httpAutoPromote; /// advertise the newest enabled protocol (Alt-Svc, ALPN)
    string certPath; /// PEM chain; required by https:// origins
    string keyPath;
    bool preserveHost; /// send the client's Host upstream
    int connectTimeoutMs;
    int timeoutMs;
    size_t maxResponseBytes;
    size_t workers;
    bool tlsAutoPromote; /// require hybrid post-quantum key exchange on both sides
    string upstreamCaPath; /// PEM CA bundle for https:// upstreams
}

// The C settings keep these pointers for the life of the process.
private __gshared const(char)*[] heldPaths;

private const(char)* hold(string s) @trusted
{
    if (s is null)
        return null;
    auto p = cz(s);
    synchronized
        heldPaths ~= p;
    return p;
}

/// Applies `cfg` to the process-wide settings read by `proxyListen`.
void proxyConfigure(ProxyConfig cfg) @trusted
{
    auto cert = hold(cfg.certPath), key = hold(cfg.keyPath), ca = hold(cfg.upstreamCaPath);
    cwist_proxy.h2_enabled = cfg.http2;
    cwist_proxy.h3_enabled = cfg.http3;
    cwist_proxy.http_auto_promote = cfg.httpAutoPromote;
    cwist_proxy.preserve_host = cfg.preserveHost;
    cwist_proxy.tls_auto_promote = cfg.tlsAutoPromote;
    cwist_proxy.cert_path = cert;
    cwist_proxy.key_path = key;
    cwist_proxy.upstream_ca_path = ca;
    if (cfg.connectTimeoutMs > 0)
        cwist_proxy.connect_timeout_ms = cfg.connectTimeoutMs;
    if (cfg.timeoutMs > 0)
        cwist_proxy.timeout_ms = cfg.timeoutMs;
    if (cfg.maxResponseBytes > 0)
        cwist_proxy.max_response_bytes = cfg.maxResponseBytes;
    if (cfg.workers > 0)
        cwist_proxy.workers = cfg.workers;
}

/**
 * Forwards requests for `origin` + `originRoute` (for example
 * "http://api.example.com:8080", "/api") to `target` + `targetRoute`
 * ("http://127.0.0.1:3000", "/v1"). A request is served only when its Host
 * names the origin exactly. Throws on an invalid or duplicate rule.
 */
void proxyRoute(scope const(char)[] origin, scope const(char)[] originRoute, scope const(char)[] target,
        scope const(char)[] targetRoute) @trusted
{
    check(cwist_proxy_route(cz(origin), cz(originRoute), cz(target), cz(targetRoute)), "invalid proxy route");
}

/// Forwards every Host and path on `originPort` to `127.0.0.1:targetPort`.
void proxyPortForward(ushort originPort, ushort targetPort) @trusted
{
    check(cwist_proxy_port_forward(originPort, targetPort), "invalid proxy port forward");
}

/// Relays raw TCP connections on `originPort` to `targetHost:targetPort`.
void proxyTcpForward(ushort originPort, scope const(char)[] targetHost, ushort targetPort) @trusted
{
    check(cwist_proxy_tcp_forward(originPort, cz(targetHost), targetPort), "invalid TCP forward");
}

/// Relays UDP datagrams on `originPort` to `targetHost:targetPort`, one upstream session per client.
void proxyUdpForward(ushort originPort, scope const(char)[] targetHost, ushort targetPort) @trusted
{
    check(cwist_proxy_udp_forward(originPort, cz(targetHost), targetPort), "invalid UDP forward");
}

/**
 * Serves every registered rule until `cwist.shutdown()`; blocks. Throws
 * when nothing is registered or a listener cannot start.
 */
void proxyListen() @trusted
{
    const rc = cwist_proxy_listen();
    cwist_shutdown_reset();
    if (rc != 0)
        throw new CwistException("cwist_proxy_listen failed");
}

/// Drops every rule and restores the default settings. Not while `proxyListen` is serving.
void proxyReset() @trusted
{
    cwist_proxy_reset();
}

unittest
{
    proxyReset();
    assert(throws({ proxyListen(); })); // nothing registered
    assert(throws({ proxyRoute("ftp://example.com", "/", "http://127.0.0.1:1", "/"); }));
    assert(throws({ proxyRoute("http://example.com:8080", "/api", "http://127.0.0.1:1/path", "/"); }));
    assert(throws({ proxyRoute("http://example.com\0:8080", "/", "127.0.0.1:1", "/"); }));
    proxyRoute("http://example.com:8080", "/api", "http://127.0.0.1:1", "/v1");
    assert(throws({ proxyRoute("http://example.com:8080", "/api", "http://127.0.0.1:1", "/v1"); })); // duplicate
    assert(throws({ proxyPortForward(0, 1); }));
    proxyTcpForward(18_081, "127.0.0.1", 1);
    assert(throws({ proxyTcpForward(18_081, "127.0.0.1", 2); })); // one listener per port
    assert(throws({ proxyUdpForward(18_082, "", 1); }));
    proxyConfigure(ProxyConfig(true, false, true, null, null, true, 1000, 2000, 1 << 20, 2));
    assert(cwist_proxy.h2_enabled && cwist_proxy.connect_timeout_ms == 1000 && cwist_proxy.workers == 2);
    proxyReset();
    assert(!cwist_proxy.h2_enabled && cwist_proxy.connect_timeout_ms == 5000);
}
