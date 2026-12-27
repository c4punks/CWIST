//! In-memory tests for the client and RPC wrappers (work package 4):
//! protobuf and gRPC framing, gRPC methods through in-memory dispatch,
//! and the configuration surface of the clients and the proxy. The tests
//! that need sockets are in client_socket_test.zig.

const std = @import("std");
const cwist = @import("cwist.zig");
const util = @import("util_test.zig");

const testing = std.testing;
const grpc = cwist.grpc;
const pb = grpc.pb;
const has = util.has;

test "client and RPC wrappers compile" {
    util.refAll(.{
        cwist.client, cwist.HttpClient, cwist.Http3Client, cwist.proxy, cwist.tls,
        grpc,         grpc.Decoder,     grpc.Stream,       grpc.Client, grpc.Call,
        grpc.Channel, grpc.ChannelCall, grpc.UnaryResult,  pb,          pb.Writer,
        pb.Reader,
    });
}

test "protobuf writer and reader round trip" {
    var w = pb.Writer.init();
    defer w.deinit();
    try testing.expectEqualStrings("", w.bytes());
    try w.reserve(64);
    try w.uint64Field(1, 300);
    try w.int64Field(2, -2);
    try w.boolField(3, true);
    try w.stringField(4, "zig");
    try w.bytesField(5, "a\x00b");
    try w.doubleField(6, 1.5);
    try w.floatField(7, 2.5);
    try w.fixed32Field(8, 0xdeadbeef);
    try w.fixed64Field(9, 0x0102030405060708);
    try w.key(10, .varint);
    try w.varint(pb.zigzagEncode(-7));
    try w.key(11, .fixed32);
    try w.raw32(11);
    try w.key(12, .fixed64);
    try w.raw64(12);
    try testing.expectError(error.NoMemory, w.uint64Field(0, 1));
    try testing.expectError(error.InteriorNul, w.stringField(4, "a\x00b"));

    var r = pb.Reader.init(w.bytes());
    var seen: u32 = 0;
    while (try r.next()) |field| {
        seen += 1;
        try testing.expectEqual(seen, field.number);
        switch (field.number) {
            1 => try testing.expectEqual(@as(u64, 300), field.varint),
            2 => try testing.expectEqual(@as(i64, -2), @as(i64, @bitCast(field.varint))),
            3 => try testing.expectEqual(@as(u64, 1), field.varint),
            4 => {
                try testing.expectEqual(pb.WireType.len, field.wire_type);
                try testing.expectEqualStrings("zig", field.bytes);
            },
            5 => try testing.expectEqualStrings("a\x00b", field.bytes),
            6 => try testing.expectEqual(@as(f64, 1.5), @as(f64, @bitCast(std.mem.readInt(u64, field.bytes[0..8], .little)))),
            7 => try testing.expectEqual(@as(f32, 2.5), @as(f32, @bitCast(std.mem.readInt(u32, field.bytes[0..4], .little)))),
            8 => try testing.expectEqual(@as(u32, 0xdeadbeef), std.mem.readInt(u32, field.bytes[0..4], .little)),
            9 => try testing.expectEqual(pb.WireType.fixed64, field.wire_type),
            10 => try testing.expectEqual(@as(i64, -7), pb.zigzagDecode(field.varint)),
            11 => try testing.expectEqual(pb.WireType.fixed32, field.wire_type),
            12 => try r.skip(field),
            else => return error.UnexpectedField,
        }
    }
    try testing.expectEqual(@as(u32, 12), seen);

    // A truncated length-delimited field is refused.
    var bad = pb.Reader.init("\x22\x05ab");
    try testing.expectError(error.Rejected, bad.next());
    var varint = pb.Reader.init("\xac\x02");
    try testing.expectEqual(@as(u64, 300), try varint.readVarint());
    try testing.expectError(error.Rejected, varint.readVarint());
}

const Collected = struct {
    count: usize = 0,
    last: [16]u8 = undefined,
    last_len: usize = 0,
    stop_at: usize = 0,

    fn onMessage(self: *Collected, message: grpc.Message) bool {
        self.count += 1;
        self.last_len = @min(message.data.len, self.last.len);
        @memcpy(self.last[0..self.last_len], message.data[0..self.last_len]);
        return self.count != self.stop_at;
    }
};

test "gRPC framing: encode, decode and the incremental decoder" {
    const one: cwist.CwistBytes = try grpc.encodeMessage("hello", false);
    defer one.deinit();
    try testing.expectEqual(@as(usize, 10), one.len);
    const two: cwist.CwistBytes = try grpc.encodeMessage("", false);
    defer two.deinit();

    const msg = grpc.decodeMessage(one.ptr[0..one.len]) orelse return error.NotDecoded;
    try testing.expectEqualStrings("hello", msg.data);
    try testing.expect(!msg.compressed);
    try testing.expect(grpc.decodeMessage(one.ptr[0..7]) == null);

    var both: [15]u8 = undefined;
    @memcpy(both[0..10], one.ptr[0..10]);
    @memcpy(both[10..15], two.ptr[0..5]);
    var offset: usize = 0;
    try testing.expectEqualStrings("hello", grpc.decodeNext(&both, &offset).?.data);
    try testing.expectEqual(@as(usize, 10), offset);
    try testing.expectEqualStrings("", grpc.decodeNext(&both, &offset).?.data);
    try testing.expect(grpc.decodeNext(&both, &offset) == null);

    var decoder: grpc.Decoder = undefined;
    decoder.init(64);
    defer decoder.deinit();
    var got: Collected = .{};
    // Bytes arrive in pieces that cut the header and the payload.
    try decoder.feed(both[0..3], &got, Collected.onMessage);
    try testing.expectEqual(@as(usize, 0), got.count);
    try decoder.feed(both[3..8], &got, Collected.onMessage);
    try decoder.feed(both[8..15], &got, Collected.onMessage);
    try testing.expectEqual(@as(usize, 2), got.count);

    // The callback can stop the decoder, and an oversized message fails.
    var stopper: Collected = .{ .stop_at = 1 };
    var second: grpc.Decoder = undefined;
    second.init(64);
    defer second.deinit();
    try testing.expectError(error.Rejected, second.feed(&both, &stopper, Collected.onMessage));
    var tiny: grpc.Decoder = undefined;
    tiny.init(2);
    defer tiny.deinit();
    try testing.expectError(error.Rejected, tiny.feed(&both, &got, Collected.onMessage));

    try testing.expectEqual(@as(?u64, 100), grpc.parseTimeout("100m"));
    try testing.expectEqual(@as(?u64, 2000), grpc.parseTimeout("2S"));
    try testing.expect(grpc.parseTimeout("soon") == null);
    try testing.expect(grpc.parseTimeout("1S\x00x") == null);
    try testing.expectEqual(@as(u32, 1 << 14), grpc.Status.unavailable.bit());
    try testing.expectEqual(@as(u32, 0), @as(grpc.Status, @fromBackingInt(-1)).bit());
    try testing.expectEqual(@as(u32, 0), @as(grpc.Status, @fromBackingInt(32)).bit());
    const unary_empty: grpc.UnaryResult = .{ .status = .ok, .response = null, .message = null };
    try testing.expect(unary_empty.response == null);
}

const Service = struct {
    calls: u32 = 0,
    released: u32 = 0,

    fn echo(self: *Service, req: cwist.Request, res: cwist.Response, message: grpc.Message) !void {
        self.calls += 1;
        if (grpc.metadata(req, "x-fail")) |_| return error.AskedToFail;
        if (grpc.metadata(req, "x-deny")) |_| return grpc.setError(res, .permission_denied, "no");
        try grpc.setResponse(res, .ok, null, message.data);
    }

    fn count(_: *Service, s: grpc.Stream) !void {
        var n: u8 = 0;
        while (try s.recv()) |m| {
            n += @intCast(m.data.len);
            try s.send(&.{n});
        }
        if (s.cancelled()) return error.Cancelled;
        try testing.expect(s.deadlineRemainingMs() == null);
        try testing.expectEqualStrings("/zig.Test/Count", s.request().path());
        s.setRetryPushback(25);
        s.close(.ok, "done");
    }

    fn failing(_: *Service, _: grpc.Stream) !void {
        return error.StreamBroke;
    }

    fn release(self: *Service) void {
        self.released += 1;
    }
};

fn grpcCall(app: *cwist.App, comptime path: []const u8, comptime extra: []const u8, payload: []const u8) ![]u8 {
    const framed = try grpc.encodeMessage(payload, false);
    defer framed.deinit();
    var buf: [512]u8 = undefined;
    const head = try std.fmt.bufPrint(&buf, "POST {s} HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/grpc\r\nTE: trailers\r\n{s}Content-Length: {d}\r\n\r\n", .{ path, extra, framed.len });
    const request = try std.mem.concat(testing.allocator, u8, &.{ head, framed.ptr[0..framed.len] });
    defer testing.allocator.free(request);
    return app.dispatch(testing.allocator, request);
}

test "gRPC methods through in-memory dispatch" {
    var service: Service = .{};
    var app = try cwist.App.init();
    defer app.deinit();
    try grpc.unary(&app, "zig.Test", "Echo", &service, Service.echo);
    try grpc.stream(&app, "zig.Test", "Count", &service, Service.count);
    try grpc.stream(&app, "zig.Test", "Broken", &service, Service.failing);
    try testing.expectError(error.InteriorNul, grpc.unary(&app, "zig\x00", "Echo", &service, Service.echo));
    try testing.expectError(error.Route, grpc.unary(&app, "", "Echo", &service, Service.echo));

    {
        const out = try grpcCall(&app, "/zig.Test/Echo", "", "ping");
        defer testing.allocator.free(out);
        try testing.expect(has(out, "grpc-status: 0"));
        const body = util.bodyOf(out);
        try testing.expectEqualStrings("ping", grpc.decodeMessage(body).?.data);
    }
    {
        // A handler error becomes INTERNAL with the error name.
        const out = try grpcCall(&app, "/zig.Test/Echo", "x-fail: 1\r\n", "ping");
        defer testing.allocator.free(out);
        try testing.expect(has(out, "grpc-status: 13"));
        try testing.expect(has(out, "AskedToFail"));
    }
    {
        const out = try grpcCall(&app, "/zig.Test/Echo", "x-deny: 1\r\n", "ping");
        defer testing.allocator.free(out);
        try testing.expect(has(out, "grpc-status: 7"));
    }
    {
        const out = try grpcCall(&app, "/zig.Test/Count", "", "abc");
        defer testing.allocator.free(out);
        try testing.expect(has(out, "grpc-status: 0"));
        try testing.expect(has(out, "grpc-message: done"));
        try testing.expect(has(out, "grpc-retry-pushback-ms: 25"));
        try testing.expectEqualStrings("\x03", grpc.decodeMessage(util.bodyOf(out)).?.data);
    }
    {
        const out = try grpcCall(&app, "/zig.Test/Broken", "", "");
        defer testing.allocator.free(out);
        try testing.expect(has(out, "grpc-status: 13"));
        try testing.expect(has(out, "StreamBroke"));
    }
    try testing.expectEqual(@as(u32, 3), service.calls);

    // Unregistering releases the context exactly once; later calls are
    // UNIMPLEMENTED and a second unregister fails.
    try grpc.unregister(&app, "zig.Test", "Echo", *Service, Service.release);
    try testing.expectEqual(@as(u32, 1), service.released);
    try testing.expectError(error.Route, grpc.unregister(&app, "zig.Test", "Echo", *Service, Service.release));
    try testing.expectEqual(@as(u32, 1), service.released);
    try grpc.unregister(&app, "zig.Test", "Broken", *Service, null);
    {
        const out = try grpcCall(&app, "/zig.Test/Echo", "", "ping");
        defer testing.allocator.free(out);
        try testing.expect(has(out, "grpc-status: 12"));
    }

    try testing.expect(grpc.healthWatchers(&app) == null);
    try testing.expectError(error.Config, grpc.healthSetStatus(&app, "zig.Test", true));
    try grpc.health(&app);
    try grpc.healthSetStatus(&app, "zig.Test", true);
    try grpc.healthSetStatus(&app, "", false);
    try testing.expectEqual(@as(?usize, 0), grpc.healthWatchers(&app));
    try grpc.reflection(&app);
    {
        // HealthCheckRequest{service: "zig.Test"} -> SERVING (1).
        var w = pb.Writer.init();
        defer w.deinit();
        try w.stringField(1, "zig.Test");
        const out = try grpcCall(&app, "/grpc.health.v1.Health/Check", "", w.bytes());
        defer testing.allocator.free(out);
        try testing.expect(has(out, "grpc-status: 0"));
        var r = pb.Reader.init(grpc.decodeMessage(util.bodyOf(out)).?.data);
        const field = (try r.next()) orelse return error.NoField;
        try testing.expectEqual(@as(u64, 1), field.varint);
    }
}

test "binary metadata and response helpers" {
    const req = try cwist.OwnedRequest.parse("POST /s/M HTTP/1.1\r\nHost: x\r\ntoken-bin: aGVsbG8=\r\nplain: v\r\n\r\n");
    defer req.deinit();
    var buf: [16]u8 = undefined;
    try testing.expectEqualStrings("hello", (try grpc.metadataBinary(req.request(), "token-bin", &buf)).?);
    try testing.expect((try grpc.metadataBinary(req.request(), "missing-bin", &buf)) == null);
    try testing.expectError(error.BufferTooSmall, grpc.metadataBinary(req.request(), "token-bin", buf[0..2]));
    try testing.expectEqualStrings("v", grpc.metadata(req.request(), "Plain").?);
    try testing.expect(grpc.metadata(req.request(), "pl\x00ain") == null);

    var res = try cwist.OwnedResponse.init();
    defer res.deinit();
    try grpc.setResponse(res.response(), .ok, null, "x");
    try testing.expectEqualStrings("x", grpc.decodeMessage(res.response().body()).?.data);
    try testing.expectError(error.InteriorNul, grpc.setError(res.response(), .internal, "a\x00b"));
}

test "client and proxy configuration" {
    const http_client = try cwist.HttpClient.init();
    defer http_client.deinit();
    http_client.setFollowRedirects(false);
    http_client.setTimeoutMs(500);
    http_client.enableAltSvc(true);
    try http_client.setAltSvcDb(null);
    try http_client.setCaBundle(null);
    try testing.expectError(error.InteriorNul, http_client.setCaBundle("a\x00b"));
    try testing.expectError(error.Config, http_client.setFileRoot("/nonexistent/zig-binding"));
    try http_client.setFileRoot(null);
    // file URLs are refused without a root, and a bad URL fails cleanly.
    try testing.expectError(error.Rejected, http_client.get("file:///etc/hostname"));
    try testing.expectError(error.InteriorNul, http_client.get("http://a\x00b/"));
    try testing.expectError(error.Config, http_client.request("http://127.0.0.1:1/", .unknown, null, ""));

    const h3 = try cwist.Http3Client.init();
    defer h3.deinit();
    try h3.setServer("127.0.0.1", 1);
    try testing.expectError(error.InteriorNul, h3.setServer("a\x00b", 1));
    h3.setInsecure(true);
    h3.setTimeoutMs(200);
    h3.setConnTimeoutMs(200);
    h3.setMaxRetries(0);
    h3.setRetryDelayMs(10);
    h3.enable0Rtt(false);
    try h3.enableDatagrams(true);
    h3.enableDatagramsUnchecked(false);
    const stats = h3.datagramStats();
    try testing.expectEqual(@as(u64, 0), stats.enqueued);
    var dgram: [64]u8 = undefined;
    try testing.expect(h3.recvDatagram(&dgram) == null);
    // No connection yet: a datagram cannot be sent.
    try testing.expectError(error.Rejected, h3.sendDatagram("x"));
    try testing.expectError(error.Config, h3.setCaBundle("/nonexistent/ca.pem"));

    const tls = cwist.tls.stats();
    try testing.expect(tls.handshakes_total >= tls.handshakes_resumed);
    try testing.expect(cwist.tls.idleTimeoutMs() > 0);

    // Proxy rules are validated when they are registered.
    cwist.proxy.reset();
    defer cwist.proxy.reset();
    try cwist.proxy.configure(.{ .timeout_ms = 2000, .workers = 2 });
    try testing.expectError(error.InteriorNul, cwist.proxy.configure(.{ .cert_path = "a\x00b" }));
    try cwist.proxy.route("http://api.example.com:18080", "/api", "http://127.0.0.1:3000", "/v1");
    try testing.expectError(error.Config, cwist.proxy.route("http://api.example.com:18080", "/api", "http://127.0.0.1:3000", "/v1"));
    try testing.expectError(error.Config, cwist.proxy.route("no-scheme", "/", "http://127.0.0.1:3000", "/"));
    try testing.expectError(error.InteriorNul, cwist.proxy.route("http://a\x00", "/", "http://127.0.0.1:3000", "/"));
    try cwist.proxy.portForward(18081, 4000);
    try cwist.proxy.tcpForward(18082, "127.0.0.1", 6379);
    try cwist.proxy.udpForward(18083, "127.0.0.1", 53);
    try testing.expectError(error.Config, cwist.proxy.tcpForward(18082, "127.0.0.1", 6379));
    try testing.expectError(error.Config, cwist.proxy.udpForward(0, "127.0.0.1", 53));
    cwist.proxy.reset();
    // Nothing registered: listen refuses at once.
    try testing.expectError(error.Listen, cwist.proxy.listen());
}

fn pushHandler(_: void, req: cwist.Request, res: cwist.Response) !void {
    // Not an HTTP/2 stream: the push is refused and the handler goes on.
    req.pushResource("/style.css", "text/css", "body{}") catch |err| {
        try res.setBody(@errorName(err));
        return;
    };
    try res.setBody("pushed");
}

test "server push and ECH outside their transports" {
    var app = try cwist.App.init();
    defer app.deinit();
    try app.get("/push", {}, pushHandler);
    const out = try app.dispatch(testing.allocator, util.testRequest("GET /push", "", ""));
    defer testing.allocator.free(out);
    try testing.expectEqualStrings("Rejected", util.bodyOf(out));
    // Null ECH paths must fail (and builds without BoringSSL ECH support, e.g. mbedTLS, always fail).
    try testing.expectError(error.Config, app.useEch(null, null));
    try testing.expectError(error.InteriorNul, app.useEch("k\x00", null));
}
