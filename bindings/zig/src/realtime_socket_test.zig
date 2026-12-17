//! Socket tests for the realtime wrappers (work package 3): the
//! callback-shaped WebSocket path, fragments and sequenced messages,
//! standalone upgrades, graphql-ws subscriptions on an application
//! reactor, and the livemsg runtime.

const std = @import("std");
const cwist = @import("cwist");
const sys = @import("sys");
const t = @import("socket_test.zig");
const testing = std.testing;

const graphql = cwist.graphql;
const livemsg = cwist.livemsg;
const Json = cwist.Json;
const JsonValue = cwist.JsonValue;

fn has(haystack: []const u8, needle: []const u8) bool {
    return std.mem.indexOf(u8, haystack, needle) != null;
}

fn setTimeout(fd: c_int) void {
    var tv: sys.struct_timeval = .{ .tv_sec = 5, .tv_usec = 0 };
    _ = sys.setsockopt(fd, sys.SOL_SOCKET, sys.SO_RCVTIMEO, &tv, @sizeOf(sys.struct_timeval));
}

/// A connected pair; [0] is the server side, [1] the test's client side.
fn pair() ![2]c_int {
    var sv: [2]c_int = undefined;
    if (sys.socketpair(sys.AF_UNIX, sys.SOCK_STREAM, 0, &sv) != 0) return error.SocketPair;
    setTimeout(sv[1]);
    return sv;
}

fn readHead(fd: c_int, buf: []u8) ![]const u8 {
    var n: usize = 0;
    while (n < 4 or !std.mem.eql(u8, buf[n - 4 .. n], "\r\n\r\n")) : (n += 1) {
        if (n == buf.len) return error.HeadTooLong;
        try t.recvExact(fd, buf[n .. n + 1]);
    }
    return buf[0..n];
}

fn wsOpen(port: u16, comptime path: []const u8) !c_int {
    const fd = t.connect(port) orelse return error.Connect;
    errdefer _ = sys.close(fd);
    try t.sendAll(fd, "GET " ++ path ++ " HTTP/1.1\r\nHost: x\r\n" ++ t.upgrade ++ "\r\n");
    var head: [512]u8 = undefined;
    if (!std.mem.startsWith(u8, try readHead(fd, &head), "HTTP/1.1 101")) return error.NoUpgrade;
    return fd;
}

fn send(fd: c_int, head0: u8, payload: []const u8) !void {
    var buf: [160]u8 = undefined;
    try t.sendAll(fd, t.masked(&buf, head0, payload));
}

const AsyncState = struct {
    messages: std.atomic.Value(u32) = .init(0),

    fn onMessage(self: *AsyncState, ws: cwist.AsyncWebSocket, msg: cwist.Message) void {
        _ = self.messages.fetchAdd(1, .monotonic);
        const text = msg.data();
        if (std.mem.eql(u8, text, "path")) {
            const req = ws.request() orelse return;
            ws.sendText(req.path()) catch {};
        } else if (std.mem.eql(u8, text, "bye")) {
            ws.close();
        } else if (msg.kind() == .text) {
            ws.sendText(text) catch {};
        } else {
            ws.sendBinary(text) catch {};
        }
    }
};

test "the callback-shaped WebSocket route" {
    var state: AsyncState = .{};
    var app = try cwist.App.init();
    defer app.deinit();
    try app.websocketAsync("/async", &state, AsyncState.onMessage);
    try testing.expectError(error.InteriorNul, app.websocketAsync("/a\x00b", &state, AsyncState.onMessage));
    const srv = try t.Server.start(&app, false);
    defer srv.stop();

    const fd = try wsOpen(srv.port, "/async");
    defer _ = sys.close(fd);
    var out: [128]u8 = undefined;
    try send(fd, 0x81, "one");
    var frame = try t.readFrame(fd, &out);
    try testing.expectEqual(@as(u8, 0x81), frame[0]);
    try testing.expectEqualStrings("one", frame[1]);
    try send(fd, 0x82, "\x01\x02");
    frame = try t.readFrame(fd, &out);
    try testing.expectEqual(@as(u8, 0x82), frame[0]);
    try testing.expectEqualStrings("\x01\x02", frame[1]);
    try send(fd, 0x81, "path");
    frame = try t.readFrame(fd, &out);
    try testing.expectEqualStrings("/async", frame[1]);
    // Two frames in one write.
    {
        var b1: [16]u8 = undefined;
        var b2: [16]u8 = undefined;
        var both: [32]u8 = undefined;
        const f1 = t.masked(&b1, 0x81, "aa");
        const f2 = t.masked(&b2, 0x81, "bb");
        @memcpy(both[0..f1.len], f1);
        @memcpy(both[f1.len..][0..f2.len], f2);
        try t.sendAll(fd, both[0 .. f1.len + f2.len]);
        frame = try t.readFrame(fd, &out);
        try testing.expectEqualStrings("aa", frame[1]);
        frame = try t.readFrame(fd, &out);
        try testing.expectEqualStrings("bb", frame[1]);
    }
    // A ping is answered by CWIST and does not reach the handler.
    try send(fd, 0x89, "p");
    frame = try t.readFrame(fd, &out);
    try testing.expectEqual(@as(u8, 0x8A), frame[0]);
    // The handler closes: the client sees the close frame.
    try send(fd, 0x81, "bye");
    frame = try t.readFrame(fd, &out);
    try testing.expectEqual(@as(u8, 0x88), frame[0]);
    try testing.expectEqual(@as(u32, 6), state.messages.load(.monotonic));
}

const Extras = struct {
    late_send_failed: std.atomic.Value(bool) = .init(false),
    done: std.atomic.Value(bool) = .init(false),

    fn handler(self: *Extras, ws: *cwist.WebSocket) void {
        defer self.done.store(true, .release);
        ws.sendFragments(.text, &.{ "he", "", "llo" }) catch return;
        ws.sendFragments(.binary, &.{}) catch return;
        ws.sendSequenced("sequenced payload", 5) catch return;
        const back = ws.recvSequenced() orelse return;
        defer back.deinit();
        ws.sendText(back.bytes()) catch return;
        ws.close();
        // Closed for sending from here on.
        ws.sendText("late") catch {
            self.late_send_failed.store(true, .release);
        };
    }
};

test "fragments, sequenced messages and close on a blocking route" {
    var extras: Extras = .{};
    var app = try cwist.App.init();
    defer app.deinit();
    try app.websocket("/extras", &extras, Extras.handler, null);
    try app.wsDeflate("/extras", false);
    const srv = try t.Server.start(&app, false);
    defer srv.stop();

    const fd = try wsOpen(srv.port, "/extras");
    defer _ = sys.close(fd);
    var out: [128]u8 = undefined;
    // Three text fragments: opcode and FIN only on the ends.
    var frame = try t.readFrame(fd, &out);
    try testing.expectEqual(@as(u8, 0x01), frame[0]);
    try testing.expectEqualStrings("he", frame[1]);
    frame = try t.readFrame(fd, &out);
    try testing.expectEqual(@as(u8, 0x00), frame[0]);
    try testing.expectEqualStrings("", frame[1]);
    frame = try t.readFrame(fd, &out);
    try testing.expectEqual(@as(u8, 0x80), frame[0]);
    try testing.expectEqualStrings("llo", frame[1]);
    // No fragment: one empty message.
    frame = try t.readFrame(fd, &out);
    try testing.expectEqual(@as(u8, 0x82), frame[0]);
    try testing.expectEqualStrings("", frame[1]);
    // 17 bytes in chunks of 5: four binary frames, sent back as they came.
    var chunks: [4][64]u8 = undefined;
    var lens: [4]usize = undefined;
    for (0..4) |i| {
        frame = try t.readFrame(fd, &chunks[i]);
        try testing.expectEqual(@as(u8, 0x82), frame[0]);
        lens[i] = frame[1].len;
    }
    for (0..4) |i| try send(fd, 0x82, chunks[i][0..lens[i]]);
    frame = try t.readFrame(fd, &out);
    try testing.expectEqual(@as(u8, 0x81), frame[0]);
    try testing.expectEqualStrings("sequenced payload", frame[1]);
    frame = try t.readFrame(fd, &out);
    try testing.expectEqual(@as(u8, 0x88), frame[0]);

    var tries: u32 = 0;
    while (!extras.done.load(.acquire) and tries < 200) : (tries += 1) t.sleepMs(10);
    try testing.expect(extras.late_send_failed.load(.acquire));
}

const ws_request = "GET /ws HTTP/1.1\r\nHost: localhost\r\n" ++ t.upgrade;

test "a standalone upgrade on a socket the caller owns" {
    var head: [512]u8 = undefined;
    var out: [64]u8 = undefined;
    {
        const sv = try pair();
        defer _ = sys.close(sv[0]);
        defer _ = sys.close(sv[1]);
        const req = try cwist.OwnedRequest.parse(ws_request ++ "\r\n");
        defer req.deinit();
        var owned = (try cwist.OwnedWebSocket.upgrade(req.request(), sv[0], null)) orelse return error.NoUpgrade;
        defer owned.deinit();
        try testing.expect(std.mem.startsWith(u8, try readHead(sv[1], &head), "HTTP/1.1 101"));

        try owned.ws.sendText("hi");
        var frame = try t.readFrame(sv[1], &out);
        try testing.expectEqualStrings("hi", frame[1]);
        try send(sv[1], 0x81, "yo");
        const msg = owned.ws.recv() orelse return error.NoMessage;
        try testing.expectEqualStrings("yo", msg.data());
        msg.deinit();
        try testing.expectEqualStrings("/ws", owned.ws.request().?.path());

        owned.ws.close();
        frame = try t.readFrame(sv[1], &out);
        try testing.expectEqual(@as(u8, 0x88), frame[0]);
        // A second close and a send after close do nothing harmful.
        owned.ws.close();
        try testing.expectError(error.Config, owned.ws.sendText("late"));
    }
    {
        // An origin outside the list: 403 on the socket and no connection.
        const sv = try pair();
        defer _ = sys.close(sv[0]);
        defer _ = sys.close(sv[1]);
        const req = try cwist.OwnedRequest.parse(ws_request ++ "Origin: https://evil.example\r\n\r\n");
        defer req.deinit();
        try testing.expect((try cwist.OwnedWebSocket.upgrade(req.request(), sv[0], &.{"https://app.example"})) == null);
        try testing.expect(std.mem.startsWith(u8, try readHead(sv[1], &head), "HTTP/1.1 403"));
        try testing.expectError(error.InteriorNul, cwist.OwnedWebSocket.upgrade(req.request(), sv[0], &.{"a\x00b"}));
    }
    {
        const sv = try pair();
        defer _ = sys.close(sv[0]);
        defer _ = sys.close(sv[1]);
        const req = try cwist.OwnedRequest.parse(ws_request ++ "Origin: https://app.example\r\n\r\n");
        defer req.deinit();
        const owned = (try cwist.OwnedWebSocket.upgrade(req.request(), sv[0], &.{"https://app.example"})) orelse return error.NoUpgrade;
        owned.deinit();
        try testing.expect(std.mem.startsWith(u8, try readHead(sv[1], &head), "HTTP/1.1 101"));
    }
}

fn counterSubscribe(_: void, args: ?JsonValue, _: ?JsonValue) !graphql.EventSource {
    const topic = (args orelse return error.NoTopic).get("topic") orelse return error.NoTopic;
    const name = topic.string() orelse return error.NoTopic;
    if (std.mem.eql(u8, name, "reject")) return error.Rejected;
    const source = try graphql.EventSource.init();
    errdefer source.deinit();
    try source.addTopic(name);
    return source;
}

fn runReactor(reactor: cwist.Reactor) void {
    reactor.run();
}

const gql_request = ws_request ++ "Sec-WebSocket-Protocol: graphql-transport-ws\r\n";

test "graphql-ws subscriptions on an application reactor" {
    var schema = try graphql.Schema.init();
    defer schema.deinit();
    const subs = try graphql.Subscriptions.init(schema);
    defer subs.deinit();
    try subs.addSubscription("counter", {}, counterSubscribe);
    const reactor = try cwist.Reactor.init();
    defer reactor.deinit();

    var head: [512]u8 = undefined;
    var out: [128]u8 = undefined;

    // The upgrade is answered on the caller's socket, then the socket is
    // handed to the reactor.
    const sv = try pair();
    defer _ = sys.close(sv[1]);
    {
        const req = try cwist.OwnedRequest.parse(gql_request ++ "\r\n");
        defer req.deinit();
        try testing.expect(try graphql.Subscriptions.upgrade(req.request(), sv[0], null));
        const answer = try readHead(sv[1], &head);
        try testing.expect(std.mem.startsWith(u8, answer, "HTTP/1.1 101"));
        try testing.expect(has(answer, "graphql-transport-ws"));
    }
    try subs.attach(sv[0], reactor, "", null);

    // A connection that never sends connection_init is closed (4408).
    const idle = try pair();
    defer _ = sys.close(idle[1]);
    try subs.attach(idle[0], reactor, "", 20);
    try testing.expectError(error.Rejected, subs.attach(-1, reactor, "", null));

    const thread = try std.Thread.spawn(.{}, runReactor, .{reactor});
    var joined = false;
    defer if (!joined) {
        reactor.stop();
        thread.join();
    };

    try send(sv[1], 0x81, "{\"type\":\"connection_init\"}");
    var frame = try t.readFrame(sv[1], &out);
    try testing.expect(has(frame[1], "connection_ack"));

    try send(sv[1], 0x81, "{\"id\":\"1\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { counter(topic: \\\"zig-topic\\\") }\"}}");
    const payload = try Json.number(7);
    defer payload.deinit();
    var queued: usize = 0;
    var tries: u32 = 0;
    while (queued == 0 and tries < 300) : (tries += 1) {
        queued = try graphql.publish("zig-topic", payload.value());
        if (queued == 0) t.sleepMs(10);
    }
    try testing.expectEqual(@as(usize, 1), queued);
    frame = try t.readFrame(sv[1], &out);
    try testing.expect(has(frame[1], "\"next\""));
    try testing.expect(has(frame[1], "\"counter\":7"));

    // A resolver error rejects the operation with an error message.
    try send(sv[1], 0x81, "{\"id\":\"2\",\"type\":\"subscribe\",\"payload\":{\"query\":\"subscription { counter(topic: \\\"reject\\\") }\"}}");
    frame = try t.readFrame(sv[1], &out);
    try testing.expect(has(frame[1], "\"error\""));
    try testing.expect(has(frame[1], "\"id\":\"2\""));

    // After complete nobody listens any more.
    try send(sv[1], 0x81, "{\"id\":\"1\",\"type\":\"complete\"}");
    tries = 0;
    while (tries < 300 and (try graphql.publish("zig-topic", null)) != 0) : (tries += 1) t.sleepMs(10);
    try testing.expectEqual(@as(usize, 0), try graphql.publish("zig-topic", null));

    frame = try t.readFrame(idle[1], &out);
    try testing.expectEqual(@as(u8, 0x88), frame[0]);
    try testing.expectEqual(@as(u16, 4408), std.mem.readInt(u16, frame[1][0..2], .big));

    reactor.stop();
    reactor.stop();
    thread.join();
    joined = true;
}

test "a WebRTC context on an application reactor" {
    const reactor = try cwist.Reactor.init();
    defer reactor.deinit();
    const thread = try std.Thread.spawn(.{}, runReactor, .{reactor});
    {
        const ctx = try cwist.webrtc.Context.initOn(reactor, 0);
        // deinit waits for the reactor thread to finish the teardown.
        defer ctx.deinit();
        try testing.expect(ctx.port() != 0);
        try testing.expect(ctx.fingerprint() != null);
    }
    reactor.stop();
    thread.join();
}

const Live = struct {
    connects: std.atomic.Value(u32) = .init(0),
    disconnects: std.atomic.Value(u32) = .init(0),

    pub fn connect(self: *Live, peer: livemsg.Peer) void {
        _ = self.connects.fetchAdd(1, .monotonic);
        peer.sendRaw("welcome") catch {};
    }

    pub fn disconnect(self: *Live, _: livemsg.Peer) void {
        _ = self.disconnects.fetchAdd(1, .monotonic);
    }

    pub fn message(self: *Live, peer: livemsg.Peer, input: livemsg.Input, reply: livemsg.Reply) !void {
        const text = input.raw;
        if (std.mem.eql(u8, text, "all")) {
            peer.runtime().forEachPeer(self, broadcast);
            return;
        }
        if (std.mem.eql(u8, text, "fail")) {
            try reply.write("never sent");
            return error.Refused;
        }
        if (std.mem.eql(u8, text, "alloc")) {
            const mem = peer.alloc(4) orelse return error.NoMemory;
            @memcpy(mem, "heap");
            return reply.write(mem);
        }
        try reply.write("re:");
        try reply.write(text);
    }

    fn broadcast(_: *Live, peer: livemsg.Peer) void {
        peer.sendRaw("broadcast") catch {};
    }
};

const LiveJson = struct {
    pub const codec: livemsg.Codec = .json;

    pub fn connect(_: void, peer: livemsg.Peer) void {
        const hello = Json.object() catch return;
        defer hello.deinit();
        hello.putString("hello", "peer") catch return;
        peer.sendJson(hello.value()) catch {};
    }

    pub fn message(_: void, _: livemsg.Peer, input: livemsg.Input, reply: livemsg.Reply) !void {
        const n = (input.json.get("n") orelse return error.NoNumber).number() orelse return error.NoNumber;
        const answer = try Json.object();
        defer answer.deinit();
        try answer.putNumber("twice", n * 2);
        try reply.writeJson(answer.value());
    }
};

fn runLive(rt: livemsg.Runtime, result: *cwist.Error!void) void {
    result.* = rt.run();
}

fn waitListening(port: u16) !void {
    var tries: u32 = 0;
    while (tries < 400) : (tries += 1) {
        if (t.connect(port)) |fd| {
            _ = sys.close(fd);
            return;
        }
        t.sleepMs(25);
    }
    return error.ServerNotUp;
}

fn stopServing(thread: std.Thread) void {
    cwist.shutdown();
    thread.join();
    cwist.c.cwist_shutdown_reset();
}

test "livemsg over WebSocket with raw and JSON codecs" {
    cwist.c.g_cwist_drain_timeout_sec = 0;
    t.quietStdout();
    var out: [128]u8 = undefined;
    {
        var live: Live = .{};
        const port = try t.pickPort();
        const rt = try livemsg.Runtime.init(Live, .{ .port = port, .ws_path = "/live" }, &live);
        var result: cwist.Error!void = {};
        const thread = try std.Thread.spawn(.{}, runLive, .{ rt, &result });
        {
            errdefer stopServing(thread);
            try waitListening(port);
            const fd = try wsOpen(port, "/live");
            defer _ = sys.close(fd);
            var frame = try t.readFrame(fd, &out);
            try testing.expectEqualStrings("welcome", frame[1]);
            try send(fd, 0x82, "hi");
            frame = try t.readFrame(fd, &out);
            try testing.expectEqualStrings("re:hi", frame[1]);
            try send(fd, 0x82, "alloc");
            frame = try t.readFrame(fd, &out);
            try testing.expectEqualStrings("heap", frame[1]);
            // A failing handler sends nothing; the next answer follows.
            try send(fd, 0x82, "fail");
            try send(fd, 0x82, "next");
            frame = try t.readFrame(fd, &out);
            try testing.expectEqualStrings("re:next", frame[1]);
            try send(fd, 0x82, "all");
            frame = try t.readFrame(fd, &out);
            try testing.expectEqualStrings("broadcast", frame[1]);
        }
        stopServing(thread);
        try result;
        rt.deinit();
        try testing.expectEqual(@as(u32, 1), live.connects.load(.monotonic));
        try testing.expectEqual(@as(u32, 1), live.disconnects.load(.monotonic));
    }
    {
        const port = try t.pickPort();
        const rt = try livemsg.Runtime.init(LiveJson, .{ .port = port, .codec = .json }, {});
        defer rt.deinit();
        var result: cwist.Error!void = {};
        const thread = try std.Thread.spawn(.{}, runLive, .{ rt, &result });
        {
            errdefer stopServing(thread);
            try waitListening(port);
            const fd = try wsOpen(port, "/");
            defer _ = sys.close(fd);
            var frame = try t.readFrame(fd, &out);
            try testing.expectEqualStrings("{\"hello\":\"peer\"}", frame[1]);
            try send(fd, 0x81, "{\"n\":21}");
            frame = try t.readFrame(fd, &out);
            try testing.expectEqual(@as(u8, 0x81), frame[0]);
            try testing.expectEqualStrings("{\"twice\":42}", frame[1]);
        }
        stopServing(thread);
        try result;
    }
}

const Served = struct {
    pub fn message(_: void, _: livemsg.Peer, input: livemsg.Input, reply: livemsg.Reply) !void {
        try reply.write("served:");
        try reply.write(input.raw);
    }
};

// The C entry points take a configuration function without a context, so
// the test passes its port through these.
var serve_port: std.atomic.Value(u16) = .init(0);
var serve_argc: std.atomic.Value(usize) = .init(0);

fn makeConfig() cwist.Error!cwist.c.cwist_livemsg_config {
    return livemsg.config(Served, .{ .port = serve_port.load(.acquire), .ws_path = "/served" }, {});
}

fn makeConfigArgs(args: []const [*:0]const u8) cwist.Error!cwist.c.cwist_livemsg_config {
    serve_argc.store(args.len, .release);
    const path = if (args.len > 1) std.mem.span(args[1]) else "/served";
    return livemsg.config(Served, .{ .port = serve_port.load(.acquire), .ws_path = path }, {});
}

fn failingConfig() cwist.Error!cwist.c.cwist_livemsg_config {
    return error.Config;
}

fn runServe(result: *cwist.Error!void) void {
    result.* = livemsg.serve(makeConfig);
}

fn runServeArgs(result: *cwist.Error!void) void {
    var arg0 = "prog".*;
    var arg1 = "/from-args".*;
    const args = [_][*:0]u8{ &arg0, &arg1 };
    result.* = livemsg.serveArgs(&args, makeConfigArgs);
}

test "livemsg serve entry points" {
    cwist.c.g_cwist_drain_timeout_sec = 0;
    t.quietStdout();
    var out: [128]u8 = undefined;
    // A configuration function that fails ends serve with an error.
    try testing.expectError(error.Listen, livemsg.serve(failingConfig));
    inline for (.{ .{ runServe, "/served" }, .{ runServeArgs, "/from-args" } }) |case| {
        serve_port.store(try t.pickPort(), .release);
        var result: cwist.Error!void = {};
        const thread = try std.Thread.spawn(.{}, case[0], .{&result});
        {
            errdefer stopServing(thread);
            try waitListening(serve_port.load(.acquire));
            const fd = try wsOpen(serve_port.load(.acquire), case[1]);
            defer _ = sys.close(fd);
            try send(fd, 0x82, "x");
            const frame = try t.readFrame(fd, &out);
            try testing.expectEqualStrings("served:x", frame[1]);
        }
        stopServing(thread);
        try result;
    }
    try testing.expectEqual(@as(usize, 2), serve_argc.load(.acquire));
}
