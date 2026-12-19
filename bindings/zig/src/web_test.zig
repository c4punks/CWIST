//! In-memory tests for the application wrappers (work package 2).

const std = @import("std");
const cwist = @import("cwist.zig");
const util = @import("util_test.zig");

const testing = std.testing;
const App = cwist.App;
const Request = cwist.Request;
const Response = cwist.Response;
const web = cwist.web;
const testRequest = util.testRequest;
const bodyOf = util.bodyOf;
const has = util.has;

extern "c" fn setenv(name: [*:0]const u8, value: [*:0]const u8, overwrite: c_int) c_int;
extern "c" fn unsetenv(name: [*:0]const u8) c_int;
extern "c" fn usleep(usec: c_uint) c_int;

test "application wrappers compile" {
    util.refAll(.{
        web,              web.Mux,    web.Mux.Route,     web.Mux.Group,     web.Session,
        web.Config,       web.Logger, web.log_async,     web.health,        web.metrics,
        web.TestClient,   web.Bdr,    web.StreamRequest, web.RdbmsProvider, cwist.App,
        cwist.middleware,
    });
}

fn simpleHandler(req: Request, res: Response) !void {
    var buf: [64]u8 = undefined;
    const opts = req.endpointOptions();
    try res.setBody(try std.fmt.bufPrint(&buf, "{s} {s} fixed={}", .{ @tagName(req.method()), req.path(), opts.fixed }));
}

fn bigHandler(_: Request, res: Response) !void {
    const big: [200]u8 = @splat('x');
    try res.setBody(&big);
}

fn simpleFailing(_: Request, _: Response) !void {
    return error.Nope;
}

test "context-free routes in the plain, option and named forms" {
    var app = try App.init();
    defer app.deinit();
    const methods = [_]cwist.Method{ .get, .post, .put, .delete, .patch };
    for (methods) |m| {
        try app.routeSimple(m, "/plain", .{}, simpleHandler);
        try app.routeSimple(m, "/fixed", .{ .fixed = true }, simpleHandler);
        try app.routeSimple(m, "/named/:id", .{ .name = "named" }, simpleHandler);
    }
    try app.routeSimple(.get, "/fail", .{}, simpleFailing);
    try testing.expectError(error.Route, app.routeSimple(.head, "/x", .{}, simpleHandler));
    try testing.expectError(error.Route, app.routeSimple(.get, "/x", .{ .name = "n", .fixed = true }, simpleHandler));
    try testing.expectError(error.InteriorNul, app.routeSimple(.get, "/a\x00b", .{}, simpleHandler));

    inline for (.{ "GET", "POST", "PUT", "DELETE", "PATCH" }, .{ "get", "post", "put", "delete", "patch" }) |wire, tag| {
        const plain = try app.dispatch(testing.allocator, testRequest(wire ++ " /plain", "", ""));
        defer testing.allocator.free(plain);
        try testing.expectEqualStrings(tag ++ " /plain fixed=false", bodyOf(plain));
        const fixed = try app.dispatch(testing.allocator, testRequest(wire ++ " /fixed", "", ""));
        defer testing.allocator.free(fixed);
        try testing.expectEqualStrings(tag ++ " /fixed fixed=true", bodyOf(fixed));
        const named = try app.dispatch(testing.allocator, testRequest(wire ++ " /named/5", "", ""));
        defer testing.allocator.free(named);
        try testing.expectEqualStrings(tag ++ " /named/5 fixed=false", bodyOf(named));
    }
    const failed = try app.dispatch(testing.allocator, testRequest("GET /fail", "", ""));
    defer testing.allocator.free(failed);
    try testing.expect(std.mem.startsWith(u8, failed, "HTTP/1.1 500"));

    // A named route gives its URL back.
    const params = try cwist.QueryMap.init();
    defer params.deinit();
    try params.set("id", "42");
    const url = app.urlFor("named", params) orelse return error.NoUrl;
    defer url.deinit();
    try testing.expectEqualStrings("/named/42", url.bytes());
    try testing.expect(app.urlFor("unknown", null) == null);
}

fn tagMiddleware(_: Request, res: Response, next: *cwist.Next) void {
    res.addHeader("X-Simple", "1") catch {};
    next.call();
}

fn simpleStatus(req: Request, res: Response, status: u16) void {
    res.setStatus(status);
    var buf: [64]u8 = undefined;
    res.setBody(std.fmt.bufPrint(&buf, "simple {d} {s}", .{ status, req.path() }) catch "?") catch {};
}

fn simpleGlobal(_: Request, res: Response, status: u16) void {
    res.setStatus(status);
    res.setBody("simple global") catch {};
}

test "context-free middleware and error handlers" {
    var app = try App.init();
    defer app.deinit();
    app.useSimple(tagMiddleware);
    app.onStatusSimple(404, simpleStatus);
    app.onErrorSimple(simpleGlobal);
    try app.routeSimple(.get, "/ok", .{}, simpleHandler);

    const ok = try app.dispatch(testing.allocator, testRequest("GET /ok", "", ""));
    defer testing.allocator.free(ok);
    try testing.expect(has(ok, "X-Simple: 1\r\n"));
    const missing = try app.dispatch(testing.allocator, testRequest("GET /nope", "", ""));
    defer testing.allocator.free(missing);
    try testing.expectEqualStrings("simple 404 /nope", bodyOf(missing));
    const wrong = try app.dispatch(testing.allocator, testRequest("POST /ok", "", ""));
    defer testing.allocator.free(wrong);
    try testing.expect(std.mem.startsWith(u8, wrong, "HTTP/1.1 405"));
    try testing.expectEqualStrings("simple global", bodyOf(wrong));
}

test "a failed middleware factory poisons the app" {
    var app = try App.init();
    defer app.deinit();
    try app.routeSimple(.get, "/ok", .{}, simpleHandler);
    var buf: [256]u8 = undefined;
    const capture = try util.Capture.begin(2);
    try app.useOrPoison(null);
    const logged = capture.end(&buf);
    try testing.expect(has(logged, "FATAL CONFIG"));
    const out = try app.dispatch(testing.allocator, testRequest("GET /ok", "", ""));
    defer testing.allocator.free(out);
    try testing.expect(std.mem.startsWith(u8, out, "HTTP/1.1 500"));

    var good = try App.init();
    defer good.deinit();
    try good.useOrPoison(cwist.middleware.wafLite());
    try good.useOrPoison(try cwist.middleware.compressWith(8));
    try good.routeSimple(.get, "/ok", .{}, bigHandler);
    const fine = try good.dispatch(testing.allocator, testRequest("GET /ok", "Accept-Encoding: gzip\r\n", ""));
    defer testing.allocator.free(fine);
    try testing.expect(std.mem.startsWith(u8, fine, "HTTP/1.1 200"));
    try testing.expect(util.hasHeader(fine, "Content-Encoding: gzip"));
}

test "compression thresholds are per registration and backends can be reset" {
    var app = try App.init();
    defer app.deinit();
    try app.useBuiltinMiddleware(try cwist.middleware.compressWith(1000));
    try app.routeSimple(.get, "/ok", .{}, bigHandler);
    const small = try app.dispatch(testing.allocator, testRequest("GET /ok", "Accept-Encoding: gzip\r\n", ""));
    defer testing.allocator.free(small);
    try testing.expect(!util.hasHeader(small, "Content-Encoding"));

    cwist.middleware.resetCompressionBackends();
    const none = try app.dispatch(testing.allocator, testRequest("GET /ok", "Accept-Encoding: gzip\r\n", ""));
    defer testing.allocator.free(none);
    try testing.expect(!util.hasHeader(none, "Content-Encoding"));
    // The next factory call registers the built-in backends again.
    var again = try App.init();
    defer again.deinit();
    try again.useBuiltinMiddleware(cwist.middleware.compress(4));
    try again.routeSimple(.get, "/ok", .{}, bigHandler);
    const packed_out = try again.dispatch(testing.allocator, testRequest("GET /ok", "Accept-Encoding: gzip\r\n", ""));
    defer testing.allocator.free(packed_out);
    try testing.expect(util.hasHeader(packed_out, "Content-Encoding: gzip"));
}

fn wafEcho(_: void, req: Request, res: Response) !void {
    try res.setBody(req.query("q") orelse "none");
}

test "WAF middleware and helpers" {
    var app = try App.init();
    defer app.deinit();
    try app.useBuiltinMiddleware(cwist.middleware.wafLite());
    try app.get("/s", {}, wafEcho);
    const ok = try app.dispatch(testing.allocator, testRequest("GET /s?q=hello", "", ""));
    defer testing.allocator.free(ok);
    try testing.expectEqualStrings("hello", bodyOf(ok));
    const bad = try app.dispatch(testing.allocator, testRequest("GET /s?q=1%27%20OR%201=1--%20UNION%20SELECT%20password%20FROM%20users", "", ""));
    defer testing.allocator.free(bad);
    try testing.expect(std.mem.startsWith(u8, bad, "HTTP/1.1 400"));

    try testing.expect(web.wafIsSafe("plain text"));
    try testing.expect(!web.wafIsSafe("<script>alert(1)</script>"));
    const clean = try web.sanitizeHtml("<b>&</b>");
    defer clean.deinit();
    try testing.expectEqualStrings("&lt;b&gt;&amp;&lt;/b&gt;", clean.bytes());
    try testing.expectError(error.InteriorNul, web.sanitizeHtml("a\x00b"));
}

fn csrfForm(_: void, req: Request, res: Response) !void {
    try res.setBody(req.csrfToken() orelse "no token");
}

test "CSRF middleware issues a token and rejects unsafe requests without it" {
    var app = try App.init();
    defer app.deinit();
    try app.useSession("0123456789abcdef0123456789abcdef");
    try app.useBuiltinMiddleware(try cwist.middleware.csrf(&app));
    try app.get("/form", {}, csrfForm);
    try app.post("/form", {}, csrfForm);

    const client = try web.TestClient.init(&app);
    defer client.deinit();
    var page = try client.get("/form");
    defer page.deinit();
    const token = page.response().body();
    try testing.expect(token.len > 16);
    try testing.expect(client.getCookie("csrf_token") != null);

    var denied = try client.post("/form", "x=1");
    defer denied.deinit();
    try testing.expectEqual(@as(u16, 403), denied.response().status());

    var tok_buf: [256]u8 = undefined;
    const tok = try util.printZ(&tok_buf, "{s}", .{token});
    var allowed = try client.request(.post, "/form", .{ .body = "x=1", .headers = &.{.{ "X-CSRF-Token", tok }} });
    defer allowed.deinit();
    try testing.expectEqual(@as(u16, 200), allowed.response().status());
}

fn sessionCounter(_: void, req: Request, res: Response) !void {
    const session = req.session() orelse return error.NoSession;
    if (req.query("logout") != null) {
        session.invalidate();
        return res.setBody("bye");
    }
    var buf: [16]u8 = undefined;
    const n = if (session.get("n")) |v| try std.fmt.parseInt(u32, v, 10) else 0;
    try session.set("n", try util.printZ(&buf, "{d}", .{n + 1}));
    if (n == 2) session.delete("n");
    try req.flashSet("notice", "saved");
    try res.setBody(buf[0..std.mem.indexOfScalar(u8, &buf, 0).?]);
}

fn flashReader(_: void, req: Request, res: Response) !void {
    if (req.query("all") != null) {
        const all = req.flashPopAllJson() orelse return res.setBody("none");
        defer all.deinit();
        return res.setBody(all.bytes());
    }
    const peeked = req.flashPeek("notice") orelse return res.setBody("none");
    var buf: [64]u8 = undefined;
    const first = try std.fmt.bufPrint(&buf, "{s}", .{peeked});
    const taken = req.flashGet("notice") orelse return error.FlashGone;
    defer taken.deinit();
    try testing.expectEqualStrings(first, taken.bytes());
    try testing.expect(req.flashGet("notice") == null);
    try res.setBody(taken.bytes());
}

test "session middleware, session values and flash messages" {
    var app = try App.init();
    defer app.deinit();
    try app.useSession("0123456789abcdef0123456789abcdef");
    try app.setSessionName("sid");
    app.setSessionMaxAge(600);
    try app.useBuiltinMiddleware(try cwist.middleware.session(&app));
    try app.get("/count", {}, sessionCounter);
    try app.get("/flash", {}, flashReader);

    const client = try web.TestClient.init(&app);
    defer client.deinit();
    inline for (.{ "1", "2", "3" }) |expected| {
        var res = try client.get("/count");
        defer res.deinit();
        try testing.expectEqualStrings(expected, res.response().body());
    }
    try testing.expect(client.getCookie("sid") != null);
    // The third request deleted the key, so the count starts again.
    var again = try client.get("/count");
    defer again.deinit();
    try testing.expectEqualStrings("1", again.response().body());

    // The flash set by /count survives into the next request, once.
    var flash = try client.get("/flash");
    defer flash.deinit();
    try testing.expectEqualStrings("saved", flash.response().body());
    var gone = try client.get("/flash");
    defer gone.deinit();
    try testing.expectEqualStrings("none", gone.response().body());
    var set_again = try client.get("/count");
    defer set_again.deinit();
    var all = try client.get("/flash?all=1");
    defer all.deinit();
    try testing.expectEqualStrings("{\"notice\":\"saved\"}", all.response().body());

    var bye = try client.get("/count?logout=1");
    defer bye.deinit();
    try testing.expectEqualStrings("bye", bye.response().body());
    var fresh = try client.get("/count");
    defer fresh.deinit();
    try testing.expectEqualStrings("1", fresh.response().body());
}

fn manualSession(app: *App, req: Request, res: Response) !void {
    // Without the middleware the handler starts and commits the session.
    const session = try web.Session.start(app, req, res);
    try session.set("user", "ada");
    try testing.expectEqualStrings("ada", session.get("user").?);
    try testing.expect(session.get("a\x00b") == null);
    try testing.expectError(error.InteriorNul, session.set("k", "a\x00b"));
    try session.commit(res);
    try res.setBody("started");
}

test "a session without the middleware" {
    var app = try App.init();
    defer app.deinit();
    try app.useSession(null);
    try app.get("/login", &app, manualSession);
    const out = try app.dispatch(testing.allocator, testRequest("GET /login", "", ""));
    defer testing.allocator.free(out);
    try testing.expectEqualStrings("started", bodyOf(out));
    try testing.expect(util.hasHeader(out, "Set-Cookie: cwist_session="));
}

fn echoAll(_: void, req: Request, res: Response) !void {
    var buf: [256]u8 = undefined;
    const jar = try req.cookies();
    defer jar.deinit();
    try res.setBody(try std.fmt.bufPrint(&buf, "{s}|{s}|{s}|{s}|{s}|{d}", .{
        @tagName(req.method()),
        req.queryString() orelse "-",
        req.header("x-test") orelse "-",
        req.header("content-type") orelse "-",
        jar.get("adhoc") orelse jar.get("jar") orelse "-",
        req.body().len,
    }));
}

fn uploadSize(_: void, req: Request, res: Response) !void {
    const form = try req.multipart();
    defer form.deinit();
    var it = form.fields();
    const f = it.next() orelse return error.NoField;
    var buf: [96]u8 = undefined;
    try res.setBody(try std.fmt.bufPrint(&buf, "{s}:{s}:{s}:{d}", .{ f.name, f.filename orelse "-", f.content_type orelse "-", f.data.len }));
}

test "TestClient sends every method, options, cookies and uploads" {
    var app = try App.init();
    defer app.deinit();
    inline for (.{ cwist.Method.get, .post, .put, .delete, .patch }) |m| {
        try app.routeWith(m, "/echo", .{}, {}, echoAll, null);
    }
    try app.post("/upload", {}, uploadSize);
    const client = try web.TestClient.init(&app);
    defer client.deinit();

    var got = try client.get("/echo?a=1");
    defer got.deinit();
    try testing.expectEqualStrings("get|a=1|-|-|-|0", got.response().body());
    var posted = try client.post("/echo", "abc");
    defer posted.deinit();
    try testing.expect(std.mem.startsWith(u8, posted.response().body(), "post|-|-|"));
    try testing.expect(std.mem.endsWith(u8, posted.response().body(), "|-|3"));
    var json = try client.postJson("/echo", "{\"a\":1}");
    defer json.deinit();
    try testing.expectEqualStrings("post|-|-|application/json|-|7", json.response().body());
    var put = try client.put("/echo", "abcd");
    defer put.deinit();
    try testing.expect(std.mem.endsWith(u8, put.response().body(), "|-|4"));
    var deleted = try client.delete("/echo");
    defer deleted.deinit();
    try testing.expect(std.mem.startsWith(u8, deleted.response().body(), "delete|"));
    var patched = try client.patch("/echo", "ab");
    defer patched.deinit();
    try testing.expect(std.mem.startsWith(u8, patched.response().body(), "patch|"));

    var full = try client.request(.put, "/echo", .{
        .body = "a\x00b",
        .content_type = "application/octet-stream",
        .headers = &.{.{ "X-Test", "yes" }},
        .cookies = &.{.{ "adhoc", "one" }},
        .query_string = "q=1",
    });
    defer full.deinit();
    try testing.expectEqualStrings("put|q=1|yes|application/octet-stream|one|3", full.response().body());
    try testing.expectError(error.InteriorNul, client.request(.get, "/echo", .{ .headers = &.{.{ "X\x00", "v" }} }));

    try client.setCookie("jar", "kept", null);
    try testing.expectEqualStrings("kept", client.getCookie("jar").?);
    var with_jar = try client.get("/echo");
    defer with_jar.deinit();
    try testing.expectEqualStrings("get|-|-|-|kept|0", with_jar.response().body());
    client.clearCookies();
    try testing.expect(client.getCookie("jar") == null);

    var up = try client.postMultipart("/upload", "doc", "a.bin", "application/x-test", "\x00\x01\x02\x03");
    defer up.deinit();
    try testing.expectEqualStrings("doc:a.bin:application/x-test:4", up.response().body());

    var missing = try client.get("/nope");
    defer missing.deinit();
    try testing.expectEqual(@as(u16, 404), missing.response().status());
}

fn muxUser(req: Request, res: Response) !void {
    var buf: [48]u8 = undefined;
    try res.setBody(try std.fmt.bufPrint(&buf, "user {s}", .{req.param("id") orelse "?"}));
}

fn muxFail(_: Request, _: Response) !void {
    return error.Nope;
}

fn muxGuard(req: Request, res: Response, next: *cwist.Next) void {
    if (req.header("x-key") == null) {
        res.setStatus(401);
        return;
    }
    next.call();
}

test "Mux routes, groups and per-route middleware" {
    const mux = try web.Mux.init();
    defer mux.deinit();
    try mux.handle(.get, "/users/:id", muxUser);
    try mux.handle(.get, "/fail", muxFail);
    const api = try mux.group("/api/");
    defer api.deinit();
    try api.handle(.get, "/users/:id", muxUser);
    try testing.expectError(error.Route, mux.handle(.unknown, "/x", muxUser));
    try testing.expectError(error.InteriorNul, mux.handle(.get, "/a\x00", muxUser));

    const route = mux.find(.get, "/api/users/:id") orelse return error.NoRoute;
    route.use(muxGuard);
    try testing.expect(mux.find(.post, "/users/:id") == null);

    const Case = struct { raw: []const u8, status: u16, body: []const u8, served: bool };
    const cases = [_]Case{
        .{ .raw = "GET /users/7 HTTP/1.1\r\nHost: h\r\n\r\n", .status = 200, .body = "user 7", .served = true },
        .{ .raw = "GET /api/users/8 HTTP/1.1\r\nHost: h\r\n\r\n", .status = 401, .body = "", .served = true },
        .{ .raw = "GET /api/users/8 HTTP/1.1\r\nHost: h\r\nX-Key: k\r\n\r\n", .status = 200, .body = "user 8", .served = true },
        .{ .raw = "GET /fail HTTP/1.1\r\nHost: h\r\n\r\n", .status = 500, .body = "Internal Server Error", .served = true },
        .{ .raw = "GET /nope HTTP/1.1\r\nHost: h\r\n\r\n", .status = 200, .body = "", .served = false },
    };
    for (cases) |case| {
        const req = try cwist.OwnedRequest.parse(case.raw);
        defer req.deinit();
        var res = try cwist.OwnedResponse.init();
        defer res.deinit();
        try testing.expectEqual(case.served, mux.serve(req.request(), res.response()));
        try testing.expectEqual(case.status, res.response().status());
        try testing.expectEqualStrings(case.body, res.response().body());
    }
}

test "Config reads the environment, files and values" {
    const cfg = try web.Config.init();
    defer cfg.deinit();
    _ = setenv("CWISTZIGTEST_PORT", "8088", 1);
    _ = setenv("CWISTZIGTEST_DEBUG", "true", 1);
    defer _ = unsetenv("CWISTZIGTEST_PORT");
    defer _ = unsetenv("CWISTZIGTEST_DEBUG");
    try cfg.loadEnv("CWISTZIGTEST_");
    try cfg.set("NAME", "svc");
    try testing.expectEqualStrings("svc", cfg.get("NAME").?);
    try testing.expect(cfg.get("MISSING") == null);
    try testing.expectEqual(@as(i32, 5), cfg.getInt("MISSING", 5));
    try testing.expect(cfg.getBool("MISSING", true));
    // Keys keep or drop the prefix depending on the loader; accept both.
    const port = cfg.getInt("PORT", cfg.getInt("CWISTZIGTEST_PORT", -1));
    try testing.expectEqual(@as(i32, 8088), port);
    try testing.expect(cfg.getBool("DEBUG", cfg.getBool("CWISTZIGTEST_DEBUG", false)));
    try cfg.loadFile("/nonexistent/cwist-zig.env");
    try testing.expectError(error.InteriorNul, cfg.set("A\x00", "b"));
}

test "Logger writes leveled lines; the async writer starts and stops" {
    const log = try web.Logger.init("zigtest");
    defer log.deinit();
    log.setColors(false);
    log.setLevel(.info);

    var out_buf: [1024]u8 = undefined;
    const out = try util.Capture.begin(1);
    log.debug("hidden debug");
    log.info("visible info");
    log.log(.info, "100% literal %s");
    log.print(.info, "{d} items", .{3});
    const stdout_text = out.end(&out_buf);
    try testing.expect(!has(stdout_text, "hidden debug"));
    try testing.expect(has(stdout_text, "visible info"));
    try testing.expect(has(stdout_text, "100% literal %s"));
    try testing.expect(has(stdout_text, "3 items"));
    try testing.expect(has(stdout_text, "zigtest"));

    var err_buf: [1024]u8 = undefined;
    const errs = try util.Capture.begin(2);
    log.warn("a warning");
    log.err("an error");
    const stderr_text = errs.end(&err_buf);
    try testing.expect(has(stderr_text, "a warning"));
    try testing.expect(has(stderr_text, "an error"));

    try testing.expect(!web.log_async.active());
    const async_out = try util.Capture.begin(1);
    try testing.expect(web.log_async.start(0));
    try testing.expect(web.log_async.active());
    log.info("queued line");
    web.log_async.flush();
    web.log_async.stop();
    const queued = async_out.end(&out_buf);
    try testing.expect(has(queued, "queued line"));
    try testing.expect(!web.log_async.active());
}

const Probe = struct {
    status: web.health.Status,
    fn check(self: *Probe) web.health.Report {
        return .{ .status = self.status, .message = if (self.status == .ok) null else "replica lag" };
    }
};

fn alwaysOk(_: void) web.health.Report {
    return .{ .status = .ok };
}

test "health probes, the summary and the endpoints" {
    var probe: Probe = .{ .status = .ok };
    try testing.expect(web.health.register("zig-db", &probe, Probe.check));
    try testing.expect(web.health.register("zig-static", {}, alwaysOk));
    defer web.health.unregister("zig-db");
    defer web.health.unregister("zig-static");

    var results: [8]web.health.Result = undefined;
    var summary = web.health.run(&results);
    try testing.expectEqual(web.health.Status.ok, summary.overall);
    var found = false;
    for (summary.results) |r| {
        if (std.mem.eql(u8, r.name, "zig-db")) found = r.status == .ok and r.message == null;
    }
    try testing.expect(found);

    var small: [1]web.health.Result = undefined;
    const clipped = web.health.run(&small);
    try testing.expectEqual(@as(usize, 1), clipped.results.len);

    probe.status = .degraded;
    summary = web.health.run(&results);
    try testing.expectEqual(web.health.Status.degraded, summary.overall);
    probe.status = .fail;
    summary = web.health.run(&results);
    try testing.expectEqual(web.health.Status.fail, summary.overall);
    for (summary.results) |r| {
        if (std.mem.eql(u8, r.name, "zig-db")) try testing.expectEqualStrings("replica lag", r.message.?);
    }

    var owned = try cwist.OwnedResponse.init();
    defer owned.deinit();
    web.health.respond(owned.response());
    try testing.expectEqual(@as(u16, 503), owned.response().status());
    try testing.expect(has(owned.response().body(), "\"zig-db\""));

    var app = try App.init();
    defer app.deinit();
    app.enableHealthz();
    const down = try app.dispatch(testing.allocator, testRequest("GET /healthz", "", ""));
    defer testing.allocator.free(down);
    try testing.expect(std.mem.startsWith(u8, down, "HTTP/1.1 503"));
    probe.status = .ok;
    const up = try app.dispatch(testing.allocator, testRequest("GET /healthz", "", ""));
    defer testing.allocator.free(up);
    try testing.expect(std.mem.startsWith(u8, up, "HTTP/1.1 200"));
    try testing.expect(has(up, "\"status\":\"ok\""));

    web.health.unregister("zig-db");
    summary = web.health.run(&results);
    for (summary.results) |r| try testing.expect(!std.mem.eql(u8, r.name, "zig-db"));
}

test "metrics update, render and serve" {
    web.metrics.reset();
    web.metrics.inc(.requests_total);
    web.metrics.add(.requests_total, 4);
    try testing.expect(web.metrics.load(.requests_total) > 0);
    web.metrics.set(.flow_window_health, 87.5);
    web.metrics.observe(.request_duration_ns, 1500);
    const text = try web.metrics.renderPrometheus(testing.allocator);
    defer testing.allocator.free(text);
    try testing.expect(has(text, "# HELP"));
    try testing.expect(has(text, "requests_total"));

    var owned = try cwist.OwnedResponse.init();
    defer owned.deinit();
    web.metrics.respond(owned.response());
    try testing.expect(has(owned.response().body(), "requests_total"));
    try testing.expect(has(owned.response().header("content-type").?, "text/plain"));

    var app = try App.init();
    defer app.deinit();
    try app.useBuiltinMiddleware(cwist.middleware.metrics());
    app.enableMetrics();
    try app.routeSimple(.get, "/ok", .{}, simpleHandler);
    const ok = try app.dispatch(testing.allocator, testRequest("GET /ok", "", ""));
    defer testing.allocator.free(ok);
    const scraped = try app.dispatch(testing.allocator, testRequest("GET /metrics", "", ""));
    defer testing.allocator.free(scraped);
    try testing.expect(std.mem.startsWith(u8, scraped, "HTTP/1.1 200"));
    try testing.expect(has(scraped, "requests_total"));

    web.metrics.reset();
    try testing.expectEqual(@as(u64, 0), web.metrics.load(.requests_total));
}

const Refresh = struct {
    calls: u32 = 0,
    fn refresh(self: *Refresh) ?cwist.CwistString {
        self.calls += 1;
        if (self.calls == 2) return cwist.http.cookieEncode("fresh-response") catch null;
        if (self.calls == 3) return cwist.http.cookieEncode("") catch null;
        return null;
    }
};

test "Bdr caches, pins, copies and revalidates responses" {
    const bdr = try web.Bdr.init();
    defer bdr.deinit();
    bdr.setLimits(1 << 20, 60, 1000);
    try testing.expect(bdr.copyGet("GET", "/a") == null);

    try bdr.putFixed("GET", "/a", "HTTP/1.1 200 OK\r\n\r\nA");
    const copy: cwist.CwistBytes = bdr.copyGet("GET", "/a") orelse return error.Miss;
    defer copy.deinit();
    try testing.expectEqualStrings("HTTP/1.1 200 OK\r\n\r\nA", copy.bytes());
    const pinned = bdr.getPinned("GET", "/a") orelse return error.Miss;
    try testing.expectEqualStrings("HTTP/1.1 200 OK\r\n\r\nA", pinned.bytes);
    pinned.release();
    try testing.expect(bdr.getPinned("GET", "/missing") == null);

    // A learned response is served once it was seen twice.
    try bdr.put("GET", "/learn", "v1");
    try bdr.put("GET", "/learn", "v1");
    if (bdr.copyGet("GET", "/learn")) |learned| {
        defer learned.deinit();
        try testing.expectEqualStrings("v1", learned.bytes());
    }

    var state: Refresh = .{};
    try bdr.putRevalidatable("GET", "/r", "stale-response", &state, Refresh.refresh);
    const first = bdr.getPinned("GET", "/r") orelse return error.Miss;
    try testing.expectEqualStrings("stale-response", first.bytes);
    first.release();
    const second = bdr.getPinned("GET", "/r") orelse return error.Miss;
    try testing.expectEqualStrings("fresh-response", second.bytes);
    second.release();
    const third = bdr.getPinned("GET", "/r") orelse return error.Miss;
    try testing.expectEqualStrings("fresh-response", third.bytes);
    third.release();
    try testing.expectEqual(@as(u32, 3), state.calls);
    try testing.expectError(error.InteriorNul, bdr.put("GET", "/a\x00", "x"));
}

test "assets get content-hashed URLs" {
    var dir_buf: [128]u8 = undefined;
    var app = try App.init();
    defer app.deinit();
    try app.assetPrefix("/build");
    try app.assetAdd("css/app.css", "body{margin:0}", null);
    const url = app.assetUrl("css/app.css") orelse return error.NoUrl;
    try testing.expect(std.mem.startsWith(u8, url, "/build/css/app."));
    try testing.expect(std.mem.endsWith(u8, url, ".css"));
    try testing.expect(app.assetUrl("nope.css") == null);
    // The prefix cannot change once an asset exists.
    try testing.expectError(error.Config, app.assetPrefix("/other"));
    try testing.expectError(error.Config, app.assetAdd("../escape.css", "x", null));

    var req_buf: [256]u8 = undefined;
    const raw = try std.fmt.bufPrint(&req_buf, "GET {s} HTTP/1.1\r\nHost: h\r\n\r\n", .{url});
    const out = try app.dispatch(testing.allocator, raw);
    defer testing.allocator.free(out);
    try testing.expect(std.mem.startsWith(u8, out, "HTTP/1.1 200"));
    try testing.expectEqualStrings("body{margin:0}", bodyOf(out));
    try testing.expect(util.hasHeader(out, "immutable"));

    const path = try util.printZ(&dir_buf, ".zig-cache/cwist-zig-asset-{d}.js", .{std.c.getpid()});
    const file = std.c.fopen(path, "w") orelse return error.Fopen;
    _ = std.c.fwrite("let a=1", 1, 7, file);
    _ = std.c.fclose(file);
    defer _ = std.c.unlink(path);
    try app.assetAddFile("js/app.js", path, "text/javascript");
    try testing.expect(app.assetUrl("js/app.js") != null);
    try testing.expectError(error.Config, app.assetAddFile("js/none.js", "/nonexistent/x.js", null));
}

fn itemHandler(_: void, _: Request, res: Response) !void {
    try res.setBody("item");
}

test "OpenAPI document, annotations and Swagger UI" {
    var app = try App.init();
    defer app.deinit();
    try app.enableOpenApi(null, .{ .title = "Zig API", .version = "2.0.0", .description = "test", .server_url = "/v2" });
    try app.get("/items/:id", {}, itemHandler);
    try app.openApiAnnotate(.get, "/items/:id", "Read one item", "items,read");
    try testing.expectError(error.Route, app.openApiAnnotate(.unknown, "/x", null, null));

    const doc = try app.dispatch(testing.allocator, testRequest("GET /openapi.json", "", ""));
    defer testing.allocator.free(doc);
    try testing.expect(std.mem.startsWith(u8, doc, "HTTP/1.1 200"));
    try testing.expect(has(doc, "\"Zig API\""));
    try testing.expect(has(doc, "\"2.0.0\""));
    try testing.expect(has(doc, "/items/{id}"));
    try testing.expect(has(doc, "Read one item"));

    // Swagger UI serves a document file from disk at /openapi.json.
    var path_buf: [96]u8 = undefined;
    const path = try util.printZ(&path_buf, ".zig-cache/cwist-zig-openapi-{d}.json", .{std.c.getpid()});
    const file = std.c.fopen(path, "w") orelse return error.Fopen;
    _ = std.c.fwrite("{\"openapi\":\"3.1.0\"}", 1, 19, file);
    _ = std.c.fclose(file);
    defer _ = std.c.unlink(path);
    var ui_app = try App.init();
    defer ui_app.deinit();
    try ui_app.enableSwagger("/docs", path);
    const ui = try ui_app.dispatch(testing.allocator, testRequest("GET /docs", "", ""));
    defer testing.allocator.free(ui);
    try testing.expect(std.mem.startsWith(u8, ui, "HTTP/1.1 200"));
    try testing.expect(util.hasHeader(ui, "Content-Type: text/html"));
    const served = try ui_app.dispatch(testing.allocator, testRequest("GET /openapi.json", "", ""));
    defer testing.allocator.free(served);
    try testing.expectEqualStrings("{\"openapi\":\"3.1.0\"}", bodyOf(served));
}

const Sink = struct {
    buf: [2048]u8 = undefined,
    len: usize = 0,
    chunks: usize = 0,
    stop_after: usize = std.math.maxInt(usize),

    fn write(self: *Sink, bytes: []const u8) bool {
        if (self.chunks >= self.stop_after) return false;
        self.chunks += 1;
        const n = @min(bytes.len, self.buf.len - self.len);
        @memcpy(self.buf[self.len..][0..n], bytes[0..n]);
        self.len += n;
        return true;
    }

    fn text(self: *const Sink) []const u8 {
        return self.buf[0..self.len];
    }
};

fn producer(_: void, _: Request, res: Response) !void {
    try res.streamBegin();
    try res.streamWrite("part-1;");
    try res.streamWrite("part-2;");
}

fn sizeOf(_: void, req: Request, res: Response) !void {
    var buf: [32]u8 = undefined;
    try res.setBody(try std.fmt.bufPrint(&buf, "got {d}", .{req.body().len}));
}

test "streaming dispatch, incremental requests and direct dispatch" {
    var app = try App.init();
    defer app.deinit();
    try app.get("/stream", {}, producer);
    try app.post("/size", {}, sizeOf);

    var sink: Sink = .{};
    try app.dispatchStream(testRequest("GET /stream", "", ""), &sink, Sink.write);
    try testing.expect(std.mem.startsWith(u8, sink.text(), "HTTP/1.1 200"));
    try testing.expect(has(sink.text(), "part-1;"));
    try testing.expect(has(sink.text(), "part-2;"));
    try testing.expect(sink.chunks >= 2);

    var stopped: Sink = .{ .stop_after = 0 };
    try testing.expectError(error.Closed, app.dispatchStream(testRequest("POST /size", "", "abc"), &stopped, Sink.write));
    var none: Sink = .{};
    try testing.expectError(error.Dispatch, app.dispatchStream("garbage", &none, Sink.write));

    const req = try web.StreamRequest.begin("POST /size HTTP/1.1\r\nHost: h\r\nContent-Length: 10\r\n\r\n");
    try req.feed("01234");
    try testing.expectError(error.Rejected, req.end());
    try req.feed("56789");
    try testing.expectError(error.Rejected, req.feed("overflow"));
    try req.end();
    var fed: Sink = .{};
    try req.dispatch(&app, &fed, Sink.write);
    try testing.expect(std.mem.endsWith(u8, fed.text(), "got 10"));

    // An incomplete request can be dropped, or fails to dispatch.
    const dropped = try web.StreamRequest.begin("POST /size HTTP/1.1\r\nHost: h\r\nContent-Length: 4\r\n\r\n");
    dropped.abort();
    const short = try web.StreamRequest.begin("POST /size HTTP/1.1\r\nHost: h\r\nContent-Length: 4\r\n\r\n");
    try short.feed("ab");
    var unused: Sink = .{};
    try testing.expectError(error.Dispatch, short.dispatch(&app, &unused, Sink.write));

    const parsed = try cwist.OwnedRequest.parse("POST /size HTTP/1.1\r\nHost: h\r\nContent-Length: 2\r\n\r\nhi");
    defer parsed.deinit();
    var res = try cwist.OwnedResponse.init();
    defer res.deinit();
    app.dispatchRequest(parsed, &res);
    try testing.expectEqualStrings("got 2", res.response().body());
}

test "app configuration calls are accepted" {
    var app = try App.init();
    defer app.deinit();
    app.setMaxMemspace(4 << 20);
    app.configureBdr(1 << 20, 30, 500);
    app.usePqcLayer(true);
    app.usePqcLayer(false);
    try app.setTlsGroups("X25519:P-256");
    try app.setTlsGroups(null);
    try testing.expectError(error.InteriorNul, app.setTlsGroups("X25519\x00:P-256"));
    // Reloading needs HTTPS to be configured first.
    try testing.expectError(error.Config, app.reloadTls("/nonexistent/cert.pem", "/nonexistent/key.pem"));
    try app.useScheduler(1, 16);
    try app.useDb(":memory:");
    try app.useDbPool(":memory:", 2);

    // Nothing listens on port 1, so no provider is detected.
    try testing.expectEqual(web.RdbmsProvider.none, web.RdbmsProvider.probePort(1));
    try testing.expect(!app.autoRdbms(1));
    try testing.expectEqualStrings("PostgreSQL", web.RdbmsProvider.postgres.name());
    try testing.expect(web.RdbmsProvider.mysql.name().len > 0);

    try testing.expect(cwist.middleware.requestId(null).func != null);
    try testing.expect(cwist.middleware.requestId("X-Bad\x00Id").func == null);
    cwist.middleware.rateLimitReset();
    web.applyProfile();
}

test "a mounted RDBMS runtime and an in-memory NUKE database" {
    var app = try App.init();
    defer app.deinit();
    try testing.expect(app.mountRdbms(.postgres, 5432));
    var nuke = try App.init();
    defer nuke.deinit();
    var path_buf: [96]u8 = undefined;
    const path = try util.printZ(&path_buf, ".zig-cache/cwist-zig-nuke-{d}.db", .{std.c.getpid()});
    defer _ = std.c.unlink(path);
    try nuke.useNukeDb(path, 1000);
}

test "the OpenTelemetry middleware gives each request a trace id" {
    var app = try App.init();
    defer app.deinit();
    // Nothing listens on this port: export fails open and never blocks.
    try app.useBuiltinMiddleware(try cwist.middleware.otelTrace(.{
        .endpoint = "http://127.0.0.1:9/v1/traces",
        .service_name = "zig-test",
        .queue_cap = 8,
        .batch_size = 4,
    }));
    const Handler = struct {
        fn handle(_: void, req: Request, res: Response) !void {
            try res.setBody(req.otelTraceId() orelse "none");
        }
    };
    try app.get("/t", {}, Handler.handle);
    const out = try app.dispatch(testing.allocator, testRequest("GET /t", "traceparent: 00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01\r\n", ""));
    defer testing.allocator.free(out);
    try testing.expectEqualStrings("0af7651916cd43dd8448eb211c80319c", bodyOf(out));
    // The exporter thread starts with the first span and initializes
    // libcurl; give it time, so a process exit right after this test does
    // not run exit handlers under that initialization.
    _ = usleep(300 * 1000);
}

test "request id and access log middleware" {
    var app = try App.init();
    defer app.deinit();
    try app.useBuiltinMiddleware(cwist.middleware.requestId(null));
    try app.useBuiltinMiddleware(cwist.middleware.accessLog(.common));
    try app.routeSimple(.get, "/logged", .{}, simpleHandler);
    var buf: [1024]u8 = undefined;
    const capture = try util.Capture.begin(1);
    const out = app.dispatch(testing.allocator, testRequest("GET /logged", "", ""));
    const logged = capture.end(&buf);
    const response = try out;
    defer testing.allocator.free(response);
    try testing.expect(util.hasHeader(response, "X-Request-Id: "));
    try testing.expect(has(logged, "GET /logged"));
}
