//! Tests for the utility wrappers (work package 6): CSS composer,
//! templates, schemas, strict validation, JSON repair, request binding,
//! JWT, sequenced fragments, SipHash, logging and the job queue.

const std = @import("std");
const cwist = @import("cwist.zig");
const util = @import("util_test.zig");

const testing = std.testing;
const css = cwist.css;
const validation = cwist.validation;
const template = cwist.template;
const jwt = cwist.jwt;
const seq = cwist.seq;
const seq_auth = cwist.seq_auth;
const Json = cwist.Json;

extern "c" fn usleep(usec: c_uint) c_int;

test "utility wrappers compile" {
    util.refAll(.{
        css,                       css.Rgb,               css.Hsl,               css.Config,          css.Scope,
        validation,                validation.zod,        validation.zod.Result, validation.heal,     validation.heal.Result,
        validation.heal.Recovered, validation.BindResult, template,              template.Diagnostic, jwt,
        jwt.Claims,                jwt.RequestClaims,     jwt.Chunks,            seq,                 seq.Chunk,
        seq.Message,               seq.Assembler,         seq_auth,              seq_auth.Context,    cwist.siphash,
        cwist.sys,                 cwist.sys.log,         cwist.sys.IoQueue,     cwist.CwistBytes,    cwist.security,
    });
}

test "colors convert between hex, RGB and HSL" {
    const red = css.Rgb.fromHex("#FF0000");
    try testing.expectEqual(css.Rgb{ .r = 255, .g = 0, .b = 0 }, red);
    try testing.expectEqual(css.Rgb{ .r = 255, .g = 0, .b = 0 }, css.Rgb.fromHex("F00"));
    // Unparsable text is black.
    try testing.expectEqual(css.Rgb{}, css.Rgb.fromHex("nonsense"));
    try testing.expectEqual(css.Rgb{}, css.Rgb.fromHex("#FF\x0000"));
    try testing.expectEqualStrings("#ff0000", &red.toHex());

    const hsl = red.toHsl();
    try testing.expectApproxEqAbs(@as(f32, 0), hsl.h, 0.01);
    try testing.expectApproxEqAbs(@as(f32, 1), hsl.s, 0.01);
    try testing.expectApproxEqAbs(@as(f32, 0.5), hsl.l, 0.01);
    try testing.expectEqual(red, hsl.toRgb());
    const teal: css.Rgb = .{ .r = 0, .g = 128, .b = 128 };
    try testing.expectEqual(teal, teal.toHsl().toRgb());
}

test "a design system is generated from a configuration" {
    var config = css.Config.init();
    try testing.expect(config.spacing_base_px > 0);
    config.primary = css.Rgb.fromHex("#336699");
    config.dark_mode = true;

    const variables = try config.variables();
    defer variables.deinit();
    try testing.expect(util.has(variables.bytes(), ":root"));
    try testing.expect(util.has(variables.bytes(), "#336699"));
    const utilities = try config.utilityClasses();
    defer utilities.deinit();
    try testing.expect(utilities.bytes().len > 0);
    const sheet = try config.stylesheet();
    defer sheet.deinit();
    try testing.expect(sheet.bytes().len >= variables.bytes().len + utilities.bytes().len);
    try testing.expect(util.has(sheet.bytes(), ":root"));
}

test "minify and bundle" {
    const small = try css.minify("/* note */ a { color : red ; }\n/*! keep */ b > c { margin : 0 ; }");
    defer small.deinit();
    try testing.expectEqualStrings("a{color :red} /*! keep */ b>c{margin :0}", small.bytes());
    try testing.expectError(error.InteriorNul, css.minify("a{}\x00b{}"));

    const plain = try css.bundle(&.{ "a { x: 1 }", "b { y: 2 }" }, false);
    defer plain.deinit();
    try testing.expectEqualStrings("a { x: 1 }\nb { y: 2 }\n", plain.bytes());
    const packed_css = try css.bundle(&.{ "a { x: 1 }", "b { y: 2 }" }, true);
    defer packed_css.deinit();
    try testing.expectEqualStrings("a{x:1}b{y:2}", packed_css.bytes());
    const none = try css.bundle(&.{}, true);
    defer none.deinit();
    try testing.expectEqualStrings("", none.bytes());
    const many: [65][:0]const u8 = @splat("a{}");
    try testing.expectError(error.BufferTooSmall, css.bundle(&many, false));
}

test "scoped class names are stable and emit only used rules" {
    var scope = try css.Scope.init("card");
    defer scope.deinit();
    try testing.expectEqual(@as(usize, 8), scope.suffix().len);

    const btn = try scope.class("btn");
    try testing.expect(std.mem.startsWith(u8, btn, "btn-"));
    try testing.expect(std.mem.endsWith(u8, btn, scope.suffix()));
    try testing.expectEqual(btn.ptr, (try scope.class("btn")).ptr);
    try testing.expectError(error.Config, scope.class("9bad"));
    try testing.expectError(error.Config, scope.class("--custom"));
    try testing.expectError(error.InteriorNul, scope.class("b\x00tn"));

    try scope.addRule("btn", "color: red");
    try scope.addRule("unused", "color: blue");
    try testing.expectError(error.Config, scope.addRule("btn", "color: red } body { display: none"));
    try testing.expectError(error.Config, scope.addRule("btn", "</style>"));
    const sheet = try scope.stylesheet();
    defer sheet.deinit();
    try testing.expect(util.has(sheet.bytes(), btn));
    try testing.expect(util.has(sheet.bytes(), "color: red"));
    try testing.expect(!util.has(sheet.bytes(), "blue"));

    // The suffix depends only on the component name.
    var same = try css.Scope.init("card");
    defer same.deinit();
    try testing.expectEqualStrings(scope.suffix(), same.suffix());
    var other = try css.Scope.init("panel");
    try testing.expect(!std.mem.eql(u8, scope.suffix(), other.suffix()));
    // A destroyed scope refuses classes; destroying twice is harmless.
    other.deinit();
    try testing.expectError(error.Config, other.class("btn"));
    other.deinit();
}

test "templates render variables, conditions and loops with escaping" {
    const context = try Json.parse("{\"name\":\"<Ada>\",\"admin\":true,\"items\":[{\"n\":\"a\"},{\"n\":\"b\"}]}");
    defer context.deinit();
    const out = try template.render("Hi {{ name }}{% if admin %}!{% endif %}{% for i in items %}[{{ i.n }}]{% endfor %}{# gone #}", context.value(), null);
    defer out.deinit();
    try testing.expectEqualStrings("Hi &lt;Ada&gt;![a][b]", out.bytes());
    const raw = try template.render("{{ name | safe }} {{ missing | default(\"n/a\") }}", context.value(), null);
    defer raw.deinit();
    try testing.expectEqualStrings("<Ada> n/a", raw.bytes());
    const bare = try template.render("plain", null, null);
    defer bare.deinit();
    try testing.expectEqualStrings("plain", bare.bytes());

    var diag = template.Diagnostic.init();
    const fine = try template.render("{{ name }}", context.value(), &diag);
    fine.deinit();
    try testing.expectEqual(template.ErrorCode.none, diag.code());
    try testing.expectError(error.Rejected, template.render("abc {% if admin %}open", context.value(), &diag));
    try testing.expectEqual(template.ErrorCode.unclosed_block, diag.code());
    try testing.expectEqual(@as(usize, 4), diag.byteOffset());
    try testing.expectEqualStrings("if", diag.tagType().?);
    try testing.expectEqualStrings("", diag.filePath());
    try testing.expectError(error.Rejected, template.render("{{ name", context.value(), &diag));
    try testing.expectEqual(template.ErrorCode.unclosed_tag, diag.code());
    try testing.expectError(error.Rejected, template.render("{{ name", context.value(), null));
    try testing.expectError(error.InteriorNul, template.render("a\x00b", null, null));
}

fn writeFile(path: [:0]const u8, content: []const u8) !void {
    const file = std.c.fopen(path, "w") orelse return error.Open;
    defer _ = std.c.fclose(file);
    if (std.c.fwrite(content.ptr, 1, content.len, file) != content.len) return error.Write;
}

test "template files, includes and the include root" {
    var dbuf: [128]u8 = undefined;
    var pbuf: [4][200]u8 = undefined;
    _ = std.c.mkdir(".zig-cache/tmp", 0o755);
    const dir = try util.printZ(&dbuf, ".zig-cache/tmp/cwist-zig-tpl-{d}", .{std.c.getpid()});
    _ = std.c.mkdir(dir, 0o755);
    const inner_dir = try util.printZ(&pbuf[0], "{s}/views", .{dir});
    _ = std.c.mkdir(inner_dir, 0o755);
    const page = try util.printZ(&pbuf[1], "{s}/views/page.html", .{dir});
    const part = try util.printZ(&pbuf[2], "{s}/views/part.html", .{dir});
    const outside = try util.printZ(&pbuf[3], "{s}/secret.html", .{dir});
    defer {
        _ = std.c.unlink(page);
        _ = std.c.unlink(part);
        _ = std.c.unlink(outside);
        _ = std.c.rmdir(inner_dir);
        _ = std.c.rmdir(dir);
    }
    try writeFile(page, "<p>{% include \"part.html\" %}</p>");
    try writeFile(part, "{{ who }}");
    try writeFile(outside, "SECRET");
    const context = try Json.parse("{\"who\":\"you\"}");
    defer context.deinit();

    {
        const out = try template.renderFile(page, context.value(), null);
        defer out.deinit();
        try testing.expectEqualStrings("<p>you</p>", out.bytes());
    }
    var diag = template.Diagnostic.init();
    {
        const out = try template.renderFile(page, context.value(), &diag);
        defer out.deinit();
        try testing.expectEqualStrings("<p>you</p>", out.bytes());
    }
    try testing.expectError(error.Rejected, template.renderFile(".zig-cache/tmp/cwist-zig-absent.html", null, &diag));
    try testing.expectEqual(template.ErrorCode.io, diag.code());
    try testing.expectError(error.Rejected, template.renderFile(".zig-cache/tmp/cwist-zig-absent.html", null, null));
    {
        const out = try template.renderFileRooted(page, context.value(), inner_dir, &diag);
        defer out.deinit();
        try testing.expectEqualStrings("<p>you</p>", out.bytes());
    }
    {
        const out = try template.renderRooted("[{% include \"part.html\" %}]", context.value(), inner_dir, &diag);
        defer out.deinit();
        try testing.expectEqualStrings("[you]", out.bytes());
    }
    // An include that leaves the root is refused.
    try testing.expectError(error.Rejected, template.renderRooted("{% include \"../secret.html\" %}", null, inner_dir, &diag));
    try testing.expectEqual(template.ErrorCode.forbidden, diag.code());
    try testing.expectEqualStrings("include", diag.tagType().?);
    try testing.expectError(error.Rejected, template.renderRooted("x", null, ".zig-cache/tmp/cwist-zig-no-such-root", &diag));
    try testing.expectEqual(template.ErrorCode.invalid_argument, diag.code());
}

const user_schema = validation.schema(&.{
    .{ .name = "user_id", .kind = .int, .required = true, .aliases = &.{ "userId", "uid" } },
    .{ .name = "name", .kind = .string, .required = true },
    .{ .name = "active", .kind = .boolean, .aliases = &.{"is_active"} },
});

test "strict validation accepts matching data and lists the issues" {
    var result: validation.zod.Result = undefined;
    {
        const tree = try validation.zod.parse("{\"user_id\":7,\"name\":\"Ada\",\"active\":true}", user_schema, &result);
        defer tree.deinit();
        try testing.expect(result.valid());
        try testing.expectEqual(@as(usize, 0), result.count());
        try testing.expect(result.issue(0) == null);
        try testing.expectEqual(@as(?i64, 7), tree.value().get("user_id").?.int(i64));
        try testing.expect(validation.zod.validate(tree.value(), user_schema).valid());
    }
    // A string where an int is declared, and a missing required field.
    try testing.expectError(error.Rejected, validation.zod.parse("{\"user_id\":\"7\"}", user_schema, &result));
    try testing.expect(!result.valid());
    try testing.expectEqual(@as(usize, 2), result.count());
    var saw_user_id = false;
    var saw_name = false;
    var i: usize = 0;
    while (result.issue(i)) |issue| : (i += 1) {
        try testing.expect(issue.message.len > 0);
        if (std.mem.eql(u8, issue.field, "user_id")) saw_user_id = true;
        if (std.mem.eql(u8, issue.field, "name")) saw_name = true;
    }
    try testing.expect(saw_user_id and saw_name);
    try testing.expectError(error.Rejected, validation.zod.parse("not json", user_schema, null));
    try testing.expectError(error.InteriorNul, validation.zod.parse("{}\x00", user_schema, null));

    const wrong = try Json.parse("{\"user_id\":1,\"name\":5}");
    defer wrong.deinit();
    const checked = validation.zod.validate(wrong.value(), user_schema);
    try testing.expect(!checked.valid());
    try testing.expectEqualStrings("name", checked.issue(0).?.field);
}

const Recovery = struct {
    calls: u32 = 0,
    answer: ?[]const u8,

    fn recover(self: *Recovery, broken: [:0]const u8, out: *validation.heal.Recovered) bool {
        self.calls += 1;
        if (broken.len == 0) return false;
        const answer = self.answer orelse return false;
        out.append(answer[0 .. answer.len / 2]);
        out.append(answer[answer.len / 2 ..]);
        return true;
    }
};

test "JSON repair fixes syntax, aligns to a schema and calls a recovery function" {
    {
        var result = try validation.heal.run("{\"a\": 1,}", .{});
        defer result.deinit();
        try testing.expect(result.healed());
        try testing.expectEqual(@as(u8, 1), result.level());
        try testing.expect(result.confidence() > 0);
        try testing.expect(result.log().len > 0);
        const tree = try Json.parse(result.text().?);
        defer tree.deinit();
        try testing.expectEqual(@as(?i64, 1), tree.value().get("a").?.int(i64));
    }
    {
        var result = try validation.heal.run("{\"a\":1}", .{});
        defer result.deinit();
        try testing.expect(!result.healed());
        try testing.expectEqualStrings("{\"a\":1}", result.text().?);
    }
    {
        // An alias is renamed and a numeric string becomes a number.
        var result = try validation.heal.run("{\"userId\":\"42\",\"name\":\"Ada\"}", .{ .with = user_schema });
        defer result.deinit();
        const tree = try Json.parse(result.text().?);
        defer tree.deinit();
        try testing.expectEqual(@as(?i64, 42), tree.value().get("user_id").?.int(i64));
        try testing.expect(tree.value().get("userId") == null);
        try testing.expect(validation.zod.validate(tree.value(), user_schema).valid());
    }
    {
        const tree = try Json.parse("{\"uid\":\"3\",\"name\":\"x\",\"is_active\":\"true\"}");
        defer tree.deinit();
        // The log is written from the start of the buffer.
        var log: [256]u8 = @splat('x');
        try testing.expect(try validation.heal.alignSchema(tree, user_schema, &log) >= 2);
        try testing.expect(std.mem.indexOfScalar(u8, &log, 0).? > 0);
        try testing.expectEqual(@as(?i64, 3), tree.value().get("user_id").?.int(i64));
        try testing.expectEqual(@as(usize, 0), try validation.heal.alignSchema(tree, user_schema, null));
    }
    {
        var recovery: Recovery = .{ .answer = "{\"recovered\":true}" };
        var result = try validation.heal.runWith("<<< not json at all >>>", .{ .threshold = 0.5 }, &recovery, Recovery.recover);
        defer result.deinit();
        try testing.expectEqual(@as(u32, 1), recovery.calls);
        try testing.expectEqual(@as(u8, 3), result.level());
        try testing.expectEqualStrings("{\"recovered\":true}", result.text().?);
    }
    {
        // A recovery function that gives up: the repair fails cleanly.
        var recovery: Recovery = .{ .answer = null };
        var result = try validation.heal.runWith("<<< not json at all >>>", .{}, &recovery, Recovery.recover);
        defer result.deinit();
        try testing.expectEqual(@as(u32, 1), recovery.calls);
        try testing.expect(result.text() == null);
    }
    {
        // Valid input never reaches the recovery function.
        var recovery: Recovery = .{ .answer = "{}" };
        var result = try validation.heal.runWith("{\"a\":1}", .{}, &recovery, Recovery.recover);
        defer result.deinit();
        try testing.expectEqual(@as(u32, 0), recovery.calls);
    }
    try testing.expectError(error.InteriorNul, validation.heal.run("{}\x00", .{}));
    var overflow: validation.heal.Recovered = .{ .len = std.math.maxInt(usize) };
    overflow.append("a");
    try testing.expect(overflow.failed);
    var plus_one_overflow: validation.heal.Recovered = .{ .len = std.math.maxInt(usize) - 1 };
    plus_one_overflow.append("a");
    try testing.expect(plus_one_overflow.failed);
}

test "the strict database helpers use a schema" {
    const db = try cwist.Db.open(":memory:");
    defer db.close();
    try db.exec("CREATE TABLE users (user_id INTEGER, name TEXT, active INTEGER)");
    const cfg = validation.heal.config(.{ .with = user_schema });
    // Broken JSON with an aliased key is repaired, aligned and inserted.
    try db.insertHealed("users", "{\"uid\": 5, \"name\": \"Ada\",}", user_schema, &cfg);
    // A required field is missing: refused.
    try testing.expectError(error.Rejected, db.insertHealed("users", "{\"uid\": 6}", user_schema, &cfg));
    const rows = try db.query("SELECT user_id, name FROM users");
    defer rows.deinit();
    try testing.expectEqual(@as(usize, 1), rows.value().len());
    try testing.expectEqualStrings("Ada", rows.value().at(0).?.get("name").?.string().?);
    const strict = try db.queryStrict("SELECT user_id, name FROM users", user_schema);
    defer strict.deinit();
    try testing.expect(strict.value().len() <= 1);
}

const Signup = extern struct {
    name: [16]u8,
    email: [64]u8,
    age: i32,
    visits: u16,
    ratio: f64,
    weight: f32,
    admin: bool,
    code: [8]u8,
};

fn evenLength(value: []const u8) bool {
    return value.len % 2 == 0;
}

const SignupBind = validation.Bind(Signup, .{
    .name = &.{ .required, .{ .min_len = 2 }, .{ .max_len = 10 } },
    .email = &.{ .required, .email },
    .age = &.{ .{ .min = 18 }, .{ .max = 130 } },
});

const Coupon = extern struct { code: [8]u8 };
const CouponBind = validation.Bind(Coupon, .{
    .code = &.{ .{ .regex = "^[A-Z]{2}[0-9]{2}$" }, .{ .custom = &evenLength } },
});

fn request(comptime line: []const u8, comptime body: []const u8) !cwist.OwnedRequest {
    return cwist.OwnedRequest.parse(std.fmt.comptimePrint("{s} HTTP/1.1\r\nHost: h\r\nContent-Length: {d}\r\n\r\n{s}", .{ line, body.len, body }));
}

fn text(buf: []const u8) []const u8 {
    return buf[0 .. std.mem.indexOfScalar(u8, buf, 0) orelse buf.len];
}

test "binding fills an extern struct from JSON, a form and the query" {
    var result = validation.BindResult.init();
    {
        const owned = try request("POST /signup", "{\"name\":\"Ada\",\"email\":\"ada@example.com\",\"age\":36,\"visits\":9,\"ratio\":0.5,\"weight\":1.25,\"admin\":true}");
        defer owned.deinit();
        var out: Signup = std.mem.zeroes(Signup);
        try testing.expect(SignupBind.fromJson(owned.request(), &out, &result));
        try testing.expect(result.ok());
        try testing.expectEqualStrings("Ada", text(&out.name));
        try testing.expectEqualStrings("ada@example.com", text(&out.email));
        try testing.expectEqual(@as(i32, 36), out.age);
        try testing.expectEqual(@as(u16, 9), out.visits);
        try testing.expectEqual(@as(f64, 0.5), out.ratio);
        try testing.expectEqual(@as(f32, 1.25), out.weight);
        try testing.expect(out.admin);
    }
    {
        const owned = try request("POST /signup", "name=Grace&email=grace%40example.com&age=40&visits=2&ratio=1.5&weight=2&admin=false");
        defer owned.deinit();
        var out: Signup = std.mem.zeroes(Signup);
        try testing.expect(SignupBind.fromForm(owned.request(), &out, &result));
        try testing.expectEqualStrings("Grace", text(&out.name));
        try testing.expectEqualStrings("grace@example.com", text(&out.email));
        try testing.expectEqual(@as(i32, 40), out.age);
        try testing.expect(!out.admin);
    }
    {
        const owned = try request("GET /signup?name=Linus&email=l%40example.com&age=50&visits=70000", "");
        defer owned.deinit();
        var out: Signup = std.mem.zeroes(Signup);
        // 70000 does not fit the u16 field.
        try testing.expect(!SignupBind.fromQuery(owned.request(), &out, &result));
        try testing.expectEqualStrings("visits", result.issue(0).?.key);
    }
    {
        const owned = try request("GET /signup?name=Linus&email=l%40example.com&age=50", "");
        defer owned.deinit();
        var out: Signup = std.mem.zeroes(Signup);
        try testing.expect(SignupBind.fromQuery(owned.request(), &out, &result));
        try testing.expectEqualStrings("Linus", text(&out.name));
    }
}

test "regex and custom rules" {
    var result = validation.BindResult.init();
    var out: Coupon = std.mem.zeroes(Coupon);
    {
        const owned = try request("POST /c", "{\"code\":\"AB12\"}");
        defer owned.deinit();
        try testing.expect(CouponBind.fromJson(owned.request(), &out, &result));
        try testing.expectEqualStrings("AB12", text(&out.code));
    }
    {
        // Lower case does not match the pattern; the length is even.
        const owned = try request("POST /c", "{\"code\":\"ab12\"}");
        defer owned.deinit();
        try testing.expect(!CouponBind.fromJson(owned.request(), &out, &result));
        try testing.expectEqual(@as(usize, 1), result.count());
        try testing.expectEqualStrings("code", result.issue(0).?.key);
    }
    {
        // Rules other than `required` skip a field that is absent.
        const owned = try request("POST /c", "{}");
        defer owned.deinit();
        try testing.expect(CouponBind.fromJson(owned.request(), &out, &result));
        try testing.expectEqual(@as(usize, 0), result.count());
    }
}

test "a failed bind lists every issue and answers 400" {
    var result = validation.BindResult.init();
    const owned = try request("POST /signup", "{\"name\":\"A\",\"email\":\"nope\",\"age\":7}");
    defer owned.deinit();
    var out: Signup = std.mem.zeroes(Signup);
    try testing.expect(!SignupBind.fromJson(owned.request(), &out, &result));
    try testing.expect(!result.ok());
    try testing.expectEqual(@as(usize, 3), result.count());
    try testing.expect(result.issue(3) == null);

    var res = try cwist.OwnedResponse.init();
    defer res.deinit();
    result.writeErrorResponse(res.response());
    try testing.expectEqual(@as(u16, 400), res.response().status());
    try testing.expect(util.has(res.response().body(), "\"success\":false"));
    try testing.expect(util.has(res.response().body(), "\"field\":\"email\""));

    var res2 = try cwist.OwnedResponse.init();
    defer res2.deinit();
    try testing.expect(!SignupBind.fromJsonOr400(owned.request(), res2.response(), &out));
    try testing.expectEqual(@as(u16, 400), res2.response().status());
    try testing.expect(util.has(res2.response().body(), "\"field\":\"name\""));

    const query = try request("GET /signup?name=Ok&email=bad", "");
    defer query.deinit();
    var res3 = try cwist.OwnedResponse.init();
    defer res3.deinit();
    try testing.expect(!SignupBind.fromQueryOr400(query.request(), res3.response(), &out));
    try testing.expectEqual(@as(u16, 400), res3.response().status());

    const good = try request("GET /signup?name=Ok&email=ok%40example.com&age=20", "");
    defer good.deinit();
    var res4 = try cwist.OwnedResponse.init();
    defer res4.deinit();
    try testing.expect(SignupBind.fromQueryOr400(good.request(), res4.response(), &out));
    try testing.expectEqual(@as(u16, 200), res4.response().status());

    const body = try request("POST /signup", "{\"name\":\"Okay\",\"email\":\"ok@example.com\",\"age\":20}");
    defer body.deinit();
    try testing.expect(SignupBind.fromJsonOr400(body.request(), res4.response(), &out));
    // Malformed JSON is a failure, not a crash.
    const broken = try request("POST /signup", "{\"name\":");
    defer broken.deinit();
    try testing.expect(!SignupBind.fromJson(broken.request(), &out, &result));
}

const Holder = extern struct {
    title: ?*cwist.c.cwist_sstring,
    meta: ?*cwist.c.cJSON,
};
const HolderBind = validation.Bind(Holder, .{});

test "binding into a CWIST string and a JSON tree" {
    var result = validation.BindResult.init();
    const title = try cwist.SString.init();
    defer title.deinit();
    var out: Holder = .{ .title = title.raw, .meta = null };
    const owned = try request("POST /x", "{\"title\":\"hello\",\"meta\":{\"k\":[1,2]}}");
    defer owned.deinit();
    try testing.expect(HolderBind.fromJson(owned.request(), &out, &result));
    try testing.expectEqualStrings("hello", title.bytes());
    // The tree belongs to the caller.
    const meta = Json.take(out.meta) orelse return error.NoMeta;
    defer meta.deinit();
    try testing.expectEqual(@as(usize, 2), meta.value().get("k").?.len());
}

const ec256_private =
    \\-----BEGIN EC PRIVATE KEY-----
    \\MHcCAQEEIDC7BCqt+gWMBQEEX7581vxye5WCTZNUlp2OdYdHwbYSoAoGCCqGSM49
    \\AwEHoUQDQgAEQlZeTKbWplC+kWKJzbfp82Ig7o1N0Pdin5CkqfUEO+prdr/XnLjp
    \\vFFp2mMpAudMNv4Uw8BmpCLrUSeUF1jZKQ==
    \\-----END EC PRIVATE KEY-----
    \\
;
const ec256_public =
    \\-----BEGIN PUBLIC KEY-----
    \\MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEQlZeTKbWplC+kWKJzbfp82Ig7o1N
    \\0Pdin5CkqfUEO+prdr/XnLjpvFFp2mMpAudMNv4Uw8BmpCLrUSeUF1jZKQ==
    \\-----END PUBLIC KEY-----
    \\
;
const ed25519_private =
    \\-----BEGIN PRIVATE KEY-----
    \\MC4CAQAwBQYDK2VwBCIEIOg0tgwevnUolReLx+S+Kq+tiity9wj7HtCnqnU45TLD
    \\-----END PRIVATE KEY-----
    \\
;
const ed25519_public =
    \\-----BEGIN PUBLIC KEY-----
    \\MCowBQYDK2VwAyEAm1eSBuXZV0PVcazp/ZYocHlQfQJVEDOmhcRNj3X1sdI=
    \\-----END PUBLIC KEY-----
    \\
;

test "HS256 tokens: sign, verify, tamper, expire" {
    const token = try jwt.sign("{\"sub\":\"42\",\"role\":\"admin\"}", "s3cret", 60);
    defer token.deinit();
    try testing.expectEqual(@as(usize, 2), std.mem.count(u8, token.bytes(), "."));
    {
        const claims = try jwt.verify(token.bytes(), "s3cret");
        defer claims.deinit();
        try testing.expectEqualStrings("42", claims.get("sub").?);
        try testing.expectEqualStrings("admin", claims.get("role").?);
        // `get` reads string claims; `json` reads the whole payload.
        try testing.expect(claims.get("exp") == null);
        const payload = claims.json() orelse return error.NoPayload;
        try testing.expect(payload.get("exp").?.int(i64).? > 1_700_000_000);
        try testing.expect(payload.get("iat").?.int(i64).? > 1_700_000_000);
        try testing.expectEqualStrings("42", payload.get("sub").?.string().?);
        try testing.expect(claims.get("absent") == null);
        try testing.expect(claims.get("s\x00ub") == null);
    }
    try testing.expectError(error.Rejected, jwt.verify(token.bytes(), "other"));
    try testing.expectError(error.Rejected, jwt.verify("a.b.c", "s3cret"));
    try testing.expectError(error.Rejected, jwt.verify("garbage", "s3cret"));
    try testing.expectError(error.Rejected, jwt.sign("{}", "", 60));
    try testing.expectError(error.InteriorNul, jwt.sign("{}", "se\x00cret", 60));
    {
        var buf: [512]u8 = undefined;
        const tampered = try util.printZ(&buf, "{s}", .{token.bytes()});
        tampered[tampered.len - 2] = if (tampered[tampered.len - 2] == 'A') 'B' else 'A';
        try testing.expectError(error.Rejected, jwt.verify(tampered, "s3cret"));
    }
    // An expired token is refused, and accepted again within the leeway.
    const old = try jwt.sign("{\"sub\":\"1\",\"exp\":1000000000}", "s3cret", 0);
    defer old.deinit();
    try testing.expectError(error.Rejected, jwt.verify(old.bytes(), "s3cret"));
    try testing.expectError(error.Rejected, jwt.verifyWithLeeway(old.bytes(), "s3cret", 60));
    const fresh = try jwt.verifyWithLeeway(token.bytes(), "s3cret", 5);
    fresh.deinit();
}

test "ES256 and EdDSA tokens" {
    {
        const token = try jwt.signEs256("{\"sub\":\"es\"}", ec256_private, "key-1", 60);
        defer token.deinit();
        const claims = try jwt.verifyEs256(token.bytes(), ec256_public);
        defer claims.deinit();
        try testing.expectEqualStrings("es", claims.get("sub").?);
        const by_private = try jwt.verifyEs256(token.bytes(), ec256_private);
        by_private.deinit();
        // The algorithms are not interchangeable.
        try testing.expectError(error.Rejected, jwt.verifyEd25519(token.bytes(), ed25519_public));
        try testing.expectError(error.Rejected, jwt.verify(token.bytes(), ec256_public));
        try testing.expectError(error.Rejected, jwt.verifyEs256(token.bytes(), "not a key"));
        try testing.expectError(error.Rejected, jwt.signEs256("{}", ed25519_private, null, 60));
    }
    {
        const token = try jwt.signEd25519("{\"sub\":\"ed\"}", ed25519_private, null, 60);
        defer token.deinit();
        const claims = try jwt.verifyEd25519(token.bytes(), ed25519_public);
        defer claims.deinit();
        try testing.expectEqualStrings("ed", claims.get("sub").?);
        try testing.expectError(error.Rejected, jwt.verifyEs256(token.bytes(), ec256_public));
        try testing.expectError(error.Rejected, jwt.signEd25519("{}", "not a key", null, 60));
    }
}

test "tokens travel as chunks in any order" {
    const token = try jwt.sign("{\"sub\":\"chunky\"}", "s3cret", 60);
    defer token.deinit();
    const chunks = try jwt.split(token.bytes(), 16);
    defer chunks.deinit();
    try testing.expect(chunks.len > 2);
    try testing.expect(chunks.get(chunks.len) == null);
    {
        const joined = try chunks.join();
        defer joined.deinit();
        try testing.expectEqualStrings(token.bytes(), joined.bytes());
        const claims = try chunks.verify("s3cret");
        defer claims.deinit();
        try testing.expectEqualStrings("chunky", claims.get("sub").?);
        try testing.expectError(error.Rejected, chunks.verify("other"));
    }
    // The receiving side: reversed order, one duplicate.
    var parts: [64][]const u8 = undefined;
    var n: usize = 0;
    var i = chunks.len;
    while (i > 0) : (i -= 1) {
        parts[n] = chunks.get(i - 1).?;
        n += 1;
    }
    parts[n] = chunks.get(0).?;
    n += 1;
    {
        const joined = try jwt.joinReceived(parts[0..n]);
        defer joined.deinit();
        try testing.expectEqualStrings(token.bytes(), joined.bytes());
        const claims = try jwt.verifyReceived(parts[0..n], "s3cret");
        defer claims.deinit();
        try testing.expectEqualStrings("chunky", claims.get("sub").?);
    }
    // A missing chunk: no token.
    try testing.expectError(error.Rejected, jwt.joinReceived(parts[0 .. chunks.len - 1]));
    try testing.expectError(error.Rejected, jwt.verifyReceived(parts[0 .. chunks.len - 1], "s3cret"));
    try testing.expectError(error.BufferTooSmall, jwt.joinReceived(&.{}));
    try testing.expectError(error.Rejected, jwt.split(token.bytes(), 0));

    const signed = try jwt.signChunks("{\"sub\":\"direct\"}", "s3cret", 60, 32);
    defer signed.deinit();
    const claims = try signed.verify("s3cret");
    defer claims.deinit();
    try testing.expectEqualStrings("direct", claims.get("sub").?);
    try testing.expectError(error.Rejected, jwt.signChunks("{}", "", 60, 32));
}

fn whoami(_: void, req: cwist.Request, res: cwist.Response) !void {
    const claims = req.jwtClaims() orelse return error.NoClaims;
    const payload = claims.json() orelse return error.NoPayload;
    if (payload.get("level").?.int(i64) != 3) return error.WrongLevel;
    if (payload.get("roles").?.len() != 2) return error.WrongRoles;
    try res.setBody(claims.get("sub") orelse "?");
}

fn open(_: void, req: cwist.Request, res: cwist.Response) !void {
    try res.setBody(if (req.jwtClaims() == null) "anonymous" else "known");
}

test "a handler behind the JWT middleware reads the claims" {
    {
        var app = try cwist.App.init();
        defer app.deinit();
        try app.useBuiltinMiddleware(try cwist.middleware.jwtAuth("s3cret"));
        try app.get("/me", {}, whoami);
        const token = try jwt.sign("{\"sub\":\"ada\",\"level\":3,\"roles\":[\"a\",\"b\"]}", "s3cret", 60);
        defer token.deinit();
        var buf: [1024]u8 = undefined;
        const raw = try std.fmt.bufPrint(&buf, "GET /me HTTP/1.1\r\nHost: h\r\nAuthorization: Bearer {s}\r\n\r\n", .{token.bytes()});
        const answer = try app.dispatch(testing.allocator, raw);
        defer testing.allocator.free(answer);
        try testing.expect(std.mem.startsWith(u8, answer, "HTTP/1.1 200"));
        try testing.expect(std.mem.endsWith(u8, answer, "ada"));
        const denied = try app.dispatch(testing.allocator, "GET /me HTTP/1.1\r\nHost: h\r\n\r\n");
        defer testing.allocator.free(denied);
        try testing.expect(std.mem.startsWith(u8, denied, "HTTP/1.1 401"));
    }
    {
        // Without the middleware there are no claims.
        var app = try cwist.App.init();
        defer app.deinit();
        try app.get("/", {}, open);
        const answer = try app.dispatch(testing.allocator, "GET / HTTP/1.1\r\nHost: h\r\n\r\n");
        defer testing.allocator.free(answer);
        try testing.expect(std.mem.endsWith(u8, answer, "anonymous"));
    }
}

test "sequenced fragments reassemble out of order and report gaps" {
    var payload: [1000]u8 = undefined;
    for (&payload, 0..) |*b, i| b.* = @truncate(i * 7);
    var message = try seq.Message.split(&payload, 96);
    defer message.deinit();
    try testing.expectEqual(@as(usize, 11), message.count());
    try testing.expect(message.chunk(11) == null);
    try testing.expectError(error.Rejected, seq.Message.split(&payload, 0));

    const first = seq.Chunk.parse(message.chunk(0).?) orelse return error.Parse;
    try testing.expectEqual(@as(u16, 1), first.seqNo());
    try testing.expectEqual(@as(u16, 11), first.total());
    try testing.expectEqual(@as(u16, 96), first.chunkSize());
    try testing.expectEqualSlices(u8, payload[0..96], first.payload());
    try testing.expect(seq.Chunk.parse("short") == null);
    // A header built by hand matches the one split wrote.
    try testing.expectEqualSlices(u8, message.chunk(0).?[0..seq.header_size], &seq.buildHeader(1, 11, 96, 96));

    const assembler = try seq.Assembler.initLimited(4096);
    defer assembler.deinit();
    try testing.expect(!assembler.isComplete());
    try testing.expect(assembler.data() == null);
    var targets: [16]u16 = undefined;
    try testing.expectEqual(@as(usize, 0), assembler.recoveryTargets(&targets));
    // Reverse order, without chunks 3 and 7 (1-based), with a duplicate.
    var i: usize = message.count();
    while (i > 0) : (i -= 1) {
        if (i == 3 or i == 7) continue;
        try testing.expect(assembler.feed(seq.Chunk.parse(message.chunk(i - 1).?).?));
    }
    try testing.expect(assembler.feed(seq.Chunk.parse(message.chunk(0).?).?));
    try testing.expect(!assembler.isComplete());
    try testing.expectEqual(@as(usize, 2), assembler.recoveryTargets(&targets));
    try testing.expectEqualSlices(u16, &.{ 3, 7 }, targets[0..2]);
    // The count is reported even when the buffer is too small.
    try testing.expectEqual(@as(usize, 2), assembler.recoveryTargets(targets[0..1]));
    try testing.expect(assembler.feed(seq.Chunk.parse(message.chunk(2).?).?));
    try testing.expect(assembler.feed(seq.Chunk.parse(message.chunk(6).?).?));
    try testing.expect(assembler.isComplete());
    try testing.expectEqualSlices(u8, &payload, assembler.data().?);

    assembler.reset();
    try testing.expect(!assembler.isComplete());
    try testing.expect(assembler.data() == null);

    // A limited assembler refuses an uncompletable oversized message on the first chunk.
    const small = try seq.Assembler.initLimited(100);
    defer small.deinit();
    try testing.expect(!small.feed(first));
    try testing.expect(!small.feed(seq.Chunk.parse(message.chunk(1).?).?));
    const plain = try seq.Assembler.init();
    defer plain.deinit();
    try testing.expect(plain.feed(first));
}

test "authenticated fragments: tags, replay and completed messages" {
    const key: [seq_auth.key_size]u8 = @splat(0x11);
    const session: [seq_auth.session_id_size]u8 = @splat(0x22);
    const sender = try seq_auth.Context.init(&key, &session, 64);
    defer sender.deinit();
    const receiver = try seq_auth.Context.init(&key, &session, 64);
    defer receiver.deinit();
    try testing.expectError(error.Config, seq_auth.Context.init(&key, &session, 0));

    var message = try seq.Message.split("authenticated payload", 8);
    defer message.deinit();
    var message_id: seq_auth.MessageId = undefined;
    try seq_auth.random(&message_id);
    var other_id: seq_auth.MessageId = undefined;
    try seq_auth.random(&other_id);
    try testing.expect(!std.mem.eql(u8, &message_id, &other_id));

    const assembler = try seq.Assembler.initLimited(1024);
    defer assembler.deinit();
    var i: usize = 0;
    while (i < message.count()) : (i += 1) {
        var nonce: seq_auth.Nonce = undefined;
        try seq_auth.random(&nonce);
        const wire = try sender.wrap(&message_id, &nonce, message.chunk(i).?);
        defer wire.deinit();
        try testing.expectEqual(seq_auth.header_size + message.chunk(i).?.len - seq.header_size, wire.len);

        const got = receiver.unwrap(wire.bytes()) orelse return error.Unwrap;
        try testing.expectEqualSlices(u8, &message_id, &got.message_id);
        try testing.expectEqualSlices(u8, &nonce, &got.nonce);
        try testing.expect(assembler.feed(got.chunk));
        // The same bytes again: the nonce was used.
        try testing.expect(receiver.unwrap(wire.bytes()) == null);

        // One flipped bit breaks the tag.
        const damaged = try testing.allocator.dupe(u8, wire.bytes());
        defer testing.allocator.free(damaged);
        damaged[damaged.len - 1] ^= 1;
        try testing.expect(receiver.unwrap(damaged) == null);
    }
    try testing.expectEqualStrings("authenticated payload", assembler.data().?);

    // After the message is marked complete, a fresh fragment of it is
    // refused; another message id still passes.
    receiver.markComplete(&message_id);
    var nonce: seq_auth.Nonce = undefined;
    try seq_auth.random(&nonce);
    const late = try sender.wrap(&message_id, &nonce, message.chunk(0).?);
    defer late.deinit();
    try testing.expect(receiver.unwrap(late.bytes()) == null);
    try seq_auth.random(&nonce);
    const next = try sender.wrap(&other_id, &nonce, message.chunk(0).?);
    defer next.deinit();
    try testing.expect(receiver.unwrap(next.bytes()) != null);

    // Another session key does not verify; garbage is not a chunk.
    const wrong_key: [seq_auth.key_size]u8 = @splat(0x33);
    const stranger = try seq_auth.Context.init(&wrong_key, &session, 8);
    defer stranger.deinit();
    try seq_auth.random(&nonce);
    const foreign = try stranger.wrap(&other_id, &nonce, message.chunk(1).?);
    defer foreign.deinit();
    try testing.expect(receiver.unwrap(foreign.bytes()) == null);
    try testing.expect(receiver.unwrap("too short") == null);
    try testing.expectError(error.Rejected, sender.wrap(&message_id, &nonce, "not a chunk"));
}

test "SipHash depends on the key and the data" {
    const key: cwist.siphash.Key = .{ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
    // The reference vector of SipHash-2-4 for an empty input.
    try testing.expectEqual(@as(u64, 0x726fdb47dd0e0e31), cwist.siphash.hash("", &key));
    try testing.expectEqual(cwist.siphash.hash("abc", &key), cwist.siphash.hash("abc", &key));
    try testing.expect(cwist.siphash.hash("abc", &key) != cwist.siphash.hash("abd", &key));
    const a = cwist.siphash.generateKey();
    const b = cwist.siphash.generateKey();
    try testing.expect(!std.mem.eql(u8, &a, &b));
    try testing.expect(cwist.siphash.hash("abc", &a) != cwist.siphash.hash("abc", &b));
}

test "the internal log level and memory headroom" {
    const log = cwist.sys.log;
    const before = log.level();
    defer log.setLevel(before);
    log.setLevel(.err);
    try testing.expectEqual(log.Level.err, log.level());
    // Below the level and with logging off, nothing is written.
    log.write(.debug, "hidden");
    log.setLevel(.none);
    log.write(.err, "hidden");
    {
        const capture = try util.Capture.begin(2);
        log.setLevel(.warn);
        log.write(.warn, "100% visible %s");
        log.write(.info, "below the level");
        var cbuf: [512]u8 = undefined;
        const out = capture.end(&cbuf);
        try testing.expect(util.has(out, "100% visible %s"));
        try testing.expect(!util.has(out, "below the level"));
    }
    log.setLevel(.none);
    log.initFromEnv();

    const available = cwist.sys.availableRam();
    try testing.expect(available > 0);
    try testing.expect(!cwist.sys.isRamCritical(1));
    try testing.expect(cwist.sys.isRamCritical(std.math.maxInt(u64)));
}

const Tally = struct {
    ran: std.atomic.Value(u32) = .init(0),

    fn job(self: *Tally) void {
        _ = self.ran.fetchAdd(1, .release);
    }
};

fn runQueue(queue: cwist.sys.IoQueue) void {
    queue.run();
}

test "the platform job queue runs submitted jobs until stopped" {
    var tally: Tally = .{};
    const queue = try cwist.sys.IoQueue.init(16);
    const runner = try std.Thread.spawn(.{}, runQueue, .{queue});
    try queue.submit(&tally, Tally.job);
    try queue.submit(&tally, Tally.job);
    var tries: u32 = 0;
    while (tally.ran.load(.acquire) < 2 and tries < 500) : (tries += 1) _ = usleep(10 * 1000);
    queue.stop();
    runner.join();
    queue.deinit();
    try testing.expectEqual(@as(u32, 2), tally.ran.load(.acquire));
}
