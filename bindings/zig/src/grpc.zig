//! gRPC over HTTP/2: server methods on an `App`, the single-connection
//! client, the load-balancing channel, message framing and the protobuf
//! wire helpers.
//!
//! Payloads are serialized protobuf messages; CWIST adds and removes the
//! 5-byte gRPC frame header. A server needs HTTP/2 on its app
//! (`App.useHttp2` for cleartext h2c, `App.useHttps2` over TLS).

const std = @import("std");
const support = @import("support.zig");
const root = @import("cwist.zig");

const c = support.c;
const Error = root.Error;
const z = support.z;
const zOpt = support.zOpt;
const ctxPtr = support.ctxPtr;
const ctxCast = support.ctxCast;
const checkContext = support.checkContext;
const CwistString = support.CwistString;
const CwistBytes = support.CwistBytes;

/// A grpc-status code.
pub const Status = enum(c_int) {
    ok = 0,
    cancelled = 1,
    unknown = 2,
    invalid_argument = 3,
    deadline_exceeded = 4,
    not_found = 5,
    already_exists = 6,
    permission_denied = 7,
    resource_exhausted = 8,
    failed_precondition = 9,
    aborted = 10,
    out_of_range = 11,
    unimplemented = 12,
    internal = 13,
    unavailable = 14,
    data_loss = 15,
    unauthenticated = 16,
    _,

    fn fromC(v: c.cwist_grpc_status_t) Status {
        return @fromBackingInt(@intCast(@as(c_int, @intCast(v))));
    }

    fn toC(self: Status) c.cwist_grpc_status_t {
        return @intCast(@backingInt(self));
    }

    /// The bit for `RetryPolicy.retryable`.
    pub fn bit(self: Status) u32 {
        const code = @backingInt(self);
        if (code < 0 or code >= 32) return 0;
        return @as(u32, 1) << @intCast(code);
    }
};

/// One gRPC message. `data` is borrowed from whatever produced the
/// message (a frame buffer, a call, a stream) and documented there.
pub const Message = struct {
    compressed: bool = false,
    data: []const u8,

    fn fromC(m: c.cwist_grpc_message) Message {
        return .{ .compressed = m.compressed != 0, .data = if (m.data == null) "" else m.data[0..m.len] };
    }
};

/// Decodes a buffer holding exactly one framed message. The result
/// points into `frame`.
pub fn decodeMessage(frame: []const u8) ?Message {
    var out: c.cwist_grpc_message = std.mem.zeroes(c.cwist_grpc_message);
    if (c.cwist_grpc_decode_message(frame.ptr, frame.len, &out) != 0) return null;
    return Message.fromC(out);
}

/// Decodes the framed message at `offset.*` in `frames` and moves the
/// offset past it. Null at the end or on a malformed frame. The result
/// points into `frames`.
pub fn decodeNext(frames: []const u8, offset: *usize) ?Message {
    var out: c.cwist_grpc_message = std.mem.zeroes(c.cwist_grpc_message);
    if (c.cwist_grpc_decode_next_message(frames.ptr, frames.len, offset, &out) != 0) return null;
    return Message.fromC(out);
}

/// Frames `payload` (5-byte header plus payload). Owned by the caller.
pub fn encodeMessage(payload: []const u8, compressed: bool) Error!CwistBytes {
    var out: [*c]u8 = null;
    var out_len: usize = 0;
    if (c.cwist_grpc_encode_message(payload.ptr, payload.len, @intFromBool(compressed), &out, &out_len) != 0) {
        if (out != null) c.cwist_free(out);
        return error.NoMemory;
    }
    return CwistBytes.take(out, out_len) orelse error.NoMemory;
}

/// Makes `res` a unary gRPC answer: status, optional status message and
/// one response message (none when `payload` is empty).
pub fn setResponse(res: root.Response, status: Status, message: ?[:0]const u8, payload: []const u8) Error!void {
    const ptr: ?*const anyopaque = if (payload.len == 0) null else payload.ptr;
    c.cwist_grpc_set_response(res.raw, status.toC(), try zOpt(message), ptr, payload.len);
}

/// Makes `res` a gRPC error answer without a message body.
pub fn setError(res: root.Response, status: Status, message: ?[:0]const u8) Error!void {
    c.cwist_grpc_set_error(res.raw, status.toC(), try zOpt(message));
}

/// A request metadata value (header names match without regard to case).
/// Borrowed from the request.
pub fn metadata(req: root.Request, key: [:0]const u8) ?[:0]const u8 {
    if (support.hasNul(key)) return null;
    return support.cString(c.cwist_grpc_metadata_get(req.raw, key.ptr));
}

/// A binary ("-bin") metadata value, base64-decoded into `out`. Null
/// when absent or undecodable; `error.BufferTooSmall` when `out` is too
/// small.
pub fn metadataBinary(req: root.Request, key: [:0]const u8, out: []u8) Error!?[]u8 {
    var len: usize = 0;
    const rc = c.cwist_grpc_metadata_get_binary(req.raw, try z(key), out.ptr, out.len, &len);
    if (rc == -2) return error.BufferTooSmall;
    if (rc != 0) return null;
    return out[0..len];
}

/// Parses a grpc-timeout value ("100m", "2S", ...) into milliseconds.
pub fn parseTimeout(value: [:0]const u8) ?u64 {
    if (support.hasNul(value)) return null;
    var ms: u64 = 0;
    if (c.cwist_grpc_parse_timeout(value.ptr, &ms) != 0) return null;
    return ms;
}

/// Incremental frame decoder for message bytes that arrive in arbitrary
/// pieces. Must not move after `init`. Not thread safe.
pub const Decoder = struct {
    raw: c.cwist_grpc_decoder,

    /// `max_message_size` bounds one message; a larger one fails `feed`.
    pub fn init(self: *Decoder, max_message_size: usize) void {
        c.cwist_grpc_decoder_init(&self.raw, max_message_size);
    }

    pub fn deinit(self: *Decoder) void {
        c.cwist_grpc_decoder_destroy(&self.raw);
    }

    /// Feeds bytes and calls `on_message(context, Message)` (returning
    /// `bool`: false stops) for every message completed by them. The
    /// message data is valid for the call. `error.Rejected` on a
    /// malformed or oversized frame, or when the callback stopped.
    pub fn feed(self: *Decoder, data: []const u8, context: anytype, comptime on_message: anytype) Error!void {
        const Context = @TypeOf(context);
        checkContext(Context);
        const T = struct {
            fn call(ctx: ?*anyopaque, message: [*c]const c.cwist_grpc_message) callconv(.c) c_int {
                if (message == null) return -1;
                return if (on_message(ctxCast(Context, ctx), Message.fromC(message.*))) 0 else -1;
            }
        };
        if (c.cwist_grpc_decoder_feed(&self.raw, data.ptr, data.len, &T.call, ctxPtr(context)) != 0) return error.Rejected;
    }
};

/// A streaming call inside its handler. Valid until the handler returns;
/// use it on the handler's thread only.
pub const Stream = struct {
    raw: *c.cwist_grpc_stream,

    /// The request that opened the call (path and metadata).
    pub fn request(self: Stream) root.Request {
        return .{ .raw = self.raw.req };
    }

    /// Sends one response message.
    pub fn send(self: Stream, payload: []const u8) Error!void {
        if (c.cwist_grpc_stream_send(self.raw, payload.ptr, payload.len) != 0) return error.Closed;
    }

    /// Blocks for the next request message. Null when the client finished
    /// sending; `error.Closed` when the call was cancelled, its deadline
    /// expired or the transport failed. The data is valid until the next
    /// `recv` on this stream.
    pub fn recv(self: Stream) Error!?Message {
        var out: c.cwist_grpc_message = std.mem.zeroes(c.cwist_grpc_message);
        const rc = c.cwist_grpc_stream_recv(self.raw, &out);
        if (rc < 0) return error.Closed;
        if (rc == 0) return null;
        return Message.fromC(out);
    }

    /// Ends the call with `code` and an optional message. A handler
    /// that returns without closing ends the call with OK.
    pub fn close(self: Stream, code: Status, message: ?[:0]const u8) void {
        const text: [*c]const u8 = if (message) |m| (if (support.hasNul(m)) null else m.ptr) else null;
        c.cwist_grpc_stream_close(self.raw, code.toC(), text);
    }

    /// True when the client cancelled or the deadline expired.
    pub fn cancelled(self: Stream) bool {
        return c.cwist_grpc_stream_cancelled(self.raw) != 0;
    }

    /// The status CWIST recorded when it ended the call itself (after
    /// `recv` failed or `cancelled` returned true).
    pub fn status(self: Stream) Status {
        return Status.fromC(self.raw.status);
    }

    /// Milliseconds left of the client's grpc-timeout; null without one.
    pub fn deadlineRemainingMs(self: Stream) ?u64 {
        const ms = c.cwist_grpc_stream_deadline_remaining_ms(self.raw);
        return if (ms == std.math.maxInt(u64)) null else ms;
    }

    /// Asks the client to wait `ms` before a retry (gRFC A6); a negative
    /// value asks it not to retry.
    pub fn setRetryPushback(self: Stream, ms: i32) void {
        c.cwist_grpc_stream_set_retry_pushback(self.raw, ms);
    }
};

fn UnaryTrampoline(comptime Context: type, comptime handler: anytype) type {
    checkContext(Context);
    return struct {
        fn call(req: [*c]c.cwist_http_request, res: [*c]c.cwist_http_response, message: [*c]const c.cwist_grpc_message, user: ?*anyopaque) callconv(.c) void {
            if (req == null or res == null) return;
            const msg: Message = if (message == null) .{ .data = "" } else Message.fromC(message.*);
            handler(ctxCast(Context, user), root.Request{ .raw = req }, root.Response{ .raw = res }, msg) catch |err| {
                c.cwist_grpc_set_error(res, c.CWIST_GRPC_INTERNAL, @errorName(err).ptr);
            };
        }
    };
}

fn StreamTrampoline(comptime Context: type, comptime handler: anytype) type {
    checkContext(Context);
    return struct {
        fn call(raw: [*c]c.cwist_grpc_stream, user: ?*anyopaque) callconv(.c) void {
            if (raw == null) return;
            handler(ctxCast(Context, user), Stream{ .raw = raw }) catch |err| {
                c.cwist_grpc_stream_close(raw, c.CWIST_GRPC_INTERNAL, @errorName(err).ptr);
            };
        }
    };
}

/// Registers a unary method. `handler` is
/// `fn (Context, Request, Response, Message) !void`: it reads the request
/// message (borrowed for the call) and answers with `setResponse` or
/// `setError`. An error it returns becomes an INTERNAL status carrying
/// the error name. The context is borrowed until the method is
/// unregistered or the app is destroyed. Handlers run on server threads.
pub fn unary(app: *root.App, service: [:0]const u8, method: [:0]const u8, context: anytype, comptime handler: anytype) Error!void {
    const T = UnaryTrampoline(@TypeOf(context), handler);
    if (c.cwist_app_grpc_unary(app.raw, try z(service), try z(method), &T.call, ctxPtr(context)) != 0) return error.Route;
}

/// `unary` with an owned context: `deinit_fn(context)` runs exactly once
/// when the registration ends (the method is unregistered or registered
/// again, the app is destroyed, or this call fails), after the last
/// running call of the method has returned. It can run on a server
/// thread.
pub fn unaryWith(app: *root.App, service: [:0]const u8, method: [:0]const u8, context: anytype, comptime handler: anytype, comptime deinit_fn: anytype) Error!void {
    const Context = @TypeOf(context);
    const T = UnaryTrampoline(Context, handler);
    const release = root.Destructor(Context, deinit_fn);
    if (support.hasNul(service) or support.hasNul(method)) {
        if (release) |r| r(ctxPtr(context));
        return error.InteriorNul;
    }
    if (c.cwist_app_grpc_unary_ex(app.raw, service.ptr, method.ptr, &T.call, ctxPtr(context), release) != 0) return error.Route;
}

/// Registers a streaming method (client, server or bidirectional).
/// `handler` is `fn (Context, Stream) !void` and runs on a server thread
/// for the whole call. An error it returns closes the call with INTERNAL
/// and the error name.
pub fn stream(app: *root.App, service: [:0]const u8, method: [:0]const u8, context: anytype, comptime handler: anytype) Error!void {
    const T = StreamTrampoline(@TypeOf(context), handler);
    if (c.cwist_app_grpc_stream(app.raw, try z(service), try z(method), &T.call, ctxPtr(context)) != 0) return error.Route;
}

/// `stream` with an owned context, released as in `unaryWith`.
pub fn streamWith(app: *root.App, service: [:0]const u8, method: [:0]const u8, context: anytype, comptime handler: anytype, comptime deinit_fn: anytype) Error!void {
    const Context = @TypeOf(context);
    const T = StreamTrampoline(Context, handler);
    const release = root.Destructor(Context, deinit_fn);
    if (support.hasNul(service) or support.hasNul(method)) {
        if (release) |r| r(ctxPtr(context));
        return error.InteriorNul;
    }
    if (c.cwist_app_grpc_stream_ex(app.raw, service.ptr, method.ptr, &T.call, ctxPtr(context), release) != 0) return error.Route;
}

/// Removes a method: new calls get UNIMPLEMENTED, running calls finish.
/// `release`, when not null, is `fn (Context) void` and is called exactly
/// once with the method's context after its last running call returned
/// (possibly on another thread, possibly before this returns).
pub fn unregister(app: *root.App, service: [:0]const u8, method: [:0]const u8, comptime Context: type, comptime release: ?fn (Context) void) Error!void {
    checkContext(Context);
    const T = struct {
        fn call(user: ?*anyopaque) callconv(.c) void {
            if (Context != void and user == null) return;
            release.?(ctxCast(Context, user));
        }
    };
    const cb: c.cwist_grpc_release_func = if (release == null) null else &T.call;
    if (c.cwist_app_grpc_unregister(app.raw, try z(service), try z(method), cb) != 0) return error.Route;
}

/// Registers the standard grpc.health.v1.Health service.
pub fn health(app: *root.App) Error!void {
    if (c.cwist_app_grpc_health(app.raw) != 0) return error.Route;
}

/// Sets the health of `service` ("" is the server as a whole).
pub fn healthSetStatus(app: *root.App, service: [:0]const u8, serving: bool) Error!void {
    if (c.cwist_app_grpc_health_set_status(app.raw, try z(service), @intFromBool(serving)) != 0) return error.Config;
}

/// Active Watch calls; null when the health service is not registered.
pub fn healthWatchers(app: *root.App) ?usize {
    const n = c.cwist_app_grpc_health_watchers(app.raw);
    return if (n < 0) null else @intCast(n);
}

/// Registers the grpc.reflection.v1alpha.ServerReflection service.
pub fn reflection(app: *root.App) Error!void {
    if (c.cwist_app_grpc_reflection(app.raw) != 0) return error.Route;
}

pub const Finish = struct {
    status: Status,
    /// The grpc-message trailer, valid until the call is destroyed.
    message: ?[:0]const u8,
};

pub const ClientOptions = struct {
    /// The :authority header; null uses host:port.
    authority: ?[:0]const u8 = null,
    /// TLS with ALPN h2 instead of cleartext h2c.
    tls: bool = false,
    /// TLS only: verify the certificate and the host name.
    verify_peer: bool = true,
    /// 0 selects the default (10000).
    connect_timeout_ms: u64 = 0,
    /// TLS only: the SNI name; null uses the host.
    tls_server_name: ?[:0]const u8 = null,
};

/// One HTTP/2 connection to a gRPC server. One call at a time: starting
/// a call fails while another is open. Not thread safe.
pub const Client = struct {
    raw: *c.cwist_grpc_client,

    /// Connects and completes the HTTP/2 handshake.
    pub fn connect(host: [:0]const u8, port: u16, options: ClientOptions) Error!Client {
        var opts: c.cwist_grpc_client_options = std.mem.zeroes(c.cwist_grpc_client_options);
        opts.authority = try zOpt(options.authority);
        opts.use_tls = @intFromBool(options.tls);
        opts.verify_peer = if (options.verify_peer) 0 else -1;
        opts.connect_timeout_ms = options.connect_timeout_ms;
        opts.tls_server_name = try zOpt(options.tls_server_name);
        return .{ .raw = c.cwist_grpc_client_connect(try z(host), port, &opts) orelse return error.Rejected };
    }

    /// Closes the connection. Destroy its calls first.
    pub fn close(self: Client) void {
        c.cwist_grpc_client_close(self.raw);
    }

    /// True when the connection can start no more calls.
    pub fn dead(self: Client) bool {
        return c.cwist_grpc_client_dead(self.raw) != 0;
    }

    /// Starts a call to "/package.Service/Method" with one request
    /// message (may be empty) and closes the sending side, which covers
    /// unary and server-streaming methods. `timeout_ms` 0 means no
    /// deadline. The request bytes are copied.
    pub fn call(self: Client, method: [:0]const u8, request: []const u8, timeout_ms: u64) Error!Call {
        const ptr: ?*const anyopaque = if (request.len == 0) null else request.ptr;
        return .{ .raw = c.cwist_grpc_call_start(self.raw, try z(method), ptr, request.len, timeout_ms) orelse return error.Rejected };
    }

    /// `call` that also sends grpc-previous-rpc-attempts (gRFC A6), for
    /// callers that implement their own retries.
    pub fn callAttempt(self: Client, method: [:0]const u8, request: []const u8, timeout_ms: u64, previous_attempts: u32) Error!Call {
        const ptr: ?*const anyopaque = if (request.len == 0) null else request.ptr;
        return .{ .raw = c.cwist_grpc_call_start_ex(self.raw, try z(method), ptr, request.len, timeout_ms, previous_attempts) orelse return error.Rejected };
    }
};

/// A call on a `Client`. `deinit` it before the client is closed.
pub const Call = struct {
    raw: *c.cwist_grpc_call,

    /// Waits for the response headers. True when they arrived (the call
    /// is committed), false when the stream ended first.
    pub fn awaitHeaders(self: Call) Error!bool {
        const rc = c.cwist_grpc_call_await_headers(self.raw);
        if (rc < 0) return error.Rejected;
        return rc == 0;
    }

    pub fn committed(self: Call) bool {
        return c.cwist_grpc_call_committed(self.raw) != 0;
    }

    /// True when the call provably never reached the server application.
    pub fn refused(self: Call) bool {
        return c.cwist_grpc_call_refused(self.raw) != 0;
    }

    /// The server's grpc-retry-pushback-ms, when it sent one.
    pub fn retryPushbackMs(self: Call) ?i32 {
        var ms: i32 = 0;
        return if (c.cwist_grpc_call_retry_pushback_ms(self.raw, &ms) == 1) ms else null;
    }

    /// The last known status without waiting (OK until the trailers).
    pub fn status(self: Call) Status {
        return Status.fromC(c.cwist_grpc_call_status(self.raw));
    }

    /// The next response message; null when the stream ended. The data
    /// is valid until the next `recv` or `deinit`.
    pub fn recv(self: Call) Error!?Message {
        var out: c.cwist_grpc_message = std.mem.zeroes(c.cwist_grpc_message);
        const rc = c.cwist_grpc_call_recv(self.raw, &out);
        if (rc < 0) return error.Closed;
        if (rc == 0) return null;
        return Message.fromC(out);
    }

    /// Waits for the trailers and returns the final status.
    pub fn finish(self: Call) Finish {
        var message: [*c]const u8 = null;
        const st = c.cwist_grpc_call_finish(self.raw, &message);
        return .{ .status = Status.fromC(st), .message = support.cString(message) };
    }

    /// Aborts the call (RST_STREAM) unless it already ended.
    pub fn cancel(self: Call) void {
        c.cwist_grpc_call_cancel(self.raw);
    }

    pub fn deinit(self: Call) void {
        c.cwist_grpc_call_destroy(self.raw);
    }
};

pub const LbPolicy = enum { pick_first, round_robin };

pub const ChannelState = enum { idle, connecting, ready, transient_failure, shutdown };

/// gRFC A6 retry policy.
pub const RetryPolicy = struct {
    /// Attempts including the first; at least 2, at most 5.
    max_attempts: u32,
    initial_backoff_ms: u64,
    max_backoff_ms: u64,
    backoff_multiplier: f64,
    /// `Status.bit()` values or-ed together.
    retryable: u32,
};

pub const RetryThrottle = struct {
    max_tokens: f64,
    token_ratio: f64,
};

pub const ChannelOptions = struct {
    authority: ?[:0]const u8 = null,
    tls: bool = false,
    verify_peer: bool = true,
    connect_timeout_ms: u64 = 0,
    lb_policy: LbPolicy = .pick_first,
    retry_policy: ?RetryPolicy = null,
    retry_throttle: ?RetryThrottle = null,
    /// 0 selects 256 KiB; larger requests are sent but never retried.
    per_rpc_buffer_limit: u64 = 0,
    /// Wait for a ready connection until the deadline instead of failing
    /// at once with UNAVAILABLE.
    wait_for_ready: bool = false,
};

/// The result of `Channel.unary`; `deinit` frees both buffers.
pub const UnaryResult = struct {
    status: Status,
    /// The response message; null when the call carried none.
    response: ?CwistBytes,
    /// The grpc-message trailer, when there was one.
    message: ?CwistString,

    pub fn deinit(self: UnaryResult) void {
        if (self.response) |r| r.deinit();
        if (self.message) |m| m.deinit();
    }
};

/// A client channel: name resolution, load balancing over the resolved
/// addresses and retries. Use a channel from one thread at a time.
pub const Channel = struct {
    raw: *c.cwist_grpc_channel,

    /// Resolves `target` ("dns:host:port", "ipv4:a:p,b:p", "host:port")
    /// and creates the channel; connections are made lazily.
    pub fn connect(target: [:0]const u8, options: ChannelOptions) Error!Channel {
        var opts: c.cwist_grpc_channel_options = std.mem.zeroes(c.cwist_grpc_channel_options);
        var policy: c.cwist_grpc_retry_policy = undefined;
        var throttle: c.cwist_grpc_retry_throttle = undefined;
        opts.authority = try zOpt(options.authority);
        opts.use_tls = @intFromBool(options.tls);
        opts.verify_peer = if (options.verify_peer) 0 else -1;
        opts.connect_timeout_ms = options.connect_timeout_ms;
        opts.lb_policy = switch (options.lb_policy) {
            .pick_first => c.CWIST_GRPC_LB_PICK_FIRST,
            .round_robin => c.CWIST_GRPC_LB_ROUND_ROBIN,
        };
        if (options.retry_policy) |p| {
            policy = .{
                .max_attempts = p.max_attempts,
                .initial_backoff_ms = p.initial_backoff_ms,
                .max_backoff_ms = p.max_backoff_ms,
                .backoff_multiplier = p.backoff_multiplier,
                .retryable_status_mask = p.retryable,
            };
            opts.retry_policy = &policy;
        }
        if (options.retry_throttle) |t| {
            throttle = .{ .max_tokens = t.max_tokens, .token_ratio = t.token_ratio };
            opts.retry_throttle = &throttle;
        }
        opts.per_rpc_buffer_limit = options.per_rpc_buffer_limit;
        opts.wait_for_ready = @intFromBool(options.wait_for_ready);
        return .{ .raw = c.cwist_grpc_channel_connect(try z(target), &opts) orelse return error.Rejected };
    }

    /// Closes the channel. Destroy its calls first.
    pub fn close(self: Channel) void {
        c.cwist_grpc_channel_close(self.raw);
    }

    pub fn state(self: Channel) ChannelState {
        return switch (c.cwist_grpc_channel_get_state(self.raw)) {
            c.CWIST_GRPC_CHANNEL_CONNECTING => .connecting,
            c.CWIST_GRPC_CHANNEL_READY => .ready,
            c.CWIST_GRPC_CHANNEL_TRANSIENT_FAILURE => .transient_failure,
            c.CWIST_GRPC_CHANNEL_SHUTDOWN => .shutdown,
            else => .idle,
        };
    }

    /// Applies a JSON service config (load balancing, method configs
    /// with retry policy, retry throttling). On a validation error the
    /// channel is left unchanged.
    pub fn applyServiceConfigJson(self: Channel, json: [:0]const u8) Error!void {
        if (c.cwist_grpc_channel_apply_service_config_json(self.raw, try z(json)) != 0) return error.Config;
    }

    /// Starts a call through the channel. The returned call is committed
    /// or final; `recv` and `finish` report its outcome. `timeout_ms` is
    /// the deadline shared by every attempt (0: none).
    pub fn call(self: Channel, method: [:0]const u8, request: []const u8, timeout_ms: u64) Error!ChannelCall {
        const ptr: ?*const anyopaque = if (request.len == 0) null else request.ptr;
        return .{ .raw = c.cwist_grpc_channel_call_start(self.raw, try z(method), ptr, request.len, timeout_ms) orelse return error.Rejected };
    }

    /// One unary call: sends `request`, buffers the single response
    /// message and returns the final status with it.
    pub fn unary(self: Channel, method: [:0]const u8, request: []const u8, timeout_ms: u64) Error!UnaryResult {
        var response: [*c]u8 = null;
        var response_len: usize = 0;
        var message: [*c]u8 = null;
        const ptr: ?*const anyopaque = if (request.len == 0) null else request.ptr;
        const st = c.cwist_grpc_channel_unary(self.raw, try z(method), ptr, request.len, timeout_ms, &response, &response_len, &message);
        return .{
            .status = Status.fromC(st),
            .response = CwistBytes.take(response, response_len),
            .message = CwistString.take(message),
        };
    }
};

/// A call on a `Channel`. `deinit` it before the channel is closed.
pub const ChannelCall = struct {
    raw: *c.cwist_grpc_channel_call,

    /// As `Call.recv`.
    pub fn recv(self: ChannelCall) Error!?Message {
        var out: c.cwist_grpc_message = std.mem.zeroes(c.cwist_grpc_message);
        const rc = c.cwist_grpc_channel_call_recv(self.raw, &out);
        if (rc < 0) return error.Closed;
        if (rc == 0) return null;
        return Message.fromC(out);
    }

    /// As `Call.finish`.
    pub fn finish(self: ChannelCall) Finish {
        var message: [*c]const u8 = null;
        const st = c.cwist_grpc_channel_call_finish(self.raw, &message);
        return .{ .status = Status.fromC(st), .message = support.cString(message) };
    }

    pub fn cancel(self: ChannelCall) void {
        c.cwist_grpc_channel_call_cancel(self.raw);
    }

    /// Attempts made so far (transparent retries not counted).
    pub fn attempts(self: ChannelCall) u32 {
        return c.cwist_grpc_channel_call_attempts(self.raw);
    }

    pub fn deinit(self: ChannelCall) void {
        c.cwist_grpc_channel_call_destroy(self.raw);
    }
};

/// Protobuf wire format helpers.
pub const pb = struct {
    pub const max_field_number: u32 = 536870911;

    pub const WireType = enum(c_int) {
        varint = 0,
        fixed64 = 1,
        len = 2,
        fixed32 = 5,
        _,
    };

    pub fn zigzagEncode(value: i64) u64 {
        return c.cwist_pb_zigzag_encode(value);
    }

    pub fn zigzagDecode(value: u64) i64 {
        return c.cwist_pb_zigzag_decode(value);
    }

    /// Builds one serialized message in a buffer CWIST grows.
    /// `error.NoMemory` covers allocation failure and an invalid field
    /// number. Not thread safe.
    pub const Writer = struct {
        raw: c.cwist_pb_writer,

        pub fn init() Writer {
            var self: Writer = .{ .raw = undefined };
            c.cwist_pb_writer_init(&self.raw);
            return self;
        }

        pub fn deinit(self: *Writer) void {
            c.cwist_pb_writer_free(&self.raw);
        }

        /// The bytes written so far, valid until the next write.
        pub fn bytes(self: *const Writer) []const u8 {
            if (self.raw.data == null) return "";
            return self.raw.data[0..self.raw.len];
        }

        fn check(rc: c_int) Error!void {
            if (rc != 0) return error.NoMemory;
        }

        pub fn reserve(self: *Writer, extra: usize) Error!void {
            return check(c.cwist_pb_writer_reserve(&self.raw, extra));
        }

        pub fn varint(self: *Writer, value: u64) Error!void {
            return check(c.cwist_pb_write_varint(&self.raw, value));
        }

        pub fn key(self: *Writer, field: u32, wire_type: WireType) Error!void {
            return check(c.cwist_pb_write_key(&self.raw, field, @intCast(@backingInt(wire_type))));
        }

        pub fn raw32(self: *Writer, value: u32) Error!void {
            return check(c.cwist_pb_write_raw32(&self.raw, value));
        }

        pub fn raw64(self: *Writer, value: u64) Error!void {
            return check(c.cwist_pb_write_raw64(&self.raw, value));
        }

        pub fn boolField(self: *Writer, field: u32, value: bool) Error!void {
            return check(c.cwist_pb_write_bool_field(&self.raw, field, @intFromBool(value)));
        }

        /// A length-delimited field: bytes, a string or a nested message.
        pub fn bytesField(self: *Writer, field: u32, data: []const u8) Error!void {
            return check(c.cwist_pb_write_bytes_field(&self.raw, field, data.ptr, data.len));
        }

        /// A string field from a NUL-terminated string. `bytesField`
        /// writes the same field from a slice.
        pub fn stringField(self: *Writer, field: u32, value: [:0]const u8) Error!void {
            return check(c.cwist_pb_write_string_field(&self.raw, field, try z(value)));
        }

        pub fn doubleField(self: *Writer, field: u32, value: f64) Error!void {
            return check(c.cwist_pb_write_double_field(&self.raw, field, value));
        }

        pub fn floatField(self: *Writer, field: u32, value: f32) Error!void {
            return check(c.cwist_pb_write_float_field(&self.raw, field, value));
        }

        pub fn fixed32Field(self: *Writer, field: u32, value: u32) Error!void {
            return check(c.cwist_pb_write_fixed32_field(&self.raw, field, value));
        }

        pub fn fixed64Field(self: *Writer, field: u32, value: u64) Error!void {
            return check(c.cwist_pb_write_fixed64_field(&self.raw, field, value));
        }

        pub fn int64Field(self: *Writer, field: u32, value: i64) Error!void {
            return check(c.cwist_pb_write_int64_field(&self.raw, field, value));
        }

        pub fn uint64Field(self: *Writer, field: u32, value: u64) Error!void {
            return check(c.cwist_pb_write_uint64_field(&self.raw, field, value));
        }
    };

    /// One decoded field. `bytes` points into the reader's input.
    pub const Field = struct {
        number: u32,
        wire_type: WireType,
        /// The value of a varint field; the raw bits of a fixed one.
        varint: u64,
        /// The payload of a length-delimited or fixed field.
        bytes: []const u8,
        raw: c.cwist_pb_field,
    };

    /// Reads the fields of one serialized message. The input is borrowed.
    pub const Reader = struct {
        raw: c.cwist_pb_reader,

        pub fn init(data: []const u8) Reader {
            var self: Reader = .{ .raw = undefined };
            c.cwist_pb_reader_init(&self.raw, data.ptr, data.len);
            return self;
        }

        pub fn readVarint(self: *Reader) Error!u64 {
            var out: u64 = 0;
            if (c.cwist_pb_read_varint(&self.raw, &out) != 0) return error.Rejected;
            return out;
        }

        /// The next field; null at the end of the input, `error.Rejected`
        /// on malformed data.
        pub fn next(self: *Reader) Error!?Field {
            var f: c.cwist_pb_field = std.mem.zeroes(c.cwist_pb_field);
            const rc = c.cwist_pb_read_field(&self.raw, &f);
            if (rc < 0) return error.Rejected;
            if (rc == 0) return null;
            return .{
                .number = f.number,
                .wire_type = @fromBackingInt(@intCast(@as(c_int, @intCast(f.wire_type)))),
                .varint = f.varint,
                .bytes = if (f.bytes == null) "" else f.bytes[0..f.len],
                .raw = f,
            };
        }

        /// Does nothing to the position: `next` already moved past the
        /// field. The C function only validates its argument.
        pub fn skip(self: *Reader, field: Field) Error!void {
            if (c.cwist_pb_skip_field(&self.raw, &field.raw) != 0) return error.Rejected;
        }
    };
};
