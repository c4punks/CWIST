/**
 * Stand-alone TLS and QUIC servers for applications that run their own
 * accept loop instead of `App.listen`: `HttpsContext` and `HttpsConnection`
 * (HTTP/1.1 and HTTP/2 over TLS), `Http3Server` (HTTP/3 and QUIC datagrams),
 * the TLS counters, and server push.
 *
 * A process that uses these without `App.listen` should ignore SIGPIPE
 * itself: a write to a connection the peer closed raises it otherwise.
 */
module cwist.tls;

import cwist.app : App, Handler, answer500;
import cwist.base;
import cwist.c;
import cwist.http;

import core.atomic : atomicLoad, atomicStore;

/// Protocol a TLS connection negotiated through ALPN.
enum HttpsProtocol : cwist_https_protocol
{
    none = CWIST_HTTPS_PROTOCOL_NONE,
    http11 = CWIST_HTTPS_PROTOCOL_HTTP11,
    http2 = CWIST_HTTPS_PROTOCOL_HTTP2,
    http3 = CWIST_HTTPS_PROTOCOL_HTTP3,
}

/// Process-wide TLS counters (also exported on `/metrics`).
struct TlsStats
{
    long handshakes; /// completed, full and resumed
    long resumed; /// completed through session resumption
    long tls12;
    long tls13;
    long aes128Gcm;
    long aes256Gcm;
    long chacha20;
    long otherCiphers;
    long activeConnections;
    long pendingHandshakes; /// parked in the handshake shepherd
}

/// Reads the TLS counters.
TlsStats tlsStats() @trusted
{
    TlsStats s;
    s.handshakes = cwist_https_tls_handshakes_total();
    s.resumed = cwist_https_tls_handshakes_resumed_total();
    s.tls12 = cwist_https_tls_handshakes_tls12_total();
    s.tls13 = cwist_https_tls_handshakes_tls13_total();
    s.aes128Gcm = cwist_https_tls_ciphers_aes128_gcm_total();
    s.aes256Gcm = cwist_https_tls_ciphers_aes256_gcm_total();
    s.chacha20 = cwist_https_tls_ciphers_chacha20_total();
    s.otherCiphers = cwist_https_tls_ciphers_other_total();
    s.activeConnections = cwist_https_tls_connections_active();
    s.pendingHandshakes = cwist_https_pending_handshakes();
    return s;
}

/// Idle keep-alive budget of parked HTTP/1.1 TLS connections, in milliseconds.
ulong httpsIdleTimeoutMs() @trusted
{
    return cwist_https_idle_timeout_ms();
}

/**
 * A server TLS context (certificate, key, ALPN profile). Owns the C
 * context; non-copyable. `reload` is thread-safe; destroy it only after
 * every connection accepted from it is closed.
 */
struct HttpsContext
{
    private cwist_https_context* raw;

    @disable this(this);

    /// Loads a PEM certificate chain and key; HTTP/1.1 only.
    static HttpsContext create(scope const(char)[] certPath, scope const(char)[] keyPath) @trusted
    {
        HttpsContext c;
        check(cwist_https_init_context(&c.raw, cz(certPath), cz(keyPath)), "cwist_https_init_context");
        return c;
    }

    /**
     * Loads a certificate and offers `h2` (and advertises `h3`) through
     * ALPN as asked. `app`, when given, supplies its PQC and TLS group
     * settings.
     */
    static HttpsContext create(scope const(char)[] certPath, scope const(char)[] keyPath, bool http2,
            bool http3 = false, cwist_app* app = null) @trusted
    {
        HttpsContext c;
        auto o = zeroed!cwist_https_options;
        o.enable_http2 = http2;
        o.enable_http3 = http3;
        check(cwist_https_init_context_with_options(&c.raw, cz(certPath), cz(keyPath), &o, app),
                "cwist_https_init_context_with_options");
        return c;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_https_context* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /**
     * Swaps in a new certificate and key for new handshakes; established
     * connections finish on the old one. On failure the old certificate
     * keeps serving and this throws.
     */
    void reload(scope const(char)[] certPath, scope const(char)[] keyPath, cwist_app* app = null) @trusted
    {
        enforceCwist(raw !is null, "HTTPS context is closed");
        check(cwist_https_reload_context(raw, cz(certPath), cz(keyPath), app), "cwist_https_reload_context");
    }

    /// Destroys the context. Idempotent.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_https_destroy_context(raw);
            raw = null;
        }
    }
}

private extern (C) void h2Trampoline(void* ctx, cwist_http_request* req, cwist_http_response* res) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
        (cast(Box!Handler*) ctx).fn(Request(req), Response(res));
    catch (Throwable)
        answer500(res);
}

/**
 * One accepted TLS connection. Owns the connection and its socket;
 * non-copyable; use it from one thread at a time.
 */
struct HttpsConnection
{
    private cwist_https_connection* raw;

    @disable this(this);

    /**
     * Runs the TLS handshake on an accepted TCP socket (blocking, bounded
     * by the handshake timeout). On success the connection owns `fd`. On
     * failure this throws and `fd` is still the caller's to close.
     */
    static HttpsConnection accept(ref HttpsContext ctx, int fd) @system
    {
        HttpsConnection c;
        check(cwist_https_accept(ctx.raw, fd, &c.raw), "cwist_https_accept");
        if (c.raw is null)
            throw new CwistException("cwist_https_accept failed");
        return c;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_https_connection* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    private cwist_https_connection* live() @safe
    {
        if (raw is null)
            throw new CwistException("HTTPS connection is closed");
        return raw;
    }

    /// The ALPN result; HTTP/1.1 when nothing higher matched.
    HttpsProtocol protocol() @trusted
    {
        return cast(HttpsProtocol) cwist_https_connection_protocol(live());
    }

    bool usesHttp2() @trusted
    {
        return cwist_https_connection_uses_http2(live());
    }

    /// True when no TLS bytes are buffered and nothing is readable.
    bool idle() @trusted
    {
        return cwist_https_conn_idle(live());
    }

    /**
     * Reads one HTTP/1.1 request. Returns false on timeout, EOF or a
     * malformed request (the matching error response was already written):
     * close the connection then.
     */
    bool receive(out OwnedRequest req) @trusted
    {
        auto r = cwist_https_receive_request(live());
        if (r is null)
            return false;
        req.view.raw = r;
        return true;
    }

    /**
     * Sends a complete response. Throws when the write fails.
     */
    void send(Response res) @trusted
    {
        check(cwist_https_send_response(live(), res.ptr), "cwist_https_send_response");
    }

    /// Sends the status line and headers only (the reply to a HEAD request).
    void sendHead(Response res) @trusted
    {
        check(cwist_https_send_response_head(live(), res.ptr), "cwist_https_send_response_head");
    }

    /**
     * Serves HTTP/2 on a connection that negotiated `h2`, until the peer
     * is done. `handler` runs on the HTTP/2 handler pool, several at once
     * for one connection; an exception from it answers 500.
     */
    void serveHttp2(Handler handler) @trusted
    {
        auto box = rootBox(handler);
        scope (exit)
            unrootBox(box);
        check(cwist_http2_serve_connection(live(), box, &h2Trampoline), "cwist_http2_serve_connection");
    }

    /// Closes the TLS session and the socket. Idempotent.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_https_close_connection(raw);
            raw = null;
        }
    }
}

/**
 * Pushes a resource to the client of `req` (HTTP/2 server push). Call it
 * from the route handler of `req`; returns false when the connection does
 * not take pushes or `req` is not an HTTP/2 request.
 */
bool pushHttp2(Request req, scope const(char)[] path, scope const(char)[] contentType, scope const(void)[] data) @trusted
{
    return cwist_http2_push_resource(req.ptr, cz(path), czOpt(contentType), cast(const(ubyte)*) data.ptr,
            data.length) == 0;
}

/**
 * Promises the resource at `path` to the client of `req` (HTTP/3 server
 * push; needs `Http3Server.push(true)` or `app.http3Push(true)`). Works
 * only from the handler of an HTTP/3 request, on its thread, with the
 * request that handler received; false for any other request (HTTP/1.1,
 * HTTP/2, or the completion of a deferred response) and when the
 * connection refuses the push.
 */
bool pushHttp3(Request req, scope const(char)[] path, scope const(char)[] contentType = null) @trusted
{
    return cwist_http3_push_resource(req.ptr, cz(path), czOpt(contentType)) == 0;
}

// --- HTTP/3 ------------------------------------------------------------------------------

/**
 * The QUIC connection a raw datagram arrived on. May be kept and used from
 * any thread; once the connection is gone `send` returns false.
 */
struct Http3Peer
{
    private void* conn;

    /// False for a request that did not arrive over HTTP/3 (see `http3Peer`).
    bool valid() const @safe pure nothrow @nogc
    {
        return conn !is null;
    }

    /**
     * Queues an unreliable datagram to this peer. False when the peer is
     * gone, its queue is full or the payload is above its datagram limit.
     */
    bool send(scope const(void)[] data) @trusted
    {
        return conn !is null && cwist_http3_send_datagram(conn, data.ptr, data.length) == 0;
    }
}

/**
 * The QUIC connection of the HTTP/3 request being handled, to send it
 * datagrams. Call it in the handler, on its thread, with the request the
 * handler received; the result may be kept and used from any thread. Not
 * `valid` for a request over HTTP/1.1 or HTTP/2, or outside the handler
 * (for example in the completion of a deferred response).
 */
Http3Peer http3Peer(Request req) @trusted
{
    return Http3Peer(cwist_http3_request_conn(req.ptr));
}

/// The last CONNECTION_CLOSE frame a peer sent to an `Http3Server` or an app.
struct Http3CloseInfo
{
    bool received; /// false: nothing recorded
    bool applicationError; /// HTTP/3 application close, not a transport close
    ulong code;
    string reason;
}

private extern (C) void h3Trampoline(void* ctx, cwist_http_request* req, cwist_http_response* res) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
        (cast(Box!Handler*) ctx).fn(Request(req), Response(res));
    catch (Throwable)
        answer500(res);
}

private extern (C) void h3Datagram(void* conn, const(void)* data, size_t len, void* ctx) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
        (cast(Box!(void delegate(Http3Peer, const(ubyte)[]))*) ctx).fn(Http3Peer(conn),
                data is null ? null : (cast(const(ubyte)*) data)[0 .. len]);
    catch (Throwable)
    {
        // A datagram has no error path: the payload is dropped.
    }
}

// --- HTTP/3 settings of an App ---

private cwist_http3_context* appHttp3(ref App app) @trusted
{
    auto ctx = cwist_app_http3_context(app.ptr);
    if (ctx is null)
        throw new CwistException("HTTP/3 is not enabled on this app (call useHttp3 or useHttps3 first)");
    return ctx;
}

/**
 * The HTTP/3 settings of an app, as the functions below. The app's HTTP/3
 * context exists from `useHttp3`/`useHttps3` on, and every later
 * `useHttp3`, `useHttps3` or `useHttps` call replaces it: call these after
 * the last of them and before `listen`, on the configuring thread. They
 * throw when HTTP/3 is not enabled. `listen` forks its workers, each with a
 * copy of the settings.
 *
 * Accepts 0-RTT early data (off by default: early data is replayable).
 */
ref App http3EarlyData(return ref App app, bool enabled) @trusted
{
    cwist_http3_set_early_data(appHttp3(app), enabled);
    return app;
}

/// Answers non-idempotent requests in early data with 425 (on by default).
ref App http3EarlyDataGuard(return ref App app, bool enabled) @trusted
{
    cwist_http3_set_early_data_guard(appHttp3(app), enabled ? 1 : 0);
    return app;
}

/// Allows server push (`pushHttp3`).
ref App http3Push(return ref App app, bool enabled) @trusted
{
    cwist_http3_set_push_enabled(appHttp3(app), enabled ? 1 : 0);
    return app;
}

/// Negotiates QUIC datagrams.
ref App http3Datagrams(return ref App app, bool enabled) @trusted
{
    cwist_http3_set_datagram_enabled(appHttp3(app), enabled ? 1 : 0);
    return app;
}

/**
 * Receives raw datagrams with the peer they came from, on the HTTP/3
 * thread of the worker. An exception from `handler` drops the datagram.
 * The delegate is kept until the app is destroyed.
 */
ref App http3OnDatagram(return ref App app, void delegate(Http3Peer peer, const(ubyte)[] data) handler) @trusted
{
    if (handler is null)
        throw new CwistException("handler is null");
    auto ctx = appHttp3(app);
    auto box = rootBox(handler);
    scope (failure)
        unrootBox(box);
    cwist_http3_set_datagram_conn_callback(ctx, &h3Datagram, box);
    app.keep(box);
    return app;
}

/// Idle timeout in milliseconds (rounded up to seconds, at most 600 s; 0 = default).
ref App http3IdleTimeout(return ref App app, int ms) @trusted
{
    cwist_http3_set_idle_timeout(appHttp3(app), ms);
    return app;
}

/// Handshake timeout in milliseconds (0 = default).
ref App http3HandshakeTimeout(return ref App app, int ms) @trusted
{
    cwist_http3_set_handshake_timeout(appHttp3(app), ms);
    return app;
}

/// Keep-alive ping period in milliseconds (0 = off).
ref App http3PingPeriod(return ref App app, int ms) @trusted
{
    cwist_http3_set_ping_period(appHttp3(app), ms);
    return app;
}

/// Closes a connection that makes no progress for this long, in milliseconds (0 = off).
ref App http3NoProgressTimeout(return ref App app, int ms) @trusted
{
    cwist_http3_set_noprogress_timeout(appHttp3(app), ms);
    return app;
}

/**
 * The last CONNECTION_CLOSE a peer sent to the app's HTTP/3 listener; call
 * it after `listen` returned. Only the process that served the connection
 * has it (`listen` forks workers).
 */
Http3CloseInfo http3LastCloseError(ref App app) @trusted
{
    return closeInfo(appHttp3(app));
}

private Http3CloseInfo closeInfo(cwist_http3_context* ctx) @system
{
    Http3CloseInfo info;
    bool app;
    ulong code;
    char[256] reason = 0;
    if (cwist_http3_last_close_error(ctx, &app, &code, reason.ptr, reason.length) != 0)
        return info;
    info.received = true;
    info.applicationError = app;
    info.code = code;
    info.reason = cstr(reason.ptr).idup;
    return info;
}

/**
 * A stand-alone HTTP/3 server on a UDP socket you bound. Configure it,
 * then `serve` blocks one thread until `stop` (any thread). Setters are
 * for before `serve`; `reload` and `stop` are thread-safe.
 */
final class Http3Server
{
    private cwist_http3_context* raw;
    private BoxList boxes;

    private this() @safe
    {
    }

    /// A server with a PEM certificate chain and key.
    static Http3Server create(scope const(char)[] certPath, scope const(char)[] keyPath) @trusted
    {
        auto s = new Http3Server;
        check(cwist_http3_init_context(&s.raw, cz(certPath), cz(keyPath)), "cwist_http3_init_context");
        return s;
    }

    /// A server with a self-signed certificate generated on the spot (development).
    static Http3Server createEphemeral() @trusted
    {
        auto s = new Http3Server;
        check(cwist_http3_init_context_ephemeral(&s.raw), "cwist_http3_init_context_ephemeral");
        return s;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_http3_context* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    private cwist_http3_context* live() @safe
    {
        if (raw is null)
            throw new CwistException("HTTP/3 server is closed");
        return raw;
    }

    /// Accepts 0-RTT early data (off by default: early data is replayable).
    Http3Server earlyData(bool enabled) @trusted
    {
        cwist_http3_set_early_data(live(), enabled);
        return this;
    }

    /// Keeps early data to safe, bodiless requests (on by default with early data).
    Http3Server earlyDataGuard(bool enabled) @trusted
    {
        cwist_http3_set_early_data_guard(live(), enabled ? 1 : 0);
        return this;
    }

    /// Allows `pushHttp3` (off by default).
    Http3Server push(bool enabled) @trusted
    {
        cwist_http3_set_push_enabled(live(), enabled ? 1 : 0);
        return this;
    }

    /// Enables QUIC datagrams (RFC 9221).
    Http3Server datagrams(bool enabled) @trusted
    {
        cwist_http3_set_datagram_enabled(live(), enabled ? 1 : 0);
        return this;
    }

    /**
     * Receives raw datagrams together with the peer they came from, on the
     * server loop's thread. An exception from `handler` drops the datagram.
     */
    Http3Server onDatagram(void delegate(Http3Peer peer, const(ubyte)[] data) handler) @trusted
    {
        auto box = rootBox(handler);
        boxes.add(box);
        cwist_http3_set_datagram_conn_callback(live(), &h3Datagram, box);
        return this;
    }

    /// Idle timeout in milliseconds (rounded up to seconds, at most 600 s; 0 = default).
    Http3Server idleTimeout(int ms) @trusted
    {
        cwist_http3_set_idle_timeout(live(), ms);
        return this;
    }

    /// Handshake timeout in milliseconds (0 = default).
    Http3Server handshakeTimeout(int ms) @trusted
    {
        cwist_http3_set_handshake_timeout(live(), ms);
        return this;
    }

    /// Keep-alive PING period in milliseconds (0 = none).
    Http3Server pingPeriod(int ms) @trusted
    {
        cwist_http3_set_ping_period(live(), ms);
        return this;
    }

    /// No-progress timeout in milliseconds (0 = default).
    Http3Server noProgressTimeout(int ms) @trusted
    {
        cwist_http3_set_noprogress_timeout(live(), ms);
        return this;
    }

    /// Swaps in a new certificate for new handshakes (any thread).
    void reload(scope const(char)[] certPath, scope const(char)[] keyPath) @trusted
    {
        check(cwist_http3_reload_context(live(), cz(certPath), cz(keyPath)), "cwist_http3_reload_context");
    }

    /**
     * Serves on the bound UDP socket `udpFd` until `stop`. The socket stays
     * the caller's. An exception from `handler` answers 500.
     */
    void serve(int udpFd, Handler handler) @system
    {
        auto box = rootBox(handler);
        scope (exit)
            unrootBox(box);
        check(cwist_http3_server_loop(udpFd, live(), &h3Trampoline, box), "cwist_http3_server_loop");
    }

    /// True while `serve` is running.
    bool running() @trusted
    {
        return atomicLoad(*cast(shared(int)*)&live().running) != 0;
    }

    /// Asks `serve` to return (any thread).
    void stop() @trusted
    {
        atomicStore(*cast(shared(int)*)&live().running, 0);
    }

    /// The last CONNECTION_CLOSE a peer sent; call after `serve` returned.
    Http3CloseInfo lastCloseError() @trusted
    {
        return closeInfo(live());
    }

    /// Destroys the server; call after `serve` returned. Idempotent.
    void close() @trusted nothrow
    {
        auto c = raw;
        raw = null;
        if (c !is null)
        {
            try
                cwist_http3_destroy_context(c);
            catch (Throwable)
            {
            }
        }
        boxes.releaseAll();
    }
}

unittest
{
    const before = tlsStats();
    assert(before.handshakes >= 0 && before.pendingHandshakes >= 0);
    assert(httpsIdleTimeoutMs() > 0);
    assert(throws({ auto c = HttpsContext.create("/nonexistent/cert.pem", "/nonexistent/key.pem"); }));
    assert(throws({ auto s = Http3Server.create("/nonexistent/cert.pem", "/nonexistent/key.pem"); }));

    auto h3 = Http3Server.createEphemeral();
    h3.earlyData(true).earlyDataGuard(true).push(true).datagrams(true).idleTimeout(5000).handshakeTimeout(3000)
        .pingPeriod(0).noProgressTimeout(0).onDatagram((Http3Peer p, const(ubyte)[] d) {});
    assert(!h3.running);
    assert(!h3.lastCloseError().received);
    assert(throws({ h3.reload("/nonexistent/cert.pem", "/nonexistent/key.pem"); }));
    h3.close();
    h3.close();
    assert(throws({ h3.push(false); }));
    assert(!Http3Peer.init.send("x"));

    // Push outside an HTTP/2 or HTTP/3 request is refused, not a crash.
    auto req = OwnedRequest.parse("GET / HTTP/1.1\r\nHost: h\r\n\r\n");
    assert(!pushHttp2(req, "/style.css", "text/css", "body{}"));
    assert(!pushHttp3(req, "/style.css"));
}

unittest
{
    // HTTP/3 settings of an app.
    auto app = App.create();
    assert(throws({ app.http3Datagrams(true); })); // HTTP/3 is not enabled yet
    assert(throws({ app.http3LastCloseError(); }));
    app.useHttp3();
    app.http3EarlyData(false).http3EarlyDataGuard(true).http3Push(true).http3Datagrams(true)
        .http3IdleTimeout(5000).http3HandshakeTimeout(5000).http3PingPeriod(0).http3NoProgressTimeout(0)
        .http3OnDatagram((Http3Peer peer, const(ubyte)[] data) {});
    assert(throws({ app.http3OnDatagram(null); }));
    assert(!app.http3LastCloseError().received);

    // Outside an HTTP/3 handler there is no peer and no push.
    bool peer, pushed;
    app.get("/p", (Request req, Response res) {
        auto p = http3Peer(req);
        peer = p.valid || p.send("x");
        pushed = pushHttp3(req, "/style.css", "text/css");
        res.body = "ok";
    });
    app.dispatch("GET /p HTTP/1.1\r\nHost: h\r\n\r\n");
    assert(!peer && !pushed);
}
