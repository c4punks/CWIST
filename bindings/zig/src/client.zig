//! Outbound clients and the reverse proxy: the libcurl HTTP/1.1 and HTTP/2
//! client, the QUIC HTTP/3 client, proxy rules and TLS listener counters.

const std = @import("std");
const support = @import("support.zig");
const root = @import("cwist.zig");
const http = @import("http.zig");

const c = support.c;
const Error = root.Error;
const z = support.z;
const zOpt = support.zOpt;
const consume = support.consume;

fn methodToC(method: root.Method) Error!c.cwist_http_method_t {
    return method.toC() orelse error.Config;
}

fn headPtr(headers: ?*const http.HeaderList) [*c]c.cwist_http_header_node {
    return if (headers) |h| h.head else null;
}

/// HTTP/1.1 and HTTP/2 client (libcurl), synchronous.
///
/// One client keeps one connection pool and reuses connections and TLS
/// sessions. Requests on one client are serialized by CWIST, so a client
/// may be shared between threads; use one client per thread for parallel
/// transfers. No cookie jar is kept.
pub const HttpClient = struct {
    raw: *c.cwist_http_client,

    pub fn init() Error!HttpClient {
        return .{ .raw = c.cwist_http_client_create() orelse return error.NoMemory };
    }

    pub fn deinit(self: HttpClient) void {
        c.cwist_http_client_destroy(self.raw);
    }

    /// Follow redirects (default on). Requests with custom headers are
    /// never redirected, so credentials do not reach another origin.
    pub fn setFollowRedirects(self: HttpClient, follow: bool) void {
        c.cwist_http_client_set_follow_redirects(self.raw, @intFromBool(follow));
    }

    /// Whole-request timeout; 0 disables it (default 30000).
    pub fn setTimeoutMs(self: HttpClient, timeout_ms: u31) void {
        c.cwist_http_client_set_timeout_ms(self.raw, timeout_ms);
    }

    /// TCP/TLS connect timeout in milliseconds; 0 disables it.
    pub fn setConnectTimeoutMs(self: HttpClient, timeout_ms: u31) void {
        c.cwist_http_client_set_connect_timeout_ms(self.raw, timeout_ms);
    }

    /// Configures a client TLS certificate and private key (mTLS) in PEM
    /// format; pass null for both to clear.
    pub fn setClientCert(self: HttpClient, cert_path: ?[:0]const u8, key_path: ?[:0]const u8) Error!void {
        if (!consume(c.cwist_http_client_set_client_cert(self.raw, try zOpt(cert_path), try zOpt(key_path)))) return error.Config;
    }

    /// Sets an HTTP/HTTPS/SOCKS proxy URL; null clears the proxy.
    pub fn setProxy(self: HttpClient, proxy_url: ?[:0]const u8) Error!void {
        if (!consume(c.cwist_http_client_set_proxy(self.raw, try zOpt(proxy_url)))) return error.Config;
    }

    /// Allows `file://` URLs below `root_dir`; null refuses them again
    /// (the default).
    pub fn setFileRoot(self: HttpClient, root_dir: ?[:0]const u8) Error!void {
        if (c.cwist_http_client_set_file_root(self.raw, try zOpt(root_dir)) != 0) return error.Config;
    }

    /// PEM CA bundle for TLS verification; null uses the system default.
    pub fn setCaBundle(self: HttpClient, path: ?[:0]const u8) Error!void {
        c.cwist_http_client_set_ca_bundle(self.raw, try zOpt(path));
    }

    /// Caches Alt-Svc answers so later requests may move to HTTP/3.
    pub fn enableAltSvc(self: HttpClient, enabled: bool) void {
        c.cwist_http_client_enable_altsvc(self.raw, @intFromBool(enabled));
    }

    /// File that keeps the Alt-Svc cache across restarts; null keeps it
    /// in memory.
    pub fn setAltSvcDb(self: HttpClient, path: ?[:0]const u8) Error!void {
        c.cwist_http_client_set_altsvc_db(self.raw, try zOpt(path));
    }

    /// Performs one request and returns the response, owned by the
    /// caller. `headers` is borrowed. `error.Rejected` when the transfer
    /// failed (connection, TLS, timeout); an HTTP error status is a
    /// normal response.
    pub fn request(
        self: HttpClient,
        url: [:0]const u8,
        method: root.Method,
        headers: ?*const http.HeaderList,
        body: []const u8,
    ) Error!root.OwnedResponse {
        var out: [*c]c.cwist_http_response = null;
        const body_ptr: [*c]const u8 = if (body.len == 0) null else body.ptr;
        const ok = consume(c.cwist_http_client_request(self.raw, try z(url), try methodToC(method), headPtr(headers), body_ptr, body.len, &out));
        if (!ok) {
            if (out != null) c.cwist_http_response_destroy(out);
            return error.Rejected;
        }
        if (out == null) return error.Rejected;
        return .{ .raw = out };
    }

    pub fn get(self: HttpClient, url: [:0]const u8) Error!root.OwnedResponse {
        return self.request(url, .get, null, "");
    }
};

/// HTTP/3 client over QUIC, synchronous. One client talks to one server
/// (`setServer`). Not thread safe: use a client from one thread at a
/// time.
pub const Http3Client = struct {
    raw: *c.cwist_http3_client,

    pub const DatagramStats = struct {
        enqueued: u64,
        dequeued: u64,
        dropped_full: u64,
        dropped_alloc: u64,
        queue_depth: usize,
    };

    pub fn init() Error!Http3Client {
        return .{ .raw = c.cwist_http3_client_create() orelse return error.NoMemory };
    }

    pub fn deinit(self: Http3Client) void {
        c.cwist_http3_client_destroy(self.raw);
    }

    /// The server for later requests; `host` is also the SNI name.
    pub fn setServer(self: Http3Client, host: [:0]const u8, port: u16) Error!void {
        if (c.cwist_http3_client_set_server(self.raw, try z(host), port) != 0) return error.Config;
    }

    /// PEM CA bundle; null reloads the system trust store. Verification
    /// stays on either way.
    pub fn setCaBundle(self: Http3Client, path: ?[:0]const u8) Error!void {
        if (c.cwist_http3_client_set_ca_bundle(self.raw, try zOpt(path)) != 0) return error.Config;
    }

    /// Turns certificate verification off (any certificate is trusted)
    /// or back on. For development setups with self-signed certificates.
    pub fn setInsecure(self: Http3Client, insecure: bool) void {
        c.cwist_http3_client_set_insecure(self.raw, @intFromBool(insecure));
    }

    /// Request timeout; 0 selects the default (30000).
    pub fn setTimeoutMs(self: Http3Client, timeout_ms: u31) void {
        c.cwist_http3_client_set_timeout_ms(self.raw, timeout_ms);
    }

    pub fn setConnTimeoutMs(self: Http3Client, timeout_ms: u31) void {
        c.cwist_http3_client_set_conn_timeout_ms(self.raw, timeout_ms);
    }

    /// Retries after a timeout or a lost connection (default 0).
    pub fn setMaxRetries(self: Http3Client, max_retries: u31) void {
        c.cwist_http3_client_set_max_retries(self.raw, max_retries);
    }

    pub fn setRetryDelayMs(self: Http3Client, delay_ms: u31) void {
        c.cwist_http3_client_set_retry_delay_ms(self.raw, delay_ms);
    }

    /// 0-RTT resumption: with a session ticket, data goes out in the
    /// first flight.
    pub fn enable0Rtt(self: Http3Client, enabled: bool) void {
        c.cwist_http3_client_enable_0rtt(self.raw, @intFromBool(enabled));
    }

    /// QUIC datagrams (RFC 9221). Configure before the first connection;
    /// `error.Config` when a connection is already active or the engine
    /// cannot be rebuilt.
    pub fn enableDatagrams(self: Http3Client, enabled: bool) Error!void {
        if (!consume(c.cwist_http3_client_enable_datagrams_checked(self.raw, @intFromBool(enabled)))) return error.Config;
    }

    /// `enableDatagrams` without a result, as the C function of that name.
    pub fn enableDatagramsUnchecked(self: Http3Client, enabled: bool) void {
        c.cwist_http3_client_enable_datagrams(self.raw, @intFromBool(enabled));
    }

    /// Raw datagrams next to HTTP Datagrams on one connection (see the C
    /// documentation of `cwist_http3_client_enable_datagram_channel`).
    pub fn enableDatagramChannel(self: Http3Client, enabled: bool) Error!void {
        if (!consume(c.cwist_http3_client_enable_datagram_channel_checked(self.raw, @intFromBool(enabled)))) return error.Config;
    }

    /// `enableDatagramChannel` through the C function that reports only
    /// success or failure.
    pub fn enableDatagramChannelPlain(self: Http3Client, enabled: bool) Error!void {
        if (c.cwist_http3_client_enable_datagram_channel(self.raw, @intFromBool(enabled)) != 0) return error.Config;
    }

    /// Progresses the client's UDP and QUIC state machine, waiting up to
    /// `timeout_ms` (clamped to at least 1 ms by the C implementation) for a
    /// packet. Required to drive raw QUIC datagrams between requests.
    pub fn poll(self: Http3Client, timeout_ms: u31) Error!void {
        if (c.cwist_webtransport_client_poll(self.raw, timeout_ms) != 0) return error.Rejected;
    }

    /// Sends one unreliable datagram on the current connection.
    pub fn sendDatagram(self: Http3Client, data: []const u8) Error!void {
        if (c.cwist_http3_client_send_datagram(self.raw, data.ptr, data.len) != 0) return error.Rejected;
    }

    /// Takes one received datagram into `buf`; null when none is queued.
    pub fn recvDatagram(self: Http3Client, buf: []u8) ?[]u8 {
        const n = c.cwist_http3_client_recv_datagram(self.raw, buf.ptr, buf.len);
        if (n < 0) return null;
        return buf[0..@intCast(n)];
    }

    pub fn datagramStats(self: Http3Client) DatagramStats {
        var s: c.cwist_http3_datagram_stats = std.mem.zeroes(c.cwist_http3_datagram_stats);
        c.cwist_http3_client_get_datagram_stats(self.raw, &s);
        return .{ .enqueued = s.enqueued, .dequeued = s.dequeued, .dropped_full = s.dropped_full, .dropped_alloc = s.dropped_alloc, .queue_depth = s.queue_depth };
    }

    /// Performs one request for `path` on the configured server and
    /// returns the response, owned by the caller. `headers` is borrowed.
    pub fn request(
        self: Http3Client,
        path: [:0]const u8,
        method: root.Method,
        headers: ?*const http.HeaderList,
        body: []const u8,
    ) Error!root.OwnedResponse {
        var out: [*c]c.cwist_http_response = null;
        const body_ptr: [*c]const u8 = if (body.len == 0) null else body.ptr;
        const ok = consume(c.cwist_http3_client_request(self.raw, try z(path), try methodToC(method), headPtr(headers), body_ptr, body.len, &out));
        if (!ok) {
            if (out != null) c.cwist_http_response_destroy(out);
            return error.Rejected;
        }
        if (out == null) return error.Rejected;
        return .{ .raw = out };
    }
};

/// The reverse proxy. Rules and settings are process-wide: register
/// them, then `listen` serves every origin port until `cwist.shutdown()`.
/// Change rules and settings only while `listen` is not running.
pub const proxy = struct {
    /// Settings read by `listen`. Fields left null or zero keep the C
    /// defaults. The strings are borrowed and must stay valid while
    /// `listen` runs.
    pub const Settings = struct {
        h2: bool = false,
        h3: bool = false,
        http_auto_promote: bool = false,
        cert_path: ?[:0]const u8 = null,
        key_path: ?[:0]const u8 = null,
        preserve_host: bool = false,
        connect_timeout_ms: ?u31 = null,
        timeout_ms: ?u31 = null,
        max_response_bytes: ?usize = null,
        workers: ?usize = null,
        tls_auto_promote: bool = false,
        upstream_ca_path: ?[:0]const u8 = null,
    };

    /// Applies `settings` to the process-wide configuration.
    pub fn configure(settings: Settings) Error!void {
        const cert = try zOpt(settings.cert_path);
        const key = try zOpt(settings.key_path);
        const ca = try zOpt(settings.upstream_ca_path);
        const cfg = &c.cwist_proxy;
        cfg.h2_enabled = settings.h2;
        cfg.h3_enabled = settings.h3;
        cfg.http_auto_promote = settings.http_auto_promote;
        cfg.cert_path = cert;
        cfg.key_path = key;
        cfg.preserve_host = settings.preserve_host;
        if (settings.connect_timeout_ms) |v| cfg.connect_timeout_ms = v;
        if (settings.timeout_ms) |v| cfg.timeout_ms = v;
        if (settings.max_response_bytes) |v| cfg.max_response_bytes = v;
        if (settings.workers) |v| cfg.workers = v;
        cfg.tls_auto_promote = settings.tls_auto_promote;
        cfg.upstream_ca_path = ca;
    }

    /// Forwards `origin` + `origin_route` to `target` + `target_route`
    /// (for example "http://api.example.com:8080", "/api",
    /// "http://127.0.0.1:3000", "/v1"). The strings are copied.
    pub fn route(origin: [:0]const u8, origin_route: [:0]const u8, target: [:0]const u8, target_route: [:0]const u8) Error!void {
        if (!consume(c.cwist_proxy_route(try z(origin), try z(origin_route), try z(target), try z(target_route)))) return error.Config;
    }

    /// Forwards every Host and path on `origin_port` to
    /// 127.0.0.1:`target_port`.
    pub fn portForward(origin_port: u16, target_port: u16) Error!void {
        if (!consume(c.cwist_proxy_port_forward(origin_port, target_port))) return error.Config;
    }

    /// Relays raw TCP from `origin_port` to the upstream.
    pub fn tcpForward(origin_port: u16, target_host: [:0]const u8, target_port: u16) Error!void {
        if (!consume(c.cwist_proxy_tcp_forward(origin_port, try z(target_host), target_port))) return error.Config;
    }

    /// Relays UDP datagrams from `origin_port` to the upstream.
    pub fn udpForward(origin_port: u16, target_host: [:0]const u8, target_port: u16) Error!void {
        if (!consume(c.cwist_proxy_udp_forward(origin_port, try z(target_host), target_port))) return error.Config;
    }

    /// Serves every registered origin port; blocks until shutdown. The
    /// HTTP ports are served like `cwist_app_listen`, which forks
    /// `CWIST_WORKERS` processes when that is above 1.
    pub fn listen() Error!void {
        if (c.cwist_proxy_listen() != 0) return error.Listen;
    }

    /// Drops every rule and restores the default settings. Not while
    /// `listen` runs.
    pub fn reset() void {
        c.cwist_proxy_reset();
    }
};

/// Process-wide counters of the TLS listeners.
pub const tls = struct {
    pub const Stats = struct {
        handshakes_total: u64,
        handshakes_resumed: u64,
        handshakes_tls12: u64,
        handshakes_tls13: u64,
        pending_handshakes: u64,
        connections_active: u64,
        ciphers_aes128_gcm: u64,
        ciphers_aes256_gcm: u64,
        ciphers_chacha20: u64,
        ciphers_other: u64,
    };

    fn count(v: c_long) u64 {
        return if (v < 0) 0 else @intCast(v);
    }

    /// A snapshot; each counter is read on its own. Thread safe.
    pub fn stats() Stats {
        return .{
            .handshakes_total = count(c.cwist_https_tls_handshakes_total()),
            .handshakes_resumed = count(c.cwist_https_tls_handshakes_resumed_total()),
            .handshakes_tls12 = count(c.cwist_https_tls_handshakes_tls12_total()),
            .handshakes_tls13 = count(c.cwist_https_tls_handshakes_tls13_total()),
            .pending_handshakes = count(c.cwist_https_pending_handshakes()),
            .connections_active = count(c.cwist_https_tls_connections_active()),
            .ciphers_aes128_gcm = count(c.cwist_https_tls_ciphers_aes128_gcm_total()),
            .ciphers_aes256_gcm = count(c.cwist_https_tls_ciphers_aes256_gcm_total()),
            .ciphers_chacha20 = count(c.cwist_https_tls_ciphers_chacha20_total()),
            .ciphers_other = count(c.cwist_https_tls_ciphers_other_total()),
        };
    }

    /// How long an idle keep-alive TLS connection is kept, in
    /// milliseconds (`CWIST_HTTPS_IDLE_TIMEOUT_MS`).
    pub fn idleTimeoutMs() u64 {
        return c.cwist_https_idle_timeout_ms();
    }

    /// Protocol selected by ALPN on an established TLS connection.
    pub const Protocol = enum {
        none,
        http11,
        http2,
        http3,
    };

    /// Standalone HTTPS/TLS server context on caller-managed sockets.
    pub const Context = struct {
        raw: *c.cwist_https_context,

        /// Initializes a TLS context from PEM certificate and private key files.
        pub fn init(cert_path: [:0]const u8, key_path: [:0]const u8) Error!Context {
            var out: [*c]c.cwist_https_context = null;
            if (!consume(c.cwist_https_init_context(&out, try z(cert_path), try z(key_path)))) return error.Config;
            if (out == null) return error.NoMemory;
            return .{ .raw = out };
        }

        /// Initializes a TLS context with explicit HTTP/2 and HTTP/3 ALPN options.
        pub fn initWithOptions(
            cert_path: [:0]const u8,
            key_path: [:0]const u8,
            enable_http2: bool,
            enable_http3: bool,
            app: ?*root.App,
        ) Error!Context {
            var opts: c.cwist_https_options = .{
                .enable_http2 = enable_http2,
                .enable_http3 = enable_http3,
            };
            var out: [*c]c.cwist_https_context = null;
            const app_ptr: [*c]c.cwist_app = if (app) |a| a.raw else null;
            if (!consume(c.cwist_https_init_context_with_options(&out, try z(cert_path), try z(key_path), &opts, app_ptr))) return error.Config;
            if (out == null) return error.NoMemory;
            return .{ .raw = out };
        }

        pub fn deinit(self: Context) void {
            c.cwist_https_destroy_context(self.raw);
        }

        /// Hot-reloads the certificate chain and private key of this context.
        pub fn reload(self: Context, cert_path: [:0]const u8, key_path: [:0]const u8, app: ?*root.App) Error!void {
            const app_ptr: [*c]c.cwist_app = if (app) |a| a.raw else null;
            if (!consume(c.cwist_https_reload_context(self.raw, try z(cert_path), try z(key_path), app_ptr))) return error.Config;
        }

        /// Performs the TLS handshake on an accepted TCP socket `client_fd`.
        pub fn accept(self: Context, client_fd: c_int) Error!Connection {
            var out: [*c]c.cwist_https_connection = null;
            if (!consume(c.cwist_https_accept(self.raw, client_fd, &out))) return error.Rejected;
            if (out == null) return error.NoMemory;
            return .{ .raw = out };
        }
    };

    /// An accepted standalone HTTPS/TLS connection.
    pub const Connection = struct {
        raw: *c.cwist_https_connection,

        pub fn close(self: Connection) void {
            c.cwist_https_close_connection(self.raw);
        }

        pub fn isIdle(self: Connection) bool {
            return c.cwist_https_conn_idle(self.raw);
        }

        pub fn usesHttp2(self: Connection) bool {
            return c.cwist_https_connection_uses_http2(self.raw);
        }

        pub fn protocol(self: Connection) Protocol {
            return switch (c.cwist_https_connection_protocol(self.raw)) {
                c.CWIST_HTTPS_PROTOCOL_HTTP11 => .http11,
                c.CWIST_HTTPS_PROTOCOL_HTTP2 => .http2,
                c.CWIST_HTTPS_PROTOCOL_HTTP3 => .http3,
                else => .none,
            };
        }

        pub fn receiveRequest(self: Connection) ?http.OwnedRequest {
            const raw = c.cwist_https_receive_request(self.raw);
            if (raw == null) return null;
            return .{ .raw = raw };
        }

        pub fn sendResponse(self: Connection, res: root.Response) Error!void {
            if (!consume(c.cwist_https_send_response(self.raw, res.raw))) return error.Rejected;
        }

        pub fn sendResponseHead(self: Connection, res: root.Response) Error!void {
            if (!consume(c.cwist_https_send_response_head(self.raw, res.raw))) return error.Rejected;
        }

        /// Serves an HTTP/2 connection that negotiated `h2` over TLS.
        pub fn serveHttp2(self: Connection, context: anytype, comptime handler: anytype) Error!void {
            const ContextType = @TypeOf(context);
            support.checkContext(ContextType);
            const T = struct {
                fn call(user: ?*anyopaque, req_raw: [*c]c.cwist_http_request, res_raw: [*c]c.cwist_http_response) callconv(.c) void {
                    if (req_raw == null or res_raw == null) return;
                    const req: root.Request = .{ .raw = req_raw };
                    const res: root.Response = .{ .raw = res_raw };
                    if (!support.succeeded(handler(support.ctxCast(ContextType, user), req, res)) and !res.isDeferred()) {
                        res.setStatus(500);
                    }
                }
            };
            if (!consume(c.cwist_http2_serve_connection(self.raw, support.ctxPtr(context), &T.call))) return error.Rejected;
        }
    };
};
