/**
 * Work package 6 over real sockets: HTML responses from element trees and
 * components, templates, request binding, and JWT claims behind the JWT
 * middleware.
 */
module t_util;

import app;
import cwist;

import core.lifetime : move;
import std.algorithm.searching : canFind, startsWith;
import std.conv : to;
import std.json : parseJSON;
import std.stdio : writeln;

struct NewUser
{
    @Required @Email string email;
    @Min(18) int age;
    @Key("display_name") @Required @MaxLen(12) string name;
}

struct Paging
{
    @Required @Min(1) uint page;
}

string post(ushort port, string path, string contentType, string content, string extra = "")
{
    return rawRequest(port, "POST " ~ path ~ " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Type: "
            ~ contentType ~ "\r\nContent-Length: " ~ content.length.to!string ~ "\r\n" ~ extra ~ "\r\n" ~ content);
}

void testHtmlAndBinding()
{
    enum secret = "0123456789abcdef0123456789abcdef";
    auto layout = Component.create("layout", (const(void)* props, Element[] children) {
        auto html = Element.create("html");
        auto bodyEl = Element.create("body");
        bodyEl.attr("data-title", *cast(string*) props);
        foreach (ref c; children)
            bodyEl.add(move(c));
        html.add(move(bodyEl));
        return html;
    });
    auto failing = Component.create("failing", delegate Element(const(void)* props, Element[] children) {
        throw new Exception("layout failed");
    });
    static string siteTitle = "Site";

    auto srv = Server.start((ref App app) {
        app.get("/page", (Request req, Response res) {
            auto main = Element.create("main");
            main.id("content").add(Element.create("h1", "Hello <world>"));
            res.setHtml(move(main), true);
        });
        app.get("/view", (Request req, Response res) {
            auto content = Element.create("p", "inner");
            content.id("inner");
            res.setView(req, move(content), layout, &siteTitle);
            auto oob = Element.create("div", "side");
            oob.id("side");
            res.addOob(req, move(oob));
        });
        app.get("/plain-view", (Request req, Response res) {
            res.setView(req, Element.create("p", "bare"));
        });
        app.get("/broken-view", (Request req, Response res) {
            res.setView(req, Element.create("p", "x"), failing);
        });
        app.get("/template", (Request req, Response res) {
            res.header("Content-Type", "text/html");
            res.body = renderTemplate("<b>{{ who }}</b>", parseJSON(`{"who":"<you>"}`));
        });
        app.post("/users", (Request req, Response res) {
            NewUser u;
            if (!req.bindJsonOr400(res, u))
                return;
            res.status = 201;
            res.body = u.name ~ "/" ~ u.email ~ "/" ~ u.age.to!string;
        });
        app.post("/form", (Request req, Response res) {
            NewUser u;
            auto outcome = req.bindForm(u);
            if (!outcome)
            {
                outcome.writeError(res);
                return;
            }
            res.body = u.name;
        });
        app.get("/list", (Request req, Response res) {
            Paging p;
            if (req.bindQueryOr400(res, p))
                res.body = "page " ~ p.page.to!string;
        });
        app.get("/open", (Request req, Response res) {
            res.body = jwtClaims(req).valid ? "claims" : "anonymous";
        });
    });
    scope (exit)
        srv.stop();

    auto page = get(srv.port, "/page");
    assert(page.status == 200 && page.head.canFind("text/html"), page.head);
    assert(page.body.startsWith("<!DOCTYPE html>") && page.body.canFind(`<main id="content"><h1>Hello &lt;world&gt;</h1></main>`),
            page.body);

    auto full = get(srv.port, "/view");
    assert(full.status == 200 && full.body.canFind(`<body data-title="Site"><p id="inner">inner</p></body>`), full.body);
    assert(!full.body.canFind("side"), full.body);
    auto frag = get(srv.port, "/view", "HX-Request: true\r\n");
    assert(frag.status == 200 && frag.body.canFind(`<p id="inner">inner</p>`) && !frag.body.canFind("<body"), frag.body);
    assert(frag.body.canFind("side") && frag.body.canFind("hx-swap-oob"), frag.body);
    assert(get(srv.port, "/plain-view").body.canFind("<p>bare</p>"));
    assert(get(srv.port, "/broken-view").status == 500);
    assert(get(srv.port, "/template").body == "<b>&lt;you&gt;</b>");

    auto created = parse(post(srv.port, "/users", "application/json",
            `{"email":"ada@example.org","age":36,"display_name":"Ada"}`));
    assert(created.status == 201 && created.body == "Ada/ada@example.org/36", created.body);
    auto refused = parse(post(srv.port, "/users", "application/json", `{"email":"nope","age":7}`));
    assert(refused.status == 400, refused.head);
    auto errors = parseJSON(refused.body);
    assert(!errors["success"].boolean && errors["errors"].array.length == 3, refused.body);
    assert(parse(post(srv.port, "/users", "application/json", `{"email":`)).status == 400);
    auto form = parse(post(srv.port, "/form", "application/x-www-form-urlencoded",
            "email=a%40b.co&age=20&display_name=Bo"));
    assert(form.status == 200 && form.body == "Bo", form.body);
    assert(parse(post(srv.port, "/form", "application/x-www-form-urlencoded", "age=20")).status == 400);
    assert(get(srv.port, "/list?page=4").body == "page 4");
    assert(get(srv.port, "/list?page=0").status == 400);

    assert(get(srv.port, "/open").body == "anonymous"); // no JWT middleware: no claims
    writeln("ok: HTML elements, components as layouts, fragments, templates, request binding");
}

void testJwtClaims()
{
    import core.thread : Thread;
    import core.time : dur;

    // The JWT middleware guards every route of its app, so this server is
    // probed with a request it must refuse.
    enum secret = "0123456789abcdef0123456789abcdef";
    Server srv;
    srv.port = freePort();
    const port = srv.port;
    srv.thread = new Thread({
        auto app = App.create();
        app.use(jwtAuthMiddleware(secret));
        app.get("/me", (Request req, Response res) {
            auto c = jwtClaims(req);
            res.body = c.valid ? c["sub"] ~ ":" ~ c["role"] ~ ":" ~ (c["missing"] is null ? "-" : "+") : "none";
        });
        app.listen(port);
    });
    srv.thread.start();
    scope (exit)
        srv.stop();
    bool up;
    foreach (attempt; 0 .. 400)
    {
        try
        {
            if (get(port, "/me").status == 401)
            {
                up = true;
                break;
            }
        }
        catch (Exception)
        {
        }
        Thread.sleep(dur!"msecs"(25));
    }
    assert(up, "server did not come up");
    const token = jwtSign(`{"sub":"42","role":"admin"}`, secret, 60);
    auto me = get(port, "/me", "Authorization: Bearer " ~ token ~ "\r\n");
    assert(me.status == 200 && me.body == "42:admin:-", me.body);
    const forged = jwtSign(`{"sub":"42","role":"admin"}`, "another-secret-another-secret-0000", 60);
    assert(get(port, "/me", "Authorization: Bearer " ~ forged ~ "\r\n").status == 401);
    const expired = jwtSign(`{"sub":"42","role":"admin","exp":1000}`, secret);
    assert(get(port, "/me", "Authorization: Bearer " ~ expired ~ "\r\n").status == 401);
    writeln("ok: JWT claims behind the JWT middleware");
}
