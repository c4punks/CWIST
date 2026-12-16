//! Socket tests for the client and RPC wrappers (work package 4): the
//! HTTP client, the HTTP/3 client, the gRPC client and channel against
//! servers in this process, and the reverse proxy.

const std = @import("std");
const cwist = @import("cwist");
const sys = @import("sys");
const t = @import("socket_test.zig");
const testing = std.testing;
const grpc = cwist.grpc;

fn has(haystack: []const u8, needle: []const u8) bool {
    return std.mem.indexOf(u8, haystack, needle) != null;
}

fn echo(_: void, req: cwist.Request, res: cwist.Response) !void {
    var buf: [256]u8 = undefined;
    const tag = req.header("X-Tag") orelse "none";
    try res.setBody(try std.fmt.bufPrint(&buf, "{s} {s} [{s}] tag={s}", .{ @tagName(req.method()), req.path(), req.body(), tag }));
}

fn missing(_: void, _: cwist.Request, res: cwist.Response) !void {
    res.setStatus(404);
    try res.setBody("nope");
}

fn url(buf: []u8, port: u16, comptime path: []const u8) ![:0]const u8 {
    return std.mem.printSentinel(buf, "http://127.0.0.1:{d}" ++ path, .{port}, 0);
}

test "the HTTP client against a local server" {
    var app = try cwist.App.init();
    defer app.deinit();
    try app.get("/echo", {}, echo);
    try app.post("/echo", {}, echo);
    try app.get("/missing", {}, missing);
    const srv = try t.Server.start(&app, false);
    defer srv.stop();

    const client = try cwist.HttpClient.init();
    defer client.deinit();
    client.setTimeoutMs(5000);
    var url_buf: [96]u8 = undefined;
    {
        var res = try client.get(try url(&url_buf, srv.port, "/echo"));
        defer res.deinit();
        try testing.expectEqual(@as(u16, 200), res.response().status());
        try testing.expectEqualStrings("get /echo [] tag=none", res.response().body());
    }
    {
        var headers: cwist.HeaderList = .{};
        defer headers.deinit();
        try headers.add("X-Tag", "zig");
        var res = try client.request(try url(&url_buf, srv.port, "/echo"), .post, &headers, "payload");
        defer res.deinit();
        try testing.expectEqualStrings("post /echo [payload] tag=zig", res.response().body());
    }
    {
        // An HTTP error status is a response, not a failure.
        var res = try client.get(try url(&url_buf, srv.port, "/missing"));
        defer res.deinit();
        try testing.expectEqual(@as(u16, 404), res.response().status());
        try testing.expectEqualStrings("nope", res.response().body());
    }
    {
        // Nothing listens there: the transfer fails.
        const dead = try t.pickPort();
        client.setTimeoutMs(1000);
        try testing.expectError(error.Rejected, client.get(try url(&url_buf, dead, "/")));
    }
    {
        // file URLs work only below the configured root.
        var dir_buf: [128]u8 = undefined;
        const dir = try t.scratchDir(&dir_buf, "client");
        defer t.removeDir(dir);
        var path_buf: [192]u8 = undefined;
        const path = try std.mem.printSentinel(&path_buf, "{s}/note.txt", .{dir}, 0);
        const file = sys.fopen(path, "w") orelse return error.Fopen;
        _ = sys.fputs("from disk", file);
        _ = sys.fclose(file);
        defer _ = sys.unlink(path);
        var abs_buf: [512]u8 = undefined;
        const abs = sys.realpath(path, &abs_buf) orelse return error.Realpath;
        var file_url_buf: [600]u8 = undefined;
        const file_url = try std.mem.printSentinel(&file_url_buf, "file://{s}", .{std.mem.span(@as([*:0]const u8, @ptrCast(abs)))}, 0);
        try testing.expectError(error.Rejected, client.get(file_url));
        try client.setFileRoot(dir);
        var res = try client.get(file_url);
        defer res.deinit();
        try testing.expectEqualStrings("from disk", res.response().body());
        try client.setFileRoot(null);
        try testing.expectError(error.Rejected, client.get(file_url));
    }
}

test "the HTTP/3 client against a local QUIC listener" {
    var app = try cwist.App.init();
    defer app.deinit();
    try app.useHttps("../../example/othello-web/server.crt", "../../example/othello-web/server.key");
    try app.useHttps3(true);
    try app.get("/echo", {}, echo);
    try app.post("/echo", {}, echo);
    const srv = try t.Server.start(&app, true);
    defer srv.stop();

    const client = try cwist.Http3Client.init();
    defer client.deinit();
    try client.setServer("127.0.0.1", srv.port);
    client.setTimeoutMs(5000);
    client.setConnTimeoutMs(5000);
    {
        // The certificate is self-signed: verification refuses it.
        try testing.expectError(error.Rejected, client.request("/echo", .get, null, ""));
    }
    client.setInsecure(true);
    client.setMaxRetries(1);
    client.setRetryDelayMs(50);
    {
        var res = try client.request("/echo", .get, null, "");
        defer res.deinit();
        try testing.expectEqual(@as(u16, 200), res.response().status());
        try testing.expectEqualStrings("get /echo [] tag=none", res.response().body());
    }
    {
        var headers: cwist.HeaderList = .{};
        defer headers.deinit();
        try headers.add("x-tag", "h3");
        var res = try client.request("/echo", .post, &headers, "over quic");
        defer res.deinit();
        try testing.expectEqualStrings("post /echo [over quic] tag=h3", res.response().body());
    }
    // A connection is active: datagram support can no longer change.
    try testing.expectError(error.Config, client.enableDatagrams(true));
    try testing.expectError(error.Config, client.enableDatagramChannel(true));
    try testing.expectError(error.Config, client.enableDatagramChannelPlain(true));
    try testing.expectError(error.InteriorNul, client.request("/e\x00", .get, null, ""));
}

const Rpc = struct {
    fn echo(_: void, req: cwist.Request, res: cwist.Response, message: grpc.Message) !void {
        if (grpc.metadata(req, "grpc-previous-rpc-attempts")) |n| {
            return grpc.setResponse(res, .ok, null, n);
        }
        try grpc.setResponse(res, .ok, null, message.data);
    }

    fn fail(_: void, _: cwist.Request, res: cwist.Response, _: grpc.Message) !void {
        try grpc.setError(res, .not_found, "no such thing");
    }

    fn lots(_: void, s: grpc.Stream) !void {
        const first = (try s.recv()) orelse return error.NoRequest;
        const n = first.data[0];
        var i: u8 = 0;
        while (i < n) : (i += 1) try s.send(&.{i});
        s.close(.ok, null);
    }

    fn block(_: void, s: grpc.Stream) !void {
        // Waits for the deadline: recv fails once the call is over.
        _ = (try s.recv()) orelse {};
        while (!s.cancelled()) t.sleepMs(10);
        s.close(s.status(), null);
    }
};

test "gRPC client and channel against a local h2c server" {
    var app = try cwist.App.init();
    defer app.deinit();
    try app.useHttp2(true);
    try grpc.unary(&app, "zig.Rpc", "Echo", {}, Rpc.echo);
    try grpc.unary(&app, "zig.Rpc", "Fail", {}, Rpc.fail);
    try grpc.stream(&app, "zig.Rpc", "Lots", {}, Rpc.lots);
    try grpc.stream(&app, "zig.Rpc", "Block", {}, Rpc.block);
    const srv = try t.Server.start(&app, false);
    defer srv.stop();

    {
        const client = try grpc.Client.connect("127.0.0.1", srv.port, .{ .connect_timeout_ms = 3000 });
        defer client.close();
        try testing.expect(!client.dead());
        {
            const call = try client.call("/zig.Rpc/Echo", "ping", 0);
            defer call.deinit();
            // One call at a time on a connection.
            try testing.expectError(error.Rejected, client.call("/zig.Rpc/Echo", "again", 0));
            try testing.expect(try call.awaitHeaders());
            try testing.expect(call.committed());
            try testing.expect(!call.refused());
            const msg = (try call.recv()) orelse return error.NoMessage;
            try testing.expectEqualStrings("ping", msg.data);
            try testing.expect((try call.recv()) == null);
            const end = call.finish();
            try testing.expectEqual(grpc.Status.ok, end.status);
            try testing.expectEqual(grpc.Status.ok, call.status());
            try testing.expect(call.retryPushbackMs() == null);
        }
        {
            const call = try client.callAttempt("/zig.Rpc/Echo", "", 0, 2);
            defer call.deinit();
            const msg = (try call.recv()) orelse return error.NoMessage;
            try testing.expectEqualStrings("2", msg.data);
            _ = call.finish();
        }
        {
            const call = try client.call("/zig.Rpc/Lots", &.{5}, 0);
            defer call.deinit();
            var n: u8 = 0;
            while (try call.recv()) |msg| : (n += 1) try testing.expectEqual(n, msg.data[0]);
            try testing.expectEqual(@as(u8, 5), n);
            try testing.expectEqual(grpc.Status.ok, call.finish().status);
        }
        {
            const call = try client.call("/zig.Rpc/Fail", "", 0);
            defer call.deinit();
            const end = call.finish();
            try testing.expectEqual(grpc.Status.not_found, end.status);
            try testing.expectEqualStrings("no such thing", end.message.?);
        }
        {
            const call = try client.call("/zig.Rpc/Block", "", 150);
            defer call.deinit();
            try testing.expectEqual(grpc.Status.deadline_exceeded, call.finish().status);
        }
        {
            const call = try client.call("/zig.Rpc/Lots", &.{200}, 0);
            defer call.deinit();
            _ = try call.recv();
            call.cancel();
            call.cancel();
        }
        try testing.expectError(error.InteriorNul, client.call("/zig.Rpc/E\x00", "", 0));
    }
    // Nothing listens on the port: connect fails.
    try testing.expectError(error.Rejected, grpc.Client.connect("127.0.0.1", try t.pickPort(), .{ .connect_timeout_ms = 500 }));

    {
        var target_buf: [64]u8 = undefined;
        const target = try std.mem.printSentinel(&target_buf, "ipv4:127.0.0.1:{d}", .{srv.port}, 0);
        const channel = try grpc.Channel.connect(target, .{
            .lb_policy = .round_robin,
            .retry_policy = .{
                .max_attempts = 3,
                .initial_backoff_ms = 10,
                .max_backoff_ms = 50,
                .backoff_multiplier = 2,
                .retryable = grpc.Status.unavailable.bit(),
            },
            .retry_throttle = .{ .max_tokens = 10, .token_ratio = 0.5 },
            .wait_for_ready = true,
        });
        defer channel.close();
        try testing.expect(channel.state() != .shutdown);
        {
            const result = try channel.unary("/zig.Rpc/Echo", "through channel", 3000);
            defer result.deinit();
            try testing.expectEqual(grpc.Status.ok, result.status);
            try testing.expectEqualStrings("through channel", result.response.?.bytes());
            try testing.expect(result.message == null);
        }
        try testing.expectEqual(grpc.ChannelState.ready, channel.state());
        {
            const result = try channel.unary("/zig.Rpc/Fail", "", 3000);
            defer result.deinit();
            try testing.expectEqual(grpc.Status.not_found, result.status);
            try testing.expectEqualStrings("no such thing", result.message.?.bytes());
        }
        {
            const call = try channel.call("/zig.Rpc/Lots", &.{3}, 3000);
            defer call.deinit();
            var n: u8 = 0;
            while (try call.recv()) |msg| : (n += 1) try testing.expectEqual(n, msg.data[0]);
            try testing.expectEqual(@as(u8, 3), n);
            try testing.expectEqual(grpc.Status.ok, call.finish().status);
            try testing.expectEqual(@as(u32, 1), call.attempts());
        }
        {
            const call = try channel.call("/zig.Rpc/Lots", &.{200}, 3000);
            defer call.deinit();
            call.cancel();
        }
        try channel.applyServiceConfigJson("{\"loadBalancingConfig\":[{\"pick_first\":{}}]}");
        try testing.expectError(error.Config, channel.applyServiceConfigJson("{\"methodConfig\":[{\"name\":[{\"service\":\"zig.Rpc\"}],\"retryPolicy\":{\"maxAttempts\":1}}]}"));
        try testing.expectError(error.InteriorNul, channel.applyServiceConfigJson("{}\x00"));
    }
    try testing.expectError(error.Rejected, grpc.Channel.connect("unix:/run/zig.sock", .{}));
    try testing.expectError(error.InteriorNul, grpc.Channel.connect("ipv4:1.2.3.4\x00", .{}));
}

fn runProxy(result: *cwist.Error!void) void {
    result.* = cwist.proxy.listen();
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

fn proxied(_: void, req: cwist.Request, res: cwist.Response) !void {
    var buf: [128]u8 = undefined;
    try res.setBody(try std.fmt.bufPrint(&buf, "upstream saw {s}", .{req.path()}));
}

test "the reverse proxy forwards HTTP and raw TCP" {
    // The upstream is a CWIST server in a child process: shutdown is
    // process-wide, and the proxy's shutdown must not be the upstream's.
    t.quietStdout();
    cwist.c.g_cwist_drain_timeout_sec = 0;
    const upstream_port = try t.pickPort();
    const http_port = try t.pickPort();
    const tcp_port = try t.pickPort();

    const child = sys.fork();
    if (child < 0) return error.Fork;
    if (child == 0) {
        var app = cwist.App.init() catch sys._exit(2);
        app.get("/v1/users", {}, proxied) catch sys._exit(2);
        app.get("/raw", {}, proxied) catch sys._exit(2);
        app.listen(upstream_port) catch sys._exit(3);
        sys._exit(0);
    }
    defer {
        _ = sys.kill(child, sys.SIGTERM);
        var status: c_int = 0;
        _ = sys.waitpid(child, &status, 0);
    }
    try waitListening(upstream_port);

    cwist.proxy.reset();
    defer cwist.proxy.reset();
    try cwist.proxy.configure(.{ .timeout_ms = 5000, .connect_timeout_ms = 2000 });
    var origin_buf: [64]u8 = undefined;
    var target_buf: [64]u8 = undefined;
    const origin = try std.mem.printSentinel(&origin_buf, "http://127.0.0.1:{d}", .{http_port}, 0);
    const target = try std.mem.printSentinel(&target_buf, "http://127.0.0.1:{d}", .{upstream_port}, 0);
    try cwist.proxy.route(origin, "/api", target, "/v1");
    try cwist.proxy.tcpForward(tcp_port, "127.0.0.1", upstream_port);

    _ = sys.setenv("CWIST_WORKERS", "1", 1);
    defer _ = sys.unsetenv("CWIST_WORKERS");
    var result: cwist.Error!void = {};
    const thread = try std.Thread.spawn(.{}, runProxy, .{&result});
    var stopped = false;
    defer if (!stopped) {
        cwist.shutdown();
        thread.join();
        cwist.c.cwist_shutdown_reset();
    };
    try waitListening(http_port);
    try waitListening(tcp_port);

    var buf: [1024]u8 = undefined;
    var host_buf: [64]u8 = undefined;
    var req_buf: [256]u8 = undefined;
    const host = try std.fmt.bufPrint(&host_buf, "127.0.0.1:{d}", .{http_port});
    {
        const req = try std.fmt.bufPrint(&req_buf, "GET /api/users HTTP/1.1\r\nHost: {s}\r\nConnection: close\r\n\r\n", .{host});
        const out = try t.request(&buf, http_port, req);
        try testing.expect(std.mem.startsWith(u8, out, "HTTP/1.1 200"));
        try testing.expectEqualStrings("upstream saw /v1/users", t.bodyOf(out));
    }
    {
        // The origin matches, the route does not.
        const req = try std.fmt.bufPrint(&req_buf, "GET /other HTTP/1.1\r\nHost: {s}\r\nConnection: close\r\n\r\n", .{host});
        try testing.expect(std.mem.startsWith(u8, try t.request(&buf, http_port, req), "HTTP/1.1 404"));
    }
    {
        // Another Host is not this origin.
        const out = try t.request(&buf, http_port, "GET /api/users HTTP/1.1\r\nHost: elsewhere.example\r\nConnection: close\r\n\r\n");
        try testing.expect(std.mem.startsWith(u8, out, "HTTP/1.1 421"));
    }
    {
        // The raw TCP rule relays bytes without reading them as HTTP.
        const out = try t.request(&buf, tcp_port, "GET /raw HTTP/1.1\r\nHost: any\r\nConnection: close\r\n\r\n");
        try testing.expectEqualStrings("upstream saw /raw", t.bodyOf(out));
    }
    // Rules cannot change while the proxy serves.
    try testing.expectError(error.Config, cwist.proxy.portForward(try t.pickPort(), upstream_port));

    cwist.shutdown();
    thread.join();
    cwist.c.cwist_shutdown_reset();
    stopped = true;
    try result;
}
