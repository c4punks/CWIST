//! Real-socket round trips for the Zig wrapper: HTTP routes, error
//! handlers, static files, WebSocket echo and origin policy, HTTPS (through
//! curl). CWIST's server state is process-wide, so each test serves one app
//! at a time and stops it with `cwist.shutdown()`.

const std = @import("std");
const cwist = @import("cwist");
const sys = @import("sys");
const testing = std.testing;

test {
    _ = @import("http_socket_test.zig");
    _ = @import("app_socket_test.zig");
    _ = @import("realtime_socket_test.zig");
    _ = @import("client_socket_test.zig");
    _ = @import("data_socket_test.zig");
    _ = @import("round2_socket_test.zig");
}

/// A port the kernel reports free: bind 127.0.0.1:0 and read it back.
pub fn pickPort() !u16 {
    const fd = sys.socket(sys.AF_INET, sys.SOCK_STREAM, 0);
    if (fd < 0) return error.Socket;
    defer _ = sys.close(fd);
    var addr: sys.struct_sockaddr_in = std.mem.zeroes(sys.struct_sockaddr_in);
    addr.sin_family = sys.AF_INET;
    addr.sin_addr.s_addr = std.mem.nativeToBig(u32, 0x7f000001);
    if (sys.bind(fd, @ptrCast(&addr), @sizeOf(sys.struct_sockaddr_in)) != 0) return error.Bind;
    var len: sys.socklen_t = @sizeOf(sys.struct_sockaddr_in);
    if (sys.getsockname(fd, @ptrCast(&addr), &len) != 0) return error.Bind;
    return std.mem.bigToNative(u16, addr.sin_port);
}

/// Creates an empty directory for one test under the build cache (the
/// tests run with bindings/zig as the working directory).
pub fn scratchDir(buf: []u8, comptime name: []const u8) ![:0]const u8 {
    const dir = try std.mem.printSentinel(buf, ".zig-cache/tmp/cwist-" ++ name ++ "-{d}", .{sys.getpid()}, 0);
    var cmd: [256]u8 = undefined;
    if (sys.system((try std.mem.printSentinel(&cmd, "rm -rf {s} && mkdir -p {s}", .{ dir, dir }, 0)).ptr) != 0) return error.Mkdir;
    return dir;
}

pub fn removeDir(dir: [:0]const u8) void {
    var cmd: [256]u8 = undefined;
    _ = sys.system((std.mem.printSentinel(&cmd, "rm -rf {s}", .{dir}, 0) catch return).ptr);
}

var stdout_quiet: std.atomic.Value(bool) = .init(false);

/// Points C's `stdout` stream at /dev/null. The servers print a banner
/// there, and the test runner talks to the build system over fd 1: once
/// stdio's buffer filled up, the banners landed in that conversation.
pub fn quietStdout() void {
    if (stdout_quiet.swap(true, .acq_rel)) return;
    const sink = sys.fopen("/dev/null", "w") orelse return;
    if (@hasDecl(sys, "__stdoutp")) {
        sys.__stdoutp = sink;
    } else if (!@typeInfo(@TypeOf(&sys.stdout)).pointer.attrs.@"const") {
        sys.stdout = sink;
    }
}

pub fn sleepMs(ms: u32) void {
    _ = sys.usleep(ms * 1000);
}

pub const Server = struct {
    thread: std.Thread,
    app: *cwist.App,
    port: u16,
    result: cwist.Error!void = {},
    done: std.atomic.Value(bool) = .init(false),

    how: How = .listen,
    extra_port: u16 = 0,

    pub const How = enum { listen, pool, from_env, multiport };

    fn run(self: *Server) void {
        self.result = switch (self.how) {
            .listen => self.app.listen(self.port),
            .pool => self.app.listenWith(self.port, .{ .workers = 1, .mode = .pool }),
            .from_env => self.app.listenFromEnv(self.port),
            .multiport => self.app.multiport(self.port, &.{self.extra_port}),
        };
        self.done.store(true, .release);
    }

    pub fn runPublic(self: *Server) void {
        self.run();
    }

    /// Serves `app` on a fresh port until `stop`.
    pub fn start(app: *cwist.App, tls: bool) !*Server {
        return startHow(app, tls, .listen, 0);
    }

    /// `start` through another listen entry point. `port` 0 picks one.
    pub fn startHow(app: *cwist.App, tls: bool, how: How, port: u16) !*Server {
        cwist.c.g_cwist_drain_timeout_sec = 0;
        quietStdout();
        const self = try testing.allocator.create(Server);
        self.* = .{ .thread = undefined, .app = app, .port = if (port != 0) port else try pickPort(), .how = how };
        if (how == .multiport) self.extra_port = try pickPort();
        self.thread = try std.Thread.spawn(.{}, run, .{self});
        var tries: u32 = 0;
        while (tries < 400) : (tries += 1) {
            // listen returned: the server failed to start (port taken).
            if (self.done.load(.acquire)) break;
            if (tls) {
                var buf: [64]u8 = undefined;
                const got = curl(&buf, self.port, "/__probe") catch null;
                if (got != null) return self;
            } else if (connect(self.port)) |fd| {
                _ = sys.close(fd);
                return self;
            }
            sleepMs(25);
        }
        self.stop();
        return error.ServerDidNotStart;
    }

    pub fn stop(self: *Server) void {
        cwist.shutdown();
        self.thread.join();
        // listen resets the shutdown flag when it returns; when it had
        // already returned, the request above is still pending and would
        // stop the next test's server at once.
        cwist.c.cwist_shutdown_reset();
        testing.allocator.destroy(self);
    }
};

pub fn connect(port: u16) ?c_int {
    const fd = sys.socket(sys.AF_INET, sys.SOCK_STREAM, 0);
    if (fd < 0) return null;
    var addr: sys.struct_sockaddr_in = std.mem.zeroes(sys.struct_sockaddr_in);
    addr.sin_family = sys.AF_INET;
    addr.sin_port = std.mem.nativeToBig(u16, port);
    addr.sin_addr.s_addr = std.mem.nativeToBig(u32, 0x7f000001);
    if (sys.connect(fd, @ptrCast(&addr), @sizeOf(sys.struct_sockaddr_in)) != 0) {
        _ = sys.close(fd);
        return null;
    }
    var tv: sys.struct_timeval = .{ .tv_sec = 5, .tv_usec = 0 };
    _ = sys.setsockopt(fd, sys.SOL_SOCKET, sys.SO_RCVTIMEO, &tv, @sizeOf(sys.struct_timeval));
    return fd;
}

/// True when a socket call failed only because a signal arrived. CWIST's
/// runtime signals its threads, so a blocking call in the test's client
/// can be interrupted.
pub fn interrupted(n: isize) bool {
    return n < 0 and std.c._errno().* == @backingInt(std.c.E.INTR);
}

pub fn sendAll(fd: c_int, bytes: []const u8) !void {
    var off: usize = 0;
    while (off < bytes.len) {
        const n = sys.send(fd, bytes.ptr + off, bytes.len - off, 0);
        if (interrupted(n)) continue;
        if (n <= 0) return error.Send;
        off += @intCast(n);
    }
}

pub fn recvExact(fd: c_int, out: []u8) !void {
    var off: usize = 0;
    while (off < out.len) {
        const n = sys.recv(fd, out.ptr + off, out.len - off, 0);
        if (interrupted(n)) continue;
        if (n <= 0) return error.Recv;
        off += @intCast(n);
    }
}

/// Sends one request with `Connection: close` and reads the whole answer.
pub fn request(buf: []u8, port: u16, raw: []const u8) ![]const u8 {
    const fd = connect(port) orelse return error.Connect;
    defer _ = sys.close(fd);
    try sendAll(fd, raw);
    var len: usize = 0;
    while (len < buf.len) {
        const n = sys.recv(fd, buf.ptr + len, buf.len - len, 0);
        if (interrupted(n)) continue;
        if (n <= 0) break;
        len += @intCast(n);
    }
    return buf[0..len];
}

pub fn get(buf: []u8, port: u16, comptime path: []const u8, comptime extra: []const u8) ![]const u8 {
    return request(buf, port, "GET " ++ path ++ " HTTP/1.1\r\nHost: x\r\n" ++ extra ++ "Connection: close\r\n\r\n");
}

pub fn indexOfIgnoreCase(haystack: []const u8, needle: []const u8) ?usize {
    if (needle.len > haystack.len) return null;
    var i: usize = 0;
    while (i + needle.len <= haystack.len) : (i += 1) {
        if (std.ascii.eqlIgnoreCase(haystack[i .. i + needle.len], needle)) return i;
    }
    return null;
}

pub fn bodyOf(response: []const u8) []const u8 {
    const split = std.mem.indexOf(u8, response, "\r\n\r\n") orelse return "";
    return response[split + 4 ..];
}

pub fn curl(buf: []u8, port: u16, path: []const u8) !?[]const u8 {
    var cmd: [256]u8 = undefined;
    const line = try std.mem.printSentinel(&cmd, "curl -sk --http1.1 --max-time 5 -o - -w '' https://127.0.0.1:{d}{s}", .{ port, path }, 0);
    const f = sys.popen(line.ptr, "r") orelse return error.Popen;
    const n = sys.fread(buf.ptr, 1, buf.len, f);
    if (sys.pclose(f) != 0) return null;
    return buf[0..n];
}

fn hello(_: void, req: cwist.Request, res: cwist.Response) void {
    var b: [64]u8 = undefined;
    res.setBody(std.fmt.bufPrint(&b, "hello {s}", .{req.param("name") orelse "?"}) catch "?") catch {};
}

fn failing(_: void, _: cwist.Request, _: cwist.Response) !void {
    return error.Nope;
}

fn notFound(_: void, req: cwist.Request, res: cwist.Response, status: u16) void {
    res.setStatus(status);
    var b: [64]u8 = undefined;
    res.setBody(std.fmt.bufPrint(&b, "missing {s}", .{req.path()}) catch "?") catch {};
}

fn global(_: void, _: cwist.Request, res: cwist.Response, status: u16) void {
    res.setStatus(status);
    var b: [32]u8 = undefined;
    res.setBody(std.fmt.bufPrint(&b, "global {d}", .{status}) catch "?") catch {};
}

test "HTTP routes, error handlers and static files over a socket" {
    var dir_buf: [96]u8 = undefined;
    const dir = try scratchDir(&dir_buf, "static");
    defer removeDir(dir);
    var cmd: [256]u8 = undefined;
    _ = sys.system((try std.mem.printSentinel(&cmd, "printf 'static a' > {s}/a.txt", .{dir}, 0)).ptr);

    var app = try cwist.App.init();
    defer app.deinit();
    try app.get("/hello/:name", {}, hello);
    try app.routeWith(.get, "/fail", .{}, {}, failing, null);
    try app.onStatus(404, {}, notFound, null);
    try app.onError({}, global, null);
    try app.staticDir("/files", dir, "public, max-age=60");
    const srv = try Server.start(&app, false);
    defer srv.stop();

    var buf: [4096]u8 = undefined;
    try testing.expectEqualStrings("hello zig", bodyOf(try get(&buf, srv.port, "/hello/zig", "")));
    try testing.expect(std.mem.startsWith(u8, try get(&buf, srv.port, "/fail", ""), "HTTP/1.1 500"));
    try testing.expectEqualStrings("missing /nope", bodyOf(try get(&buf, srv.port, "/nope", "")));
    const del = try request(&buf, srv.port, "DELETE /hello/x HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    try testing.expect(std.mem.startsWith(u8, del, "HTTP/1.1 405"));
    try testing.expectEqualStrings("global 405", bodyOf(del));

    const st = try get(&buf, srv.port, "/files/a.txt", "");
    try testing.expectEqualStrings("static a", bodyOf(st));
    try testing.expect(indexOfIgnoreCase(st, "cache-control: public, max-age=60") != null);
    const etag_at = indexOfIgnoreCase(st, "\r\netag: ") orelse return error.NoEtag;
    const etag_start = etag_at + 8;
    const etag_end = std.mem.indexOfPos(u8, st, etag_start, "\r\n").?;
    var etag_buf: [128]u8 = undefined;
    const etag = etag_buf[0 .. etag_end - etag_start];
    @memcpy(etag, st[etag_start..etag_end]);
    var req_buf: [256]u8 = undefined;
    const cond = try std.fmt.bufPrint(&req_buf, "GET /files/a.txt HTTP/1.1\r\nHost: x\r\nIf-None-Match: {s}\r\nConnection: close\r\n\r\n", .{etag});
    try testing.expect(std.mem.startsWith(u8, try request(&buf, srv.port, cond), "HTTP/1.1 304"));
}

const Prefix = struct {
    text: []const u8,
    freed: bool = false,
    fn deinit(self: *Prefix) void {
        self.freed = true;
    }
};

fn echo(prefix: *Prefix, ws: *cwist.WebSocket) void {
    // The upgrade request is readable inside the handler.
    const req = ws.request() orelse return;
    if (!std.mem.eql(u8, req.path(), "/ws")) return;
    while (ws.recv()) |msg| {
        defer msg.deinit();
        switch (msg.kind()) {
            .text => {
                var b: [128]u8 = undefined;
                ws.sendText(std.fmt.bufPrint(&b, "{s}{s}", .{ prefix.text, msg.data() }) catch "?") catch return;
            },
            .binary => ws.sendBinary(msg.data()) catch return,
        }
    }
}

fn nothing(_: void, _: *cwist.WebSocket) void {}

pub fn masked(out: []u8, head0: u8, payload: []const u8) []const u8 {
    const mask = [4]u8{ 0x37, 0xfa, 0x21, 0x3d };
    out[0] = head0;
    out[1] = 0x80 | @as(u8, @intCast(payload.len));
    @memcpy(out[2..6], &mask);
    for (payload, 0..) |b, i| out[6 + i] = b ^ mask[i % 4];
    return out[0 .. 6 + payload.len];
}

pub fn readFrame(fd: c_int, out: []u8) !struct { u8, []const u8 } {
    var h: [2]u8 = undefined;
    try recvExact(fd, &h);
    const len = h[1] & 0x7f;
    try recvExact(fd, out[0..len]);
    return .{ h[0], out[0..len] };
}

pub const upgrade = "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n";

test "WebSocket echo with an owned context and the Origin policy" {
    var prefix: Prefix = .{ .text = "zig:" };
    {
        var app = try cwist.App.init();
        defer app.deinit();
        try app.websocket("/ws", &prefix, echo, Prefix.deinit);
        try app.wsDeflate("/ws", false);
        try app.websocket("/ws-origin", {}, nothing, null);
        try app.wsAllowOrigins("/ws-origin", &.{"https://good.example"});
        try testing.expectError(error.Config, app.wsDeflate("/not-ws", true));
        const srv = try Server.start(&app, false);
        defer srv.stop();

        const fd = connect(srv.port) orelse return error.Connect;
        defer _ = sys.close(fd);
        try sendAll(fd, "GET /ws HTTP/1.1\r\nHost: x\r\n" ++ upgrade ++ "\r\n");
        var head: [512]u8 = undefined;
        var n: usize = 0;
        while (n < 4 or !std.mem.eql(u8, head[n - 4 .. n], "\r\n\r\n")) : (n += 1) try recvExact(fd, head[n .. n + 1]);
        try testing.expect(std.mem.startsWith(u8, head[0..n], "HTTP/1.1 101"));
        try testing.expect(std.mem.indexOf(u8, head[0..n], "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != null);

        var fb: [64]u8 = undefined;
        var rb: [128]u8 = undefined;
        try sendAll(fd, masked(&fb, 0x81, "hello"));
        const t = try readFrame(fd, &rb);
        try testing.expectEqual(@as(u8, 0x81), t[0]);
        try testing.expectEqualStrings("zig:hello", t[1]);
        try sendAll(fd, masked(&fb, 0x82, &.{ 1, 2, 3 }));
        const b = try readFrame(fd, &rb);
        try testing.expectEqual(@as(u8, 0x82), b[0]);
        try testing.expectEqualSlices(u8, &.{ 1, 2, 3 }, b[1]);
        try sendAll(fd, masked(&fb, 0x88, &.{ 0x03, 0xE8 }));
        try testing.expectEqual(@as(u8, 0x88), (try readFrame(fd, &rb))[0]);

        var buf: [1024]u8 = undefined;
        const denied = try get(&buf, srv.port, "/ws-origin", upgrade ++ "Origin: https://evil.example\r\n");
        try testing.expect(std.mem.startsWith(u8, denied, "HTTP/1.1 403"));
        try testing.expect(!prefix.freed);
    }
    try testing.expect(prefix.freed);
}

fn secure(_: void, req: cwist.Request, res: cwist.Response) void {
    if (std.mem.eql(u8, req.path(), "/__probe")) {
        res.setBody("up") catch {};
    } else {
        res.setBody("over tls") catch {};
    }
}

test "HTTPS round trip" {
    var app = try cwist.App.init();
    defer app.deinit();
    try testing.expectError(error.Config, app.useHttps("/nonexistent/cert.pem", "/nonexistent/key.pem"));
    try app.useHttps("../../example/othello-web/server.crt", "../../example/othello-web/server.key");
    try app.get("/__probe", {}, secure);
    try app.get("/secure", {}, secure);
    const srv = try Server.start(&app, true);
    defer srv.stop();
    var buf: [256]u8 = undefined;
    const got = (try curl(&buf, srv.port, "/secure")) orelse return error.CurlFailed;
    try testing.expectEqualStrings("over tls", got);

    // A bad certificate leaves the old one serving; a good one swaps in.
    try testing.expectError(error.Config, app.reloadTls("/nonexistent/cert.pem", "/nonexistent/key.pem"));
    try app.reloadTls("../../example/othello-web/server.crt", "../../example/othello-web/server.key");
    const again = (try curl(&buf, srv.port, "/secure")) orelse return error.CurlFailed;
    try testing.expectEqualStrings("over tls", again);
}
