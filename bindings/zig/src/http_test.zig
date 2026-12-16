//! In-memory tests for the HTTP core wrappers (work package 1).

const std = @import("std");
const cwist = @import("cwist.zig");
const util = @import("util_test.zig");

const testing = std.testing;
const App = cwist.App;
const Request = cwist.Request;
const Response = cwist.Response;
const testRequest = util.testRequest;
const bodyOf = util.bodyOf;
const has = util.has;

test "http wrappers compile" {
    util.refAll(.{
        cwist.SString,   cwist.Arena,       cwist.QueryMap,      cwist.Cookies,
        cwist.Multipart, cwist.JsonBuilder, cwist.HeaderList,    cwist.OwnedRequest,
        cwist.SseStream, cwist.Element,     cwist.Request,       cwist.Response,
        cwist.http,      cwist.html,        cwist.OwnedResponse,
    });
}

test "SString edits, compares and copies" {
    const s = try cwist.SString.initFrom("  hello ");
    defer s.deinit();
    try testing.expectEqual(@as(usize, 8), s.len());
    try s.trim();
    try testing.expectEqualStrings("hello", s.bytes());
    try s.append(", w");
    try s.appendZ("orld");
    try testing.expectEqualStrings("hello, world", s.bytes());
    try testing.expectEqual(std.math.Order.eq, s.compareZ("hello, world"));
    try testing.expectEqual(std.math.Order.lt, s.compareZ("z"));

    const other = try cwist.SString.init();
    defer other.deinit();
    try other.assignZ("<b>");
    try s.appendString(other);
    try s.appendStringEscaped(other);
    try s.appendEscaped("&");
    try testing.expectEqualStrings("hello, world<b>&lt;b&gt;&amp;", s.bytes());
    try testing.expect(s.compare(other) != .eq);

    try other.copyFrom(s);
    try testing.expectEqual(std.math.Order.eq, s.compare(other));

    var buf: [64]u8 = undefined;
    try testing.expectEqualStrings("hello, world<b>&lt;b&gt;&amp;", try s.copyTo(&buf));
    try testing.expectEqualStrings("world<b>&lt;b&gt;&amp;", try s.tail(7, &buf));
    var small: [4]u8 = undefined;
    try testing.expectError(error.BufferTooSmall, s.copyTo(&small));
    try testing.expectError(error.BufferTooSmall, s.tail(0, &small));
    try testing.expectError(error.Rejected, s.tail(500, &buf));

    const sub = s.substr(7, 5) orelse return error.NoSubstr;
    defer sub.deinit();
    try testing.expectEqualStrings("world", sub.bytes());
    try testing.expect(s.substr(500, 1) == null);

    try other.assign("  left");
    try other.trimLeft();
    try testing.expectEqualStrings("left", other.bytes());
    try other.assign("right  ");
    try other.trimRight();
    try testing.expectEqualStrings("right", other.bytes());

    // Shrinking needs the truncate flag.
    try testing.expectError(error.Rejected, other.resize(2, false));
    try other.resize(2, true);
    try testing.expectEqualStrings("ri", other.bytes());
    try testing.expectError(error.InteriorNul, other.assignZ("a\x00b"));
}

test "SString borrows, adopts and initializes in place" {
    const s = try cwist.SString.init();
    defer s.deinit();
    try s.borrow("static text");
    try testing.expectEqualStrings("static text", s.bytes());
    // The first change detaches the borrowed text.
    try s.append("!");
    try testing.expectEqualStrings("static text!", s.bytes());

    const encoded = try cwist.http.cookieEncode("a b");
    try s.adopt(encoded);
    try testing.expectEqualStrings("a%20b", s.bytes());

    const region = try cwist.http.cookieEncode("xx-yy-zz");
    try s.adoptRegion(region, 3, 5);
    try testing.expectEqualStrings("yy-zz", s.bytes());
    const bad = try cwist.http.cookieEncode("short");
    try testing.expectError(error.Rejected, s.adoptRegion(bad, 4, 9));

    var storage: cwist.c.cwist_sstring = undefined;
    const plain = try cwist.SString.initInPlace(&storage, false);
    try plain.assign("in place");
    try testing.expectEqualStrings("in place", plain.bytes());
    plain.deinit();
    var esc_storage: cwist.c.cwist_sstring = undefined;
    const esc = try cwist.SString.initInPlace(&esc_storage, true);
    defer esc.deinit();
    try esc.assign("x");
    try testing.expectEqualStrings("x", esc.bytes());

    const v = cwist.SString.view(s.raw);
    try testing.expectEqualStrings("yy-zz", v.bytes());
}

const Collect = struct {
    buf: [128]u8 = undefined,
    len: usize = 0,
    n: usize = 0,

    fn visit(self: *Collect, key: []const u8, value: []const u8) void {
        self.n += 1;
        const out = std.fmt.bufPrint(self.buf[self.len..], "{s}={s};", .{ key, value }) catch return;
        self.len += out.len;
    }
};

test "QueryMap parses, edits and walks; arena maps" {
    const map = try cwist.QueryMap.init();
    defer map.deinit();
    try map.parse("a=1&b=two%20words");
    try testing.expectEqualStrings("1", map.get("a").?);
    try testing.expectEqualStrings("two words", map.get("b").?);
    try testing.expectEqual(@as(usize, 2), map.count());
    try testing.expect(map.get("missing") == null);
    try testing.expect(map.get("a\x00x") == null);

    try map.set("c", "3");
    map.delete("a");
    try testing.expect(map.get("a") == null);
    var seen: Collect = .{};
    map.each(&seen, Collect.visit);
    try testing.expectEqual(@as(usize, 2), seen.n);
    try testing.expect(has(seen.buf[0..seen.len], "c=3;"));

    // An encoded NUL is refused by the checked parser.
    try testing.expectError(error.Rejected, map.parse("x=%00"));
    try testing.expectError(error.InteriorNul, map.set("k\x00", "v"));
    try map.parseLossy("d=4");
    try testing.expectEqualStrings("4", map.get("d").?);
    map.clear();
    try testing.expectEqual(@as(usize, 0), map.count());

    const arena = try cwist.Arena.init(0);
    defer arena.deinit();
    const chunk = arena.alloc(64) orelse return error.ArenaFull;
    try testing.expect(arena.owns(chunk.ptr));
    var outside: u8 = 0;
    try testing.expect(!arena.owns(&outside));
    const amap = try cwist.QueryMap.initInArena(arena);
    defer amap.deinit();
    try amap.set("k", "v");
    try testing.expectEqualStrings("v", amap.get("k").?);

    var ares = try cwist.OwnedResponse.initInArena(arena);
    defer ares.deinit();
    try ares.response().setBody("arena response");
    try testing.expectEqualStrings("arena response", ares.response().body());
}

test "cookies parse, encode and decode" {
    const jar = try cwist.Cookies.parse("sid=abc%20def; theme=dark; sid=second");
    defer jar.deinit();
    try testing.expectEqualStrings("abc def", jar.get("sid").?);
    try testing.expectEqualStrings("dark", jar.get("theme").?);
    try testing.expect(jar.get("none") == null);

    const empty = try cwist.Cookies.parse(null);
    defer empty.deinit();
    try testing.expect(empty.get("sid") == null);

    const enc = try cwist.http.cookieEncode("a b;c");
    defer enc.deinit();
    try testing.expectEqualStrings("a%20b%3Bc", enc.bytes());
    var buf: [32]u8 = undefined;
    try testing.expectEqualStrings("a b;c", try cwist.http.cookieDecode("a%20b%3Bc", &buf));
    var tiny: [2]u8 = undefined;
    try testing.expectError(error.Rejected, cwist.http.cookieDecode("abcdef", &tiny));
    try testing.expectError(error.Rejected, cwist.http.cookieDecode("a%00b", &buf));
    try testing.expectError(error.InteriorNul, cwist.http.cookieEncode("a\x00b"));
}

fn cookieHandler(_: void, req: Request, res: Response) !void {
    const jar = try req.cookies();
    defer jar.deinit();
    try res.setCookie("seen", jar.get("sid") orelse "none", .{
        .path = "/app",
        .domain = "example.com",
        .max_age_seconds = 60,
        .http_only = true,
        .secure = true,
        .same_site = .lax,
    });
    try res.deleteCookie("old");
    try res.deleteCookieWith("scoped", .{ .path = "/app", .secure = true });
    try testing.expectError(error.InteriorNul, res.setCookie("a\x00b", "v", .{}));
    try res.setBody("ok");
}

test "cookies on a request and a response" {
    var app = try App.init();
    defer app.deinit();
    try app.get("/c", {}, cookieHandler);
    const out = try app.dispatch(testing.allocator, testRequest("GET /c", "Cookie: sid=s1\r\n", ""));
    defer testing.allocator.free(out);
    try testing.expect(std.mem.startsWith(u8, out, "HTTP/1.1 200"));
    try testing.expect(has(out, "Set-Cookie: seen=s1"));
    try testing.expect(has(out, "Path=/app"));
    try testing.expect(has(out, "Domain=example.com"));
    try testing.expect(has(out, "Max-Age=60"));
    try testing.expect(has(out, "HttpOnly"));
    try testing.expect(has(out, "SameSite=Lax"));
    try testing.expect(has(out, "Set-Cookie: old="));
    try testing.expect(has(out, "Set-Cookie: scoped="));
}

const multipart_body = "--XB\r\nContent-Disposition: form-data; name=\"title\"\r\n\r\nhello\r\n" ++
    "--XB\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a.bin\"\r\n" ++
    "Content-Type: application/octet-stream\r\n\r\n\x00\x01\x02\r\n--XB--\r\n";

fn multipartHandler(_: void, req: Request, res: Response) !void {
    const form = try req.multipart();
    defer form.deinit();
    var it = form.fields();
    var buf: [128]u8 = undefined;
    var len: usize = 0;
    while (it.next()) |f| {
        const part = try std.fmt.bufPrint(buf[len..], "{s}:{s}:{d};", .{ f.name, f.filename orelse "-", f.data.len });
        len += part.len;
    }
    try res.setBody(buf[0..len]);
}

test "multipart bodies" {
    const form = try cwist.Multipart.parse(multipart_body, "XB");
    defer form.deinit();
    var it = form.fields();
    const title = it.next().?;
    try testing.expectEqualStrings("title", title.name);
    try testing.expect(title.filename == null);
    try testing.expectEqualStrings("hello", title.data);
    const file = it.next().?;
    try testing.expectEqualStrings("a.bin", file.filename.?);
    try testing.expectEqualStrings("application/octet-stream", file.content_type.?);
    try testing.expectEqualSlices(u8, &.{ 0, 1, 2 }, file.data);
    try testing.expect(it.next() == null);

    const b = cwist.Multipart.boundary("multipart/form-data; boundary=XB") orelse return error.NoBoundary;
    defer b.deinit();
    try testing.expectEqualStrings("XB", b.bytes());
    try testing.expect(cwist.Multipart.boundary("text/plain") == null);
    try testing.expectError(error.Rejected, cwist.Multipart.parse("garbage", "XB"));

    var app = try App.init();
    defer app.deinit();
    try app.post("/up", {}, multipartHandler);
    const out = try app.dispatch(testing.allocator, testRequest("POST /up", "Content-Type: multipart/form-data; boundary=XB\r\n", multipart_body));
    defer testing.allocator.free(out);
    try testing.expectEqualStrings("title:-:5;file:a.bin:3;", bodyOf(out));
    // No boundary: the handler's error becomes a 500.
    const bad = try app.dispatch(testing.allocator, testRequest("POST /up", "Content-Type: text/plain\r\n", "x"));
    defer testing.allocator.free(bad);
    try testing.expect(std.mem.startsWith(u8, bad, "HTTP/1.1 500"));
}

test "JsonBuilder builds nested documents" {
    const jb = try cwist.JsonBuilder.init();
    defer jb.deinit();
    try jb.beginObject(null);
    try jb.addString("message", "say \"hi\"");
    try jb.addInt("code", 200);
    try jb.addBool("ok", true);
    try jb.addNull("next");
    try jb.beginObject("user");
    try jb.addString("name", "alice");
    jb.endObject();
    try jb.beginArray("tags");
    try jb.addString(null, "a");
    try jb.addInt(null, 2);
    jb.endArray();
    jb.endObject();
    try testing.expectEqualStrings(
        "{\"message\":\"say \\\"hi\\\"\",\"code\":200,\"ok\":true,\"next\":null,\"user\":{\"name\":\"alice\"},\"tags\":[\"a\",2]}",
        jb.raw().?,
    );
    try testing.expectError(error.InteriorNul, jb.addString("k", "a\x00b"));
}

test "HeaderList adds, finds and removes" {
    var list: cwist.HeaderList = .{};
    defer list.deinit();
    try list.add("X-A", "1");
    try list.add("X-B", "2");
    try list.add("x-a", "3");
    try testing.expect(list.get("x-b") != null);
    try testing.expectEqual(@as(usize, 2), list.remove("X-A"));
    try testing.expect(list.get("X-A") == null);
    try testing.expectError(error.Header, list.add("X-C", "a\r\nb"));
    try testing.expectError(error.InteriorNul, list.add("X\x00", "v"));
    try testing.expectEqual(@as(usize, 0), list.remove("nope"));
}

test "OwnedRequest parses requests for the accessors" {
    const owned = try cwist.OwnedRequest.parse("POST /items/9?x=1&y=2 HTTP/1.1\r\nHost: h\r\nX-K: v\r\nContent-Length: 3\r\n\r\na\x00b");
    defer owned.deinit();
    const req = owned.request();
    try testing.expectEqual(cwist.Method.post, req.method());
    try testing.expectEqualStrings("/items/9", req.path());
    try testing.expectEqualSlices(u8, "a\x00b", req.body());
    try testing.expectEqualStrings("v", req.header("x-k").?);
    try testing.expect(req.header("x\x00k") == null);
    try testing.expectEqualStrings("2", req.query("y").?);
    try testing.expectEqualStrings("1", req.queryParams().?.get("x").?);
    try testing.expect(req.param("id") == null);
    try testing.expect(req.clientIp() == null);
    try testing.expect(!req.wantsFragment());
    try testing.expect(req.fragmentTarget() == null);

    const text = try cwist.OwnedRequest.parseZ("GET /z HTTP/1.1\r\nHost: h\r\n\r\n");
    defer text.deinit();
    try testing.expectEqualStrings("/z", text.request().path());
    try testing.expectError(error.Rejected, cwist.OwnedRequest.parse("nonsense"));

    const empty = try cwist.OwnedRequest.init();
    defer empty.deinit();
    try testing.expectEqualStrings("", empty.request().body());
}

fn paramsHandler(_: void, req: Request, res: Response) !void {
    const params = req.pathParams() orelse return error.NoParams;
    try res.setBody(params.get("id") orelse "?");
}

const Released = struct {
    count: u32 = 0,
    fn release(self: *Released, bytes: []const u8) void {
        if (bytes.len == 7) self.count += 1;
    }
};

var managed_state: Released = .{};

fn responseHandler(_: void, _: Request, res: Response) !void {
    res.setStatus(203);
    try testing.expectEqual(@as(u16, 203), res.status());
    try res.setBody("first");
    try testing.expectEqualStrings("first", res.body());
    try res.addHeader("X-One", "1");
    try res.addHeader("X-Two", "2");
    try testing.expectEqualStrings("1", res.header("x-one").?);
    try testing.expectEqual(@as(usize, 1), res.removeHeader("X-Two"));
    try testing.expect(res.header("X-Two") == null);
    try testing.expectError(error.InteriorNul, res.addHeader("X\x00Y", "v"));
    res.addSecurityHeaders();
    res.addHsts();
    try res.setAltSvc("h3=\":443\"");
    try res.setBodyStatic("static!");
    try testing.expectEqualStrings("static!", res.body());
    try res.setBodyManaged("managed", &managed_state, Released.release);
    try testing.expectEqualStrings("managed", res.body());
}

test "response accessors, headers and zero-copy bodies" {
    var app = try App.init();
    defer app.deinit();
    try app.get("/r", {}, responseHandler);
    try app.get("/p/:id", {}, paramsHandler);
    managed_state = .{};
    const out = try app.dispatch(testing.allocator, testRequest("GET /r", "", ""));
    defer testing.allocator.free(out);
    try testing.expect(std.mem.startsWith(u8, out, "HTTP/1.1 203"));
    try testing.expectEqualStrings("managed", bodyOf(out));
    try testing.expect(util.hasHeader(out, "X-One: 1\r\n"));
    try testing.expect(!util.hasHeader(out, "X-Two"));
    try testing.expect(util.hasHeader(out, "Strict-Transport-Security"));
    try testing.expect(util.hasHeader(out, "X-Frame-Options"));
    try testing.expect(util.hasHeader(out, "Alt-Svc: h3=\":443\""));
    // The managed body was released exactly once, after serialization.
    try testing.expectEqual(@as(u32, 1), managed_state.count);

    const p = try app.dispatch(testing.allocator, testRequest("GET /p/77", "", ""));
    defer testing.allocator.free(p);
    try testing.expectEqualStrings("77", bodyOf(p));
}

test "a managed body is released when it is replaced" {
    var owned = try cwist.OwnedResponse.init();
    defer owned.deinit();
    var state: Released = .{};
    const res = owned.response();
    try res.setBodyManaged("managed", &state, Released.release);
    try testing.expectEqual(@as(u32, 0), state.count);
    try res.setBody("copy");
    try testing.expectEqual(@as(u32, 1), state.count);
    try testing.expectEqualStrings("copy", res.body());
}

test "OwnedResponse serializes and stringifies" {
    var owned = try cwist.OwnedResponse.init();
    defer owned.deinit();
    owned.setStatus(201);
    try owned.addHeader("X-Kind", "owned");
    try owned.setBody("payload");
    const res = owned.response();
    const wire = try res.serialize(testing.allocator);
    defer testing.allocator.free(wire);
    try testing.expect(std.mem.startsWith(u8, wire, "HTTP/1.1 201"));
    try testing.expect(has(wire, "X-Kind: owned\r\n"));
    try testing.expectEqualStrings("payload", bodyOf(wire));
    var head_buf: [512]u8 = undefined;
    const head = try res.serializeHead(&head_buf);
    try testing.expect(std.mem.startsWith(u8, head, "HTTP/1.1 201"));
    try testing.expect(!has(head, "payload"));
    var tiny: [8]u8 = undefined;
    try testing.expectError(error.BufferTooSmall, res.serializeHead(&tiny));
    const text = try res.stringify();
    defer text.deinit();
    try testing.expect(has(text.bytes(), "payload"));
    try testing.expectError(error.InteriorNul, owned.addHeader("X", "a\x00b"));
}

fn chunkedHandler(_: void, _: Request, res: Response) !void {
    try res.setBody("discarded");
    try res.streamBegin();
    try res.streamWrite("one,");
    try res.streamWrite("two");
    try res.streamEnd();
    try testing.expectError(error.Closed, res.streamWrite("late"));
}

fn sseHandler(_: void, _: Request, res: Response) !void {
    try res.sseInit();
    try res.sseComment("hello");
    try res.sseData("tick", "1");
    try res.sseEvent(.{ .event = "tock", .id = "7", .retry_ms = 1500, .data = "2" });
    try res.sseEvent(.{ .data = "plain" });
}

fn sseStreamHandler(_: void, req: Request, res: Response) !void {
    // A live stream needs a socket; in-memory dispatch has none.
    if (cwist.SseStream.open(req)) |stream| {
        stream.close();
        return error.UnexpectedStream;
    }
    try res.setBody("no live stream");
}

test "chunked producer and buffered SSE responses" {
    var app = try App.init();
    defer app.deinit();
    try app.get("/chunks", {}, chunkedHandler);
    try app.get("/sse", {}, sseHandler);
    try app.get("/live", {}, sseStreamHandler);

    const chunks = try app.dispatch(testing.allocator, testRequest("GET /chunks", "", ""));
    defer testing.allocator.free(chunks);
    try testing.expect(std.mem.startsWith(u8, chunks, "HTTP/1.1 200"));
    try testing.expect(util.hasHeader(chunks, "Transfer-Encoding: chunked"));
    try testing.expectEqualStrings("4\r\none,\r\n3\r\ntwo\r\n0\r\n\r\n", bodyOf(chunks));

    const sse = try app.dispatch(testing.allocator, testRequest("GET /sse", "", ""));
    defer testing.allocator.free(sse);
    try testing.expect(util.hasHeader(sse, "Content-Type: text/event-stream"));
    try testing.expect(has(sse, ": hello\n"));
    try testing.expect(has(sse, "event: tick\ndata: 1\n\n"));
    try testing.expect(has(sse, "event: tock\n"));
    try testing.expect(has(sse, "id: 7\n"));
    try testing.expect(has(sse, "retry: 1500\n"));
    try testing.expect(has(sse, "data: plain\n\n"));

    const live = try app.dispatch(testing.allocator, testRequest("GET /live", "", ""));
    defer testing.allocator.free(live);
    try testing.expectEqualStrings("no live stream", bodyOf(live));
}

const LayoutProps = struct { title: [:0]const u8 };

fn renderLayout(props: ?*const LayoutProps, children: cwist.html.Children) !cwist.Element {
    const page = try cwist.Element.init("html");
    errdefer page.deinit();
    const head = try cwist.Element.initText("title", if (props) |p| p.title else "untitled");
    page.child(head);
    const body = try cwist.Element.init("body");
    page.child(body);
    children.appendTo(body);
    return page;
}

fn renderFailing(_: ?*const LayoutProps, children: cwist.html.Children) !cwist.Element {
    // Children that are not taken are destroyed by the wrapper.
    _ = children.len();
    return error.RenderFailed;
}

test "elements render and components compose" {
    const div = try cwist.Element.init("div");
    try div.id("main");
    try div.class("card");
    try div.attr("data-k", "a\"b");
    const p = try cwist.Element.initText("p", "1 < 2");
    div.child(p);
    const out = try div.render();
    defer out.deinit();
    try testing.expect(has(out.bytes(), "<div"));
    try testing.expect(has(out.bytes(), "id=\"main\""));
    try testing.expect(has(out.bytes(), "class=\"card\""));
    try testing.expect(has(out.bytes(), "<p>1 &lt; 2</p>"));
    try testing.expectError(error.InteriorNul, div.attr("k", "a\x00"));

    const layout = try cwist.Component(LayoutProps).init("layout", renderLayout);
    defer layout.deinit();
    try testing.expectEqualStrings("layout", layout.name());
    const props: LayoutProps = .{ .title = "Home" };
    const page = try layout.instantiate(&props, &.{div});
    defer page.deinit();
    const html = try page.render();
    defer html.deinit();
    try testing.expect(has(html.bytes(), "<title>Home</title>"));
    try testing.expect(has(html.bytes(), "<body><div"));

    // A failing render function gives an error and leaks nothing.
    const failing = try cwist.Component(LayoutProps).init("failing", renderFailing);
    defer failing.deinit();
    const orphan = try cwist.Element.init("span");
    try testing.expectError(error.Rejected, failing.instantiate(null, &.{orphan}));
}

var view_layout: ?cwist.Component(LayoutProps) = null;
const view_props: LayoutProps = .{ .title = "View" };

fn viewHandler(_: void, req: Request, res: Response) !void {
    const content = try cwist.Element.initText("main", "content");
    try content.id("content");
    try res.setView(req, content, view_layout.?, &view_props);
    const badge = try cwist.Element.initText("span", "3");
    try badge.id("badge");
    try res.addOob(req, badge);
    // An out-of-band element needs an id.
    const anonymous = try cwist.Element.init("span");
    try testing.expectError(error.Body, res.addOob(req, anonymous));
}

fn htmlHandler(_: void, req: Request, res: Response) !void {
    if (std.mem.eql(u8, req.path(), "/go")) return res.htmlRedirect(req, "/next");
    if (std.mem.eql(u8, req.path(), "/bare")) {
        const content = try cwist.Element.initText("p", "bare");
        return res.setView(req, content, null, null);
    }
    const root = try cwist.Element.initText("p", "doc");
    try res.setHtml(root, true);
}

test "html responses: pages, fragments, out-of-band and redirects" {
    view_layout = try cwist.Component(LayoutProps).init("view-layout", renderLayout);
    defer view_layout.?.deinit();
    var app = try App.init();
    defer app.deinit();
    try app.get("/view", {}, viewHandler);
    try app.get("/doc", {}, htmlHandler);
    try app.get("/go", {}, htmlHandler);
    try app.get("/bare", {}, htmlHandler);

    const page = try app.dispatch(testing.allocator, testRequest("GET /view", "", ""));
    defer testing.allocator.free(page);
    try testing.expect(has(page, "<!DOCTYPE html>"));
    try testing.expect(has(page, "<title>View</title>"));
    try testing.expect(has(page, "content</main>"));
    try testing.expect(!has(page, "badge"));
    try testing.expect(util.hasHeader(page, "Vary: HX-Request"));

    const frag = try app.dispatch(testing.allocator, testRequest("GET /view", "HX-Request: true\r\nHX-Target: content\r\n", ""));
    defer testing.allocator.free(frag);
    try testing.expect(!has(frag, "<!DOCTYPE html>"));
    try testing.expect(has(frag, "content</main>"));
    try testing.expect(has(frag, "hx-swap-oob=\"true\""));

    const doc = try app.dispatch(testing.allocator, testRequest("GET /doc", "", ""));
    defer testing.allocator.free(doc);
    try testing.expect(util.hasHeader(doc, "Content-Type: text/html"));
    try testing.expectEqualStrings("<!DOCTYPE html><p>doc</p>", bodyOf(doc));

    const bare = try app.dispatch(testing.allocator, testRequest("GET /bare", "", ""));
    defer testing.allocator.free(bare);
    try testing.expect(has(bare, "<p>bare</p>"));

    const plain = try app.dispatch(testing.allocator, testRequest("GET /go", "", ""));
    defer testing.allocator.free(plain);
    try testing.expect(std.mem.startsWith(u8, plain, "HTTP/1.1 303"));
    try testing.expect(util.hasHeader(plain, "Location: /next"));
    const htmx = try app.dispatch(testing.allocator, testRequest("GET /go", "HX-Request: true\r\n", ""));
    defer testing.allocator.free(htmx);
    try testing.expect(std.mem.startsWith(u8, htmx, "HTTP/1.1 200"));
    try testing.expect(util.hasHeader(htmx, "HX-Redirect: /next"));
}

fn fragmentHandler(_: void, req: Request, res: Response) !void {
    var buf: [64]u8 = undefined;
    try res.setBody(try std.fmt.bufPrint(&buf, "{}:{s}", .{ req.wantsFragment(), req.fragmentTarget() orelse "-" }));
}

test "fragment requests are recognised" {
    var app = try App.init();
    defer app.deinit();
    try app.get("/f", {}, fragmentHandler);
    const no = try app.dispatch(testing.allocator, testRequest("GET /f", "", ""));
    defer testing.allocator.free(no);
    try testing.expectEqualStrings("false:-", bodyOf(no));
    const yes = try app.dispatch(testing.allocator, testRequest("GET /f", "HX-Request: true\r\nHX-Target: list\r\n", ""));
    defer testing.allocator.free(yes);
    try testing.expectEqualStrings("true:list", bodyOf(yes));
}

test "status reasons, dates, methods and server counters" {
    try testing.expectEqualStrings("Not Found", cwist.http.statusReason(404).?);
    try testing.expect(cwist.http.statusReason(799) == null);

    var buf: [40]u8 = undefined;
    const date = try cwist.http.formatDate(784111777, &buf);
    try testing.expectEqualStrings("Sun, 06 Nov 1994 08:49:37 GMT", date);
    try testing.expectEqual(@as(?i64, 784111777), cwist.http.parseDate("Sun, 06 Nov 1994 08:49:37 GMT"));
    try testing.expect(cwist.http.parseDate("not a date") == null);
    var short: [8]u8 = undefined;
    try testing.expectError(error.BufferTooSmall, cwist.http.formatDate(0, &short));

    try testing.expectEqualStrings("PATCH", cwist.http.methodName(.patch));
    try testing.expectEqual(cwist.Method.delete, cwist.http.parseMethod("DELETE"));
    try testing.expectEqual(cwist.Method.options, cwist.http.parseMethodZ("OPTIONS"));
    try testing.expectEqual(cwist.Method.unknown, cwist.http.parseMethod("BREW"));

    const stats = cwist.http.serverStats();
    try testing.expect(stats.inflight >= 0);
    try testing.expect(stats.continuations_shed >= 0);
    try testing.expect(!stats.tcp_cork);
}
