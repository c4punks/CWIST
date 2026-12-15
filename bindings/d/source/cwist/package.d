/**
 * D binding for CWIST.
 *
 * `cwist.c` is the complete C API, translated from the installed headers by
 * ImportC (see `source/cwist/c.c`). This module adds an idiomatic layer on
 * top: an RAII `App`, handlers and middleware as delegates, `Request` and
 * `Response` views built on the C accessor functions (so no struct layout is
 * mirrored here), WebSocket routes, error handlers, HTTPS, static files and
 * the in-memory dispatcher.
 *
 * Threads: CWIST calls handlers on threads it created. Every trampoline
 * registers the calling thread with the D runtime for the length of the call
 * (and unregisters it again), so handlers may allocate from the GC. A
 * `Throwable` escaping a handler is caught and answered with 500; it never
 * unwinds into C.
 */
module cwist;

public import cwist.c;

import core.memory : GC;
import core.thread : Thread, thread_attachThis, thread_detachThis;
import std.string : toStringz;

/// Thrown when a CWIST call reports an error.
class CwistException : Exception
{
    this(string msg, string file = __FILE__, size_t line = __LINE__) @safe pure nothrow
    {
        super(msg, file, line);
    }
}

/// Converts a returned `cwist_error_t` into an exception (and always disposes it).
void check(cwist_error_t err, lazy string what) @trusted
{
    const ok = cwist_error_is_ok_extern(&err);
    cwist_error_dispose(&err);
    if (!ok)
        throw new CwistException(what);
}

/// HTTP methods, matching `cwist_http_method_t`.
enum Method : cwist_http_method_t
{
    get = CWIST_HTTP_GET,
    post = CWIST_HTTP_POST,
    put = CWIST_HTTP_PUT,
    delete_ = CWIST_HTTP_DELETE,
    patch = CWIST_HTTP_PATCH,
    head = CWIST_HTTP_HEAD,
    options = CWIST_HTTP_OPTIONS,
    unknown = CWIST_HTTP_UNKNOWN,
}

private const(char)[] view(const(char)* p, size_t n) @system nothrow @nogc
{
    return p is null ? null : p[0 .. n];
}

private const(char)[] cstr(const(char)* p) @system nothrow @nogc
{
    import core.stdc.string : strlen;

    return p is null ? null : p[0 .. strlen(p)];
}

/**
 * Borrowed view of a request, valid for the handler call only. Slices
 * returned by its methods point into C memory: copy (`.idup`) what must
 * outlive the call.
 */
struct Request
{
    private cwist_http_request* raw;

    /// The underlying C request, for calling the raw API.
    cwist_http_request* ptr() @safe pure
    {
        return raw;
    }

    Method method() @trusted
    {
        return cast(Method) cwist_http_request_method(raw);
    }

    /// Path without the query string.
    const(char)[] path() @trusted
    {
        size_t n;
        auto p = cwist_http_request_path(raw, &n);
        return view(p, n);
    }

    /// Raw query string without '?'; null when there is none.
    const(char)[] query() @trusted
    {
        size_t n;
        auto p = cwist_http_request_query(raw, &n);
        return view(p, n);
    }

    const(char)[] httpVersion() @trusted
    {
        size_t n;
        auto p = cwist_http_request_version(raw, &n);
        return view(p, n);
    }

    /// Body bytes (may contain NUL bytes).
    const(ubyte)[] body() @trusted
    {
        size_t n;
        auto p = cwist_http_request_body(raw, &n);
        return p is null ? null : (cast(const(ubyte)*) p)[0 .. n];
    }

    /// First header named `name` (case-insensitive), or null.
    const(char)[] header(scope const(char)[] name) @trusted
    {
        return cstr(cwist_http_request_header(raw, name.toStringz));
    }

    /// Decoded query parameter, or null.
    const(char)[] queryParam(scope const(char)[] name) @trusted
    {
        return cstr(cwist_http_request_query_param(raw, name.toStringz));
    }

    /// `:param` path segment of the matched route, or null.
    const(char)[] pathParam(scope const(char)[] name) @trusted
    {
        return cstr(cwist_http_request_path_param(raw, name.toStringz));
    }

    /// Iterates the headers in order: `foreach (name, value; req.headers)`.
    auto headers() @safe
    {
        static struct Headers
        {
            cwist_http_request* raw;

            int opApply(scope int delegate(const(char)[], const(char)[]) dg) @trusted
            {
                static struct State
                {
                    int delegate(const(char)[], const(char)[]) dg;
                    int result;
                }

                static extern (C) int visit(void* ctx, const(char)* name, size_t nlen,
                        const(char)* value, size_t vlen)
                {
                    auto st = cast(State*) ctx;
                    st.result = st.dg(name[0 .. nlen], value[0 .. vlen]);
                    return st.result;
                }

                State st = State(dg, 0);
                cwist_http_request_foreach_header(raw, &visit, &st);
                return st.result;
            }
        }

        return Headers(raw);
    }
}

/// Borrowed view of a response, valid for the handler call only.
struct Response
{
    private cwist_http_response* raw;

    cwist_http_response* ptr() @safe pure
    {
        return raw;
    }

    int status() @trusted
    {
        return cast(int) cwist_http_response_status(raw);
    }

    void status(int code) @trusted
    {
        cwist_http_response_set_status(raw, cast(cwist_http_status_t) code);
    }

    /// Copies `data` into the body.
    void body(scope const(void)[] data) @trusted
    {
        if (cwist_http_response_set_body(raw, data.ptr, data.length) != 0)
            throw new CwistException("cwist_http_response_set_body failed");
    }

    /// Current body bytes.
    const(ubyte)[] body() @trusted
    {
        size_t n;
        auto p = cwist_http_response_body(raw, &n);
        return p is null ? null : (cast(const(ubyte)*) p)[0 .. n];
    }

    /// Adds a header (the name and value are copied).
    void header(scope const(char)[] name, scope const(char)[] value) @trusted
    {
        check(cwist_http_response_header_add(raw, name.toStringz, value.toStringz),
                "cannot add header " ~ name.idup);
    }

    /// First header named `name`, or null.
    const(char)[] header(scope const(char)[] name) @trusted
    {
        return cstr(cwist_http_response_header(raw, name.toStringz));
    }

    /// Sets status, Content-Type and body in one call.
    void send(int code, scope const(char)[] contentType, scope const(void)[] data) @safe
    {
        status = code;
        if (contentType.length)
            header("Content-Type", contentType);
        body = data;
    }
}

/// Continues a middleware chain.
struct Next
{
    private cwist_handler_func fn;
    private cwist_http_request* req;
    private cwist_http_response* res;

    void opCall() @trusted
    {
        if (fn !is null)
            fn(req, res);
    }
}

/// A WebSocket message.
struct Frame
{
    cwist_ws_opcode_t opcode;
    immutable(ubyte)[] data;

    bool isText() const @safe pure
    {
        return opcode == CWIST_WS_FRAME_TEXT;
    }

    string text() const @trusted pure
    {
        return cast(string) data;
    }
}

/// Borrowed WebSocket connection, valid for the handler call only.
struct WebSocket
{
    private cwist_websocket* raw;

    cwist_websocket* ptr() @safe pure
    {
        return raw;
    }

    /// Blocks for the next data frame. Returns false when the peer closed.
    bool receive(out Frame frame) @trusted
    {
        for (;;)
        {
            auto f = cwist_websocket_receive(raw);
            if (f is null)
                return false;
            scope (exit)
                cwist_websocket_frame_destroy(f);
            if (f.opcode == CWIST_WS_FRAME_TEXT || f.opcode == CWIST_WS_FRAME_BINARY)
            {
                frame = Frame(f.opcode, f.payload is null ? null : f.payload[0 .. f.payload_len].idup);
                return true;
            }
        }
    }

    /// Sends one message. Throws when the connection is gone.
    void send(cwist_ws_opcode_t opcode, scope const(void)[] data) @trusted
    {
        if (cwist_websocket_send(raw, opcode, cast(const(ubyte)*) data.ptr, data.length) < 0)
            throw new CwistException("cwist_websocket_send failed");
    }

    void sendText(scope const(char)[] text) @safe
    {
        send(CWIST_WS_FRAME_TEXT, text);
    }

    void sendBinary(scope const(ubyte)[] data) @safe
    {
        send(CWIST_WS_FRAME_BINARY, data);
    }
}

alias Handler = void delegate(Request req, Response res);
alias Middleware = void delegate(Request req, Response res, Next next);
alias ErrorHandler = void delegate(Request req, Response res, int status);
alias WsHandler = void delegate(WebSocket ws);

// --- GC-rooted boxes passed to C as user_ctx ---------------------------------

private struct Box(T)
{
    T fn;
}

private void* rootBox(T)(T fn) @trusted
{
    auto box = new Box!T(fn);
    GC.addRoot(box);
    GC.setAttr(box, GC.BlkAttr.NO_MOVE);
    return box;
}

private extern (C) void releaseBox(void* ctx) nothrow
{
    if (ctx !is null)
        GC.removeRoot(ctx);
}

/// Registers the calling C thread with the D runtime for one call.
private struct ThreadScope
{
    bool attached;

    static ThreadScope enter() nothrow
    {
        ThreadScope s;
        if (Thread.getThis() is null)
        {
            try
            {
                thread_attachThis();
                s.attached = true;
            }
            catch (Throwable)
            {
            }
        }
        return s;
    }

    void leave() nothrow
    {
        if (attached)
        {
            try
                thread_detachThis();
            catch (Throwable)
            {
            }
        }
    }
}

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
        check(cwist_app_route_ex(raw, method, path.toStringz, name is null ? null : name.toStringz,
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
        check(cwist_app_ws_opt_ex(raw, path.toStringz, &wsTrampoline, opts, rootBox(h), &releaseBox),
                "cannot register WebSocket route " ~ path);
        return this;
    }

    /// Restricts the Origin values a WebSocket route accepts ("same-origin" allowed).
    ref App wsAllowOrigins(string path, const(string)[] origins) return @trusted
    {
        auto c = new const(char)*[origins.length];
        foreach (i, o; origins)
            c[i] = o.toStringz;
        if (!cwist_app_ws_allow_origins(raw, path.toStringz, c.ptr, c.length))
            throw new CwistException("no WebSocket route " ~ path);
        return this;
    }

    /// Turns permessage-deflate on or off for one WebSocket route.
    ref App wsDeflate(string path, bool enabled) return @trusted
    {
        if (!cwist_app_ws_set_deflate(raw, path.toStringz, enabled))
            throw new CwistException("no WebSocket route " ~ path);
        return this;
    }

    /// Serves `directory` under `urlPrefix`.
    ref App staticDir(string urlPrefix, string directory, string cacheControl = null) return @trusted
    {
        if (cacheControl is null)
            check(cwist_app_static(raw, urlPrefix.toStringz, directory.toStringz),
                    "cannot serve " ~ directory);
        else
            check(cwist_app_static_with_cache(raw, urlPrefix.toStringz, directory.toStringz,
                    cacheControl.toStringz), "cannot serve " ~ directory);
        return this;
    }

    /// Enables TLS with a PEM certificate chain and key.
    ref App useHttps(string certPath, string keyPath) return @trusted
    {
        check(cwist_app_use_https(raw, certPath.toStringz, keyPath.toStringz),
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
