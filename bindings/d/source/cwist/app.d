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

package void answer500(cwist_http_response* res) nothrow
{
    if (res is null || res.deferred)
        return;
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

package extern (C) void routeTrampoline(void* ctx, cwist_http_request* req, cwist_http_response* res) nothrow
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
        cwist_handler_func next, void* ctx) nothrow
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
        cwist_http_status_t status) nothrow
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

/// Clears the shutdown request, so another server can run in this process.
void shutdownReset() @trusted
{
    cwist_shutdown_reset();
}

/**
 * Installs the SIGTERM/SIGINT handlers that request a graceful shutdown.
 * `App.listen` installs and restores them on its own; call this only for a
 * hand-built server loop.
 */
void installShutdownHandlers() @trusted
{
    cwist_shutdown_install_handlers();
}

/// Puts back the handlers that were active before `installShutdownHandlers`.
void restoreShutdownHandlers() @trusted
{
    cwist_shutdown_restore_handlers();
}

/// Seconds a stopping server waits for open connections (0 = do not wait).
void drainTimeout(int seconds) @trusted
{
    g_cwist_drain_timeout_sec = seconds;
}

/**
 * Applies the CWIST_PROFILE preset ("performance", "lowmem", "lowlat",
 * "default") to the tuning environment variables that are still unset.
 * `listen` does this itself.
 */
void applyProfile() @trusted
{
    cwist_apply_profile();
}

/// True when any bit of `flag` is set in `opts` (`CWIST_ENDPOINT_*`).
bool endpointHas(cwist_endpoint_opt_t opts, cwist_endpoint_opt_t flag) @trusted
{
    return cwist_endpoint_has_extern(opts, flag);
}

/// Title, version, description and server URL of the generated OpenAPI document.
struct OpenApiMeta
{
    string title;
    string version_;
    string description;
    string serverUrl;
}

private struct SinkState
{
    bool delegate(scope const(ubyte)[]) sink;
    Throwable failure;
    bool aborted;
}

private extern (C) int sinkTrampoline(void* ctx, const(char)* data, size_t len) nothrow
{
    auto st = cast(SinkState*) ctx;
    // A streaming handler may write again after the sink refused a chunk:
    // the sink is not called again once it has stopped the dispatch.
    if (st.aborted)
        return 1;
    try
    {
        if (st.sink((cast(const(ubyte)*) data)[0 .. len]))
            return 0;
    }
    catch (Throwable t)
        st.failure = t;
    st.aborted = true;
    return 1;
}

/**
 * A CWIST application. Owns the C `cwist_app` (unless it is a per-port view
 * from `portApp`); not copyable. Handlers, middleware and their captured
 * state stay alive until the app is destroyed.
 *
 * Threads: configure the app from one thread before `listen`. While the
 * server runs, only `reloadTls`, `dispatch` and the read accessors may be
 * called from other threads.
 */
struct App
{
    private cwist_app* raw;
    private bool borrowed;
    private BoxList boxes; // contexts of registrations that have no release hook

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

    /// A non-owning view of a C app (for example a multiport sub-app).
    static App borrow(cwist_app* app) @system
    {
        App a;
        a.raw = app;
        a.borrowed = true;
        return a;
    }

    ~this() @trusted
    {
        if (raw !is null && !borrowed)
        {
            cwist_app_destroy(raw);
            boxes.releaseAll();
        }
        raw = null;
    }

    /// The underlying C app, for calling the raw API.
    cwist_app* ptr() @safe pure
    {
        return raw;
    }

    /// True for a view of no app (see `requestApp`).
    bool isNull() const @safe pure nothrow @nogc
    {
        return raw is null;
    }

    // --- routes ---

    /**
     * Registers a route. `name` (optional) makes the route reachable through
     * `urlFor`; `opts` takes `CWIST_ENDPOINT_*` flags (0 = default).
     */
    ref App route(Method method, string path, Handler handler, cwist_endpoint_opt_t opts = 0,
            string name = null) return @trusted
    {
        check(cwist_app_route_ex(raw, method, cz(path), czOpt(name),
                opts, &routeTrampoline, rootBox(handler), &releaseBox),
                "cannot register route " ~ path);
        return this;
    }

    ref App get(string path, Handler h) return @trusted
    {
        check(cwist_app_get_ex(raw, cz(path), &routeTrampoline, rootBox(h), &releaseBox),
                "cannot register route " ~ path);
        return this;
    }

    ref App post(string path, Handler h) return @trusted
    {
        check(cwist_app_post_ex(raw, cz(path), &routeTrampoline, rootBox(h), &releaseBox),
                "cannot register route " ~ path);
        return this;
    }

    ref App put(string path, Handler h) return @trusted
    {
        check(cwist_app_put_ex(raw, cz(path), &routeTrampoline, rootBox(h), &releaseBox),
                "cannot register route " ~ path);
        return this;
    }

    ref App delete_(string path, Handler h) return @trusted
    {
        check(cwist_app_delete_ex(raw, cz(path), &routeTrampoline, rootBox(h), &releaseBox),
                "cannot register route " ~ path);
        return this;
    }

    ref App patch(string path, Handler h) return @trusted
    {
        check(cwist_app_patch_ex(raw, cz(path), &routeTrampoline, rootBox(h), &releaseBox),
                "cannot register route " ~ path);
        return this;
    }

    /**
     * Registers a plain C handler (no context), for handlers shared with C
     * code. With `name` the route is named; otherwise `opts` applies. A name
     * and non-default options together need `route` with a delegate.
     */
    ref App routeRaw(Method method, string path, cwist_handler_func handler,
            cwist_endpoint_opt_t opts = 0, string name = null) return @trusted
    {
        if (handler is null)
            throw new CwistException("handler is null");
        if (name !is null && opts != 0)
            throw new CwistException("a named raw route cannot carry endpoint options");
        auto p = cz(path);
        auto n = czOpt(name);
        switch (method)
        {
        case Method.get:
            if (n !is null)
                cwist_app_get_named(raw, p, n, handler);
            else if (opts != 0)
                cwist_app_get_opt(raw, p, handler, opts);
            else
                cwist_app_get(raw, p, handler);
            break;
        case Method.post:
            if (n !is null)
                cwist_app_post_named(raw, p, n, handler);
            else if (opts != 0)
                cwist_app_post_opt(raw, p, handler, opts);
            else
                cwist_app_post(raw, p, handler);
            break;
        case Method.put:
            if (n !is null)
                cwist_app_put_named(raw, p, n, handler);
            else if (opts != 0)
                cwist_app_put_opt(raw, p, handler, opts);
            else
                cwist_app_put(raw, p, handler);
            break;
        case Method.delete_:
            if (n !is null)
                cwist_app_delete_named(raw, p, n, handler);
            else if (opts != 0)
                cwist_app_delete_opt(raw, p, handler, opts);
            else
                cwist_app_delete(raw, p, handler);
            break;
        case Method.patch:
            if (n !is null)
                cwist_app_patch_named(raw, p, n, handler);
            else if (opts != 0)
                cwist_app_patch_opt(raw, p, handler, opts);
            else
                cwist_app_patch(raw, p, handler);
            break;
        default:
            throw new CwistException("routeRaw supports GET, POST, PUT, DELETE and PATCH");
        }
        return this;
    }

    /**
     * URL of the route registered under `name`, with `:param` segments
     * filled from `params`. Null when there is no such route.
     */
    string urlFor(scope const(char)[] name) @trusted
    {
        return takeCString(cwist_url_for(raw, cz(name), null));
    }

    /// ditto
    string urlFor(scope const(char)[] name, ref QueryMap params) @trusted
    {
        return takeCString(cwist_url_for(raw, cz(name), params.ptr));
    }

    // --- middleware and error handlers ---

    /// Appends a middleware; call `next()` to continue the chain.
    ref App use(Middleware mw) return @trusted
    {
        check(cwist_app_use_ex(raw, null, &middlewareTrampoline, rootBox(mw), &releaseBox),
                "cannot register middleware");
        return this;
    }

    /**
     * Appends a C middleware, such as one from the factories in
     * `cwist.middleware`. Throws on null (a factory that failed) instead of
     * registering it, which would make the app answer 500 to everything.
     */
    ref App use(cwist_middleware_func mw) return @trusted
    {
        if (mw is null)
            throw new CwistException("middleware is null (its factory failed)");
        cwist_app_use(raw, mw);
        return this;
    }

    /**
     * Appends a C middleware that carries a context. The app owns `ctx` and
     * calls `destroy` (may be null) once when it is destroyed.
     */
    ref App use(cwist_middleware_func_ex mw, void* ctx, cwist_middleware_ctx_destroy_func destroy) return @system
    {
        if (mw is null)
            throw new CwistException("middleware is null (its factory failed)");
        check(cwist_app_use_ex(raw, null, mw, ctx, destroy), "cannot register middleware");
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

    /// Global error handler as a plain C function. It wins over a delegate set with `onError`.
    ref App onErrorRaw(cwist_error_handler_func h) return @trusted
    {
        cwist_app_set_error_handler(raw, h);
        return this;
    }

    /// Per-status error handler as a plain C function.
    ref App onErrorRaw(int status, cwist_error_handler_func h) return @trusted
    {
        cwist_app_register_error_handler(raw, cast(cwist_http_status_t) status, h);
        return this;
    }

    // --- WebSocket routes (blocking handler) ---

    /// Registers a blocking WebSocket route.
    ref App ws(string path, WsHandler h, cwist_endpoint_opt_t opts = 0) return @trusted
    {
        if (opts == 0)
            check(cwist_app_ws_ex(raw, cz(path), &wsTrampoline, rootBox(h), &releaseBox),
                    "cannot register WebSocket route " ~ path);
        else
            check(cwist_app_ws_opt_ex(raw, cz(path), &wsTrampoline, opts, rootBox(h), &releaseBox),
                    "cannot register WebSocket route " ~ path);
        return this;
    }

    /// Registers a blocking WebSocket route with a plain C handler.
    ref App wsRaw(string path, cwist_ws_handler_func h, cwist_endpoint_opt_t opts = 0) return @trusted
    {
        if (h is null)
            throw new CwistException("handler is null");
        if (opts == 0)
            cwist_app_ws(raw, cz(path), h);
        else
            cwist_app_ws_opt(raw, cz(path), h, opts);
        return this;
    }

    /**
     * Registers a non-blocking WebSocket route (reactor mode, the default of
     * `listen`): `h` runs on the reactor thread for every complete message
     * and must not block. In classic mode such a route answers 501. An
     * exception from `h` closes the connection.
     *
     * `onOpen` (optional) runs once per connection before the first
     * message, `onClose` (optional) once after the last one; the socket is
     * invalid when `onClose` returns. A connection still open when the
     * server stops gets no `onClose`. Exceptions from the two are dropped.
     *
     * The delegates are released when the app is destroyed or the path is
     * registered again. Connections do not keep them alive: replace a route
     * or destroy the app only after the server has stopped. Connections
     * live on different reactor threads, so state the delegates share needs
     * its own synchronisation.
     */
    ref App wsAsync(string path, WsAsyncHandler h, WsAsyncEvent onOpen = null, WsAsyncEvent onClose = null) return @trusted
    {
        if (h is null)
            throw new CwistException("handler is null");
        auto p = cz(path);
        // On failure C has already run the release hook.
        check(cwist_app_ws_async_ex(raw, p, onOpen is null ? null : &wsAsyncOpenTrampoline, &wsAsyncTrampoline,
                onClose is null ? null : &wsAsyncCloseTrampoline, rootBox(WsAsyncHooks(h, onOpen, onClose)), &releaseBox),
                "cannot register WebSocket route " ~ path);
        return this;
    }

    /**
     * Keeps a registration context alive until this app is destroyed.
     *
     * On a borrowed `App` view (which does not own or destroy the underlying
     * `cwist_app`), `box` stays GC-rooted for the lifetime of the process so
     * C callbacks never see a collected context.
     */
    package void keep(void* box) nothrow @trusted
    {
        if (!borrowed)
            boxes.add(box);
    }

    /**
     * Configures Encrypted Client Hello. Supported on BoringSSL builds
     * (`OPENSSL_IS_BORINGSSL && !CWIST_TLS_MBEDTLS`); throws on builds
     * without BoringSSL ECH support (e.g. mbedTLS) or when the key or
     * directory paths are missing or invalid.
     */
    ref App useEch(scope const(char)[] echKey, scope const(char)[] echDir) return @trusted
    {
        check(cwist_app_use_ech(raw, czOpt(echKey), czOpt(echDir)), "cwist_app_use_ech");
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

    // --- static files and assets ---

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

    /// Upper bound of the in-memory static file pool, in bytes.
    ref App maxMemSpace(size_t bytes) return @trusted
    {
        cwist_app_set_max_memspace(raw, bytes);
        return this;
    }

    /// URL prefix of content-hashed assets (default "/assets"). Call before the first `assetAdd`.
    ref App assetPrefix(string urlPrefix) return @trusted
    {
        check(cwist_app_asset_prefix(raw, cz(urlPrefix)), "cannot set asset prefix " ~ urlPrefix);
        return this;
    }

    /**
     * Registers an in-memory asset (the data is copied) under a logical
     * name such as "css/app.css". `contentType` null derives it from the
     * extension.
     */
    ref App assetAdd(string name, scope const(void)[] data, string contentType = null) return @trusted
    {
        check(cwist_app_asset_add(raw, cz(name), data.ptr, data.length, czOpt(contentType)),
                "cannot add asset " ~ name);
        return this;
    }

    /// Registers an asset read from `path` now.
    ref App assetAddFile(string name, string path, string contentType = null) return @trusted
    {
        check(cwist_app_asset_add_file(raw, cz(name), cz(path), czOpt(contentType)),
                "cannot add asset file " ~ path);
        return this;
    }

    /// Content-hashed URL of the newest asset named `name`; null when unknown.
    string assetUrl(scope const(char)[] name) @trusted
    {
        return cstr(cwist_app_asset_url(raw, cz(name))).idup;
    }

    // --- TLS and protocol versions ---

    /// Enables TLS with a PEM certificate chain and key.
    ref App useHttps(string certPath, string keyPath) return @trusted
    {
        check(cwist_app_use_https(raw, cz(certPath), cz(keyPath)),
                "cannot load TLS certificate " ~ certPath);
        return this;
    }

    /**
     * Swaps in a new certificate and key while serving (any thread). On
     * failure the old certificate keeps serving and this throws.
     */
    void reloadTls(string certPath, string keyPath) @trusted
    {
        check(cwist_app_reload_tls(raw, cz(certPath), cz(keyPath)),
                "cannot reload TLS certificate " ~ certPath);
    }

    /// HTTP/2 over cleartext TCP (h2c).
    ref App useHttp2(bool enabled = true) return @trusted
    {
        check(cwist_app_use_http2(raw, enabled), "cannot enable h2c");
        return this;
    }

    /// HTTP/2 over TLS (needs `useHttps`).
    ref App useHttps2(bool enabled = true) return @trusted
    {
        check(cwist_app_use_https2(raw, enabled), "cannot enable HTTP/2 over TLS");
        return this;
    }

    /// HTTP/3 with an ephemeral self-signed certificate.
    ref App useHttp3(bool enabled = true) return @trusted
    {
        check(cwist_app_use_http3(raw, enabled), "cannot enable HTTP/3");
        return this;
    }

    /// HTTP/3 with the certificate of `useHttps`.
    ref App useHttps3(bool enabled = true) return @trusted
    {
        check(cwist_app_use_https3(raw, enabled), "cannot enable HTTP/3 over the TLS certificate");
        return this;
    }

    /// Post-quantum hybrid key exchange groups (forces TLS 1.3).
    ref App usePqc(bool enabled = true) return @trusted
    {
        cwist_app_use_pqc_layer(raw, enabled);
        return this;
    }

    /// Colon-separated TLS group list; null returns to automatic selection.
    ref App tlsGroups(string groups) return @trusted
    {
        cwist_app_set_tls_groups(raw, czOpt(groups));
        return this;
    }

    // --- built-in endpoints ---

    /// Adds the /metrics route (Prometheus text format).
    ref App enableMetrics() return @trusted
    {
        cwist_app_enable_metrics(raw);
        return this;
    }

    /// Adds the /healthz, /live and /ready routes.
    ref App enableHealthz() return @trusted
    {
        cwist_app_enable_healthz(raw);
        return this;
    }

    /// Serves the OpenAPI 3.1 document of the live route table at `jsonPath` (null = "/openapi.json").
    ref App enableOpenApi(string jsonPath = null, OpenApiMeta meta = OpenApiMeta.init) return @trusted
    {
        auto m = zeroed!cwist_openapi_meta_t;
        m.title = czOpt(meta.title);
        __traits(getMember, m, "version") = czOpt(meta.version_);
        m.description = czOpt(meta.description);
        m.server_url = czOpt(meta.serverUrl);
        cwist_app_enable_openapi(raw, czOpt(jsonPath), &m);
        return this;
    }

    /// Adds a summary and comma-separated tags to one operation (after `enableOpenApi`).
    ref App openApiAnnotate(string method, string path, string summary, string tags = null) return @trusted
    {
        cwist_openapi_annotate(raw, cz(method), cz(path), czOpt(summary), czOpt(tags));
        return this;
    }

    /// Serves Swagger UI at `mountPath` for the OpenAPI JSON file at `openApiJsonPath` (on disk).
    ref App enableSwagger(string mountPath, string openApiJsonPath) return @trusted
    {
        cwist_app_enable_swagger(raw, cz(mountPath), cz(openApiJsonPath));
        return this;
    }

    /// Limits of the automatic reply cache; 0 keeps a default.
    ref App configureBdr(size_t maxBytes, long maxEntryAgeSec, ulong revalidateHits) return @trusted
    {
        cwist_app_configure_bdr(raw, maxBytes, cast(time_t) maxEntryAgeSec, revalidateHits);
        return this;
    }

    // --- in-memory dispatch ---

    /**
     * Runs one raw HTTP/1.x request through routing, middleware and handlers
     * in memory and returns the serialized response.
     */
    string dispatch(scope const(char)[] request) @trusted
    {
        auto _inMem = InMemoryDispatch.enter();
        char* buf;
        size_t len;
        if (cwist_app_dispatch_memory(raw, request.ptr, request.length, &buf, &len) != 0)
            throw new CwistException("cwist_app_dispatch_memory failed");
        scope (exit)
            cwist_free(buf);
        return buf[0 .. len].idup;
    }

    /// Runs a request object through the pipeline, filling `res`.
    void dispatch(Request req, Response res) @trusted
    {
        auto _inMem = InMemoryDispatch.enter();
        cwist_app_dispatch(raw, req.ptr, res.ptr);
    }

    /**
     * Like `dispatch(request)`, but hands the serialized response to `sink`
     * piece by piece: the head first, then the body, and each chunk of a
     * streamed body as the handler writes it. `sink` returns false to abort.
     * Returns true when the whole response was delivered, false when the
     * sink aborted; throws when the request is malformed. An exception from
     * `sink` aborts the dispatch and is rethrown here.
     */
    bool dispatchStream(scope const(char)[] request, scope bool delegate(scope const(ubyte)[] chunk) sink) @trusted
    {
        auto _inMem = InMemoryDispatch.enter();
        auto st = SinkState(cast(bool delegate(scope const(ubyte)[])) sink);
        const rc = cwist_app_dispatch_stream(raw, request.ptr, request.length, &sinkTrampoline, &st);
        if (st.failure !is null)
            throw st.failure;
        if (rc == -1)
            throw new CwistException("cwist_app_dispatch_stream failed");
        return rc == 0;
    }

    // --- serving ---

    /**
     * Serves on `port` until `shutdown()` is called, then returns. One
     * worker process, the C1M reactor. CWIST keeps server state per process,
     * so run one server at a time.
     */
    void listen(ushort port) @safe
    {
        listen(port, 1, 1);
    }

    /**
     * `listen` with the worker count and server mode given explicitly.
     * `workers` 1 serves without forking; more fork one process each, which
     * a D program must only do while no other D thread runs. `c1m` 1 is
     * the reactor server, 0 the classic thread pool, negative reads
     * CWIST_C1M_MODE.
     */
    void listen(ushort port, int workers, int c1m) @trusted
    {
        if (workers < 1)
            throw new CwistException("workers must be at least 1 (use listenEnv to read CWIST_WORKERS)");
        const rc = cwist_app_listen_ex(raw, port, workers, c1m);
        cwist_shutdown_reset();
        if (rc != 0)
            throw new CwistException("cannot listen on the requested port");
    }

    /**
     * Serves with the worker count and mode from the environment
     * (CWIST_WORKERS, default one process per core; CWIST_C1M_MODE). With
     * more than one worker CWIST forks and this returns in every worker:
     * call it from the main thread before any other D thread exists.
     */
    void listenEnv(ushort port) @trusted
    {
        const rc = cwist_app_listen(raw, port);
        cwist_shutdown_reset();
        if (rc != 0)
            throw new CwistException("cannot listen on the requested port");
    }

    /**
     * Serves this app on `publicPort` and on every port of `ports` (at most
     * `CWIST_MULTIPORT_MAX_PORTS`) until `shutdown()`.
     */
    void listenMultiport(ushort publicPort, scope const(ushort)[] ports) @trusted
    {
        auto mp = cwist_create_multiport_from_array(ports.ptr, ports.length);
        if (!mp.valid)
            throw new CwistException("invalid multiport list");
        const rc = cwist_app_multiport(&raw, publicPort, mp);
        cwist_shutdown_reset();
        if (rc != 0)
            throw new CwistException("cannot listen on the requested ports");
    }

    /**
     * Detaches one additional multiport port into its own app, to give that
     * port its own routes and settings before
     * `listenMultiport(publicPort, ...)`. The view is owned by this app and
     * valid as long as it. Throws for `publicPort` itself.
     */
    App portApp(ushort publicPort, ushort port) @trusted
    {
        raw.port = publicPort;
        auto sub = cwist_multiport_get_app(&raw, port);
        if (sub is null)
            throw new CwistException("cwist_multiport_get_app failed");
        return borrow(sub);
    }
}

/**
 * A request whose body is fed in pieces and dispatched with a streamed
 * response (`dispatch`). Not copyable.
 *
 * `dispatch` consumes the C handle. A request that is never dispatched is
 * released by the destructor or `close`. Use it from one thread at a time.
 */
struct StreamRequest
{
    private cwist_stream_req_t* raw;

    @disable this(this);

    ~this() @trusted
    {
        close();
    }

    /// Releases a request that will not be dispatched. Idempotent; later calls on it throw.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_stream_req_destroy(raw);
            raw = null;
        }
    }

    /// Begins with the request line and headers, up to and including the blank line.
    static StreamRequest begin(scope const(char)[] head) @trusted
    {
        StreamRequest r;
        r.raw = cwist_stream_req_begin(head.ptr, head.length);
        if (r.raw is null)
            throw new CwistException("cwist_stream_req_begin failed");
        return r;
    }

    private cwist_stream_req_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("stream request was already dispatched or closed");
        return raw;
    }

    /// Feeds one body chunk. Throws when it exceeds the declared Content-Length.
    void feed(scope const(void)[] chunk) @trusted
    {
        if (cwist_stream_req_feed(live(), cast(const(char)*) chunk.ptr, chunk.length) != 0)
            throw new CwistException("cwist_stream_req_feed failed");
    }

    /// Declares the body complete. Throws when it is shorter than Content-Length.
    void end() @trusted
    {
        if (cwist_stream_req_end(live()) != 0)
            throw new CwistException("request body is incomplete");
    }

    /// Dispatches like `App.dispatchStream` and consumes this request.
    bool dispatch(ref App app, scope bool delegate(scope const(ubyte)[] chunk) sink) @trusted
    {
        auto _inMem = InMemoryDispatch.enter();
        auto r = live();
        raw = null;
        auto st = SinkState(cast(bool delegate(scope const(ubyte)[])) sink);
        const rc = cwist_stream_req_dispatch(r, app.ptr, &sinkTrampoline, &st);
        if (st.failure !is null)
            throw st.failure;
        if (rc == -1)
            throw new CwistException("cwist_stream_req_dispatch failed");
        return rc == 0;
    }
}

/**
 * The app serving `req`, as a view that does not own it (`isNull` when the
 * request was not dispatched by an app). Valid for as long as the request.
 */
App requestApp(Request req) @trusted
{
    return App.borrow(cwist_http_request_app(req.ptr));
}

/// Extra parts of a `TestClient.request`.
struct TestRequest
{
    const(void)[] body; /// request body (may hold NUL bytes)
    string contentType;
    string[2][] headers; /// extra [name, value] headers
    string[2][] cookies; /// one-off [name, value] cookies, not stored in the jar
    string query; /// raw query string without '?'
}

/**
 * In-process test client: runs requests through an app without a socket and
 * keeps a cookie jar between them. Not copyable; the app must outlive it.
 * Every request returns a response owned by the caller.
 */
struct TestClient
{
    private cwist_test_client* raw;

    @disable this(this);

    static TestClient create(ref App app) @trusted
    {
        TestClient c;
        c.raw = cwist_test_client_create(app.ptr);
        if (c.raw is null)
            throw new CwistException("cwist_test_client_create failed");
        return c;
    }

    ~this() @trusted
    {
        if (raw !is null)
        {
            cwist_test_client_destroy(raw);
            raw = null;
        }
    }

    cwist_test_client* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    private static OwnedResponse own(cwist_http_response* res) @trusted
    {
        if (res is null)
            throw new CwistException("test request failed");
        OwnedResponse r;
        r.view = Response(res);
        return r;
    }

    OwnedResponse get(scope const(char)[] path) @trusted
    {
        auto _inMem = InMemoryDispatch.enter();
        return own(cwist_test_client_get(raw, cz(path)));
    }

    OwnedResponse post(scope const(char)[] path, scope const(char)[] body_) @trusted
    {
        auto _inMem = InMemoryDispatch.enter();
        return own(cwist_test_client_post(raw, cz(path), cz(body_)));
    }

    OwnedResponse postJson(scope const(char)[] path, scope const(char)[] json) @trusted
    {
        auto _inMem = InMemoryDispatch.enter();
        return own(cwist_test_client_post_json(raw, cz(path), cz(json)));
    }

    OwnedResponse put(scope const(char)[] path, scope const(char)[] body_) @trusted
    {
        auto _inMem = InMemoryDispatch.enter();
        return own(cwist_test_client_put(raw, cz(path), cz(body_)));
    }

    OwnedResponse patch(scope const(char)[] path, scope const(char)[] body_) @trusted
    {
        auto _inMem = InMemoryDispatch.enter();
        return own(cwist_test_client_patch(raw, cz(path), cz(body_)));
    }

    OwnedResponse delete_(scope const(char)[] path) @trusted
    {
        auto _inMem = InMemoryDispatch.enter();
        return own(cwist_test_client_delete(raw, cz(path)));
    }

    /// A request with full control over method, body, headers, cookies and query.
    OwnedResponse request(Method method, scope const(char)[] path, TestRequest req = TestRequest.init) @trusted
    {
        auto _inMem = InMemoryDispatch.enter();
        auto o = zeroed!cwist_test_client_request_options;
        // The C side reads a zero body_len as strlen(body): pass an empty
        // body as no body at all.
        if (req.body.length)
        {
            o.body = cast(const(char)*) req.body.ptr;
            o.body_len = req.body.length;
        }
        o.content_type = czOpt(req.contentType);
        auto hs = new cwist_test_client_kv[req.headers.length];
        foreach (i, h; req.headers)
        {
            hs[i].key = cz(h[0]);
            hs[i].value = cz(h[1]);
        }
        auto cs = new cwist_test_client_kv[req.cookies.length];
        foreach (i, c; req.cookies)
        {
            cs[i].key = cz(c[0]);
            cs[i].value = cz(c[1]);
        }
        o.headers = hs.ptr;
        o.header_count = hs.length;
        o.cookies = cs.ptr;
        o.cookie_count = cs.length;
        o.query_string = czOpt(req.query);
        return own(cwist_test_client_request_ex(raw, method, cz(path), &o));
    }

    /// POSTs one file as multipart/form-data.
    OwnedResponse postMultipart(scope const(char)[] path, scope const(char)[] fieldName,
            scope const(char)[] fileName, scope const(char)[] contentType, scope const(void)[] data) @trusted
    {
        auto _inMem = InMemoryDispatch.enter();
        return own(cwist_test_client_post_multipart(raw, cz(path), cz(fieldName), cz(fileName),
                cz(contentType), cast(const(char)*) data.ptr, data.length));
    }

    /// Stores a cookie that is sent with every later request under `path`.
    void setCookie(scope const(char)[] name, scope const(char)[] value, scope const(char)[] path = "/") @trusted
    {
        cwist_test_client_set_cookie(raw, cz(name), cz(value), cz(path));
    }

    /// A cookie from the jar (set by the client or by a response), or null.
    string cookie(scope const(char)[] name) @trusted
    {
        return cstr(cwist_test_client_get_cookie(raw, cz(name))).idup;
    }

    void clearCookies() @trusted
    {
        cwist_test_client_clear_cookies(raw);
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

unittest
{
    import std.algorithm : canFind, startsWith;
    import std.exception : assertThrown;

    static extern (C) void rawHandler(cwist_http_request* req, cwist_http_response* res)
    {
        cwist_http_response_set_body(res, "raw".ptr, 3);
    }

    static extern (C) void rawMw(cwist_http_request* req, cwist_http_response* res, cwist_handler_func next)
    {
        cwist_http_response_header_add(res, "X-Raw-Mw", "1");
        next(req, res);
    }

    static extern (C) void raw404(cwist_http_request* req, cwist_http_response* res, cwist_http_status_t status)
    {
        cwist_http_response_set_body(res, "raw 404".ptr, 7);
    }

    static extern (C) void raw405(cwist_http_request* req, cwist_http_response* res, cwist_http_status_t status)
    {
        cwist_http_response_set_body(res, "raw 405".ptr, 7);
    }

    auto app = App.create();
    app.use(&rawMw);
    assert(throws({ app.use(cast(cwist_middleware_func) null); }));
    foreach (m; [Method.get, Method.post, Method.put, Method.delete_, Method.patch])
    {
        app.routeRaw(m, "/plain", &rawHandler);
        app.routeRaw(m, "/opt", &rawHandler, CWIST_ENDPOINT_FIXED);
        app.routeRaw(m, "/named/:id", &rawHandler, 0, "named-" ~ methodName(m));
    }
    assert(throws({ app.routeRaw(Method.head, "/x", &rawHandler); }));
    assert(throws({ app.routeRaw(Method.get, "/x", &rawHandler, CWIST_ENDPOINT_FIXED, "n"); }));
    assert(throws({ app.routeRaw(Method.get, "/x", null); }));
    assert(throws({ app.get("/nul\0path", (Request, Response) {}); }));
    app.post("/d", (Request req, Response res) { res.body = "post"; })
        .put("/d", (Request req, Response res) { res.body = "put"; })
        .delete_("/d", (Request req, Response res) { res.body = "delete"; })
        .patch("/d", (Request req, Response res) { res.body = "patch"; });
    app.onErrorRaw(&raw404);
    app.onErrorRaw(405, &raw405);

    auto client = TestClient.create(app);
    foreach (path; ["/plain", "/opt", "/named/7"])
    {
        assert(cast(const(char)[]) client.get(path).body == "raw");
        assert(cast(const(char)[]) client.post(path, "b").body == "raw");
        assert(cast(const(char)[]) client.put(path, "b").body == "raw");
        assert(cast(const(char)[]) client.patch(path, "b").body == "raw");
        assert(cast(const(char)[]) client.delete_(path).body == "raw");
    }
    assert(client.get("/plain").header("X-Raw-Mw") == "1");
    assert(cast(const(char)[]) client.postJson("/d", `{"a":1}`).body == "post");
    assert(cast(const(char)[]) client.get("/nowhere").body == "raw 404");
    assert(cast(const(char)[]) client.get("/d").body == "raw 405");

    auto params = QueryMap.create();
    params.set("id", "42");
    assert(app.urlFor("named-GET", params) == "/named/42", app.urlFor("named-GET", params));
    assert(app.urlFor("no-such-route") is null);

    assert(endpointHas(CWIST_ENDPOINT_FIXED | CWIST_ENDPOINT_FILE, CWIST_ENDPOINT_FILE));
    assert(!endpointHas(CWIST_ENDPOINT_DEFAULT, CWIST_ENDPOINT_FILE));
    applyProfile();
    app.configureBdr(1 << 20, 30, 100).maxMemSpace(1 << 20);
}

unittest
{
    import std.algorithm : canFind, endsWith, startsWith;
    import std.exception : assertThrown;

    // Assets, OpenAPI, healthz, metrics, test client extras.
    auto app = App.create();
    app.assetPrefix("/build");
    app.assetAdd("css/app.css", "body{margin:0}");
    app.assetAddFile("src/app.d", __FILE_FULL_PATH__, "text/x-d");
    assert(throws({ app.assetPrefix("/late"); }));
    assert(throws({ app.assetAdd("../escape", "x"); }));
    assert(throws({ app.assetAddFile("missing.txt", "/nonexistent/cwist-d"); }));
    auto url = app.assetUrl("css/app.css");
    assert(url.startsWith("/build/css/app.") && url.endsWith(".css"), url);
    assert(app.assetUrl("unknown") is null);

    app.enableOpenApi("/spec.json", OpenApiMeta("D API", "2.0.0", "test", "/v2"));
    app.enableHealthz().enableMetrics();
    app.get("/users/:id", (Request req, Response res) { res.body = req.pathParam("id"); });
    app.openApiAnnotate("GET", "/users/:id", "One user", "users");
    app.post("/upload", (Request req, Response res) {
        auto mp = req.multipart();
        bool found;
        auto f = mp.field("doc", found);
        res.body = found ? f.filename.idup ~ ":" ~ cast(const(char)[]) f.data : "none";
    });
    app.get("/echo", (Request req, Response res) {
        res.body = req.header("X-One").idup ~ "|" ~ req.cookie("adhoc") ~ "|" ~ req.cookie("jar") ~ "|" ~ req.queryParam("q");
    });
    app.post("/bin", (Request req, Response res) { res.body = req.body; });

    auto client = TestClient.create(app);
    auto r = client.get(url);
    assert(r.status == 200 && cast(const(char)[]) r.body == "body{margin:0}");
    assert(r.header("Cache-Control").canFind("immutable"));
    r = client.get("/spec.json");
    auto spec = cast(const(char)[]) r.body;
    assert(spec.canFind(`"D API"`) && spec.canFind("/users/{id}") && spec.canFind("One user"), spec.idup);
    assert(client.get("/healthz").status == 200 && client.get("/live").status == 200);
    assert((cast(const(char)[]) client.get("/metrics").body).canFind("# TYPE"));
    r = client.postMultipart("/upload", "doc", "a.txt", "text/plain", "file body");
    assert(cast(const(char)[]) r.body == "a.txt:file body", (cast(const(char)[]) r.body).idup);

    client.setCookie("jar", "kept");
    assert(client.cookie("jar") == "kept" && client.cookie("none") is null);
    r = client.request(Method.get, "/echo", TestRequest(null, null, [["X-One", "1"]], [["adhoc", "once"]], "q=z"));
    assert(cast(const(char)[]) r.body == "1|once|kept|z", (cast(const(char)[]) r.body).idup);
    r = client.request(Method.post, "/bin", TestRequest("a\0b", "application/octet-stream"));
    assert(r.body == [cast(ubyte) 'a', 0, 'b']);
    client.clearCookies();
    assert(client.cookie("jar") is null);
    assertThrown!CwistException(client.get("/a\0b"));

    // Request and response objects through the pipeline.
    auto req = OwnedRequest.parse("GET /users/9 HTTP/1.1\r\nHost: h\r\n\r\n");
    auto res = OwnedResponse.create();
    app.dispatch(req, res);
    assert(res.status == 200 && cast(const(char)[]) res.body == "9");
}

unittest
{
    import std.algorithm : canFind, startsWith;
    import std.exception : assertThrown;

    auto app = App.create();
    app.get("/chunks", (Request req, Response res) {
        res.streamBegin();
        res.streamWrite("one");
        res.streamWrite("two");
    });
    app.post("/len", (Request req, Response res) {
        import std.conv : to;

        res.body = req.body.length.to!string;
    });

    string[] pieces;
    assert(app.dispatchStream("GET /chunks HTTP/1.1\r\nHost: h\r\n\r\n", (scope const(ubyte)[] c) {
            pieces ~= (cast(const(char)[]) c).idup;
            return true;
        }));
    assert(pieces.length >= 3 && pieces[0].startsWith("HTTP/1.1 200"), pieces[0]);
    import std.array : join;

    assert(pieces.join.canFind("3\r\none\r\n3\r\ntwo\r\n0\r\n\r\n"), pieces.join);

    // The sink stops the dispatch; an exception from it comes back out.
    int calls;
    assert(!app.dispatchStream("GET /chunks HTTP/1.1\r\nHost: h\r\n\r\n", (scope const(ubyte)[] c) {
            calls++;
            return false;
        }));
    assert(calls == 1);
    assertThrown!Exception(app.dispatchStream("GET /chunks HTTP/1.1\r\nHost: h\r\n\r\n",
            (scope const(ubyte)[] c) { if (c.length) throw new Exception("sink failed"); return true; }));
    assertThrown!CwistException(app.dispatchStream("garbage", (scope const(ubyte)[] c) => true));

    auto sr = StreamRequest.begin("POST /len HTTP/1.1\r\nHost: h\r\nContent-Length: 10\r\n\r\n");
    sr.feed("01234");
    assertThrown!CwistException(sr.end()); // short body
    sr.feed("56789");
    assertThrown!CwistException(sr.feed("x")); // past Content-Length
    sr.end();
    string all;
    assert(sr.dispatch(app, (scope const(ubyte)[] c) { all ~= cast(const(char)[]) c; return true; }));
    assert(all.canFind("\r\n\r\n10"), all);
    // Use after dispatch is refused instead of touching the consumed handle.
    assertThrown!CwistException(sr.feed("x"));
    assertThrown!CwistException(sr.dispatch(app, (scope const(ubyte)[] c) => true));
}

unittest
{
    import std.exception : assertThrown;

    // A streaming request that is never dispatched is released.
    auto sr = StreamRequest.begin("POST /x HTTP/1.1\r\nHost: h\r\nContent-Length: 4\r\n\r\n");
    sr.feed("ab");
    sr.close();
    sr.close();
    assertThrown!CwistException(sr.feed("cd"));
    {
        auto dropped = StreamRequest.begin("POST /x HTTP/1.1\r\nHost: h\r\nContent-Length: 4\r\n\r\n");
        dropped.feed("ab"); // the destructor releases it
    }

    // The app of a request.
    auto app = App.create();
    assert(!app.isNull);
    bool same;
    app.get("/who", (Request req, Response res) {
        auto mine = requestApp(req);
        same = !mine.isNull && mine.ptr is app.ptr;
        res.body = "ok";
    });
    assert(app.dispatch("GET /who HTTP/1.1\r\nHost: h\r\n\r\n").length > 0 && same);
    auto lone = OwnedRequest.parse("GET / HTTP/1.1\r\nHost: h\r\n\r\n");
    assert(requestApp(lone).isNull);

    // Non-blocking WebSocket routes: registration and its failure paths.
    app.wsAsync("/ws", (AsyncWebSocket ws, Frame f) {}, (AsyncWebSocket ws) {}, (AsyncWebSocket ws) {});
    app.wsAsync("/ws", (AsyncWebSocket ws, Frame f) {}); // replaces the route and releases its delegates
    // ECH: the call fails unless the TLS library implements it; it must not crash either way.
    try
        app.useEch(null, null);
    catch (CwistException)
    {
    }
    assertThrown!CwistException({ app.wsAsync("/ws", null); }());
    assertThrown!CwistException({ app.wsAsync("/a\0b", (AsyncWebSocket ws, Frame f) {}); }());
}
