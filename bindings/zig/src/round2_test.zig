//! In-memory tests for the wrappers of the C API added in CWIST 4.5.1:
//! owned contexts on the standalone router, health probes and gRPC
//! methods, detached sessions, the request's app and database, the HTTP/3
//! context of an app and reactors that ignore the process-wide shutdown.

const std = @import("std");
const cwist = @import("cwist.zig");
const util = @import("util_test.zig");

const testing = std.testing;
const web = cwist.web;
const grpc = cwist.grpc;

extern "c" fn usleep(usec: c_uint) c_int;

/// A context that counts how often it was released.
const Owned = struct {
    released: std.atomic.Value(u32) = .init(0),
    calls: std.atomic.Value(u32) = .init(0),
    label: []const u8 = "ctx",

    fn release(self: *Owned) void {
        _ = self.released.fetchAdd(1, .release);
    }

    fn count(self: *Owned) u32 {
        return self.released.load(.acquire);
    }

    fn route(self: *Owned, req: cwist.Request, res: cwist.Response) !void {
        _ = self.calls.fetchAdd(1, .release);
        var buf: [64]u8 = undefined;
        try res.setBody(try std.fmt.bufPrint(&buf, "{s} {s}", .{ self.label, req.path() }));
    }

    fn probe(self: *Owned) web.health.Report {
        _ = self.calls.fetchAdd(1, .release);
        return .{ .status = .ok };
    }

    fn unary(self: *Owned, _: cwist.Request, res: cwist.Response, msg: grpc.Message) !void {
        _ = self.calls.fetchAdd(1, .release);
        try grpc.setResponse(res, .ok, null, msg.data);
    }

    fn streaming(self: *Owned, s: grpc.Stream) !void {
        _ = self.calls.fetchAdd(1, .release);
        s.close(.ok, null);
    }

    fn message(_: *Owned, _: cwist.AsyncWebSocket, _: cwist.Message) void {}
};

fn serveMux(mux: web.Mux, comptime raw: []const u8, expected: ?[]const u8) !void {
    const req = try cwist.OwnedRequest.parse(raw);
    defer req.deinit();
    var res = try cwist.OwnedResponse.init();
    defer res.deinit();
    const served = mux.serve(req.request(), res.response());
    try testing.expectEqual(expected != null, served);
    if (expected) |body| try testing.expectEqualStrings(body, res.response().body());
}

test "router handlers with a context, released with the router" {
    var borrowed: Owned = .{ .label = "borrowed" };
    var owned: Owned = .{ .label = "owned" };
    var grouped: Owned = .{ .label = "grouped" };
    var refused: Owned = .{};
    {
        const mux = try web.Mux.init();
        defer mux.deinit();
        try mux.handleWith(.get, "/b/:id", &borrowed, Owned.route, null);
        try mux.handleWith(.get, "/o", &owned, Owned.route, Owned.release);
        const api = try mux.group("/api");
        defer api.deinit();
        try api.handleWith(.post, "items", &grouped, Owned.route, Owned.release);

        // A refused registration releases the context before it returns.
        try testing.expectError(error.Route, mux.handleWith(.unknown, "/x", &refused, Owned.route, Owned.release));
        try testing.expectEqual(@as(u32, 1), refused.count());
        try testing.expectError(error.InteriorNul, mux.handleWith(.get, "/x\x00", &refused, Owned.route, Owned.release));
        try testing.expectEqual(@as(u32, 2), refused.count());
        try testing.expectError(error.InteriorNul, api.handleWith(.get, "x\x00", &refused, Owned.route, Owned.release));
        try testing.expectError(error.Route, api.handleWith(.unknown, "x", &refused, Owned.route, Owned.release));
        try testing.expectEqual(@as(u32, 4), refused.count());

        try serveMux(mux, "GET /b/7 HTTP/1.1\r\nHost: h\r\n\r\n", "borrowed /b/7");
        try serveMux(mux, "GET /o HTTP/1.1\r\nHost: h\r\n\r\n", "owned /o");
        try serveMux(mux, "POST /api/items HTTP/1.1\r\nHost: h\r\nContent-Length: 0\r\n\r\n", "grouped /api/items");
        try serveMux(mux, "GET /api/none HTTP/1.1\r\nHost: h\r\n\r\n", null);
        try testing.expectEqual(@as(u32, 0), owned.count());
        try testing.expectEqual(@as(u32, 0), grouped.count());
    }
    // The router is gone: each owned context was released exactly once.
    try testing.expectEqual(@as(u32, 1), owned.count());
    try testing.expectEqual(@as(u32, 1), grouped.count());
    try testing.expectEqual(@as(u32, 0), borrowed.count());
    try testing.expectEqual(@as(u32, 1), owned.calls.load(.acquire));
}

test "a health probe with an owned context" {
    var first: Owned = .{};
    var second: Owned = .{};
    try testing.expect(web.health.registerWith("zig-owned", &first, Owned.probe, Owned.release));
    var results: [16]web.health.Result = undefined;
    var summary = web.health.run(&results);
    var found = false;
    for (summary.results) |r| {
        if (std.mem.eql(u8, r.name, "zig-owned")) found = true;
    }
    try testing.expect(found);
    try testing.expectEqual(@as(u32, 1), first.calls.load(.acquire));
    try testing.expectEqual(@as(u32, 0), first.count());

    // Replacing the probe releases the old context, removing it the new.
    try testing.expect(web.health.registerWith("zig-owned", &second, Owned.probe, Owned.release));
    try testing.expectEqual(@as(u32, 1), first.count());
    try testing.expectEqual(@as(u32, 0), second.count());
    web.health.unregister("zig-owned");
    try testing.expectEqual(@as(u32, 1), second.count());
    web.health.unregister("zig-owned");
    try testing.expectEqual(@as(u32, 1), second.count());
    try testing.expectEqual(@as(u32, 1), first.count());

    summary = web.health.run(&results);
    for (summary.results) |r| try testing.expect(!std.mem.eql(u8, r.name, "zig-owned"));

    // A borrowed context has no hook.
    var plain: Owned = .{};
    try testing.expect(web.health.registerWith("zig-plain", &plain, Owned.probe, null));
    web.health.unregister("zig-plain");
    try testing.expectEqual(@as(u32, 0), plain.count());
}

const Keeper = struct {
    app: *cwist.App,
    kept: ?web.OwnedSession = null,
};

fn detaching(keeper: *Keeper, req: cwist.Request, res: cwist.Response) !void {
    // Nothing to detach before a session was started.
    if (web.Session.detach(req) != null) return error.Unexpected;
    const session = try web.Session.start(keeper.app, req, res);
    try session.set("user", "ada");
    const owned = web.Session.detach(req) orelse return error.NoSession;
    if (web.Session.detach(req) != null) return error.Unexpected;
    try owned.session.set("later", "yes");
    // The request has no session any more: the cookie is ours to write.
    try owned.session.commit(res);
    keeper.kept = owned;
    try res.setBody("detached");
}

test "a session detached from its request outlives it" {
    var app = try cwist.App.init();
    defer app.deinit();
    try app.useSession(null);
    var keeper: Keeper = .{ .app = &app };
    try app.get("/detach", &keeper, detaching);
    const out = try app.dispatch(testing.allocator, util.testRequest("GET /detach", "", ""));
    defer testing.allocator.free(out);
    try testing.expectEqualStrings("detached", util.bodyOf(out));
    try testing.expect(util.hasHeader(out, "Set-Cookie: cwist_session="));

    // The request is destroyed; the session is still valid and ours.
    const owned = keeper.kept orelse return error.NotKept;
    try testing.expectEqualStrings("ada", owned.session.get("user").?);
    try testing.expectEqualStrings("yes", owned.session.get("later").?);
    try owned.session.set("after", "request");
    try testing.expectEqualStrings("request", owned.session.get("after").?);
    // Freed before the app, exactly once.
    owned.deinit();
}

fn whoServes(expected: *cwist.App, req: cwist.Request, res: cwist.Response) !void {
    var app = req.app() orelse return error.NoApp;
    if (app.raw != expected.raw) return error.WrongApp;
    const db = req.db() orelse return error.NoDb;
    if (db.raw != (app.db() orelse return error.NoDb).raw) return error.WrongDb;
    const rows = try db.query("SELECT 41 + 1 AS n");
    defer rows.deinit();
    try res.setBody(rows.value().at(0).?.get("n").?.string().?);
}

fn noDb(_: void, req: cwist.Request, res: cwist.Response) !void {
    try res.setBody(if (req.db() == null) "no db" else "db");
}

test "a request names its app and the app's database" {
    {
        var app = try cwist.App.init();
        defer app.deinit();
        try app.useDb(":memory:");
        try app.get("/who", &app, whoServes);
        const out = try app.dispatch(testing.allocator, util.testRequest("GET /who", "", ""));
        defer testing.allocator.free(out);
        try testing.expectEqualStrings("42", util.bodyOf(out));
    }
    {
        var app = try cwist.App.init();
        defer app.deinit();
        try app.get("/who", {}, noDb);
        const out = try app.dispatch(testing.allocator, util.testRequest("GET /who", "", ""));
        defer testing.allocator.free(out);
        try testing.expectEqualStrings("no db", util.bodyOf(out));
    }
    // A request that never went through an app has neither.
    const loose = try cwist.OwnedRequest.parse("GET / HTTP/1.1\r\nHost: h\r\n\r\n");
    defer loose.deinit();
    try testing.expect(loose.request().app() == null);
    try testing.expect(loose.request().db() == null);
}

test "gRPC methods with an owned context" {
    var kept: Owned = .{};
    var replaced: Owned = .{};
    var removed: Owned = .{};
    var streamed: Owned = .{};
    var refused: Owned = .{};
    {
        var app = try cwist.App.init();
        defer app.deinit();
        try grpc.unaryWith(&app, "zig.Owned", "Kept", &kept, Owned.unary, Owned.release);
        try grpc.unaryWith(&app, "zig.Owned", "Swap", &replaced, Owned.unary, Owned.release);
        try grpc.unaryWith(&app, "zig.Owned", "Gone", &removed, Owned.unary, Owned.release);
        try grpc.streamWith(&app, "zig.Owned", "Flow", &streamed, Owned.streaming, Owned.release);

        // A failed registration releases the context before it returns.
        try testing.expectError(error.InteriorNul, grpc.unaryWith(&app, "zig\x00", "X", &refused, Owned.unary, Owned.release));
        try testing.expectError(error.InteriorNul, grpc.streamWith(&app, "zig.Owned", "X\x00", &refused, Owned.streaming, Owned.release));
        try testing.expectEqual(@as(u32, 2), refused.count());
        try testing.expectError(error.Route, grpc.unaryWith(&app, "", "X", &refused, Owned.unary, Owned.release));
        try testing.expectError(error.Route, grpc.streamWith(&app, "zig.Owned", "", &refused, Owned.streaming, Owned.release));
        try testing.expectEqual(@as(u32, 4), refused.count());

        // Registering another context under the same name releases the
        // old one; unregistering runs the hook of the registration.
        try grpc.unaryWith(&app, "zig.Owned", "Swap", &kept, Owned.unary, null);
        try testing.expectEqual(@as(u32, 1), replaced.count());
        try grpc.unregister(&app, "zig.Owned", "Gone", void, null);
        try testing.expectEqual(@as(u32, 1), removed.count());
        try testing.expectEqual(@as(u32, 0), kept.count());
        try testing.expectEqual(@as(u32, 0), streamed.count());
    }
    // Destroying the app releases what is still registered, once.
    try testing.expectEqual(@as(u32, 1), kept.count());
    try testing.expectEqual(@as(u32, 1), streamed.count());
    try testing.expectEqual(@as(u32, 1), replaced.count());
    try testing.expectEqual(@as(u32, 1), removed.count());
}

const Hooks = struct {
    pub const message = Owned.message;
    pub fn open(_: *Owned, _: cwist.AsyncWebSocket) void {}
    pub fn close(_: *Owned, _: cwist.AsyncWebSocket) void {}
};

const MessageOnly = struct {
    pub const message = Owned.message;
};

test "an async WebSocket route owns its context" {
    var owned: Owned = .{};
    var replaced: Owned = .{};
    var borrowed: Owned = .{};
    var refused: Owned = .{};
    {
        var app = try cwist.App.init();
        defer app.deinit();
        try app.websocketAsyncWith("/ws", &replaced, Hooks, Owned.release);
        try app.websocketAsyncWith("/ws", &owned, Hooks, Owned.release);
        // Registering the path again released the first context.
        try testing.expectEqual(@as(u32, 1), replaced.count());
        try app.websocketAsyncWith("/plain", &borrowed, MessageOnly, null);
        try testing.expectError(error.InteriorNul, app.websocketAsyncWith("/a\x00", &refused, Hooks, Owned.release));
        try testing.expectEqual(@as(u32, 1), refused.count());
        try testing.expectEqual(@as(u32, 0), owned.count());
    }
    try testing.expectEqual(@as(u32, 1), owned.count());
    try testing.expectEqual(@as(u32, 1), replaced.count());
    try testing.expectEqual(@as(u32, 0), borrowed.count());
}

fn h3Only(_: void, req: cwist.Request, res: cwist.Response) !void {
    // Not an HTTP/3 request: no connection, and push is refused.
    if (req.http3Conn() != null) return error.Unexpected;
    req.pushResourceHttp3("/style.css", "text/css") catch |err| {
        try res.setBody(@errorName(err));
        return;
    };
    try res.setBody("pushed");
}

const Datagrams = struct {
    fn plain(_: *Datagrams, _: []const u8) void {}
    fn withConn(_: *Datagrams, _: cwist.Http3Conn, _: []const u8) void {}
};

test "the HTTP/3 context of an app" {
    var app = try cwist.App.init();
    defer app.deinit();
    // No HTTP/3: no context.
    try testing.expect(app.http3() == null);
    try app.get("/h3", {}, h3Only);
    {
        const out = try app.dispatch(testing.allocator, util.testRequest("GET /h3", "", ""));
        defer testing.allocator.free(out);
        try testing.expectEqualStrings("Rejected", util.bodyOf(out));
    }

    try app.useHttps("../../example/othello-web/server.crt", "../../example/othello-web/server.key");
    try app.useHttps3(true);
    const h3 = app.http3() orelse return error.NoContext;
    var sink: Datagrams = .{};
    h3.setEarlyData(true);
    h3.setEarlyDataGuard(true);
    h3.setEarlyData(false);
    h3.setPushEnabled(true);
    h3.setDatagramEnabled(true);
    h3.setHandshakeTimeoutMs(5000);
    h3.setIdleTimeoutMs(30_000);
    h3.setNoProgressTimeoutMs(60_000);
    h3.setPingPeriodMs(15_000);
    h3.onDatagram(&sink, Datagrams.plain);
    h3.onDatagramConn(&sink, Datagrams.withConn);
    h3.clearDatagramConn();
    // No peer has closed a connection of this context.
    var reason: [64]u8 = undefined;
    try testing.expect(h3.lastCloseError(&reason) == null);
    try testing.expect(h3.lastCloseError(&.{}) == null);
}

const Loop = struct {
    reactor: cwist.Reactor,
    returned: std.atomic.Value(bool) = .init(false),

    fn run(self: *Loop) void {
        self.reactor.run();
        self.returned.store(true, .release);
    }

    fn waitReturned(self: *Loop, ms: u32) bool {
        var waited: u32 = 0;
        while (!self.returned.load(.acquire) and waited < ms) : (waited += 10) _ = usleep(10 * 1000);
        return self.returned.load(.acquire);
    }
};

test "a reactor can ignore the process-wide shutdown" {
    var follows: Loop = .{ .reactor = try cwist.Reactor.init() };
    defer follows.reactor.deinit();
    var ignores: Loop = .{ .reactor = try cwist.Reactor.init() };
    defer ignores.reactor.deinit();
    ignores.reactor.ignoreGlobalShutdown();

    const t1 = try std.Thread.spawn(.{}, Loop.run, .{&follows});
    const t2 = try std.Thread.spawn(.{}, Loop.run, .{&ignores});
    _ = usleep(50 * 1000);
    try testing.expect(!follows.returned.load(.acquire));
    try testing.expect(!ignores.returned.load(.acquire));

    cwist.shutdown();
    defer cwist.c.cwist_shutdown_reset();
    // The default reactor returns with the server; the other keeps
    // running until it is stopped.
    const followed = follows.waitReturned(2000);
    const ignored = !ignores.waitReturned(400);
    ignores.reactor.stop();
    follows.reactor.stop();
    t1.join();
    t2.join();
    try testing.expect(followed);
    try testing.expect(ignored);
    try testing.expect(ignores.returned.load(.acquire));
}
