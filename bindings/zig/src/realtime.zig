//! Realtime wrappers: the callback-shaped WebSocket path, standalone
//! WebSocket upgrades, GraphQL queries and graphql-ws subscriptions, the
//! livemsg runtime and WebRTC data channels.
//!
//! Callbacks registered here run on a CWIST reactor thread. They receive
//! their state through the C context pointer; a Zig error returned by one
//! is turned into the C failure value of that callback and never unwinds
//! into C.

const std = @import("std");
const support = @import("support.zig");
const root = @import("cwist.zig");
const json = @import("json.zig");

const c = support.c;
const Error = root.Error;
const z = support.z;
const ctxPtr = support.ctxPtr;
const ctxCast = support.ctxCast;
const checkContext = support.checkContext;
const CwistString = support.CwistString;
const Value = json.Value;
const Json = json.Json;

/// A list of allowed `Origin` values in the form the C functions take.
/// At most 32 entries.
pub const Origins = struct {
    ptrs: [32][*c]const u8 = undefined,
    len: usize = 0,
    present: bool = false,

    /// Null selects CWIST's default check (`CWIST_WS_ALLOWED_ORIGINS`,
    /// else same-origin). A list that is empty rejects every request.
    pub fn init(origins: ?[]const [:0]const u8) Error!Origins {
        var self: Origins = .{};
        const list = origins orelse return self;
        if (list.len > self.ptrs.len) return error.Config;
        for (list, 0..) |o, i| self.ptrs[i] = try z(o);
        self.len = list.len;
        self.present = true;
        return self;
    }

    pub fn ptr(self: *const Origins) [*c]const [*c]const u8 {
        return if (self.present) &self.ptrs else null;
    }
};

/// A connection on the callback-shaped (reactor) WebSocket path.
///
/// Valid inside the message callback it was passed to. CWIST's public API
/// has no close notification for this path, so a value kept after the
/// callback returns may refer to a connection that is gone: do not keep
/// it. Use it on the reactor thread only.
pub const AsyncWebSocket = struct {
    raw: *c.cwist_websocket_async,

    fn send(self: AsyncWebSocket, opcode: c.cwist_ws_opcode_t, bytes: []const u8) Error!void {
        const rc = c.cwist_websocket_async_send(self.raw, opcode, bytes.ptr, bytes.len);
        if (rc == c.CWIST_WEBSOCKET_ASYNC_SEND_BACKPRESSURE) return error.Backpressure;
        if (rc != 0) return error.Closed;
    }

    /// Sends or queues one text message without blocking.
    /// `error.Backpressure` when the connection's send queue is full (the
    /// message is dropped, the connection stays open).
    pub fn sendText(self: AsyncWebSocket, text: []const u8) Error!void {
        return self.send(c.CWIST_WS_FRAME_TEXT, text);
    }

    pub fn sendBinary(self: AsyncWebSocket, bytes: []const u8) Error!void {
        return self.send(c.CWIST_WS_FRAME_BINARY, bytes);
    }

    /// Starts the close handshake. The connection is released when the
    /// current reactor turn ends; do not use the value afterwards.
    pub fn close(self: AsyncWebSocket) void {
        c.cwist_websocket_async_close(self.raw);
    }

    /// The upgrade request (no body), valid for the connection's lifetime.
    /// Read-only.
    pub fn request(self: AsyncWebSocket) ?root.Request {
        const raw = c.cwist_websocket_async_request(self.raw);
        if (raw == null) return null;
        return .{ .raw = @constCast(raw) };
    }
};

/// The C message callback for a Zig
/// `fn (Context, AsyncWebSocket, Message) void`. The handler sees text
/// and binary messages only: CWIST also passes ping and pong frames to
/// the C callback (after answering the ping), and those are dropped
/// here. The message is released when the handler returns.
pub fn AsyncWsTrampoline(comptime Context: type, comptime handler: anytype) type {
    checkContext(Context);
    return struct {
        pub fn call(ws: ?*c.cwist_websocket_async, frame: [*c]c.cwist_ws_frame, user: ?*anyopaque) callconv(.c) void {
            if (frame == null) return;
            defer c.cwist_websocket_frame_destroy(frame);
            const conn = ws orelse return;
            const op = frame.*.opcode;
            if (op != c.CWIST_WS_FRAME_TEXT and op != c.CWIST_WS_FRAME_BINARY) return;
            handler(ctxCast(Context, user), AsyncWebSocket{ .raw = conn }, root.Message{ .raw = frame });
        }
    };
}

/// A WebSocket made by `upgrade` on a socket the caller owns.
///
/// `deinit` frees the wrapper and leaves the socket open: close the file
/// descriptor yourself. Not thread safe.
pub const OwnedWebSocket = struct {
    ws: root.WebSocket,

    /// Validates the upgrade request and writes the 101 answer to
    /// `client_fd` (403 or 426 when refused, then null). `origins` as in
    /// `Origins.init`.
    pub fn upgrade(req: root.Request, client_fd: c_int, origins: ?[]const [:0]const u8) Error!?OwnedWebSocket {
        const list = try Origins.init(origins);
        const raw = if (origins == null)
            c.cwist_websocket_upgrade(req.raw, client_fd)
        else
            c.cwist_websocket_upgrade_ex(req.raw, client_fd, list.ptr(), list.len);
        if (raw == null) return null;
        return .{ .ws = .{ .raw = raw } };
    }

    pub fn deinit(self: OwnedWebSocket) void {
        c.cwist_websocket_destroy(self.ws.raw);
    }
};

/// Fills `res` with the 101 answer to a WebSocket upgrade request without
/// sending anything (426 on a version mismatch, 403 on a refused origin).
/// True when `res` carries the 101.
pub fn upgradeResponse(req: root.Request, res: root.Response, origins: ?[]const [:0]const u8) Error!bool {
    const list = try Origins.init(origins);
    if (origins == null) return c.cwist_websocket_upgrade_response(req.raw, res.raw);
    return c.cwist_websocket_upgrade_response_ex(req.raw, res.raw, list.ptr(), list.len);
}

/// A reactor the application runs itself, for `graphql.Subscriptions.attach`
/// and `webrtc.Context.initOn`.
///
/// `run` blocks its thread; `stop` may be called from any thread. Only
/// the loop is wrapped: the fd, timer and post primitives stay in `c`.
///
/// Teardown with attached connections. A reactor does not know its
/// connections: `deinit` closes none of them and runs no close callback,
/// and there is no call that closes them all. Whoever attaches
/// connections ends them, in this order:
///
/// 1. Stop attaching new connections.
/// 2. End every attached connection while the reactor still runs (close
///    it from the run thread, or let the peer close it), so that its
///    close callback runs and releases its state.
/// 3. After the last close callback returned, call `stop`.
/// 4. Join the thread that called `run`.
/// 5. Call `deinit`, then free what the connections referred to (a
///    `graphql.Subscriptions`, for example).
///
/// A reactor that must outlive a process-wide shutdown request to do
/// this calls `ignoreGlobalShutdown` before `run`. Destroying a reactor
/// with connections still attached leaks them, and for async WebSocket
/// connections it is a use after free.
pub const Reactor = struct {
    raw: *c.cwist_reactor_t,
    state: *State,

    const State = struct {
        node: c.cwist_reactor_post_t,
        posted: std.atomic.Value(bool),
    };

    pub fn init() Error!Reactor {
        const state = std.heap.c_allocator.create(State) catch return error.NoMemory;
        const raw = c.cwist_reactor_create() orelse {
            std.heap.c_allocator.destroy(state);
            return error.NoMemory;
        };
        state.* = .{ .node = .{ .next = null, .cb = &stopOnLoop, .ctx = raw }, .posted = .init(false) };
        return .{ .raw = raw, .state = state };
    }

    fn stopOnLoop(ctx: ?*anyopaque) callconv(.c) void {
        c.cwist_reactor_stop(@ptrCast(ctx));
    }

    /// Makes `run` return only on `stop`, not when the process-wide
    /// shutdown flag clears (SIGTERM, SIGINT, `cwist.shutdown`). A
    /// reactor with attached connections needs it to follow the teardown
    /// order in the type's documentation. Call it before `run`, on the
    /// thread that sets the reactor up; it cannot be undone.
    pub fn ignoreGlobalShutdown(self: Reactor) void {
        c.cwist_reactor_ignore_global_shutdown(self.raw);
    }

    /// Runs the loop on the calling thread until `stop`.
    pub fn run(self: Reactor) void {
        c.cwist_reactor_run(self.raw);
    }

    /// Asks the loop to return. Safe from any thread and before `run`;
    /// later calls do nothing.
    pub fn stop(self: Reactor) void {
        if (self.state.posted.swap(true, .acq_rel)) return;
        if (!c.cwist_reactor_post(self.raw, &self.state.node)) self.state.posted.store(false, .release);
    }

    /// Frees the reactor. Call after `run` has returned and after every
    /// object attached to it is gone.
    pub fn deinit(self: Reactor) void {
        c.cwist_reactor_destroy(self.raw);
        std.heap.c_allocator.destroy(self.state);
    }
};

pub const graphql = struct {
    fn ResolverTrampoline(comptime Context: type, comptime resolver: anytype) type {
        checkContext(Context);
        return struct {
            fn call(args: [*c]const c.cJSON, variables: [*c]const c.cJSON, ctx: ?*anyopaque) callconv(.c) [*c]c.cJSON {
                const result = resolver(ctxCast(Context, ctx), Value.fromC(args), Value.fromC(variables));
                const tree: Json = support.okOrNull(Json, result) orelse return null;
                return tree.release();
            }
        };
    }

    /// A set of query and mutation resolvers.
    ///
    /// A resolver is `fn (Context, args: ?Value, variables: ?Value) !Json`
    /// (or `?Json`): it returns a tree CWIST takes ownership of. An error
    /// or null resolves the field to JSON null: CWIST's resolver interface
    /// has no channel for an entry in the answer's `errors`. `args` and
    /// `variables` are borrowed for the call. Contexts are borrowed and must outlive
    /// the schema. Register resolvers before serving; executing is then
    /// read-only on the schema.
    pub const Schema = struct {
        raw: *c.cwist_graphql_schema_t,

        pub fn init() Error!Schema {
            return .{ .raw = c.cwist_graphql_schema_create() orelse return error.NoMemory };
        }

        /// Frees the schema. Destroy a `Subscriptions` endpoint bound to
        /// it first.
        pub fn deinit(self: Schema) void {
            c.cwist_graphql_schema_destroy(self.raw);
        }

        /// Registers or replaces a top-level query field.
        pub fn addQuery(self: Schema, field: [:0]const u8, context: anytype, comptime resolver: anytype) Error!void {
            const T = ResolverTrampoline(@TypeOf(context), resolver);
            if (!c.cwist_graphql_add_query(self.raw, try z(field), &T.call, ctxPtr(context))) return error.Rejected;
        }

        /// Registers or replaces a top-level mutation field.
        pub fn addMutation(self: Schema, field: [:0]const u8, context: anytype, comptime resolver: anytype) Error!void {
            const T = ResolverTrampoline(@TypeOf(context), resolver);
            if (!c.cwist_graphql_add_mutation(self.raw, try z(field), &T.call, ctxPtr(context))) return error.Rejected;
        }

        /// Executes a JSON request body (`query`, optional `variables` and
        /// `operationName`) and returns the JSON answer, owned by the
        /// caller. `error.Rejected` when the request cannot be executed
        /// at all.
        pub fn execute(self: Schema, request_json: [:0]const u8) Error!root.SString {
            var out: [*c]c.cwist_sstring = null;
            const ok = support.consume(c.cwist_graphql_execute(self.raw, try z(request_json), &out));
            const answer = root.SString.take(out);
            if (!ok) {
                if (answer) |a| a.deinit();
                return error.Rejected;
            }
            return answer orelse error.Rejected;
        }

        /// Answers a POST request (`application/json` or
        /// `application/graphql`) from inside a route handler.
        pub fn serve(self: Schema, req: root.Request, res: root.Response) void {
            c.cwist_graphql_serve(self.raw, req.raw, res.raw);
        }
    };

    /// The root field and arguments of a `subscription` operation.
    pub const SubscriptionField = struct {
        /// Points into the caller's buffer.
        field: [:0]const u8,
        /// Owned by the caller; null when the field has no arguments.
        args: ?Json,

        pub fn deinit(self: SubscriptionField) void {
            if (self.args) |a| a.deinit();
        }
    };

    /// Parses GraphQL source starting with `subscription`. Null when it is
    /// not a subscription or `field_buf` is too small for the field name.
    pub fn parseSubscription(query: [:0]const u8, variables: ?Value, field_buf: []u8) Error!?SubscriptionField {
        if (field_buf.len == 0) return error.BufferTooSmall;
        var args: [*c]c.cJSON = null;
        const vars: [*c]const c.cJSON = if (variables) |v| v.raw else null;
        if (!c.cwist_graphql_parse_subscription(try z(query), vars, field_buf.ptr, field_buf.len, &args)) {
            if (args != null) c.cJSON_Delete(args);
            return null;
        }
        const name = std.mem.sliceTo(field_buf, 0);
        if (name.len >= field_buf.len) {
            if (args != null) c.cJSON_Delete(args);
            return error.BufferTooSmall;
        }
        return .{ .field = field_buf[0..name.len :0], .args = Json.take(args) };
    }

    /// The topics one subscription operation listens to. A subscription
    /// resolver creates one and returns it; CWIST then owns it. `deinit`
    /// only a source that was not returned.
    pub const EventSource = struct {
        raw: *c.cwist_graphql_event_source_t,

        pub fn init() Error!EventSource {
            return .{ .raw = c.cwist_graphql_event_source_create() orelse return error.NoMemory };
        }

        pub fn addTopic(self: EventSource, topic: [:0]const u8) Error!void {
            if (!c.cwist_graphql_event_source_add_topic(self.raw, try z(topic))) return error.Rejected;
        }

        pub fn deinit(self: EventSource) void {
            c.cwist_graphql_event_source_destroy(self.raw);
        }
    };

    fn SubscribeTrampoline(comptime Context: type, comptime resolver: anytype) type {
        checkContext(Context);
        return struct {
            fn call(args: [*c]const c.cJSON, variables: [*c]const c.cJSON, ctx: ?*anyopaque) callconv(.c) ?*c.cwist_graphql_event_source_t {
                const result = resolver(ctxCast(Context, ctx), Value.fromC(args), Value.fromC(variables));
                const source: EventSource = support.okOrNull(EventSource, result) orelse return null;
                return source.raw;
            }
        };
    }

    /// Publishes an event to the in-process broker: every subscription
    /// listening to `topic` gets a `next` message whose field value is
    /// `payload` (JSON null without one). `payload` is borrowed. Thread
    /// safe. Returns the number of messages queued.
    pub fn publish(topic: [:0]const u8, payload: ?Value) Error!usize {
        return c.cwist_graphql_publish(try z(topic), if (payload) |p| p.raw else null);
    }

    /// A graphql-ws (`graphql-transport-ws`) endpoint over a schema.
    ///
    /// The schema is borrowed and must outlive the endpoint. Connections
    /// are served on a reactor the application runs (`Reactor`). CWIST has
    /// no app route for this endpoint, so the application supplies the
    /// upgraded socket itself (see `upgrade` and `attach`).
    pub const Subscriptions = struct {
        raw: *c.cwist_graphql_ws_t,

        pub fn init(schema: Schema) Error!Subscriptions {
            return .{ .raw = c.cwist_graphql_ws_create(schema.raw) orelse return error.NoMemory };
        }

        /// Frees the endpoint. Every attached connection must be gone:
        /// stop the reactors that serve it first.
        pub fn deinit(self: Subscriptions) void {
            c.cwist_graphql_ws_destroy(self.raw);
        }

        /// Open subscriptions allowed per connection; 0 removes the limit.
        pub fn setMaxOperations(self: Subscriptions, max: usize) void {
            c.cwist_graphql_ws_set_max_operations(self.raw, max);
        }

        /// Registers an authentication callback invoked on `connection_init`
        /// with the client's `connection_params` JSON payload. Returning
        /// true accepts and sends `connection_ack`; returning false rejects
        /// with close code 4401. The context is borrowed and must outlive
        /// the endpoint.
        pub fn setAuthCallback(self: Subscriptions, context: anytype, comptime auth_fn: anytype) void {
            const Context = @TypeOf(context);
            checkContext(Context);
            const T = struct {
                fn call(connection_params: [*c]const c.cJSON, ctx: ?*anyopaque) callconv(.c) bool {
                    return auth_fn(ctxCast(Context, ctx), Value.fromC(connection_params));
                }
            };
            c.cwist_graphql_ws_set_auth_cb(self.raw, &T.call, ctxPtr(context));
        }

        /// Clears any previously registered authentication callback.
        pub fn clearAuthCallback(self: Subscriptions) void {
            c.cwist_graphql_ws_set_auth_cb(self.raw, null, null);
        }

        /// Registers or replaces a subscription field. The resolver is
        /// `fn (Context, args: ?Value, variables: ?Value) !EventSource`
        /// (or `?EventSource`), runs on the reactor thread once per
        /// `subscribe`, and rejects the operation with an error or null.
        /// The context is borrowed and must outlive the endpoint.
        pub fn addSubscription(self: Subscriptions, field: [:0]const u8, context: anytype, comptime resolver: anytype) Error!void {
            const T = SubscribeTrampoline(@TypeOf(context), resolver);
            if (!c.cwist_graphql_ws_add_subscription(self.raw, try z(field), &T.call, ctxPtr(context))) return error.Rejected;
        }

        /// Serves the endpoint on an app route, for example "/graphql":
        /// the app upgrades the connection and drives it on its reactor,
        /// so no reactor, upgrade or `attach` of your own is needed.
        /// Middleware, `App.wsAllowOrigins` and `App.wsDeflate` apply to
        /// the route. Needs the reactor server mode; in classic mode an
        /// upgrade is answered with 501.
        ///
        /// The route and each of its connections hold their own
        /// reference: `deinit` may be called any time after this call and
        /// the endpoint is freed when the last reference goes. The schema
        /// must outlive all of that. Register before `listen`. `publish`
        /// reaches the connections of the calling process only.
        pub fn route(self: Subscriptions, app: *root.App, path: [:0]const u8) Error!void {
            if (!support.consume(c.cwist_app_graphql_ws(app.raw, try z(path), self.raw))) return error.Route;
        }

        /// `upgradeResponse` that also requires and selects the
        /// `graphql-transport-ws` subprotocol.
        pub fn upgradeResponse(req: root.Request, res: root.Response, origins: ?[]const [:0]const u8) Error!bool {
            const list = try Origins.init(origins);
            if (origins == null) return c.cwist_graphql_ws_upgrade_response(req.raw, res.raw);
            return c.cwist_graphql_ws_upgrade_response_ex(req.raw, res.raw, list.ptr(), list.len);
        }

        /// Writes the upgrade answer for `req` to a socket the caller
        /// owns. True when the socket is upgraded and ready for `attach`.
        pub fn upgrade(req: root.Request, client_fd: c_int, origins: ?[]const [:0]const u8) Error!bool {
            const list = try Origins.init(origins);
            if (origins == null) return c.cwist_graphql_ws_upgrade(req.raw, client_fd);
            return c.cwist_graphql_ws_upgrade_ex(req.raw, client_fd, list.ptr(), list.len);
        }

        /// Hands an upgraded socket to `reactor`. `initial` holds bytes
        /// already read past the upgrade request. `init_timeout_ms` is
        /// the `connection_init` deadline (null: 5 seconds, 0: none).
        /// The socket belongs to CWIST from here on, also on failure
        /// (it is closed then).
        pub fn attach(self: Subscriptions, fd: c_int, reactor: Reactor, initial: []const u8, init_timeout_ms: ?u64) Error!void {
            const data: [*c]const u8 = if (initial.len == 0) null else initial.ptr;
            const ok = if (init_timeout_ms) |ms|
                c.cwist_graphql_ws_attach_ex(self.raw, fd, reactor.raw, data, initial.len, ms)
            else
                c.cwist_graphql_ws_attach(self.raw, fd, reactor.raw, data, initial.len);
            if (!ok) return error.Rejected;
        }
    };
};

pub const livemsg = struct {
    pub const max_message_bytes: usize = c.CWIST_LIVEMSG_MAX_MESSAGE_BYTES;

    pub const Transport = enum { websocket, webrtc };
    pub const Codec = enum { raw, json };

    pub const Signaling = union(enum) {
        /// CWIST's default path (`/signal` for WebRTC).
        default,
        /// No HTTP signaling route; use `Runtime.webrtcOffer`.
        disabled,
        path: [:0]const u8,
    };

    pub const Options = struct {
        transport: Transport = .websocket,
        codec: Codec = .raw,
        /// TCP port of the HTTP listener.
        port: u16,
        /// UDP port for WebRTC; 0 picks one.
        udp_port: u16 = 0,
        /// WebSocket route; null keeps the default.
        ws_path: ?[:0]const u8 = null,
        signaling: Signaling = .default,
    };

    pub const SendError = error{ Backpressure, TooLarge, NoMemory, Rejected };

    fn check(rc: c_int) SendError!void {
        if (rc == 0) return;
        const E = std.c.E;
        if (rc == -@as(c_int, @backingInt(E.AGAIN))) return error.Backpressure;
        if (rc == -@as(c_int, @backingInt(E.MSGSIZE))) return error.TooLarge;
        if (rc == -@as(c_int, @backingInt(E.NOMEM))) return error.NoMemory;
        return error.Rejected;
    }

    /// One message as the handler sees it; borrowed for the call.
    pub const Input = union(Codec) {
        raw: []const u8,
        json: Value,
    };

    /// The answer to the message being handled. Nothing is sent when it
    /// stays empty or the handler fails.
    pub const Reply = struct {
        raw: *c.cwist_livemsg_reply,

        /// Appends bytes to the answer.
        pub fn write(self: Reply, bytes: []const u8) SendError!void {
            return check(c.cwist_livemsg_reply_write(self.raw, bytes.ptr, bytes.len));
        }

        /// Appends the serialized tree (borrowed) to the answer.
        pub fn writeJson(self: Reply, value: Value) SendError!void {
            return check(c.cwist_livemsg_reply_set_json(self.raw, @constCast(value.raw)));
        }
    };

    /// One WebSocket connection or WebRTC data channel. Valid from the
    /// `connect` callback until `disconnect` returns; use it on the
    /// transport's reactor thread only.
    pub const Peer = struct {
        raw: *c.cwist_livemsg_peer,

        /// Queues a binary message without blocking.
        pub fn sendRaw(self: Peer, bytes: []const u8) SendError!void {
            return check(c.cwist_livemsg_send_raw(self.raw, bytes.ptr, bytes.len));
        }

        /// Queues the serialized tree (borrowed) as a text message.
        pub fn sendJson(self: Peer, value: Value) SendError!void {
            return check(c.cwist_livemsg_send_json(self.raw, value.raw));
        }

        /// Storage in the arena of the message being handled, released by
        /// CWIST when the handler returns. Null outside a message handler
        /// or without memory.
        pub fn alloc(self: Peer, size: usize) ?[]u8 {
            const p = c.cwist_livemsg_alloc(self.raw, size) orelse return null;
            return @as([*]u8, @ptrCast(p))[0..size];
        }

        /// The runtime this peer belongs to, for `forEachPeer`. A view:
        /// do not `deinit` it.
        pub fn runtime(self: Peer) Runtime {
            return .{ .raw = c.cwist_livemsg_peer_ctx(self.raw).? };
        }
    };

    const Pending = extern struct {
        msg: ?*const anyopaque,
        len: usize,
    };

    fn Trampolines(comptime codec: Codec, comptime Context: type, comptime handlers: type) type {
        checkContext(Context);
        return struct {
            fn process(peer: ?*c.cwist_livemsg_peer, msg: ?*const anyopaque, len: usize, result: [*c]?*anyopaque, _: ?*anyopaque) callconv(.c) c_int {
                // Both C phases run back to back; the first only carries
                // the input over to the second in the message arena.
                const slot: *Pending = @ptrCast(@alignCast(c.cwist_livemsg_alloc(peer, @sizeOf(Pending)) orelse return c.CWIST_LIVEMSG_NO_REPLY));
                slot.* = .{ .msg = msg, .len = len };
                result.* = slot;
                return c.CWIST_LIVEMSG_OK;
            }

            fn respond(peer: ?*c.cwist_livemsg_peer, result: ?*anyopaque, reply: ?*c.cwist_livemsg_reply, user: ?*anyopaque) callconv(.c) c_int {
                const p = peer orelse return c.CWIST_LIVEMSG_NO_REPLY;
                const r = reply orelse return c.CWIST_LIVEMSG_NO_REPLY;
                const slot: *Pending = @ptrCast(@alignCast(result orelse return c.CWIST_LIVEMSG_NO_REPLY));
                const input: Input = switch (codec) {
                    .raw => .{ .raw = if (slot.msg) |m| @as([*]const u8, @ptrCast(m))[0..slot.len] else "" },
                    .json => .{ .json = .{ .raw = @ptrCast(@alignCast(slot.msg orelse return c.CWIST_LIVEMSG_NO_REPLY)) } },
                };
                const ok = support.succeeded(handlers.message(ctxCast(Context, user), Peer{ .raw = p }, input, Reply{ .raw = r }));
                return if (ok) c.CWIST_LIVEMSG_OK else c.CWIST_LIVEMSG_NO_REPLY;
            }

            fn connect(peer: ?*c.cwist_livemsg_peer, user: ?*anyopaque) callconv(.c) void {
                handlers.connect(ctxCast(Context, user), Peer{ .raw = peer orelse return });
            }

            fn disconnect(peer: ?*c.cwist_livemsg_peer, user: ?*anyopaque) callconv(.c) void {
                handlers.disconnect(ctxCast(Context, user), Peer{ .raw = peer orelse return });
            }
        };
    }

    /// Builds the C configuration for `options`.
    ///
    /// `handlers` is a struct type with
    /// `pub fn message(Context, Peer, Input, Reply) !void` and, optionally,
    /// `pub fn connect(Context, Peer) void` and
    /// `pub fn disconnect(Context, Peer) void`. `message` fills the reply;
    /// when it returns an error nothing is sent. The path strings are
    /// copied by `Runtime.init`; `context` is borrowed and must outlive
    /// the runtime.
    pub fn config(comptime handlers: type, options: Options, context: anytype) Error!c.cwist_livemsg_config {
        const T = Trampolines(options_codec(handlers), @TypeOf(context), handlers);
        var cfg: c.cwist_livemsg_config = undefined;
        c.cwist_livemsg_config_init(&cfg, switch (options.transport) {
            .websocket => c.CWIST_LIVEMSG_TRANSPORT_WS,
            .webrtc => c.CWIST_LIVEMSG_TRANSPORT_WEBRTC,
        });
        if (options.codec != options_codec(handlers)) return error.Config;
        cfg.codec = switch (options.codec) {
            .raw => c.CWIST_LIVEMSG_CODEC_RAW,
            .json => c.CWIST_LIVEMSG_CODEC_JSON,
        };
        cfg.port = options.port;
        cfg.udp_port = options.udp_port;
        if (options.ws_path) |p| cfg.ws_path = try z(p);
        switch (options.signaling) {
            .default => {},
            .disabled => cfg.signaling_path = null,
            .path => |p| cfg.signaling_path = try z(p),
        }
        cfg.process = &T.process;
        cfg.respond = &T.respond;
        cfg.on_connect = if (@hasDecl(handlers, "connect")) &T.connect else null;
        cfg.on_disconnect = if (@hasDecl(handlers, "disconnect")) &T.disconnect else null;
        cfg.user_data = ctxPtr(context);
        return cfg;
    }

    /// The codec a handler set is written for: its `pub const codec`, or
    /// raw without one. `Options.codec` must match it.
    fn options_codec(comptime handlers: type) Codec {
        return if (@hasDecl(handlers, "codec")) handlers.codec else .raw;
    }

    /// A message runtime: one HTTP listener plus its WebSocket route or
    /// WebRTC context.
    pub const Runtime = struct {
        raw: *c.cwist_livemsg_ctx,

        /// Creates the runtime without starting its listener. See
        /// `config` for `handlers` and `context`.
        pub fn init(comptime handlers: type, options: Options, context: anytype) Error!Runtime {
            const cfg = try config(handlers, options, context);
            return .{ .raw = c.cwist_livemsg_create(&cfg) orelse return error.Config };
        }

        /// Serves in the calling process until `cwist.shutdown()`.
        pub fn run(self: Runtime) Error!void {
            if (c.cwist_livemsg_run(self.raw) != 0) return error.Listen;
        }

        /// Stops the transports and frees the runtime. Call after `run`
        /// has returned. Remaining peers get their `disconnect` callback.
        pub fn deinit(self: Runtime) void {
            c.cwist_livemsg_destroy(self.raw);
        }

        /// Calls `visit(context, peer)` for every connected peer. Reactor
        /// thread only (for example from a message handler, through
        /// `Peer.runtime`).
        pub fn forEachPeer(self: Runtime, context: anytype, comptime visit: anytype) void {
            const Context = @TypeOf(context);
            checkContext(Context);
            const T = struct {
                fn call(peer: ?*c.cwist_livemsg_peer, arg: ?*anyopaque) callconv(.c) void {
                    visit(ctxCast(Context, arg), Peer{ .raw = peer orelse return });
                }
            };
            c.cwist_livemsg_foreach_peer(self.raw, &T.call, ctxPtr(context));
        }

        /// Answers an SDP offer received outside the built-in signaling
        /// route (WebRTC transport only). The answer is owned by the
        /// caller.
        pub fn webrtcOffer(self: Runtime, offer_sdp: [:0]const u8) Error!CwistString {
            var answer: [*c]u8 = null;
            const rc = c.cwist_livemsg_webrtc_offer(self.raw, try z(offer_sdp), &answer);
            const owned = CwistString.take(answer);
            if (rc != 0) {
                if (owned) |o| o.deinit();
                return error.Rejected;
            }
            return owned orelse error.NoMemory;
        }
    };

    /// Creates, runs and frees a runtime from a configuration function
    /// (`fn () Error!c.cwist_livemsg_config`, usually a call to `config`).
    /// Returns when the server shuts down.
    pub fn serve(comptime make: fn () Error!c.cwist_livemsg_config) Error!void {
        const T = struct {
            fn call() callconv(.c) c.cwist_livemsg_config {
                // A zeroed configuration has no handlers and is refused.
                return make() catch std.mem.zeroes(c.cwist_livemsg_config);
            }
        };
        if (c.cwist_livemsg_serve(&T.call) != 0) return error.Listen;
    }

    /// `serve` with the program arguments passed to the configuration
    /// function (`fn (args: []const [*:0]const u8) Error!c.cwist_livemsg_config`).
    pub fn serveArgs(args: []const [*:0]u8, comptime make: fn ([]const [*:0]const u8) Error!c.cwist_livemsg_config) Error!void {
        const T = struct {
            fn call(argc: c_int, argv: [*c][*c]u8) callconv(.c) c.cwist_livemsg_config {
                const n: usize = if (argc < 0 or argv == null) 0 else @intCast(argc);
                const list: []const [*:0]const u8 = if (n == 0) &.{} else @as([*]const [*:0]const u8, @ptrCast(argv))[0..n];
                return make(list) catch std.mem.zeroes(c.cwist_livemsg_config);
            }
        };
        if (args.len > std.math.maxInt(c_int)) return error.Config;
        const argv: [*c][*c]u8 = if (args.len == 0) null else @ptrCast(@constCast(args.ptr));
        if (c.cwist_livemsg_serve_args(@intCast(args.len), argv, &T.call) != 0) return error.Listen;
    }
};

pub const webrtc = struct {
    pub const DataType = enum {
        binary,
        string,

        fn toC(self: DataType) c.cwist_webrtc_data_type {
            return switch (self) {
                .binary => c.CWIST_WEBRTC_DATA_BINARY,
                .string => c.CWIST_WEBRTC_DATA_STRING,
            };
        }
    };

    /// One peer connection. A value passed to a callback is valid for
    /// that call; `retain` it to keep it, and `release` it once. Sends on
    /// a retained connection fail after its close callback ran. `send`,
    /// `close`, `retain` and `release` are safe from any thread.
    pub const Conn = struct {
        raw: *c.cwist_webrtc_conn,

        /// Sends or queues one message on a data channel (at most 262144
        /// bytes; the queue holds 4 MiB).
        pub fn send(self: Conn, channel_id: u16, bytes: []const u8, kind: DataType) Error!void {
            if (c.cwist_webrtc_conn_send(self.raw, channel_id, bytes.ptr, bytes.len, kind.toC()) != 0) return error.Rejected;
        }

        /// Bytes accepted by `send` and not yet handed to SCTP.
        pub fn bufferedAmount(self: Conn) usize {
            return c.cwist_webrtc_conn_buffered_amount(self.raw);
        }

        pub fn retain(self: Conn) Conn {
            c.cwist_webrtc_conn_retain(self.raw);
            return self;
        }

        pub fn release(self: Conn) void {
            c.cwist_webrtc_conn_release(self.raw);
        }

        pub fn close(self: Conn) void {
            c.cwist_webrtc_conn_close(self.raw);
        }
    };

    /// A DataChannel-only WebRTC endpoint (ICE-lite, DTLS, SCTP) on one
    /// UDP port.
    ///
    /// Callbacks run on the context's reactor thread; set them before
    /// answering the first offer. Callback contexts are borrowed and must
    /// outlive the context. A context belongs to the process that created
    /// it.
    pub const Context = struct {
        raw: *c.cwist_webrtc_ctx,

        /// Binds `udp_port` (0 picks one) and runs on a private reactor thread.
        pub fn init(udp_port: u16) Error!Context {
            return .{ .raw = c.cwist_webrtc_ctx_new(udp_port) orelse return error.Config };
        }

        /// Like `init`, on a reactor the caller runs; it must keep running
        /// until `deinit` returns.
        pub fn initOn(reactor: Reactor, udp_port: u16) Error!Context {
            return .{ .raw = c.cwist_webrtc_ctx_new_on(reactor.raw, udp_port) orelse return error.Config };
        }

        /// Closes every connection and frees the context. Any thread.
        pub fn deinit(self: Context) void {
            c.cwist_webrtc_ctx_free(self.raw);
        }

        /// The bound UDP port.
        pub fn port(self: Context) u16 {
            return c.cwist_webrtc_ctx_port(self.raw);
        }

        /// The local certificate fingerprint (SHA-256, colon separated
        /// hex), valid until `deinit`.
        pub fn fingerprint(self: Context) ?[:0]const u8 {
            return support.cString(c.cwist_webrtc_ctx_fingerprint(self.raw));
        }

        /// Connections whose SCTP association is up.
        pub fn connectionCount(self: Context) usize {
            const n = c.cwist_webrtc_ctx_connection_count(self.raw);
            return if (n < 0) 0 else @intCast(n);
        }

        /// Answers a browser SDP offer into `answer_buf` and returns the
        /// answer. Any thread; the connection then completes on the
        /// reactor thread.
        pub fn handleOffer(self: Context, offer: [:0]const u8, answer_buf: []u8) Error![:0]const u8 {
            if (answer_buf.len == 0) return error.BufferTooSmall;
            if (c.cwist_webrtc_handle_offer(self.raw, try z(offer), answer_buf.ptr, answer_buf.len) != 0) return error.Rejected;
            const n = std.mem.sliceTo(answer_buf, 0).len;
            if (n >= answer_buf.len) return error.BufferTooSmall;
            return answer_buf[0..n :0];
        }

        /// `handler` is `fn (Context, Conn, channel_id: u16, data: []const u8, DataType) void`.
        pub fn onMessage(self: Context, context: anytype, comptime handler: anytype) void {
            const Ctx = @TypeOf(context);
            checkContext(Ctx);
            const T = struct {
                fn call(conn: ?*c.cwist_webrtc_conn, channel: u16, data: [*c]const u8, len: usize, kind: c.cwist_webrtc_data_type, user: ?*anyopaque) callconv(.c) void {
                    const bytes: []const u8 = if (data == null) "" else data[0..len];
                    const k: DataType = if (kind == c.CWIST_WEBRTC_DATA_STRING) .string else .binary;
                    handler(ctxCast(Ctx, user), Conn{ .raw = conn orelse return }, channel, bytes, k);
                }
            };
            c.cwist_webrtc_ctx_set_message_handler(self.raw, &T.call, ctxPtr(context));
        }

        /// `handler` is `fn (Context, Conn, channel_id: u16, label: ?[:0]const u8) void`,
        /// called when the remote peer opens a channel.
        pub fn onChannel(self: Context, context: anytype, comptime handler: anytype) void {
            const Ctx = @TypeOf(context);
            checkContext(Ctx);
            const T = struct {
                fn call(conn: ?*c.cwist_webrtc_conn, channel: u16, label: [*c]const u8, user: ?*anyopaque) callconv(.c) void {
                    handler(ctxCast(Ctx, user), Conn{ .raw = conn orelse return }, channel, support.cString(label));
                }
            };
            c.cwist_webrtc_ctx_set_channel_handler(self.raw, &T.call, ctxPtr(context));
        }

        /// `handler` is `fn (Context, Conn) void`, called once per
        /// connection whose association came up.
        pub fn onClose(self: Context, context: anytype, comptime handler: anytype) void {
            const Ctx = @TypeOf(context);
            checkContext(Ctx);
            const T = struct {
                fn call(conn: ?*c.cwist_webrtc_conn, user: ?*anyopaque) callconv(.c) void {
                    handler(ctxCast(Ctx, user), Conn{ .raw = conn orelse return });
                }
            };
            c.cwist_webrtc_ctx_set_close_handler(self.raw, &T.call, ctxPtr(context));
        }
    };
};

/// The HTTP/3 context of an app, from `App.http3`. Borrowed: the app owns
/// it and replaces it on every `useHttp3`, `useHttps3` and `useHttps`
/// call, so do not keep it across them.
///
/// The setters write plain fields the server loop reads without
/// synchronization: call them before `listen`, on the thread that
/// configures the app, never while the app is listening. `listen` forks
/// workers that each serve a copy of the context.
pub const Http3Context = struct {
    raw: *c.cwist_http3_context,

    /// Creates a standalone HTTP/3 server context from PEM certificate and key
    /// files. Destroy with `deinit` (do not call `deinit` on a borrowed
    /// `App.http3()` context).
    pub fn init(cert_path: [:0]const u8, key_path: [:0]const u8) Error!Http3Context {
        var out: [*c]c.cwist_http3_context = null;
        if (!support.consume(c.cwist_http3_init_context(&out, try z(cert_path), try z(key_path)))) return error.Config;
        if (out == null) return error.NoMemory;
        return .{ .raw = out };
    }

    /// Creates a standalone HTTP/3 server context with an ephemeral
    /// self-signed certificate. Destroy with `deinit`.
    pub fn initEphemeral() Error!Http3Context {
        var out: [*c]c.cwist_http3_context = null;
        if (!support.consume(c.cwist_http3_init_context_ephemeral(&out))) return error.Config;
        if (out == null) return error.NoMemory;
        return .{ .raw = out };
    }

    /// Destroys a standalone context created by `init` or `initEphemeral`.
    pub fn deinit(self: Http3Context) void {
        c.cwist_http3_destroy_context(self.raw);
    }

    /// Hot-reloads the certificate chain and private key of this context.
    pub fn reload(self: Http3Context, cert_path: [:0]const u8, key_path: [:0]const u8) Error!void {
        if (!support.consume(c.cwist_http3_reload_context(self.raw, try z(cert_path), try z(key_path)))) return error.Config;
    }

    /// Runs the standalone HTTP/3 server event loop on `udp_fd` until stopped.
    pub fn serveLoop(self: Http3Context, udp_fd: c_int, context: anytype, comptime handler: anytype) Error!void {
        const Context = @TypeOf(context);
        checkContext(Context);
        const T = struct {
            fn call(user: ?*anyopaque, req_raw: [*c]c.cwist_http_request, res_raw: [*c]c.cwist_http_response) callconv(.c) void {
                if (req_raw == null or res_raw == null) return;
                const req: root.Request = .{ .raw = req_raw };
                const res: root.Response = .{ .raw = res_raw };
                if (!support.succeeded(handler(ctxCast(Context, user), req, res)) and !res.isDeferred()) {
                    res.setStatus(500);
                }
            }
        };
        if (!support.consume(c.cwist_http3_server_loop(udp_fd, self.raw, &T.call, ctxPtr(context)))) return error.Rejected;
    }

    /// Accepts 0-RTT early data (default off: early data can be
    /// replayed). The replay guard stays on unless disabled.
    pub fn setEarlyData(self: Http3Context, enabled: bool) void {
        c.cwist_http3_set_early_data(self.raw, enabled);
    }

    /// The 0-RTT replay guard (default on): early requests reach the
    /// handler only when they are GET, HEAD or OPTIONS without a body,
    /// the others get 425. Disabling it accepts the replay risk.
    pub fn setEarlyDataGuard(self: Http3Context, enabled: bool) void {
        c.cwist_http3_set_early_data_guard(self.raw, @intFromBool(enabled));
    }

    /// Server push (default off), for `Request.pushResourceHttp3`.
    pub fn setPushEnabled(self: Http3Context, enabled: bool) void {
        c.cwist_http3_set_push_enabled(self.raw, @intFromBool(enabled));
    }

    /// The QUIC datagram extension (default off).
    pub fn setDatagramEnabled(self: Http3Context, enabled: bool) void {
        c.cwist_http3_set_datagram_enabled(self.raw, @intFromBool(enabled));
    }

    /// Handshake timeout in milliseconds; 0 for the default.
    pub fn setHandshakeTimeoutMs(self: Http3Context, ms: u31) void {
        c.cwist_http3_set_handshake_timeout(self.raw, ms);
    }

    /// Idle timeout in milliseconds, rounded up to whole seconds and
    /// capped at 600 s; 0 for the default. It cannot be disabled.
    pub fn setIdleTimeoutMs(self: Http3Context, ms: u31) void {
        c.cwist_http3_set_idle_timeout(self.raw, ms);
    }

    /// Time without forward progress after which a connection is
    /// terminated; 0 for the default.
    pub fn setNoProgressTimeoutMs(self: Http3Context, ms: u31) void {
        c.cwist_http3_set_noprogress_timeout(self.raw, ms);
    }

    /// Keep-alive PING interval, rounded up to whole seconds; 0 for none.
    pub fn setPingPeriodMs(self: Http3Context, ms: u31) void {
        c.cwist_http3_set_ping_period(self.raw, ms);
    }

    /// Calls `on_datagram(context, bytes)` for received datagrams, on the
    /// server loop's thread. The bytes are valid for the call; the
    /// context is borrowed and must outlive the app. While a callback
    /// from `onDatagramConn` is set, raw and channel datagrams go there
    /// instead.
    pub fn onDatagram(self: Http3Context, context: anytype, comptime on_datagram: anytype) void {
        const Context = @TypeOf(context);
        checkContext(Context);
        const T = struct {
            fn call(bytes: ?*const anyopaque, len: usize, user: ?*anyopaque) callconv(.c) void {
                const slice: []const u8 = if (bytes) |b| @as([*]const u8, @ptrCast(b))[0..len] else "";
                on_datagram(ctxCast(Context, user), slice);
            }
        };
        c.cwist_http3_set_datagram_callback(self.raw, &T.call, ctxPtr(context));
    }

    /// Calls `on_datagram(context, Http3Conn, bytes)` for raw datagrams
    /// and datagram-channel payloads, with the connection they arrived
    /// on, so the handler can answer with `Http3Conn.sendDatagram`.
    pub fn onDatagramConn(self: Http3Context, context: anytype, comptime on_datagram: anytype) void {
        const Context = @TypeOf(context);
        checkContext(Context);
        const T = struct {
            fn call(conn: ?*anyopaque, bytes: ?*const anyopaque, len: usize, user: ?*anyopaque) callconv(.c) void {
                const handle = conn orelse return;
                const slice: []const u8 = if (bytes) |b| @as([*]const u8, @ptrCast(b))[0..len] else "";
                on_datagram(ctxCast(Context, user), Http3Conn{ .raw = handle }, slice);
            }
        };
        c.cwist_http3_set_datagram_conn_callback(self.raw, &T.call, ctxPtr(context));
    }

    /// Removes the callback set with `onDatagramConn`.
    pub fn clearDatagramConn(self: Http3Context) void {
        c.cwist_http3_set_datagram_conn_callback(self.raw, null, null);
    }

    pub const CloseError = struct {
        /// True for an application-level close, false for a transport
        /// one.
        app_error: bool,
        code: u64,
        /// The peer's reason phrase, in the buffer given to the call.
        reason: []const u8,
    };

    /// The last CONNECTION_CLOSE a peer sent to this context; null when
    /// none was received. Call it after `listen` has returned, in the
    /// process that served the connection.
    pub fn lastCloseError(self: Http3Context, reason_buf: []u8) ?CloseError {
        var app_error = false;
        var code: u64 = 0;
        if (reason_buf.len > 0) reason_buf[0] = 0;
        if (c.cwist_http3_last_close_error(self.raw, &app_error, &code, if (reason_buf.len > 0) reason_buf.ptr else null, reason_buf.len) != 0) return null;
        const reason = reason_buf[0 .. std.mem.indexOfScalar(u8, reason_buf, 0) orelse 0];
        return .{ .app_error = app_error, .code = code, .reason = reason };
    }
};

/// A QUIC connection handle, from `Request.http3Conn` or a datagram
/// callback. It identifies the connection and may be kept and used from
/// any thread, with `sendDatagram` only.
pub const Http3Conn = struct {
    raw: *anyopaque,

    /// Queues an unreliable datagram (copied). `error.Rejected` when the
    /// connection has closed, the payload exceeds the peer's limit, or
    /// the per-connection queue (1024 datagrams or 1 MiB) is full.
    pub fn sendDatagram(self: Http3Conn, bytes: []const u8) Error!void {
        if (c.cwist_http3_send_datagram(self.raw, bytes.ptr, bytes.len) != 0) return error.Rejected;
    }
};
