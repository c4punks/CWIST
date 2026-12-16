//! Socket tests for the wrappers of the C API added in CWIST 4.5.1: the
//! async WebSocket route with open and close hooks, graphql-ws on an app
//! route, gRPC methods with an owned context, and the HTTP/3 context and
//! connection of an app.

const std = @import("std");
const cwist = @import("cwist");
const sys = @import("sys");
const t = @import("socket_test.zig");

const testing = std.testing;
const grpc = cwist.grpc;
const graphql = cwist.graphql;

fn has(haystack: []const u8, needle: []const u8) bool {
    return std.mem.indexOf(u8, haystack, needle) != null;
}

fn readHead(fd: c_int, buf: []u8) ![]const u8 {
    var n: usize = 0;
    while (n < 4 or !std.mem.eql(u8, buf[n - 4 .. n], "\r\n\r\n")) : (n += 1) {
        if (n == buf.len) return error.HeadTooLong;
        try t.recvExact(fd, buf[n .. n + 1]);
    }
    return buf[0..n];
}

fn upgrade(port: u16, comptime path: []const u8, comptime extra: []const u8) !c_int {
    const fd = t.connect(port) orelse return error.Connect;
    errdefer _ = sys.close(fd);
    var tv: sys.struct_timeval = .{ .tv_sec = 5, .tv_usec = 0 };
    _ = sys.setsockopt(fd, sys.SOL_SOCKET, sys.SO_RCVTIMEO, &tv, @sizeOf(sys.struct_timeval));
    try t.sendAll(fd, "GET " ++ path ++ " HTTP/1.1\r\nHost: x\r\n" ++ t.upgrade ++ extra ++ "\r\n");
    var head: [512]u8 = undefined;
    const answer = try readHead(fd, &head);
    if (!std.mem.startsWith(u8, answer, "HTTP/1.1 101")) return error.NoUpgrade;
    return fd;
}

fn send(fd: c_int, head0: u8, payload: []const u8) !void {
    var buf: [200]u8 = undefined;
    try t.sendAll(fd, t.masked(&buf, head0, payload));
}

fn waitFor(counter: *std.atomic.Value(u32), n: u32) !void {
    var tries: u32 = 0;
    while (counter.load(.acquire) < n and tries < 500) : (tries += 1) t.sleepMs(10);
    try testing.expectEqual(n, counter.load(.acquire));
}

const Room = struct {
    opened: std.atomic.Value(u32) = .init(0),
    closed: std.atomic.Value(u32) = .init(0),
    messages: std.atomic.Value(u32) = .init(0),
    released: std.atomic.Value(u32) = .init(0),
    order_ok: std.atomic.Value(bool) = .init(true),

    pub fn open(self: *Room, ws: cwist.AsyncWebSocket) void {
        _ = self.opened.fetchAdd(1, .release);
        // The connection is usable from the open hook.
        ws.sendText("welcome") catch self.order_ok.store(false, .release);
    }

    pub fn message(self: *Room, ws: cwist.AsyncWebSocket, msg: cwist.Message) void {
        if (self.opened.load(.acquire) == 0 or self.closed.load(.acquire) >= self.opened.load(.acquire)) self.order_ok.store(false, .release);
        _ = self.messages.fetchAdd(1, .release);
        if (std.mem.eql(u8, msg.data(), "bye")) ws.close() else ws.sendText(msg.data()) catch {};
    }

    pub fn close(self: *Room, _: cwist.AsyncWebSocket) void {
        _ = self.closed.fetchAdd(1, .release);
    }

    fn release(self: *Room) void {
        _ = self.released.fetchAdd(1, .release);
    }
};

test "an async WebSocket route reports open and close" {
    var room: Room = .{};
    {
        var app = try cwist.App.init();
        defer app.deinit();
        try app.websocketAsyncWith("/room", &room, Room, Room.release);
        const srv = try t.Server.start(&app, false);
        defer srv.stop();

        var out: [128]u8 = undefined;
        // The server ends this connection.
        const first = try upgrade(srv.port, "/room", "");
        var frame = try t.readFrame(first, &out);
        try testing.expectEqualStrings("welcome", frame[1]);
        try send(first, 0x81, "hi");
        frame = try t.readFrame(first, &out);
        try testing.expectEqualStrings("hi", frame[1]);
        try testing.expectEqual(@as(u32, 1), room.opened.load(.acquire));
        try testing.expectEqual(@as(u32, 0), room.closed.load(.acquire));
        try send(first, 0x81, "bye");
        frame = try t.readFrame(first, &out);
        try testing.expectEqual(@as(u8, 0x88), frame[0]);
        _ = sys.close(first);
        try waitFor(&room.closed, 1);

        // The peer drops this one without a close frame.
        const second = try upgrade(srv.port, "/room", "");
        frame = try t.readFrame(second, &out);
        try testing.expectEqualStrings("welcome", frame[1]);
        try testing.expectEqual(@as(u32, 2), room.opened.load(.acquire));
        _ = sys.close(second);
        try waitFor(&room.closed, 2);

        // A refused upgrade is not a connection: no hook runs.
        const plain = t.connect(srv.port) orelse return error.Connect;
        defer _ = sys.close(plain);
        try t.sendAll(plain, "GET /room HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
        var head: [512]u8 = undefined;
        try testing.expect(!std.mem.startsWith(u8, try readHead(plain, &head), "HTTP/1.1 101"));
        try testing.expectEqual(@as(u32, 2), room.opened.load(.acquire));
        try testing.expectEqual(@as(u32, 0), room.released.load(.acquire));
    }
    try testing.expectEqual(@as(u32, 2), room.opened.load(.acquire));
    try testing.expectEqual(@as(u32, 2), room.closed.load(.acquire));
    try testing.expectEqual(@as(u32, 2), room.messages.load(.acquire));
    try testing.expect(room.order_ok.load(.acquire));
    // The app released the context exactly once.
    try testing.expectEqual(@as(u32, 1), room.released.load(.acquire));
}

fn tickSubscribe(_: void, args: ?cwist.JsonValue, _: ?cwist.JsonValue) !graphql.EventSource {
    const topic = (args orelse return error.NoTopic).get("topic") orelse return error.NoTopic;
    const source = try graphql.EventSource.init();
    errdefer source.deinit();
    try source.addTopic(topic.string() orelse return error.NoTopic);
    return source;
}

test "graphql-ws subscriptions on an app route" {
    var schema = try graphql.Schema.init();
    defer schema.deinit();
    var app = try cwist.App.init();
    defer app.deinit();
    {
        // The route keeps its own reference: the endpoint may be released
        // right after the registration.
        const subs = try graphql.Subscriptions.init(schema);
        defer subs.deinit();
        try subs.addSubscription("tick", {}, tickSubscribe);
        try subs.route(&app, "/graphql");
        try testing.expectError(error.InteriorNul, subs.route(&app, "/g\x00"));
    }
    const srv = try t.Server.start(&app, false);
    defer srv.stop();

    var out: [200]u8 = undefined;
    // Without the subprotocol the upgrade is refused.
    try testing.expectError(error.NoUpgrade, upgrade(srv.port, "/graphql", ""));
    const fd = try upgrade(srv.port, "/graphql", "Sec-WebSocket-Protocol: graphql-transport-ws\r\n");
    defer _ = sys.close(fd);
    try send(fd, 0x81, "{\"type\":\"connection_init\"}");
    var frame = try t.readFrame(fd, &out);
    try testing.expect(has(frame[1], "connection_ack"));

    try send(fd, 0x81, "{\"id\":\"1\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { tick(topic: \\\"zig-route\\\") }\"}}");
    const payload = try cwist.Json.number(9);
    defer payload.deinit();
    var queued: usize = 0;
    var tries: u32 = 0;
    while (queued == 0 and tries < 300) : (tries += 1) {
        queued = try graphql.publish("zig-route", payload.value());
        if (queued == 0) t.sleepMs(10);
    }
    try testing.expectEqual(@as(usize, 1), queued);
    frame = try t.readFrame(fd, &out);
    try testing.expect(has(frame[1], "\"next\""));
    try testing.expect(has(frame[1], "\"tick\":9"));

    try send(fd, 0x81, "{\"id\":\"1\",\"type\":\"complete\"}");
    tries = 0;
    while (tries < 300 and (try graphql.publish("zig-route", null)) != 0) : (tries += 1) t.sleepMs(10);
    try testing.expectEqual(@as(usize, 0), try graphql.publish("zig-route", null));
    // Close the connection before the server stops.
    // Frames published before the completion took effect may still be
    // queued; the close frame follows them.
    try send(fd, 0x88, "\x03\xe8");
    tries = 0;
    frame = try t.readFrame(fd, &out);
    while (frame[0] != 0x88 and tries < 300) : (tries += 1) frame = try t.readFrame(fd, &out);
    try testing.expectEqual(@as(u8, 0x88), frame[0]);
}

const Service = struct {
    prefix: []const u8,
    calls: std.atomic.Value(u32) = .init(0),
    released: std.atomic.Value(u32) = .init(0),

    fn greet(self: *Service, _: cwist.Request, res: cwist.Response, message: grpc.Message) !void {
        _ = self.calls.fetchAdd(1, .release);
        var buf: [64]u8 = undefined;
        if (message.data.len > 32) return grpc.setResponse(res, .ok, null, try std.fmt.bufPrint(&buf, "{d}", .{message.data.len}));
        try grpc.setResponse(res, .ok, null, try std.fmt.bufPrint(&buf, "{s}{s}", .{ self.prefix, message.data }));
    }

    fn count(self: *Service, s: grpc.Stream) !void {
        _ = self.calls.fetchAdd(1, .release);
        const first = (try s.recv()) orelse return error.NoRequest;
        var i: u8 = 0;
        while (i < first.data[0]) : (i += 1) try s.send(&.{i});
        s.close(.ok, null);
    }

    fn wait(_: *Service, s: grpc.Stream) !void {
        while (!s.cancelled()) t.sleepMs(5);
        s.close(s.status(), null);
    }

    fn release(self: *Service) void {
        _ = self.released.fetchAdd(1, .release);
    }
};

test "gRPC methods with an owned context serve calls and are released" {
    var service: Service = .{ .prefix = "hello " };
    var streaming: Service = .{ .prefix = "" };
    {
        var app = try cwist.App.init();
        defer app.deinit();
        try app.useHttp2(true);
        try grpc.unaryWith(&app, "zig.Owned", "Greet", &service, Service.greet, Service.release);
        try grpc.streamWith(&app, "zig.Owned", "Count", &streaming, Service.count, Service.release);
        try grpc.streamWith(&app, "zig.Owned", "Wait", &streaming, Service.wait, null);
        try grpc.health(&app);
        const srv = try t.Server.start(&app, false);
        defer srv.stop();

        const client = try grpc.Client.connect("127.0.0.1", srv.port, .{ .connect_timeout_ms = 3000 });
        defer client.close();
        {
            const call = try client.call("/zig.Owned/Greet", "zig", 0);
            defer call.deinit();
            const msg = (try call.recv()) orelse return error.NoMessage;
            try testing.expectEqualStrings("hello zig", msg.data);
            try testing.expect((try call.recv()) == null);
            try testing.expectEqual(grpc.Status.ok, call.finish().status);
        }
        {
            // A request message above 65535 bytes.
            const big = try testing.allocator.alloc(u8, 70_000);
            defer testing.allocator.free(big);
            @memset(big, 'x');
            const call = try client.call("/zig.Owned/Greet", big, 0);
            defer call.deinit();
            const msg = (try call.recv()) orelse return error.NoMessage;
            try testing.expectEqualStrings("70000", msg.data);
            try testing.expect((try call.recv()) == null);
            try testing.expectEqual(grpc.Status.ok, call.finish().status);
        }
        {
            const call = try client.call("/zig.Owned/Count", &.{3}, 0);
            defer call.deinit();
            var n: u8 = 0;
            while (try call.recv()) |msg| : (n += 1) try testing.expectEqual(n, msg.data[0]);
            try testing.expectEqual(@as(u8, 3), n);
            try testing.expectEqual(grpc.Status.ok, call.finish().status);
        }
        try testing.expectEqual(@as(u32, 2), service.calls.load(.acquire));
        try testing.expectEqual(@as(u32, 1), streaming.calls.load(.acquire));
        {
            // A cancelled call leaves the connection usable.
            const call = try client.call("/zig.Owned/Wait", "", 0);
            t.sleepMs(30);
            call.cancel();
            call.deinit();
            const next = try client.call("/zig.Owned/Greet", "again", 0);
            defer next.deinit();
            const msg = (try next.recv()) orelse return error.NoMessage;
            try testing.expectEqualStrings("hello again", msg.data);
            try testing.expect((try next.recv()) == null);
            try testing.expectEqual(grpc.Status.ok, next.finish().status);
        }
        {
            // Health Check for a service nobody registered: NOT_FOUND.
            // HealthCheckRequest { service = 1: "zig.Nobody" }.
            const call = try client.call("/grpc.health.v1.Health/Check", "\x0a\x0azig.Nobody", 0);
            defer call.deinit();
            while (try call.recv()) |_| {}
            try testing.expectEqual(grpc.Status.not_found, call.finish().status);
        }
        {
            // The overall status (empty service name) is known.
            const call = try client.call("/grpc.health.v1.Health/Check", "", 0);
            defer call.deinit();
            try testing.expect((try call.recv()) != null);
            while (try call.recv()) |_| {}
            try testing.expectEqual(grpc.Status.ok, call.finish().status);
        }
        {
            // A retry policy outside the gRFC A6 limits is refused.
            var tbuf: [64]u8 = undefined;
            const target = try std.fmt.bufPrintSentinel(&tbuf, "ipv4:127.0.0.1:{d}", .{srv.port}, 0);
            const policy: grpc.RetryPolicy = .{ .max_attempts = 3, .initial_backoff_ms = 10, .max_backoff_ms = 50, .backoff_multiplier = 2, .retryable = grpc.Status.unavailable.bit() };
            var bad = policy;
            bad.max_attempts = 1;
            try testing.expectError(error.Rejected, grpc.Channel.connect(target, .{ .retry_policy = bad }));
            bad = policy;
            bad.retryable = 0;
            try testing.expectError(error.Rejected, grpc.Channel.connect(target, .{ .retry_policy = bad }));
            bad = policy;
            bad.backoff_multiplier = 0;
            try testing.expectError(error.Rejected, grpc.Channel.connect(target, .{ .retry_policy = bad }));
            const channel = try grpc.Channel.connect(target, .{ .retry_policy = policy });
            channel.close();
        }
        // Removing a method while the server runs releases its context
        // once no call is running; new calls get UNIMPLEMENTED.
        try grpc.unregister(&app, "zig.Owned", "Greet", void, null);
        var tries: u32 = 0;
        while (service.released.load(.acquire) == 0 and tries < 300) : (tries += 1) t.sleepMs(10);
        try testing.expectEqual(@as(u32, 1), service.released.load(.acquire));
        {
            const call = try client.call("/zig.Owned/Greet", "zig", 0);
            defer call.deinit();
            while (try call.recv()) |_| {}
            try testing.expectEqual(grpc.Status.unimplemented, call.finish().status);
        }
        try testing.expectEqual(@as(u32, 0), streaming.released.load(.acquire));
    }
    try testing.expectEqual(@as(u32, 1), service.released.load(.acquire));
    try testing.expectEqual(@as(u32, 1), streaming.released.load(.acquire));
}

const Quic = struct {
    received: std.atomic.Value(u32) = .init(0),
    echoed: std.atomic.Value(u32) = .init(0),
    conn_seen: std.atomic.Value(u32) = .init(0),
    sent_from_handler: std.atomic.Value(u32) = .init(0),
    push_ok: std.atomic.Value(u32) = .init(0),
    push_refused: std.atomic.Value(u32) = .init(0),

    fn onDatagram(self: *Quic, conn: cwist.Http3Conn, bytes: []const u8) void {
        _ = self.received.fetchAdd(1, .release);
        var buf: [64]u8 = undefined;
        const reply = std.fmt.bufPrint(&buf, "echo:{s}", .{bytes}) catch return;
        if (conn.sendDatagram(reply)) |_| {
            _ = self.echoed.fetchAdd(1, .release);
        } else |_| {}
    }

    fn handler(self: *Quic, req: cwist.Request, res: cwist.Response) !void {
        if (req.http3Conn()) |conn| {
            _ = self.conn_seen.fetchAdd(1, .release);
            if (conn.sendDatagram("from handler")) |_| {
                _ = self.sent_from_handler.fetchAdd(1, .release);
            } else |_| {}
            if (req.pushResourceHttp3("/pushed.css", "text/css")) |_| {
                _ = self.push_ok.fetchAdd(1, .release);
            } else |_| {
                _ = self.push_refused.fetchAdd(1, .release);
            }
            try res.setBody("h3");
        } else {
            try res.setBody("not h3");
        }
    }
};

fn pushed(_: void, _: cwist.Request, res: cwist.Response) !void {
    try res.setBody("body{}");
}

test "the HTTP/3 connection of a request: datagrams and push" {
    var quic: Quic = .{};
    var app = try cwist.App.init();
    defer app.deinit();
    try app.useHttps("../../example/othello-web/server.crt", "../../example/othello-web/server.key");
    try app.useHttps3(true);
    const h3 = app.http3() orelse return error.NoContext;
    h3.setDatagramEnabled(true);
    h3.setPushEnabled(true);
    h3.setIdleTimeoutMs(10_000);
    h3.onDatagramConn(&quic, Quic.onDatagram);
    try app.get("/conn", &quic, Quic.handler);
    try app.get("/pushed.css", {}, pushed);
    const srv = try t.Server.start(&app, true);
    defer srv.stop();

    const client = try cwist.Http3Client.init();
    defer client.deinit();
    try client.setServer("127.0.0.1", srv.port);
    client.setTimeoutMs(5000);
    client.setConnTimeoutMs(5000);
    client.setInsecure(true);
    try client.enableDatagrams(true);
    {
        var res = try client.request("/conn", .get, null, "");
        defer res.deinit();
        try testing.expectEqualStrings("h3", res.response().body());
    }
    // The handler saw the QUIC connection of its request.
    try testing.expectEqual(@as(u32, 1), quic.conn_seen.load(.acquire));
    try testing.expectEqual(@as(u32, 1), quic.push_ok.load(.acquire) + quic.push_refused.load(.acquire));

    // Datagrams both ways; requests keep the client's connection moving.
    var got_handler = false;
    var got_echo = false;
    var buf: [128]u8 = undefined;
    var rounds: u32 = 0;
    while (rounds < 20 and !(got_handler and got_echo)) : (rounds += 1) {
        client.sendDatagram("ping") catch {};
        var res = try client.request("/pushed.css", .get, null, "");
        res.deinit();
        while (client.recvDatagram(&buf)) |datagram| {
            if (std.mem.eql(u8, datagram, "from handler")) got_handler = true;
            if (std.mem.eql(u8, datagram, "echo:ping")) got_echo = true;
        }
        if (!(got_handler and got_echo)) t.sleepMs(20);
    }
    try testing.expect(quic.sent_from_handler.load(.acquire) >= 1);
    try testing.expect(got_handler);
    try testing.expect(quic.received.load(.acquire) >= 1);
    try testing.expect(got_echo);

    // A second client closes its connection: the context records the
    // peer's CONNECTION_CLOSE.
    {
        const other = try cwist.Http3Client.init();
        try other.setServer("127.0.0.1", srv.port);
        other.setTimeoutMs(5000);
        other.setInsecure(true);
        var res = try other.request("/pushed.css", .get, null, "");
        res.deinit();
        other.deinit();
    }
    var reason: [64]u8 = undefined;
    var closed: ?cwist.Http3Context.CloseError = null;
    var tries: u32 = 0;
    while (closed == null and tries < 100) : (tries += 1) {
        closed = h3.lastCloseError(&reason);
        if (closed == null) t.sleepMs(10);
    }
    const close = closed orelse return error.NoCloseRecorded;
    // The client ends with a transport close, NO_ERROR.
    try testing.expect(!close.app_error);
    try testing.expectEqual(@as(u64, 0), close.code);
}
