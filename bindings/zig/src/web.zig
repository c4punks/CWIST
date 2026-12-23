//! Application services next to `App`: the standalone router, sessions,
//! configuration, logging, health probes, metrics, the in-process test
//! client, the Big Dumb Reply cache and small security helpers.

const std = @import("std");
const support = @import("support.zig");
const root = @import("cwist.zig");

const c = support.c;
const Error = root.Error;
const Request = root.Request;
const Response = root.Response;
const consume = support.consume;
const cString = support.cString;
const z = support.z;
const zOpt = support.zOpt;
const CwistString = support.CwistString;
const CwistBytes = support.CwistBytes;

// --- Router -------------------------------------------------------------

fn PlainHandler(comptime handler: anytype) type {
    return struct {
        fn call(req: [*c]c.cwist_http_request, res: [*c]c.cwist_http_response) callconv(.c) void {
            if (req == null or res == null) return;
            const response: Response = .{ .raw = res };
            const result = handler(Request{ .raw = req }, response);
            if (!support.succeeded(result) and !response.isDeferred()) {
                response.setStatus(500);
                response.setBody("Internal Server Error") catch {};
            }
        }
    };
}

/// A standalone router (`cwist_mux_router`), for code that dispatches
/// requests itself instead of through an `App`.
///
/// Handlers are `fn (Request, Response) void` (or `!void`; an error
/// answers 500) with `handle`, or carry a context with `handleWith`.
/// Owned by the caller; routes and groups must be set up
/// before requests are served, and `serve` may then run on several threads.
pub const Mux = struct {
    raw: *c.cwist_mux_router,

    pub fn init() Error!Mux {
        const raw = c.cwist_mux_router_create();
        if (raw == null) return error.NoMemory;
        return .{ .raw = raw };
    }

    /// Destroys the router and its routes. Destroy its groups first.
    pub fn deinit(self: Mux) void {
        c.cwist_mux_router_destroy(self.raw);
    }

    /// Registers `handler` for `method` and `path` (`:name` segments and a
    /// trailing `*` are supported).
    pub fn handle(self: Mux, method: root.Method, path: [:0]const u8, comptime handler: anytype) Error!void {
        const m = method.toC() orelse return error.Route;
        c.cwist_mux_handle(self.raw, m, try z(path), &PlainHandler(handler).call);
    }

    /// Registers `handler`, `fn (Context, Request, Response) void` (or
    /// `!void`), with a context. `deinit_fn` is null for a borrowed
    /// context that must outlive the router, or a function taking the
    /// context: it then runs once, in `deinit` of the router, or before
    /// this call returns an error. The handler runs on whichever thread
    /// calls `serve`, possibly several at once.
    pub fn handleWith(self: Mux, method: root.Method, path: [:0]const u8, context: anytype, comptime handler: anytype, comptime deinit_fn: anytype) Error!void {
        const Context = @TypeOf(context);
        const destroy = root.Destructor(Context, deinit_fn);
        const p = z(path) catch |e| {
            if (destroy) |d| d(support.ctxPtr(context));
            return e;
        };
        const m = method.toC() orelse {
            if (destroy) |d| d(support.ctxPtr(context));
            return error.Route;
        };
        if (!c.cwist_mux_handle_ex(self.raw, m, p, &root.Trampoline(Context, handler).call, support.ctxPtr(context), destroy)) return error.Route;
    }

    /// The route registered for `method` and `path`, for `Route.use`.
    pub fn find(self: Mux, method: root.Method, path: [:0]const u8) ?Route {
        const m = method.toC() orelse return null;
        if (support.hasNul(path)) return null;
        const route = c.cwist_mux_find_route(self.raw, m, path.ptr);
        if (route == null) return null;
        return .{ .raw = route };
    }

    /// A group that registers routes under `prefix`; owned by the caller.
    pub fn group(self: Mux, prefix: [:0]const u8) Error!Group {
        const g = c.cwist_mux_group_create(self.raw, try z(prefix));
        if (g == null) return error.NoMemory;
        return .{ .raw = g };
    }

    /// Runs the matching route (and its middleware). False when no route
    /// matches; the response is then untouched.
    pub fn serve(self: Mux, req: Request, res: Response) bool {
        const prev = root.enterInMemoryDispatch();
        defer root.leaveInMemoryDispatch(prev);
        return c.cwist_mux_serve(self.raw, req.raw, res.raw);
    }

    /// One registered route, valid while the router lives.
    pub const Route = struct {
        raw: *c.cwist_mux_route,

        /// Attaches middleware, `fn (Request, Response, *Next) void`, to
        /// this route. Middleware runs in registration order.
        pub fn use(self: Route, comptime mw_fn: fn (Request, Response, *root.Next) void) void {
            const Tramp = struct {
                fn call(req: [*c]c.cwist_http_request, res: [*c]c.cwist_http_response, next_func: c.cwist_handler_func) callconv(.c) void {
                    if (req == null or res == null) return;
                    var n: root.Next = .{ .raw_req = req, .raw_res = res, .raw_next = next_func };
                    mw_fn(.{ .raw = req }, .{ .raw = res }, &n);
                }
            };
            c.cwist_mux_route_use(self.raw, &Tramp.call);
        }
    };

    /// A path prefix for registering related routes. `deinit` frees the
    /// group only; its routes stay in the router.
    pub const Group = struct {
        raw: *c.cwist_mux_group,

        pub fn deinit(self: Group) void {
            c.cwist_mux_group_destroy(self.raw);
        }

        /// Registers `handler` at the group prefix joined with `path` by
        /// exactly one `/`.
        pub fn handle(self: Group, method: root.Method, path: [:0]const u8, comptime handler: anytype) Error!void {
            const m = method.toC() orelse return error.Route;
            c.cwist_mux_group_handle(self.raw, m, try z(path), &PlainHandler(handler).call);
        }

        /// `Mux.handleWith` under the group prefix. The router owns the
        /// context, not the group.
        pub fn handleWith(self: Group, method: root.Method, path: [:0]const u8, context: anytype, comptime handler: anytype, comptime deinit_fn: anytype) Error!void {
            const Context = @TypeOf(context);
            const destroy = root.Destructor(Context, deinit_fn);
            const p = z(path) catch |e| {
                if (destroy) |d| d(support.ctxPtr(context));
                return e;
            };
            const m = method.toC() orelse {
                if (destroy) |d| d(support.ctxPtr(context));
                return error.Route;
            };
            if (!c.cwist_mux_group_handle_ex(self.raw, m, p, &root.Trampoline(Context, handler).call, support.ctxPtr(context), destroy)) return error.Route;
        }
    };
};

// --- Sessions -----------------------------------------------------------

/// The signed cookie session of one request.
///
/// A view: the session belongs to the request and is freed with it, so
/// there is no `deinit`; `detach` turns it into an `OwnedSession`. Values returned by `get` are borrowed until the
/// key changes or the request ends. Used by the request's thread only.
pub const Session = struct {
    raw: *c.cwist_session_t,

    /// Loads the session from the request's cookie, or creates an empty
    /// one, and attaches it to the request. `middleware.session` does this
    /// (and `commit`) automatically; call it only without the middleware.
    pub fn start(app: *root.App, req: Request, res: Response) Error!Session {
        const raw = c.cwist_session_start(app.raw, req.raw, res.raw) orelse return error.NoMemory;
        return .{ .raw = raw };
    }

    pub fn get(self: Session, key: [:0]const u8) ?[:0]const u8 {
        if (support.hasNul(key)) return null;
        return cString(c.cwist_session_get(self.raw, key.ptr));
    }

    /// Sets `key` to a copy of `value`.
    pub fn set(self: Session, key: [:0]const u8, value: [:0]const u8) Error!void {
        if (c.cwist_session_set(self.raw, try z(key), try z(value)) != 0) return error.NoMemory;
    }

    pub fn delete(self: Session, key: [:0]const u8) void {
        if (support.hasNul(key)) return;
        c.cwist_session_delete(self.raw, key.ptr);
    }

    /// Marks the session for removal: the next `commit` clears the cookie.
    pub fn invalidate(self: Session) void {
        c.cwist_session_invalidate(self.raw);
    }

    /// Writes the session cookie to `res` when the session changed. Fails
    /// when the signed cookie would exceed 4096 bytes. The session
    /// middleware calls this after the handler.
    pub fn commit(self: Session, res: Response) Error!void {
        if (c.cwist_session_commit(self.raw, res.raw) != 0) return error.Rejected;
    }

    /// Takes the session away from `req`, for code that needs it longer
    /// than the request. Null when the request has no session. The
    /// request then has none: the session middleware writes no cookie
    /// for it (call `commit` yourself before the response is sent), and
    /// the flash helpers do nothing for the rest of the request.
    pub fn detach(req: Request) ?OwnedSession {
        const raw = c.cwist_session_detach(req.raw) orelse return null;
        return .{ .session = .{ .raw = raw } };
    }
};

/// A session detached from its request. `deinit` frees it, exactly once,
/// and before the app that started it is destroyed. Not synchronized: it
/// may move to another thread, used by one thread at a time.
pub const OwnedSession = struct {
    session: Session,

    pub fn deinit(self: OwnedSession) void {
        c.cwist_session_destroy(self.session.raw);
    }
};

// --- Configuration ------------------------------------------------------

/// Key/value configuration loaded from the environment and `.env` files.
/// Owned by the caller; not thread safe.
pub const Config = struct {
    raw: *c.cwist_config,

    pub fn init() Error!Config {
        const raw = c.cwist_config_create();
        if (raw == null) return error.NoMemory;
        return .{ .raw = raw };
    }

    pub fn deinit(self: Config) void {
        c.cwist_config_destroy(self.raw);
    }

    /// Loads every environment variable whose name starts with `prefix`.
    pub fn loadEnv(self: Config, prefix: [:0]const u8) Error!void {
        c.cwist_config_load_env(self.raw, try z(prefix));
    }

    /// Loads `KEY=value` lines from a file; a missing file loads nothing.
    pub fn loadFile(self: Config, path: [:0]const u8) Error!void {
        c.cwist_config_load_file(self.raw, try z(path));
    }

    /// The value of `key`, borrowed until the key is set again or the
    /// config is destroyed.
    pub fn get(self: Config, key: [:0]const u8) ?[:0]const u8 {
        if (support.hasNul(key)) return null;
        return cString(c.cwist_config_get(self.raw, key.ptr));
    }

    pub fn getInt(self: Config, key: [:0]const u8, default: i32) i32 {
        if (support.hasNul(key)) return default;
        return c.cwist_config_get_int(self.raw, key.ptr, default);
    }

    pub fn getBool(self: Config, key: [:0]const u8, default: bool) bool {
        if (support.hasNul(key)) return default;
        return c.cwist_config_get_bool(self.raw, key.ptr, default);
    }

    /// Sets `key` to a copy of `value`.
    pub fn set(self: Config, key: [:0]const u8, value: [:0]const u8) Error!void {
        c.cwist_config_set(self.raw, try z(key), try z(value));
    }
};

// --- Logging ------------------------------------------------------------

pub const LogLevel = enum {
    debug,
    info,
    warn,
    err,

    fn toC(self: LogLevel) c.cwist_log_level_t {
        return switch (self) {
            .debug => c.CWIST_LOG_DEBUG,
            .info => c.CWIST_LOG_INFO,
            .warn => c.CWIST_LOG_WARN,
            .err => c.CWIST_LOG_ERROR,
        };
    }
};

/// A named logger writing leveled lines to stdout and stderr. Messages
/// are passed as text, never as a C format string. Owned by the caller;
/// logging from several threads is safe, changing the level or colors
/// while others log is not.
pub const Logger = struct {
    raw: *c.cwist_logger,

    pub fn init(name: [:0]const u8) Error!Logger {
        const raw = c.cwist_logger_create(try z(name));
        if (raw == null) return error.NoMemory;
        return .{ .raw = raw };
    }

    pub fn deinit(self: Logger) void {
        c.cwist_logger_destroy(self.raw);
    }

    /// Sets the minimum level that is written.
    pub fn setLevel(self: Logger, level: LogLevel) void {
        c.cwist_logger_set_level(self.raw, level.toC());
    }

    pub fn setColors(self: Logger, enabled: bool) void {
        c.cwist_logger_set_colors(self.raw, enabled);
    }

    pub fn log(self: Logger, level: LogLevel, message: [:0]const u8) void {
        c.cwist_logger_log(self.raw, level.toC(), "%s", message.ptr);
    }

    pub fn debug(self: Logger, message: [:0]const u8) void {
        c.cwist_logger_debug(self.raw, "%s", message.ptr);
    }

    pub fn info(self: Logger, message: [:0]const u8) void {
        c.cwist_logger_info(self.raw, "%s", message.ptr);
    }

    pub fn warn(self: Logger, message: [:0]const u8) void {
        c.cwist_logger_warn(self.raw, "%s", message.ptr);
    }

    pub fn err(self: Logger, message: [:0]const u8) void {
        c.cwist_logger_error(self.raw, "%s", message.ptr);
    }

    /// Formats with `std.fmt` into a stack buffer (lines longer than 1023
    /// bytes are cut) and logs the result.
    pub fn print(self: Logger, level: LogLevel, comptime fmt: []const u8, args: anytype) void {
        var buf: [1024]u8 = undefined;
        const text: [:0]const u8 = std.mem.printSentinel(&buf, fmt, args, 0) catch blk: {
            // Too long: keep what fits. bufPrint fills the buffer before
            // it reports the overflow.
            _ = std.fmt.bufPrint(buf[0 .. buf.len - 1], fmt, args) catch {};
            buf[buf.len - 1] = 0;
            break :blk buf[0 .. buf.len - 1 :0];
        };
        self.log(level, text);
    }
};

/// The process-wide background log writer for loggers and the access-log
/// middleware. All functions are safe from any thread.
pub const log_async = struct {
    /// Starts the writer; `buffer_bytes` 0 selects 256 KiB per stream.
    /// False when it could not start (logging stays synchronous).
    pub fn start(buffer_bytes: usize) bool {
        return c.cwist_log_async_start(buffer_bytes);
    }

    /// Blocks until every line queued so far has been written.
    pub fn flush() void {
        c.cwist_log_async_flush();
    }

    /// Writes out queued lines and returns to synchronous output.
    pub fn stop() void {
        c.cwist_log_async_stop();
    }

    pub fn active() bool {
        return c.cwist_log_async_active();
    }
};

// --- Health -------------------------------------------------------------

/// Readiness probes behind `/healthz` (`App.enableHealthz`). The registry
/// is process-wide and thread safe.
pub const health = struct {
    pub const Status = enum {
        ok,
        degraded,
        fail,

        fn toC(self: Status) c.cwist_health_status_t {
            return switch (self) {
                .ok => c.CWIST_HEALTH_OK,
                .degraded => c.CWIST_HEALTH_DEGRADED,
                .fail => c.CWIST_HEALTH_FAIL,
            };
        }

        fn fromC(v: c.cwist_health_status_t) Status {
            return switch (v) {
                c.CWIST_HEALTH_OK => .ok,
                c.CWIST_HEALTH_DEGRADED => .degraded,
                else => .fail,
            };
        }
    };

    /// What a probe reports. `message` must stay valid after the probe
    /// returns (a literal or other static text): CWIST reads it later.
    pub const Report = struct {
        status: Status,
        message: ?[:0]const u8 = null,
    };

    /// One evaluated probe; the strings are borrowed from the registry.
    pub const Result = struct {
        name: [:0]const u8,
        status: Status,
        message: ?[:0]const u8,
    };

    /// Registers `probe(context) Report` under `name`, replacing a probe
    /// of the same name. `name` is comptime because CWIST keeps the
    /// pointer. `context` is borrowed until `unregister`. The probe runs
    /// on whichever thread serves `/healthz`.
    pub fn register(comptime name: [:0]const u8, context: anytype, comptime probe: anytype) bool {
        const Context = @TypeOf(context);
        support.checkContext(Context);
        const Tramp = struct {
            fn call(ctx: ?*anyopaque) callconv(.c) c.cwist_health_probe_t {
                const report: Report = probe(support.ctxCast(Context, ctx));
                return .{
                    .name = name.ptr,
                    .status = report.status.toC(),
                    .message = if (report.message) |m| m.ptr else null,
                };
            }
        };
        return c.cwist_healthz_register(name.ptr, &Tramp.call, support.ctxPtr(context));
    }

    /// `register` with an owned context: `deinit_fn(context)` runs
    /// exactly once when the registration ends, which is `unregister`, a
    /// later registration of the same name, or this call failing (it
    /// then runs before the call returns). It may run on a thread that is
    /// evaluating probes, after `unregister` returned. The registry is
    /// never torn down: a probe still registered at exit is not released.
    /// A `Report.message` must not point into storage `deinit_fn` frees.
    pub fn registerWith(comptime name: [:0]const u8, context: anytype, comptime probe: anytype, comptime deinit_fn: anytype) bool {
        const Context = @TypeOf(context);
        support.checkContext(Context);
        const Tramp = struct {
            fn call(ctx: ?*anyopaque) callconv(.c) c.cwist_health_probe_t {
                const report: Report = probe(support.ctxCast(Context, ctx));
                return .{
                    .name = name.ptr,
                    .status = report.status.toC(),
                    .message = if (report.message) |m| m.ptr else null,
                };
            }
        };
        return c.cwist_healthz_register_ex(name.ptr, &Tramp.call, support.ctxPtr(context), root.Destructor(Context, deinit_fn));
    }

    pub fn unregister(name: [:0]const u8) void {
        if (support.hasNul(name)) return;
        c.cwist_healthz_unregister(name.ptr);
    }

    pub const Summary = struct {
        results: []const Result,
        overall: Status,
    };

    /// Runs every probe (at most `out.len`, and at most 32) and returns
    /// the results with the aggregate status: ok only when all are ok,
    /// fail when any failed.
    pub fn run(out: []Result) Summary {
        var raw: [32]c.cwist_health_probe_t = undefined;
        var count: usize = 0;
        var overall: c.cwist_health_status_t = c.CWIST_HEALTH_OK;
        c.cwist_healthz_run(&raw, @min(raw.len, out.len), &count, &overall);
        const written = @min(count, @min(raw.len, out.len));
        for (raw[0..written], 0..) |p, i| {
            out[i] = .{
                .name = cString(p.name) orelse "",
                .status = Status.fromC(p.status),
                .message = cString(p.message),
            };
        }
        return .{ .results = out[0..written], .overall = Status.fromC(overall) };
    }

    /// Fills `res` with the health JSON: 200 when everything is ok, 503
    /// otherwise.
    pub fn respond(res: Response) void {
        c.cwist_app_healthz(res.raw);
    }

    /// Probe kind bitmask for liveness and readiness filtering.
    pub const Kind = enum(c_int) {
        liveness = c.CWIST_HEALTHZ_LIVENESS,
        readiness = c.CWIST_HEALTHZ_READINESS,
        all = c.CWIST_HEALTHZ_ALL,
    };

    /// Registers a probe tagged with liveness/readiness kind flags on the
    /// default process-wide registry. `name` is copied by CWIST and may be
    /// removed with `unregister`. `context` is borrowed until `unregister`.
    pub fn registerKind(comptime name: [:0]const u8, kind: Kind, context: anytype, comptime probe: anytype) Error!void {
        const Context = @TypeOf(context);
        support.checkContext(Context);
        const Tramp = struct {
            fn call(ctx: ?*anyopaque) callconv(.c) c.cwist_health_probe_t {
                const report: Report = probe(support.ctxCast(Context, ctx));
                return .{
                    .name = name.ptr,
                    .status = report.status.toC(),
                    .message = if (report.message) |m| m.ptr else null,
                };
            }
        };
        if (!consume(c.cwist_healthz_add_probe_ex(null, try z(name), &Tramp.call, support.ctxPtr(context), @backingInt(kind)))) {
            return error.Config;
        }
    }

    /// Evaluates probes matching `kind` on the default registry and
    /// optionally writes the JSON summary payload into `out_json`. Returns
    /// true when the overall status is `.ok` (and JSON serialization
    /// succeeded if `out_json` was provided).
    pub fn checkKind(kind: Kind, out_json: ?[]u8) bool {
        if (out_json) |buf| {
            if (buf.len > 0) buf[0] = 0;
            return c.cwist_healthz_check_kind(null, @backingInt(kind), buf.ptr, buf.len);
        }
        return c.cwist_healthz_check_kind(null, @backingInt(kind), null, 0);
    }
};

// --- Metrics ------------------------------------------------------------

/// The process-wide metrics registry behind `/metrics`. Every update is
/// atomic, so all functions are safe from any thread.
pub const metrics = struct {
    /// The framework's metrics.
    pub const Id = enum(c_uint) {
        uring_sqes_pending = c.CWIST_METRIC_URING_SQES_PENDING,
        uring_buffers_active = c.CWIST_METRIC_URING_BUFFERS_ACTIVE,
        streams_http2 = c.CWIST_METRIC_STREAMS_HTTP2,
        streams_http3 = c.CWIST_METRIC_STREAMS_HTTP3,
        flow_window_health = c.CWIST_METRIC_FLOW_WINDOW_HEALTH,
        validation_errors = c.CWIST_METRIC_VALIDATION_ERRORS,
        requests_total = c.CWIST_METRIC_REQUESTS_TOTAL,
        request_duration_ns = c.CWIST_METRIC_REQUEST_DURATION_NS,
        http_header_overflow = c.CWIST_METRIC_HTTP_HEADER_OVERFLOW,
        h2_headers_dropped = c.CWIST_METRIC_H2_HEADERS_DROPPED,
        http_continuation_shed = c.CWIST_METRIC_HTTP_CONTINUATION_SHED,
        tls_handshakes_total = c.CWIST_METRIC_TLS_HANDSHAKES_TOTAL,
        tls_handshakes_resumed = c.CWIST_METRIC_TLS_HANDSHAKES_RESUMED,
        tls_connections_active = c.CWIST_METRIC_TLS_CONNECTIONS_ACTIVE,
        tls_handshakes_tls12 = c.CWIST_METRIC_TLS_HANDSHAKES_TLS12,
        tls_handshakes_tls13 = c.CWIST_METRIC_TLS_HANDSHAKES_TLS13,
        tls_ciphers_aes128_gcm = c.CWIST_METRIC_TLS_CIPHERS_AES128_GCM,
        tls_ciphers_aes256_gcm = c.CWIST_METRIC_TLS_CIPHERS_AES256_GCM,
        tls_ciphers_chacha20 = c.CWIST_METRIC_TLS_CIPHERS_CHACHA20,
        tls_ciphers_other = c.CWIST_METRIC_TLS_CIPHERS_OTHER,
        http_idle_reaped = c.CWIST_METRIC_HTTP_IDLE_REAPED,
    };

    /// Adds 1 to a counter.
    pub fn inc(id: Id) void {
        c.cwist_metric_inc(c.cwist_metrics_registry(), @backingInt(id));
    }

    /// Adds `delta` to a counter.
    pub fn add(id: Id, delta: u64) void {
        c.cwist_metric_add(c.cwist_metrics_registry(), @backingInt(id), delta);
    }

    /// Sets a gauge to an absolute value.
    pub fn set(id: Id, value: f64) void {
        c.cwist_metric_set_f64(c.cwist_metrics_registry(), @backingInt(id), value);
    }

    /// Records one observation of a histogram-like metric.
    pub fn observe(id: Id, value: f64) void {
        c.cwist_metric_observe_f64(c.cwist_metrics_registry(), @backingInt(id), value);
    }

    /// The raw stored value: counters and gauges are scaled by 1000.
    pub fn load(id: Id) u64 {
        return c.cwist_metric_load(c.cwist_metrics_registry(), @backingInt(id));
    }

    /// Sets every metric back to zero.
    pub fn reset() void {
        c.cwist_metrics_reset(c.cwist_metrics_registry());
    }

    /// All metrics in Prometheus text format, allocated with `allocator`.
    pub fn renderPrometheus(allocator: std.mem.Allocator) (Error || std.mem.Allocator.Error)![]u8 {
        const text = c.cwist_metrics_render_prometheus(c.cwist_metrics_registry());
        if (text == null) return error.NoMemory;
        defer c.cwist_free(text);
        return allocator.dupe(u8, std.mem.span(@as([*:0]const u8, @ptrCast(text))));
    }

    /// Fills `res` with the Prometheus snapshot and its Content-Type.
    pub fn respond(res: Response) void {
        c.cwist_metrics_serve_http(res.raw);
    }
};

// --- Test client --------------------------------------------------------

/// An in-process HTTP client for tests: requests run through the app's
/// router and middleware without a socket, and cookies set by responses
/// are kept in a jar and sent back.
///
/// Every request returns an `OwnedResponse` the caller destroys. The
/// client borrows the app, which must outlive it. Not thread safe.
pub const TestClient = struct {
    raw: *c.cwist_test_client,

    pub const Pair = struct { [:0]const u8, [:0]const u8 };

    pub const RequestOptions = struct {
        /// Request body; may be binary.
        body: ?[]const u8 = null,
        content_type: ?[:0]const u8 = null,
        /// Extra request headers (at most 16).
        headers: []const Pair = &.{},
        /// Cookies for this request only, next to the jar (at most 16).
        cookies: []const Pair = &.{},
        /// Raw query string without the `?`.
        query_string: ?[:0]const u8 = null,
    };

    pub fn init(app: *root.App) Error!TestClient {
        const raw = c.cwist_test_client_create(app.raw);
        if (raw == null) return error.NoMemory;
        return .{ .raw = raw };
    }

    pub fn deinit(self: TestClient) void {
        c.cwist_test_client_destroy(self.raw);
    }

    fn own(res: [*c]c.cwist_http_response) Error!root.OwnedResponse {
        if (res == null) return error.Dispatch;
        return .{ .raw = res };
    }

    /// `path` may carry a `?query` suffix.
    pub fn get(self: TestClient, path: [:0]const u8) Error!root.OwnedResponse {
        const prev = root.enterInMemoryDispatch();
        defer root.leaveInMemoryDispatch(prev);
        return own(c.cwist_test_client_get(self.raw, try z(path)));
    }

    pub fn post(self: TestClient, path: [:0]const u8, body: [:0]const u8) Error!root.OwnedResponse {
        const prev = root.enterInMemoryDispatch();
        defer root.leaveInMemoryDispatch(prev);
        return own(c.cwist_test_client_post(self.raw, try z(path), try z(body)));
    }

    /// POST with `Content-Type: application/json`.
    pub fn postJson(self: TestClient, path: [:0]const u8, json: [:0]const u8) Error!root.OwnedResponse {
        const prev = root.enterInMemoryDispatch();
        defer root.leaveInMemoryDispatch(prev);
        return own(c.cwist_test_client_post_json(self.raw, try z(path), try z(json)));
    }

    pub fn put(self: TestClient, path: [:0]const u8, body: [:0]const u8) Error!root.OwnedResponse {
        const prev = root.enterInMemoryDispatch();
        defer root.leaveInMemoryDispatch(prev);
        return own(c.cwist_test_client_put(self.raw, try z(path), try z(body)));
    }

    pub fn delete(self: TestClient, path: [:0]const u8) Error!root.OwnedResponse {
        const prev = root.enterInMemoryDispatch();
        defer root.leaveInMemoryDispatch(prev);
        return own(c.cwist_test_client_delete(self.raw, try z(path)));
    }

    pub fn patch(self: TestClient, path: [:0]const u8, body: [:0]const u8) Error!root.OwnedResponse {
        const prev = root.enterInMemoryDispatch();
        defer root.leaveInMemoryDispatch(prev);
        return own(c.cwist_test_client_patch(self.raw, try z(path), try z(body)));
    }

    /// A request with full control over body, headers, cookies and query.
    pub fn request(self: TestClient, method: root.Method, path: [:0]const u8, options: RequestOptions) Error!root.OwnedResponse {
        const m = method.toC() orelse return error.Dispatch;
        var headers: [16]c.cwist_test_client_kv = undefined;
        var cookies: [16]c.cwist_test_client_kv = undefined;
        if (options.headers.len > headers.len or options.cookies.len > cookies.len) return error.Rejected;
        for (options.headers, 0..) |h, i| headers[i] = .{ .key = try z(h[0]), .value = try z(h[1]) };
        for (options.cookies, 0..) |k, i| cookies[i] = .{ .key = try z(k[0]), .value = try z(k[1]) };
        var opts = std.mem.zeroes(c.cwist_test_client_request_options);
        if (options.body) |b| {
            // A zero body_len makes C call strlen(), so an empty body is
            // passed as no body.
            if (b.len > 0) {
                opts.body = b.ptr;
                opts.body_len = b.len;
            }
        }
        opts.content_type = try zOpt(options.content_type);
        if (options.headers.len > 0) opts.headers = &headers;
        opts.header_count = options.headers.len;
        if (options.cookies.len > 0) opts.cookies = &cookies;
        opts.cookie_count = options.cookies.len;
        opts.query_string = try zOpt(options.query_string);
        const prev = root.enterInMemoryDispatch();
        defer root.leaveInMemoryDispatch(prev);
        return own(c.cwist_test_client_request_ex(self.raw, m, try z(path), &opts));
    }

    /// POST of one file as `multipart/form-data`.
    pub fn postMultipart(
        self: TestClient,
        path: [:0]const u8,
        field_name: [:0]const u8,
        file_name: [:0]const u8,
        content_type: [:0]const u8,
        data: []const u8,
    ) Error!root.OwnedResponse {
        const prev = root.enterInMemoryDispatch();
        defer root.leaveInMemoryDispatch(prev);
        return own(c.cwist_test_client_post_multipart(
            self.raw,
            try z(path),
            try z(field_name),
            try z(file_name),
            try z(content_type),
            data.ptr,
            data.len,
        ));
    }

    /// Puts a cookie into the jar; `path` null means "/".
    pub fn setCookie(self: TestClient, name: [:0]const u8, value: [:0]const u8, path: ?[:0]const u8) Error!void {
        c.cwist_test_client_set_cookie(self.raw, try z(name), try z(value), try zOpt(path));
    }

    /// A cookie from the jar, borrowed until the jar changes.
    pub fn getCookie(self: TestClient, name: [:0]const u8) ?[:0]const u8 {
        if (support.hasNul(name)) return null;
        return cString(c.cwist_test_client_get_cookie(self.raw, name.ptr));
    }

    pub fn clearCookies(self: TestClient) void {
        c.cwist_test_client_clear_cookies(self.raw);
    }
};

// --- Big Dumb Reply -----------------------------------------------------

/// A cache of serialized HTTP responses keyed by method and path, as the
/// server uses for repeated requests. Reads and writes are lock free and
/// safe from several threads. Owned by the caller; `deinit` must not run
/// while another thread still uses the cache or holds a `Pinned`.
pub const Bdr = struct {
    raw: *c.cwist_bdr_t,

    pub fn init() Error!Bdr {
        const raw = c.cwist_bdr_create() orelse return error.NoMemory;
        return .{ .raw = raw };
    }

    pub fn deinit(self: Bdr) void {
        c.cwist_bdr_destroy(self.raw);
    }

    /// Sets the limits; 0 keeps a default.
    pub fn setLimits(self: Bdr, max_bytes: usize, max_entry_age_sec: u32, revalidate_hits: u64) void {
        c.cwist_bdr_set_limits(self.raw, max_bytes, max_entry_age_sec, revalidate_hits);
    }

    /// Offers a response to the cache (copied). It is served once the
    /// same content has been seen again, that is once it proved stable.
    pub fn put(self: Bdr, method: [:0]const u8, path: [:0]const u8, data: []const u8) Error!void {
        c.cwist_bdr_put(self.raw, try z(method), try z(path), data.ptr, data.len);
    }

    /// Caches a response (copied) that is served from the first request.
    pub fn putFixed(self: Bdr, method: [:0]const u8, path: [:0]const u8, data: []const u8) Error!void {
        c.cwist_bdr_put_fixed(self.raw, try z(method), try z(path), data.ptr, data.len);
    }

    /// Like `putFixed`, with a hook that runs on every hit:
    /// `refresh(context) ?CwistString` returns null to keep the cached
    /// response, or a new serialized response whose ownership moves to
    /// the cache. `context` is borrowed and must outlive the cache; the
    /// hook may run on several threads at once.
    pub fn putRevalidatable(
        self: Bdr,
        method: [:0]const u8,
        path: [:0]const u8,
        data: []const u8,
        context: anytype,
        comptime refresh: anytype,
    ) Error!void {
        const Context = @TypeOf(context);
        support.checkContext(Context);
        const Tramp = struct {
            fn call(arg: ?*anyopaque, out_data: [*c]?*anyopaque, out_len: [*c]usize, out_free: [*c]?*const fn (?*anyopaque) callconv(.c) void) callconv(.c) bool {
                const fresh: ?CwistString = refresh(support.ctxCast(Context, arg));
                const blob = fresh orelse return false;
                if (blob.len == 0) {
                    blob.deinit();
                    return false;
                }
                // The cache frees the buffer later, possibly on another thread.
                _ = c.cwist_gc_scope_disown(blob.ptr);
                out_data.* = blob.ptr;
                out_len.* = blob.len;
                out_free.* = &c.cwist_free;
                return true;
            }
        };
        c.cwist_bdr_put_revalidatable(self.raw, try z(method), try z(path), data.ptr, data.len, &Tramp.call, support.ctxPtr(context));
    }

    /// A copy of the cached response, owned by the caller; null on a miss.
    pub fn copyGet(self: Bdr, method: [:0]const u8, path: [:0]const u8) ?CwistBytes {
        if (support.hasNul(method) or support.hasNul(path)) return null;
        var len: usize = 0;
        const p = c.cwist_bdr_copy_get(self.raw, method.ptr, path.ptr, &len) orelse return null;
        return CwistBytes.take(@ptrCast(p), len);
    }

    /// The cached response without a copy, pinned so a concurrent update
    /// cannot free it. Call `Pinned.release` on the same thread when done.
    pub fn getPinned(self: Bdr, method: [:0]const u8, path: [:0]const u8) ?Pinned {
        if (support.hasNul(method) or support.hasNul(path)) return null;
        var len: usize = 0;
        var pin: [*c]c.bdr_blob_t = null;
        const p = c.cwist_bdr_get_pinned(self.raw, method.ptr, path.ptr, &len, &pin) orelse return null;
        return .{ .bytes = @as([*]const u8, @ptrCast(p))[0..len], .pin = pin };
    }

    pub const Pinned = struct {
        /// The serialized response, valid until `release`.
        bytes: []const u8,
        pin: [*c]c.bdr_blob_t,

        pub fn release(self: Pinned) void {
            c.cwist_bdr_unpin(self.pin);
        }
    };
};

// --- Security helpers ---------------------------------------------------

/// Whether `input` passes the WAF-lite signatures (no SQL injection or
/// script patterns). A tripwire, not a security boundary.
pub fn wafIsSafe(input: []const u8) bool {
    return c.cwist_waf_is_safe(input.ptr, input.len);
}

/// Registers a custom case-insensitive WAF signature pattern.
pub fn wafAddRule(pattern: [:0]const u8) Error!void {
    if (c.cwist_waf_add_rule(try z(pattern)) != 0) return error.Config;
}

/// Toggles WAF audit (detect-only) mode. When `audit_only` is true,
/// flagged requests are logged and marked with `X-WAF-Audit: flagged`
/// instead of being blocked.
pub fn wafSetAuditMode(audit_only: bool) void {
    c.cwist_waf_set_audit_mode(audit_only);
}

/// `input` with HTML special characters escaped; owned by the caller.
pub fn sanitizeHtml(input: [:0]const u8) Error!CwistString {
    return CwistString.take(c.cwist_sanitize_html(try z(input))) orelse error.NoMemory;
}

// --- Small types used by `App` ------------------------------------------

/// Metadata of the generated OpenAPI document. Null fields use CWIST's
/// defaults; the strings are copied.
pub const OpenApiMeta = struct {
    title: ?[:0]const u8 = null,
    version: ?[:0]const u8 = null,
    description: ?[:0]const u8 = null,
    server_url: ?[:0]const u8 = null,

    pub fn toC(self: OpenApiMeta) Error!c.cwist_openapi_meta_t {
        return .{
            .title = try zOpt(self.title),
            .version = try zOpt(self.version),
            .description = try zOpt(self.description),
            .server_url = try zOpt(self.server_url),
        };
    }
};

/// Configuration of `middleware.otelTrace`. Null and 0 select the
/// defaults; the strings are copied.
pub const OtelConfig = struct {
    /// OTLP/HTTP traces URL (default "http://localhost:4318/v1/traces").
    endpoint: ?[:0]const u8 = null,
    service_name: ?[:0]const u8 = null,
    queue_cap: usize = 0,
    batch_size: usize = 0,

    pub fn toC(self: OtelConfig) Error!c.cwist_otel_cfg_t {
        return .{
            .endpoint = try zOpt(self.endpoint),
            .service_name = try zOpt(self.service_name),
            .queue_cap = self.queue_cap,
            .batch_size = self.batch_size,
        };
    }
};

/// A relational database server CWIST can detect by its wire protocol.
pub const RdbmsProvider = enum {
    none,
    postgres,
    mysql,
    mariadb,
    oracle,
    mssql,

    pub fn toC(self: RdbmsProvider) c.cwist_rdbms_provider_t {
        return switch (self) {
            .none => c.CWIST_RDBMS_NONE,
            .postgres => c.CWIST_RDBMS_POSTGRES,
            .mysql => c.CWIST_RDBMS_MYSQL,
            .mariadb => c.CWIST_RDBMS_MARIADB,
            .oracle => c.CWIST_RDBMS_ORACLE,
            .mssql => c.CWIST_RDBMS_MSSQL,
        };
    }

    pub fn fromC(v: c.cwist_rdbms_provider_t) RdbmsProvider {
        return switch (v) {
            c.CWIST_RDBMS_POSTGRES => .postgres,
            c.CWIST_RDBMS_MYSQL => .mysql,
            c.CWIST_RDBMS_MARIADB => .mariadb,
            c.CWIST_RDBMS_ORACLE => .oracle,
            c.CWIST_RDBMS_MSSQL => .mssql,
            else => .none,
        };
    }

    /// The display name ("PostgreSQL").
    pub fn name(self: RdbmsProvider) [:0]const u8 {
        return cString(c.cwist_rdbms_provider_name(self.toC())) orelse "";
    }

    /// Connects to 127.0.0.1:`port` and detects the server by its wire
    /// protocol; `.none` when nothing answered or it was not recognised.
    pub fn probePort(port: u16) RdbmsProvider {
        return fromC(c.cwist_rdbms_probe_port(port));
    }
};

/// A request whose body is fed piece by piece before it is dispatched
/// with a streaming response, for hosts that cannot hold a large upload
/// in one buffer.
///
/// Owned by the caller until `dispatch` or `abort`, each of which
/// consumes it. Not thread safe.
pub const StreamRequest = struct {
    raw: *c.cwist_stream_req_t,

    /// `head` is the request line and headers, up to and including the
    /// blank line. A body needs a `Content-Length` header.
    pub fn begin(head: []const u8) Error!StreamRequest {
        const raw = c.cwist_stream_req_begin(head.ptr, head.len) orelse return error.NoMemory;
        return .{ .raw = raw };
    }

    /// Feeds one body chunk (copied). Feeding more than the declared
    /// length is an error.
    pub fn feed(self: StreamRequest, chunk: []const u8) Error!void {
        if (c.cwist_stream_req_feed(self.raw, chunk.ptr, chunk.len) != 0) return error.Rejected;
    }

    /// Declares the body complete; fails when it is short.
    pub fn end(self: StreamRequest) Error!void {
        if (c.cwist_stream_req_end(self.raw) != 0) return error.Rejected;
    }

    /// Dispatches the request through `app` and streams the response to
    /// `sink` as in `App.dispatchStream`. Consumes the request whatever
    /// the outcome.
    pub fn dispatch(
        self: StreamRequest,
        app: *root.App,
        context: anytype,
        comptime sink: fn (@TypeOf(context), []const u8) bool,
    ) Error!void {
        const prev = root.enterInMemoryDispatch();
        defer root.leaveInMemoryDispatch(prev);
        const rc = c.cwist_stream_req_dispatch(self.raw, app.raw, &root.SinkTrampoline(@TypeOf(context), sink).call, support.ctxPtr(context));
        if (rc == -2) return error.Closed;
        if (rc != 0) return error.Dispatch;
    }

    /// Frees the request without dispatching it.
    pub fn abort(self: StreamRequest) void {
        c.cwist_stream_req_destroy(self.raw);
    }
};

/// Fills in defaults for the tuning environment variables from
/// `CWIST_PROFILE` ("performance", "lowmem", "lowlat", "default"). `listen`
/// does this itself; call it earlier only when something reads those
/// variables before the server starts.
pub fn applyProfile() void {
    c.cwist_apply_profile();
}

/// Installs the SIGTERM and SIGINT handlers that request a graceful
/// shutdown. `listen` installs and removes them itself.
pub fn installSignalHandlers() void {
    c.cwist_shutdown_install_handlers();
}

/// Puts back the handlers that were in place before
/// `installSignalHandlers`.
pub fn restoreSignalHandlers() void {
    c.cwist_shutdown_restore_handlers();
}
