//! Real-socket tests for the application wrappers: the other listen entry
//! points, multiport serving and the context-free WebSocket forms.

const std = @import("std");
const cwist = @import("cwist");
const sys = @import("sys");
const t = @import("socket_test.zig");
const testing = std.testing;

fn which(name: *const [4:0]u8, _: cwist.Request, res: cwist.Response) !void {
    try res.setBody(name);
}

test "the thread-pool server and the environment-driven listen" {
    const pool_name: [4:0]u8 = "pool".*;
    const env_name: [4:0]u8 = "env!".*;
    var buf: [1024]u8 = undefined;
    {
        var app = try cwist.App.init();
        defer app.deinit();
        try app.get("/who", &pool_name, which);
        const srv = try t.Server.startHow(&app, false, .pool, 0);
        defer srv.stop();
        try testing.expectEqualStrings("pool", t.bodyOf(try t.get(&buf, srv.port, "/who", "")));
    }
    {
        // One worker: more would fork the test process.
        _ = sys.setenv("CWIST_WORKERS", "1", 1);
        defer _ = sys.unsetenv("CWIST_WORKERS");
        var app = try cwist.App.init();
        defer app.deinit();
        try app.get("/who", &env_name, which);
        const srv = try t.Server.startHow(&app, false, .from_env, 0);
        defer srv.stop();
        try testing.expectEqualStrings("env!", t.bodyOf(try t.get(&buf, srv.port, "/who", "")));
    }
}

fn admin(_: void, _: cwist.Request, res: cwist.Response) !void {
    try res.setBody("admin only");
}

test "multiport serves the app on two ports and a detached sub-app on one" {
    const name: [4:0]u8 = "root".*;
    var app = try cwist.App.init();
    defer app.deinit();
    try app.get("/who", &name, which);

    const self = try testing.allocator.create(t.Server);
    self.* = .{ .thread = undefined, .app = &app, .port = try t.pickPort(), .how = .multiport };
    self.extra_port = try t.pickPort();
    try testing.expect(app.multiportApp(0) == null);
    var sub = app.multiportApp(self.extra_port) orelse return error.NoSubApp;
    try sub.get("/admin", {}, admin);

    cwist.c.g_cwist_drain_timeout_sec = 0;
    t.quietStdout();
    self.thread = try std.Thread.spawn(.{}, t.Server.runPublic, .{self});
    defer self.stop();
    var tries: u32 = 0;
    while (tries < 400 and !self.done.load(.acquire)) : (tries += 1) {
        if (t.connect(self.extra_port)) |fd| {
            _ = sys.close(fd);
            if (t.connect(self.port)) |fd2| {
                _ = sys.close(fd2);
                break;
            }
        }
        t.sleepMs(25);
    }
    try testing.expect(!self.done.load(.acquire));

    var buf: [1024]u8 = undefined;
    try testing.expectEqualStrings("root", t.bodyOf(try t.get(&buf, self.port, "/who", "")));
    try testing.expectEqualStrings("root", t.bodyOf(try t.get(&buf, self.extra_port, "/who", "")));
    try testing.expectEqualStrings("admin only", t.bodyOf(try t.get(&buf, self.extra_port, "/admin", "")));
    try testing.expect(std.mem.startsWith(u8, try t.get(&buf, self.port, "/admin", ""), "HTTP/1.1 404"));
}

fn simpleEcho(ws: *cwist.WebSocket) void {
    while (ws.recv()) |msg| {
        defer msg.deinit();
        ws.sendText(msg.data()) catch return;
    }
}

const Tag = struct {
    text: []const u8,
    freed: std.atomic.Value(u32) = .init(0),
    fn deinit(self: *Tag) void {
        _ = self.freed.fetchAdd(1, .monotonic);
    }
};

fn taggedEcho(tag: *Tag, ws: *cwist.WebSocket) void {
    while (ws.recv()) |msg| {
        defer msg.deinit();
        var b: [64]u8 = undefined;
        ws.sendText(std.fmt.bufPrint(&b, "{s}{s}", .{ tag.text, msg.data() }) catch "?") catch return;
    }
}

fn roundTrip(port: u16, comptime path: []const u8, text: []const u8, out: []u8) ![]const u8 {
    const fd = t.connect(port) orelse return error.Connect;
    defer _ = sys.close(fd);
    try t.sendAll(fd, "GET " ++ path ++ " HTTP/1.1\r\nHost: x\r\n" ++ t.upgrade ++ "\r\n");
    var head: [512]u8 = undefined;
    var n: usize = 0;
    while (n < 4 or !std.mem.eql(u8, head[n - 4 .. n], "\r\n\r\n")) : (n += 1) try t.recvExact(fd, head[n .. n + 1]);
    if (!std.mem.startsWith(u8, head[0..n], "HTTP/1.1 101")) return error.NoUpgrade;
    var fb: [64]u8 = undefined;
    try t.sendAll(fd, t.masked(&fb, 0x81, text));
    const frame = try t.readFrame(fd, out);
    try t.sendAll(fd, t.masked(&fb, 0x88, &.{ 0x03, 0xE8 }));
    var close_buf: [16]u8 = undefined;
    _ = t.readFrame(fd, &close_buf) catch {};
    return frame[1];
}

test "context-free and option WebSocket routes" {
    var tag: Tag = .{ .text = "opt:" };
    {
        var app = try cwist.App.init();
        defer app.deinit();
        try app.websocketSimple("/plain", .{}, simpleEcho);
        try app.websocketSimple("/flagged", .{ .fixed = true }, simpleEcho);
        try app.websocketWith("/with", .{ .fixed = true }, &tag, taggedEcho, Tag.deinit);
        try testing.expectError(error.Route, app.websocketSimple("/named", .{ .name = "n" }, simpleEcho));
        try app.wsDeflate("/plain", false);
        try app.wsDeflate("/flagged", false);
        try app.wsDeflate("/with", false);
        const srv = try t.Server.start(&app, false);
        defer srv.stop();

        var out: [128]u8 = undefined;
        try testing.expectEqualStrings("one", try roundTrip(srv.port, "/plain", "one", &out));
        try testing.expectEqualStrings("two", try roundTrip(srv.port, "/flagged", "two", &out));
        try testing.expectEqualStrings("opt:three", try roundTrip(srv.port, "/with", "three", &out));
        try testing.expectEqual(@as(u32, 0), tag.freed.load(.monotonic));
    }
    try testing.expectEqual(@as(u32, 1), tag.freed.load(.monotonic));
    // A rejected path still releases the owned context, exactly once.
    var app = try cwist.App.init();
    defer app.deinit();
    try testing.expectError(error.InteriorNul, app.websocketWith("/a\x00b", .{}, &tag, taggedEcho, Tag.deinit));
    try testing.expectEqual(@as(u32, 2), tag.freed.load(.monotonic));
}

test "signal handlers install and restore" {
    cwist.web.installSignalHandlers();
    cwist.web.restoreSignalHandlers();
    // Restoring twice is harmless.
    cwist.web.restoreSignalHandlers();
}

fn limited(_: void, _: cwist.Request, res: cwist.Response) !void {
    try res.setBody("ok");
}

test "the per-IP rate limiter answers 429 past the limit" {
    cwist.middleware.rateLimitReset();
    var app = try cwist.App.init();
    defer app.deinit();
    try app.useBuiltinMiddleware(cwist.middleware.rateLimitIp(2));
    try app.get("/limited", {}, limited);
    const srv = try t.Server.start(&app, false);
    defer srv.stop();
    var buf: [1024]u8 = undefined;
    // Server.start probed the port with bare connections, not requests.
    try testing.expect(std.mem.startsWith(u8, try t.get(&buf, srv.port, "/limited", ""), "HTTP/1.1 200"));
    try testing.expect(std.mem.startsWith(u8, try t.get(&buf, srv.port, "/limited", ""), "HTTP/1.1 200"));
    try testing.expect(std.mem.startsWith(u8, try t.get(&buf, srv.port, "/limited", ""), "HTTP/1.1 429"));
    cwist.middleware.rateLimitReset();
    try testing.expect(std.mem.startsWith(u8, try t.get(&buf, srv.port, "/limited", ""), "HTTP/1.1 200"));
}
