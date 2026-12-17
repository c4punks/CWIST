//! In-memory tests for the realtime wrappers (work package 3): JSON
//! trees, GraphQL execution, upgrade answers and object lifetimes. The
//! tests that need sockets are in realtime_socket_test.zig.

const std = @import("std");
const cwist = @import("cwist.zig");
const util = @import("util_test.zig");

const testing = std.testing;
const Json = cwist.Json;
const JsonValue = cwist.JsonValue;
const graphql = cwist.graphql;
const livemsg = cwist.livemsg;
const webrtc = cwist.webrtc;
const has = util.has;

test "realtime wrappers compile" {
    util.refAll(.{
        cwist.json,            Json,           JsonValue,       cwist.realtime,         cwist.AsyncWebSocket,
        cwist.OwnedWebSocket,  cwist.Reactor,  graphql,         graphql.Schema,         graphql.EventSource,
        graphql.Subscriptions, livemsg,        livemsg.Runtime, livemsg.Peer,           livemsg.Reply,
        webrtc,                webrtc.Context, webrtc.Conn,     cwist.realtime.Origins, cwist.WebSocket,
    });
}

test "JSON trees: build, read, print, copy" {
    const doc = try Json.object();
    defer doc.deinit();
    try doc.putString("name", "zig");
    try doc.putNumber("n", 42);
    try doc.putBool("ok", true);
    try doc.putNull("none");
    const list = try Json.array();
    try list.append(try Json.number(1));
    try list.append(try Json.string("two"));
    try doc.put("list", list);

    const v = doc.value();
    try testing.expectEqual(JsonValue.Kind.object, v.kind());
    try testing.expectEqual(@as(usize, 5), v.len());
    try testing.expectEqualStrings("zig", v.get("name").?.string().?);
    try testing.expectEqual(@as(f64, 42), v.get("n").?.number().?);
    try testing.expectEqual(@as(?u8, 42), v.get("n").?.int(u8));
    const big = try Json.number(1000);
    defer big.deinit();
    try testing.expectEqual(@as(?i8, null), big.value().int(i8));
    try testing.expectEqual(@as(?i16, 1000), big.value().int(i16));
    try testing.expectEqual(@as(?bool, true), v.get("ok").?.boolean());
    try testing.expect(v.get("none").?.isNull());
    try testing.expect(v.get("missing") == null);
    try testing.expect(v.get("na\x00me") == null);
    try testing.expect(v.get("name").?.number() == null);
    try testing.expectEqualStrings("two", v.get("list").?.at(1).?.string().?);
    try testing.expect(v.get("list").?.at(2) == null);

    var names: usize = 0;
    var it = v.iterator();
    while (it.next()) |entry| {
        try testing.expect(entry.key != null);
        names += 1;
    }
    try testing.expectEqual(@as(usize, 5), names);
    var items = v.get("list").?.iterator();
    try testing.expect(items.next().?.key == null);
    var none = v.get("name").?.iterator();
    try testing.expect(none.next() == null);

    const text = try doc.print(false);
    defer text.deinit();
    try testing.expectEqualStrings("{\"name\":\"zig\",\"n\":42,\"ok\":true,\"none\":null,\"list\":[1,\"two\"]}", text.bytes());
    const pretty = try v.print(true);
    defer pretty.deinit();
    try testing.expect(has(pretty.bytes(), "\n"));

    const copy = try v.get("list").?.dupe();
    defer copy.deinit();
    try testing.expectEqual(@as(usize, 2), copy.value().len());

    const parsed = try Json.parse("{\"a\":[true,null]}");
    defer parsed.deinit();
    try testing.expectEqual(JsonValue.Kind.array, parsed.value().get("a").?.kind());
    try testing.expectError(error.Rejected, Json.parse("{\"a\":"));
    // A rejected key still consumes the child.
    try testing.expectError(error.InteriorNul, doc.putString("bad\x00key", "v"));
    try testing.expectError(error.InteriorNul, Json.string("a\x00b"));
}

const Counter = struct { total: i64 = 0 };

fn hello(_: void, args: ?JsonValue, variables: ?JsonValue) !Json {
    var name: []const u8 = "world";
    if (variables) |vars| if (vars.get("n")) |n| if (n.string()) |s| {
        name = s;
    };
    if (args) |a| if (a.get("name")) |n| if (n.string()) |s| {
        name = s;
    };
    var buf: [64]u8 = undefined;
    return Json.string(try util.printZ(&buf, "hi {s}", .{name}));
}

fn bump(counter: *Counter, args: ?JsonValue, _: ?JsonValue) !Json {
    const by = (args orelse return error.MissingArgument).get("by") orelse return error.MissingArgument;
    counter.total += by.int(i64) orelse return error.BadArgument;
    return Json.number(@floatFromInt(counter.total));
}

fn broken(_: void, _: ?JsonValue, _: ?JsonValue) !Json {
    return error.Broken;
}

fn optional(_: void, _: ?JsonValue, _: ?JsonValue) ?Json {
    return null;
}

fn graphqlRoute(schema: *graphql.Schema, req: cwist.Request, res: cwist.Response) !void {
    schema.serve(req, res);
}

test "GraphQL queries, mutations and failing resolvers" {
    var counter: Counter = .{};
    var schema = try graphql.Schema.init();
    defer schema.deinit();
    try schema.addQuery("hello", {}, hello);
    try schema.addQuery("broken", {}, broken);
    try schema.addQuery("optional", {}, optional);
    try schema.addMutation("bump", &counter, bump);
    try testing.expectError(error.InteriorNul, schema.addQuery("he\x00llo", {}, hello));
    try testing.expectError(error.Rejected, schema.addQuery("not a name", {}, hello));

    {
        const out = try schema.execute("{\"query\":\"{ hello(name: \\\"zig\\\") }\"}");
        defer out.deinit();
        try testing.expect(has(out.bytes(), "\"hello\":\"hi zig\""));
    }
    {
        const out = try schema.execute("{\"query\":\"{ hello }\",\"variables\":{\"n\":\"vars\"}}");
        defer out.deinit();
        try testing.expect(has(out.bytes(), "\"hello\":\"hi vars\""));
    }
    {
        const out = try schema.execute("{\"query\":\"mutation { bump(by: 2) }\"}");
        defer out.deinit();
        try testing.expect(has(out.bytes(), "\"bump\":2"));
        try testing.expectEqual(@as(i64, 2), counter.total);
    }
    // A resolver error or null resolves the field to null, not a crash.
    inline for (.{ "broken", "optional" }) |field| {
        const out = try schema.execute("{\"query\":\"{ " ++ field ++ " }\"}");
        defer out.deinit();
        try testing.expect(has(out.bytes(), "\"" ++ field ++ "\":null"));
    }
    {
        // The mutation without its argument fails inside the resolver.
        const out = try schema.execute("{\"query\":\"mutation { bump }\"}");
        defer out.deinit();
        try testing.expect(has(out.bytes(), "\"bump\":null"));
        try testing.expectEqual(@as(i64, 2), counter.total);
    }
    {
        const out = try schema.execute("{\"query\":\"{ unknown }\"}");
        defer out.deinit();
        try testing.expect(has(out.bytes(), "\"errors\""));
    }
    try testing.expectError(error.Rejected, schema.execute("not json"));
    try testing.expectError(error.InteriorNul, schema.execute("{\"query\":\"{ hello }\"}\x00x"));

    var app = try cwist.App.init();
    defer app.deinit();
    try app.post("/graphql", &schema, graphqlRoute);
    const answer = try app.dispatch(testing.allocator, util.testRequest(
        "POST /graphql",
        "Content-Type: application/json\r\n",
        "{\"query\":\"{ hello(name: \\\"route\\\") }\"}",
    ));
    defer testing.allocator.free(answer);
    try testing.expect(std.mem.startsWith(u8, answer, "HTTP/1.1 200"));
    try testing.expect(has(answer, "\"hello\":\"hi route\""));
}

test "subscription source parsing" {
    var field: [32]u8 = undefined;
    const sub = (try graphql.parseSubscription("subscription { counter(topic: \"t1\") }", null, &field)) orelse return error.NotParsed;
    defer sub.deinit();
    try testing.expectEqualStrings("counter", sub.field);
    try testing.expectEqualStrings("t1", sub.args.?.value().get("topic").?.string().?);

    const bare = (try graphql.parseSubscription("subscription { ticks }", null, &field)) orelse return error.NotParsed;
    defer bare.deinit();
    try testing.expectEqualStrings("ticks", bare.field);
    try testing.expect(bare.args == null);

    try testing.expect((try graphql.parseSubscription("query { hello }", null, &field)) == null);
    var tiny: [2]u8 = undefined;
    try testing.expect((try graphql.parseSubscription("subscription { counter }", null, &tiny)) == null);
    try testing.expectError(error.BufferTooSmall, graphql.parseSubscription("subscription { counter }", null, tiny[0..0]));
    try testing.expectError(error.InteriorNul, graphql.parseSubscription("subscription { a }\x00", null, &field));
}

fn subscribeNever(_: void, _: ?JsonValue, _: ?JsonValue) ?graphql.EventSource {
    return null;
}

test "subscription endpoint and event source lifetimes" {
    var schema = try graphql.Schema.init();
    defer schema.deinit();
    const subs = try graphql.Subscriptions.init(schema);
    defer subs.deinit();
    subs.setMaxOperations(2);
    try subs.addSubscription("never", {}, subscribeNever);
    try testing.expectError(error.Rejected, subs.addSubscription("", {}, subscribeNever));
    try testing.expectError(error.InteriorNul, subs.addSubscription("a\x00", {}, subscribeNever));

    // A source that is not returned to CWIST is freed by its creator.
    const source = try graphql.EventSource.init();
    try source.addTopic("t");
    try testing.expectError(error.InteriorNul, source.addTopic("t\x00x"));
    try testing.expectError(error.Rejected, source.addTopic(""));
    source.deinit();

    // Nobody listens: nothing is queued.
    try testing.expectEqual(@as(usize, 0), try graphql.publish("realtime-test-nobody", null));
    try testing.expectError(error.InteriorNul, graphql.publish("a\x00b", null));
}

const upgrade_headers = "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n";

fn upgradeStatus(comptime extra: []const u8, origins: ?[]const [:0]const u8, comptime graphql_ws: bool) !u16 {
    const req = try cwist.OwnedRequest.parse("GET /ws HTTP/1.1\r\nHost: localhost\r\n" ++ upgrade_headers ++ extra ++ "\r\n");
    defer req.deinit();
    var res = try cwist.OwnedResponse.init();
    defer res.deinit();
    const ok = if (graphql_ws)
        try graphql.Subscriptions.upgradeResponse(req.request(), res.response(), origins)
    else
        try cwist.realtime.upgradeResponse(req.request(), res.response(), origins);
    const status = res.response().status();
    try testing.expectEqual(ok, status == 101);
    if (ok) try testing.expectEqualStrings("s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", res.response().header("Sec-WebSocket-Accept").?);
    return status;
}

test "upgrade answers and the Origin allow-list" {
    try testing.expectEqual(@as(u16, 101), try upgradeStatus("", null, false));
    try testing.expectEqual(@as(u16, 101), try upgradeStatus("Origin: https://app.example\r\n", &.{"https://app.example"}, false));
    try testing.expectEqual(@as(u16, 403), try upgradeStatus("Origin: https://evil.example\r\n", &.{"https://app.example"}, false));
    // A list without "*" refuses a request that has no Origin.
    try testing.expectEqual(@as(u16, 403), try upgradeStatus("", &.{"https://app.example"}, false));
    try testing.expectEqual(@as(u16, 101), try upgradeStatus("", &.{"*"}, false));
    // An empty list refuses everything.
    try testing.expectEqual(@as(u16, 403), try upgradeStatus("", &.{}, false));
    try testing.expectError(error.InteriorNul, upgradeStatus("", &.{"https://a\x00b"}, false));
    const many: [33][:0]const u8 = @splat("https://x.example");
    try testing.expectError(error.Config, upgradeStatus("", &many, false));

    // graphql-ws also needs its subprotocol.
    try testing.expect((try upgradeStatus("", null, true)) != 101);
    try testing.expectEqual(@as(u16, 101), try upgradeStatus("Sec-WebSocket-Protocol: graphql-transport-ws\r\n", null, true));
    try testing.expectEqual(@as(u16, 403), try upgradeStatus("Sec-WebSocket-Protocol: graphql-transport-ws\r\nOrigin: https://evil.example\r\n", &.{"https://app.example"}, true));
}

const RawEcho = struct {
    pub fn message(_: void, _: livemsg.Peer, input: livemsg.Input, reply: livemsg.Reply) !void {
        try reply.write(input.raw);
    }
};

const JsonEcho = struct {
    pub const codec: livemsg.Codec = .json;
    pub fn message(_: void, _: livemsg.Peer, input: livemsg.Input, reply: livemsg.Reply) !void {
        try reply.writeJson(input.json);
    }
};

test "livemsg runtimes are created and freed without serving" {
    const raw = try livemsg.Runtime.init(RawEcho, .{ .port = 0, .ws_path = "/live" }, {});
    // The WebSocket transport has no SDP signaling.
    try testing.expectError(error.Rejected, raw.webrtcOffer("v=0\r\n"));
    try testing.expectError(error.InteriorNul, raw.webrtcOffer("v=0\x00"));
    raw.deinit();

    const as_json = try livemsg.Runtime.init(JsonEcho, .{ .port = 0, .codec = .json }, {});
    as_json.deinit();

    // The handler set and the options must agree on the codec.
    try testing.expectError(error.Config, livemsg.Runtime.init(RawEcho, .{ .port = 0, .codec = .json }, {}));
    try testing.expectError(error.InteriorNul, livemsg.Runtime.init(RawEcho, .{ .port = 0, .ws_path = "/a\x00b" }, {}));
    try testing.expectError(error.InteriorNul, livemsg.Runtime.init(RawEcho, .{ .port = 0, .signaling = .{ .path = "/s\x00" } }, {}));
}

const fingerprint_hex = blk: {
    var text: []const u8 = "AB";
    for (0..31) |_| text = text ++ ":AB";
    break :blk text;
};

const offer_sdp =
    "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n" ++
    "a=fingerprint:sha-256 " ++ fingerprint_hex ++ "\r\n" ++
    "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n" ++
    "a=ice-ufrag:ufrag\r\na=ice-pwd:passwordpasswordpassword\r\na=setup:active\r\na=sctp-port:5000\r\n";

const RtcLog = struct {
    fn message(_: *RtcLog, conn: webrtc.Conn, id: u16, data: []const u8, kind: webrtc.DataType) void {
        conn.send(id, data, kind) catch {};
    }
    fn channel(_: *RtcLog, _: webrtc.Conn, _: u16, _: ?[:0]const u8) void {}
    fn closed(_: *RtcLog, _: webrtc.Conn) void {}
};

test "WebRTC context: port, fingerprint, handlers and SDP answers" {
    var log: RtcLog = .{};
    const ctx = try webrtc.Context.init(0);
    defer ctx.deinit();
    try testing.expect(ctx.port() != 0);
    const fp = ctx.fingerprint() orelse return error.NoFingerprint;
    try testing.expectEqual(@as(usize, 95), fp.len);
    ctx.onMessage(&log, RtcLog.message);
    ctx.onChannel(&log, RtcLog.channel);
    ctx.onClose(&log, RtcLog.closed);
    try testing.expectEqual(@as(usize, 0), ctx.connectionCount());

    var answer_buf: [4096]u8 = undefined;
    const answer = try ctx.handleOffer(offer_sdp, &answer_buf);
    try testing.expect(std.mem.startsWith(u8, answer, "v=0"));
    try testing.expect(has(answer, fp));
    try testing.expect(has(answer, "a=setup:passive"));
    // The peer never shows up, so no connection comes up.
    try testing.expectEqual(@as(usize, 0), ctx.connectionCount());

    try testing.expectError(error.Rejected, ctx.handleOffer("not sdp", &answer_buf));
    try testing.expectError(error.InteriorNul, ctx.handleOffer("v=0\x00", &answer_buf));
    try testing.expectError(error.BufferTooSmall, ctx.handleOffer(offer_sdp, answer_buf[0..0]));
    var small: [16]u8 = undefined;
    try testing.expectError(error.Rejected, ctx.handleOffer(offer_sdp, &small));
}

test "livemsg over WebRTC answers offers itself" {
    const rt = try livemsg.Runtime.init(RawEcho, .{ .transport = .webrtc, .port = 0, .signaling = .disabled }, {});
    defer rt.deinit();
    const answer = try rt.webrtcOffer(offer_sdp);
    defer answer.deinit();
    try testing.expect(has(answer.bytes(), "a=setup:passive"));
    try testing.expectError(error.Rejected, rt.webrtcOffer("not sdp"));
}
