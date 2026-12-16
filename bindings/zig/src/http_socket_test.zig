//! Real-socket tests for the HTTP core wrappers: live SSE streams, chunked
//! producers, file responses, peer addresses and deferred responses.

const std = @import("std");
const cwist = @import("cwist");
const sys = @import("sys");
const t = @import("socket_test.zig");
const testing = std.testing;

fn has(haystack: []const u8, needle: []const u8) bool {
    return std.mem.indexOf(u8, haystack, needle) != null;
}

const Live = struct {
    stream: ?cwist.SseStream = null,
    opened: std.atomic.Value(bool) = .init(false),
};

fn liveHandler(state: *Live, req: cwist.Request, _: cwist.Response) void {
    state.stream = cwist.SseStream.open(req);
    state.opened.store(true, .release);
}

fn chunked(_: void, _: cwist.Request, res: cwist.Response) !void {
    try res.addHeader("X-Stream", "yes");
    try res.streamBegin();
    try res.streamWrite("alpha");
    try res.streamWrite("beta");
    try res.streamEnd();
}

fn whoami(_: void, req: cwist.Request, res: cwist.Response) !void {
    const ip = req.clientIp() orelse return error.NoPeer;
    defer ip.deinit();
    try res.setBody(ip.bytes());
}

var file_path_buf: [160]u8 = undefined;
var file_path: [:0]const u8 = "";

fn fileHandler(_: void, req: cwist.Request, res: cwist.Response) !void {
    if (req.query("missing") != null) {
        try testing.expectError(error.Rejected, res.sendFile("/nonexistent/cwist-zig", null));
        res.setStatus(404);
        return;
    }
    const size = try res.sendFile(file_path, "text/x-test");
    if (size != 9) return error.WrongSize;
}

var released: std.atomic.Value(u32) = .init(0);

fn releaseBody(_: void, _: []const u8) void {
    _ = released.fetchAdd(1, .monotonic);
}

fn managed(_: void, _: cwist.Request, res: cwist.Response) !void {
    try res.setBodyManaged("managed over a socket", {}, releaseBody);
}

test "live SSE, chunked bodies, files and peer address over a socket" {
    var dir_buf: [96]u8 = undefined;
    const dir = try t.scratchDir(&dir_buf, "http");
    defer t.removeDir(dir);
    file_path = try std.mem.printSentinel(&file_path_buf, "{s}/data.txt", .{dir}, 0);
    var cmd: [256]u8 = undefined;
    _ = sys.system((try std.mem.printSentinel(&cmd, "printf 'file body' > {s}", .{file_path}, 0)).ptr);

    var live: Live = .{};
    var app = try cwist.App.init();
    defer app.deinit();
    try app.get("/live", &live, liveHandler);
    try app.get("/chunks", {}, chunked);
    try app.get("/ip", {}, whoami);
    try app.get("/file", {}, fileHandler);
    try app.get("/managed", {}, managed);
    const srv = try t.Server.start(&app, false);
    defer srv.stop();

    var buf: [4096]u8 = undefined;
    const chunks = try t.get(&buf, srv.port, "/chunks", "");
    try testing.expect(std.mem.startsWith(u8, chunks, "HTTP/1.1 200"));
    try testing.expect(t.indexOfIgnoreCase(chunks, "x-stream: yes") != null);
    try testing.expectEqualStrings("5\r\nalpha\r\n4\r\nbeta\r\n0\r\n\r\n", t.bodyOf(chunks));

    try testing.expectEqualStrings("127.0.0.1", t.bodyOf(try t.get(&buf, srv.port, "/ip", "")));

    const file = try t.get(&buf, srv.port, "/file", "");
    try testing.expectEqualStrings("file body", t.bodyOf(file));
    try testing.expect(t.indexOfIgnoreCase(file, "content-type: text/x-test") != null);
    try testing.expect(std.mem.startsWith(u8, try t.get(&buf, srv.port, "/file?missing=1", ""), "HTTP/1.1 404"));

    released.store(0, .monotonic);
    try testing.expectEqualStrings("managed over a socket", t.bodyOf(try t.get(&buf, srv.port, "/managed", "")));
    var waited: u32 = 0;
    while (released.load(.monotonic) == 0 and waited < 200) : (waited += 1) t.sleepMs(10);
    try testing.expectEqual(@as(u32, 1), released.load(.monotonic));

    // The stream outlives the handler: events are sent from this thread.
    const fd = t.connect(srv.port) orelse return error.Connect;
    defer _ = sys.close(fd);
    try t.sendAll(fd, "GET /live HTTP/1.1\r\nHost: x\r\n\r\n");
    waited = 0;
    while (!live.opened.load(.acquire) and waited < 400) : (waited += 1) t.sleepMs(10);
    const stream = live.stream orelse return error.NoStream;
    try stream.comment("ready");
    try stream.sendData("tick", "1");
    try stream.send(.{ .event = "tock", .id = "9", .retry_ms = 250, .data = "2" });
    try testing.expectError(error.InteriorNul, stream.comment("a\x00b"));
    stream.close();
    var len: usize = 0;
    while (len < buf.len) {
        const n = sys.recv(fd, buf[len..].ptr, buf.len - len, 0);
        if (t.interrupted(n)) continue;
        if (n <= 0) break;
        len += @intCast(n);
    }
    const got = buf[0..len];
    try testing.expect(std.mem.startsWith(u8, got, "HTTP/1.1 200"));
    try testing.expect(t.indexOfIgnoreCase(got, "content-type: text/event-stream") != null);
    try testing.expect(has(got, ": ready\n"));
    try testing.expect(has(got, "event: tick\ndata: 1\n\n"));
    try testing.expect(has(got, "id: 9\n"));
    try testing.expect(has(got, "retry: 250\n"));
}

const Pending = struct {
    handle: std.atomic.Value(?*cwist.AsyncResponse) = .init(null),
    refused_after_defer: std.atomic.Value(bool) = .init(false),
};

fn deferred(state: *Pending, req: cwist.Request, res: cwist.Response) void {
    const handle = cwist.AsyncResponse.@"defer"(req, res) orelse return;
    // The response now belongs to the handle.
    if (res.setBody("late") == error.Deferred) state.refused_after_defer.store(true, .release);
    state.handle.store(handle, .release);
}

fn takeHandle(state: *Pending) !*cwist.AsyncResponse {
    var waited: u32 = 0;
    while (waited < 400) : (waited += 1) {
        if (state.handle.swap(null, .acq_rel)) |h| return h;
        t.sleepMs(10);
    }
    return error.NoHandle;
}

const Client = struct {
    port: u16,
    buf: [1024]u8 = undefined,
    len: usize = 0,
    path: []const u8,

    fn run(self: *Client) void {
        var req_buf: [128]u8 = undefined;
        const raw = std.fmt.bufPrint(&req_buf, "GET {s} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n", .{self.path}) catch return;
        const got = t.request(&self.buf, self.port, raw) catch return;
        self.len = got.len;
    }
};

test "deferred responses complete once, from another thread" {
    var state: Pending = .{};
    var app = try cwist.App.init();
    defer app.deinit();
    try app.get("/later", &state, deferred);
    const srv = try t.Server.start(&app, false);
    defer srv.stop();

    // respond: the first completion wins, later ones are refused.
    {
        var client: Client = .{ .port = srv.port, .path = "/later" };
        const thread = try std.Thread.spawn(.{}, Client.run, .{&client});
        const handle = try takeHandle(&state);
        handle.waitDispatched();
        handle.setTimeout(5000);
        try testing.expect(handle.respond(202, "text/plain", "done later"));
        try testing.expect(!handle.respond(200, "text/plain", "again"));
        try testing.expect(!handle.abort(500));
        handle.deinit();
        thread.join();
        const got = client.buf[0..client.len];
        try testing.expect(std.mem.startsWith(u8, got, "HTTP/1.1 202"));
        try testing.expectEqualStrings("done later", t.bodyOf(got));
        try testing.expect(state.refused_after_defer.load(.acquire));
    }
    // respondWith: a full response built by the producer.
    {
        var client: Client = .{ .port = srv.port, .path = "/later" };
        const thread = try std.Thread.spawn(.{}, Client.run, .{&client});
        const handle = try takeHandle(&state);
        var owned = try cwist.OwnedResponse.init();
        owned.setStatus(201);
        try owned.addHeader("X-Built", "producer");
        try owned.setBody("built");
        try testing.expect(handle.respondWith(&owned));
        handle.deinit();
        thread.join();
        const got = client.buf[0..client.len];
        try testing.expect(std.mem.startsWith(u8, got, "HTTP/1.1 201"));
        try testing.expect(t.indexOfIgnoreCase(got, "x-built: producer") != null);
        try testing.expectEqualStrings("built", t.bodyOf(got));
    }
    // deinit without a completion answers 500.
    {
        var client: Client = .{ .port = srv.port, .path = "/later" };
        const thread = try std.Thread.spawn(.{}, Client.run, .{&client});
        const handle = try takeHandle(&state);
        handle.deinit();
        thread.join();
        try testing.expect(std.mem.startsWith(u8, client.buf[0..client.len], "HTTP/1.1 500"));
    }
}
