/**
 * The application: routes, middleware, error handlers, WebSocket routes,
 * static files, TLS, the in-memory dispatcher and the server loop.
 */
module cwist.app;

import cwist.base;
import cwist.c;
import cwist.http;
import cwist.websocket;

alias Handler = void delegate(Request req, Response res);
alias Middleware = void delegate(Request req, Response res, Next next);
alias ErrorHandler = void delegate(Request req, Response res, int status);
alias WsHandler = void delegate(WebSocket ws);

private void answer500(cwist_http_response* res) nothrow
{
    static immutable msg = "500 Internal Server Error";
    try
    {
        cwist_http_response_set_status(res, CWIST_HTTP_INTERNAL_ERROR);
        cwist_http_response_set_body(res, msg.ptr, msg.length);
    }
    catch (Throwable)
    {
    }
}

private extern (C) void routeTrampoline(void* ctx, cwist_http_request* req, cwist_http_response* res) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
        (cast(Box!Handler*) ctx).fn(Request(req), Response(res));
    catch (Throwable)
        answer500(res);
}

private extern (C) void middlewareTrampoline(cwist_http_request* req, cwist_http_response* res,
        cwist_handler_func next, void* ctx)
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
        (cast(Box!Middleware*) ctx).fn(Request(req), Response(res), Next(next, req, res));
    catch (Throwable)
        answer500(res);
}

private extern (C) void errorTrampoline(void* ctx, cwist_http_request* req, cwist_http_response* res,
        cwist_http_status_t status)
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
        (cast(Box!ErrorHandler*) ctx).fn(Request(req), Response(res), cast(int) status);
    catch (Throwable)
        answer500(res);
}

private extern (C) void wsTrampoline(void* ctx, cwist_websocket* ws) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
        (cast(Box!WsHandler*) ctx).fn(WebSocket(ws));
    catch (Throwable)
    {
        // The framework closes the connection when the handler returns.
    }
}

/// Requests a graceful shutdown of the running server (any thread).
void shutdown() @trusted
{
    cwist_shutdown_request();
}

/**
 * A CWIST application. Owns the C `cwist_app`; not copyable. Handlers,
 * middleware and their captured state stay alive until the app is destroyed.
 */
struct App
{
    private cwist_app* raw;

    @disable this(this);

    /// Creates an app. Throws when CWIST cannot allocate one.
    static App create() @trusted
    {
        App a;
        a.raw = cwist_app_create();
        if (a.raw is null)
            throw new CwistException("cwist_app_create failed");
        return a;
    }

    ~this() @trusted
    {
        if (raw !is null)
        {
            cwist_app_destroy(raw);
            raw = null;
        }
    }

    /// The underlying C app, for calling the raw API.
    cwist_app* ptr() @safe pure
    {
        return raw;
    }

    /**
     * Registers a route. `name` (optional) makes the route reachable through
     * `cwist_url_for`; `opts` takes `CWIST_ENDPOINT_*` flags (0 = default).
     */
    ref App route(Method method, string path, Handler handler, cwist_endpoint_opt_t opts = 0,
            string name = null) return @trusted
    {
        check(cwist_app_route_ex(raw, method, cz(path), czOpt(name),
                opts, &routeTrampoline, rootBox(handler), &releaseBox),
                "cannot register route " ~ path);
        return this;
    }

    ref App get(string path, Handler h) return @safe
    {
        return route(Method.get, path, h);
    }

    ref App post(string path, Handler h) return @safe
    {
        return route(Method.post, path, h);
    }

    ref App put(string path, Handler h) return @safe
    {
        return route(Method.put, path, h);
    }

    ref App delete_(string path, Handler h) return @safe
    {
        return route(Method.delete_, path, h);
    }

    ref App patch(string path, Handler h) return @safe
    {
        return route(Method.patch, path, h);
    }

    /// Appends a middleware; call `next()` to continue the chain.
    ref App use(Middleware mw) return @trusted
    {
        check(cwist_app_use_ex(raw, null, &middlewareTrampoline, rootBox(mw), &releaseBox),
                "cannot register middleware");
        return this;
    }

    /// Global handler for framework errors (400, 404, 405).
    ref App onError(ErrorHandler h) return @trusted
    {
        check(cwist_app_set_error_handler_ex(raw, &errorTrampoline, rootBox(h), &releaseBox),
                "cannot set error handler");
        return this;
    }

    /// Handler for one status code; wins over the global one.
    ref App onError(int status, ErrorHandler h) return @trusted
    {
        check(cwist_app_register_error_handler_ex(raw, cast(cwist_http_status_t) status,
                &errorTrampoline, rootBox(h), &releaseBox), "cannot register error handler");
        return this;
    }

    /// Registers a blocking WebSocket route.
    ref App ws(string path, WsHandler h, cwist_endpoint_opt_t opts = 0) return @trusted
    {
        check(cwist_app_ws_opt_ex(raw, cz(path), &wsTrampoline, opts, rootBox(h), &releaseBox),
                "cannot register WebSocket route " ~ path);
        return this;
    }

    /// Restricts the Origin values a WebSocket route accepts ("same-origin" allowed).
    ref App wsAllowOrigins(string path, const(string)[] origins) return @trusted
    {
        auto c = new const(char)*[origins.length];
        foreach (i, o; origins)
            c[i] = cz(o);
        if (!cwist_app_ws_allow_origins(raw, cz(path), c.ptr, c.length))
            throw new CwistException("no WebSocket route " ~ path);
        return this;
    }

    /// Turns permessage-deflate on or off for one WebSocket route.
    ref App wsDeflate(string path, bool enabled) return @trusted
    {
        if (!cwist_app_ws_set_deflate(raw, cz(path), enabled))
            throw new CwistException("no WebSocket route " ~ path);
        return this;
    }

    /// Serves `directory` under `urlPrefix`.
    ref App staticDir(string urlPrefix, string directory, string cacheControl = null) return @trusted
    {
        if (cacheControl is null)
            check(cwist_app_static(raw, cz(urlPrefix), cz(directory)),
                    "cannot serve " ~ directory);
        else
            check(cwist_app_static_with_cache(raw, cz(urlPrefix), cz(directory),
                    cz(cacheControl)), "cannot serve " ~ directory);
        return this;
    }

    /// Enables TLS with a PEM certificate chain and key.
    ref App useHttps(string certPath, string keyPath) return @trusted
    {
        check(cwist_app_use_https(raw, cz(certPath), cz(keyPath)),
                "cannot load TLS certificate " ~ certPath);
        return this;
    }

    /**
     * Runs one raw HTTP/1.x request through routing, middleware and handlers
     * in memory and returns the serialized response.
     */
    string dispatch(scope const(char)[] request) @trusted
    {
        char* buf;
        size_t len;
        if (cwist_app_dispatch_memory(raw, request.ptr, request.length, &buf, &len) != 0)
            throw new CwistException("cwist_app_dispatch_memory failed");
        scope (exit)
            cwist_free(buf);
        return buf[0 .. len].idup;
    }

    /**
     * Serves on `port` until `shutdown()` is called, then returns. One
     * worker process, the C1M reactor. CWIST keeps server state per process,
     * so run one server at a time.
     */
    void listen(ushort port) @trusted
    {
        const rc = cwist_app_listen_ex(raw, port, 1, 1);
        cwist_shutdown_reset();
        if (rc != 0)
            throw new CwistException("cannot listen on the requested port");
    }
}

unittest
{
    auto app = App.create();
    app.get("/hello/:name", (Request req, Response res) {
        res.send(200, "text/plain", "hi " ~ req.pathParam("name"));
    });
    auto r = app.dispatch("GET /hello/d HTTP/1.1\r\nHost: x\r\n\r\n");
    import std.algorithm : canFind, endsWith, startsWith;

    assert(r.startsWith("HTTP/1.1 200"), r);
    assert(r.endsWith("hi d"), r);
    assert(r.canFind("Content-Type: text/plain"), r);
}

// The hand-written binding this replaces declared these two as returning
// void and int; both return cwist_error_t by value (through a hidden pointer
// on x86-64 and AArch64), so every call corrupted memory. ImportC takes the
// signatures from the headers.
unittest
{
    import std.traits : ReturnType;

    static assert(is(ReturnType!cwist_sstring_assign == cwist_error_t));
    static assert(is(ReturnType!cwist_http_header_add == cwist_error_t));

    auto s = cwist_sstring_create();
    scope (exit)
        cwist_sstring_destroy(s);
    check(cwist_sstring_assign(s, "abc"), "assign");
    assert(s.size == 3 && s.data[0 .. 3] == "abc");
    cwist_http_header_node* head;
    check(cwist_http_header_add(&head, "K", "V"), "header");
    scope (exit)
        cwist_http_header_free_all(head);
    import core.stdc.string : strcmp;

    assert(strcmp(cwist_http_header_get(head, "k"), "V") == 0);
}
