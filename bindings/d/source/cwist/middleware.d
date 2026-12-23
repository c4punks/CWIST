/**
 * Built-in middleware (request id, access log, rate limit, metrics, CORS,
 * JWT, compression, WAF, CSRF, sessions, OpenTelemetry), sessions, flash
 * messages and compression backends.
 *
 * The factories return a C middleware (`cwist_middleware_func`); register it
 * with `App.use`. A factory that fails throws instead of returning null.
 */
module cwist.middleware;

import cwist.app;
import cwist.base;
import cwist.c;
import cwist.http;

private cwist_middleware_func made(cwist_middleware_func mw, string what) @safe
{
    if (mw is null)
        throw new CwistException(what ~ " could not be created");
    return mw;
}

/// Adds an X-Request-Id header to every response (and request, when missing).
cwist_middleware_func requestIdMiddleware() @trusted
{
    return made(cwist_mw_request_id(null), "request id middleware");
}

/// Access log line formats.
enum AccessLogFormat : cwist_log_format_t
{
    common = CWIST_LOG_COMMON,
    combined = CWIST_LOG_COMBINED,
    json = CWIST_LOG_JSON,
}

/// Writes one access log line per request to stdout.
cwist_middleware_func accessLogMiddleware(AccessLogFormat format = AccessLogFormat.common) @trusted
{
    return made(cwist_mw_access_log(format), "access log middleware");
}

/**
 * Per-IP fixed-window rate limit kept in process memory; answers 429 past
 * the limit. 0 or less selects 60 requests per minute. Each call takes one
 * of a small fixed number of configuration slots.
 */
cwist_middleware_func rateLimitMiddleware(int requestsPerMinute) @trusted
{
    return made(cwist_mw_rate_limit_ip(requestsPerMinute), "rate limit middleware");
}

/// Clears the in-process rate limit table.
void rateLimitReset() @trusted
{
    cwist_mw_rate_limit_reset();
}

/// Counts requests and durations for the /metrics endpoint.
cwist_middleware_func metricsMiddleware() @trusted
{
    return made(cwist_mw_metrics(), "metrics middleware");
}

/// Same-origin-only CORS: sends no Access-Control-Allow-Origin.
cwist_middleware_func corsMiddleware() @trusted
{
    return made(cwist_mw_cors(), "CORS middleware");
}

/**
 * CORS for one exact origin, or every origin with "*". Preflights get 204.
 * At most eight distinct origins per process.
 */
cwist_middleware_func corsMiddleware(scope const(char)[] allowedOrigin) @trusted
{
    return made(cwist_mw_cors_allow_origin(cz(allowedOrigin)), "CORS middleware");
}

/// Settings of `corsMiddleware(CorsConfig)`.
struct CorsConfig
{
    string[] allowedOrigins; /// required (non-empty)
    bool allowCredentials;
    string allowedMethods; /// null: default methods
    string allowedHeaders; /// null: default headers
    int maxAgeSeconds = -1; /// < 0: 86400
}

/**
 * CORS with an explicit origin allowlist, credentials flag, allowed methods
 * and headers, and preflight max-age. Wildcard "*" is rejected when
 * `allowCredentials` is true.
 */
cwist_middleware_func corsMiddleware(CorsConfig cfg) @trusted
{
    enforceCwist(cfg.allowedOrigins.length > 0, "CORS config requires at least one allowed origin");
    auto origins = czArray(cfg.allowedOrigins);
    return made(cwist_mw_cors_config(origins, cfg.allowedOrigins.length, cfg.allowCredentials,
            czOpt(cfg.allowedMethods), czOpt(cfg.allowedHeaders), cfg.maxAgeSeconds),
            "CORS config middleware");
}

/**
 * Bearer-token authentication with an HMAC-SHA256 secret; answers 401
 * without a valid token. The secret is copied by C. At most eight distinct
 * secrets per process; the same secret again returns the same middleware.
 */
cwist_middleware_func jwtAuthMiddleware(scope const(char)[] secret) @trusted
{
    return made(cwist_mw_jwt_auth(cz(secret)), "JWT middleware");
}

/**
 * Compresses response bodies of at least `minBodySize` bytes with a
 * registered backend chosen from Accept-Encoding. The threshold is shared
 * by every registration; `App.useCompression` gives each its own.
 */
cwist_middleware_func compressMiddleware(size_t minBodySize) @trusted
{
    return made(cwist_mw_compress(minBodySize), "compression middleware");
}

/// Appends compression middleware with its own threshold to `app`.
ref App useCompression(return ref App app, size_t minBodySize) @trusted
{
    void* ctx;
    cwist_middleware_ctx_destroy_func destroy;
    auto mw = cwist_mw_compress_ex(minBodySize, &ctx, &destroy);
    if (mw is null)
        throw new CwistException("compression middleware could not be created");
    return app.use(mw, ctx, destroy);
}

/// Signature-based request screening; a rejected request gets 400.
cwist_middleware_func wafMiddleware() @trusted
{
    return made(cwist_mw_waf_lite(), "WAF middleware");
}

/// Whether `input` passes the WAF signatures.
bool wafIsSafe(scope const(void)[] input) @trusted
{
    return cwist_waf_is_safe(cast(const(char)*) input.ptr, input.length);
}

/// Adds a custom signature pattern to the process-wide WAF ruleset.
void wafAddRule(scope const(char)[] pattern) @trusted
{
    enforceCwist(cwist_waf_add_rule(cz(pattern)) == 0, "cwist_waf_add_rule failed");
}

/// Toggles WAF audit (detect-only) mode process-wide.
void wafSetAuditMode(bool auditOnly) @trusted
{
    cwist_waf_set_audit_mode(auditOnly);
}

/// HTML-escapes `input` for output.
string sanitizeHtml(scope const(char)[] input) @trusted
{
    auto p = cwist_sanitize_html(cz(input));
    if (p is null)
        throw new CwistException("cwist_sanitize_html failed");
    return takeCString(p);
}

/**
 * Double-submit-cookie CSRF protection. Create it before the server starts.
 * Tokens are signed with the app's session secret (`useSession`).
 */
cwist_middleware_func csrfMiddleware(ref App app) @trusted
{
    return made(cwist_mw_csrf(app.ptr), "CSRF middleware");
}

/// CSRF token of the current request (behind `csrfMiddleware`), or null.
const(char)[] csrfToken(Request req) @trusted
{
    return cstr(cwist_csrf_token(req.ptr));
}

/// Generates a fresh CSRF token, sets the cookie on `res`, and updates `req`.
void csrfRotateToken(Request req, Response res) @trusted
{
    check(cwist_csrf_rotate_token(req.ptr, res.live()), "cwist_csrf_rotate_token failed");
}

/// Exporter settings of `otelMiddleware`; empty fields select the defaults.
struct OtelConfig
{
    string endpoint; /// OTLP/HTTP traces URL
    string serviceName;
    size_t queueCap;
    size_t batchSize;
}

/**
 * Records one server span per request and exports them as OTLP/HTTP JSON
 * from a background thread. One exporter per process: the first call fixes
 * the configuration.
 */
cwist_middleware_func otelMiddleware(OtelConfig cfg = OtelConfig.init) @trusted
{
    auto c = zeroed!cwist_otel_cfg_t;
    c.endpoint = cfg.endpoint.length ? cz(cfg.endpoint) : null;
    c.service_name = cfg.serviceName.length ? cz(cfg.serviceName) : null;
    c.queue_cap = cfg.queueCap;
    c.batch_size = cfg.batchSize;
    return made(cwist_mw_otel_trace(&c), "OpenTelemetry middleware");
}

/// Trace id (32 hex characters) of the span opened for `req`, or null.
const(char)[] otelTraceId(Request req) @trusted
{
    return cstr(cwist_mw_otel_get_trace_id(req.ptr));
}

/// Sets or updates a custom HTTP header on OTLP/HTTP span exports; null `value` removes it.
void otelSetHeader(scope const(char)[] name, scope const(char)[] value) @trusted
{
    check(cwist_otel_set_header(cz(name), czOpt(value)), "cwist_otel_set_header failed");
}

// --- Compression backends ---------------------------------------------------------

/// The built-in compression backends.
enum Compression
{
    gzip,
    deflate,
    brotli,
    zstd,
}

/// The C descriptor of a built-in backend.
const(cwist_compress_backend)* compressionBackend(Compression c) @trusted
{
    final switch (c)
    {
    case Compression.gzip:
        return cwist_compress_backend_gzip();
    case Compression.deflate:
        return cwist_compress_backend_deflate();
    case Compression.brotli:
        return cwist_compress_backend_brotli();
    case Compression.zstd:
        return cwist_compress_backend_zstd();
    }
}

/// Makes a built-in backend available to the compression middleware.
void registerCompression(Compression c) @trusted
{
    cwist_compress_register_backend(cast(cwist_compress_backend*) compressionBackend(c));
}

/**
 * Registers a custom backend. The descriptor and its functions must stay
 * valid for the life of the process (a `static` or `__gshared` value).
 */
void registerCompression(const(cwist_compress_backend)* backend) @system
{
    cwist_compress_register_backend(cast(cwist_compress_backend*) backend);
}

/// Removes every registered backend.
void unregisterAllCompression() @trusted
{
    cwist_compress_unregister_all();
}

// --- Sessions -----------------------------------------------------------------------

/**
 * Enables signed cookie sessions. A null `secret` generates a random one
 * (sessions then do not survive a restart).
 */
ref App useSession(return ref App app, scope const(char)[] secret = null) @trusted
{
    if (cwist_app_use_session(app.ptr, czOpt(secret)) != 0)
        throw new CwistException("cwist_app_use_session failed");
    return app;
}

/// Session cookie name (default "cwist_session").
ref App sessionName(return ref App app, scope const(char)[] name) @trusted
{
    cwist_app_set_session_name(app.ptr, cz(name));
    return app;
}

/// Session lifetime in seconds (default one day).
ref App sessionMaxAge(return ref App app, int seconds) @trusted
{
    cwist_app_set_session_max_age(app.ptr, seconds);
    return app;
}

/// Loads the session before the handler and writes the cookie after it.
cwist_middleware_func sessionMiddleware(ref App app) @trusted
{
    return made(cwist_mw_session(app.ptr), "session middleware");
}

/**
 * The session of the current request. A borrowed view: the request owns the
 * session and destroys it, so the view is valid for the handler call only.
 * Values returned by `get` are borrowed until the key changes.
 */
struct Session
{
    private cwist_session_t* raw;

    cwist_session_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /// False when the request has no session (no middleware and no `startSession`).
    bool valid() const @safe pure nothrow @nogc
    {
        return raw !is null;
    }

    private cwist_session_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("request has no session");
        return raw;
    }

    /// Value for `key`, or null.
    const(char)[] get(scope const(char)[] key) @trusted
    {
        return cstr(cwist_session_get(live(), cz(key)));
    }

    /// Stores a copy of `value`.
    void set(scope const(char)[] key, scope const(char)[] value) @trusted
    {
        if (cwist_session_set(live(), cz(key), cz(value)) != 0)
            throw new CwistException("cwist_session_set failed");
    }

    void remove(scope const(char)[] key) @trusted
    {
        cwist_session_delete(live(), cz(key));
    }

    /// Marks the session for removal; the cookie is cleared on commit.
    void invalidate() @trusted
    {
        cwist_session_invalidate(live());
    }

    /**
     * Writes the session cookie to `res`. The session middleware does this
     * after the handler; call it yourself only with `startSession`. Throws
     * when the cookie would exceed 4096 bytes.
     */
    void commit(Response res) @trusted
    {
        if (cwist_session_commit(live(), res.live()) != 0)
            throw new CwistException("session cookie is too large");
    }
}

/// The session the session middleware attached to `req` (check `valid`).
Session session(Request req) @trusted
{
    return Session(req.ptr is null ? null : cast(cwist_session_t*) req.ptr.session);
}

/**
 * Loads or creates the session of `req` without the middleware. The request
 * owns the result. Call `commit` before the handler returns.
 */
Session startSession(ref App app, Request req, Response res) @trusted
{
    auto s = cwist_session_start(app.ptr, req.ptr, res.live());
    if (s is null)
        throw new CwistException("cwist_session_start failed");
    return Session(s);
}

/**
 * A session taken away from its request with `detachSession`. Owns the C
 * session: the destructor (or `close`) destroys it. Non-copyable. It may be
 * used from another thread, by one thread at a time, and must be closed
 * before the app that started it is destroyed.
 */
struct OwnedSession
{
    Session view;
    alias view this;

    @disable this(this);

    ~this() @trusted
    {
        close();
    }

    /// Destroys the session. Idempotent; later calls on it throw.
    void close() @trusted
    {
        if (view.raw !is null)
        {
            cwist_session_destroy(view.raw);
            view.raw = null;
        }
    }
}

/**
 * Takes the session of `req` away from the request, for work that outlives
 * it. The request has no session afterwards: the session middleware writes
 * no cookie for it (call `commit` with the response yourself, before it is
 * sent, when changes must reach the client), and the flash helpers do
 * nothing for the rest of the request. The result is not `valid` when the
 * request had no session. Call it on the thread handling the request.
 */
OwnedSession detachSession(Request req) @trusted
{
    OwnedSession s;
    s.view.raw = cwist_session_detach(req.ptr);
    return s;
}

// --- Flash messages -----------------------------------------------------------------

/// Sets a one-time message on the request and its session.
void flash(Request req, scope const(char)[] key, scope const(char)[] value) @trusted
{
    cwist_flash_set(req.ptr, cz(key), cz(value));
}

/// Reads and consumes a flash message; null when there is none.
string flashTake(Request req, scope const(char)[] key) @trusted
{
    // Declared const, but the caller owns the returned copy.
    return takeCString(cast(char*) cwist_flash_get(req.ptr, cz(key)));
}

/// Reads a flash message without consuming it; null when there is none.
string flashPeek(Request req, scope const(char)[] key) @trusted
{
    return cstr(cwist_flash_peek(req.ptr, cz(key))).idup;
}

/// Consumes every flash message into a JSON object string; null when there is none.
string flashTakeAllJson(Request req) @trusted
{
    return takeCString(cwist_flash_pop_all_json(req.ptr));
}

// --- Tests ---------------------------------------------------------------------------

unittest
{
    import std.algorithm : canFind, startsWith;
    import std.exception : assertThrown;

    assert(wafIsSafe("hello world"));
    assert(!wafIsSafe("1 UNION SELECT password FROM users"));
    wafAddRule("cwist-d-custom-bad-rule");
    assert(!wafIsSafe("payload cwist-d-custom-bad-rule here"));
    wafSetAuditMode(true);
    wafSetAuditMode(false);
    assert(sanitizeHtml("<b>&</b>") == "&lt;b&gt;&amp;&lt;/b&gt;", sanitizeHtml("<b>&</b>"));
    assert(compressionBackend(Compression.gzip) !is null);
    assert(cstr(compressionBackend(Compression.zstd).encoding_name) == "zstd");
    assertThrown!CwistException(jwtAuthMiddleware(""));

    auto app = App.create();
    app.use(requestIdMiddleware());
    app.use(corsMiddleware("https://app.example"));
    app.use(wafMiddleware());
    app.use(metricsMiddleware());
    app.useSession("0123456789abcdef0123456789abcdef").sessionName("sid").sessionMaxAge(600);
    app.use(sessionMiddleware(app));
    app.get("/visit", (Request req, Response res) {
        auto s = req.session;
        assert(s.valid);
        auto n = s.get("n");
        s.set("n", n is null ? "1" : n.idup ~ "1");
        if (req.queryParam("flash").length)
            req.flash("notice", "saved");
        res.body = s.get("n");
    });
    app.get("/notice", (Request req, Response res) {
        auto peeked = req.flashPeek("notice");
        auto taken = req.flashTake("notice");
        assert(peeked == taken);
        res.body = taken is null ? "none" : taken;
    });
    app.get("/all", (Request req, Response res) {
        req.flash("a", "1");
        auto json = req.flashTakeAllJson();
        res.body = json is null ? "{}" : json;
    });
    app.get("/logout", (Request req, Response res) {
        auto s = req.session;
        s.remove("n");
        s.invalidate();
        res.body = "bye";
    });
    app.get("/nosession", (Request req, Response res) {
        Session none;
        assert(!none.valid);
        none.get("x"); // throws: answered with 500
    });

    auto client = TestClient.create(app);
    auto r = client.get("/visit?flash=1");
    assert(r.status == 200 && cast(const(char)[]) r.body == "1");
    assert(r.header("X-Request-Id") !is null);
    assert(client.cookie("sid") !is null);
    r = client.get("/visit");
    assert(cast(const(char)[]) r.body == "11");
    r = client.get("/notice");
    assert(cast(const(char)[]) r.body == "saved", (cast(const(char)[]) r.body).idup);
    r = client.get("/notice");
    assert(cast(const(char)[]) r.body == "none");
    r = client.get("/all");
    assert((cast(const(char)[]) r.body).canFind(`"a":"1"`));
    r = client.get("/logout");
    assert(cast(const(char)[]) r.body == "bye");
    r = client.get("/visit");
    assert(cast(const(char)[]) r.body == "1");
    r = client.get("/nosession");
    assert(r.status == 500);
    r = client.get("/visit?q=1%20UNION%20SELECT%20password%20FROM%20users");
    assert(r.status == 400);
    r = client.request(Method.get, "/visit", TestRequest(null, null, [["Origin", "https://app.example"]]));
    assert(r.header("Access-Control-Allow-Origin") == "https://app.example");
}

unittest
{
    import std.algorithm : canFind;

    // Manual session handling, CSRF and compression.
    auto app = App.create();
    app.useSession("0123456789abcdef0123456789abcdef");
    app.use(csrfMiddleware(app));
    registerCompression(Compression.gzip);
    registerCompression(Compression.deflate);
    registerCompression(Compression.brotli);
    registerCompression(Compression.zstd);
    scope (exit)
        unregisterAllCompression();
    app.useCompression(16);
    app.get("/form", (Request req, Response res) {
        auto s = startSession(app, req, res);
        s.set("seen", "yes");
        s.commit(res);
        res.body = req.csrfToken;
    });
    app.post("/submit", (Request req, Response res) { res.body = "accepted"; });
    app.post("/rotate", (Request req, Response res) {
        csrfRotateToken(req, res);
        res.body = req.csrfToken;
    });
    app.get("/big", (Request req, Response res) {
        char[] big = new char[4096];
        big[] = 'a';
        res.send(200, "text/plain", big);
    });

    auto client = TestClient.create(app);
    auto r = client.get("/form");
    auto token = (cast(const(char)[]) r.body).idup;
    assert(token.length && client.cookie("csrf_token") !is null);
    assert(client.cookie("cwist_session") !is null);
    r = client.post("/submit", "x=1");
    assert(r.status == 403, "a POST without the token must be refused");
    // CSRF tokens are bound to the session ID once a session cookie exists, so
    // the pre-session token from /form rotates on the first request carrying
    // cwist_session.
    auto sessionToken = client.cookie("csrf_token").idup;
    assert(sessionToken.length && sessionToken != token);
    r = client.request(Method.post, "/submit", TestRequest("x=1", "text/plain", [["X-CSRF-Token", sessionToken]]));
    assert(r.status == 200 && cast(const(char)[]) r.body == "accepted");
    r = client.request(Method.post, "/rotate", TestRequest("", "text/plain", [["X-CSRF-Token", sessionToken]]));
    assert(r.status == 200 && r.body.length > 0 && cast(const(char)[]) r.body != sessionToken);
    r = client.request(Method.get, "/big", TestRequest(null, null, [["Accept-Encoding", "gzip"]]));
    assert(r.header("Content-Encoding") == "gzip" && r.body.length < 4096);
    r = client.request(Method.get, "/big", TestRequest(null, null, [["Accept-Encoding", "zstd"]]));
    assert(r.header("Content-Encoding") == "zstd");
    r = client.get("/big");
    assert(r.header("Content-Encoding") is null && r.body.length == 4096);
}

unittest
{
    // Shared-threshold compression, plain CORS, access log, rate limit, JWT, OpenTelemetry.
    auto app = App.create();
    app.use(corsMiddleware());
    assert(corsMiddleware(CorsConfig(["https://a.example", "https://b.example"], true, "GET, POST", "X-Test", 600)) !is null);
    assert(throws({ corsMiddleware(CorsConfig.init); }));
    assert(throws({ corsMiddleware(CorsConfig(["*"], true)); }));
    otelSetHeader("X-Tenant", "d-test");
    otelSetHeader("X-Tenant", null);
    assert(throws({ otelSetHeader("Bad\r\n", "v"); }));
    app.use(compressMiddleware(1 << 20));
    app.use(rateLimitMiddleware(2));
    app.use(otelMiddleware(OtelConfig("http://127.0.0.1:9/v1/traces", "cwist-d-test")));
    string traceId;
    app.get("/t", (Request req, Response res) {
        traceId = req.otelTraceId.idup;
        res.body = "ok";
    });
    auto client = TestClient.create(app);
    assert(client.get("/t").status == 200);
    assert(traceId.length == 32, traceId);
    rateLimitReset(); // the limit itself needs a peer address: see the socket tests

    auto secured = App.create();
    secured.use(jwtAuthMiddleware("0123456789abcdef0123456789abcdef"));
    secured.get("/me", (Request req, Response res) { res.body = "in"; });
    auto c2 = TestClient.create(secured);
    assert(c2.get("/me").status == 401);
    assert(accessLogMiddleware(AccessLogFormat.json) !is null);
}

unittest
{
    import cwist.app : TestClient;
    import std.algorithm : canFind;

    // A session detached from its request outlives the handler.
    auto app = App.create();
    app.useSession("0123456789abcdef0123456789abcdef").sessionName("sid");
    app.use(sessionMiddleware(app));
    OwnedSession kept;
    app.get("/take", (Request req, Response res) {
        req.session.set("who", "ada");
        auto mine = detachSession(req);
        assert(mine.valid && !req.session.valid);
        assert(!detachSession(req).valid); // nothing left to take
        mine.set("later", "yes");
        mine.commit(res); // the middleware no longer writes the cookie
        import core.lifetime : move;

        kept = move(mine);
        res.body = "taken";
    });
    app.get("/read", (Request req, Response res) {
        auto s = req.session;
        res.body = s.get("who").idup ~ "/" ~ s.get("later").idup;
    });
    auto client = TestClient.create(app);
    assert(client.get("/take").body == "taken");
    assert(kept.valid && kept.get("who") == "ada" && kept.get("later") == "yes");
    assert(client.get("/read").body == "ada/yes"); // the cookie carried both values
    kept.close();
    kept.close();
    assert(!kept.valid);
    import std.exception : assertThrown;

    assertThrown!CwistException(kept.get("who"));
}
