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

/// The raw C API, for anything this module does not wrap yet.
pub const c = @import("c");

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

    fn toC(self: Method) ?c.cwist_http_method_t {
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
pub const BuiltinMiddleware = struct {
    func: c.cwist_middleware_func,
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
    pub fn requestId(header_name: ?[:0]const u8) BuiltinMiddleware {
        const ptr: [*c]const u8 = if (header_name) |h| h.ptr else null;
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
        const func = c.cwist_mw_cors_allow_origin(origin.ptr);
        if (func == null) return error.Middleware;
        return .{ .func = func };
    }

    /// JWT bearer-token authentication middleware.
    ///
    /// CWIST keeps the secret pointer for the rest of the process, so the
    /// secret is copied into memory that is never freed; the caller's slice
    /// only has to live for this call. One copy per call: create the
    /// middleware once, not per request.
    pub fn jwtAuth(secret: [:0]const u8) Error!BuiltinMiddleware {
        const owned = std.heap.page_allocator.dupeSentinel(u8, secret, 0) catch return error.Middleware;
        const func = c.cwist_mw_jwt_auth(owned.ptr);
        if (func == null) {
            std.heap.page_allocator.free(owned);
            return error.Middleware;
        }
        return .{ .func = func };
    }

    /// Response compression middleware. Registers backend compression algorithms.
    /// The backends are registered once per process, also when several
    /// threads call this at the same time.
    pub fn compress(min_body_size: usize) BuiltinMiddleware {
        registerBackendsOnce();
        return .{ .func = c.cwist_mw_compress(min_body_size) };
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

/// Checks a `cwist_error_t` and releases it, as C callers must.
fn consume(err_in: c.cwist_error_t) bool {
    var err = err_in;
    const ok = c.cwist_error_is_ok_extern(&err);
    c.cwist_error_dispose(&err);
    return ok;
}

/// Bytes of a `cwist_sstring`, or "" when it is NULL or empty.
fn sstringBytes(s: [*c]c.cwist_sstring) []const u8 {
    if (s == null) return "";
    const str = s.*;
    if (str.data == null or str.size == 0) return "";
    return str.data[0..str.size];
}

/// A NUL-terminated C string returned by CWIST, or null.
fn cString(p: [*c]const u8) ?[]const u8 {
    if (p == null) return null;
    return std.mem.span(@as([*:0]const u8, @ptrCast(p)));
}

/// The request a handler receives; a view for one handler call.
pub const Request = struct {
    raw: *c.cwist_http_request,

    /// The request method.
    pub fn method(self: Request) Method {
        return switch (self.raw.method) {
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

    /// The request path without the query string, e.g. "/users/7".
    pub fn path(self: Request) []const u8 {
        return sstringBytes(self.raw.path);
    }

    /// The request body.
    pub fn body(self: Request) []const u8 {
        return sstringBytes(self.raw.body);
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
    pub fn header(self: Request, name: [:0]const u8) ?[]const u8 {
        return cString(c.cwist_http_header_get(self.raw.headers, name.ptr));
    }

    /// A path parameter captured by a `:name` segment of the route.
    pub fn param(self: Request, name: [:0]const u8) ?[]const u8 {
        if (self.raw.path_params == null) return null;
        return cString(c.cwist_query_map_get(self.raw.path_params, name.ptr));
    }

    /// A query-string parameter (`?name=value`).
    pub fn query(self: Request, name: [:0]const u8) ?[]const u8 {
        if (self.raw.query_params == null) return null;
        return cString(c.cwist_query_map_get(self.raw.query_params, name.ptr));
    }
};

/// The response a handler fills in; a view for one handler call.
pub const Response = struct {
    raw: *c.cwist_http_response,

    /// Returns true if the response was deferred.
    pub fn isDeferred(self: Response) bool {
        return self.raw.deferred;
    }

    /// Returns the status code, or 0 if deferred.
    pub fn status(self: Response) u16 {
        if (self.isDeferred()) return 0;
        return self.raw.status_code;
    }

    /// Sets the status code, e.g. 201. Ignored if deferred.
    pub fn setStatus(self: Response, code: u16) void {
        if (self.isDeferred()) return;
        self.raw.status_code = code;
    }

    /// Replaces the response body. CWIST copies the bytes.
    pub fn setBody(self: Response, bytes: []const u8) Error!void {
        if (self.isDeferred()) return error.Deferred;
        if (self.raw.body == null) return error.Body;
        if (!consume(c.cwist_sstring_assign_len(self.raw.body, bytes.ptr, bytes.len))) {
            return error.Body;
        }
    }

    /// Adds a response header. CWIST copies both strings and rejects names
    /// or values containing CR or LF.
    pub fn addHeader(self: Response, name: [:0]const u8, value: [:0]const u8) Error!void {
        if (self.isDeferred()) return error.Deferred;
        if (!consume(c.cwist_http_header_add(&self.raw.headers, name.ptr, value.ptr))) {
            return error.Header;
        }
    }
};

/// An independently-allocated HTTP response object owned by the caller.
/// Used for constructing full responses (e.g. for `AsyncResponse.respondWith`).
pub const OwnedResponse = struct {
    raw: *c.cwist_http_response,

    /// Allocates a new empty HTTP response.
    pub fn init() Error!OwnedResponse {
        const ptr = c.cwist_http_response_create();
        if (ptr == null) return error.Body;
        return .{ .raw = ptr };
    }

    /// Destroys the response and frees all associated memory.
    pub fn deinit(self: *OwnedResponse) void {
        c.cwist_http_response_destroy(self.raw);
        self.* = undefined;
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
        if (!consume(c.cwist_http_header_add(&self.raw.headers, name.ptr, value.ptr))) {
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
    raw: std.atomic.Value(?*c.cwist_async),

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
        self.* = .{ .raw = .init(handle) };
        return self;
    }

    fn take(self: *AsyncResponse) ?*c.cwist_async {
        return self.raw.swap(null, .acq_rel);
    }

    /// Sets a timeout in milliseconds. If still pending upon expiry, answers with 504.
    pub fn setTimeout(self: *AsyncResponse, ms: u64) void {
        if (self.raw.load(.acquire)) |raw| c.cwist_async_set_timeout(raw, ms);
    }

    /// Completes the exchange with a status code, content-type and body.
    /// Returns true if this was the first completion call to win.
    pub fn respond(self: *AsyncResponse, status_code: u16, content_type: [:0]const u8, body_bytes: []const u8) bool {
        const raw = self.take() orelse return false;
        const ok = c.cwist_async_respond(
            raw,
            status_code,
            content_type.ptr,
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
fn Trampoline(comptime Context: type, comptime handler: anytype) type {
    checkContext(Context);
    return struct {
        fn call(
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

fn checkContext(comptime Context: type) void {
    switch (@typeInfo(Context)) {
        .void, .pointer => {},
        else => @compileError("a context must be a pointer or void, not " ++ @typeName(Context)),
    }
}

/// The C user context for a Zig context.
fn ctxPtr(context: anytype) ?*anyopaque {
    const Context = @TypeOf(context);
    if (Context == void) return null;
    return @ptrCast(@constCast(context));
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
fn Destructor(comptime Context: type, comptime deinit_fn: anytype) c.cwist_handler_ctx_destroy_func {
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
        const err = c.cwist_app_use_ex(self.raw, mw.func, null, null, null);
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
        const err = register(self.raw, path.ptr, &Trampoline(Context, handler).call, ctxPtr(context), null);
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
        const err = c.cwist_app_route_ex(
            self.raw,
            c_method,
            path.ptr,
            if (options.name) |n| n.ptr else null,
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
        checkContext(Context);
        const Tramp = struct {
            fn call(user_ctx: ?*anyopaque, ws: [*c]c.cwist_websocket) callconv(.c) void {
                if (ws == null) return;
                const typed: Context = if (Context == void) {} else @ptrCast(@alignCast(user_ctx.?));
                var conn: WebSocket = .{ .raw = ws };
                handler(typed, &conn);
            }
        };
        const err = c.cwist_app_ws_opt_ex(self.raw, path.ptr, &Tramp.call, 0, ctxPtr(context), Destructor(Context, deinit_fn));
        if (!consume(err)) return error.Route;
    }

    /// Restricts the `Origin` values a WebSocket route accepts: exact
    /// origins or "same-origin" (RFC 6455 section 10.2). An empty list
    /// removes the restriction. At most 32 origins.
    pub fn wsAllowOrigins(self: *App, path: [:0]const u8, origins: []const [:0]const u8) Error!void {
        var ptrs: [32][*c]const u8 = undefined;
        if (origins.len > ptrs.len) return error.Config;
        for (origins, 0..) |o, i| ptrs[i] = o.ptr;
        const list: [*c]const [*c]const u8 = if (origins.len == 0) null else &ptrs;
        if (!c.cwist_app_ws_allow_origins(self.raw, path.ptr, list, origins.len)) return error.Config;
    }

    /// Turns RFC 7692 permessage-deflate on or off for one WebSocket route.
    pub fn wsDeflate(self: *App, path: [:0]const u8, enabled: bool) Error!void {
        if (!c.cwist_app_ws_set_deflate(self.raw, path.ptr, enabled)) return error.Config;
    }

    /// Serves the files under `directory` at `url_prefix`, with ETag,
    /// Last-Modified, 304 answers and an optional Cache-Control value.
    pub fn staticDir(self: *App, url_prefix: [:0]const u8, directory: [:0]const u8, cache_control: ?[:0]const u8) Error!void {
        const err = if (cache_control) |cc|
            c.cwist_app_static_with_cache(self.raw, url_prefix.ptr, directory.ptr, cc.ptr)
        else
            c.cwist_app_static(self.raw, url_prefix.ptr, directory.ptr);
        if (!consume(err)) return error.Config;
    }

    /// Serves HTTPS (HTTP/1.1 over TLS) with the PEM certificate and key.
    pub fn useHttps(self: *App, cert_path: [:0]const u8, key_path: [:0]const u8) Error!void {
        if (!consume(c.cwist_app_use_https(self.raw, cert_path.ptr, key_path.ptr))) return error.Config;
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

    /// Enables HTTP/3; see the C documentation of `cwist_app_use_http3`.
    pub fn useHttp3(self: *App, enabled: bool) Error!void {
        if (!consume(c.cwist_app_use_http3(self.raw, enabled))) return error.Config;
    }

    /// Runs one raw HTTP/1.x request through the router and handlers in
    /// memory, with no socket, and returns the serialized response (status
    /// line, headers and body), allocated with `allocator`.
    pub fn dispatch(self: *App, allocator: std.mem.Allocator, request: []const u8) (Error || std.mem.Allocator.Error)![]u8 {
        var out: [*c]u8 = null;
        var out_len: usize = 0;
        in_memory_dispatch = true;
        defer in_memory_dispatch = false;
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

fn testRequest(comptime method_line: []const u8, comptime extra: []const u8, comptime body_text: []const u8) []const u8 {
    return std.fmt.comptimePrint(
        "{s} HTTP/1.1\r\nHost: localhost\r\n{s}Content-Length: {d}\r\n\r\n{s}",
        .{ method_line, extra, body_text.len, body_text },
    );
}

fn bodyOf(response: []const u8) []const u8 {
    const split = std.mem.indexOf(u8, response, "\r\n\r\n") orelse return "";
    return response[split + 4 ..];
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
    self.* = .{ .raw = .init(raw) };
    return self;
}

test "AsyncResponse completion consumes the handle" {
    const maybe_async = newTestAsync();
    try testing.expect(maybe_async != null);
    const async = maybe_async.?;
    // A copy of the handle pointer shares the state: only one completion wins.
    const copy = async;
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
