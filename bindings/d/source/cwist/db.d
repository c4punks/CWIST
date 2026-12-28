/**
 * Data stores: SQLite (`Db`, `DbPool`, the NukeDB persistent store,
 * migrations, encrypted snapshots and their transfer), PostgreSQL and
 * MySQL clients, and the socket-backed `Orm`.
 *
 * Query results cross the boundary as `std.json.JSONValue`.
 */
module cwist.db;

import cwist.app : App;
import cwist.base;
import cwist.c;
import cwist.http : Request;
import cwist.validate : DeepRecovery, fillHealConfig, HealOptions, Schema, SchemaField, FieldType;

import std.json : JSONValue;

/// Takes a cJSON result, converts it and frees it.
private JSONValue takeJson(cJSON* node) @trusted
{
    if (node is null)
        return JSONValue(null);
    scope (exit)
        cJSON_Delete(node);
    return fromCJson(node);
}

/// Copies a libc-allocated buffer and frees it.
private ubyte[] takeMalloc(ubyte* p, size_t n) @system
{
    import core.stdc.stdlib : free;

    if (p is null)
        return null;
    scope (exit)
        free(p);
    return p[0 .. n].dup;
}

/// Converts a slice of D strings into C parameter pointers (null stays SQL NULL).
private const(char)*[] sqlParams(scope const(string)[] params) @trusted
{
    enforceCwist(params.length <= cast(size_t) int.max, "too many query parameters");
    auto out_ = new const(char)*[params.length];
    foreach (i, p; params)
        out_[i] = czOpt(p);
    return out_;
}

// --- SQLite --------------------------------------------------------------------------------

/**
 * One SQLite connection. Owns the connection unless it is a view (from
 * `App.db` or a pool lease). Non-copyable; use it from one thread at a
 * time.
 */
struct Db
{
    private cwist_db* raw;
    private bool borrowed;

    @disable this(this);

    /// Opens a database file (or ":memory:") with a 5000 ms busy timeout.
    static Db open(scope const(char)[] path) @trusted
    {
        Db d;
        check(cwist_db_open(&d.raw, cz(path)), "cannot open database");
        if (d.raw is null)
            throw new CwistException("cannot open database");
        return d;
    }

    /// Opens a serialized database image (also one from a WAL-mode database); the image is copied.
    static Db openMemory(scope const(void)[] image, bool readOnly = false) @trusted
    {
        Db d;
        check(cwist_db_open_memory(&d.raw, image.ptr, image.length, readOnly ? 1 : 0), "cannot open database image");
        if (d.raw is null)
            throw new CwistException("cannot open database image");
        return d;
    }

    /// A non-owning view of a C connection.
    static Db borrow(cwist_db* db) @system
    {
        Db d;
        d.raw = db;
        d.borrowed = true;
        return d;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_db* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    bool isNull() const @safe pure nothrow @nogc
    {
        return raw is null;
    }

    private cwist_db* live() @safe
    {
        if (raw is null)
            throw new CwistException("database is closed");
        return raw;
    }

    /// The underlying `sqlite3*`, for `migrateUp`, `dbSyncServe` and the SQLite C API.
    sqlite3* handle() @trusted
    {
        return live().conn;
    }

    /// Runs statements that return no rows. Never build `sql` from untrusted input.
    void exec(scope const(char)[] sql) @trusted
    {
        check(cwist_db_exec(live(), cz(sql)), "SQL failed");
    }

    /// Runs a parameterized statement (`?` placeholders) that returns no rows. Null elements bind SQL NULL.
    void execParams(scope const(char)[] sql, scope const(string)[] params) @trusted
    {
        auto cparams = sqlParams(params);
        check(cwist_db_exec_params(live(), cz(sql), cast(int) params.length,
                cparams.length ? cparams.ptr : null), "SQL failed");
    }

    /**
     * Runs a query and returns an array of row objects. Every non-NULL
     * value is a JSON string whatever its column type; NULL is JSON null.
     */
    JSONValue query(scope const(char)[] sql) @trusted
    {
        cJSON* rows;
        check(cwist_db_query(live(), cz(sql), &rows), "SQL query failed");
        return takeJson(rows);
    }

    /// Runs a parameterized query (`?` placeholders) and returns an array of row objects. Null elements bind SQL NULL.
    JSONValue queryParams(scope const(char)[] sql, scope const(string)[] params) @trusted
    {
        auto cparams = sqlParams(params);
        cJSON* rows;
        check(cwist_db_query_params(live(), cz(sql), cast(int) params.length,
                cparams.length ? cparams.ptr : null, &rows), "SQL query failed");
        return takeJson(rows);
    }

    /// `query` that keeps only the rows `schema` accepts (null: all rows).
    JSONValue queryStrict(scope const(char)[] sql, const Schema schema = null) @trusted
    {
        cJSON* rows;
        check(cwist_db_query_strict(live(), cz(sql), &rows, schema is null ? null : cast(cwist_schema_t*) schema.ptr),
                "SQL query failed");
        return takeJson(rows);
    }

    /**
     * Repairs a possibly malformed JSON object (`heal` as for `jsonHeal`),
     * validates it against `schema` (optional) and inserts it into `table`.
     * Throws when the text cannot be healed, validation rejects it, or the
     * insert fails. `table` is used verbatim in the SQL.
     */
    void insertHealed(scope const(char)[] table, scope const(char)[] json, const Schema schema = null,
            HealOptions heal = HealOptions.init) @trusted
    {
        auto t = cz(table);
        auto j = cz(json);
        auto cfg = zeroed!cwist_heal_config_t();
        DeepRecovery fn;
        fillHealConfig(cfg, heal, &fn);
        check(cwist_db_insert_healed(live(), t, j, schema is null ? null : cast(cwist_schema_t*) schema.ptr, &cfg),
                "healed insert failed");
    }

    /// The database as a serialized image (see `openMemory`).
    ubyte[] serialize() @trusted
    {
        void* out_;
        size_t n;
        check(cwist_db_serialize(live(), &out_, &n), "cannot serialize database");
        scope (exit)
            cwistFree(out_);
        return out_ is null ? null : (cast(ubyte*) out_)[0 .. n].dup;
    }

    /// Closes an owned connection; a view is only cleared. Idempotent.
    void close() @trusted
    {
        if (raw !is null && !borrowed)
            cwist_db_close(raw);
        raw = null;
    }
}

/// A connection checked out of a `DbPool`; returns to the pool when it goes out of scope.
struct PooledDb
{
    Db db;
    alias db this;

    mixin SqlLease!(db, cwist_db_pool_t, cwist_db, cwist_db_pool_release);
}

/**
 * A pool of SQLite connections to one database. Thread-safe. Owns the
 * pool unless it is a view from `App.dbPool`. Non-copyable.
 */
struct DbPool
{
    private cwist_db_pool_t* raw;
    private bool borrowed;

    @disable this(this);

    static DbPool create(scope const(char)[] path, size_t maxConnections) @trusted
    {
        DbPool p;
        p.raw = cwist_db_pool_create(cz(path), maxConnections);
        if (p.raw is null)
            throw new CwistException("cannot create database pool");
        return p;
    }

    /// A non-owning view of a C pool.
    static DbPool borrow(cwist_db_pool_t* pool) @system
    {
        DbPool p;
        p.raw = pool;
        p.borrowed = true;
        return p;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_db_pool_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    bool isNull() const @safe pure nothrow @nogc
    {
        return raw is null;
    }

    private cwist_db_pool_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("database pool is closed");
        return raw;
    }

    /// Checks out a connection, waiting until one is free.
    PooledDb acquire() @trusted
    {
        PooledDb l;
        l.db.raw = cwist_db_pool_acquire(live());
        if (l.db.raw is null)
            throw new CwistException("cannot acquire a pooled connection");
        l.db.borrowed = true;
        l.slot = l.db.raw;
        l.pool = raw;
        return l;
    }

    /// Checks out a connection, waiting at most `timeoutMs`; false on timeout.
    bool tryAcquire(int timeoutMs, out PooledDb lease) @trusted
    {
        auto c = cwist_db_pool_acquire_timeout(live(), timeoutMs);
        if (c is null)
            return false;
        lease.db.raw = c;
        lease.db.borrowed = true;
        lease.slot = c;
        lease.pool = raw;
        return true;
    }

    /// Connections currently checked out.
    size_t inUse() @trusted
    {
        return cwist_db_pool_in_use(live());
    }

    /// `Db.exec` on a pooled connection.
    void exec(scope const(char)[] sql) @trusted
    {
        check(cwist_db_pool_exec(live(), cz(sql)), "SQL failed");
    }

    /// `Db.execParams` on a pooled connection.
    void execParams(scope const(char)[] sql, scope const(string)[] params) @trusted
    {
        auto cparams = sqlParams(params);
        check(cwist_db_pool_exec_params(live(), cz(sql), cast(int) params.length,
                cparams.length ? cparams.ptr : null), "SQL failed");
    }

    /// `Db.query` on a pooled connection.
    JSONValue query(scope const(char)[] sql) @trusted
    {
        cJSON* rows;
        check(cwist_db_pool_query(live(), cz(sql), &rows), "SQL query failed");
        return takeJson(rows);
    }

    /// `Db.queryParams` on a pooled connection.
    JSONValue queryParams(scope const(char)[] sql, scope const(string)[] params) @trusted
    {
        auto cparams = sqlParams(params);
        cJSON* rows;
        check(cwist_db_pool_query_params(live(), cz(sql), cast(int) params.length,
                cparams.length ? cparams.ptr : null, &rows), "SQL query failed");
        return takeJson(rows);
    }

    /**
     * Closes the pool once every lease is back, waiting at most
     * `timeoutMs` (-1: no limit). False when leases remain: the pool then
     * takes no new acquisitions and this may be called again.
     */
    bool close(int timeoutMs) @trusted
    {
        if (raw is null || borrowed)
        {
            raw = null;
            return true;
        }
        if (!cwist_db_pool_destroy_timeout(raw, timeoutMs))
            return false;
        raw = null;
        return true;
    }

    /// Closes the pool, waiting for outstanding leases. Idempotent.
    void close() @trusted
    {
        if (raw !is null && !borrowed)
            cwist_db_pool_destroy(raw);
        raw = null;
    }
}

/**
 * The shared database handle of the app serving `req`, as a view (`isNull`
 * when the request was not dispatched by an app or the app has no
 * database). Every request of the process shares this one connection; a
 * pool is reached with `requestApp(req).dbPool`.
 */
Db requestDb(Request req) @trusted
{
    return Db.borrow(cwist_http_request_db(req.ptr));
}

/// Opens the application database (`App.db`).
ref App useDb(return ref App app, scope const(char)[] path) @trusted
{
    check(cwist_app_use_db(app.ptr, cz(path)), "cannot open the application database");
    return app;
}

/**
 * Opens the application database through NukeDB: one process-wide
 * disk-backed store with an in-memory mirror refreshed every
 * `syncIntervalMs` (0: only on demand).
 */
ref App useNukeDb(return ref App app, scope const(char)[] path, int syncIntervalMs) @trusted
{
    check(cwist_app_use_nuke_db(app.ptr, cz(path), syncIntervalMs), "cannot open the NukeDB store");
    return app;
}

/// The application database as a view (`isNull` when none is configured). The app owns it.
Db db(ref App app) @trusted
{
    return Db.borrow(cwist_app_get_db(app.ptr));
}

/// Attaches a SQLite connection pool to the app.
ref App useDbPool(return ref App app, scope const(char)[] path, size_t maxConnections) @trusted
{
    check(cwist_app_use_db_pool(app.ptr, cz(path), maxConnections), "cannot create the application database pool");
    return app;
}

/// The application pool as a view (`isNull` when none is configured). The app owns it.
DbPool dbPool(ref App app) @trusted
{
    return DbPool.borrow(cwist_app_get_db_pool(app.ptr));
}

// --- NukeDB ----------------------------------------------------------------------------------

/**
 * Opens the process-wide NukeDB store on `diskPath`. Installs SIGINT and
 * SIGTERM handlers that sync before exit. Throws on failure.
 */
void nukeInit(scope const(char)[] diskPath, int syncIntervalMs) @trusted
{
    const rc = cwist_nuke_init(cz(diskPath), syncIntervalMs);
    if (rc == CWIST_NUKE_ERR_LOW_MEMORY)
        throw new CwistException("NukeDB: not enough memory for the mirror");
    enforceCwist(rc == CWIST_NUKE_OK, "NukeDB: cannot open the store");
}

/// Refreshes the in-memory mirror from disk.
void nukeSync() @trusted
{
    enforceCwist(cwist_nuke_sync() == 0, "NukeDB: sync failed");
}

/// Releases the in-memory mirror; the store keeps working from disk.
void nukeForceDiskMode() @trusted
{
    enforceCwist(cwist_nuke_force_disk_mode() == 0, "NukeDB: cannot refresh the mirror");
}

/// The store's `sqlite3*`, or null before `nukeInit` and after `nukeClose`.
sqlite3* nukeHandle() @trusted
{
    return cwist_nuke_get_db();
}

/// The store as a serialized SQLite image.
ubyte[] nukeSerialize() @trusted
{
    sqlite3_int64 n;
    auto p = cwist_nuke_serialize(&n);
    if (p is null)
        throw new CwistException("NukeDB: cannot serialize");
    scope (exit)
        sqlite3_free(p);
    enforceCwist(n >= 0, "NukeDB: invalid serialized size");
    return p[0 .. cast(size_t) n].dup;
}

/// Replaces the store's content with a serialized SQLite image (copied).
void nukeDeserialize(scope const(ubyte)[] image) @trusted
{
    import core.stdc.string : memcpy;

    enforceCwist(image.length > 0 && image.length <= cast(size_t) sqlite3_int64.max,
            "NukeDB: image size out of range");
    auto buf = cast(ubyte*) sqlite3_malloc64(image.length);
    if (buf is null)
        throw new CwistException("out of memory");
    memcpy(buf, image.ptr, image.length);
    // SQLite owns buf from here, on success and on failure.
    enforceCwist(cwist_nuke_deserialize(buf, cast(sqlite3_int64) image.length) == 0, "NukeDB: cannot load the image");
}

/// Syncs and closes the store. Idempotent.
void nukeClose() @trusted
{
    cwist_nuke_close();
}

// --- Migrations --------------------------------------------------------------------------------

/// One schema migration; `down` null marks it irreversible.
struct Migration
{
    int version_;
    string name;
    string up;
    string down;
}

private cwist_migration_t[] toC(scope const(Migration)[] migrations) @trusted
{
    auto out_ = new cwist_migration_t[migrations.length];
    foreach (i, m; migrations)
    {
        __traits(getMember, out_[i], "version") = m.version_;
        out_[i].name = cz(m.name);
        out_[i].up_sql = cz(m.up);
        out_[i].down_sql = czOpt(m.down);
    }
    return out_;
}

private void migrateCheck(int rc) @safe
{
    if (rc == CWIST_MIGRATE_OK)
        return;
    throw new CwistException(rc == CWIST_MIGRATE_ERR_SQL ? "migration SQL failed (rolled back)"
            : rc == CWIST_MIGRATE_ERR_ARGS ? "invalid migration arguments" : "migration failed");
}

/// Applies every migration not yet recorded, in version order, each in its own transaction.
void migrateUp(sqlite3* db, scope const(Migration)[] migrations) @system
{
    enforceCwist(migrations.length <= cast(size_t) int.max, "too many migrations");
    auto c = toC(migrations);
    migrateCheck(cwist_migrate_up(db, c.ptr, cast(int) c.length));
}

/// Rolls back the newest `steps` applied migrations (0: all). Stops at an irreversible one.
void migrateDown(sqlite3* db, scope const(Migration)[] migrations, int steps) @system
{
    enforceCwist(migrations.length <= cast(size_t) int.max, "too many migrations");
    auto c = toC(migrations);
    migrateCheck(cwist_migrate_down(db, c.ptr, cast(int) c.length, steps));
}

/// The highest applied version; 0 when none.
int migrateVersion(sqlite3* db) @system
{
    const v = cwist_migrate_version(db);
    enforceCwist(v >= 0, "cannot read the migration history");
    return v;
}

// --- Encrypted snapshots and their transfer ---------------------------------------------------------

/// The 32-byte key encryption key for sealed database snapshots.
struct DbKey
{
    ubyte[CWIST_DB_CRYPT_KEY_LEN] kek;

    private cwist_db_crypt_ctx_t toC() const @trusted
    {
        auto c = zeroed!cwist_db_crypt_ctx_t;
        c.kek[] = kek[];
        return c;
    }
}

/// Encrypts a SQLite image under a fresh data key wrapped by `key`.
ubyte[] dbSeal(DbKey key, scope const(ubyte)[] image) @trusted
{
    auto c = key.toC();
    size_t n;
    auto p = cwist_db_crypt_seal(&c, image.ptr, image.length, &n);
    if (p is null)
        throw new CwistException("cannot seal the database image");
    return takeMalloc(p, n);
}

/// Decrypts and authenticates a sealed blob. Throws on a wrong key or a damaged blob.
ubyte[] dbOpen(DbKey key, scope const(ubyte)[] blob) @trusted
{
    auto c = key.toC();
    size_t n;
    auto p = cwist_db_crypt_open(&c, blob.ptr, blob.length, &n);
    if (p is null)
        throw new CwistException("cannot open the sealed blob");
    return takeMalloc(p, n);
}

/**
 * Decrypts an unauthenticated version 1 blob, for migration only: the
 * result has no integrity protection; validate it and reseal it.
 */
ubyte[] dbOpenLegacy(DbKey key, scope const(ubyte)[] blob) @trusted
{
    auto c = key.toC();
    size_t n;
    auto p = cwist_db_crypt_open_legacy(&c, blob.ptr, blob.length, &n);
    if (p is null)
        throw new CwistException("cannot open the legacy blob");
    return takeMalloc(p, n);
}

private string syncError(int rc) @safe pure nothrow
{
    switch (rc)
    {
    case CWIST_DB_SYNC_ERR_ARGS:
        return "db sync: invalid arguments";
    case CWIST_DB_SYNC_ERR_NET:
        return "db sync: network error";
    case CWIST_DB_SYNC_ERR_CRYPTO:
        return "db sync: authentication or decryption failed";
    case CWIST_DB_SYNC_ERR_MEM:
        return "db sync: out of memory";
    case CWIST_DB_SYNC_ERR_PROTO:
        return "db sync: protocol error";
    default:
        return "db sync failed";
    }
}

/**
 * Serves one snapshot of `db`: listens on `port`, sends the sealed image
 * to the first client that proves it knows `key`, and returns. Blocks.
 */
void dbSyncServe(sqlite3* db, DbKey key, ushort port) @system
{
    auto c = key.toC();
    const rc = cwist_db_sync_serve(db, &c, port);
    if (rc != CWIST_DB_SYNC_OK)
        throw new CwistException(syncError(rc));
}

/// Fetches and decrypts a snapshot from a sync server; returns the SQLite image.
ubyte[] dbSyncPull(scope const(char)[] host, ushort port, DbKey key) @trusted
{
    auto c = key.toC();
    ubyte* out_;
    size_t n;
    const rc = cwist_db_sync_pull(cz(host), port, &c, &out_, &n);
    if (rc != CWIST_DB_SYNC_OK)
        throw new CwistException(syncError(rc));
    return takeMalloc(out_, n);
}

// --- PostgreSQL and MySQL --------------------------------------------------------------------------

private mixin template SqlClient(alias isConnected, alias execFn, alias execParams, alias beginFn, alias commitFn,
        alias rollbackFn, alias lastErrorFn, alias disconnect, string what)
{
    @disable this(this);

    ~this() @trusted
    {
        close();
    }

    bool isNull() const @safe pure nothrow @nogc
    {
        return raw is null;
    }

    /// True while the connection is usable.
    bool connected() @trusted
    {
        return raw !is null && isConnected(raw);
    }

    private auto live() @safe
    {
        if (raw is null)
            throw new CwistException(what ~ " connection is closed");
        return raw;
    }

    private void done(cwist_error_t err, string op) @trusted
    {
        if (succeeded(err))
            return;
        auto detail = cstr(lastErrorFn(raw)).idup;
        throw new CwistException(detail.length ? what ~ " " ~ op ~ ": " ~ detail : what ~ " " ~ op ~ " failed");
    }

    /// Runs a statement that returns no rows. Never build `sql` from untrusted input.
    void exec(scope const(char)[] sql) @trusted
    {
        done(execFn(live(), cz(sql)), "exec");
    }

    /**
     * Runs a parameterized query and returns an array of row objects with
     * string values. Parameters are sent apart from the SQL text; a `null`
     * parameter is SQL NULL.
     */
    JSONValue query(scope const(char)[] sql, scope const(string)[] params = null) @trusted
    {
        auto cparams = sqlParams(params);
        cJSON* rows;
        auto err = execParams(live(), cz(sql), cast(int) params.length, cparams.length ? cparams.ptr : null, &rows);
        scope (exit)
            if (rows !is null)
                cJSON_Delete(rows);
        done(err, "query");
        return fromCJson(rows);
    }

    void begin() @trusted
    {
        done(beginFn(live()), "begin");
    }

    void commit() @trusted
    {
        done(commitFn(live()), "commit");
    }

    void rollback() @trusted
    {
        done(rollbackFn(live()), "rollback");
    }

    /// The backend's last error message; empty when none.
    string lastError() @trusted
    {
        return cstr(lastErrorFn(live())).idup;
    }

    /// Disconnects an owned handle; a borrowed pool view is only cleared. Idempotent.
    void close() @trusted
    {
        if (raw !is null && !borrowed)
            disconnect(raw);
        raw = null;
    }
}

/**
 * A SQL pool lease keeps `slot` separate from the public `view` so it can
 * return the connection even after the view has been closed.
 */
private mixin template SqlLease(alias view, Pool, Conn, alias releaseFn)
{
    private Pool* pool;
    private Conn* slot;

    @disable this(this);

    ~this() @trusted
    {
        release();
    }

    /// Returns the connection to the pool, also after `close()`. Idempotent.
    void release() @trusted
    {
        view.close();
        if (slot !is null && pool !is null)
            releaseFn(pool, slot);
        slot = null;
        pool = null;
    }
}

/**
 * A PostgreSQL connection (placeholders `$1`, `$2`, ...). Non-copyable;
 * one thread at a time. Needs a CWIST build with libpq.
 */
struct Postgres
{
    private cwist_pg_t* raw;
    private bool borrowed;

    /// Connects with a key/value string or a `postgresql://` URI. Throws on failure.
    static Postgres connect(scope const(char)[] conninfo) @trusted
    {
        Postgres p;
        p.raw = cwist_pg_connect(cz(conninfo));
        if (p.raw is null)
            throw new CwistException("cannot connect to PostgreSQL");
        return p;
    }

    cwist_pg_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /// Checks server liveness (returns false when closed or unreachable).
    bool ping() @trusted
    {
        return raw !is null && cwist_pg_ping(raw);
    }

    /// Sets the per-query timeout in milliseconds (<= 0 restores the 30000 ms default).
    ref Postgres timeout(int ms) return @trusted
    {
        cwist_pg_set_timeout_ms(live(), ms);
        return this;
    }

    mixin SqlClient!(cwist_pg_is_connected, cwist_pg_exec, cwist_pg_exec_params, cwist_pg_begin, cwist_pg_commit,
            cwist_pg_rollback, cwist_pg_last_error, cwist_pg_disconnect, "PostgreSQL");
}

/// A PostgreSQL connection checked out of a `PostgresPool`; returns to the pool on destruction.
struct PooledPostgres
{
    Postgres pg;
    alias pg this;

    mixin SqlLease!(pg, cwist_pg_pool_t, cwist_pg_t, cwist_pg_pool_release);
}

/**
 * A thread-safe pool of PostgreSQL connections. Non-copyable.
 * Release all leased `PooledPostgres` handles before destroying the pool.
 */
struct PostgresPool
{
    private cwist_pg_pool_t* raw;

    @disable this(this);

    static PostgresPool create(scope const(char)[] conninfo, size_t size) @trusted
    {
        PostgresPool p;
        p.raw = cwist_pg_pool_create(cz(conninfo), size);
        if (p.raw is null)
            throw new CwistException("cannot create PostgreSQL pool");
        return p;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_pg_pool_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    bool isNull() const @safe pure nothrow @nogc
    {
        return raw is null;
    }

    private cwist_pg_pool_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("PostgreSQL pool is closed");
        return raw;
    }

    /// Checks out a connection, blocking until one is free.
    PooledPostgres acquire() @trusted
    {
        PooledPostgres l;
        l.pg.raw = cwist_pg_pool_acquire(live());
        if (l.pg.raw is null)
            throw new CwistException("cannot acquire a pooled PostgreSQL connection");
        l.pg.borrowed = true;
        l.slot = l.pg.raw;
        l.pool = raw;
        return l;
    }

    /// Runs a SQL statement on a pooled connection.
    void exec(scope const(char)[] sql) @trusted
    {
        check(cwist_pg_pool_exec(live(), cz(sql)), "PostgreSQL pool exec failed");
    }

    /// Runs a parameterized query on a pooled connection and returns an array of row objects.
    JSONValue query(scope const(char)[] sql, scope const(string)[] params = null) @trusted
    {
        auto cparams = sqlParams(params);
        cJSON* rows;
        check(cwist_pg_pool_exec_params(live(), cz(sql), cast(int) params.length,
                cparams.length ? cparams.ptr : null, &rows), "PostgreSQL pool query failed");
        return takeJson(rows);
    }

    /// Destroys the pool after all leased connections return. Idempotent.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_pg_pool_destroy(raw);
            raw = null;
        }
    }
}

/**
 * A MySQL or MariaDB connection (placeholders `?`). Non-copyable; one
 * thread at a time.
 */
struct MySql
{
    private cwist_mysql_t* raw;
    private bool borrowed;

    /// Connects with a key/value string or a `mysql://` URI. Throws on failure.
    static MySql connect(scope const(char)[] conninfo) @trusted
    {
        MySql m;
        m.raw = cwist_mysql_connect(cz(conninfo));
        if (m.raw is null)
            throw new CwistException("cannot connect to MySQL");
        return m;
    }

    cwist_mysql_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    /// Checks server liveness (returns false when closed or unreachable).
    bool ping() @trusted
    {
        return raw !is null && cwist_mysql_ping(raw);
    }

    mixin SqlClient!(cwist_mysql_is_connected, cwist_mysql_exec, cwist_mysql_exec_params, cwist_mysql_begin,
            cwist_mysql_commit, cwist_mysql_rollback, cwist_mysql_last_error, cwist_mysql_disconnect, "MySQL");
}

/// A MySQL/MariaDB connection checked out of a `MySqlPool`; returns to the pool on destruction.
struct PooledMySql
{
    MySql mysql;
    alias mysql this;

    mixin SqlLease!(mysql, cwist_mysql_pool_t, cwist_mysql_t, cwist_mysql_pool_release);
}

/**
 * A thread-safe pool of MySQL/MariaDB connections. Non-copyable.
 * Release all leased `PooledMySql` handles before destroying the pool.
 */
struct MySqlPool
{
    private cwist_mysql_pool_t* raw;

    @disable this(this);

    static MySqlPool create(scope const(char)[] conninfo, size_t size) @trusted
    {
        MySqlPool p;
        p.raw = cwist_mysql_pool_create(cz(conninfo), size);
        if (p.raw is null)
            throw new CwistException("cannot create MySQL pool");
        return p;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_mysql_pool_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    bool isNull() const @safe pure nothrow @nogc
    {
        return raw is null;
    }

    private cwist_mysql_pool_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("MySQL pool is closed");
        return raw;
    }

    /// Checks out a connection, blocking until one is free.
    PooledMySql acquire() @trusted
    {
        PooledMySql l;
        l.mysql.raw = cwist_mysql_pool_acquire(live());
        if (l.mysql.raw is null)
            throw new CwistException("cannot acquire a pooled MySQL connection");
        l.mysql.borrowed = true;
        l.slot = l.mysql.raw;
        l.pool = raw;
        return l;
    }

    /// Runs a SQL statement on a pooled connection.
    void exec(scope const(char)[] sql) @trusted
    {
        check(cwist_mysql_pool_exec(live(), cz(sql)), "MySQL pool exec failed");
    }

    /// Runs a parameterized query on a pooled connection and returns an array of row objects.
    JSONValue query(scope const(char)[] sql, scope const(string)[] params = null) @trusted
    {
        auto cparams = sqlParams(params);
        cJSON* rows;
        check(cwist_mysql_pool_exec_params(live(), cz(sql), cast(int) params.length,
                cparams.length ? cparams.ptr : null, &rows), "MySQL pool query failed");
        return takeJson(rows);
    }

    /// Destroys the pool after all leased connections return. Idempotent.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_mysql_pool_destroy(raw);
            raw = null;
        }
    }
}

/// A database server detected by its wire protocol.
enum RdbmsProvider : cwist_rdbms_provider_t
{
    none = CWIST_RDBMS_NONE,
    postgres = CWIST_RDBMS_POSTGRES,
    mysql = CWIST_RDBMS_MYSQL,
    mariadb = CWIST_RDBMS_MARIADB,
    oracle = CWIST_RDBMS_ORACLE,
    mssql = CWIST_RDBMS_MSSQL,
}

/// Display name of a provider, for example "PostgreSQL".
string rdbmsProviderName(RdbmsProvider provider) @trusted
{
    return cstr(cwist_rdbms_provider_name(provider)).idup;
}

/// Probes `127.0.0.1:port` for a database wire protocol.
RdbmsProvider rdbmsProbePort(int port) @trusted
{
    return cast(RdbmsProvider) cwist_rdbms_probe_port(port);
}

/// Mounts a data runtime for `provider` on `port`; false on failure.
bool rdbmsMount(ref App app, RdbmsProvider provider, int port) @trusted
{
    return cwist_rdbms_mount_runtime(app.ptr, provider, port);
}

/// Probes `port` and mounts the detected provider; false when none answered.
bool autoRdbms(ref App app, int port) @trusted
{
    return cwist_app_auto_rdbms(app.ptr, port);
}

// --- ORM ------------------------------------------------------------------------------------------

/// SQL dialect the ORM generates.
enum OrmDialect : cwist_orm_dialect_t
{
    sqlite = CWIST_ORM_SQLITE,
    postgres = CWIST_ORM_POSTGRES,
    mysql = CWIST_ORM_MYSQL,
    mariadb = CWIST_ORM_MARIADB,
    oracle = CWIST_ORM_ORACLE,
    mssql = CWIST_ORM_MSSQL,
}

/// Storage class of a typed result cell.
enum OrmType : cwist_orm_value_type_t
{
    null_ = CWIST_ORM_TYPE_NULL,
    integer = CWIST_ORM_TYPE_INTEGER,
    real_ = CWIST_ORM_TYPE_REAL,
    text = CWIST_ORM_TYPE_TEXT,
    blob = CWIST_ORM_TYPE_BLOB,
}

/// One cell of an `OrmResult`; `text` and `blob` borrow from the result.
struct OrmValue
{
    OrmType type;
    long integer;
    double real_ = 0;
    const(char)[] text;
    const(ubyte)[] blob;

    bool isNull() const @safe pure nothrow @nogc
    {
        return type == OrmType.null_;
    }
}

/// A column-typed result set. Owns the C result; non-copyable.
struct OrmResult
{
    private cwist_orm_result_t* raw;

    @disable this(this);

    ~this() @trusted
    {
        if (raw !is null)
        {
            cwist_orm_result_free(raw);
            raw = null;
        }
    }

    size_t rows() const @trusted pure nothrow @nogc
    {
        return raw is null ? 0 : raw.row_count;
    }

    size_t columns() const @trusted pure nothrow @nogc
    {
        return raw is null ? 0 : raw.column_count;
    }

    /// Name of column `index`.
    const(char)[] columnName(size_t index) @trusted
    {
        enforceCwist(raw !is null && index < raw.column_count, "column index out of range");
        return cstr(raw.columns[index]);
    }

    /// Index of the column `name`. Throws when there is none.
    size_t columnIndex(scope const(char)[] name) @trusted
    {
        const i = cwist_orm_result_column_index(raw, cz(name));
        enforceCwist(raw !is null && i < raw.column_count, "no such column");
        return i;
    }

    /// The cell at (`row`, `column`). Throws when out of range.
    OrmValue cell(size_t row, size_t column) @trusted
    {
        auto c = cwist_orm_result_cell(raw, row, column);
        if (c is null)
            throw new CwistException("cell out of range");
        OrmValue v;
        v.type = cast(OrmType) c.type;
        v.integer = c.i64;
        v.real_ = __traits(getMember, *c, "real");
        if (c.type == CWIST_ORM_TYPE_TEXT)
            v.text = cstr(c.text);
        if (c.type == CWIST_ORM_TYPE_BLOB && c.blob !is null)
            v.blob = c.blob[0 .. c.blob_len];
        return v;
    }

    /// ditto
    OrmValue cell(size_t row, scope const(char)[] column) @safe
    {
        return cell(row, columnIndex(column));
    }
}

/**
 * Makes every ORM write commit at once (default off: wrap writes in
 * `commit` or `rollback`). The setting is process-wide.
 */
void ormImmediateCommit(bool enable) @trusted
{
    cwist_orm_immediate_commit(enable);
}

/**
 * An ORM session over a SQL socket. Values from `JSONValue` rows are
 * escaped and identifiers quoted; `where` accepts comparisons joined by
 * AND only. `exec`, `query` and `queryTyped` take raw SQL: never build it
 * from untrusted input. Non-copyable; one thread at a time.
 */
struct Orm
{
    private cwist_orm_t* raw;

    @disable this(this);

    /// Opens a SQLite database behind an in-process SQL socket and a session on it.
    static Orm open(scope const(char)[] path) @trusted
    {
        import core.sys.posix.unistd : close;

        const fd = cwist_db_transfer_sqlite_to_socket(cz(path));
        if (fd < 0)
            throw new CwistException("cannot open the SQL socket");
        Orm o;
        o.raw = cwist_orm_open_socket(fd);
        if (o.raw is null)
        {
            close(fd);
            throw new CwistException("cwist_orm_open_socket failed");
        }
        return o;
    }

    /// A session on a SQL socket you created; the session owns `fd` on success.
    static Orm fromSocket(int fd) @system
    {
        Orm o;
        o.raw = cwist_orm_open_socket(fd);
        if (o.raw is null)
            throw new CwistException("cwist_orm_open_socket failed");
        return o;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_orm_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    private cwist_orm_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("ORM session is closed");
        return raw;
    }

    private static cJSON* row(JSONValue data) @trusted
    {
        import std.json : JSONType;

        enforceCwist(data.type == JSONType.object, "a row must be a JSON object");
        return toCJson(data);
    }

    ref Orm dialect(OrmDialect d) return @trusted
    {
        cwist_orm_use_dialect(live(), d);
        return this;
    }

    void commit() @trusted
    {
        check(cwist_orm_commit(live()), "commit failed");
    }

    void rollback() @trusted
    {
        check(cwist_orm_rollback(live()), "rollback failed");
    }

    /// Runs a statement that returns no rows.
    void exec(scope const(char)[] sql) @trusted
    {
        check(cwist_orm_exec(live(), cz(sql)), "SQL failed");
    }

    /// Runs a query; values keep the text-based typing (integer text becomes a number).
    JSONValue query(scope const(char)[] sql) @trusted
    {
        cJSON* rows;
        check(cwist_orm_query(live(), cz(sql), &rows), "SQL query failed");
        return takeJson(rows);
    }

    /// Runs a query and returns cells typed by their SQLite storage class.
    OrmResult queryTyped(scope const(char)[] sql) @trusted
    {
        OrmResult r;
        check(cwist_orm_query_typed(live(), cz(sql), &r.raw), "SQL query failed");
        return r;
    }

    /// Inserts a row given as a JSON object.
    void insert(scope const(char)[] table, JSONValue data) @trusted
    {
        auto node = row(data);
        scope (exit)
            cJSON_Delete(node);
        check(cwist_orm_insert(live(), cz(table), node), "insert failed");
    }

    /**
     * Inserts a row and returns `column` of the new row as `int`, `long`
     * (exact through the whole 64-bit range) or `JSONValue`. With the
     * SQLite and MySQL dialects the value is the last insert id whatever
     * `column` names.
     */
    T insertReturning(T)(scope const(char)[] table, JSONValue data, scope const(char)[] column) @trusted
            if (is(T == int) || is(T == long) || is(T == JSONValue))
    {
        auto node = row(data);
        scope (exit)
            cJSON_Delete(node);
        static if (is(T == int))
        {
            int v;
            check(cwist_orm_insert_returning_int(live(), cz(table), node, cz(column), &v), "insert failed");
            return v;
        }
        else static if (is(T == long))
        {
            long v;
            check(cwist_orm_insert_returning_i64(live(), cz(table), node, cz(column), &v), "insert failed");
            return v;
        }
        else
        {
            cJSON* v;
            check(cwist_orm_insert_returning_json(live(), cz(table), node, cz(column), &v), "insert failed");
            return takeJson(v);
        }
    }

    /// Updates the rows `where` selects (null: every row) with the fields of `data`.
    void update(scope const(char)[] table, JSONValue data, scope const(char)[] where = null) @trusted
    {
        auto node = row(data);
        scope (exit)
            cJSON_Delete(node);
        check(cwist_orm_update(live(), cz(table), node, czOpt(where)), "update failed");
    }

    /// Deletes the rows `where` selects (null: every row).
    void remove(scope const(char)[] table, scope const(char)[] where = null) @trusted
    {
        check(cwist_orm_delete(live(), cz(table), czOpt(where)), "delete failed");
    }

    /// `SELECT columns FROM table [WHERE where]` as an array of row objects.
    JSONValue select(scope const(char)[] table, scope const(char)[] columns = "*", scope const(char)[] where = null) @trusted
    {
        cJSON* rows;
        check(cwist_orm_select(live(), cz(table), cz(columns), czOpt(where), &rows), "select failed");
        return takeJson(rows);
    }

    /**
     * The first cell of `SELECT column FROM table [WHERE where] LIMIT 1`
     * as `int`, `long` (exact), `double`, `string` or `JSONValue`. Throws
     * when no row matches.
     */
    T selectOne(T)(scope const(char)[] table, scope const(char)[] column, scope const(char)[] where = null) @trusted
            if (is(T == int) || is(T == long) || is(T == double) || is(T == string) || is(T == JSONValue))
    {
        static if (is(T == int))
        {
            int v;
            check(cwist_orm_select_one_int(live(), cz(table), cz(column), czOpt(where), &v), "select failed");
            return v;
        }
        else static if (is(T == long))
        {
            long v;
            check(cwist_orm_select_one_i64(live(), cz(table), cz(column), czOpt(where), &v), "select failed");
            return v;
        }
        else static if (is(T == double))
        {
            double v;
            check(cwist_orm_select_one_double(live(), cz(table), cz(column), czOpt(where), &v), "select failed");
            return v;
        }
        else static if (is(T == string))
        {
            char* v;
            check(cwist_orm_select_one_string(live(), cz(table), cz(column), czOpt(where), &v), "select failed");
            if (v is null)
                return null;
            scope (exit)
                cwist_free(v);
            return cstr(v).idup;
        }
        else
        {
            cJSON* v;
            check(cwist_orm_select_one_json(live(), cz(table), cz(column), czOpt(where), &v), "select failed");
            return takeJson(v);
        }
    }

    /// Rolls back an open transaction and closes the socket. Idempotent.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_orm_close_socket(raw);
            raw = null;
        }
    }
}

// --- Tests -----------------------------------------------------------------------------------------

version (unittest) private string scratchDir(string name)
{
    import std.file : exists, mkdirRecurse, rmdirRecurse, tempDir;
    import std.path : buildPath;

    auto dir = buildPath(tempDir, "cwist-d-unit", name);
    if (dir.exists)
        rmdirRecurse(dir);
    mkdirRecurse(dir);
    return dir;
}

unittest
{
    import std.path : buildPath;

    // Db: exec, query, serialize, open from an image.
    auto d = Db.open(":memory:");
    d.exec("CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT, note TEXT)");
    d.exec("INSERT INTO t(name) VALUES ('a'), ('b')");
    d.execParams("INSERT INTO t(name, note) VALUES (?, ?)", ["param's", null]);
    auto paramRows = d.queryParams("SELECT name, note FROM t WHERE name = ?", ["param's"]);
    assert(paramRows.array.length == 1 && paramRows[0]["name"].str == "param's" && paramRows[0]["note"].isNull);
    d.execParams("DELETE FROM t WHERE name = ?", ["param's"]);
    auto rows = d.query("SELECT id, name, note FROM t ORDER BY id");
    assert(rows.array.length == 2 && rows[0]["id"].str == "1" && rows[1]["name"].str == "b" && rows[0]["note"].isNull);
    assert(throws({ d.exec("NOT SQL"); }));
    assert(throws({ d.query("SELECT * FROM missing"); }));
    assert(throws({ d.exec("SELECT 1;\0DROP TABLE t"); }));
    assert(d.queryStrict("SELECT name FROM t").array.length == 2);
    d.insertHealed("t", `{"name": "healed", "note": "x",}`); // trailing comma repaired
    {
        auto rowSchema = new Schema(SchemaField("name", FieldType.text, true, ["title"]),
                SchemaField("note", FieldType.text, true));
        assert(d.queryStrict("SELECT name, note FROM t", rowSchema).array.length == 1); // rows with NULL note are dropped
        d.insertHealed("t", `{"title": "aliased", "note": "y"}`, rowSchema);
        assert(d.query("SELECT name FROM t WHERE note = 'y'")[0]["name"].str == "aliased");
        assert(throws({ d.insertHealed("t", `{"note": "no name"}`, rowSchema); }));
        int asked;
        d.insertHealed("t", "garbage", rowSchema, HealOptions(0.5, null, (const(char)[] broken) {
                asked++;
                return `{"name":"deep","note":"z"}`;
            }));
        assert(asked == 1 && d.query("SELECT name FROM t WHERE note = 'z'")[0]["name"].str == "deep");
        d.exec("DELETE FROM t WHERE note IN ('y', 'z')");
    }
    assert(d.query("SELECT name FROM t WHERE note = 'x'")[0]["name"].str == "healed");
    assert(throws({ d.insertHealed("missing_table", `{"a":1}`); }));
    assert(d.handle !is null);

    auto image = d.serialize();
    assert(image.length > 0);
    auto copy = Db.openMemory(image, true);
    assert(copy.query("SELECT count(*) AS n FROM t")[0]["n"].str == "3");
    assert(throws({ copy.exec("DELETE FROM t"); })); // read-only image
    assert(throws({ auto bad = Db.open("/nonexistent/dir/x.db"); }));
    d.close();
    d.close();
    assert(throws({ d.exec("SELECT 1"); }));

    // Migrations with rollback.
    auto m = Db.open(":memory:");
    auto migrations = [
        Migration(1, "create", "CREATE TABLE a(x INTEGER)", "DROP TABLE a"),
        Migration(2, "extend", "ALTER TABLE a ADD COLUMN y TEXT", "ALTER TABLE a DROP COLUMN y"),
    ];
    assert(migrateVersion(m.handle) == 0);
    migrateUp(m.handle, migrations);
    assert(migrateVersion(m.handle) == 2);
    m.exec("INSERT INTO a(x, y) VALUES (1, 'one')");
    migrateDown(m.handle, migrations, 1);
    assert(migrateVersion(m.handle) == 1);
    assert(throws({ m.exec("INSERT INTO a(x, y) VALUES (2, 'two')"); }));
    assert(throws({ migrateUp(m.handle, [Migration(3, "broken", "CREATE TABLE", null)]); }));
    assert(migrateVersion(m.handle) == 1); // the failed step was rolled back
    migrateDown(m.handle, migrations, 0);
    assert(migrateVersion(m.handle) == 0);

    // Pool: leases, timeout, in-use accounting.
    auto dir = scratchDir("db");
    auto pool = DbPool.create(buildPath(dir, "pool.db"), 2);
    pool.exec("CREATE TABLE p(v TEXT)");
    pool.exec("INSERT INTO p VALUES ('x')");
    pool.execParams("INSERT INTO p VALUES (?)", ["y"]);
    assert(pool.query("SELECT v FROM p")[0]["v"].str == "x");
    assert(pool.queryParams("SELECT v FROM p WHERE v = ?", ["y"])[0]["v"].str == "y");
    {
        auto a = pool.acquire();
        auto b = pool.acquire();
        assert(pool.inUse == 2);
        assert(a.query("SELECT count(*) AS n FROM p")[0]["n"].str == "2");
        PooledDb c;
        assert(!pool.tryAcquire(50, c)); // exhausted
        assert(!pool.close(20)); // leases outstanding: stays allocated, closed to new leases
        b.release();
        b.release();
        assert(pool.inUse == 1);
    }
    assert(pool.close(1000));
    pool.close();
    assert(throws({ pool.inUse; }));
    assert(throws({ auto bad = DbPool.create(buildPath(dir, "p2.db"), 0); }));

    // Sealed snapshots.
    DbKey key;
    foreach (i, ref b; key.kek)
        b = cast(ubyte) i;
    auto sealed = dbSeal(key, image);
    assert(sealed.length > image.length);
    assert(dbOpen(key, sealed) == image);
    DbKey other;
    assert(throws({ dbOpen(other, sealed); }));
    auto damaged = sealed.dup;
    damaged[$ - 1] ^= 1;
    assert(throws({ dbOpen(key, damaged); }));
    assert(throws({ dbOpenLegacy(key, sealed[0 .. 20]); }));

    // App database and pool.
    auto app = App.create();
    assert(app.db.isNull && app.dbPool.isNull);
    app.useDb(buildPath(dir, "app.db")).useDbPool(buildPath(dir, "app-pool.db"), 2);
    auto adb = app.db;
    adb.exec("CREATE TABLE IF NOT EXISTS k(v TEXT)");
    assert(adb.query("SELECT count(*) AS n FROM k")[0]["n"].str == "0");
    auto apool = app.dbPool;
    apool.exec("CREATE TABLE IF NOT EXISTS k(v TEXT)");
    assert(apool.inUse == 0);

    // Database servers: nothing listens on this port.
    assert(rdbmsProviderName(RdbmsProvider.postgres) == "PostgreSQL");
    assert(rdbmsProbePort(1) == RdbmsProvider.none);
    assert(!app.autoRdbms(1));
    assert(throws({ auto pg = Postgres.connect("host=127.0.0.1 port=1 dbname=x connect_timeout=1"); }));
    assert(throws({ auto my = MySql.connect("host=127.0.0.1 port=1 user=root dbname=x connect_timeout=1"); }));
    Postgres none;
    assert(!none.connected && none.isNull && !none.ping);
    assert(throws({ none.exec("SELECT 1"); }));
    assert(throws({ none.timeout(1000); }));
    assert(throws({ auto pgp = PostgresPool.create("host=127.0.0.1 port=1 dbname=x connect_timeout=1", 0); }));
    PostgresPool noPgPool;
    assert(noPgPool.isNull);
    assert(throws({ noPgPool.acquire(); }));
    assert(throws({ noPgPool.exec("SELECT 1"); }));
    assert(throws({ noPgPool.query("SELECT $1", ["1"]); }));
    noPgPool.close();
    MySql none2;
    assert(!none2.connected && !none2.ping);
    assert(throws({ none2.query("SELECT ?", ["1"]); }));
    assert(throws({ auto myp = MySqlPool.create("host=127.0.0.1 port=1 user=root dbname=x connect_timeout=1", 0); }));
    MySqlPool noMyPool;
    assert(noMyPool.isNull);
    assert(throws({ noMyPool.acquire(); }));
    assert(throws({ noMyPool.exec("SELECT 1"); }));
    assert(throws({ noMyPool.query("SELECT ?", ["1"]); }));
    noMyPool.close();
}

// `SqlClient.query` passes `null` to C as NULL (SQL NULL) and "" as empty text.
unittest
{
    static const(char)*[] sent;
    static struct FakeSql
    {
        private int* raw;
        private bool borrowed;

        static bool connectedFn(int*)
        {
            return true;
        }

        static cwist_error_t execFn(int*, const(char)*)
        {
            return make_error(CWIST_ERR_INT16);
        }

        static cwist_error_t paramsFn(int*, const(char)*, int n, const(char*)* values, cJSON** rows)
        {
            sent = null;
            foreach (i; 0 .. n)
                sent ~= values[i];
            return make_error(CWIST_ERR_INT16);
        }

        static cwist_error_t txFn(int*)
        {
            return make_error(CWIST_ERR_INT16);
        }

        static const(char)* errorFn(int*)
        {
            return "";
        }

        static void closeFn(int*)
        {
        }

        mixin SqlClient!(connectedFn, execFn, paramsFn, txFn, txFn, txFn, errorFn, closeFn, "fake");
    }

    int handle;
    FakeSql c;
    c.raw = &handle;
    c.query("SELECT ?, ?, ?", [null, "", "x"]);
    assert(sent.length == 3);
    assert(sent[0] is null);
    assert(sent[1] !is null && cstr(sent[1]) == "");
    assert(cstr(sent[2]) == "x");
    c.query("SELECT 1");
    assert(sent.length == 0);
}

unittest
{
    import std.json : parseJSON;
    import std.path : buildPath;

    auto dir = scratchDir("orm");
    auto orm = Orm.open(buildPath(dir, "orm.db"));
    orm.dialect(OrmDialect.sqlite);
    ormImmediateCommit(true);
    scope (exit)
        ormImmediateCommit(false);
    orm.exec("CREATE TABLE users(id INTEGER PRIMARY KEY, name TEXT, age INTEGER, score REAL, big INTEGER, raw BLOB)");
    orm.insert("users", parseJSON(`{"name":"O'Brien","age":41,"score":1.5}`));
    assert(orm.insertReturning!int("users", parseJSON(`{"name":"bo","age":30}`), "id") == 2);
    assert(orm.insertReturning!long("users", parseJSON(`{"name":"cy"}`), "id") == 3);
    // Row data travels as cJSON numbers (doubles): integers above 2^53 go in through SQL.
    orm.exec("UPDATE users SET big = 9007199254740993 WHERE id = 3");
    assert(orm.insertReturning!JSONValue("users", parseJSON(`{"name":"di","age":7}`), "id").integer == 4);
    assert(throws({ orm.insert("users", JSONValue([1, 2])); }));
    assert(throws({ orm.insert("missing", parseJSON(`{"a":1}`)); }));

    assert(orm.select("users").array.length == 4);
    auto some = orm.select("users", "name,age", "age = 30");
    assert(some.array.length == 1 && some[0]["name"].str == "bo");
    // The WHERE grammar rejects anything but AND-joined comparisons.
    assert(throws({ orm.select("users", "*", "1=1 OR 1=1"); }));
    assert(throws({ orm.select("users", "name; DROP TABLE users", null); }));

    assert(orm.selectOne!int("users", "age", "name = 'bo'") == 30);
    assert(orm.selectOne!long("users", "big", "name = 'cy'") == 9_007_199_254_740_993L);
    assert(orm.selectOne!double("users", "score", "id = 1") == 1.5);
    assert(orm.selectOne!string("users", "name", "id = 1") == "O'Brien");
    assert(!orm.selectOne!JSONValue("users", "name", "id = 2").isNull);
    assert(throws({ orm.selectOne!int("users", "age", "id = 999"); }));

    orm.update("users", parseJSON(`{"age":31}`), "name = 'bo'");
    assert(orm.selectOne!int("users", "age", "name = 'bo'") == 31);
    orm.remove("users", "name = 'di'");
    assert(orm.query("SELECT count(*) AS n FROM users")[0]["n"].integer == 3);

    orm.exec("UPDATE users SET raw = x'000102' WHERE id = 1");
    auto typed = orm.queryTyped("SELECT id, name, score, raw, big FROM users ORDER BY id");
    assert(typed.rows == 3 && typed.columns == 5 && typed.columnName(1) == "name");
    assert(typed.cell(0, 0).type == OrmType.integer && typed.cell(0, 0).integer == 1);
    assert(typed.cell(0, "name").text == "O'Brien");
    assert(typed.cell(0, "score").real_ == 1.5);
    assert(typed.cell(0, "raw").blob == [0, 1, 2]);
    assert(typed.cell(0, "big").isNull);
    assert(typed.cell(2, "big").integer == 9_007_199_254_740_993L);
    assert(throws({ typed.cell(9, 0); }));
    assert(throws({ typed.columnIndex("missing"); }));

    // Manual transactions.
    ormImmediateCommit(false);
    orm.exec("BEGIN");
    orm.insert("users", parseJSON(`{"name":"temp"}`));
    orm.rollback();
    assert(orm.query("SELECT count(*) AS n FROM users WHERE name = 'temp'")[0]["n"].integer == 0);
    orm.exec("BEGIN");
    orm.insert("users", parseJSON(`{"name":"kept"}`));
    orm.commit();
    assert(orm.query("SELECT count(*) AS n FROM users WHERE name = 'kept'")[0]["n"].integer == 1);
    orm.close();
    orm.close();
    assert(throws({ orm.exec("SELECT 1"); }));
    assert(throws({ auto bad = Orm.fromSocket(-1); bad.exec("SELECT 1"); }));
}

unittest
{
    import cwist.http : OwnedRequest, Response;
    import std.path : buildPath;

    // The database of a request.
    auto dir = scratchDir("reqdb");
    auto app = App.create();
    bool none, some;
    app.get("/db", (Request req, Response res) {
        auto d = requestDb(req);
        if (d.isNull)
            none = true;
        else
            some = d.handle is app.db.handle && d.query("SELECT 1 AS one")[0]["one"].str == "1";
        res.body = "ok";
    });
    app.dispatch("GET /db HTTP/1.1\r\nHost: h\r\n\r\n");
    assert(none && !some);
    app.useDb(buildPath(dir, "req.db"));
    app.dispatch("GET /db HTTP/1.1\r\nHost: h\r\n\r\n");
    assert(some);
    auto lone = OwnedRequest.parse("GET / HTTP/1.1\r\nHost: h\r\n\r\n");
    assert(requestDb(lone).isNull);
}

// A SQLite lease still returns its slot after the borrowed view is closed.
unittest
{
    auto pool = DbPool.create(":memory:", 1);
    auto lease = pool.acquire();
    auto slot = lease.ptr;
    // If a release loses the slot, keep pool destruction from waiting forever.
    scope (failure)
        cwist_db_pool_release(pool.ptr, slot);

    lease.close();
    assert(lease.isNull && pool.inUse == 1);
    assert(throws({ lease.exec("SELECT 1"); }));
    lease.release();
    lease.release();
    assert(pool.inUse == 0);

    {
        PooledDb next;
        assert(pool.tryAcquire(100, next));
        next.exec("SELECT 1");
        next.db.close();
        assert(next.isNull && pool.inUse == 1);
    }
    assert(pool.inUse == 0);
}

// `SqlLease` returns the slot once, whether the view was closed or not.
unittest
{
    static struct FakeView
    {
        int* raw;

        void close()
        {
            raw = null;
        }
    }

    static struct FakePool
    {
        int conn;
        int* idle;
        int releases;
    }

    static void giveBack(FakePool* pool, int* conn)
    {
        pool.idle = conn;
        pool.releases++;
    }

    static struct FakeLease
    {
        FakeView conn;
        alias conn this;

        mixin SqlLease!(conn, FakePool, int, giveBack);
    }

    FakePool pool;
    foreach (round; 0 .. 3)
    {
        pool.idle = null;
        pool.releases = 0;
        {
            FakeLease l;
            l.conn.raw = &pool.conn;
            l.slot = l.conn.raw;
            l.pool = &pool;
            if (round == 1)
                l.close();
            if (round == 2)
                l.conn.close();
            assert(pool.releases == 0);
            l.release();
            l.release();
            assert(l.raw is null);
        }
        assert(pool.idle is &pool.conn && pool.releases == 1);
    }
}
