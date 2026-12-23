//! In-memory unit tests for the Wave 2 v4.7 additive C API Zig wrappers.

const std = @import("std");
const cwist = @import("cwist.zig");
const util = @import("util_test.zig");

const testing = std.testing;
const web = cwist.web;

test "wave 2 wrapper declarations compile" {
    util.refAll(.{
        cwist.QueryMap,
        cwist.JsonBuilder,
        cwist.Request,
        cwist.Response,
        cwist.middleware,
        cwist.middleware.CorsConfig,
        web.health,
        cwist.jwt,
        cwist.jwt.Claims,
        cwist.jwt.RequestClaims,
        cwist.HttpClient,
        cwist.graphql.Subscriptions,
        cwist.Db,
        cwist.DbPool,
        cwist.Pg,
        cwist.PgPool,
        cwist.MySql,
        cwist.MySqlPool,
        cwist.Redis,
        cwist.RedisPool,
        cwist.Nats,
        cwist.JobQueue,
    });
}

test "QueryMap.getAll returns repeated values in order" {
    const q = try cwist.QueryMap.init();
    defer q.deinit();
    try q.parse("tag=alpha&tag=beta&other=1&tag=gamma");

    var out: [4][:0]const u8 = undefined;
    const total = q.getAll("tag", &out);
    try testing.expectEqual(@as(usize, 3), total);
    try testing.expectEqualStrings("alpha", out[0]);
    try testing.expectEqualStrings("beta", out[1]);
    try testing.expectEqualStrings("gamma", out[2]);

    // Empty output slice reports total count without writing.
    try testing.expectEqual(@as(usize, 3), q.getAll("tag", &.{}));
    try testing.expectEqual(@as(usize, 0), q.getAll("missing", &out));
    try testing.expectEqual(@as(usize, 0), q.getAll("a\x00b", &out));
}

test "JsonBuilder numeric and raw helpers" {
    const b = try cwist.JsonBuilder.init();
    defer b.deinit();

    try b.beginObject(null);
    try b.addInt64("i64", -9007199254740991);
    try b.addUint64("u64", 18446744073709551615);
    try b.addDouble("pi", 3.5);
    try b.addRaw("nested", "{\"ok\":true}");
    b.endObject();

    const raw = b.raw() orelse return error.TestUnexpectedResult;
    try testing.expect(util.has(raw, "\"i64\":-9007199254740991"));
    try testing.expect(util.has(raw, "\"u64\":18446744073709551615"));
    try testing.expect(util.has(raw, "\"pi\":3.5"));
    try testing.expect(util.has(raw, "\"nested\":{\"ok\":true}"));
}

test "Response.setCookieEx sets Expires and Partitioned attributes" {
    var res = try cwist.OwnedResponse.init();
    defer res.deinit();

    try res.response().setCookieEx(
        "sid",
        "v1",
        .{ .path = "/", .http_only = true, .secure = true, .same_site = .none },
        "Wed, 21 Oct 2026 07:28:00 GMT",
        true,
    );
    const header = res.response().header("Set-Cookie") orelse return error.TestUnexpectedResult;
    try testing.expect(util.has(header, "sid=v1"));
    try testing.expect(util.has(header, "Expires=Wed, 21 Oct 2026 07:28:00 GMT"));
    try testing.expect(util.has(header, "Partitioned"));
}

test "middleware.corsConfig handles allowlist and credentials" {
    // Wildcard with credentials must be rejected per Fetch spec.
    try testing.expectError(error.Middleware, cwist.middleware.corsConfig(.{
        .allowed_origins = &.{"*"},
        .allow_credentials = true,
    }));
    // Empty allowlist must be rejected.
    try testing.expectError(error.Middleware, cwist.middleware.corsConfig(.{
        .allowed_origins = &.{},
    }));

    var app = try cwist.App.init();
    defer app.deinit();
    try app.useBuiltinMiddleware(try cwist.middleware.corsConfig(.{
        .allowed_origins = &.{"https://app.example.com"},
        .allow_credentials = true,
        .allowed_methods = "GET, POST",
        .allowed_headers = "Authorization, Content-Type",
        .max_age_seconds = 600,
    }));
    try app.get("/ping", {}, struct {
        fn handle(_: void, _: cwist.Request, res: cwist.Response) void {
            res.setBody("pong") catch {};
        }
    }.handle);

    const out = try app.dispatch(
        testing.allocator,
        util.testRequest("GET /ping", "Origin: https://app.example.com\r\n", ""),
    );
    defer testing.allocator.free(out);
    try testing.expect(util.has(out, "Access-Control-Allow-Origin: https://app.example.com"));
    try testing.expect(util.has(out, "Access-Control-Allow-Credentials: true"));
}

test "Request.rotateCsrfToken rotates token under CSRF middleware" {
    var app = try cwist.App.init();
    defer app.deinit();
    try app.useSession("0123456789abcdef0123456789abcdef");
    try app.useBuiltinMiddleware(try cwist.middleware.csrf(&app));
    try app.get("/rotate", {}, struct {
        fn handle(_: void, req: cwist.Request, res: cwist.Response) !void {
            try req.rotateCsrfToken(res);
            try res.setBody(req.csrfToken() orelse "");
        }
    }.handle);

    const out = try app.dispatch(testing.allocator, util.testRequest("GET /rotate", "", ""));
    defer testing.allocator.free(out);
    try testing.expect(std.mem.startsWith(u8, out, "HTTP/1.1 200"));
    try testing.expect(util.bodyOf(out).len > 0);
}

test "WAF custom rule and audit mode" {
    try web.wafAddRule("custom_bad_sig_zig_test");
    try testing.expect(!web.wafIsSafe("hello custom_bad_sig_zig_test world"));

    web.wafSetAuditMode(true);
    defer web.wafSetAuditMode(false);
}

test "middleware.otelSetHeader sets and clears export headers" {
    try cwist.middleware.otelSetHeader("X-CWIST-Test", "token-123");
    try cwist.middleware.otelSetHeader("X-CWIST-Test", null);
    try testing.expectError(error.Header, cwist.middleware.otelSetHeader("Bad\r\nName", "v"));
}

test "health.registerKind and health.checkKind filter probes" {
    const okProbe = struct {
        fn run(_: void) web.health.Report {
            return .{ .status = .ok, .message = "alive" };
        }
    }.run;

    try web.health.registerKind("zig-live-probe", .liveness, {}, okProbe);
    defer web.health.unregister("zig-live-probe");

    var buf: [1024]u8 = undefined;
    try testing.expect(web.health.checkKind(.liveness, &buf));
    const json_text = std.mem.sliceTo(&buf, 0);
    try testing.expect(util.has(json_text, "zig-live-probe"));
}

test "jwt.Claims.check validates iss, aud and sub" {
    const secret = "0123456789abcdef0123456789abcdef";
    const token = try cwist.jwt.sign(
        "{\"iss\":\"cwist\",\"aud\":\"api\",\"sub\":\"u42\"}",
        secret,
        60,
    );
    defer token.deinit();

    const claims = try cwist.jwt.verify(token.bytes(), secret);
    defer claims.deinit();

    try testing.expect(claims.check("cwist", "api", "u42"));
    try testing.expect(claims.check("cwist", null, null));
    try testing.expect(!claims.check("other", "api", "u42"));
    try testing.expect(!claims.check("cwist", "other", "u42"));
    try testing.expect(!claims.check("cwist", "api", "other"));
}

test "HttpClient Wave 2 setters accept valid configuration" {
    const client = try cwist.HttpClient.init();
    defer client.deinit();

    client.setConnectTimeoutMs(2500);
    try client.setProxy("http://127.0.0.1:8888");
    try client.setProxy(null);
    try client.setClientCert(null, null);
}

test "Db and DbPool parameterized exec and query" {
    const db = try cwist.Db.open(":memory:");
    defer db.close();

    try db.exec("CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT, note TEXT)");
    try db.execParams("INSERT INTO items (id, name, note) VALUES (?, ?, ?)", &.{ "1", "alpha", null });
    try db.execParams("INSERT INTO items (id, name, note) VALUES (?, ?, ?)", &.{ "2", "beta", "ok" });

    const rows = try db.queryParams("SELECT name, note FROM items WHERE id = ?", &.{"2"});
    defer rows.deinit();
    try testing.expectEqual(@as(usize, 1), rows.value().len());
    const row = rows.value().at(0) orelse return error.TestUnexpectedResult;
    try testing.expectEqualStrings("beta", row.get("name").?.string().?);

    const pool = try cwist.DbPool.init(":memory:", 1);
    defer pool.deinit();
    try pool.exec("CREATE TABLE kv (k TEXT, v TEXT)");
    try pool.execParams("INSERT INTO kv (k, v) VALUES (?, ?)", &.{ "a", "1" });
    const pooled = try pool.queryParams("SELECT v FROM kv WHERE k = ?", &.{"a"});
    defer pooled.deinit();
    try testing.expectEqual(@as(usize, 1), pooled.value().len());
}

test "graphql.Subscriptions.setAuthCallback registers and clears callback" {
    const schema = try cwist.graphql.Schema.init();
    defer schema.deinit();
    const subs = try cwist.graphql.Subscriptions.init(schema);
    defer subs.deinit();

    const auth = struct {
        fn check(_: void, _: ?cwist.JsonValue) bool {
            return true;
        }
    }.check;
    subs.setAuthCallback({}, auth);
    subs.clearAuthCallback();
}
