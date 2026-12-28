//! Zig API for CWIST, on top of the C API translated from its headers
//! (`c`, see src/cwist.h).
//!
//! ```zig
//! var app = try cwist.App.init();
//! defer app.deinit();
//! try app.get("/users/:id", {}, struct {
//!     fn handle(_: void, req: cwist.Request, res: cwist.Response) void {
//!         res.setBody(req.param("id") orelse "?") catch {};
//!     }
//! }.handle);
//! try app.listen(8080);
//! ```
//!
//! Lifetimes: a `Request` and a `Response` are views of CWIST's objects for
//! one handler call. Slices they return point into CWIST's memory and must
//! not be kept after the handler returns; copy what has to outlive it.
//!
//! Threads: CWIST runs handlers on its worker threads, several at once, so a
//! handler's context must be safe to use from any thread.
//!
//! Errors: a handler returns `void` or `!void`. When it returns an error,
//! the response becomes 500 Internal Server Error. A panic in a handler
//! aborts the process (Zig does not unwind), so nothing can escape into C.
//!
//! Contexts: `context` is a pointer (or `{}`) that CWIST passes back to the
//! handler. It is borrowed and must outlive the app, unless the registration
//! takes a `deinit_fn`: then the app owns it and calls `deinit_fn(context)`
//! exactly once, when the app is destroyed, when the registration is replaced,
//! or when it fails.

const std = @import("std");

const support = @import("support.zig");

/// The raw C API, for anything this module does not wrap.
pub const c = support.c;

pub const http = @import("http.zig");
pub const web = @import("web.zig");
pub const html = @import("html.zig");
pub const json = @import("json.zig");
pub const realtime = @import("realtime.zig");
pub const client = @import("client.zig");
pub const grpc = @import("grpc.zig");
pub const data = @import("data.zig");
pub const css = @import("css.zig");
pub const validation = @import("validation.zig");
pub const security = @import("security.zig");
pub const sys = @import("sys.zig");
pub const template = validation.template;
pub const jwt = security.jwt;
pub const seq = security.seq;
pub const seq_auth = security.seq_auth;
pub const siphash = security.siphash;
pub const CwistBytes = support.CwistBytes;
pub const Http3Context = realtime.Http3Context;
pub const Http3Conn = realtime.Http3Conn;

pub const SString = http.SString;
pub const CwistString = http.CwistString;
pub const Arena = http.Arena;
pub const QueryMap = http.QueryMap;
pub const Cookies = http.Cookies;
pub const CookieOptions = http.CookieOptions;
pub const SameSite = http.SameSite;
pub const Multipart = http.Multipart;
pub const JsonBuilder = http.JsonBuilder;
pub const HeaderList = http.HeaderList;
pub const OwnedRequest = http.OwnedRequest;
pub const SseEvent = http.SseEvent;
pub const SseStream = http.SseStream;
pub const Json = json.Json;
pub const JsonValue = json.Value;
pub const AsyncWebSocket = realtime.AsyncWebSocket;
pub const OwnedWebSocket = realtime.OwnedWebSocket;
pub const Reactor = realtime.Reactor;
pub const graphql = realtime.graphql;
pub const livemsg = realtime.livemsg;
pub const webrtc = realtime.webrtc;
pub const HttpClient = client.HttpClient;
pub const Http3Client = client.Http3Client;
pub const proxy = client.proxy;
pub const tls = client.tls;
pub const Db = data.Db;
pub const DbPool = data.DbPool;
pub const Orm = data.Orm;
pub const Pg = data.Pg;
pub const PgPool = data.PgPool;
pub const MySql = data.MySql;
pub const MySqlPool = data.MySqlPool;
pub const Redis = data.Redis;
pub const RedisPool = data.RedisPool;
pub const RedisReply = data.RedisReply;
pub const Nats = data.Nats;
pub const JobQueue = data.JobQueue;
pub const Scheduler = data.Scheduler;
pub const Element = html.Element;
pub const Component = html.Component;

const consume = support.consume;
const sstringBytes = support.sstringBytes;
const cString = support.cString;
const checkContext = support.checkContext;
const ctxPtr = support.ctxPtr;
const z = support.z;
const zOpt = support.zOpt;

/// The C functions with `_Atomic` parameters, which translate-c leaves out
/// of `c` (see src/c_atomic.zig).
pub const c_atomic = @import("c_atomic.zig");

pub const Error = error{
    /// `cwist_app_create()` failed (out of memory).
    AppCreate,
    /// CWIST rejected a route registration.
    Route,
    /// CWIST rejected a middleware registration.
    Middleware,
    /// CWIST rejected a response header, for example one containing CR or LF.
    Header,
    /// CWIST could not store a response body (out of memory).
    Body,
    /// In-memory dispatch failed: the request was malformed or the response
    /// could not be serialized.
    Dispatch,
    /// The server could not start, for example because the port is in use.
    Listen,
    /// The response was deferred to an `AsyncResponse` and can no longer be modified.
    Deferred,
    /// CWIST rejected a configuration call: a TLS certificate or key that
    /// cannot be loaded, a static directory, a WebSocket policy for a path
    /// that is not a WebSocket route, or an out-of-memory copy.
    Config,
    /// A string argument holds a NUL byte before its end; C would read a
    /// shorter string, so the call is refused.
    InteriorNul,
    /// CWIST could not allocate memory.
    NoMemory,
    /// CWIST reported a failure, for example malformed input.
    Rejected,
    /// The output buffer passed in is too small.
    BufferTooSmall,
    /// A non-blocking send was refused because the peer is not draining
    /// its queue.
    Backpressure,
    /// The connection, stream or handle is closed.
    Closed,
};

/// HTTP request method.
pub const Method = enum {
    get,
    post,
    put,
    delete,
    patch,
    head,
    options,
    connect,
    unknown,

    pub fn fromC(m: c.cwist_http_method_t) Method {
        return switch (m) {
            c.CWIST_HTTP_GET => .get,
            c.CWIST_HTTP_POST => .post,
            c.CWIST_HTTP_PUT => .put,
            c.CWIST_HTTP_DELETE => .delete,
            c.CWIST_HTTP_PATCH => .patch,
            c.CWIST_HTTP_HEAD => .head,
            c.CWIST_HTTP_OPTIONS => .options,
            c.CWIST_HTTP_CONNECT => .connect,
            else => .unknown,
        };
    }

    pub fn toC(self: Method) ?c.cwist_http_method_t {
        return switch (self) {
            .get => c.CWIST_HTTP_GET,
            .post => c.CWIST_HTTP_POST,
            .put => c.CWIST_HTTP_PUT,
            .delete => c.CWIST_HTTP_DELETE,
            .patch => c.CWIST_HTTP_PATCH,
            .head => c.CWIST_HTTP_HEAD,
            .options => c.CWIST_HTTP_OPTIONS,
            .connect => c.CWIST_HTTP_CONNECT,
            .unknown => null,
        };
    }
};

/// Access-log output format.
pub const LogFormat = enum {
    common,
    combined,
    json,

    fn toC(self: LogFormat) c.cwist_log_format_t {
        return switch (self) {
            .common => c.CWIST_LOG_COMMON,
            .combined => c.CWIST_LOG_COMBINED,
            .json => c.CWIST_LOG_JSON,
        };
    }
};

/// Built-in middleware representation.
///
/// A value from a factory that allocates per-registration state (see
/// `middleware.compressWith`) owns that state until it is registered:
/// register it exactly once.
pub const BuiltinMiddleware = struct {
    func: c.cwist_middleware_func,
    func_ex: c.cwist_middleware_func_ex = null,
    user_ctx: ?*anyopaque = null,
    destroy: c.cwist_middleware_ctx_destroy_func = null,
};

/// Built-in middleware factories.
pub const middleware = struct {
    /// 0: not registered, 1: a thread is registering, 2: registered.
    var backends_state: std.atomic.Value(u8) = .init(0);

    fn registerBackendsOnce() void {
        if (backends_state.load(.acquire) == 2) return;
        if (backends_state.cmpxchgStrong(0, 1, .acq_rel, .acquire) == null) {
            c.cwist_compress_register_backend(c.cwist_compress_backend_gzip());
            c.cwist_compress_register_backend(c.cwist_compress_backend_deflate());
            c.cwist_compress_register_backend(c.cwist_compress_backend_brotli());
            c.cwist_compress_register_backend(c.cwist_compress_backend_zstd());
            backends_state.store(2, .release);
            return;
        }
        while (backends_state.load(.acquire) != 2) std.atomic.spinLoopHint();
    }

    /// Request ID middleware (sets X-Request-Id header).
    /// An interior NUL in `header_name` yields a null middleware that
    /// `App.useBuiltinMiddleware` refuses.
    pub fn requestId(header_name: ?[:0]const u8) BuiltinMiddleware {
        const ptr = zOpt(header_name) catch return .{ .func = null };
        return .{ .func = c.cwist_mw_request_id(ptr) };
    }

    /// Access-log middleware.
    pub fn accessLog(format: LogFormat) BuiltinMiddleware {
        return .{ .func = c.cwist_mw_access_log(format.toC()) };
    }

    /// Fixed-window per-IP rate limiter.
    pub fn rateLimitIp(requests_per_minute: i32) BuiltinMiddleware {
        return .{ .func = c.cwist_mw_rate_limit_ip(requests_per_minute) };
    }

    pub const RedisRateLimit = struct {
        /// Borrowed; must outlive every request the middleware serves.
        pool: data.RedisPool,
        requests_per_minute: u31,
        /// Null uses "cwist:rl:". At most 128 bytes; copied.
        key_prefix: ?[:0]const u8 = null,
        /// Redis I/O budget per request; 0 selects 50 ms.
        timeout_ms: u32 = 0,
        /// Answer 503 when Redis fails instead of letting requests pass.
        fail_closed: bool = false,
    };

    /// Per-IP rate limiter whose counters live in Redis, shared by every
    /// server process. An invalid configuration yields a middleware that
    /// `App.useBuiltinMiddleware` refuses.
    pub fn rateLimitIpRedis(cfg: RedisRateLimit) BuiltinMiddleware {
        const prefix: [*c]const u8 = if (cfg.key_prefix) |p| (if (support.hasNul(p)) return .{ .func = null } else p.ptr) else null;
        const raw: c.cwist_rate_limit_redis_cfg_t = .{
            .pool = cfg.pool.raw,
            .requests_per_minute = cfg.requests_per_minute,
            .key_prefix = prefix,
            .timeout_ms = cfg.timeout_ms,
            .fail_closed = cfg.fail_closed,
        };
        return .{ .func = c.cwist_mw_rate_limit_ip_redis(&raw) };
    }

    /// Prometheus metrics collector middleware.
    pub fn metrics() BuiltinMiddleware {
        return .{ .func = c.cwist_mw_metrics() };
    }

    /// Same-origin-only CORS middleware with no cross-origin access by default.
    pub fn cors() BuiltinMiddleware {
        return .{ .func = c.cwist_mw_cors() };
    }

    /// CORS middleware with one exact allowed Origin, or "*" for public resources.
    pub fn corsAllowOrigin(origin: [:0]const u8) Error!BuiltinMiddleware {
        const func = c.cwist_mw_cors_allow_origin(try z(origin));
        if (func == null) return error.Middleware;
        return .{ .func = func };
    }

    /// Configuration for `middleware.corsConfig`.
    pub const CorsConfig = struct {
        /// Allowed origins (non-empty; at most 64). `"*"` is rejected when
        /// `allow_credentials` is true.
        allowed_origins: []const [:0]const u8,
        allow_credentials: bool = false,
        /// Optional `Access-Control-Allow-Methods` value; null uses defaults.
        allowed_methods: ?[:0]const u8 = null,
        /// Optional `Access-Control-Allow-Headers` value; null uses defaults.
        allowed_headers: ?[:0]const u8 = null,
        /// Preflight cache lifetime in seconds; null selects 86400.
        max_age_seconds: ?u31 = null,
    };

    /// CORS middleware with an explicit origin allowlist, credentials flag,
    /// allowed methods/headers and preflight max-age.
    pub fn corsConfig(config: CorsConfig) Error!BuiltinMiddleware {
        var origins: [64][*c]const u8 = undefined;
        if (config.allowed_origins.len == 0 or config.allowed_origins.len > origins.len) return error.Middleware;
        for (config.allowed_origins, 0..) |origin, i| origins[i] = try z(origin);
        const max_age: c_int = if (config.max_age_seconds) |s| s else -1;
        const func = c.cwist_mw_cors_config(
            &origins,
            config.allowed_origins.len,
            config.allow_credentials,
            try zOpt(config.allowed_methods),
            try zOpt(config.allowed_headers),
            max_age,
        );
        if (func == null) return error.Middleware;
        return .{ .func = func };
    }

    /// JWT bearer-token authentication middleware.
    ///
    /// CWIST copies the secret (since 4.5.1), so the caller's slice only
    /// has to live for this call. Create the middleware once, not per
    /// request.
    pub fn jwtAuth(secret: [:0]const u8) Error!BuiltinMiddleware {
        if (support.hasNul(secret)) return error.Middleware;
        const func = c.cwist_mw_jwt_auth(secret.ptr);
        if (func == null) return error.Middleware;
        return .{ .func = func };
    }

    /// Response compression middleware. Registers backend compression algorithms.
    /// The backends are registered once per process, also when several
    /// threads call this at the same time.
    pub fn compress(min_body_size: usize) BuiltinMiddleware {
        registerBackendsOnce();
        return .{ .func = c.cwist_mw_compress(min_body_size) };
    }

    /// Response compression with its own size threshold per registration
    /// (`compress` shares one threshold between all registrations).
    pub fn compressWith(min_body_size: usize) Error!BuiltinMiddleware {
        registerBackendsOnce();
        var ctx: ?*anyopaque = null;
        var destroy: c.cwist_middleware_ctx_destroy_func = null;
        const func = c.cwist_mw_compress_ex(min_body_size, &ctx, &destroy);
        if (func == null) return error.Middleware;
        return .{ .func = null, .func_ex = func, .user_ctx = ctx, .destroy = destroy };
    }

    /// Forgets the registered compression backends; the next `compress`
    /// or `compressWith` registers the built-in ones again.
    pub fn resetCompressionBackends() void {
        c.cwist_compress_unregister_all();
        backends_state.store(0, .release);
    }

    /// CSRF protection (double-submit cookie). Tokens are signed with the
    /// app's session secret; create this before the server starts.
    pub fn csrf(app: *App) Error!BuiltinMiddleware {
        const func = c.cwist_mw_csrf(app.raw);
        if (func == null) return error.Middleware;
        return .{ .func = func };
    }

    /// Signature-based request screening; a rejected request gets 400. A
    /// best-effort tripwire, not a security boundary.
    pub fn wafLite() BuiltinMiddleware {
        return .{ .func = c.cwist_mw_waf_lite() };
    }

    /// Loads the signed session cookie before the handler and commits it
    /// afterwards; read it with `Request.session`.
    pub fn session(app: *App) Error!BuiltinMiddleware {
        const func = c.cwist_mw_session(app.raw);
        if (func == null) return error.Middleware;
        return .{ .func = func };
    }

    /// OpenTelemetry tracing: one SERVER span per request, exported as
    /// OTLP/HTTP JSON from a background thread. One exporter per process:
    /// the first call fixes the configuration.
    pub fn otelTrace(config: web.OtelConfig) Error!BuiltinMiddleware {
        const cfg = try config.toC();
        const func = c.cwist_mw_otel_trace(&cfg);
        if (func == null) return error.Middleware;
        return .{ .func = func };
    }

    /// Configures a custom HTTP header attached to OTLP/HTTP trace exports
    /// (for example `Authorization`). Passing null for `value` removes any
    /// previously configured header with `name`.
    pub fn otelSetHeader(name: [:0]const u8, value: ?[:0]const u8) Error!void {
        if (!consume(c.cwist_otel_set_header(try z(name), try zOpt(value)))) return error.Header;
    }

    /// Clears the process-local table of `rateLimitIp`.
    pub fn rateLimitReset() void {
        c.cwist_mw_rate_limit_reset();
    }
};

/// Token passed to a middleware to proceed to the next middleware or route handler.
pub const Next = struct {
    raw_req: [*c]c.cwist_http_request,
    raw_res: [*c]c.cwist_http_response,
    raw_next: c.cwist_handler_func,
    called: bool = false,

    /// Advances the chain. Only the first call takes effect.
    pub fn call(self: *Next) void {
        if (self.called) return;
        self.called = true;
        if (self.raw_next) |f| {
            f(self.raw_req, self.raw_res);
        }
    }
};

/// Tracks whether in-memory dispatch is currently running on this thread.
threadlocal var in_memory_dispatch: bool = false;

/// Marks this thread as running a socketless dispatch (where a response
/// cannot be deferred) and returns the previous state for
/// `leaveInMemoryDispatch`. For the wrapper's own dispatch entry points.
pub fn enterInMemoryDispatch() bool {
    const prev = in_memory_dispatch;
    in_memory_dispatch = true;
    return prev;
}

pub fn leaveInMemoryDispatch(prev: bool) void {
    in_memory_dispatch = prev;
}

/// The request a handler receives; a view for one handler call.
///
/// Every slice returned here is borrowed from the request and valid until
/// the handler returns (for an `OwnedRequest`, until its `deinit`). A
/// request is used by one thread at a time.
pub const Request = struct {
    raw: *c.cwist_http_request,

    /// The request method.
    pub fn method(self: Request) Method {
        return Method.fromC(c.cwist_http_request_method(self.raw));
    }

    /// The request path without the query string, e.g. "/users/7".
    pub fn path(self: Request) []const u8 {
        var len: usize = 0;
        return support.cBytes(c.cwist_http_request_path(self.raw, &len), len) orelse "";
    }

    /// HTTP/2 server push: offers `data` as the response to a GET for
    /// `path` on this request's connection. Only inside a handler serving
    /// an HTTP/2 request whose client accepts push; `error.Rejected`
    /// otherwise. The bytes are copied.
    pub fn pushResource(self: Request, path_in: [:0]const u8, content_type: ?[:0]const u8, payload: []const u8) Error!void {
        const rc = c.cwist_http2_push_resource(self.raw, try support.z(path_in), try support.zOpt(content_type), payload.ptr, payload.len);
        if (rc != 0) return error.Rejected;
    }

    /// HTTP/3 server push of the resource at `path` on this request's
    /// stream. Only inside the handler of a request that arrived over
    /// HTTP/3, on the thread running it, and with push enabled
    /// (`Http3Context.setPushEnabled`) and accepted by the client;
    /// `error.Rejected` otherwise.
    pub fn pushResourceHttp3(self: Request, path_in: [:0]const u8, content_type: ?[:0]const u8) Error!void {
        if (c.cwist_http3_push_resource(self.raw, try support.z(path_in), try support.zOpt(content_type)) != 0) return error.Rejected;
    }

    /// The QUIC connection of the HTTP/3 request being handled, for
    /// `Http3Conn.sendDatagram`. Null outside the handler of an HTTP/3
    /// request. The handle may be kept after the handler returns.
    pub fn http3Conn(self: Request) ?realtime.Http3Conn {
        return .{ .raw = c.cwist_http3_request_conn(self.raw) orelse return null };
    }

    /// The app that is serving this request, as a view: do not `deinit`
    /// it. Null for a request that was not dispatched through an app.
    pub fn app(self: Request) ?App {
        const raw = c.cwist_http_request_app(self.raw);
        return if (raw == null) null else .{ .raw = raw };
    }

    /// The app's shared database connection (`App.useDb`), borrowed. One
    /// connection for every request of the process: handlers on other
    /// threads use the same one.
    pub fn db(self: Request) ?data.Db {
        const raw = c.cwist_http_request_db(self.raw);
        return if (raw == null) null else .{ .raw = raw };
    }

    /// The request body (may contain NUL bytes).
    pub fn body(self: Request) []const u8 {
        var len: usize = 0;
        return support.cBytes(c.cwist_http_request_body(self.raw, &len), len) orelse "";
    }

    /// The raw query string without the `?`, or null when there is none.
    pub fn queryString(self: Request) ?[]const u8 {
        var len: usize = 0;
        const p = c.cwist_http_request_query(self.raw, &len);
        if (p == null) return null;
        return p[0..len];
    }

    /// The protocol version, e.g. "HTTP/1.1".
    pub fn version(self: Request) []const u8 {
        var len: usize = 0;
        const p = c.cwist_http_request_version(self.raw, &len);
        if (p == null) return "";
        return p[0..len];
    }

    /// Calls `visit(context, name, value)` for each request header in
    /// arrival order until it returns false. Returns the number visited.
    pub fn eachHeader(
        self: Request,
        context: anytype,
        comptime visit: fn (@TypeOf(context), []const u8, []const u8) bool,
    ) usize {
        const Context = @TypeOf(context);
        const Visitor = struct {
            fn call(ctx: ?*anyopaque, name: [*c]const u8, name_len: usize, value: [*c]const u8, value_len: usize) callconv(.c) c_int {
                const typed: Context = if (Context == void) {} else @ptrCast(@alignCast(ctx.?));
                return if (visit(typed, name[0..name_len], value[0..value_len])) 0 else 1;
            }
        };
        return c.cwist_http_request_foreach_header(self.raw, &Visitor.call, ctxPtr(context));
    }

    /// The value of a request header (case-insensitive name), if present.
    pub fn header(self: Request, name: [:0]const u8) ?[:0]const u8 {
        if (support.hasNul(name)) return null;
        return cString(c.cwist_http_request_header(self.raw, name.ptr));
    }

    /// A path parameter captured by a `:name` segment of the route.
    pub fn param(self: Request, name: [:0]const u8) ?[:0]const u8 {
        if (support.hasNul(name)) return null;
        return cString(c.cwist_http_request_path_param(self.raw, name.ptr));
    }

    /// A query-string parameter (`?name=value`), percent-decoded.
    pub fn query(self: Request, name: [:0]const u8) ?[:0]const u8 {
        if (support.hasNul(name)) return null;
        return cString(c.cwist_http_request_query_param(self.raw, name.ptr));
    }

    /// All query parameters as a map view, or null when the request has
    /// none. Owned by the request: do not `deinit` it.
    pub fn queryParams(self: Request) ?QueryMap {
        if (self.raw.query_params == null) return null;
        return QueryMap.view(self.raw.query_params);
    }

    /// All path parameters as a map view, or null outside a routed handler.
    pub fn pathParams(self: Request) ?QueryMap {
        if (self.raw.path_params == null) return null;
        return QueryMap.view(self.raw.path_params);
    }

    /// The cookies of the `Cookie` header, parsed into a map the caller
    /// owns (`deinit`).
    pub fn cookies(self: Request) Error!Cookies {
        const map = try QueryMap.init();
        errdefer map.deinit();
        c.cwist_cookie_parse(map.raw, c.cwist_http_request_header(self.raw, "Cookie"));
        return .{ .map = map };
    }

    /// The `multipart/form-data` body, parsed; owned by the caller.
    /// `error.Rejected` when the Content-Type has no boundary or the body
    /// is malformed.
    pub fn multipart(self: Request) Error!Multipart {
        const content_type = c.cwist_http_request_header(self.raw, "Content-Type");
        if (content_type == null) return error.Rejected;
        const boundary = CwistString.take(c.cwist_multipart_extract_boundary(content_type)) orelse return error.Rejected;
        defer boundary.deinit();
        return Multipart.parse(self.body(), boundary.bytes());
    }

    /// The peer address as text (HTTP/1, HTTP/2 and HTTP/3; IPv4-mapped
    /// IPv6 is shown as IPv4). Owned by the caller; null when unknown, as
    /// in in-memory dispatch.
    pub fn clientIp(self: Request) ?SString {
        return SString.take(c.cwist_http_request_client_ip(self.raw));
    }

    /// The claims `middleware.jwtAuth` verified for this request; null
    /// when it was not authenticated. Valid inside the handler.
    pub fn jwtClaims(self: Request) ?security.jwt.RequestClaims {
        return security.jwt.requestClaims(self);
    }

    /// The CSRF token of this request, once `middleware.csrf` has run;
    /// for forms and meta tags.
    pub fn csrfToken(self: Request) ?[:0]const u8 {
        return cString(c.cwist_csrf_token(self.raw));
    }

    /// Rotates the CSRF token for this request and writes the new cookie
    /// to `res`.
    pub fn rotateCsrfToken(self: Request, res: Response) Error!void {
        if (res.isDeferred()) return error.Deferred;
        if (!consume(c.cwist_csrf_rotate_token(self.raw, res.raw))) return error.Rejected;
    }

    /// The trace id (32 hex characters) of the span `middleware.otelTrace`
    /// opened for this request; null outside that middleware.
    pub fn otelTraceId(self: Request) ?[:0]const u8 {
        return cString(c.cwist_mw_otel_get_trace_id(self.raw));
    }

    /// The session `middleware.session` (or `web.Session.start`) attached
    /// to this request.
    pub fn session(self: Request) ?web.Session {
        const raw: ?*c.cwist_session_t = @ptrCast(@alignCast(self.raw.session));
        return if (raw) |r| .{ .raw = r } else null;
    }

    /// The endpoint flags of the route serving this request.
    pub fn endpointOptions(self: Request) RouteOptions {
        const bits = self.raw.endpoint_opts;
        return .{
            .fixed = c.cwist_endpoint_has_extern(bits, c.CWIST_ENDPOINT_FIXED),
            .file = c.cwist_endpoint_has_extern(bits, c.CWIST_ENDPOINT_FILE),
        };
    }

    /// Stores a one-time flash message on the request and, when there is
    /// one, its session, so it survives a redirect.
    pub fn flashSet(self: Request, key: [:0]const u8, value: [:0]const u8) Error!void {
        c.cwist_flash_set(self.raw, try z(key), try z(value));
    }

    /// Reads and consumes a flash message; owned by the caller.
    pub fn flashGet(self: Request, key: [:0]const u8) ?CwistString {
        if (support.hasNul(key)) return null;
        return CwistString.take(@constCast(c.cwist_flash_get(self.raw, key.ptr)));
    }

    /// Reads a flash message without consuming it; borrowed until the
    /// message is consumed or the request ends.
    pub fn flashPeek(self: Request, key: [:0]const u8) ?[:0]const u8 {
        if (support.hasNul(key)) return null;
        return cString(c.cwist_flash_peek(self.raw, key.ptr));
    }

    /// Consumes every flash message into a JSON object string, owned by
    /// the caller; null when there are none.
    pub fn flashPopAllJson(self: Request) ?CwistString {
        return CwistString.take(c.cwist_flash_pop_all_json(self.raw));
    }

    /// Whether the client asked for an HTML fragment instead of a page
    /// (`HX-Request: true` or a `Turbo-Frame` header).
    pub fn wantsFragment(self: Request) bool {
        return c.cwist_http_request_wants_fragment(self.raw);
    }

    /// The element id the client will swap the fragment into, if it said.
    pub fn fragmentTarget(self: Request) ?[:0]const u8 {
        return cString(c.cwist_http_request_fragment_target(self.raw));
    }
};

/// The response a handler fills in; a view for one handler call.
///
/// Slices returned here are borrowed until the field is changed or the
/// handler returns. A response is used by one thread at a time; after
/// `AsyncResponse.defer` it belongs to the deferred handle and every
/// mutating call fails with `error.Deferred`.
pub const Response = struct {
    raw: *c.cwist_http_response,

    /// Returns true if the response was deferred.
    pub fn isDeferred(self: Response) bool {
        return self.raw.deferred;
    }

    /// Returns the status code, or 0 if deferred.
    pub fn status(self: Response) u16 {
        if (self.isDeferred()) return 0;
        return @intCast(c.cwist_http_response_status(self.raw));
    }

    /// Sets the status code, e.g. 201. Ignored if deferred.
    pub fn setStatus(self: Response, code: u16) void {
        if (self.isDeferred()) return;
        c.cwist_http_response_set_status(self.raw, code);
    }

    /// Replaces the response body. CWIST copies the bytes.
    pub fn setBody(self: Response, bytes: []const u8) Error!void {
        if (self.isDeferred()) return error.Deferred;
        if (c.cwist_http_response_set_body(self.raw, bytes.ptr, bytes.len) != 0) return error.Body;
    }

    /// The current body: the buffered one, or the zero-copy one when set.
    /// A file or producer stream is not included.
    pub fn body(self: Response) []const u8 {
        var len: usize = 0;
        const p = c.cwist_http_response_body(self.raw, &len) orelse return "";
        return @as([*]const u8, @ptrCast(p))[0..len];
    }

    /// Uses `bytes` as the body without copying. `bytes` must stay valid
    /// and unchanged until the response has been sent (static data, or
    /// memory that outlives the server).
    pub fn setBodyStatic(self: Response, bytes: []const u8) Error!void {
        if (self.isDeferred()) return error.Deferred;
        c.cwist_http_response_set_body_ptr(self.raw, bytes.ptr, bytes.len);
    }

    /// Uses `bytes` as the body without copying and calls
    /// `release(context, bytes)` exactly once when CWIST is done with them:
    /// after the send, when the body is replaced, or right here when the
    /// call fails. `release` may run on another thread.
    pub fn setBodyManaged(
        self: Response,
        bytes: []const u8,
        context: anytype,
        comptime release: fn (@TypeOf(context), []const u8) void,
    ) Error!void {
        const Context = @TypeOf(context);
        checkContext(Context);
        const Cleanup = struct {
            fn call(ptr: ?*const anyopaque, len: usize, ctx: ?*anyopaque) callconv(.c) void {
                const payload: []const u8 = if (ptr) |p| @as([*]const u8, @ptrCast(p))[0..len] else "";
                release(support.ctxCast(Context, ctx), payload);
            }
        };
        if (self.isDeferred()) {
            release(context, bytes);
            return error.Deferred;
        }
        c.cwist_http_response_set_body_ptr_managed(self.raw, bytes.ptr, bytes.len, &Cleanup.call, ctxPtr(context));
    }

    /// Adds a response header. CWIST copies both strings and rejects names
    /// or values containing CR or LF.
    pub fn addHeader(self: Response, name: [:0]const u8, value: [:0]const u8) Error!void {
        if (self.isDeferred()) return error.Deferred;
        if (!consume(c.cwist_http_response_header_add(self.raw, try z(name), try z(value)))) {
            return error.Header;
        }
    }

    /// The first response header named `name` (case-insensitive).
    pub fn header(self: Response, name: [:0]const u8) ?[:0]const u8 {
        if (support.hasNul(name)) return null;
        return cString(c.cwist_http_response_header(self.raw, name.ptr));
    }

    /// Removes every response header named `name`; returns how many.
    pub fn removeHeader(self: Response, name: [:0]const u8) usize {
        if (self.isDeferred() or support.hasNul(name)) return 0;
        return c.cwist_http_header_remove(&self.raw.headers, name.ptr);
    }

    /// Adds the default security headers (CSP, X-Frame-Options and so on)
    /// that are not set yet. HSTS is separate: see `addHsts`.
    pub fn addSecurityHeaders(self: Response) void {
        if (self.isDeferred()) return;
        c.cwist_http_response_add_security_headers(self.raw);
    }

    /// Adds `Strict-Transport-Security`. For HTTPS responses only.
    pub fn addHsts(self: Response) void {
        if (self.isDeferred()) return;
        c.cwist_http_response_add_hsts(self.raw);
    }

    /// Sets the `Alt-Svc` value advertised with this response (copied).
    pub fn setAltSvc(self: Response, value: [:0]const u8) Error!void {
        if (self.isDeferred()) return error.Deferred;
        c.cwist_http_response_set_alt_svc(self.raw, try z(value));
    }

    /// Answers with the file at `file_path`, streamed by the server.
    /// `content_type` null derives the type from the file name. Returns
    /// the file size.
    pub fn sendFile(self: Response, file_path: [:0]const u8, content_type: ?[:0]const u8) Error!usize {
        if (self.isDeferred()) return error.Deferred;
        var size: usize = 0;
        if (!consume(c.cwist_http_response_send_file(self.raw, try z(file_path), try zOpt(content_type), &size))) {
            return error.Rejected;
        }
        return size;
    }

    /// Switches to a chunked body the handler produces piece by piece. A
    /// body set before is discarded. On cleartext HTTP/1 sockets each
    /// chunk goes out as it is written; elsewhere chunks are buffered
    /// until the handler returns.
    pub fn streamBegin(self: Response) Error!void {
        if (self.isDeferred()) return error.Deferred;
        if (c.cwist_http_response_stream_begin(self.raw) != 0) return error.Rejected;
    }

    /// Writes one chunk. Fails after `streamEnd` or when the peer is gone.
    pub fn streamWrite(self: Response, bytes: []const u8) Error!void {
        if (self.isDeferred()) return error.Deferred;
        if (c.cwist_http_response_stream_write(self.raw, bytes.ptr, bytes.len) != 0) return error.Closed;
    }

    /// Ends the chunked body. Returning from the handler does this too.
    pub fn streamEnd(self: Response) Error!void {
        if (self.isDeferred()) return error.Deferred;
        if (c.cwist_http_response_stream_end(self.raw) != 0) return error.Rejected;
    }

    /// Prepares a buffered Server-Sent Events response (Content-Type and
    /// cache headers). Works on every transport; events are sent when the
    /// handler returns. For a live stream see `SseStream`.
    pub fn sseInit(self: Response) Error!void {
        if (self.isDeferred()) return error.Deferred;
        if (!consume(c.cwist_sse_response_init(self.raw))) return error.Rejected;
    }

    /// Appends one event to a buffered SSE response.
    pub fn sseEvent(self: Response, event: SseEvent) Error!void {
        if (self.isDeferred()) return error.Deferred;
        const ev = try event.toC();
        if (!consume(c.cwist_sse_response_write(self.raw, &ev))) return error.Rejected;
    }

    /// Appends `data` as an event with an optional name.
    pub fn sseData(self: Response, name: ?[:0]const u8, payload: [:0]const u8) Error!void {
        if (self.isDeferred()) return error.Deferred;
        if (!consume(c.cwist_sse_response_event(self.raw, try zOpt(name), null, -1, try z(payload)))) return error.Rejected;
    }

    /// Appends an SSE comment line.
    pub fn sseComment(self: Response, text: [:0]const u8) Error!void {
        if (self.isDeferred()) return error.Deferred;
        if (!consume(c.cwist_sse_response_comment(self.raw, try z(text)))) return error.Rejected;
    }

    /// Adds a `Set-Cookie` header; the value is percent-encoded.
    pub fn setCookie(self: Response, name: [:0]const u8, value: [:0]const u8, options: CookieOptions) Error!void {
        if (self.isDeferred()) return error.Deferred;
        const opts = try options.toC();
        if (c.cwist_cookie_set(self.raw, try z(name), try z(value), &opts) != 0) return error.Header;
    }

    /// Adds a `Set-Cookie` header with an optional `Expires` HTTP-date and
    /// `Partitioned` (CHIPS) attribute; the value is percent-encoded.
    pub fn setCookieEx(
        self: Response,
        name: [:0]const u8,
        value: [:0]const u8,
        options: CookieOptions,
        expires_http_date: ?[:0]const u8,
        partitioned: bool,
    ) Error!void {
        if (self.isDeferred()) return error.Deferred;
        const opts = try options.toC();
        if (!consume(c.cwist_cookie_set_ex(self.raw, try z(name), try z(value), &opts, try zOpt(expires_http_date), partitioned))) return error.Header;
    }

    /// Adds a `Set-Cookie` header that deletes cookie `name` (default
    /// path and domain).
    pub fn deleteCookie(self: Response, name: [:0]const u8) Error!void {
        if (self.isDeferred()) return error.Deferred;
        if (c.cwist_cookie_delete(self.raw, try z(name)) != 0) return error.Header;
    }

    /// Deletes a cookie that was set with a path, domain or security
    /// attributes: pass the same ones.
    pub fn deleteCookieWith(self: Response, name: [:0]const u8, options: CookieOptions) Error!void {
        if (self.isDeferred()) return error.Deferred;
        const opts = try options.toC();
        if (c.cwist_cookie_delete_ex(self.raw, try z(name), &opts) != 0) return error.Header;
    }

    /// Renders `root` as the body with `Content-Type: text/html`; with
    /// `document` the body starts with `<!DOCTYPE html>`. `root` is
    /// consumed, also on failure.
    pub fn setHtml(self: Response, root: Element, document: bool) Error!void {
        if (self.isDeferred()) {
            root.deinit();
            return error.Deferred;
        }
        if (c.cwist_http_response_set_html(self.raw, root.raw, document) != 0) return error.Body;
    }

    /// Answers with `content` alone for a fragment request and with a full
    /// document otherwise: `content` wrapped by `layout` (which gets it as
    /// its only child) when one is given. `content` is consumed, also on
    /// failure; `layout` is not. `layout` is a `Component(Props)` value or
    /// null, `layout_props` a `?*const Props`.
    pub fn setView(self: Response, req: Request, content: Element, layout: anytype, layout_props: anytype) Error!void {
        if (self.isDeferred()) {
            content.deinit();
            return error.Deferred;
        }
        const has_layout = @TypeOf(layout) != @TypeOf(null);
        const raw_layout: ?*c.cwist_html_component_t = if (has_layout) layout.raw else null;
        const raw_props: ?*const anyopaque = switch (@typeInfo(@TypeOf(layout_props))) {
            .null => null,
            .optional => if (layout_props) |p| @ptrCast(p) else null,
            .pointer => @ptrCast(layout_props),
            else => @compileError("layout_props must be a pointer or null"),
        };
        if (c.cwist_http_response_set_view(req.raw, self.raw, content.raw, raw_layout, raw_props) != 0) return error.Body;
    }

    /// Appends an out-of-band element to a fragment response (dropped for
    /// a full-page request). `el` needs an `id` and is consumed, also on
    /// failure. Call it after the main content has been set.
    pub fn addOob(self: Response, req: Request, el: Element) Error!void {
        if (self.isDeferred()) {
            el.deinit();
            return error.Deferred;
        }
        if (c.cwist_http_response_add_oob(req.raw, self.raw, el.raw) != 0) return error.Body;
    }

    /// Redirects so that both plain navigation (303 with `Location`) and
    /// htmx requests (200 with `HX-Redirect`) follow it.
    pub fn htmlRedirect(self: Response, req: Request, location: [:0]const u8) Error!void {
        if (self.isDeferred()) return error.Deferred;
        if (c.cwist_http_response_html_redirect(req.raw, self.raw, try z(location)) != 0) return error.Header;
    }

    /// The response as HTTP/1.x bytes (status line, headers, body),
    /// allocated with `allocator`. A file-streaming body cannot be
    /// serialized.
    pub fn serialize(self: Response, allocator: std.mem.Allocator) (Error || std.mem.Allocator.Error)![]u8 {
        var out: [*c]u8 = null;
        var out_len: usize = 0;
        const rc = c.cwist_http_response_serialize(self.raw, &out, &out_len);
        defer c.cwist_free(out);
        if (rc != 0 or out == null) return error.Rejected;
        return allocator.dupe(u8, out[0..out_len]);
    }

    /// Writes only the status line and headers into `buf` and returns
    /// them; `error.BufferTooSmall` when the block does not fit.
    pub fn serializeHead(self: Response, buf: []u8) Error![]const u8 {
        const n = c.cwist_http_serialize_headers(self.raw, buf.ptr, buf.len);
        if (n == 0) return error.BufferTooSmall;
        return buf[0..n];
    }

    /// The response as text for logs and debugging; owned by the caller.
    pub fn stringify(self: Response) Error!SString {
        return SString.take(c.cwist_http_stringify_response(self.raw)) orelse error.NoMemory;
    }
};

/// An independently-allocated HTTP response object owned by the caller.
/// Used for constructing full responses (e.g. for `AsyncResponse.respondWith`).
/// Not thread safe; build it on the thread that hands it over.
pub const OwnedResponse = struct {
    raw: *c.cwist_http_response,

    /// Allocates a new empty HTTP response.
    pub fn init() Error!OwnedResponse {
        const ptr = c.cwist_http_response_create();
        if (ptr == null) return error.Body;
        return .{ .raw = ptr };
    }

    /// Allocates the response object from `arena`, which must outlive it.
    /// `deinit` is still required: it releases the body and headers.
    pub fn initInArena(arena: Arena) Error!OwnedResponse {
        const ptr = c.cwist_http_response_create_in_arena(arena.raw);
        if (ptr == null) return error.Body;
        return .{ .raw = ptr };
    }

    /// Destroys the response and frees all associated memory.
    pub fn deinit(self: *OwnedResponse) void {
        c.cwist_http_response_destroy(self.raw);
        self.* = undefined;
    }

    /// The full `Response` API on this object, valid until `deinit`.
    pub fn response(self: *const OwnedResponse) Response {
        return .{ .raw = self.raw };
    }

    /// Sets the status code.
    pub fn setStatus(self: *OwnedResponse, code: u16) void {
        self.raw.status_code = code;
    }

    /// Replaces the response body.
    pub fn setBody(self: *OwnedResponse, bytes: []const u8) Error!void {
        if (self.raw.body == null) return error.Body;
        if (!consume(c.cwist_sstring_assign_len(self.raw.body, bytes.ptr, bytes.len))) {
            return error.Body;
        }
    }

    /// Adds a response header.
    pub fn addHeader(self: *OwnedResponse, name: [:0]const u8, value: [:0]const u8) Error!void {
        if (!consume(c.cwist_http_header_add(&self.raw.headers, try z(name), try z(value)))) {
            return error.Header;
        }
    }
};

/// A deferred HTTP response handle obtained inside a route handler.
/// Can be sent to background threads or event loops to be completed asynchronously.
///
/// The handle lives on the heap and is shared through `*AsyncResponse`, so
/// copying the pointer never duplicates the C reference: the first
/// `respond`, `respondWith` or `abort` wins (also across threads) and later
/// calls return false. Call `deinit` exactly once when done with the handle;
/// it answers 500 if the exchange was never completed.
pub const AsyncResponse = struct {
    raw: ?*c.cwist_async,
    lock: std.atomic.Value(bool) = .init(false),

    const allocator = std.heap.c_allocator;

    /// Defers the response for the current request.
    /// Returns null if already deferred, during in-memory dispatch, or if allocation fails.
    pub fn @"defer"(req: Request, res: Response) ?*AsyncResponse {
        if (in_memory_dispatch) return null;
        const self = allocator.create(AsyncResponse) catch return null;
        const handle = c.cwist_async_defer(req.raw, res.raw);
        if (handle == null) {
            allocator.destroy(self);
            return null;
        }
        _ = c.cwist_async_retain(handle);
        self.* = .{ .raw = handle, .lock = .init(false) };
        return self;
    }

    fn lockState(self: *AsyncResponse) void {
        while (self.lock.cmpxchgWeak(false, true, .acquire, .monotonic) != null) {
            std.atomic.spinLoopHint();
        }
    }

    fn unlockState(self: *AsyncResponse) void {
        self.lock.store(false, .release);
    }

    fn take(self: *AsyncResponse) ?*c.cwist_async {
        self.lockState();
        defer self.unlockState();
        const raw = self.raw;
        self.raw = null;
        return raw;
    }

    fn retain(self: *AsyncResponse) ?*c.cwist_async {
        self.lockState();
        defer self.unlockState();
        const raw = self.raw orelse return null;
        return c.cwist_async_retain(raw);
    }

    /// Blocks until dispatch has handed the exchange over. `respond`,
    /// `respondWith` and `abort` wait on their own; a producer thread
    /// calls this only before doing other work that assumes the handler
    /// has returned. Returns at once on the handler's own thread.
    pub fn waitDispatched(self: *AsyncResponse) void {
        const raw = self.retain() orelse return;
        defer c.cwist_async_release(raw);
        c.cwist_async_wait_dispatched(raw);
    }

    /// Sets a timeout in milliseconds. If still pending upon expiry, answers with 504.
    pub fn setTimeout(self: *AsyncResponse, ms: u64) void {
        const raw = self.retain() orelse return;
        defer c.cwist_async_release(raw);
        c.cwist_async_set_timeout(raw, ms);
    }

    /// Completes the exchange with a status code, content-type and body.
    /// Returns true if this was the first completion call to win.
    pub fn respond(self: *AsyncResponse, status_code: u16, content_type: [:0]const u8, body_bytes: []const u8) bool {
        const ct = z(content_type) catch return false;
        const raw = self.take() orelse return false;
        const ok = c.cwist_async_respond(
            raw,
            status_code,
            ct,
            body_bytes.ptr,
            body_bytes.len,
        );
        c.cwist_async_release(raw);
        return ok;
    }

    /// Completes the exchange with a caller-constructed `OwnedResponse`.
    /// On success CWIST takes ownership of the response; otherwise it is
    /// destroyed here. Either way `res` must not be used afterwards.
    pub fn respondWith(self: *AsyncResponse, res: *OwnedResponse) bool {
        const raw = self.take() orelse {
            res.deinit();
            return false;
        };
        const ok = c.cwist_async_respond_with(raw, res.raw);
        if (!ok) {
            res.deinit();
        }
        res.* = undefined;
        c.cwist_async_release(raw);
        return ok;
    }

    /// Completes the exchange with an error status and closes the connection.
    pub fn abort(self: *AsyncResponse, status_code: u16) bool {
        const raw = self.take() orelse return false;
        const ok = c.cwist_async_abort(raw, status_code);
        c.cwist_async_release(raw);
        return ok;
    }

    /// Answers 500 if the exchange is still pending, then frees the handle.
    pub fn deinit(self: *AsyncResponse) void {
        if (self.take()) |raw| {
            _ = c.cwist_async_abort(raw, c.CWIST_HTTP_INTERNAL_ERROR);
            c.cwist_async_release(raw);
        }
        allocator.destroy(self);
    }
};

const RegisterFn = *const fn (
    [*c]c.cwist_app,
    [*c]const u8,
    c.cwist_handler_ex_func,
    ?*anyopaque,
    c.cwist_handler_ctx_destroy_func,
) callconv(.c) c.cwist_error_t;

/// The C entry point for a route: turns CWIST's user context back into the
/// handler's context and calls it.
pub fn Trampoline(comptime Context: type, comptime handler: anytype) type {
    checkContext(Context);
    return struct {
        pub fn call(
            user_ctx: ?*anyopaque,
            req: [*c]c.cwist_http_request,
            res: [*c]c.cwist_http_response,
        ) callconv(.c) void {
            if (req == null or res == null) return;
            const context: Context = if (Context == void) {} else @ptrCast(@alignCast(user_ctx.?));
            const response: Response = .{ .raw = res };
            finish(response, handler(context, .{ .raw = req }, response));
        }
    };
}

/// Turns a handler's `void` or `!void` result into the response: an error
/// becomes 500 Internal Server Error.
fn finish(res: Response, result: anytype) void {
    switch (@typeInfo(@TypeOf(result))) {
        .void => {},
        .error_union => {
            result catch {
                if (res.isDeferred()) return;
                res.setStatus(500);
                res.setBody("Internal Server Error") catch {};
            };
        },
        else => @compileError("a handler must return void or !void"),
    }
}

/// The C destructor for an owned context: calls `deinit_fn(context)`.
/// `deinit_fn` is null for a borrowed context, which has no destructor.
pub fn Destructor(comptime Context: type, comptime deinit_fn: anytype) c.cwist_handler_ctx_destroy_func {
    if (@TypeOf(deinit_fn) == @TypeOf(null)) return null;
    if (Context == void) @compileError("a void context has nothing to deinit");
    return &struct {
        fn call(user_ctx: ?*anyopaque) callconv(.c) void {
            if (user_ctx) |p| deinit_fn(@as(Context, @ptrCast(@alignCast(p))));
        }
    }.call;
}

/// The C entry point for extended middleware: wraps next into a `Next` struct and calls handler.
fn MiddlewareTrampoline(comptime Context: type, comptime mw_fn: fn (Context, Request, Response, *Next) void) type {
    switch (@typeInfo(Context)) {
        .void, .pointer => {},
        else => @compileError("a middleware context must be a pointer or void, not " ++ @typeName(Context)),
    }
    return struct {
        fn call(
            req: [*c]c.cwist_http_request,
            res: [*c]c.cwist_http_response,
            next_func: c.cwist_handler_func,
            user_ctx: ?*anyopaque,
        ) callconv(.c) void {
            if (req == null or res == null) return;
            const context: Context = if (Context == void) {} else @ptrCast(@alignCast(user_ctx.?));
            var n: Next = .{
                .raw_req = req,
                .raw_res = res,
                .raw_next = next_func,
            };
            mw_fn(context, .{ .raw = req }, .{ .raw = res }, &n);
        }
    };
}

/// Endpoint options and name for `App.routeWith`.
pub const RouteOptions = struct {
    /// The route name for `cwist_url_for`, or null.
    name: ?[:0]const u8 = null,
    /// The response does not depend on the request (`CWIST_ENDPOINT_FIXED`).
    fixed: bool = false,
    /// The endpoint streams a file (`CWIST_ENDPOINT_FILE`).
    file: bool = false,

    fn toC(self: RouteOptions) c.cwist_endpoint_opt_t {
        var v: c.cwist_endpoint_opt_t = c.CWIST_DYNAMIC;
        if (self.fixed) v |= c.CWIST_ENDPOINT_FIXED;
        if (self.file) v |= c.CWIST_ENDPOINT_FILE;
        return v;
    }
};

/// The C entry point for a context-free route handler.
fn SimpleTrampoline(comptime handler: anytype) type {
    return struct {
        fn call(req: [*c]c.cwist_http_request, res: [*c]c.cwist_http_response) callconv(.c) void {
            if (req == null or res == null) return;
            const response: Response = .{ .raw = res };
            finish(response, handler(Request{ .raw = req }, response));
        }
    };
}

fn SimpleErrorTrampoline(comptime handler: anytype) type {
    return struct {
        fn call(req: [*c]c.cwist_http_request, res: [*c]c.cwist_http_response, status_code: c.cwist_http_status_t) callconv(.c) void {
            if (req == null or res == null) return;
            const response: Response = .{ .raw = res };
            finish(response, handler(Request{ .raw = req }, response, @as(u16, @intCast(status_code))));
        }
    };
}

fn WsTrampoline(comptime Context: type, comptime handler: anytype) type {
    checkContext(Context);
    return struct {
        fn call(user_ctx: ?*anyopaque, ws: [*c]c.cwist_websocket) callconv(.c) void {
            if (ws == null) return;
            var conn: WebSocket = .{ .raw = ws };
            handler(support.ctxCast(Context, user_ctx), &conn);
        }
    };
}

/// The C chunk sink for a Zig `fn (Context, []const u8) bool`.
pub fn SinkTrampoline(comptime Context: type, comptime sink: fn (Context, []const u8) bool) type {
    checkContext(Context);
    return struct {
        pub fn call(ctx: ?*anyopaque, payload: [*c]const u8, len: usize) callconv(.c) c_int {
            const bytes: []const u8 = if (payload == null) "" else payload[0..len];
            return if (sink(support.ctxCast(Context, ctx), bytes)) 0 else 1;
        }
    };
}

/// How `App.listenWith` serves.
pub const ListenOptions = struct {
    /// Worker processes; 1 serves in the calling process without forking.
    /// Null reads `CWIST_WORKERS`.
    workers: ?u31 = 1,
    mode: ServerMode = .reactor,
};

pub const ServerMode = enum {
    /// The event-driven server; joins its handler threads before returning.
    reactor,
    /// The classic thread pool.
    pool,
    /// Whatever `CWIST_C1M_MODE` selects.
    from_env,
};

fn ErrorTrampoline(comptime Context: type, comptime handler: anytype) type {
    checkContext(Context);
    return struct {
        fn call(
            user_ctx: ?*anyopaque,
            req: [*c]c.cwist_http_request,
            res: [*c]c.cwist_http_response,
            status_code: c.cwist_http_status_t,
        ) callconv(.c) void {
            if (req == null or res == null) return;
            const context: Context = if (Context == void) {} else @ptrCast(@alignCast(user_ctx.?));
            const response: Response = .{ .raw = res };
            finish(response, handler(context, Request{ .raw = req }, response, @as(u16, @intCast(status_code))));
        }
    };
}

/// A WebSocket message received by `WebSocket.recv`; call `deinit`.
pub const Message = struct {
    raw: *c.cwist_ws_frame,

    pub const Kind = enum { text, binary };

    pub fn kind(self: Message) Kind {
        return if (self.raw.opcode == c.CWIST_WS_FRAME_TEXT) .text else .binary;
    }

    /// The message bytes, valid until `deinit`.
    pub fn data(self: Message) []const u8 {
        if (self.raw.payload == null or self.raw.payload_len == 0) return "";
        return self.raw.payload[0..self.raw.payload_len];
    }

    pub fn deinit(self: Message) void {
        c.cwist_websocket_frame_destroy(self.raw);
    }
};

/// An upgraded WebSocket connection, valid for one handler call. CWIST
/// closes it when the handler returns.
pub const WebSocket = struct {
    raw: *c.cwist_websocket,

    /// Blocks for the next text or binary message (CWIST answers pings and
    /// handles close). Null when the peer closed or the connection failed.
    pub fn recv(self: *WebSocket) ?Message {
        while (true) {
            const frame = c.cwist_websocket_receive(self.raw);
            if (frame == null) return null;
            const op = frame.*.opcode;
            if (op == c.CWIST_WS_FRAME_TEXT or op == c.CWIST_WS_FRAME_BINARY) return .{ .raw = frame };
            c.cwist_websocket_frame_destroy(frame);
        }
    }

    /// The upgrade request (method, path, query, headers, path parameters;
    /// no body), copied by CWIST at the upgrade and valid while the handler
    /// runs. Read-only.
    pub fn request(self: *WebSocket) ?Request {
        const raw = c.cwist_websocket_request(self.raw);
        if (raw == null) return null;
        return .{ .raw = @constCast(raw) };
    }

    pub fn sendText(self: *WebSocket, text: []const u8) Error!void {
        if (c.cwist_websocket_send(self.raw, c.CWIST_WS_FRAME_TEXT, text.ptr, text.len) < 0) return error.Config;
    }

    pub fn sendBinary(self: *WebSocket, bytes: []const u8) Error!void {
        if (c.cwist_websocket_send(self.raw, c.CWIST_WS_FRAME_BINARY, bytes.ptr, bytes.len) < 0) return error.Config;
    }

    /// Sends one message as RFC 6455 fragments at the given boundaries
    /// (at most 64). Fragments may be empty; no fragment sends one empty
    /// message. Nothing is written when the arguments are refused. After
    /// a write failure the peer holds an unfinished message: close the
    /// connection.
    pub fn sendFragments(self: *WebSocket, kind: Message.Kind, fragments: []const []const u8) Error!void {
        var list: [64]c.cwist_ws_fragment = undefined;
        if (fragments.len > list.len) return error.BufferTooSmall;
        for (fragments, 0..) |f, i| list[i] = .{ .data = if (f.len == 0) null else f.ptr, .len = f.len };
        const opcode: c.cwist_ws_opcode_t = if (kind == .text) c.CWIST_WS_FRAME_TEXT else c.CWIST_WS_FRAME_BINARY;
        const ptr: [*c]const c.cwist_ws_fragment = if (fragments.len == 0) null else &list;
        if (c.cwist_websocket_send_fragments(self.raw, opcode, ptr, fragments.len) != 0) return error.Config;
    }

    /// Sends `bytes` as binary frames of at most `chunk_size` payload
    /// bytes, each with CWIST's sequence header, for `recvSequenced` on
    /// the other side.
    pub fn sendSequenced(self: *WebSocket, bytes: []const u8, chunk_size: u16) Error!void {
        if (chunk_size == 0) return error.Config;
        if (c.cwist_websocket_send_sequenced(self.raw, bytes.ptr, bytes.len, chunk_size) != 0) return error.Config;
    }

    /// Blocks until every chunk of one sequenced message arrived and
    /// returns the reassembled payload, owned by the caller. Null on
    /// error or when the connection closed first.
    pub fn recvSequenced(self: *WebSocket) ?CwistString {
        var len: usize = 0;
        return CwistString.takeLen(c.cwist_websocket_receive_sequenced(self.raw, &len), len);
    }

    /// Sends a close frame and marks the connection closed. Later sends
    /// fail. The socket itself is closed by its owner.
    pub fn close(self: *WebSocket) void {
        c.cwist_websocket_close(self.raw);
    }
};

/// A CWIST application: routes plus the C app object that serves them.
///
/// Route and middleware contexts are borrowed, not owned: each must stay valid until
/// `deinit`.
pub const App = struct {
    raw: *c.cwist_app,

    /// Creates an empty application.
    pub fn init() Error!App {
        const raw = c.cwist_app_create();
        if (raw == null) return error.AppCreate;
        return .{ .raw = raw };
    }

    /// Destroys the C app.
    pub fn deinit(self: *App) void {
        c.cwist_app_destroy(self.raw);
        self.* = undefined;
    }

    /// Registers custom middleware with a borrowed context.
    pub fn useMiddleware(
        self: *App,
        context: anytype,
        comptime mw_fn: fn (@TypeOf(context), Request, Response, *Next) void,
    ) Error!void {
        const Context = @TypeOf(context);
        const err = c.cwist_app_use_ex(
            self.raw,
            null,
            &MiddlewareTrampoline(Context, mw_fn).call,
            ctxPtr(context),
            null,
        );
        if (!consume(err)) return error.Middleware;
    }

    /// Registers a built-in middleware from the `cwist.middleware` namespace.
    pub fn useBuiltinMiddleware(self: *App, mw: BuiltinMiddleware) Error!void {
        const err = c.cwist_app_use_ex(self.raw, mw.func, mw.func_ex, mw.user_ctx, mw.destroy);
        if (!consume(err)) return error.Middleware;
    }

    /// Registers a `GET` route. `path` may contain `:name` segments, read in
    /// the handler with `Request.param`. `context` is a pointer (or `{}`) that
    /// CWIST passes back to `handler` on every request; it is borrowed and
    /// must outlive the app. Registering the same method and path again
    /// replaces the previous handler.
    pub fn get(
        self: *App,
        path: [:0]const u8,
        context: anytype,
        comptime handler: anytype,
    ) Error!void {
        return self.route(c.cwist_app_get_ex, path, context, handler);
    }

    /// Registers a `POST` route; see `get`.
    pub fn post(
        self: *App,
        path: [:0]const u8,
        context: anytype,
        comptime handler: anytype,
    ) Error!void {
        return self.route(c.cwist_app_post_ex, path, context, handler);
    }

    /// Registers a `PUT` route; see `get`.
    pub fn put(
        self: *App,
        path: [:0]const u8,
        context: anytype,
        comptime handler: anytype,
    ) Error!void {
        return self.route(c.cwist_app_put_ex, path, context, handler);
    }

    /// Registers a `DELETE` route; see `get`.
    pub fn delete(
        self: *App,
        path: [:0]const u8,
        context: anytype,
        comptime handler: anytype,
    ) Error!void {
        return self.route(c.cwist_app_delete_ex, path, context, handler);
    }

    /// Registers a `PATCH` route; see `get`.
    pub fn patch(
        self: *App,
        path: [:0]const u8,
        context: anytype,
        comptime handler: anytype,
    ) Error!void {
        return self.route(c.cwist_app_patch_ex, path, context, handler);
    }

    fn route(
        self: *App,
        register: RegisterFn,
        path: [:0]const u8,
        context: anytype,
        comptime handler: anytype,
    ) Error!void {
        const Context = @TypeOf(context);
        // No destructor: the context is borrowed and stays the caller's.
        const err = register(self.raw, try z(path), &Trampoline(Context, handler).call, ctxPtr(context), null);
        if (!consume(err)) return error.Route;
    }

    /// Registers a route for any method with endpoint options and an
    /// optional name (for `cwist_url_for`). `handler` is
    /// `fn (@TypeOf(context), Request, Response) void` (or `!void`).
    /// `deinit_fn` is `null` for a borrowed context, or a function that
    /// takes the context: then the app owns the context (see the module
    /// docs).
    pub fn routeWith(
        self: *App,
        method: Method,
        path: [:0]const u8,
        options: RouteOptions,
        context: anytype,
        comptime handler: anytype,
        comptime deinit_fn: anytype,
    ) Error!void {
        const Context = @TypeOf(context);
        const destroy = Destructor(Context, deinit_fn);
        const c_method = method.toC() orelse {
            if (destroy) |d| d(ctxPtr(context));
            return error.Route;
        };
        const p = z(path) catch |e| {
            if (destroy) |d| d(ctxPtr(context));
            return e;
        };
        const n = zOpt(options.name) catch |e| {
            if (destroy) |d| d(ctxPtr(context));
            return e;
        };
        const err = c.cwist_app_route_ex(
            self.raw,
            c_method,
            p,
            n,
            options.toC(),
            &Trampoline(Context, handler).call,
            ctxPtr(context),
            destroy,
        );
        if (!consume(err)) return error.Route;
    }

    /// Installs the global error handler, called for the errors CWIST
    /// generates itself (400, 404, 405) when no per-status handler matches.
    /// `handler` is `fn (@TypeOf(context), Request, Response, status: u16) void`.
    /// Replaces the previous global handler. `deinit_fn` as in `routeWith`.
    pub fn onError(self: *App, context: anytype, comptime handler: anytype, comptime deinit_fn: anytype) Error!void {
        const Context = @TypeOf(context);
        const err = c.cwist_app_set_error_handler_ex(
            self.raw,
            &ErrorTrampoline(Context, handler).call,
            ctxPtr(context),
            Destructor(Context, deinit_fn),
        );
        if (!consume(err)) return error.Config;
    }

    /// Installs the error handler for one status code; it wins over `onError`.
    pub fn onStatus(self: *App, status_code: u16, context: anytype, comptime handler: anytype, comptime deinit_fn: anytype) Error!void {
        const Context = @TypeOf(context);
        const err = c.cwist_app_register_error_handler_ex(
            self.raw,
            status_code,
            &ErrorTrampoline(Context, handler).call,
            ctxPtr(context),
            Destructor(Context, deinit_fn),
        );
        if (!consume(err)) return error.Config;
    }

    /// Registers a blocking WebSocket route. Middleware runs on the upgrade
    /// request first; after the 101 the handler,
    /// `fn (@TypeOf(context), *WebSocket) void`, owns the connection until
    /// it returns, on a thread of its own. `deinit_fn` as in `routeWith`.
    pub fn websocket(self: *App, path: [:0]const u8, context: anytype, comptime handler: anytype, comptime deinit_fn: anytype) Error!void {
        const Context = @TypeOf(context);
        const destroy = Destructor(Context, deinit_fn);
        const p = z(path) catch |e| {
            if (destroy) |d| d(ctxPtr(context));
            return e;
        };
        const err = c.cwist_app_ws_ex(self.raw, p, &WsTrampoline(Context, handler).call, ctxPtr(context), destroy);
        if (!consume(err)) return error.Route;
    }

    /// Registers a WebSocket route on the callback-shaped path: instead
    /// of a blocking handler per connection, the reactor calls
    /// `handler(context, AsyncWebSocket, Message)` for each complete text
    /// or binary message, on a reactor thread. The message is released
    /// when the handler returns. The context is borrowed and must outlive
    /// the app. This path needs the reactor server (`listen`, or
    /// `listenWith` with `.reactor`). The C call returns nothing, so a
    /// failed registration is not reported.
    pub fn websocketAsync(self: *App, path: [:0]const u8, context: anytype, comptime handler: anytype) Error!void {
        const T = realtime.AsyncWsTrampoline(@TypeOf(context), handler);
        c.cwist_app_ws_async(self.raw, try support.z(path), &T.call, ctxPtr(context));
    }

    /// `websocketAsync` with open and close notification and an optional
    /// owned context. `handlers` is a struct type with
    /// `pub fn message(Context, AsyncWebSocket, Message) void` and,
    /// optionally, `pub fn open(Context, AsyncWebSocket) void` and
    /// `pub fn close(Context, AsyncWebSocket) void`.
    ///
    /// `close` runs exactly once for every connection `open` ran for (or
    /// would have), as the last callback of the connection; the
    /// `AsyncWebSocket` is invalid when it returns. A connection still
    /// open when the server stops gets no `close`.
    ///
    /// `deinit_fn` is null for a borrowed context, or a function taking
    /// the context: it then runs once, when the app is destroyed, when
    /// the path is registered again, or before this call returns an
    /// error. The callbacks of one connection never overlap, but
    /// connections live on several reactor threads, so the context needs
    /// its own synchronization. Register before `listen`.
    pub fn websocketAsyncWith(self: *App, path: [:0]const u8, context: anytype, comptime handlers: type, comptime deinit_fn: anytype) Error!void {
        const Context = @TypeOf(context);
        const destroy = Destructor(Context, deinit_fn);
        const p = z(path) catch |e| {
            if (destroy) |d| d(ctxPtr(context));
            return e;
        };
        const T = realtime.AsyncWsTrampoline(Context, handlers.message);
        const Hooks = struct {
            fn open(ws: ?*c.cwist_websocket_async, user: ?*anyopaque) callconv(.c) void {
                const conn = ws orelse return;
                handlers.open(support.ctxCast(Context, user), realtime.AsyncWebSocket{ .raw = conn });
            }
            fn close(ws: ?*c.cwist_websocket_async, user: ?*anyopaque) callconv(.c) void {
                const conn = ws orelse return;
                handlers.close(support.ctxCast(Context, user), realtime.AsyncWebSocket{ .raw = conn });
            }
        };
        const err = c.cwist_app_ws_async_ex(
            self.raw,
            p,
            if (@hasDecl(handlers, "open")) &Hooks.open else null,
            &T.call,
            if (@hasDecl(handlers, "close")) &Hooks.close else null,
            ctxPtr(context),
            destroy,
        );
        if (!consume(err)) return error.Route;
    }

    /// The HTTP/3 context of this app; null when HTTP/3 is not enabled.
    /// Fetch it after the last `useHttp3`, `useHttps3` or `useHttps`
    /// call: each of them replaces the context.
    pub fn http3(self: *App) ?realtime.Http3Context {
        const raw = c.cwist_app_http3_context(self.raw);
        return if (raw == null) null else .{ .raw = raw };
    }

    /// Restricts the `Origin` values a WebSocket route accepts: exact
    /// origins or "same-origin" (RFC 6455 section 10.2). An empty list
    /// removes the restriction. At most 32 origins.
    pub fn wsAllowOrigins(self: *App, path: [:0]const u8, origins: []const [:0]const u8) Error!void {
        var ptrs: [32][*c]const u8 = undefined;
        if (origins.len > ptrs.len) return error.Config;
        const p = try z(path);
        for (origins, 0..) |o, i| ptrs[i] = try z(o);
        const list: [*c]const [*c]const u8 = if (origins.len == 0) null else &ptrs;
        if (!c.cwist_app_ws_allow_origins(self.raw, p, list, origins.len)) return error.Config;
    }

    /// Turns RFC 7692 permessage-deflate on or off for one WebSocket route.
    pub fn wsDeflate(self: *App, path: [:0]const u8, enabled: bool) Error!void {
        if (!c.cwist_app_ws_set_deflate(self.raw, try z(path), enabled)) return error.Config;
    }

    /// Serves the files under `directory` at `url_prefix`, with ETag,
    /// Last-Modified, 304 answers and an optional Cache-Control value.
    pub fn staticDir(self: *App, url_prefix: [:0]const u8, directory: [:0]const u8, cache_control: ?[:0]const u8) Error!void {
        const prefix = try z(url_prefix);
        const dir = try z(directory);
        const err = if (cache_control) |cc|
            c.cwist_app_static_with_cache(self.raw, prefix, dir, try z(cc))
        else
            c.cwist_app_static(self.raw, prefix, dir);
        if (!consume(err)) return error.Config;
    }

    /// Serves HTTPS (HTTP/1.1 over TLS) with the PEM certificate and key.
    pub fn useHttps(self: *App, cert_path: [:0]const u8, key_path: [:0]const u8) Error!void {
        if (!consume(c.cwist_app_use_https(self.raw, try z(cert_path), try z(key_path)))) return error.Config;
    }

    /// Offers HTTP/2 over TLS (ALPN h2) on an HTTPS app.
    pub fn useHttps2(self: *App, enabled: bool) Error!void {
        if (!consume(c.cwist_app_use_https2(self.raw, enabled))) return error.Config;
    }

    /// Serves HTTP/3 over QUIC next to HTTPS (needs `useHttps`).
    pub fn useHttps3(self: *App, enabled: bool) Error!void {
        if (!consume(c.cwist_app_use_https3(self.raw, enabled))) return error.Config;
    }

    /// Accepts cleartext HTTP/2 (prior knowledge and h2c upgrade).
    pub fn useHttp2(self: *App, enabled: bool) Error!void {
        if (!consume(c.cwist_app_use_http2(self.raw, enabled))) return error.Config;
    }

    /// Configures Encrypted Client Hello on an HTTPS app. Supported on
    /// BoringSSL builds (`OPENSSL_IS_BORINGSSL && !CWIST_TLS_MBEDTLS`); fails
    /// (`error.Config`) on builds without BoringSSL ECH support (e.g.
    /// mbedTLS) or when the key or directory paths are missing or invalid.
    pub fn useEch(self: *App, ech_key: ?[:0]const u8, ech_dir: ?[:0]const u8) Error!void {
        if (!consume(c.cwist_app_use_ech(self.raw, try support.zOpt(ech_key), try support.zOpt(ech_dir)))) return error.Config;
    }

    /// Enables HTTP/3; see the C documentation of `cwist_app_use_http3`.
    pub fn useHttp3(self: *App, enabled: bool) Error!void {
        if (!consume(c.cwist_app_use_http3(self.raw, enabled))) return error.Config;
    }

    // --- Routes and handlers without a context (the plain C forms).

    /// Registers a route through the context-free C functions
    /// (`cwist_app_get`, `cwist_app_get_opt`, `cwist_app_get_named` and
    /// their POST/PUT/DELETE/PATCH counterparts). `handler` is
    /// `fn (Request, Response) void` (or `!void`). These C forms report
    /// no failure and take either a name or endpoint flags, not both; use
    /// `routeWith` for a context, both options, other methods or an error
    /// on failure.
    pub fn routeSimple(
        self: *App,
        method: Method,
        path: [:0]const u8,
        options: RouteOptions,
        comptime handler: anytype,
    ) Error!void {
        const p = try z(path);
        const h = &SimpleTrampoline(handler).call;
        const flags = options.fixed or options.file;
        if (options.name) |name| {
            if (flags) return error.Route;
            const n = try z(name);
            switch (method) {
                .get => c.cwist_app_get_named(self.raw, p, n, h),
                .post => c.cwist_app_post_named(self.raw, p, n, h),
                .put => c.cwist_app_put_named(self.raw, p, n, h),
                .delete => c.cwist_app_delete_named(self.raw, p, n, h),
                .patch => c.cwist_app_patch_named(self.raw, p, n, h),
                else => return error.Route,
            }
        } else if (flags) {
            const opts = options.toC();
            switch (method) {
                .get => c.cwist_app_get_opt(self.raw, p, h, opts),
                .post => c.cwist_app_post_opt(self.raw, p, h, opts),
                .put => c.cwist_app_put_opt(self.raw, p, h, opts),
                .delete => c.cwist_app_delete_opt(self.raw, p, h, opts),
                .patch => c.cwist_app_patch_opt(self.raw, p, h, opts),
                else => return error.Route,
            }
        } else {
            switch (method) {
                .get => c.cwist_app_get(self.raw, p, h),
                .post => c.cwist_app_post(self.raw, p, h),
                .put => c.cwist_app_put(self.raw, p, h),
                .delete => c.cwist_app_delete(self.raw, p, h),
                .patch => c.cwist_app_patch(self.raw, p, h),
                else => return error.Route,
            }
        }
    }

    /// Appends a context-free middleware, `fn (Request, Response, *Next)
    /// void`, with `cwist_app_use`.
    pub fn useSimple(self: *App, comptime mw_fn: fn (Request, Response, *Next) void) void {
        const Tramp = struct {
            fn call(req: [*c]c.cwist_http_request, res: [*c]c.cwist_http_response, next_func: c.cwist_handler_func) callconv(.c) void {
                if (req == null or res == null) return;
                var n: Next = .{ .raw_req = req, .raw_res = res, .raw_next = next_func };
                mw_fn(.{ .raw = req }, .{ .raw = res }, &n);
            }
        };
        c.cwist_app_use(self.raw, &Tramp.call);
    }

    /// Appends a built-in middleware with `cwist_app_use`, which treats a
    /// failed factory as a fatal configuration error: when `mw` is null
    /// every request is answered with 500 and `listen` refuses to start.
    /// Pass the factory result directly, for example
    /// `app.useOrPoison(cwist.middleware.jwtAuth(secret) catch null)`.
    pub fn useOrPoison(self: *App, mw: ?BuiltinMiddleware) Error!void {
        if (mw) |m| {
            if (m.func_ex != null) return self.useBuiltinMiddleware(m);
            c.cwist_app_use(self.raw, m.func);
        } else {
            c.cwist_app_use(self.raw, null);
        }
    }

    /// Installs a context-free global error handler,
    /// `fn (Request, Response, status: u16) void`. It takes precedence over
    /// a handler installed with `onError`.
    pub fn onErrorSimple(self: *App, comptime handler: anytype) void {
        c.cwist_app_set_error_handler(self.raw, &SimpleErrorTrampoline(handler).call);
    }

    /// Installs a context-free error handler for one status code.
    pub fn onStatusSimple(self: *App, status_code: u16, comptime handler: anytype) void {
        c.cwist_app_register_error_handler(self.raw, status_code, &SimpleErrorTrampoline(handler).call);
    }

    /// Registers a blocking WebSocket route whose handler,
    /// `fn (*WebSocket) void`, takes no context (`cwist_app_ws`, or
    /// `cwist_app_ws_opt` when endpoint flags are set).
    pub fn websocketSimple(self: *App, path: [:0]const u8, options: RouteOptions, comptime handler: fn (*WebSocket) void) Error!void {
        const Tramp = struct {
            fn call(ws: [*c]c.cwist_websocket) callconv(.c) void {
                if (ws == null) return;
                var conn: WebSocket = .{ .raw = ws };
                handler(&conn);
            }
        };
        if (options.name != null) return error.Route;
        if (options.fixed or options.file) {
            c.cwist_app_ws_opt(self.raw, try z(path), &Tramp.call, options.toC());
        } else {
            c.cwist_app_ws(self.raw, try z(path), &Tramp.call);
        }
    }

    /// `websocket` with endpoint flags (`cwist_app_ws_opt_ex`).
    pub fn websocketWith(
        self: *App,
        path: [:0]const u8,
        options: RouteOptions,
        context: anytype,
        comptime handler: anytype,
        comptime deinit_fn: anytype,
    ) Error!void {
        const Context = @TypeOf(context);
        const destroy = Destructor(Context, deinit_fn);
        const p = z(path) catch |e| {
            if (destroy) |d| d(ctxPtr(context));
            return e;
        };
        const err = c.cwist_app_ws_opt_ex(self.raw, p, &WsTrampoline(Context, handler).call, options.toC(), ctxPtr(context), destroy);
        if (!consume(err)) return error.Route;
    }

    // --- Configuration.

    /// Caps the memory pool that holds static files (0 = automatic).
    pub fn setMaxMemspace(self: *App, bytes: usize) void {
        c.cwist_app_set_max_memspace(self.raw, bytes);
    }

    /// Adjusts the Big Dumb Reply cache limits; 0 keeps a default.
    pub fn configureBdr(self: *App, max_bytes: usize, max_entry_age_sec: u32, revalidate_hits: u64) void {
        c.cwist_app_configure_bdr(self.raw, max_bytes, max_entry_age_sec, revalidate_hits);
    }

    /// Swaps in a new TLS certificate and key while serving. On failure
    /// the previous certificate keeps serving. Safe from any thread.
    pub fn reloadTls(self: *App, cert_path: [:0]const u8, key_path: [:0]const u8) Error!void {
        if (!consume(c.cwist_app_reload_tls(self.raw, try z(cert_path), try z(key_path)))) return error.Config;
    }

    /// Turns the post-quantum hybrid key exchange on or off (forces TLS 1.3).
    pub fn usePqcLayer(self: *App, enabled: bool) void {
        c.cwist_app_use_pqc_layer(self.raw, enabled);
    }

    /// Overrides the TLS groups ("X25519MLKEM768:X25519"); null restores
    /// the automatic selection. The string is copied.
    pub fn setTlsGroups(self: *App, groups: ?[:0]const u8) Error!void {
        c.cwist_app_set_tls_groups(self.raw, try zOpt(groups));
    }

    /// Opens the app's shared SQLite database (`App.db`).
    pub fn useDb(self: *App, db_path: [:0]const u8) Error!void {
        if (!consume(c.cwist_app_use_db(self.raw, try z(db_path)))) return error.Config;
    }

    /// Opens an in-memory database that syncs to `db_path` every
    /// `sync_interval_ms`.
    pub fn useNukeDb(self: *App, db_path: [:0]const u8, sync_interval_ms: u31) Error!void {
        if (!consume(c.cwist_app_use_nuke_db(self.raw, try z(db_path), sync_interval_ms))) return error.Config;
    }

    /// Opens a SQLite connection pool for the app (`App.dbPool`).
    pub fn useDbPool(self: *App, db_path: [:0]const u8, max_conns: usize) Error!void {
        if (!consume(c.cwist_app_use_db_pool(self.raw, try z(db_path), max_conns))) return error.Config;
    }

    /// Configures a Redis connection pool for the app (`App.redisPool`).
    pub fn useRedis(self: *App, host: [:0]const u8, port: u16, max_conns: usize) Error!void {
        if (!consume(c.cwist_app_use_redis(self.raw, try z(host), port, max_conns))) return error.Config;
    }

    /// Starts a background job scheduler for the app (`App.scheduler`).
    /// The connection from `useDb`, owned by the app; null without one.
    pub fn db(self: *App) ?data.Db {
        const raw = c.cwist_app_get_db(self.raw);
        return if (raw == null) null else .{ .raw = raw };
    }

    /// The pool from `useDbPool`, owned by the app.
    pub fn dbPool(self: *App) ?data.DbPool {
        return .{ .raw = c.cwist_app_get_db_pool(self.raw) orelse return null };
    }

    /// The pool from `useRedis`, owned by the app.
    pub fn redisPool(self: *App) ?data.RedisPool {
        return .{ .raw = c.cwist_app_get_redis_pool(self.raw) orelse return null };
    }

    /// The scheduler from `useScheduler`, owned by the app.
    pub fn scheduler(self: *App) ?data.Scheduler {
        return .{ .raw = c.cwist_app_get_scheduler(self.raw) orelse return null };
    }

    pub fn useScheduler(self: *App, worker_count: usize, queue_capacity: usize) Error!void {
        if (!consume(c.cwist_app_use_scheduler(self.raw, worker_count, queue_capacity))) return error.Config;
    }

    /// Probes 127.0.0.1:`port` for PostgreSQL, MySQL or MariaDB and mounts
    /// a runtime for what it finds. False when nothing was detected.
    pub fn autoRdbms(self: *App, port: u16) bool {
        return c.cwist_app_auto_rdbms(self.raw, port);
    }

    /// Mounts an RDBMS runtime for a known provider and port.
    pub fn mountRdbms(self: *App, provider: web.RdbmsProvider, port: u16) bool {
        return c.cwist_rdbms_mount_runtime(self.raw, provider.toC(), port);
    }

    /// Signs session cookies with `secret` (copied; at least 32 bytes
    /// recommended). Null generates a random secret, which invalidates
    /// sessions on restart.
    pub fn useSession(self: *App, secret: ?[:0]const u8) Error!void {
        if (c.cwist_app_use_session(self.raw, try zOpt(secret)) != 0) return error.Config;
    }

    /// Sets the session cookie name (default "cwist_session"); copied.
    pub fn setSessionName(self: *App, name: [:0]const u8) Error!void {
        c.cwist_app_set_session_name(self.raw, try z(name));
    }

    /// Sets the session lifetime in seconds (default one day).
    pub fn setSessionMaxAge(self: *App, seconds: u31) void {
        c.cwist_app_set_session_max_age(self.raw, seconds);
    }

    // --- Built-in endpoints.

    /// Serves Prometheus metrics at `/metrics`.
    pub fn enableMetrics(self: *App) void {
        c.cwist_app_enable_metrics(self.raw);
    }

    /// Adds the `/healthz`, `/live` and `/ready` routes.
    pub fn enableHealthz(self: *App) void {
        c.cwist_app_enable_healthz(self.raw);
    }

    /// Serves a Swagger UI page at `mount_path` and, at `/openapi.json`,
    /// the document file at `openapi_json_path` on disk (read per
    /// request). The file path is process-wide: the last call wins. For a
    /// document generated from the routes use `enableOpenApi` instead.
    pub fn enableSwagger(self: *App, mount_path: [:0]const u8, openapi_json_path: [:0]const u8) Error!void {
        c.cwist_app_enable_swagger(self.raw, try z(mount_path), try z(openapi_json_path));
    }

    /// Serves an OpenAPI 3.1 document built from the live route table.
    /// `json_path` null means "/openapi.json". A second call is ignored.
    pub fn enableOpenApi(self: *App, json_path: ?[:0]const u8, meta: web.OpenApiMeta) Error!void {
        const m = try meta.toC();
        c.cwist_app_enable_openapi(self.raw, try zOpt(json_path), &m);
    }

    /// Attaches a summary and comma-separated tags to one operation of the
    /// OpenAPI document. `path` is the route path as registered.
    pub fn openApiAnnotate(self: *App, method: Method, path: [:0]const u8, summary: ?[:0]const u8, tags: ?[:0]const u8) Error!void {
        const m = method.toC() orelse return error.Route;
        c.cwist_openapi_annotate(self.raw, c.cwist_http_method_to_string(m), try z(path), try zOpt(summary), try zOpt(tags));
    }

    // --- Assets and URLs.

    /// Sets the URL prefix of content-hashed assets (default "/assets").
    /// Must be called before the first asset is added.
    pub fn assetPrefix(self: *App, url_prefix: [:0]const u8) Error!void {
        if (!consume(c.cwist_app_asset_prefix(self.raw, try z(url_prefix)))) return error.Config;
    }

    /// Registers an in-memory asset under a logical name ("css/app.css");
    /// the data is copied. `content_type` null derives it from the name.
    pub fn assetAdd(self: *App, name: [:0]const u8, payload: []const u8, content_type: ?[:0]const u8) Error!void {
        if (!consume(c.cwist_app_asset_add(self.raw, try z(name), payload.ptr, payload.len, try zOpt(content_type)))) return error.Config;
    }

    /// Registers an asset from a file, read once now.
    pub fn assetAddFile(self: *App, name: [:0]const u8, file_path: [:0]const u8, content_type: ?[:0]const u8) Error!void {
        if (!consume(c.cwist_app_asset_add_file(self.raw, try z(name), try z(file_path), try zOpt(content_type)))) return error.Config;
    }

    /// The content-hashed URL of the newest asset named `name`, owned by
    /// the app and valid until `deinit`.
    pub fn assetUrl(self: *App, name: [:0]const u8) ?[:0]const u8 {
        if (support.hasNul(name)) return null;
        return cString(c.cwist_app_asset_url(self.raw, name.ptr));
    }

    /// Builds the URL of a named route, filling its `:param` segments
    /// from `params` (percent-encoded). Owned by the caller; null when the
    /// name is unknown or a parameter is missing.
    pub fn urlFor(self: *App, name: [:0]const u8, params: ?QueryMap) ?CwistString {
        if (support.hasNul(name)) return null;
        return CwistString.take(c.cwist_url_for(self.raw, name.ptr, if (params) |p| p.raw else null));
    }

    // --- Dispatch without a socket.

    /// Runs `req` through the router and middleware and fills `res`. Both
    /// stay owned by the caller.
    pub fn dispatchRequest(self: *App, req: OwnedRequest, res: *OwnedResponse) void {
        const prev = enterInMemoryDispatch();
        defer leaveInMemoryDispatch(prev);
        c.cwist_app_dispatch(self.raw, req.raw, res.raw);
    }

    /// Like `dispatch`, but hands the serialized response to
    /// `sink(context, bytes)` piece by piece: the head first, then the
    /// body. A chunked producer (`Response.streamWrite`) reaches the sink
    /// while the handler is still running. `sink` returns false to abort,
    /// which gives `error.Closed`.
    pub fn dispatchStream(
        self: *App,
        request: []const u8,
        context: anytype,
        comptime sink: fn (@TypeOf(context), []const u8) bool,
    ) Error!void {
        const prev = enterInMemoryDispatch();
        defer leaveInMemoryDispatch(prev);
        const rc = c.cwist_app_dispatch_stream(self.raw, request.ptr, request.len, &SinkTrampoline(@TypeOf(context), sink).call, ctxPtr(context));
        if (rc == -2) return error.Closed;
        if (rc != 0) return error.Dispatch;
    }

    // --- Serving.

    /// `listen` with the worker count and server mode given explicitly.
    /// With more than one worker CWIST forks and this returns in each
    /// worker process.
    pub fn listenWith(self: *App, port: u16, options: ListenOptions) Error!void {
        const mode: c_int = switch (options.mode) {
            .reactor => 1,
            .pool => 0,
            .from_env => -1,
        };
        const rc = c.cwist_app_listen_ex(self.raw, port, options.workers orelse 0, mode);
        c.cwist_shutdown_reset();
        if (rc != 0) return error.Listen;
    }

    /// Serves with the worker count and mode read from `CWIST_WORKERS`
    /// (default: one process per core) and `CWIST_C1M_MODE`. With more
    /// than one worker CWIST forks and this returns in each worker.
    pub fn listenFromEnv(self: *App, port: u16) Error!void {
        const rc = c.cwist_app_listen(self.raw, port);
        c.cwist_shutdown_reset();
        if (rc != 0) return error.Listen;
    }

    /// Serves this app on `public_port` and on every port in `ports` (at
    /// most 63 more) until a graceful shutdown. Ports detached with
    /// `multiportApp` serve their own sub-app.
    pub fn multiport(self: *App, public_port: u16, ports: []const u16) Error!void {
        const list = c.cwist_create_multiport_from_array(ports.ptr, ports.len);
        if (!list.valid) return error.Listen;
        var raw: [*c]c.cwist_app = self.raw;
        const rc = c.cwist_app_multiport(&raw, public_port, list);
        c.cwist_shutdown_reset();
        if (rc != 0) return error.Listen;
    }

    /// Detaches one additional port into its own sub-app, which starts as
    /// a copy of this app's configuration and can be tuned separately
    /// (routes, middleware) before `multiport`. The sub-app is owned by
    /// this app: do not `deinit` it. Null on failure. Detaching the
    /// public port makes `multiport` fail.
    pub fn multiportApp(self: *App, port: u16) ?App {
        var raw: [*c]c.cwist_app = self.raw;
        const sub = c.cwist_multiport_get_app(&raw, port);
        if (sub == null) return null;
        return .{ .raw = sub };
    }

    /// Runs one raw HTTP/1.x request through the router and handlers in
    /// memory, with no socket, and returns the serialized response (status
    /// line, headers and body), allocated with `allocator`.
    pub fn dispatch(self: *App, allocator: std.mem.Allocator, request: []const u8) (Error || std.mem.Allocator.Error)![]u8 {
        var out: [*c]u8 = null;
        var out_len: usize = 0;
        const prev = enterInMemoryDispatch();
        defer leaveInMemoryDispatch(prev);
        const rc = c.cwist_app_dispatch_memory(self.raw, request.ptr, request.len, &out, &out_len);
        defer c.cwist_free(out);
        if (rc != 0 or out == null) return error.Dispatch;
        return allocator.dupe(u8, out[0..out_len]);
    }

    /// Serves this app on `port` (all IPv4 interfaces) and blocks until a
    /// graceful shutdown is requested with `shutdown()` or SIGTERM/SIGINT;
    /// the server then stops accepting, drains and returns.
    pub fn listen(self: *App, port: u16) Error!void {
        const rc = c.cwist_app_listen_ex(self.raw, port, 1, 1);
        // A shutdown leaves the process-wide running flag cleared; reset it
        // so a later listen can serve.
        c.cwist_shutdown_reset();
        if (rc != 0) return error.Listen;
    }
};

/// Requests a graceful shutdown of the running server, as SIGTERM/SIGINT
/// do. Safe from any thread, including a handler; repeated calls are
/// harmless.
pub fn shutdown() void {
    c.cwist_shutdown_request();
}

// --- Tests: the API against the real libcwist, through in-memory dispatch.

const testing = std.testing;

const test_util = @import("util_test.zig");
const testRequest = test_util.testRequest;
const bodyOf = test_util.bodyOf;

test {
    _ = @import("http_test.zig");
    _ = @import("web_test.zig");
    _ = @import("realtime_test.zig");
    _ = @import("client_test.zig");
    _ = @import("data_test.zig");
    _ = @import("tools_test.zig");
    _ = @import("round2_test.zig");
    _ = @import("wave2_test.zig");
}

fn echoUser(_: void, req: Request, res: Response) void {
    var buf: [128]u8 = undefined;
    const text = std.fmt.bufPrint(&buf, "{s} {s} as {s} from {s}", .{
        @tagName(req.method()),
        req.param("id") orelse "?",
        req.query("fmt") orelse "plain",
        req.header("x-client") orelse "none",
    }) catch "too long";
    res.setStatus(200);
    res.addHeader("X-Route", "users") catch {};
    res.setBody(text) catch {};
}

fn echoBody(_: void, req: Request, res: Response) void {
    res.setStatus(201);
    res.setBody(req.body()) catch {};
}

test "routes read the request and write the response" {
    var app = try App.init();
    defer app.deinit();
    try app.get("/users/:id", {}, echoUser);
    try app.post("/echo", {}, echoBody);

    const users = try app.dispatch(testing.allocator, testRequest("GET /users/42?fmt=json", "X-Client: zig\r\n", ""));
    defer testing.allocator.free(users);
    try testing.expect(std.mem.startsWith(u8, users, "HTTP/1.1 200"));
    try testing.expect(std.mem.indexOf(u8, users, "X-Route: users\r\n") != null);
    try testing.expectEqualStrings("get 42 as json from zig", bodyOf(users));

    const echo = try app.dispatch(testing.allocator, testRequest("POST /echo", "", "payload"));
    defer testing.allocator.free(echo);
    try testing.expect(std.mem.startsWith(u8, echo, "HTTP/1.1 201"));
    try testing.expectEqualStrings("payload", bodyOf(echo));

    const missing = try app.dispatch(testing.allocator, testRequest("GET /nope", "", ""));
    defer testing.allocator.free(missing);
    try testing.expect(std.mem.startsWith(u8, missing, "HTTP/1.1 404"));
}

const Counter = struct {
    hits: std.atomic.Value(u32) = .init(0),
};

fn countHit(counter: *Counter, _: Request, res: Response) void {
    const n = counter.hits.fetchAdd(1, .monotonic) + 1;
    var buf: [16]u8 = undefined;
    res.setBody(std.fmt.bufPrint(&buf, "{d}", .{n}) catch "?") catch {};
}

test "a route context is passed back to its handler" {
    var counter: Counter = .{};
    var app = try App.init();
    defer app.deinit();
    try app.get("/count", &counter, countHit);

    for (1..4) |i| {
        const out = try app.dispatch(testing.allocator, testRequest("GET /count", "", ""));
        defer testing.allocator.free(out);
        var buf: [16]u8 = undefined;
        try testing.expectEqualStrings(try std.fmt.bufPrint(&buf, "{d}", .{i}), bodyOf(out));
    }
    try testing.expectEqual(@as(u32, 3), counter.hits.load(.monotonic));
}

fn badHeader(_: void, _: Request, res: Response) void {
    // CR/LF would split the response; CWIST refuses it and nothing is added.
    if (res.addHeader("X-Bad", "a\r\nInjected: yes")) |_| {
        res.setBody("added") catch {};
    } else |err| {
        res.setBody(@errorName(err)) catch {};
    }
}

test "a header with CR or LF is rejected" {
    var app = try App.init();
    defer app.deinit();
    try app.get("/bad", {}, badHeader);
    const out = try app.dispatch(testing.allocator, testRequest("GET /bad", "", ""));
    defer testing.allocator.free(out);
    try testing.expectEqualStrings("Header", bodyOf(out));
    try testing.expect(std.mem.indexOf(u8, out, "Injected") == null);
}

test "a malformed request is a dispatch error" {
    var app = try App.init();
    defer app.deinit();
    try testing.expectError(error.Dispatch, app.dispatch(testing.allocator, "this is not http"));
}

fn testMiddleware(_: void, req: Request, res: Response, next_tok: *Next) void {
    _ = req;
    res.addHeader("X-Before", "zig-client") catch {};
    next_tok.call();
    res.setStatus(202);
    res.addHeader("X-After", "done") catch {};
}

fn testRouteHandler(_: void, _: Request, res: Response) void {
    res.setStatus(200);
    res.setBody("handler body") catch {};
}

test "custom middleware runs before and after next" {
    var app = try App.init();
    defer app.deinit();

    try app.useMiddleware({}, testMiddleware);
    try app.get("/mw", {}, testRouteHandler);

    const out = try app.dispatch(testing.allocator, testRequest("GET /mw", "X-Client: test\r\n", ""));
    defer testing.allocator.free(out);

    try testing.expect(std.mem.startsWith(u8, out, "HTTP/1.1 202"));
    try testing.expect(std.mem.indexOf(u8, out, "X-Before: zig-client\r\n") != null);
    try testing.expect(std.mem.indexOf(u8, out, "X-After: done\r\n") != null);
    try testing.expectEqualStrings("handler body", bodyOf(out));
}

fn shortCircuitMiddleware(_: void, req: Request, res: Response, next_tok: *Next) void {
    if (std.mem.eql(u8, req.path(), "/blocked")) {
        res.setStatus(403);
        res.setBody("forbidden") catch {};
        return;
    }
    next_tok.call();
}

test "middleware can short-circuit the chain" {
    var app = try App.init();
    defer app.deinit();

    try app.useMiddleware({}, shortCircuitMiddleware);
    try app.get("/blocked", {}, testRouteHandler);

    const out = try app.dispatch(testing.allocator, testRequest("GET /blocked", "", ""));
    defer testing.allocator.free(out);

    try testing.expect(std.mem.startsWith(u8, out, "HTTP/1.1 403"));
    try testing.expectEqualStrings("forbidden", bodyOf(out));
}

test "builtin middleware cors requires an explicit allowed origin" {
    var default_app = try App.init();
    defer default_app.deinit();
    try default_app.useBuiltinMiddleware(middleware.cors());
    try default_app.get("/cors-test", {}, testRouteHandler);
    const blocked = try default_app.dispatch(testing.allocator, testRequest("GET /cors-test", "Origin: http://example.com\r\n", ""));
    defer testing.allocator.free(blocked);
    try testing.expect(std.mem.indexOf(u8, blocked, "Access-Control-Allow-Origin") == null);

    var allowed_app = try App.init();
    defer allowed_app.deinit();
    try allowed_app.useBuiltinMiddleware(try middleware.corsAllowOrigin("http://example.com"));
    try allowed_app.get("/cors-test", {}, testRouteHandler);
    const allowed = try allowed_app.dispatch(testing.allocator, testRequest("GET /cors-test", "Origin: http://example.com\r\n", ""));
    defer testing.allocator.free(allowed);
    try testing.expect(std.mem.startsWith(u8, allowed, "HTTP/1.1 200"));
    try testing.expect(std.mem.indexOf(u8, allowed, "Access-Control-Allow-Origin: http://example.com\r\n") != null);
    try testing.expectEqualStrings("handler body", bodyOf(allowed));
    try testing.expectError(error.InteriorNul, middleware.corsAllowOrigin("http://a\x00b"));
}

test "builtin middleware compress compresses response body" {
    var app = try App.init();
    defer app.deinit();

    try app.useBuiltinMiddleware(middleware.compress(32));
    const LargeHandler = struct {
        fn handle(_: void, _: Request, res: Response) void {
            res.setStatus(200);
            res.setBody("01234567890123456789012345678901234567890123456789") catch {};
        }
    };
    try app.get("/large", {}, LargeHandler.handle);

    const out = try app.dispatch(testing.allocator, testRequest("GET /large", "Accept-Encoding: gzip\r\n", ""));
    defer testing.allocator.free(out);
    try testing.expect(std.mem.startsWith(u8, out, "HTTP/1.1 200"));
    try testing.expect(std.mem.indexOf(u8, out, "Content-Encoding: gzip\r\n") != null);
}

test "OwnedResponse creates and sets fields" {
    var owned = try OwnedResponse.init();
    defer owned.deinit();

    owned.setStatus(201);
    try owned.addHeader("X-Custom", "ZigOwned");
    try owned.setBody("Hello from OwnedResponse");

    try testing.expectEqual(@as(u16, 201), owned.raw.status_code);
    try testing.expectEqualStrings("Hello from OwnedResponse", sstringBytes(owned.raw.body));
}

fn deferAttemptHandler(_: void, req: Request, res: Response) void {
    // In dispatch mode, defer returns null and response remains synchronous
    const async_handle = AsyncResponse.@"defer"(req, res);
    if (async_handle == null) {
        res.setStatus(200);
        res.setBody("in-memory dispatch refused defer") catch {};
    }
}

test "AsyncResponse defer behavior in dispatch" {
    var app = try App.init();
    defer app.deinit();
    try app.get("/async", {}, deferAttemptHandler);

    const out = try app.dispatch(testing.allocator, testRequest("GET /async", "", ""));
    defer testing.allocator.free(out);
    try testing.expect(std.mem.startsWith(u8, out, "HTTP/1.1 200"));
    try testing.expectEqualStrings("in-memory dispatch refused defer", bodyOf(out));
}

test "AsyncResponse completion consumes the handle" {
    const Helper = struct {
        fn newTestAsync() ?*AsyncResponse {
            const req = c.cwist_http_request_create();
            if (req == null) return null;
            const res = c.cwist_http_response_create();
            if (res == null) {
                c.cwist_http_request_destroy(req);
                return null;
            }
            req.*.client_fd = -1;
            req.*.keep_alive = false;
            const raw = c.cwist_async_defer(req, res);
            if (raw == null) {
                c.cwist_http_request_destroy(req);
                c.cwist_http_response_destroy(res);
                return null;
            }
            _ = c.cwist_async_retain(raw);
            c.cwist_async_dispatch_ack(raw);
            const self = AsyncResponse.allocator.create(AsyncResponse) catch return null;
            self.* = .{ .raw = raw, .lock = .init(false) };
            return self;
        }
    };
    const maybe_async = Helper.newTestAsync();
    try testing.expect(maybe_async != null);
    const async = maybe_async.?;
    // A copy of the handle pointer shares the state: only one completion wins.
    const copy = async;
    try testing.expect(!async.respond(200, "text/\x00plain", "bad"));
    try testing.expect(async.respond(200, "text/plain", "ok"));
    try testing.expect(!copy.respond(200, "text/plain", "again"));
    try testing.expect(!copy.abort(500));
    async.deinit();
}

test "jwtAuth copies the secret" {
    // 32 bytes: RFC 7518 section 3.2 asks for at least 256 bits for HS256.
    const secret = "0123456789abcdef0123456789abcdef";
    var buf: [48:0]u8 = undefined;
    @memcpy(buf[0..secret.len], secret);
    buf[secret.len] = 0;
    const mw = try middleware.jwtAuth(buf[0..secret.len :0]);
    @memset(&buf, 'x');
    var app = try App.init();
    defer app.deinit();
    try app.useBuiltinMiddleware(mw);
    try app.get("/p", {}, testRouteHandler);
    const out = try app.dispatch(testing.allocator, testRequest("GET /p", "", ""));
    defer testing.allocator.free(out);
    try testing.expect(std.mem.startsWith(u8, out, "HTTP/1.1 401"));
}

const Owned = struct {
    freed: *u32,
    fn deinit(self: *Owned) void {
        self.freed.* += 1;
    }
};

fn ownedHandler(_: *Owned, _: Request, res: Response) !void {
    res.setBody("owned") catch {};
    return error.Boom;
}

fn statusHandler(_: void, req: Request, res: Response, status_code: u16) void {
    res.setStatus(status_code);
    var buf: [64]u8 = undefined;
    res.setBody(std.fmt.bufPrint(&buf, "{d} at {s}", .{ status_code, req.path() }) catch "?") catch {};
}

test "routeWith owns its context, error handlers and !void handlers" {
    var freed: u32 = 0;
    var owned: Owned = .{ .freed = &freed };
    {
        var app = try App.init();
        defer app.deinit();
        try app.routeWith(.get, "/err", .{ .name = "err" }, &owned, ownedHandler, Owned.deinit);
        try app.onStatus(404, {}, statusHandler, null);
        const err_out = try app.dispatch(testing.allocator, testRequest("GET /err", "", ""));
        defer testing.allocator.free(err_out);
        try testing.expect(std.mem.startsWith(u8, err_out, "HTTP/1.1 500"));
        const nf = try app.dispatch(testing.allocator, testRequest("GET /nope", "", ""));
        defer testing.allocator.free(nf);
        try testing.expectEqualStrings("404 at /nope", bodyOf(nf));
        try testing.expectEqual(@as(u32, 0), freed);
    }
    try testing.expectEqual(@as(u32, 1), freed);
    // A rejected registration still releases an owned context.
    var app = try App.init();
    defer app.deinit();
    try testing.expectError(error.Route, app.routeWith(.unknown, "/x", .{}, &owned, ownedHandler, Owned.deinit));
    try testing.expectEqual(@as(u32, 2), freed);
    try testing.expectError(error.InteriorNul, app.routeWith(.get, "/x\x00y", .{}, &owned, ownedHandler, Owned.deinit));
    try testing.expectEqual(@as(u32, 3), freed);
    try testing.expectError(error.InteriorNul, app.routeWith(.get, "/xy", .{ .name = "a\x00b" }, &owned, ownedHandler, Owned.deinit));
    try testing.expectEqual(@as(u32, 4), freed);
    try testing.expectError(error.InteriorNul, app.get("/a\x00b", {}, testRouteHandler));
    try testing.expectError(error.InteriorNul, app.wsAllowOrigins("/w\x00", &.{"https://a.example"}));
    try testing.expectError(error.InteriorNul, app.wsAllowOrigins("/w", &.{"https://a\x00.example"}));
    try testing.expectError(error.InteriorNul, app.wsDeflate("/w\x00", false));
    try testing.expectError(error.InteriorNul, app.staticDir("/f\x00", ".", null));
    try testing.expectError(error.InteriorNul, app.staticDir("/f", ".\x00", null));
    try testing.expectError(error.InteriorNul, app.staticDir("/f", ".", "max-age=\x0060"));
    try testing.expectError(error.InteriorNul, app.useHttps("c\x00", "k"));
    try testing.expectError(error.InteriorNul, app.useHttps("c", "k\x00"));
}

test "nested in-memory dispatch preserves in_memory_dispatch flag" {
    var inner = try App.init();
    defer inner.deinit();
    try inner.get("/inner", {}, testRouteHandler);
    const Nested = struct {
        fn handle(sub: *App, req: Request, res: Response) void {
            const out = sub.dispatch(testing.allocator, testRequest("GET /inner", "", "")) catch {
                res.setStatus(500);
                return;
            };
            testing.allocator.free(out);
            deferAttemptHandler({}, req, res);
        }
    };
    var outer = try App.init();
    defer outer.deinit();
    try outer.get("/outer", &inner, Nested.handle);
    const out = try outer.dispatch(testing.allocator, testRequest("GET /outer", "", ""));
    defer testing.allocator.free(out);
    try testing.expect(std.mem.startsWith(u8, out, "HTTP/1.1 200"));
    try testing.expectEqualStrings("in-memory dispatch refused defer", bodyOf(out));
}

fn headerCounter(count: *usize, name: []const u8, _: []const u8) bool {
    if (std.ascii.eqlIgnoreCase(name, "x-a")) count.* += 1;
    return true;
}

fn accessorHandler(_: void, req: Request, res: Response) void {
    var n: usize = 0;
    _ = req.eachHeader(&n, headerCounter);
    var buf: [96]u8 = undefined;
    res.setBody(std.fmt.bufPrint(&buf, "{s}|{s}|{d}", .{ req.version(), req.queryString() orelse "-", n }) catch "?") catch {};
}

test "request accessors" {
    var app = try App.init();
    defer app.deinit();
    try app.get("/acc", {}, accessorHandler);
    const out = try app.dispatch(testing.allocator, testRequest("GET /acc?a=1&b=2", "X-A: 1\r\nX-A: 2\r\n", ""));
    defer testing.allocator.free(out);
    try testing.expectEqualStrings("HTTP/1.1|a=1&b=2|2", bodyOf(out));
}

test "functions with _Atomic parameters are declared by hand" {
    var guard: c_atomic.cwist_release_guard_t = .init(true);
    c_atomic.cwist_release_guard_init(&guard);
    try testing.expect(c_atomic.cwist_release_guard_acquire(&guard));
    try testing.expect(!c_atomic.cwist_release_guard_acquire(&guard));
    const loads = [_]std.atomic.Value(u32){ .init(5), .init(0) };
    try testing.expect(c_atomic.cwist_sched_p2c_select_worker(&loads, 2) < 2);
}
