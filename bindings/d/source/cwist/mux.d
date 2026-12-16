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

    assertThrown!CwistException(router.handle(Method.get, "/x", null));
}
