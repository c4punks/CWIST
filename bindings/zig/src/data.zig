//! Data wrappers: SQLite (single connection, pool, NukeDB, migrations),
//! PostgreSQL, MySQL, the socket ORM, Redis, NATS, the durable job queue,
//! the background scheduler, database encryption and database sync.
//!
//! Query results are JSON trees (`Json`) owned by the caller. Unless a
//! type says otherwise, a handle is not thread safe: use it from one
//! thread at a time, or use the pooled type.

const std = @import("std");
const support = @import("support.zig");
const root = @import("cwist.zig");
const json = @import("json.zig");

const c = support.c;
const Error = root.Error;
const z = support.z;
const zOpt = support.zOpt;
const consume = support.consume;
const ctxPtr = support.ctxPtr;
const ctxCast = support.ctxCast;
const checkContext = support.checkContext;
const CwistString = support.CwistString;
const Json = json.Json;
const Value = json.Value;

/// Bytes allocated with libc `malloc` by CWIST (database encryption and
/// sync). `deinit` frees them with libc `free`.
pub const MallocBytes = struct {
    ptr: [*]u8,
    len: usize,

    pub fn take(p: [*c]u8, len: usize) ?MallocBytes {
        if (p == null) return null;
        return .{ .ptr = @ptrCast(p), .len = len };
    }

    pub fn bytes(self: MallocBytes) []const u8 {
        return self.ptr[0..self.len];
    }

    pub fn deinit(self: MallocBytes) void {
        std.c.free(self.ptr);
    }
};

/// Bytes allocated by SQLite (`sqlite3_malloc`); `deinit` frees them
/// with `sqlite3_free`.
pub const SqliteBytes = struct {
    ptr: [*]u8,
    len: usize,

    pub fn bytes(self: SqliteBytes) []const u8 {
        return self.ptr[0..self.len];
    }

    pub fn deinit(self: SqliteBytes) void {
        c.sqlite3_free(self.ptr);
    }
};

fn takeRows(ok: bool, rows: [*c]c.cJSON) Error!Json {
    const tree = Json.take(rows);
    if (!ok) {
        if (tree) |t| t.deinit();
        return error.Rejected;
    }
    return tree orelse error.Rejected;
}

/// One SQLite connection.
///
/// A value from `open` or `openMemory` is closed with `close`. A value
/// from `App.db`, `DbPool.acquire` or `view` belongs to its owner: do not
/// close it.
pub const Db = struct {
    raw: *c.cwist_db,

    /// Opens a database file, or ":memory:".
    pub fn open(path: [:0]const u8) Error!Db {
        var raw: [*c]c.cwist_db = null;
        if (!consume(c.cwist_db_open(&raw, try z(path))) or raw == null) return error.Config;
        return .{ .raw = raw };
    }

    /// Opens a database from a serialized image. The image is copied.
    pub fn openMemory(image: []const u8, readonly: bool) Error!Db {
        var raw: [*c]c.cwist_db = null;
        if (!consume(c.cwist_db_open_memory(&raw, image.ptr, image.len, @intFromBool(readonly))) or raw == null) return error.Config;
        return .{ .raw = raw };
    }

    pub fn view(raw: *c.cwist_db) Db {
        return .{ .raw = raw };
    }

    pub fn close(self: Db) void {
        c.cwist_db_close(self.raw);
    }

    /// The SQLite handle, for `migrate`, `sync.serve` and direct SQLite
    /// calls through `c`. Valid while the connection is open.
    pub fn sqlite(self: Db) ?*c.sqlite3 {
        return self.raw.conn;
    }

    /// Runs statements that return no rows.
    pub fn exec(self: Db, sql: [:0]const u8) Error!void {
        if (!consume(c.cwist_db_exec(self.raw, try z(sql)))) return error.Rejected;
    }

    /// Runs a parameterized statement that returns no rows (at most 64
    /// parameters; null is SQL NULL).
    pub fn execParams(self: Db, sql: [:0]const u8, params: []const ?[:0]const u8) Error!void {
        var list: [max_params][*c]const u8 = undefined;
        try paramList(params, &list);
        if (!consume(c.cwist_db_exec_params(self.raw, try z(sql), @intCast(params.len), if (params.len == 0) null else &list))) return error.Rejected;
    }

    /// Runs a query and returns an array of row objects. Every non-NULL
    /// column value is a JSON string, whatever its SQLite type.
    pub fn query(self: Db, sql: [:0]const u8) Error!Json {
        var rows: [*c]c.cJSON = null;
        const ok = consume(c.cwist_db_query(self.raw, try z(sql), &rows));
        return takeRows(ok, rows);
    }

    /// Runs a parameterized query (at most 64 parameters; null is SQL
    /// NULL) and returns an array of row objects.
    pub fn queryParams(self: Db, sql: [:0]const u8, params: []const ?[:0]const u8) Error!Json {
        var list: [max_params][*c]const u8 = undefined;
        try paramList(params, &list);
        var rows: [*c]c.cJSON = null;
        const ok = consume(c.cwist_db_query_params(self.raw, try z(sql), @intCast(params.len), if (params.len == 0) null else &list, &rows));
        return takeRows(ok, rows);
    }

    /// `query` that drops the rows `schema` (a `validation.Schema`
    /// handle) rejects.
    pub fn queryStrict(self: Db, sql: [:0]const u8, schema: ?*const c.cwist_schema_t) Error!Json {
        var rows: [*c]c.cJSON = null;
        const ok = consume(c.cwist_db_query_strict(self.raw, try z(sql), &rows, schema));
        return takeRows(ok, rows);
    }

    /// Repairs `json_text` when it is broken JSON, validates it against
    /// `schema` when one is given, and inserts it as one row of `table`.
    /// `heal` null uses the default healing settings.
    pub fn insertHealed(self: Db, table: [:0]const u8, json_text: [:0]const u8, schema: ?*const c.cwist_schema_t, heal: ?*const c.cwist_heal_config_t) Error!void {
        if (!consume(c.cwist_db_insert_healed(self.raw, try z(table), try z(json_text), schema, heal))) return error.Rejected;
    }

    /// The database image, for `openMemory` or storage. Owned by the
    /// caller.
    pub fn serialize(self: Db) Error!support.CwistBytes {
        var out: ?*anyopaque = null;
        var len: usize = 0;
        const ok = consume(c.cwist_db_serialize(self.raw, &out, &len));
        const owned = support.CwistBytes.take(@ptrCast(out), len);
        if (!ok) {
            if (owned) |o| o.deinit();
            return error.Rejected;
        }
        return owned orelse error.Rejected;
    }
};

/// A pool of SQLite connections to one database. Thread safe.
pub const DbPool = struct {
    raw: *c.cwist_db_pool_t,

    /// A connection checked out of a pool; `release` it exactly once.
    pub const Lease = struct {
        pool: *c.cwist_db_pool_t,
        db: Db,

        pub fn release(self: Lease) void {
            c.cwist_db_pool_release(self.pool, self.db.raw);
        }
    };

    pub fn init(path: [:0]const u8, max_conns: usize) Error!DbPool {
        return .{ .raw = c.cwist_db_pool_create(try z(path), max_conns) orelse return error.Config };
    }

    /// Closes every connection. Waits for leases that are still out.
    pub fn deinit(self: DbPool) void {
        c.cwist_db_pool_destroy(self.raw);
    }

    /// `deinit` that waits at most `timeout_ms`. False when leases remain:
    /// the pool then stays allocated, refuses new leases and accepts
    /// `release`; call this again later.
    pub fn deinitTimeout(self: DbPool, timeout_ms: u31) bool {
        return c.cwist_db_pool_destroy_timeout(self.raw, timeout_ms);
    }

    /// Blocks until a connection is free.
    pub fn acquire(self: DbPool) ?Lease {
        const db = c.cwist_db_pool_acquire(self.raw);
        if (db == null) return null;
        return .{ .pool = self.raw, .db = .{ .raw = db } };
    }

    pub fn acquireTimeout(self: DbPool, timeout_ms: u31) ?Lease {
        const db = c.cwist_db_pool_acquire_timeout(self.raw, timeout_ms);
        if (db == null) return null;
        return .{ .pool = self.raw, .db = .{ .raw = db } };
    }

    /// Connections currently checked out.
    pub fn inUse(self: DbPool) usize {
        return c.cwist_db_pool_in_use(self.raw);
    }

    pub fn exec(self: DbPool, sql: [:0]const u8) Error!void {
        if (!consume(c.cwist_db_pool_exec(self.raw, try z(sql)))) return error.Rejected;
    }

    /// As `Db.execParams`, on a pooled connection.
    pub fn execParams(self: DbPool, sql: [:0]const u8, params: []const ?[:0]const u8) Error!void {
        var list: [max_params][*c]const u8 = undefined;
        try paramList(params, &list);
        if (!consume(c.cwist_db_pool_exec_params(self.raw, try z(sql), @intCast(params.len), if (params.len == 0) null else &list))) return error.Rejected;
    }

    /// As `Db.query`, on a pooled connection.
    pub fn query(self: DbPool, sql: [:0]const u8) Error!Json {
        var rows: [*c]c.cJSON = null;
        const ok = consume(c.cwist_db_pool_query(self.raw, try z(sql), &rows));
        return takeRows(ok, rows);
    }

    /// As `Db.queryParams`, on a pooled connection.
    pub fn queryParams(self: DbPool, sql: [:0]const u8, params: []const ?[:0]const u8) Error!Json {
        var list: [max_params][*c]const u8 = undefined;
        try paramList(params, &list);
        var rows: [*c]c.cJSON = null;
        const ok = consume(c.cwist_db_pool_query_params(self.raw, try z(sql), @intCast(params.len), if (params.len == 0) null else &list, &rows));
        return takeRows(ok, rows);
    }
};

/// NukeDB: one process-wide disk-backed SQLite handle with an in-memory
/// mirror. `init` installs SIGINT and SIGTERM handlers that sync before
/// exit, as the C function does.
pub const nuke = struct {
    /// Opens (or creates) the database file and starts the periodic sync
    /// when `sync_interval_ms` is above 0. `error.NoMemory` when the
    /// machine lacks the memory for the mirror; `error.Config` otherwise,
    /// including when NukeDB is already running.
    pub fn init(disk_path: [:0]const u8, sync_interval_ms: u31) Error!void {
        const rc = c.cwist_nuke_init(try z(disk_path), sync_interval_ms);
        if (rc == c.CWIST_NUKE_ERR_LOW_MEMORY) return error.NoMemory;
        if (rc != 0) return error.Config;
    }

    /// Refreshes the in-memory mirror from the disk handle.
    pub fn sync() Error!void {
        if (c.cwist_nuke_sync() != 0) return error.Rejected;
    }

    /// Releases the mirror and keeps the disk handle.
    pub fn forceDiskMode() Error!void {
        if (c.cwist_nuke_force_disk_mode() != 0) return error.Rejected;
    }

    /// Syncs a last time and closes the handles.
    pub fn close() void {
        c.cwist_nuke_close();
    }

    /// The SQLite handle for every application operation; null before
    /// `init` and after `close`.
    pub fn sqlite() ?*c.sqlite3 {
        return c.cwist_nuke_get_db();
    }

    /// The database image. Owned by the caller.
    pub fn serialize() ?SqliteBytes {
        var size: c.sqlite3_int64 = 0;
        const p = c.cwist_nuke_serialize(&size);
        if (p == null) return null;
        if (size < 0) {
            c.sqlite3_free(p);
            return null;
        }
        return .{ .ptr = @ptrCast(p), .len = @intCast(size) };
    }

    /// Replaces the database with `image` (copied into memory SQLite
    /// owns), on disk and in the mirror. Images from `nuke.serialize`
    /// and `Db.serialize` both load.
    pub fn deserialize(image: []const u8) Error!void {
        if (image.len == 0) return error.Config;
        const len = std.math.cast(c.sqlite3_int64, image.len) orelse return error.Config;
        const copy: [*]u8 = @ptrCast(c.sqlite3_malloc64(image.len) orelse return error.NoMemory);
        @memcpy(copy[0..image.len], image);
        // SQLite owns `copy` from here on, also when the call fails.
        if (c.cwist_nuke_deserialize(copy, len) != 0) return error.Rejected;
    }
};

/// Schema migrations with a history table (`_cwist_migrations`).
pub const migrate = struct {
    pub const Migration = struct {
        /// Positive and increasing.
        version: u31,
        name: [:0]const u8,
        up: [:0]const u8,
        /// Null marks the migration irreversible.
        down: ?[:0]const u8 = null,
    };

    pub const max_migrations = 128;

    fn toC(migrations: []const Migration, out: *[max_migrations]c.cwist_migration_t) Error!void {
        if (migrations.len > max_migrations) return error.BufferTooSmall;
        for (migrations, 0..) |m, i| {
            out[i] = .{ .version = m.version, .name = try z(m.name), .up_sql = try z(m.up), .down_sql = try zOpt(m.down) };
        }
    }

    /// Applies every migration missing from the history, in version
    /// order, each in its own transaction. At most `max_migrations`.
    pub fn up(db: *c.sqlite3, migrations: []const Migration) Error!void {
        var list: [max_migrations]c.cwist_migration_t = undefined;
        try toC(migrations, &list);
        if (c.cwist_migrate_up(db, &list, @intCast(migrations.len)) != 0) return error.Rejected;
    }

    /// Rolls back the newest `steps` applied migrations. Stops with an
    /// error at an irreversible one.
    pub fn down(db: *c.sqlite3, migrations: []const Migration, steps: u31) Error!void {
        var list: [max_migrations]c.cwist_migration_t = undefined;
        try toC(migrations, &list);
        if (c.cwist_migrate_down(db, &list, @intCast(migrations.len), steps) != 0) return error.Rejected;
    }

    /// The highest applied version; 0 when none.
    pub fn version(db: *c.sqlite3) Error!u31 {
        const v = c.cwist_migrate_version(db);
        if (v < 0) return error.Rejected;
        return @intCast(v);
    }
};

const max_params = 64;

fn paramList(params: []const ?[:0]const u8, out: *[max_params][*c]const u8) Error!void {
    if (params.len > max_params) return error.BufferTooSmall;
    for (params, 0..) |p, i| out[i] = try zOpt(p);
}

fn SqlServer(
    comptime Handle: type,
    comptime api: anytype,
) type {
    return struct {
        raw: *Handle,

        const Self = @This();

        /// Connects with a connection string or URI. `error.Rejected`
        /// when the server cannot be reached or refuses.
        pub fn connect(conninfo: [:0]const u8) Error!Self {
            return .{ .raw = api.connect(try z(conninfo)) orelse return error.Rejected };
        }

        pub fn disconnect(self: Self) void {
            api.disconnect(self.raw);
        }

        pub fn isConnected(self: Self) bool {
            return api.is_connected(self.raw);
        }

        /// Checks that the connection is alive.
        pub fn ping(self: Self) bool {
            return api.ping(self.raw);
        }

        /// Runs a statement without result rows.
        pub fn exec(self: Self, sql: [:0]const u8) Error!void {
            if (!consume(api.exec(self.raw, try z(sql)))) return error.Rejected;
        }

        /// Runs a parameterized statement (at most 64 parameters; null is
        /// SQL NULL). Returns the rows as an array of objects with string
        /// values, or null when the statement returned none.
        pub fn execParams(self: Self, sql: [:0]const u8, params: []const ?[:0]const u8) Error!?Json {
            var list: [max_params][*c]const u8 = undefined;
            try paramList(params, &list);
            var rows: [*c]c.cJSON = null;
            const ok = consume(api.exec_params(self.raw, try z(sql), @intCast(params.len), if (params.len == 0) null else &list, &rows));
            const tree = Json.take(rows);
            if (!ok) {
                if (tree) |t| t.deinit();
                return error.Rejected;
            }
            return tree;
        }

        pub fn begin(self: Self) Error!void {
            if (!consume(api.begin(self.raw))) return error.Rejected;
        }

        pub fn commit(self: Self) Error!void {
            if (!consume(api.commit(self.raw))) return error.Rejected;
        }

        pub fn rollback(self: Self) Error!void {
            if (!consume(api.rollback(self.raw))) return error.Rejected;
        }

        /// The backend's last error message, valid until the next call
        /// on this connection.
        pub fn lastError(self: Self) [:0]const u8 {
            return support.cString(api.last_error(self.raw)) orelse "";
        }
    };
}

/// A PostgreSQL connection (libpq).
pub const Pg = struct {
    raw: *c.cwist_pg_t,

    const Base = SqlServer(c.cwist_pg_t, struct {
        const connect = c.cwist_pg_connect;
        const disconnect = c.cwist_pg_disconnect;
        const is_connected = c.cwist_pg_is_connected;
        const ping = c.cwist_pg_ping;
        const exec = c.cwist_pg_exec;
        const exec_params = c.cwist_pg_exec_params;
        const begin = c.cwist_pg_begin;
        const commit = c.cwist_pg_commit;
        const rollback = c.cwist_pg_rollback;
        const last_error = c.cwist_pg_last_error;
    });

    fn base(self: Pg) Base {
        return .{ .raw = self.raw };
    }

    pub fn connect(conninfo: [:0]const u8) Error!Pg {
        return .{ .raw = (try Base.connect(conninfo)).raw };
    }

    pub fn disconnect(self: Pg) void {
        self.base().disconnect();
    }

    pub fn isConnected(self: Pg) bool {
        return self.base().isConnected();
    }

    pub fn ping(self: Pg) bool {
        return self.base().ping();
    }

    /// Sets the per-query timeout in milliseconds.
    pub fn setTimeoutMs(self: Pg, query_timeout_ms: u31) void {
        c.cwist_pg_set_timeout_ms(self.raw, query_timeout_ms);
    }

    pub fn exec(self: Pg, sql: [:0]const u8) Error!void {
        return self.base().exec(sql);
    }

    pub fn execParams(self: Pg, sql: [:0]const u8, params: []const ?[:0]const u8) Error!?Json {
        return self.base().execParams(sql, params);
    }

    pub fn begin(self: Pg) Error!void {
        return self.base().begin();
    }

    pub fn commit(self: Pg) Error!void {
        return self.base().commit();
    }

    pub fn rollback(self: Pg) Error!void {
        return self.base().rollback();
    }

    pub fn lastError(self: Pg) [:0]const u8 {
        return self.base().lastError();
    }
};

/// A MySQL or MariaDB connection.
pub const MySql = SqlServer(c.cwist_mysql_t, struct {
    const connect = c.cwist_mysql_connect;
    const disconnect = c.cwist_mysql_disconnect;
    const is_connected = c.cwist_mysql_is_connected;
    const ping = c.cwist_mysql_ping;
    const exec = c.cwist_mysql_exec;
    const exec_params = c.cwist_mysql_exec_params;
    const begin = c.cwist_mysql_begin;
    const commit = c.cwist_mysql_commit;
    const rollback = c.cwist_mysql_rollback;
    const last_error = c.cwist_mysql_last_error;
});

fn SqlPool(
    comptime PoolHandle: type,
    comptime ConnType: type,
    comptime api: anytype,
) type {
    return struct {
        raw: *PoolHandle,

        const Self = @This();

        /// A connection checked out of the pool; `release` it exactly once.
        pub const Lease = struct {
            pool: *PoolHandle,
            conn: ConnType,

            pub fn release(self: Lease) void {
                api.release(self.pool, self.conn.raw);
            }
        };

        pub fn init(conninfo: [:0]const u8, size: usize) Error!Self {
            return .{ .raw = api.create(try z(conninfo), size) orelse return error.Rejected };
        }

        pub fn deinit(self: Self) void {
            api.destroy(self.raw);
        }

        pub fn acquire(self: Self) ?Lease {
            const conn = api.acquire(self.raw) orelse return null;
            return .{ .pool = self.raw, .conn = .{ .raw = conn } };
        }

        pub fn exec(self: Self, sql: [:0]const u8) Error!void {
            if (!consume(api.exec(self.raw, try z(sql)))) return error.Rejected;
        }

        pub fn execParams(self: Self, sql: [:0]const u8, params: []const ?[:0]const u8) Error!?Json {
            var list: [max_params][*c]const u8 = undefined;
            try paramList(params, &list);
            var rows: [*c]c.cJSON = null;
            const ok = consume(api.exec_params(self.raw, try z(sql), @intCast(params.len), if (params.len == 0) null else &list, &rows));
            const tree = Json.take(rows);
            if (!ok) {
                if (tree) |t| t.deinit();
                return error.Rejected;
            }
            return tree;
        }
    };
}

/// A pool of PostgreSQL connections. Thread safe.
pub const PgPool = SqlPool(c.cwist_pg_pool_t, Pg, struct {
    const create = c.cwist_pg_pool_create;
    const destroy = c.cwist_pg_pool_destroy;
    const acquire = c.cwist_pg_pool_acquire;
    const release = c.cwist_pg_pool_release;
    const exec = c.cwist_pg_pool_exec;
    const exec_params = c.cwist_pg_pool_exec_params;
});

/// A pool of MySQL or MariaDB connections. Thread safe.
pub const MySqlPool = SqlPool(c.cwist_mysql_pool_t, MySql, struct {
    const create = c.cwist_mysql_pool_create;
    const destroy = c.cwist_mysql_pool_destroy;
    const acquire = c.cwist_mysql_pool_acquire;
    const release = c.cwist_mysql_pool_release;
    const exec = c.cwist_mysql_pool_exec;
    const exec_params = c.cwist_mysql_pool_exec_params;
});

/// The ORM over a SQL socket.
///
/// `where` arguments are comparisons joined by AND; values in JSON data
/// are escaped and names quoted by CWIST. The raw `sql` of `exec`,
/// `query` and `queryTyped` is sent as it is: never build it from
/// untrusted input.
pub const Orm = struct {
    raw: *c.cwist_orm_t,

    pub const Dialect = enum { sqlite, postgres, mysql, mariadb, oracle, mssql };

    /// One cell of a typed result. Text and blob point into the result.
    pub const Cell = union(enum) {
        null,
        integer: i64,
        real: f64,
        text: [:0]const u8,
        blob: []const u8,
    };

    /// A result set typed by SQLite storage class. `deinit` frees it.
    pub const Result = struct {
        raw: *c.cwist_orm_result_t,

        pub fn deinit(self: Result) void {
            c.cwist_orm_result_free(self.raw);
        }

        pub fn rowCount(self: Result) usize {
            return self.raw.row_count;
        }

        pub fn columnCount(self: Result) usize {
            return self.raw.column_count;
        }

        pub fn columnName(self: Result, column: usize) ?[:0]const u8 {
            if (column >= self.raw.column_count or self.raw.columns == null) return null;
            return support.cString(self.raw.columns[column]);
        }

        pub fn columnIndex(self: Result, name: [:0]const u8) ?usize {
            if (support.hasNul(name)) return null;
            const i = c.cwist_orm_result_column_index(self.raw, name.ptr);
            return if (i >= self.raw.column_count) null else i;
        }

        pub fn cell(self: Result, row: usize, column: usize) ?Cell {
            const v = c.cwist_orm_result_cell(self.raw, row, column);
            if (v == null) return null;
            return switch (v.*.type) {
                c.CWIST_ORM_TYPE_INTEGER => .{ .integer = v.*.i64 },
                c.CWIST_ORM_TYPE_REAL => .{ .real = v.*.real },
                c.CWIST_ORM_TYPE_TEXT => .{ .text = support.cString(v.*.text) orelse "" },
                c.CWIST_ORM_TYPE_BLOB => .{ .blob = if (v.*.blob == null) "" else v.*.blob[0..v.*.blob_len] },
                else => .null,
            };
        }
    };

    /// Opens a SQLite database (a path or ":memory:") behind an
    /// in-process SQL socket and an ORM session on it. The worker thread
    /// opens the database: a path that cannot be opened makes the first
    /// statement fail, not this call.
    pub fn openSqlite(path: [:0]const u8) Error!Orm {
        const fd = c.cwist_db_transfer_sqlite_to_socket(try z(path));
        if (fd < 0) return error.Config;
        return openSocket(fd);
    }

    /// An ORM session on a SQL socket. Takes ownership of the descriptor,
    /// also when it fails.
    pub fn openSocket(socket_fd: c_int) Error!Orm {
        return .{ .raw = c.cwist_orm_open_socket(socket_fd) orelse {
            _ = std.c.close(socket_fd);
            return error.NoMemory;
        } };
    }

    /// Rolls back an open transaction and closes the socket.
    pub fn close(self: Orm) void {
        c.cwist_orm_close_socket(self.raw);
    }

    /// Process-wide: sessions opened afterwards commit after every write
    /// (default off).
    pub fn immediateCommit(enable: bool) void {
        c.cwist_orm_immediate_commit(enable);
    }

    pub fn useDialect(self: Orm, dialect: Dialect) void {
        c.cwist_orm_use_dialect(self.raw, switch (dialect) {
            .sqlite => c.CWIST_ORM_SQLITE,
            .postgres => c.CWIST_ORM_POSTGRES,
            .mysql => c.CWIST_ORM_MYSQL,
            .mariadb => c.CWIST_ORM_MARIADB,
            .oracle => c.CWIST_ORM_ORACLE,
            .mssql => c.CWIST_ORM_MSSQL,
        });
    }

    fn check(err: c.cwist_error_t) Error!void {
        if (!consume(err)) return error.Rejected;
    }

    /// Sends `COMMIT`. Fails when no transaction is open: start one with
    /// `exec("BEGIN")`.
    pub fn commit(self: Orm) Error!void {
        return check(c.cwist_orm_commit(self.raw));
    }

    /// Sends `ROLLBACK`. Fails when no transaction is open.
    pub fn rollback(self: Orm) Error!void {
        return check(c.cwist_orm_rollback(self.raw));
    }

    pub fn exec(self: Orm, sql: [:0]const u8) Error!void {
        return check(c.cwist_orm_exec(self.raw, try z(sql)));
    }

    /// Returns an array of row objects; canonical integer text becomes a
    /// number. `queryTyped` keeps the column types.
    pub fn query(self: Orm, sql: [:0]const u8) Error!Json {
        var rows: [*c]c.cJSON = null;
        const ok = consume(c.cwist_orm_query(self.raw, try z(sql), &rows));
        return takeRows(ok, rows);
    }

    pub fn queryTyped(self: Orm, sql: [:0]const u8) Error!Result {
        var result: [*c]c.cwist_orm_result_t = null;
        const ok = consume(c.cwist_orm_query_typed(self.raw, try z(sql), &result));
        if (!ok or result == null) {
            if (result != null) c.cwist_orm_result_free(result);
            return error.Rejected;
        }
        return .{ .raw = result };
    }

    /// Inserts the members of the object `data` (borrowed) as one row.
    pub fn insert(self: Orm, table: [:0]const u8, data: Value) Error!void {
        return check(c.cwist_orm_insert(self.raw, try z(table), data.raw));
    }

    /// Updates the rows matching `where` (null: every row).
    pub fn update(self: Orm, table: [:0]const u8, data: Value, where: ?[:0]const u8) Error!void {
        return check(c.cwist_orm_update(self.raw, try z(table), data.raw, try zOpt(where)));
    }

    /// Deletes the rows matching `where` (null: every row).
    pub fn delete(self: Orm, table: [:0]const u8, where: ?[:0]const u8) Error!void {
        return check(c.cwist_orm_delete(self.raw, try z(table), try zOpt(where)));
    }

    /// `SELECT columns FROM table [WHERE where]`; `columns` is a list of
    /// names separated by commas.
    pub fn select(self: Orm, table: [:0]const u8, columns: [:0]const u8, where: ?[:0]const u8) Error!Json {
        var rows: [*c]c.cJSON = null;
        const ok = consume(c.cwist_orm_select(self.raw, try z(table), try z(columns), try zOpt(where), &rows));
        return takeRows(ok, rows);
    }

    /// Inserts a row and returns the column `returning` of the new row as
    /// `T`: `c_int`, `c_long` or `c_longlong`. With the SQLite, MySQL and
    /// MariaDB dialects the value is the last insert id, whatever the
    /// column.
    pub fn insertReturning(self: Orm, comptime T: type, table: [:0]const u8, data: Value, returning: [:0]const u8) Error!T {
        var out: T = 0;
        const t = try z(table);
        const r = try z(returning);
        try check(switch (T) {
            c_int => c.cwist_orm_insert_returning_int(self.raw, t, data.raw, r, &out),
            c_long => c.cwist_orm_insert_returning_long(self.raw, t, data.raw, r, &out),
            c_longlong => c.cwist_orm_insert_returning_llong(self.raw, t, data.raw, r, &out),
            else => @compileError("insertReturning supports c_int, c_long and c_longlong"),
        });
        return out;
    }

    /// `insertReturning` through the fixed-width C function.
    pub fn insertReturningI64(self: Orm, table: [:0]const u8, data: Value, returning: [:0]const u8) Error!i64 {
        var out: i64 = 0;
        try check(c.cwist_orm_insert_returning_i64(self.raw, try z(table), data.raw, try z(returning), &out));
        return out;
    }

    /// `insertReturning` with the value as JSON owned by the caller.
    pub fn insertReturningJson(self: Orm, table: [:0]const u8, data: Value, returning: [:0]const u8) Error!Json {
        var out: [*c]c.cJSON = null;
        const ok = consume(c.cwist_orm_insert_returning_json(self.raw, try z(table), data.raw, try z(returning), &out));
        return takeRows(ok, out);
    }

    /// One column of the first matching row as `T`: `c_int`, `c_long`,
    /// `c_longlong` or `f64`.
    pub fn selectOne(self: Orm, comptime T: type, table: [:0]const u8, column: [:0]const u8, where: ?[:0]const u8) Error!T {
        var out: T = 0;
        const t = try z(table);
        const col = try z(column);
        const w = try zOpt(where);
        try check(switch (T) {
            c_int => c.cwist_orm_select_one_int(self.raw, t, col, w, &out),
            c_long => c.cwist_orm_select_one_long(self.raw, t, col, w, &out),
            c_longlong => c.cwist_orm_select_one_llong(self.raw, t, col, w, &out),
            f64 => c.cwist_orm_select_one_double(self.raw, t, col, w, &out),
            else => @compileError("selectOne supports c_int, c_long, c_longlong and f64"),
        });
        return out;
    }

    pub fn selectOneI64(self: Orm, table: [:0]const u8, column: [:0]const u8, where: ?[:0]const u8) Error!i64 {
        var out: i64 = 0;
        try check(c.cwist_orm_select_one_i64(self.raw, try z(table), try z(column), try zOpt(where), &out));
        return out;
    }

    /// One text column of the first matching row. Owned by the caller
    /// (`cwist_free` memory).
    pub fn selectOneString(self: Orm, table: [:0]const u8, column: [:0]const u8, where: ?[:0]const u8) Error!CwistString {
        var out: [*c]u8 = null;
        const ok = consume(c.cwist_orm_select_one_string(self.raw, try z(table), try z(column), try zOpt(where), &out));
        if (!ok or out == null) {
            if (out != null) c.cwist_free(out);
            return error.Rejected;
        }
        return CwistString.take(out) orelse error.Rejected;
    }

    pub fn selectOneJson(self: Orm, table: [:0]const u8, column: [:0]const u8, where: ?[:0]const u8) Error!Json {
        var out: [*c]c.cJSON = null;
        const ok = consume(c.cwist_orm_select_one_json(self.raw, try z(table), try z(column), try zOpt(where), &out));
        return takeRows(ok, out);
    }
};

const max_args = 64;

const Args = struct {
    ptrs: [max_args]?*const anyopaque = undefined,
    lens: [max_args]usize = undefined,

    fn init(args: []const []const u8) Error!Args {
        if (args.len == 0 or args.len > max_args) return error.Config;
        var self: Args = .{};
        for (args, 0..) |a, i| {
            self.ptrs[i] = a.ptr;
            self.lens[i] = a.len;
        }
        return self;
    }
};

/// A parsed RESP2 reply tree; `deinit` the root only.
pub const RedisReply = struct {
    raw: *c.cwist_redis_reply_t,

    pub const Kind = enum { status, err, integer, bulk, array, other };

    pub fn deinit(self: RedisReply) void {
        c.cwist_redis_reply_free(self.raw);
    }

    pub fn kind(self: RedisReply) Kind {
        return switch (self.raw.type) {
            '+' => .status,
            '-' => .err,
            ':' => .integer,
            '$' => .bulk,
            '*' => .array,
            else => .other,
        };
    }

    /// The text of a status, error, integer or bulk reply; null for a
    /// null bulk string.
    pub fn str(self: RedisReply) ?[]const u8 {
        if (self.raw.str == null) return null;
        return self.raw.str[0..self.raw.len];
    }

    pub fn integer(self: RedisReply) i64 {
        return self.raw.integer;
    }

    pub fn len(self: RedisReply) usize {
        return self.raw.elements;
    }

    /// Element `index` of an array reply, valid as long as the root.
    pub fn at(self: RedisReply, index: usize) ?RedisReply {
        if (index >= self.raw.elements or self.raw.element == null) return null;
        const child = self.raw.element[index];
        if (child == null) return null;
        return .{ .raw = child };
    }
};

/// One Redis connection (RESP2). Not thread safe, except that `close`
/// from another thread ends a blocking `subscribe`. The typed helpers
/// (`auth`, `select`, `get`, `set`, `setex`, `del`, `expire`, `publish`)
/// fail with `error.Rejected` on a server error reply.
pub const Redis = struct {
    raw: *c.cwist_redis_t,

    pub fn connect(host: [:0]const u8, port: u16) Error!Redis {
        return .{ .raw = c.cwist_redis_connect(try z(host), port) orelse return error.Rejected };
    }

    pub fn close(self: Redis) void {
        c.cwist_redis_close(self.raw);
    }

    /// Send and receive timeout of the connection.
    pub fn setTimeoutMs(self: Redis, timeout_ms: u31) Error!void {
        if (c.cwist_redis_set_timeout_ms(self.raw, timeout_ms) != 0) return error.Config;
    }

    fn check(err: c.cwist_error_t) Error!void {
        if (!consume(err)) return error.Rejected;
    }

    /// AUTH. Sent in clear text: CWIST refuses non-loopback peers unless
    /// `CWIST_REDIS_ALLOW_INSECURE_AUTH=1`. `error.Rejected` when the
    /// server refuses the credentials; the connection stays usable.
    pub fn auth(self: Redis, username: ?[:0]const u8, password: [:0]const u8) Error!void {
        return check(c.cwist_redis_auth(self.raw, try zOpt(username), try z(password)));
    }

    pub fn select(self: Redis, database: u32) Error!void {
        return check(c.cwist_redis_select(self.raw, database));
    }

    /// Sends `cmd`, a plain text command such as "GET foo" (CWIST adds
    /// the line end) or a complete RESP frame, and returns the reply
    /// text. Null for a null, array or error reply: use `commandReply` to
    /// tell them apart. Owned by the caller.
    pub fn command(self: Redis, cmd: [:0]const u8) Error!?CwistString {
        var out: [*c]u8 = null;
        const ok = consume(c.cwist_redis_command(self.raw, try z(cmd), &out));
        const owned = CwistString.take(out);
        if (!ok) {
            if (owned) |o| o.deinit();
            return error.Rejected;
        }
        return owned;
    }

    /// Sends a command as binary-safe arguments (1 to 64) and returns the
    /// reply bytes; null for a null, array or error reply.
    pub fn commandArgs(self: Redis, args: []const []const u8) Error!?CwistString {
        const a = try Args.init(args);
        var out: [*c]u8 = null;
        var out_len: usize = 0;
        const ok = consume(c.cwist_redis_command_argv(self.raw, args.len, &a.ptrs, &a.lens, &out, &out_len));
        const owned = CwistString.takeLen(out, out_len);
        if (!ok) {
            if (owned) |o| o.deinit();
            return error.Rejected;
        }
        return owned;
    }

    /// Sends a command and returns the whole reply tree, for commands
    /// that answer with arrays. A Redis error reply is `error.Rejected`.
    pub fn commandReply(self: Redis, args: []const []const u8) Error!RedisReply {
        const a = try Args.init(args);
        var reply: [*c]c.cwist_redis_reply_t = null;
        const ok = consume(c.cwist_redis_command_argv_reply(self.raw, args.len, &a.ptrs, &a.lens, &reply));
        if (!ok or reply == null) {
            if (reply != null) c.cwist_redis_reply_free(reply);
            return error.Rejected;
        }
        return .{ .raw = reply };
    }

    /// The value of `key`; null when it does not exist.
    pub fn get(self: Redis, key: [:0]const u8) Error!?CwistString {
        var out: [*c]u8 = null;
        const ok = consume(c.cwist_redis_get(self.raw, try z(key), &out));
        const owned = CwistString.take(out);
        if (!ok) {
            if (owned) |o| o.deinit();
            return error.Rejected;
        }
        return owned;
    }

    pub fn set(self: Redis, key: [:0]const u8, value: [:0]const u8) Error!void {
        return check(c.cwist_redis_set(self.raw, try z(key), try z(value)));
    }

    pub fn setex(self: Redis, key: [:0]const u8, value: [:0]const u8, seconds: u31) Error!void {
        return check(c.cwist_redis_setex(self.raw, try z(key), try z(value), seconds));
    }

    pub fn del(self: Redis, key: [:0]const u8) Error!void {
        return check(c.cwist_redis_del(self.raw, try z(key)));
    }

    pub fn expire(self: Redis, key: [:0]const u8, seconds: u31) Error!void {
        return check(c.cwist_redis_expire(self.raw, try z(key), seconds));
    }

    pub fn publish(self: Redis, channel: [:0]const u8, message: [:0]const u8) Error!void {
        return check(c.cwist_redis_publish(self.raw, try z(channel), try z(message)));
    }

    /// Subscribes to up to 16 channels and blocks, calling
    /// `on_message(context, channel, message)` on this thread for every
    /// message. Returns when `close` is called on this connection, from
    /// another thread or from `on_message` itself, or the connection
    /// fails; use a dedicated connection on a background thread.
    pub fn subscribe(self: Redis, channels: []const [:0]const u8, context: anytype, comptime on_message: anytype) Error!void {
        const Context = @TypeOf(context);
        checkContext(Context);
        var list: [17][*c]const u8 = undefined;
        if (channels.len == 0 or channels.len >= list.len) return error.Config;
        for (channels, 0..) |ch, i| list[i] = try z(ch);
        list[channels.len] = null;
        const T = struct {
            fn call(channel: [*c]const u8, message: [*c]const u8, ctx: ?*anyopaque) callconv(.c) void {
                on_message(ctxCast(Context, ctx), support.cString(channel) orelse "", support.cString(message) orelse "");
            }
        };
        return check(c.cwist_redis_subscribe(self.raw, &list, &T.call, ctxPtr(context)));
    }

    /// Subscribes to up to 16 channel patterns (PSUBSCRIBE) and blocks,
    /// calling `on_message(context, channel, payload)` with binary-safe
    /// payload bytes for every matching message. Stop by calling `close`
    /// from another thread or from `on_message`.
    pub fn psubscribe(self: Redis, patterns: []const [:0]const u8, context: anytype, comptime on_message: anytype) Error!void {
        const Context = @TypeOf(context);
        checkContext(Context);
        var list: [16][*c]const u8 = undefined;
        if (patterns.len == 0 or patterns.len > list.len) return error.Config;
        for (patterns, 0..) |pat, i| list[i] = try z(pat);
        const T = struct {
            fn call(channel: [*c]const u8, payload: [*c]const u8, payload_len: usize, ctx: ?*anyopaque) callconv(.c) void {
                const bytes: []const u8 = if (payload == null) "" else payload[0..payload_len];
                on_message(ctxCast(Context, ctx), support.cString(channel) orelse "", bytes);
            }
        };
        return check(c.cwist_redis_psubscribe(self.raw, &list, patterns.len, &T.call, ctxPtr(context)));
    }
};

/// A pool of Redis connections. Thread safe. A view from `App.redisPool`
/// belongs to the app: do not `deinit` it.
pub const RedisPool = struct {
    raw: *c.cwist_redis_pool_t,

    pub fn init(host: [:0]const u8, port: u16, max_conns: usize) Error!RedisPool {
        return .{ .raw = c.cwist_redis_pool_create(try z(host), port, max_conns) orelse return error.Rejected };
    }

    pub fn deinit(self: RedisPool) void {
        c.cwist_redis_pool_destroy(self.raw);
    }

    /// Configures an AUTH password automatically applied to pooled and
    /// reconnected connections. Passing null clears the stored password.
    pub fn setAuth(self: RedisPool, password: ?[:0]const u8) Error!void {
        return check(c.cwist_redis_pool_set_auth(self.raw, try zOpt(password)));
    }

    /// Configures the logical database index (SELECT) automatically applied
    /// to pooled and reconnected connections.
    pub fn setDb(self: RedisPool, db_index: u31) Error!void {
        return check(c.cwist_redis_pool_set_db(self.raw, db_index));
    }

    fn check(err: c.cwist_error_t) Error!void {
        if (!consume(err)) return error.Rejected;
    }

    pub fn get(self: RedisPool, key: [:0]const u8) Error!?CwistString {
        var out: [*c]u8 = null;
        const ok = consume(c.cwist_redis_pool_get(self.raw, try z(key), &out));
        const owned = CwistString.take(out);
        if (!ok) {
            if (owned) |o| o.deinit();
            return error.Rejected;
        }
        return owned;
    }

    pub fn set(self: RedisPool, key: [:0]const u8, value: [:0]const u8) Error!void {
        return check(c.cwist_redis_pool_set(self.raw, try z(key), try z(value)));
    }

    pub fn setex(self: RedisPool, key: [:0]const u8, value: [:0]const u8, seconds: u31) Error!void {
        return check(c.cwist_redis_pool_setex(self.raw, try z(key), try z(value), seconds));
    }

    pub fn del(self: RedisPool, key: [:0]const u8) Error!void {
        return check(c.cwist_redis_pool_del(self.raw, try z(key)));
    }

    pub fn publish(self: RedisPool, channel: [:0]const u8, message: [:0]const u8) Error!void {
        return check(c.cwist_redis_pool_publish(self.raw, try z(channel), try z(message)));
    }

    /// As `Redis.commandArgs`, on a pooled connection.
    pub fn commandArgs(self: RedisPool, args: []const []const u8) Error!?CwistString {
        const a = try Args.init(args);
        var out: [*c]u8 = null;
        var out_len: usize = 0;
        const ok = consume(c.cwist_redis_pool_command_argv(self.raw, args.len, &a.ptrs, &a.lens, &out, &out_len));
        const owned = CwistString.takeLen(out, out_len);
        if (!ok) {
            if (owned) |o| o.deinit();
            return error.Rejected;
        }
        return owned;
    }

    /// Runs one command under a single deadline that covers waiting for
    /// a connection, the request and the whole reply. The command is
    /// never retried once a byte was written. `timeout_ms` must be above
    /// 0.
    pub fn commandReplyTimeout(self: RedisPool, args: []const []const u8, timeout_ms: u32) Error!RedisReply {
        const a = try Args.init(args);
        var reply: [*c]c.cwist_redis_reply_t = null;
        const ok = consume(c.cwist_redis_pool_command_argv_reply_timeout(self.raw, args.len, &a.ptrs, &a.lens, timeout_ms, &reply));
        if (!ok or reply == null) {
            if (reply != null) c.cwist_redis_reply_free(reply);
            return error.Rejected;
        }
        return .{ .raw = reply };
    }
};

/// A NATS connection. One subscription per connection.
pub const Nats = struct {
    raw: *c.cwist_nats_t,

    pub fn connect(url: [:0]const u8) Error!Nats {
        var raw: ?*c.cwist_nats_t = null;
        const ok = consume(c.cwist_nats_connect(&raw, try z(url)));
        if (!ok) {
            if (raw) |r| c.cwist_nats_destroy(r);
            return error.Rejected;
        }
        return .{ .raw = raw orelse return error.Rejected };
    }

    /// Disconnects. Waits for a running message callback; do not call it
    /// from inside one.
    pub fn deinit(self: Nats) void {
        c.cwist_nats_destroy(self.raw);
    }

    /// Calls `on_message(context, subject, data)` for every message on
    /// `subject`, on a NATS client thread. The context is borrowed until
    /// `deinit`. A second subscription on this connection fails.
    pub fn subscribe(self: Nats, subject: [:0]const u8, context: anytype, comptime on_message: anytype) Error!void {
        const Context = @TypeOf(context);
        checkContext(Context);
        const T = struct {
            fn call(subj: [*c]const u8, data: [*c]const u8, len: usize, ctx: ?*anyopaque) callconv(.c) void {
                const bytes: []const u8 = if (data == null) "" else data[0..len];
                on_message(ctxCast(Context, ctx), support.cString(subj) orelse "", bytes);
            }
        };
        if (!consume(c.cwist_nats_subscribe(self.raw, try z(subject), &T.call, ctxPtr(context)))) return error.Rejected;
    }

    pub fn publishString(self: Nats, subject: [:0]const u8, data: [:0]const u8) Error!void {
        if (!consume(c.cwist_nats_publish_string(self.raw, try z(subject), try z(data)))) return error.Rejected;
    }

    /// Publishes binary-safe `data` to `subject`.
    pub fn publishBytes(self: Nats, subject: [:0]const u8, data: []const u8) Error!void {
        const ptr: ?*const anyopaque = if (data.len == 0) null else data.ptr;
        if (!consume(c.cwist_nats_publish_bytes(self.raw, try z(subject), ptr, data.len))) return error.Rejected;
    }

    /// Flushes pending outbound messages, waiting up to `timeout_ms`.
    pub fn flush(self: Nats, timeout_ms: u31) Error!void {
        if (!consume(c.cwist_nats_flush(self.raw, timeout_ms))) return error.Rejected;
    }

    /// Cancels the active subscription on this connection.
    pub fn unsubscribe(self: Nats) Error!void {
        if (!consume(c.cwist_nats_unsubscribe(self.raw))) return error.Rejected;
    }

    /// Processes incoming messages (see the C documentation of
    /// `cwist_nats_dispatch`).
    pub fn dispatch(self: Nats) void {
        c.cwist_nats_dispatch(self.raw);
    }

    /// The underlying cnats connection, borrowed.
    pub fn native(self: Nats) ?*c.natsConnection {
        return c.cwist_nats_native(self.raw);
    }
};

/// A durable, at-least-once job queue over Redis streams or NATS
/// JetStream. The connection is borrowed and must outlive the queue.
pub const JobQueue = struct {
    raw: *c.cwist_job_queue_t,

    /// Smallest `out_id` buffer `enqueueDelayed` takes: every job ID of
    /// either backend fits with its NUL terminator.
    pub const min_id_len = 64;

    pub const Options = struct {
        name: [:0]const u8,
        /// Worker identity in the consumer group; null picks a unique one.
        consumer: ?[:0]const u8 = null,
        /// 0 selects the default (30000).
        visibility_timeout_ms: u64 = 0,
        /// Deliveries before a job is dead-lettered; 0 selects 5.
        max_retries: u32 = 0,
        retry_delay_ms: u64 = 0,
    };

    /// A claimed job. Finish it with `JobQueue.ack` or `JobQueue.nack`
    /// (both free it), or `deinit` it to let it be reclaimed later.
    pub const Job = struct {
        raw: *c.cwist_job_t,

        pub fn payload(self: Job) []const u8 {
            var len: usize = 0;
            const p = c.cwist_job_payload(self.raw, &len) orelse return "";
            return @as([*]const u8, @ptrCast(p))[0..len];
        }

        /// The tag the job was enqueued with, if any.
        pub fn kind(self: Job) ?[:0]const u8 {
            return support.cString(c.cwist_job_type(self.raw));
        }

        pub fn id(self: Job) ?[:0]const u8 {
            return support.cString(c.cwist_job_id(self.raw));
        }

        /// Deliveries so far, this one included.
        pub fn attempts(self: Job) u32 {
            return c.cwist_job_attempts(self.raw);
        }

        pub fn deinit(self: Job) void {
            c.cwist_job_destroy(self.raw);
        }
    };

    fn toC(options: Options) Error!c.cwist_job_queue_opts_t {
        return .{
            .name = try z(options.name),
            .consumer = try zOpt(options.consumer),
            .visibility_timeout_ms = options.visibility_timeout_ms,
            .max_retries = options.max_retries,
            .retry_delay_ms = options.retry_delay_ms,
        };
    }

    pub fn initRedis(conn: Redis, options: Options) Error!JobQueue {
        const opts = try toC(options);
        return .{ .raw = c.cwist_job_queue_create_redis(conn.raw, &opts) orelse return error.Rejected };
    }

    /// Needs a JetStream-enabled server.
    pub fn initNats(conn: Nats, options: Options) Error!JobQueue {
        const opts = try toC(options);
        return .{ .raw = c.cwist_job_queue_create_nats(conn.raw, &opts) orelse return error.Rejected };
    }

    pub fn deinit(self: JobQueue) void {
        c.cwist_job_queue_destroy(self.raw);
    }

    /// Persists a job. The payload is copied.
    pub fn enqueue(self: JobQueue, payload: []const u8, kind: ?[:0]const u8) Error!void {
        if (!consume(c.cwist_job_queue_enqueue(self.raw, payload.ptr, payload.len, try zOpt(kind)))) return error.Rejected;
    }

    /// Persists a job scheduled to become claimable after `delay_ms`.
    /// When `out_id` is provided, writes the scheduled job identifier into
    /// it and returns the NUL-trimmed slice. `error.BufferTooSmall` when it
    /// is shorter than `min_id_len`; no job is stored then.
    pub fn enqueueDelayed(
        self: JobQueue,
        kind: ?[:0]const u8,
        payload: []const u8,
        delay_ms: u64,
        out_id: ?[]u8,
    ) Error!?[]const u8 {
        // C stores the job first and then cuts the ID to the buffer.
        if (out_id) |buf| {
            if (buf.len < min_id_len) return error.BufferTooSmall;
            buf[0] = 0;
        }
        const id_ptr: [*c]u8 = if (out_id) |buf| buf.ptr else null;
        const id_cap: usize = if (out_id) |buf| buf.len else 0;
        if (!consume(c.cwist_job_queue_enqueue_delayed(
            self.raw,
            try zOpt(kind),
            payload.ptr,
            payload.len,
            delay_ms,
            id_ptr,
            id_cap,
        ))) return error.Rejected;
        if (out_id) |buf| return std.mem.sliceTo(buf, 0);
        return null;
    }

    /// Refreshes the visibility lease of an in-flight claimed job: the
    /// queue's visibility timeout starts again from now. `extra_ms` is only
    /// a hint that both backends ignore, so it does not make the lease
    /// longer. Call this again before the visibility timeout runs out.
    pub fn extendLease(self: JobQueue, job: Job, extra_ms: u64) Error!void {
        if (!consume(c.cwist_job_queue_extend_lease(self.raw, job.raw, extra_ms))) return error.Rejected;
    }

    /// Moves up to `max_count` dead-lettered jobs back onto the ready queue
    /// and returns how many were replayed.
    pub fn replayDead(self: JobQueue, max_count: usize) Error!usize {
        var replayed: usize = 0;
        if (!consume(c.cwist_job_queue_replay_dead(self.raw, max_count, &replayed))) return error.Rejected;
        return replayed;
    }

    /// Claims one job, waiting up to `timeout_ms` (0: one poll). Null
    /// when none appeared.
    pub fn claim(self: JobQueue, timeout_ms: u64) Error!?Job {
        var job: ?*c.cwist_job_t = null;
        var err = c.cwist_job_queue_claim(self.raw, timeout_ms, &job);
        const ok = c.cwist_error_is_ok_extern(&err);
        const timed_out = !ok and err.errtype == c.CWIST_ERR_INT16 and err.@"error".err_i16 == c.CWIST_ERROR_TIMEOUT;
        c.cwist_error_dispose(&err);
        if (job) |j| {
            if (ok) return .{ .raw = j };
            c.cwist_job_destroy(j);
        }
        if (ok or timed_out) return null;
        return error.Rejected;
    }

    /// Removes the job for good. Frees `job` either way.
    pub fn ack(self: JobQueue, job: Job) Error!void {
        if (!consume(c.cwist_job_queue_ack(self.raw, job.raw))) return error.Rejected;
    }

    /// Returns the job for another delivery, or dead-letters it once its
    /// retries are used up. Frees `job` either way.
    pub fn nack(self: JobQueue, job: Job) Error!void {
        if (!consume(c.cwist_job_queue_nack(self.raw, job.raw))) return error.Rejected;
    }

    /// Jobs in the dead-letter store.
    pub fn deadCount(self: JobQueue) Error!u64 {
        var count: u64 = 0;
        if (!consume(c.cwist_job_queue_dead_count(self.raw, &count))) return error.Rejected;
        return count;
    }
};

/// In-process background workers with a delayed-job queue. Thread safe.
/// A view from `App.scheduler` belongs to the app: do not `deinit` it.
///
/// A job is a comptime function `fn (Context) void` plus its context.
/// The context is borrowed until the job has run, or until
/// `cancelPending` dropped it.
pub const Scheduler = struct {
    raw: *c.cwist_scheduler_t,

    fn JobTrampoline(comptime Context: type, comptime func: anytype) type {
        checkContext(Context);
        return struct {
            fn call(arg: ?*anyopaque) callconv(.c) void {
                if (Context != void and arg == null) return;
                func(ctxCast(Context, arg));
            }
        };
    }

    pub fn init(worker_count: usize, queue_capacity: usize) Error!Scheduler {
        return .{ .raw = c.cwist_scheduler_create(worker_count, queue_capacity) orelse return error.NoMemory };
    }

    /// Runs the immediate jobs still queued, drops delayed jobs that have
    /// not fired, and stops the workers.
    pub fn deinit(self: Scheduler) void {
        c.cwist_scheduler_destroy(self.raw);
    }

    /// Runs `func(context)` on a worker as soon as one is free.
    pub fn submit(self: Scheduler, context: anytype, comptime func: anytype) Error!void {
        const T = JobTrampoline(@TypeOf(context), func);
        if (!c.cwist_scheduler_submit(self.raw, &T.call, ctxPtr(context))) return error.Rejected;
    }

    /// Runs `func(context)` after `delay_ms`.
    pub fn schedule(self: Scheduler, context: anytype, comptime func: anytype, delay_ms: u64) Error!void {
        const T = JobTrampoline(@TypeOf(context), func);
        if (!c.cwist_scheduler_schedule(self.raw, &T.call, ctxPtr(context), delay_ms)) return error.Rejected;
    }

    /// Delayed jobs that have not fired yet.
    pub fn pendingCount(self: Scheduler) usize {
        return c.cwist_scheduler_pending_count(self.raw);
    }

    /// Cancels every delayed job that has not fired and returns how many.
    /// `drop`, when not null, is called with the context of each
    /// cancelled job, so every pending job must then have a context of
    /// type `Context`.
    pub fn cancelPending(self: Scheduler, comptime Context: type, comptime drop: ?fn (Context) void) usize {
        const T = struct {
            fn call(arg: ?*anyopaque) callconv(.c) void {
                if (Context != void and arg == null) return;
                drop.?(ctxCast(Context, arg));
            }
        };
        checkContext(Context);
        return c.cwist_scheduler_cancel_pending(self.raw, if (drop == null) null else &T.call);
    }
};

/// Encryption of a SQLite image under a caller-managed 32-byte key (a
/// random data key per seal, wrapped by the caller's key, authenticated).
pub const crypt = struct {
    pub const key_len = 32;
    pub const Key = [key_len]u8;

    fn ctx(key: *const Key) c.cwist_db_crypt_ctx_t {
        var out: c.cwist_db_crypt_ctx_t = undefined;
        out.kek = key.*;
        return out;
    }

    /// Seals `image`. The blob is owned by the caller.
    pub fn seal(key: *const Key, image: []const u8) Error!MallocBytes {
        const k = ctx(key);
        var len: usize = 0;
        return MallocBytes.take(c.cwist_db_crypt_seal(&k, image.ptr, image.len, &len), len) orelse error.Rejected;
    }

    /// Opens a sealed blob (authenticated formats only). `error.Rejected`
    /// for a wrong key or a damaged blob.
    pub fn open(key: *const Key, blob: []const u8) Error!MallocBytes {
        const k = ctx(key);
        var len: usize = 0;
        return MallocBytes.take(c.cwist_db_crypt_open(&k, blob.ptr, blob.len, &len), len) orelse error.Rejected;
    }

    /// Opens an unauthenticated version 1 blob, for migration only: the
    /// result has no integrity protection. Validate it and seal it again.
    pub fn openLegacy(key: *const Key, blob: []const u8) Error!MallocBytes {
        const k = ctx(key);
        var len: usize = 0;
        return MallocBytes.take(c.cwist_db_crypt_open_legacy(&k, blob.ptr, blob.len, &len), len) orelse error.Rejected;
    }
};

/// One-shot transfer of a SQLite database between two servers that share
/// a key.
pub const sync = struct {
    pub const default_port: u16 = c.CWIST_DB_SYNC_DEFAULT_PORT;

    /// Listens on `port`, sends the sealed database to the first client
    /// that authenticates, and returns. Blocks until then.
    pub fn serve(db: *c.sqlite3, key: *const crypt.Key, port: u16) Error!void {
        var k: c.cwist_db_crypt_ctx_t = undefined;
        k.kek = key.*;
        if (c.cwist_db_sync_serve(db, &k, port) != 0) return error.Rejected;
    }

    /// Fetches and opens the database image from a sync server. Owned by
    /// the caller; load it with `Db.openMemory` or `nuke.deserialize`.
    pub fn pull(host: [:0]const u8, port: u16, key: *const crypt.Key) Error!MallocBytes {
        var k: c.cwist_db_crypt_ctx_t = undefined;
        k.kek = key.*;
        var out: [*c]u8 = null;
        var len: usize = 0;
        const rc = c.cwist_db_sync_pull(try z(host), port, &k, &out, &len);
        const owned = MallocBytes.take(out, len);
        if (rc != 0) {
            if (owned) |o| o.deinit();
            return error.Rejected;
        }
        return owned orelse error.Rejected;
    }
};
