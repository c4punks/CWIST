/**
 * Operations: configuration, logging, health probes, metrics and the reply
 * cache (Big Dumb Reply).
 */
module cwist.ops;

import cwist.base;
import cwist.c;
import cwist.http;

import core.memory : GC;

// --- Configuration -------------------------------------------------------------------

/**
 * Key/value configuration loaded from `.env`-style files and environment
 * variables. Owns the C object; not copyable. Values returned by `get` are
 * borrowed until the key is set again. Not thread-safe.
 */
struct Config
{
    private cwist_config* raw;

    @disable this(this);

    static Config create() @trusted
    {
        Config c;
        c.raw = cwist_config_create();
        if (c.raw is null)
            throw new CwistException("cwist_config_create failed");
        return c;
    }

    ~this() @trusted
    {
        if (raw !is null)
        {
            cwist_config_destroy(raw);
            raw = null;
        }
    }

    cwist_config* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /// Loads every environment variable whose name starts with `prefix`.
    void loadEnv(scope const(char)[] prefix) @trusted
    {
        cwist_config_load_env(raw, cz(prefix));
    }

    /// Loads `KEY=value` lines from a file; a missing file loads nothing.
    void loadFile(scope const(char)[] path) @trusted
    {
        cwist_config_load_file(raw, cz(path));
    }

    /// Value for `key`, or null.
    const(char)[] get(scope const(char)[] key) @trusted
    {
        return cstr(cwist_config_get(raw, cz(key)));
    }

    int getInt(scope const(char)[] key, int defaultValue) @trusted
    {
        return cwist_config_get_int(raw, cz(key), defaultValue);
    }

    bool getBool(scope const(char)[] key, bool defaultValue) @trusted
    {
        return cwist_config_get_bool(raw, cz(key), defaultValue);
    }

    void set(scope const(char)[] key, scope const(char)[] value) @trusted
    {
        cwist_config_set(raw, cz(key), cz(value));
    }
}

// --- Logging -------------------------------------------------------------------------

/// Log levels, matching `cwist_log_level_t`.
enum LogLevel : cwist_log_level_t
{
    debug_ = CWIST_LOG_DEBUG,
    info = CWIST_LOG_INFO,
    warn = CWIST_LOG_WARN,
    error = CWIST_LOG_ERROR,
}

/**
 * A named logger. Owns the C object; not copyable. Messages are passed to C
 * as data, never as a format string. May be used from several threads.
 */
struct Logger
{
    private cwist_logger* raw;

    @disable this(this);

    static Logger create(scope const(char)[] name) @trusted
    {
        Logger l;
        l.raw = cwist_logger_create(cz(name));
        if (l.raw is null)
            throw new CwistException("cwist_logger_create failed");
        return l;
    }

    ~this() @trusted
    {
        if (raw !is null)
        {
            cwist_logger_destroy(raw);
            raw = null;
        }
    }

    cwist_logger* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /// Minimum level that is written.
    void level(LogLevel l) @trusted
    {
        cwist_logger_set_level(raw, l);
    }

    void colors(bool enabled) @trusted
    {
        cwist_logger_set_colors(raw, enabled);
    }

    void log(LogLevel l, scope const(char)[] message) @trusted
    {
        cwist_logger_log(raw, l, "%s", cz(message));
    }

    void debug_(scope const(char)[] message) @trusted
    {
        cwist_logger_debug(raw, "%s", cz(message));
    }

    void info(scope const(char)[] message) @trusted
    {
        cwist_logger_info(raw, "%s", cz(message));
    }

    void warn(scope const(char)[] message) @trusted
    {
        cwist_logger_warn(raw, "%s", cz(message));
    }

    void error(scope const(char)[] message) @trusted
    {
        cwist_logger_error(raw, "%s", cz(message));
    }
}

/**
 * Starts the background log writer (logger lines and the access log).
 * `bufferBytes` 0 selects 256 KiB per stream. Returns false when it could
 * not start; logging then stays synchronous.
 */
bool logAsyncStart(size_t bufferBytes = 0) @trusted
{
    return cwist_log_async_start(bufferBytes);
}

/// Blocks until every queued line is written.
void logAsyncFlush() @trusted
{
    cwist_log_async_flush();
}

/// Writes queued lines, stops the writer and returns to synchronous output.
void logAsyncStop() @trusted
{
    cwist_log_async_stop();
}

bool logAsyncActive() @trusted
{
    return cwist_log_async_active();
}

// --- Health probes -------------------------------------------------------------------

/// Probe outcome, matching `cwist_health_status_t`.
enum Health : cwist_health_status_t
{
    ok = CWIST_HEALTH_OK,
    degraded = CWIST_HEALTH_DEGRADED,
    fail = CWIST_HEALTH_FAIL,
}

/// What a probe reports.
struct ProbeResult
{
    Health status;
    string message; /// optional detail
    string name; /// filled in by `runHealthProbes`
}

alias HealthProbe = ProbeResult delegate();

private struct ProbeBox
{
    HealthProbe fn;
    const(char)* name;
}

// C reads the name and message of a probe result after the probe returned,
// and after its context may have been released. They are therefore kept in
// one process-wide table of distinct texts that is never freed. Bounded.
private enum maxProbeTexts = 256;
private __gshared const(char)*[string] probeTexts;
private static immutable droppedMessage = "(message dropped: too many distinct probe messages)";

private const(char)* internProbeText(scope const(char)[] text, bool always) @trusted
{
    synchronized
    {
        if (auto p = text in probeTexts)
            return *p;
        if (!always && probeTexts.length >= maxProbeTexts)
            return droppedMessage.ptr;
        auto copy = cwistDup(cz(text)[0 .. text.length]);
        probeTexts[text.idup] = copy;
        return copy;
    }
}

private extern (C) cwist_health_probe_t probeTrampoline(void* ctx) nothrow
{
    auto box = cast(Box!ProbeBox*) ctx;
    auto r = zeroed!cwist_health_probe_t;
    r.name = box.fn.name;
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
    {
        auto got = box.fn.fn();
        r.status = got.status;
        if (got.message.length)
            r.message = internProbeText(got.message, false);
    }
    catch (Throwable)
    {
        r.status = CWIST_HEALTH_FAIL;
        r.message = "probe threw";
    }
    return r;
}

/**
 * Registers a health probe under `name` (at most 16 per process); the same
 * name again replaces the probe. Probes run when /healthz is requested, on
 * the thread serving that request, possibly several at once. A probe that
 * throws reports `fail`.
 *
 * The delegate is released when the probe is unregistered or replaced (once
 * an evaluation that is still running has finished); a probe still
 * registered at exit is not released. C reads a result's name and message
 * after the probe returned, so the wrapper keeps one copy of each distinct
 * name and message for the life of the process (up to 256 texts; later new
 * messages are replaced by a fixed text): return a small set of messages.
 */
void registerHealthProbe(string name, HealthProbe probe) @trusted
{
    if (probe is null)
        throw new CwistException("probe is null");
    auto cname = internProbeText(name, true);
    // On failure C has already run the release hook.
    if (!cwist_healthz_register_ex(cname, &probeTrampoline, rootBox(ProbeBox(probe, cname)), &releaseBox))
        throw new CwistException("health probe registry is full");
}

/// Stops running the probe registered under `name`.
void unregisterHealthProbe(scope const(char)[] name) @trusted
{
    cwist_healthz_unregister(cz(name));
}

/// Runs every registered probe; `overall` is the aggregate.
ProbeResult[] runHealthProbes(out Health overall) @trusted
{
    cwist_health_probe_t[16] probes;
    size_t count;
    cwist_health_status_t all;
    cwist_healthz_run(probes.ptr, probes.length, &count, &all);
    overall = cast(Health) all;
    if (count > probes.length)
        count = probes.length;
    auto results = new ProbeResult[count];
    foreach (i, ref p; probes[0 .. count])
        results[i] = ProbeResult(cast(Health) p.status, cstr(p.message).idup, cstr(p.name).idup);
    return results;
}

/// Fills `res` with the /healthz JSON (200 when everything is ok, 503 otherwise).
void serveHealthz(Response res) @trusted
{
    cwist_app_healthz(res.ptr);
}

// --- Metrics -------------------------------------------------------------------------

/**
 * The process-wide metrics registry (`cwist_metric_id_t` identifiers such as
 * `CWIST_METRIC_REQUESTS_TOTAL`). Every operation is atomic and may be
 * called from any thread.
 */
struct Metrics
{
    static void inc(cwist_metric_id_t id) @trusted
    {
        cwist_metric_inc(cwist_metrics_registry(), id);
    }

    static void add(cwist_metric_id_t id, ulong delta) @trusted
    {
        cwist_metric_add(cwist_metrics_registry(), id, delta);
    }

    /// Sets a gauge.
    static void set(cwist_metric_id_t id, double value) @trusted
    {
        cwist_metric_set_f64(cwist_metrics_registry(), id, value);
    }

    /// Records one observation (sum and count).
    static void observe(cwist_metric_id_t id, double value) @trusted
    {
        cwist_metric_observe_f64(cwist_metrics_registry(), id, value);
    }

    /// Raw stored value: counters and gauges are scaled by 1000.
    static ulong load(cwist_metric_id_t id) @trusted
    {
        return cwist_metric_load(cwist_metrics_registry(), id);
    }

    /// Zeroes every metric.
    static void reset() @trusted
    {
        cwist_metrics_reset(cwist_metrics_registry());
    }

    /// Prometheus text exposition of every metric.
    static string renderPrometheus() @trusted
    {
        import core.stdc.stdlib : free;

        auto p = cwist_metrics_render_prometheus(cwist_metrics_registry());
        if (p is null)
            throw new CwistException("cwist_metrics_render_prometheus failed");
        scope (exit)
            free(p); // allocated with malloc, as the header documents
        return cstr(p).idup;
    }

    /// Fills `res` with the /metrics body and content type.
    static void serve(Response res) @trusted
    {
        cwist_metrics_serve_http(res.ptr);
    }
}

// --- Big Dumb Reply --------------------------------------------------------------------

/// Returns the new serialized response when the cached one is stale, null to keep it.
alias BdrRevalidator = const(ubyte)[] delegate();

private extern (C) bool bdrRevalidate(void* arg, void** outData, size_t* outLen,
        void function(void*)* outFree) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
    {
        auto fresh = (cast(Box!BdrRevalidator*) arg).fn();
        if (fresh is null)
            return false;
        auto block = cwist_alloc(fresh.length ? fresh.length : 1);
        if (block is null)
            return false;
        // The cache frees the block later, possibly on another thread.
        cwist_gc_scope_disown(block);
        (cast(ubyte*) block)[0 .. fresh.length] = fresh[];
        *outData = block;
        *outLen = fresh.length;
        *outFree = null; // released with cwist_free
        return true;
    }
    catch (Throwable)
        return false;
}

/**
 * A cache of serialized HTTP responses keyed by method and path. Owns the C
 * cache; not copyable. Lookups and `put` are lock-free and may run on any
 * thread; destroy it only when no other thread uses it.
 */
struct Bdr
{
    private cwist_bdr_t* raw;
    private void*[] boxes;

    @disable this(this);

    static Bdr create() @trusted
    {
        Bdr b;
        b.raw = cwist_bdr_create();
        if (b.raw is null)
            throw new CwistException("cwist_bdr_create failed");
        return b;
    }

    ~this() @trusted
    {
        if (raw !is null)
        {
            cwist_bdr_destroy(raw);
            raw = null;
        }
        foreach (b; boxes)
            unrootBox(b);
        boxes = null;
    }

    cwist_bdr_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /// Limits; 0 keeps a default.
    void limits(size_t maxBytes, long maxEntryAgeSec, ulong revalidateHits) @trusted
    {
        cwist_bdr_set_limits(raw, maxBytes, cast(time_t) maxEntryAgeSec, revalidateHits);
    }

    /// Offers a response to the learning path: served once it proved stable.
    void put(scope const(char)[] method, scope const(char)[] path, scope const(void)[] response) @trusted
    {
        cwist_bdr_put(raw, cz(method), cz(path), response.ptr, response.length);
    }

    /// Caches a response that is served from the first request on.
    void putFixed(scope const(char)[] method, scope const(char)[] path, scope const(void)[] response) @trusted
    {
        cwist_bdr_put_fixed(raw, cz(method), cz(path), response.ptr, response.length);
    }

    /**
     * Like `putFixed`, with a hook that runs on every hit (on the serving
     * thread) and may supply a new response. The delegate stays alive until
     * this cache is destroyed.
     */
    void putRevalidatable(scope const(char)[] method, scope const(char)[] path,
            scope const(void)[] response, BdrRevalidator revalidate) @trusted
    {
        auto box = rootBox(revalidate);
        boxes ~= box;
        cwist_bdr_put_revalidatable(raw, cz(method), cz(path), response.ptr, response.length,
                &bdrRevalidate, box);
    }

    /// A copy of the cached response, or null on a miss.
    immutable(ubyte)[] get(scope const(char)[] method, scope const(char)[] path) @trusted
    {
        size_t len;
        auto p = cwist_bdr_copy_get(raw, cz(method), cz(path), &len);
        if (p is null)
            return null;
        scope (exit)
            cwist_free(p);
        return (cast(ubyte*) p)[0 .. len].idup;
    }

    /**
     * Looks the response up and calls `use` with it while it is pinned (no
     * copy). The slice is valid only inside `use`. Returns false on a miss.
     */
    bool withPinned(scope const(char)[] method, scope const(char)[] path,
            scope void delegate(scope const(ubyte)[] response) use) @trusted
    {
        size_t len;
        bdr_blob_t* pin;
        auto p = cwist_bdr_get_pinned(raw, cz(method), cz(path), &len, &pin);
        if (p is null)
            return false;
        scope (exit)
            cwist_bdr_unpin(pin);
        use((cast(const(ubyte)*) p)[0 .. len]);
        return true;
    }
}

// --- Tests -----------------------------------------------------------------------------

unittest
{
    import std.file : remove, write;
    import std.path : buildPath;
    import std.process : environment;

    auto cfg = Config.create();
    cfg.set("name", "cwist");
    cfg.set("port", "8080");
    cfg.set("debug", "true");
    assert(cfg.get("name") == "cwist" && cfg.get("absent") is null);
    assert(cfg.getInt("port", 1) == 8080 && cfg.getInt("absent", 7) == 7);
    assert(cfg.getBool("debug", false) && !cfg.getBool("absent", false));
    environment["CWISTDTEST_COLOR"] = "blue";
    cfg.loadEnv("CWISTDTEST_");
    auto path = buildPath(environment.get("TMPDIR", "."), "cwist-d-config-test.env");
    write(path, "FROM_FILE=yes\n");
    scope (exit)
        remove(path);
    cfg.loadFile(path);
    assert(cfg.get("FROM_FILE") == "yes", "file value");
    bool sawEnv;
    foreach (k; ["CWISTDTEST_COLOR", "COLOR", "color"])
        if (cfg.get(k) == "blue")
            sawEnv = true;
    assert(sawEnv, "environment value");
}

unittest
{
    auto log = Logger.create("d-test");
    log.colors(false);
    log.level(LogLevel.error);
    // Below the threshold: nothing is written. '%' must not be read as a format.
    log.debug_("100% quiet %s %n");
    log.info("quiet");
    log.warn("quiet");
    log.log(LogLevel.info, "quiet");
    log.level(LogLevel.debug_);
    assert(!logAsyncActive());
    if (logAsyncStart(4096))
    {
        assert(logAsyncActive());
        logAsyncFlush();
        logAsyncStop();
    }
    assert(!logAsyncActive());
    import std.exception : assertThrown;

    assertThrown!CwistException(log.error("a\0b"));
}

unittest
{
    Health overall;
    int runs;
    {
        import std.exception : assertThrown;

        assertThrown!CwistException(registerHealthProbe("d-null", null));
    }
    registerHealthProbe("d-db", () => ProbeResult(Health.fail, "replaced below")); // released by the replacement
    registerHealthProbe("d-db", () { runs++; return ProbeResult(Health.ok); });
    registerHealthProbe("d-cache", () => ProbeResult(Health.degraded, "warming up"));
    auto results = runHealthProbes(overall);
    assert(overall == Health.degraded && runs == 1);
    bool sawCache;
    foreach (r; results)
        if (r.name == "d-cache")
        {
            sawCache = true;
            assert(r.status == Health.degraded && r.message == "warming up");
        }
    assert(sawCache);
    // Replacing a probe, and one that throws.
    registerHealthProbe("d-cache", () { if (runs) throw new Exception("down"); return ProbeResult(Health.ok); });
    results = runHealthProbes(overall);
    assert(overall == Health.fail);
    auto res = OwnedResponse.create();
    serveHealthz(res);
    assert(res.status == 503);
    unregisterHealthProbe("d-cache");
    unregisterHealthProbe("d-db");
    results = runHealthProbes(overall);
    assert(overall == Health.ok);
    foreach (r; results)
        assert(r.name != "d-db" && r.name != "d-cache");
    serveHealthz(res);
    assert(res.status == 200);
}

unittest
{
    import std.algorithm : canFind;

    Metrics.reset();
    Metrics.inc(CWIST_METRIC_REQUESTS_TOTAL);
    Metrics.add(CWIST_METRIC_REQUESTS_TOTAL, 2);
    assert(Metrics.load(CWIST_METRIC_REQUESTS_TOTAL) == 3000);
    Metrics.set(CWIST_METRIC_FLOW_WINDOW_HEALTH, 87);
    Metrics.observe(CWIST_METRIC_REQUEST_DURATION_NS, 1500);
    auto text = Metrics.renderPrometheus();
    assert(text.canFind("# TYPE"), text);
    auto res = OwnedResponse.create();
    Metrics.serve(res);
    assert(res.header("Content-Type").canFind("text/plain") && res.body.length);
    Metrics.reset();
    assert(Metrics.load(CWIST_METRIC_REQUESTS_TOTAL) == 0);
}

unittest
{
    auto bdr = Bdr.create();
    bdr.limits(1 << 20, 60, 0);
    enum reply = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nv1";
    assert(bdr.get("GET", "/a") is null);
    bdr.putFixed("GET", "/a", reply);
    assert(cast(string) bdr.get("GET", "/a") == reply);
    bool used;
    assert(bdr.withPinned("GET", "/a", (scope const(ubyte)[] r) {
            used = cast(const(char)[]) r == reply;
        }));
    assert(used);
    assert(!bdr.withPinned("GET", "/missing", (scope const(ubyte)[] r) { assert(0); }));

    int generation = 1;
    int asked;
    bdr.putRevalidatable("GET", "/live", "g1", () {
        asked++;
        if (generation == 1)
            return null;
        generation = 1;
        return cast(const(ubyte)[]) "g2";
    });
    import core.memory : GC;

    GC.collect();
    string seen;
    bdr.withPinned("GET", "/live", (scope const(ubyte)[] r) { seen = (cast(const(char)[]) r).idup; });
    assert(seen == "g1" && asked == 1);
    generation = 2;
    bdr.withPinned("GET", "/live", (scope const(ubyte)[] r) { seen = (cast(const(char)[]) r).idup; });
    assert(seen == "g2", seen);
    // The learning path only serves a response after it proved stable.
    bdr.put("GET", "/learn", reply);
    bdr.put("GET", "/learn", reply);
}
