/**
 * The Redis client: `Redis` (one connection), `RedisPool`, the parsed
 * `RedisReply` tree, pub/sub, and the Redis-backed rate limiter.
 */
module cwist.redis;

import cwist.app : App;
import cwist.base;
import cwist.c;

/**
 * A parsed RESP2 reply. `type` is the RESP type byte: '+' status,
 * '-' error, ':' integer, '$' bulk string, '*' array.
 */
struct RedisReply
{
    char type;
    ubyte[] data; /// status, error or bulk bytes
    long integer; /// value of ':'; also the parsed number of a numeric bulk
    RedisReply[] elements; /// children of '*'
    bool isNull; /// a null bulk string or a null array

    /// `data` as text.
    string text() const @trusted pure nothrow
    {
        return cast(string) data.idup;
    }
}

private enum size_t maxRedisReplyDepth = 64;

private RedisReply copyReply(const(cwist_redis_reply_t)* r, size_t depth = 0) @system
{
    RedisReply out_;
    if (r is null || depth >= maxRedisReplyDepth)
    {
        out_.isNull = true;
        return out_;
    }
    out_.type = cast(char) r.type;
    out_.integer = r.integer;
    if (r.str !is null)
        out_.data = (cast(const(ubyte)*) r.str)[0 .. r.len].dup;
    else if (r.type == '$')
        out_.isNull = true;
    if (r.type == '*')
    {
        out_.isNull = r.elements == 0 && r.integer == -1;
        if (r.elements > 0 && r.element !is null)
        {
            out_.elements = new RedisReply[r.elements];
            foreach (i; 0 .. r.elements)
                out_.elements[i] = copyReply(r.element[i], depth + 1);
        }
        else if (r.elements > 0)
        {
            out_.isNull = true;
        }
    }
    return out_;
}

/// Argument vectors for the binary-safe commands.
private struct Argv
{
    const(void)*[] ptrs;
    size_t[] lens;

    this(scope const(void[])[] args) @trusted
    {
        enforceCwist(args.length > 0, "a Redis command needs at least one argument");
        ptrs = new const(void)*[args.length];
        lens = new size_t[args.length];
        foreach (i, a; args)
        {
            ptrs[i] = a.ptr;
            lens[i] = a.length;
        }
    }
}

/// Copies a cwist_alloc string result and frees it; null stays null.
private string takeValue(char* p) @system
{
    return p is null ? null : takeCString(p);
}

/// Called for each pub/sub message, on the subscribing thread.
alias RedisMessageHandler = void delegate(const(char)[] channel, const(char)[] message);

/// Called for each pattern pub/sub message with exact binary payload bytes.
alias RedisBinaryMessageHandler = void delegate(const(char)[] channel, const(ubyte)[] payload);

private extern (C) void messageTrampoline(const(char)* channel, const(char)* message, void* ctx) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
        (cast(Box!RedisMessageHandler*) ctx).fn(cstr(channel), cstr(message));
    catch (Throwable)
    {
        // No error path for a message: it is dropped.
    }
}

private extern (C) void binMessageTrampoline(const(char)* channel, const(char)* payload,
        size_t payloadLen, void* ctx) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
        (cast(Box!RedisBinaryMessageHandler*) ctx).fn(cstr(channel),
                payload is null ? null : (cast(const(ubyte)*) payload)[0 .. payloadLen]);
    catch (Throwable)
    {
        // No error path for a message: it is dropped.
    }
}

/**
 * One Redis connection. Non-copyable; use it from one thread at a time
 * (closing it is how a `subscribe` is stopped, see there). Every command
 * method throws on a transport failure and on a Redis error reply.
 */
struct Redis
{
    private cwist_redis_t* raw;

    @disable this(this);

    /// Connects (5 s deadline). Throws on failure.
    static Redis connect(scope const(char)[] host, ushort port = 6379) @trusted
    {
        Redis r;
        r.raw = cwist_redis_connect(cz(host), port);
        if (r.raw is null)
            throw new CwistException("cannot connect to Redis");
        return r;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_redis_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    private cwist_redis_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("Redis connection is closed");
        return raw;
    }

    /// Send and receive timeout in milliseconds (default 30000).
    ref Redis timeout(int ms) return @trusted
    {
        enforceCwist(cwist_redis_set_timeout_ms(live(), ms) == 0, "invalid Redis timeout");
        return this;
    }

    /// AUTH. Plaintext: non-loopback peers are refused unless CWIST_REDIS_ALLOW_INSECURE_AUTH=1.
    void auth(scope const(char)[] username, scope const(char)[] password) @trusted
    {
        check(cwist_redis_auth(live(), czOpt(username), cz(password)), "Redis AUTH failed");
    }

    /// SELECT a logical database.
    void select(uint database) @trusted
    {
        check(cwist_redis_select(live(), database), "Redis SELECT failed");
    }

    /// Runs a space-separated command such as "PING"; returns a string reply, else null.
    string command(scope const(char)[] cmd) @trusted
    {
        char* out_;
        check(cwist_redis_command(live(), cz(cmd), &out_), "Redis command failed");
        return takeValue(out_);
    }

    /// Runs a binary-safe command given as arguments; returns a string reply (may hold NUL), else null.
    ubyte[] command(scope const(void[])[] args...) @trusted
    {
        auto a = Argv(args);
        char* out_;
        size_t n;
        check(cwist_redis_command_argv(live(), a.ptrs.length, a.ptrs.ptr, a.lens.ptr, &out_, &n), "Redis command failed");
        if (out_ is null)
            return null;
        scope (exit)
            cwistFree(out_);
        return (cast(ubyte*) out_)[0 .. n].dup;
    }

    /// Runs a binary-safe command and returns the whole reply tree. Throws on a Redis error reply.
    RedisReply reply(scope const(void[])[] args...) @trusted
    {
        auto a = Argv(args);
        cwist_redis_reply_t* r;
        auto err = cwist_redis_command_argv_reply(live(), a.ptrs.length, a.ptrs.ptr, a.lens.ptr, &r);
        scope (exit)
            cwist_redis_reply_free(r);
        string detail = r !is null && r.type == '-' && r.str !is null ? cstr(r.str).idup : null;
        check(err, detail.length ? "Redis: " ~ detail : "Redis command failed");
        return copyReply(r);
    }

    /// GET; null when the key does not exist.
    string get(scope const(char)[] key) @trusted
    {
        char* out_;
        check(cwist_redis_get(live(), cz(key), &out_), "Redis GET failed");
        return takeValue(out_);
    }

    void set(scope const(char)[] key, scope const(char)[] value) @trusted
    {
        check(cwist_redis_set(live(), cz(key), cz(value)), "Redis SET failed");
    }

    /// SET with a time to live in seconds.
    void setex(scope const(char)[] key, scope const(char)[] value, int seconds) @trusted
    {
        check(cwist_redis_setex(live(), cz(key), cz(value), seconds), "Redis SETEX failed");
    }

    void del(scope const(char)[] key) @trusted
    {
        check(cwist_redis_del(live(), cz(key)), "Redis DEL failed");
    }

    void expire(scope const(char)[] key, int seconds) @trusted
    {
        check(cwist_redis_expire(live(), cz(key), seconds), "Redis EXPIRE failed");
    }

    void publish(scope const(char)[] channel, scope const(char)[] message) @trusted
    {
        check(cwist_redis_publish(live(), cz(channel), cz(message)), "Redis PUBLISH failed");
    }

    /**
     * Subscribes this connection to `channels` and blocks, calling
     * `handler` for each message, until the connection is closed: with
     * `cwist_redis_close` on `ptr` from another thread or from `handler`
     * itself, which is safe while this call blocks. After that drop this
     * object with `forget` (the connection is already gone). An exception
     * from `handler` drops that message.
     */
    void subscribe(scope const(string)[] channels, RedisMessageHandler handler) @system
    {
        auto conn = live();
        auto list = new const(char)*[channels.length + 1];
        foreach (i, c; channels)
            list[i] = cz(c);
        auto box = rootBox(handler);
        scope (exit)
            unrootBox(box);
        auto err = cwist_redis_subscribe(conn, list.ptr, &messageTrampoline, box);
        check(err, "Redis SUBSCRIBE failed");
    }

    /**
     * Subscribes this connection to channel `patterns` (PSUBSCRIBE) and blocks,
     * calling `handler` with exact binary payload bytes for each message, until
     * the connection is closed from another thread or from `handler`.
     */
    void psubscribe(scope const(string)[] patterns, RedisBinaryMessageHandler handler) @system
    {
        enforceCwist(patterns.length > 0, "at least one pattern is required");
        auto conn = live();
        auto list = new const(char)*[patterns.length];
        foreach (i, p; patterns)
            list[i] = cz(p);
        auto box = rootBox(handler);
        scope (exit)
            unrootBox(box);
        auto err = cwist_redis_psubscribe(conn, list.ptr, list.length, &binMessageTrampoline, box);
        check(err, "Redis PSUBSCRIBE failed");
    }

    /// Drops the handle without closing: for a connection another thread already closed.
    void forget() @safe pure nothrow @nogc
    {
        raw = null;
    }

    /// Closes the connection. Idempotent.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_redis_close(raw);
            raw = null;
        }
    }
}

/**
 * A pool of Redis connections. Thread-safe. Owns the pool unless it is a
 * view from `App.redisPool`. Non-copyable.
 */
struct RedisPool
{
    private cwist_redis_pool_t* raw;
    private bool borrowed;

    @disable this(this);

    static RedisPool create(scope const(char)[] host, ushort port, size_t maxConnections) @trusted
    {
        RedisPool p;
        p.raw = cwist_redis_pool_create(cz(host), port, maxConnections);
        if (p.raw is null)
            throw new CwistException("cannot create the Redis pool");
        return p;
    }

    /// A non-owning view of a C pool.
    static RedisPool borrow(cwist_redis_pool_t* pool) @system
    {
        RedisPool p;
        p.raw = pool;
        p.borrowed = true;
        return p;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_redis_pool_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    bool isNull() const @safe pure nothrow @nogc
    {
        return raw is null;
    }

    private cwist_redis_pool_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("Redis pool is closed");
        return raw;
    }

    /// Configures AUTH credentials automatically applied to pooled and reconnected connections.
    ref RedisPool setAuth(scope const(char)[] password) return @trusted
    {
        check(cwist_redis_pool_set_auth(live(), czOpt(password)), "Redis pool setAuth failed");
        return this;
    }

    /// Configures the logical database index (SELECT) automatically applied to pooled connections.
    ref RedisPool setDb(int dbIndex) return @trusted
    {
        check(cwist_redis_pool_set_db(live(), dbIndex), "Redis pool setDb failed");
        return this;
    }

    /// GET; null when the key does not exist.
    string get(scope const(char)[] key) @trusted
    {
        char* out_;
        check(cwist_redis_pool_get(live(), cz(key), &out_), "Redis GET failed");
        return takeValue(out_);
    }

    void set(scope const(char)[] key, scope const(char)[] value) @trusted
    {
        check(cwist_redis_pool_set(live(), cz(key), cz(value)), "Redis SET failed");
    }

    void setex(scope const(char)[] key, scope const(char)[] value, int seconds) @trusted
    {
        check(cwist_redis_pool_setex(live(), cz(key), cz(value), seconds), "Redis SETEX failed");
    }

    void del(scope const(char)[] key) @trusted
    {
        check(cwist_redis_pool_del(live(), cz(key)), "Redis DEL failed");
    }

    void publish(scope const(char)[] channel, scope const(char)[] message) @trusted
    {
        check(cwist_redis_pool_publish(live(), cz(channel), cz(message)), "Redis PUBLISH failed");
    }

    /// As `Redis.command` with arguments, on a pooled connection.
    ubyte[] command(scope const(void[])[] args...) @trusted
    {
        auto a = Argv(args);
        char* out_;
        size_t n;
        check(cwist_redis_pool_command_argv(live(), a.ptrs.length, a.ptrs.ptr, a.lens.ptr, &out_, &n),
                "Redis command failed");
        if (out_ is null)
            return null;
        scope (exit)
            cwistFree(out_);
        return (cast(ubyte*) out_)[0 .. n].dup;
    }

    /**
     * Runs one command under a single deadline of `timeoutMs` that covers
     * waiting for a connection, the request and the whole reply. The
     * command is never retried once a byte was written. Throws on timeout,
     * transport failure, or a top-level Redis error reply.
     */
    RedisReply reply(uint timeoutMs, scope const(void[])[] args...) @trusted
    {
        auto a = Argv(args);
        cwist_redis_reply_t* r;
        auto err = cwist_redis_pool_command_argv_reply_timeout(live(), a.ptrs.length, a.ptrs.ptr, a.lens.ptr, timeoutMs,
                &r);
        scope (exit)
            cwist_redis_reply_free(r); // also the '-' tree of a failed call
        string detail = r !is null && r.type == '-' && r.str !is null ? cstr(r.str).idup : null;
        check(err, detail.length ? "Redis: " ~ detail : "Redis command failed");
        return copyReply(r);
    }

    /// Closes an owned pool; a view is only cleared. Idempotent.
    void close() @trusted
    {
        if (raw !is null && !borrowed)
            cwist_redis_pool_destroy(raw);
        raw = null;
    }
}

/// Attaches a Redis pool to the app (used by sessions and other Redis-backed features).
ref App useRedis(return ref App app, scope const(char)[] host, ushort port, size_t maxConnections) @trusted
{
    check(cwist_app_use_redis(app.ptr, cz(host), port, maxConnections), "cannot connect the application to Redis");
    return app;
}

/// The application's Redis pool as a view (`isNull` when none is configured). The app owns it.
RedisPool redisPool(ref App app) @trusted
{
    return RedisPool.borrow(cwist_app_get_redis_pool(app.ptr));
}

/// Settings of the Redis-backed rate limiter.
struct RedisRateLimit
{
    int requestsPerMinute; /// shared limit per client IP and 60 s window
    string keyPrefix; /// null: "cwist:rl:"
    uint timeoutMs; /// Redis budget per request; 0: 50 ms
    bool failClosed; /// on a backend error: false allows the request, true answers 503
}

/**
 * A per-IP rate limiter whose counters live in Redis, so several servers
 * share one limit. `pool` must outlive every request that passes the
 * middleware, on a default-state connection (DB 0, no AUTH). Create the
 * pool in the serving process and listen with one worker. Throws on an
 * invalid configuration or when the eight configuration slots of the
 * process are used up.
 */
cwist_middleware_func redisRateLimitMiddleware(ref RedisPool pool, RedisRateLimit cfg) @trusted
{
    cwist_rate_limit_redis_cfg_t c;
    c.pool = pool.live();
    c.requests_per_minute = cfg.requestsPerMinute;
    c.key_prefix = czOpt(cfg.keyPrefix);
    c.timeout_ms = cfg.timeoutMs;
    c.fail_closed = cfg.failClosed;
    auto mw = cwist_mw_rate_limit_ip_redis(&c);
    if (mw is null)
        throw new CwistException("invalid Redis rate limit configuration");
    return mw;
}

unittest
{
    // Without a server: connection failures surface as exceptions, closed handles reject use.
    assert(throws({ auto r = Redis.connect("127.0.0.1", 1); }));
    assert(throws({ auto p = RedisPool.create("127.0.0.1", 1, 0); }));
    Redis none;
    assert(throws({ none.get("k"); }));
    assert(throws({ none.command("PING"); }));
    assert(throws({ none.psubscribe(["events:*"], (const(char)[] ch, const(ubyte)[] data) {}); }));
    assert(throws({ none.psubscribe(null, (const(char)[] ch, const(ubyte)[] data) {}); }));
    none.close();
    RedisPool nopool;
    assert(nopool.isNull);
    assert(throws({ nopool.set("k", "v"); }));
    assert(throws({ nopool.setAuth("secret"); }));
    assert(throws({ nopool.setDb(1); }));
    assert(throws({ redisRateLimitMiddleware(nopool, RedisRateLimit(10)); }));
    auto app = App.create();
    assert(app.redisPool.isNull);

    // The reply copy keeps the tree shape.
    cwist_redis_reply_t leaf;
    leaf.type = '$';
    char[3] text = ['a', 0, 'b'];
    leaf.str = text.ptr;
    leaf.len = 3;
    cwist_redis_reply_t nil;
    nil.type = '$';
    nil.integer = -1;
    cwist_redis_reply_t*[2] kids = [&leaf, &nil];
    cwist_redis_reply_t arr;
    arr.type = '*';
    arr.element = kids.ptr;
    arr.elements = 2;
    auto copy = copyReply(&arr);
    assert(copy.type == '*' && copy.elements.length == 2 && !copy.isNull);
    assert(copy.elements[0].data == [cast(ubyte) 'a', 0, 'b'] && copy.elements[0].text == "a\0b");
    assert(copy.elements[1].isNull);
    assert(throws({ auto a = Argv(null); }));
}
