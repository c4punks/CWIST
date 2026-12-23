/**
 * HTTP clients: `HttpClient` (HTTP/1.1 and HTTP/2 through libcurl) and
 * `Http3Client` (HTTP/3 over QUIC, with datagrams). Both are synchronous
 * and return an `OwnedResponse`.
 */
module cwist.client;

import cwist.base;
import cwist.c;
import cwist.http;

/// A request header for the clients.
struct ClientHeader
{
    string name;
    string value;
}

/// Builds the C header list for one request; freed by the caller.
private cwist_http_header_node* headerList(scope const(ClientHeader)[] headers) @trusted
{
    cwist_http_header_node* head;
    scope (failure)
        cwist_http_header_free_all(head);
    foreach (h; headers)
        check(cwist_http_header_add(&head, cz(h.name), cz(h.value)), "invalid request header");
    return head;
}

/**
 * An HTTP/1.1 and HTTP/2 client. Owns one connection-reusing handle; no
 * cookie jar. Requests on one client are serialized, so it may be shared
 * between threads; use one client per thread for parallel transfers.
 * Non-copyable.
 */
struct HttpClient
{
    private cwist_http_client* raw;

    @disable this(this);

    static HttpClient create() @trusted
    {
        HttpClient c;
        c.raw = cwist_http_client_create();
        if (c.raw is null)
            throw new CwistException("cwist_http_client_create failed");
        return c;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_http_client* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    private cwist_http_client* live() @safe
    {
        if (raw is null)
            throw new CwistException("HTTP client is closed");
        return raw;
    }

    /// Follows redirects (default on; never for requests with custom headers).
    ref HttpClient followRedirects(bool follow) return @trusted
    {
        cwist_http_client_set_follow_redirects(live(), follow ? 1 : 0);
        return this;
    }

    /// Whole-request timeout in milliseconds (default 30000; 0 = none).
    ref HttpClient timeout(int ms) return @trusted
    {
        cwist_http_client_set_timeout_ms(live(), ms);
        return this;
    }

    /// Connection-establishment timeout in milliseconds (0 = none).
    ref HttpClient connectTimeout(long ms) return @trusted
    {
        import core.stdc.config : c_long;

        enforceCwist(ms >= 0 && ms <= c_long.max, "connect timeout out of range");
        cwist_http_client_set_connect_timeout_ms(live(), cast(c_long) ms);
        return this;
    }

    /// Outbound HTTP/HTTPS/SOCKS proxy URL; null clears a previously configured proxy.
    ref HttpClient proxy(scope const(char)[] proxyUrl) return @trusted
    {
        check(cwist_http_client_set_proxy(live(), czOpt(proxyUrl)), "invalid proxy URL");
        return this;
    }

    /// Client TLS certificate and optional private key (mTLS); both null clears the configuration.
    ref HttpClient clientCert(scope const(char)[] certPath, scope const(char)[] keyPath = null) return @trusted
    {
        check(cwist_http_client_set_client_cert(live(), czOpt(certPath), czOpt(keyPath)),
                "invalid client certificate configuration");
        return this;
    }

    /// Allows `file://` URLs below `rootDir` only; null turns them off again (the default).
    ref HttpClient fileRoot(scope const(char)[] rootDir) return @trusted
    {
        enforceCwist(cwist_http_client_set_file_root(live(), czOpt(rootDir)) == 0, "invalid file root");
        return this;
    }

    /// PEM CA bundle for TLS verification; null selects the system store.
    ref HttpClient caBundle(scope const(char)[] path) return @trusted
    {
        cwist_http_client_set_ca_bundle(live(), czOpt(path));
        return this;
    }

    /// Caches Alt-Svc so later requests may move to HTTP/3 (default off).
    ref HttpClient altSvc(bool enabled) return @trusted
    {
        cwist_http_client_enable_altsvc(live(), enabled ? 1 : 0);
        return this;
    }

    /// File that persists the Alt-Svc cache; null keeps it in memory.
    ref HttpClient altSvcDb(scope const(char)[] path) return @trusted
    {
        cwist_http_client_set_altsvc_db(live(), czOpt(path));
        return this;
    }

    /**
     * Performs one request and returns the response (any status). Throws
     * when the transfer itself fails: connection, TLS, timeout.
     */
    OwnedResponse request(Method method, scope const(char)[] url, scope const(void)[] body = null,
            scope const(ClientHeader)[] headers = null) @trusted
    {
        auto list = headerList(headers);
        scope (exit)
            cwist_http_header_free_all(list);
        OwnedResponse res;
        cwist_http_response* out_;
        check(cwist_http_client_request(live(), cz(url), cast(cwist_http_method_t) method, list,
                cast(const(char)*) body.ptr, body.length, &out_), "HTTP request failed");
        if (out_ is null)
            throw new CwistException("HTTP request failed");
        res.view = Response(out_);
        return res;
    }

    OwnedResponse get(scope const(char)[] url, scope const(ClientHeader)[] headers = null) @safe
    {
        return request(Method.get, url, null, headers);
    }

    OwnedResponse post(scope const(char)[] url, scope const(void)[] body, scope const(ClientHeader)[] headers = null) @safe
    {
        return request(Method.post, url, body, headers);
    }

    /// Releases the handle. Idempotent.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_http_client_destroy(raw);
            raw = null;
        }
    }
}

/// Counters of an `Http3Client` incoming datagram queue.
struct Http3DatagramStats
{
    ulong enqueued;
    ulong dequeued;
    ulong droppedFull;
    ulong droppedAlloc;
    size_t queueDepth;
}

/**
 * An HTTP/3 client for one server. Certificate verification is on unless
 * `insecure(true)`. Not thread-safe: use a client from one thread.
 * Non-copyable.
 */
struct Http3Client
{
    private cwist_http3_client* raw;

    @disable this(this);

    static Http3Client create() @trusted
    {
        Http3Client c;
        c.raw = cwist_http3_client_create();
        if (c.raw is null)
            throw new CwistException("cwist_http3_client_create failed");
        return c;
    }

    /// A client aimed at `host:port`.
    static Http3Client create(scope const(char)[] host, ushort port) @safe
    {
        auto c = create();
        c.server(host, port);
        return c;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_http3_client* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    private cwist_http3_client* live() @safe
    {
        if (raw is null)
            throw new CwistException("HTTP/3 client is closed");
        return raw;
    }

    /// Sets the server (SNI and :authority host, UDP port).
    ref Http3Client server(scope const(char)[] host, ushort port) return @trusted
    {
        enforceCwist(cwist_http3_client_set_server(live(), cz(host), port) == 0, "invalid HTTP/3 server address");
        return this;
    }

    /// PEM CA bundle; null reloads the system trust store.
    ref Http3Client caBundle(scope const(char)[] path) return @trusted
    {
        enforceCwist(cwist_http3_client_set_ca_bundle(live(), czOpt(path)) == 0, "cannot load CA bundle");
        return this;
    }

    /// Turns certificate verification off (development with self-signed certificates).
    ref Http3Client insecure(bool enabled) return @trusted
    {
        cwist_http3_client_set_insecure(live(), enabled ? 1 : 0);
        return this;
    }

    /// Request timeout in milliseconds (0 = 30000).
    ref Http3Client timeout(int ms) return @trusted
    {
        cwist_http3_client_set_timeout_ms(live(), ms);
        return this;
    }

    /// Handshake and stream creation timeout in milliseconds (default 5000).
    ref Http3Client connectTimeout(int ms) return @trusted
    {
        cwist_http3_client_set_conn_timeout_ms(live(), ms);
        return this;
    }

    /// Attempts 0-RTT when a session ticket is available (default off).
    ref Http3Client zeroRtt(bool enabled) return @trusted
    {
        cwist_http3_client_enable_0rtt(live(), enabled ? 1 : 0);
        return this;
    }

    /// Retries after a timeout or connection loss (default 0), doubling `delayMs` each time.
    ref Http3Client retries(int maxRetries, int delayMs = 1000) return @trusted
    {
        cwist_http3_client_set_max_retries(live(), maxRetries);
        cwist_http3_client_set_retry_delay_ms(live(), delayMs);
        return this;
    }

    /**
     * Enables raw QUIC datagrams (RFC 9221). Set before the first request;
     * throws when a connection is already up.
     */
    ref Http3Client datagrams(bool enabled) return @trusted
    {
        check(cwist_http3_client_enable_datagrams_checked(live(), enabled ? 1 : 0), "cannot change datagram mode");
        return this;
    }

    /**
     * Enables datagrams in the mode that also works against a peer with
     * HTTP Datagrams on: payloads then travel on a CWIST datagram channel.
     * Throws when a connection is already up or the build lacks support.
     */
    ref Http3Client datagramChannel(bool enabled) return @trusted
    {
        check(cwist_http3_client_enable_datagram_channel_checked(live(), enabled ? 1 : 0),
                "cannot change datagram channel mode");
        return this;
    }

    /// Performs one request on `path`; connects first when needed. Throws when the transfer fails.
    OwnedResponse request(Method method, scope const(char)[] path, scope const(void)[] body = null,
            scope const(ClientHeader)[] headers = null) @trusted
    {
        auto list = headerList(headers);
        scope (exit)
            cwist_http_header_free_all(list);
        OwnedResponse res;
        cwist_http_response* out_;
        check(cwist_http3_client_request(live(), cz(path), cast(cwist_http_method_t) method, list,
                cast(const(char)*) body.ptr, body.length, &out_), "HTTP/3 request failed");
        if (out_ is null)
            throw new CwistException("HTTP/3 request failed");
        res.view = Response(out_);
        return res;
    }

    OwnedResponse get(scope const(char)[] path, scope const(ClientHeader)[] headers = null) @safe
    {
        return request(Method.get, path, null, headers);
    }

    /// Queues a datagram on the open connection; false when it cannot be sent now.
    bool sendDatagram(scope const(void)[] data) @trusted
    {
        return cwist_http3_client_send_datagram(live(), data.ptr, data.length) == 0;
    }

    /**
     * Takes the next received datagram; false when none is queued.
     * Datagrams arrive while the connection does I/O: during `request` or
     * `poll`.
     */
    bool recvDatagram(out ubyte[] data) @trusted
    {
        import core.stdc.errno : EAGAIN, errno;

        auto buf = new ubyte[65_536];
        const n = cwist_http3_client_recv_datagram(live(), buf.ptr, buf.length);
        if (n < 0)
        {
            if (errno == EAGAIN)
                return false;
            throw new CwistException("cwist_http3_client_recv_datagram failed");
        }
        data = buf[0 .. n];
        return true;
    }

    /**
     * Drives the connection's I/O for up to `timeoutMs`, so queued
     * datagrams are sent and incoming ones are queued. False without an
     * open connection.
     */
    bool poll(int timeoutMs) @trusted
    {
        return cwist_webtransport_client_poll(live(), timeoutMs) == 0;
    }

    Http3DatagramStats datagramStats() @trusted
    {
        auto s = zeroed!cwist_http3_datagram_stats;
        cwist_http3_client_get_datagram_stats(live(), &s);
        return Http3DatagramStats(s.enqueued, s.dequeued, s.dropped_full, s.dropped_alloc, s.queue_depth);
    }

    /// Closes the connection and releases the client. Idempotent.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_http3_client_destroy(raw);
            raw = null;
        }
    }
}

unittest
{
    auto c = HttpClient.create();
    c.followRedirects(false).timeout(2000).connectTimeout(1000).proxy("http://127.0.0.1:8888").proxy(null)
        .clientCert(null, null).caBundle(null).altSvc(false).altSvcDb(null).fileRoot(null);
    assert(throws({ c.connectTimeout(-1); }));
    assert(throws({ c.proxy(""); }));
    assert(throws({ c.clientCert(null, "/tmp/key.pem"); }));
    assert(throws({ c.fileRoot("/nonexistent/dir"); }));
    assert(throws({ c.get("http://127.0.0.1:1/"); }));
    assert(throws({ c.get("http://127.0.0.1/\0x"); }));
    assert(throws({ c.get("http://127.0.0.1:1/", [ClientHeader("Bad Name", "v")]); }));
    c.close();
    c.close();
    assert(throws({ c.timeout(1); }));

    auto h = Http3Client.create("127.0.0.1", 1);
    h.insecure(true).timeout(300).connectTimeout(300).zeroRtt(false).retries(0).datagrams(true);
    assert(throws({ h.caBundle("/nonexistent/ca.pem"); }));
    assert(h.datagramStats.queueDepth == 0);
    ubyte[] d;
    assert(!h.recvDatagram(d));
    assert(!h.sendDatagram("x")); // no connection yet
    assert(throws({ h.get("/"); })); // nothing listens on UDP port 1
    // The channel mode needs WebTransport client support in the CWIST build.
    try
    {
        h.datagramChannel(true);
        h.datagramChannel(false);
    }
    catch (CwistException)
    {
    }
    h.datagrams(false);
    h.close();
    h.close();
    assert(throws({ h.poll(1); }));
}
