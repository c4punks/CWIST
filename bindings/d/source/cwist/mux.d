/**
 * The standalone HTTP router (`cwist_mux_router`): routes, groups and
 * per-route middleware, without an `App`.
 *
 * Handlers and middleware here are plain C functions
 * (`extern (C) void function(cwist_http_request*, cwist_http_response*)`):
 * the C router stores no context pointer per route, so a D delegate cannot
 * be registered. Use `App` routes for closures.
 */
module cwist.mux;

import cwist.app : Handler, routeTrampoline;
import cwist.base;
import cwist.c;
import cwist.http;

/// A registered route; a view owned by its `Router`.
struct MuxRoute
{
    private cwist_mux_route* raw;

    cwist_mux_route* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    bool valid() const @safe pure nothrow @nogc
    {
        return raw !is null;
    }

    /// Whether the path has `:param` segments.
    bool parametric() @trusted
    {
        return raw !is null && raw.is_parametric;
    }

    /// Attaches a middleware to this route; they run in registration order.
    void use(cwist_middleware_func mw) @trusted
    {
        if (raw is null || mw is null)
            throw new CwistException("no route or no middleware");
        cwist_mux_route_use(raw, mw);
    }
}

/**
 * A group of routes sharing a path prefix. Owns the C group; not copyable.
 * The router must outlive it.
 */
struct MuxGroup
{
    private cwist_mux_group* raw;

    @disable this(this);

    ~this() @trusted
    {
        if (raw !is null)
        {
            cwist_mux_group_destroy(raw);
            raw = null;
        }
    }

    /// Registers `prefix + path`; the two are joined with exactly one '/'.
    void handle(Method method, scope const(char)[] path, cwist_http_handler_func handler) @trusted
    {
        if (handler is null)
            throw new CwistException("handler is null");
        cwist_mux_group_handle(raw, method, cz(path), handler);
    }

    /// `handle` with a delegate; the router (not the group) keeps it until the router is destroyed.
    void handle(Method method, scope const(char)[] path, Handler handler) @trusted
    {
        if (handler is null)
            throw new CwistException("handler is null");
        auto p = cz(path);
        // On failure C has already run the release hook.
        if (!cwist_mux_group_handle_ex(raw, method, p, &routeTrampoline, rootBox(handler), &releaseBox))
            throw new CwistException("cwist_mux_group_handle_ex failed");
    }
}

/**
 * A router. Owns the C router and its routes; not copyable. Register routes
 * from one thread; `serve` may then run on several threads.
 */
struct Router
{
    private cwist_mux_router* raw;

    @disable this(this);

    static Router create() @trusted
    {
        Router r;
        r.raw = cwist_mux_router_create();
        if (r.raw is null)
            throw new CwistException("cwist_mux_router_create failed");
        return r;
    }

    ~this() @trusted
    {
        if (raw !is null)
        {
            cwist_mux_router_destroy(raw);
            raw = null;
        }
    }

    cwist_mux_router* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /// Registers a route; `:name` segments are parameters, a trailing `*` is a wildcard.
    void handle(Method method, scope const(char)[] path, cwist_http_handler_func handler) @trusted
    {
        if (handler is null)
            throw new CwistException("handler is null");
        cwist_mux_handle(raw, method, cz(path), handler);
    }

    /**
     * Registers a route with a delegate. The router keeps the delegate
     * until it is destroyed (a router cannot remove or replace one route:
     * the same method and path again adds a second route). The delegate
     * runs on whichever thread calls `serve`, possibly several at once; an
     * exception from it answers 500. `find` on such a route gives a
     * `MuxRoute` whose raw `handler` field is null: run it with `serve`.
     */
    void handle(Method method, scope const(char)[] path, Handler handler) @trusted
    {
        if (handler is null)
            throw new CwistException("handler is null");
        auto p = cz(path);
        // On failure C has already run the release hook.
        if (!cwist_mux_handle_ex(raw, method, p, &routeTrampoline, rootBox(handler), &releaseBox))
            throw new CwistException("cwist_mux_handle_ex failed");
    }

    /// The route matching `method` and `path` (check `valid`).
    MuxRoute find(Method method, scope const(char)[] path) @trusted
    {
        return MuxRoute(cwist_mux_find_route(raw, method, cz(path)));
    }

    /// A group for routes under `prefix`.
    MuxGroup group(scope const(char)[] prefix) @trusted
    {
        MuxGroup g;
        g.raw = cwist_mux_group_create(raw, cz(prefix));
        if (g.raw is null)
            throw new CwistException("cwist_mux_group_create failed");
        return g;
    }

    /// Runs the matching route; false when there is none (the caller answers 404).
    bool serve(Request req, Response res) @trusted
    {
        auto _inMem = InMemoryDispatch.enter();
        return cwist_mux_serve(raw, req.ptr, res.ptr);
    }
}

unittest
{
    static extern (C) void hello(cwist_http_request* req, cwist_http_response* res)
    {
        auto r = Response(res);
        try
            r.body = "hello " ~ Request(req).pathParam("name");
        catch (Exception)
        {
        }
    }

    static extern (C) void list(cwist_http_request* req, cwist_http_response* res)
    {
        cwist_http_response_set_body(res, "list".ptr, 4);
    }

    static extern (C) void tag(cwist_http_request* req, cwist_http_response* res, cwist_handler_func next)
    {
        cwist_http_response_header_add(res, "X-Route-Mw", "1");
        next(req, res);
    }

    auto router = Router.create();
    router.handle(Method.get, "/hello/:name", &hello);
    {
        auto api = router.group("/api/");
        api.handle(Method.get, "/users", &list);
    }
    auto route = router.find(Method.get, "/api/users");
    assert(route.valid && !route.parametric);
    route.use(&tag);
    assert(!router.find(Method.post, "/api/users").valid);

    auto req = OwnedRequest.parse("GET /api/users HTTP/1.1\r\nHost: h\r\n\r\n");
    auto res = OwnedResponse.create();
    assert(router.serve(req, res));
    assert(cast(const(char)[]) res.body == "list" && res.header("X-Route-Mw") == "1");

    auto req2 = OwnedRequest.parse("GET /hello/d HTTP/1.1\r\nHost: h\r\n\r\n");
    auto res2 = OwnedResponse.create();
    assert(router.serve(req2, res2));
    assert(cast(const(char)[]) res2.body == "hello d");

    auto req3 = OwnedRequest.parse("GET /nope HTTP/1.1\r\nHost: h\r\n\r\n");
    auto res3 = OwnedResponse.create();
    assert(!router.serve(req3, res3));
    import std.exception : assertThrown;

    assertThrown!CwistException(router.handle(Method.get, "/x", cast(cwist_http_handler_func) null));
    assertThrown!CwistException(router.handle(Method.get, "/x", cast(Handler) null));

    // Delegates as handlers, on the router and in a group.
    string greeting = "hi ";
    int calls;
    router.handle(Method.get, "/d/:name", (Request rq, Response rs) {
        calls++;
        rs.body = greeting ~ rq.pathParam("name");
    });
    router.handle(Method.get, "/d-throws", (Request rq, Response rs) { throw new Exception("handler failed"); });
    {
        auto v2 = router.group("/v2");
        v2.handle(Method.post, "items", (Request rq, Response rs) { calls++; rs.status = 201; });
    }
    import core.memory : GC;

    GC.collect(); // the router keeps the delegates alive
    auto req4 = OwnedRequest.parse("GET /d/ada HTTP/1.1\r\nHost: h\r\n\r\n");
    auto res4 = OwnedResponse.create();
    assert(router.serve(req4, res4) && cast(const(char)[]) res4.body == "hi ada");
    auto found = router.find(Method.get, "/d/ada");
    assert(found.valid && found.parametric);
    found.use(&tag);
    auto res5 = OwnedResponse.create();
    assert(router.serve(req4, res5) && res5.header("X-Route-Mw") == "1");
    auto req6 = OwnedRequest.parse("POST /v2/items HTTP/1.1\r\nHost: h\r\nContent-Length: 0\r\n\r\n");
    auto res6 = OwnedResponse.create();
    assert(router.serve(req6, res6) && res6.status == 201 && calls == 3);
    auto req7 = OwnedRequest.parse("GET /d-throws HTTP/1.1\r\nHost: h\r\n\r\n");
    auto res7 = OwnedResponse.create();
    assert(router.serve(req7, res7) && res7.status == 500);
    assertThrown!CwistException(router.handle(Method.get, "/a\0b", (Request rq, Response rs) {}));
}
