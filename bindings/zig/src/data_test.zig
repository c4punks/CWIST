//! In-process tests for the data wrappers (work package 5): SQLite
//! connections and pools, NukeDB, migrations, the socket ORM, the
//! scheduler and database encryption. Tests against Redis, NATS,
//! PostgreSQL and MySQL servers are in data_socket_test.zig.

const std = @import("std");
const cwist = @import("cwist.zig");
const util = @import("util_test.zig");

const testing = std.testing;
const data = cwist.data;
const Json = cwist.Json;

extern "c" fn usleep(usec: c_uint) c_int;

test "data wrappers compile" {
    util.refAll(.{
        data,              data.Db,        data.DbPool,     data.DbPool.Lease, data.nuke,
        data.migrate,      data.Pg,        data.MySql,      data.Orm,          data.Orm.Result,
        data.Redis,        data.RedisPool, data.RedisReply, data.Nats,         data.JobQueue,
        data.JobQueue.Job, data.Scheduler, data.crypt,      data.sync,         data.MallocBytes,
        data.SqliteBytes,
    });
}

fn scratchPath(buf: []u8, comptime name: []const u8) ![:0]const u8 {
    _ = std.c.mkdir(".zig-cache/tmp", 0o755);
    const path = try util.printZ(buf, ".zig-cache/tmp/cwist-zig-" ++ name ++ "-{d}.db", .{std.c.getpid()});
    _ = std.c.unlink(path);
    return path;
}

fn removeDb(path: [:0]const u8) void {
    var buf: [160]u8 = undefined;
    _ = std.c.unlink(path);
    inline for (.{ "-wal", "-shm", "-journal" }) |suffix| {
        if (util.printZ(&buf, "{s}" ++ suffix, .{path})) |p| {
            _ = std.c.unlink(p);
        } else |_| {}
    }
}

test "a SQLite connection: exec, query, image round trip" {
    const db = try data.Db.open(":memory:");
    defer db.close();
    try db.exec("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, note TEXT); INSERT INTO t (name) VALUES ('a'), ('b');");
    try testing.expectError(error.Rejected, db.exec("NOT SQL"));
    try testing.expectError(error.InteriorNul, db.exec("SELECT 1\x00; DROP TABLE t"));
    {
        const rows = try db.query("SELECT id, name, note FROM t ORDER BY id");
        defer rows.deinit();
        try testing.expectEqual(@as(usize, 2), rows.value().len());
        const first = rows.value().at(0).?;
        // Every non-NULL value is a string; NULL is JSON null.
        try testing.expectEqualStrings("1", first.get("id").?.string().?);
        try testing.expectEqualStrings("a", first.get("name").?.string().?);
        try testing.expect(first.get("note").?.isNull());
    }
    try testing.expectError(error.Rejected, db.query("SELECT * FROM missing"));
    {
        // Without a schema the strict query is the plain one.
        const rows = try db.queryStrict("SELECT name FROM t", null);
        defer rows.deinit();
        try testing.expectEqual(@as(usize, 2), rows.value().len());
    }
    try db.insertHealed("t", "{\"name\":\"healed\"}", null, null);
    try testing.expect(db.sqlite() != null);

    const image = try db.serialize();
    defer image.deinit();
    try testing.expect(image.len > 0);
    const copy = try data.Db.openMemory(image.bytes(), true);
    defer copy.close();
    const rows = try copy.query("SELECT name FROM t ORDER BY id");
    defer rows.deinit();
    try testing.expectEqual(@as(usize, 3), rows.value().len());
    try testing.expectEqualStrings("healed", rows.value().at(2).?.get("name").?.string().?);
    // The copy is read-only.
    try testing.expectError(error.Rejected, copy.exec("INSERT INTO t (name) VALUES ('x')"));
    try testing.expectError(error.Config, data.Db.open("/nonexistent-dir/zig/x.db"));
}

test "a SQLite pool: leases, timeouts and shutdown" {
    var buf: [128]u8 = undefined;
    const path = try scratchPath(&buf, "pool");
    defer removeDb(path);
    const pool = try data.DbPool.init(path, 2);
    try pool.exec("CREATE TABLE t (v INTEGER); INSERT INTO t VALUES (7);");
    {
        const rows = try pool.query("SELECT v FROM t");
        defer rows.deinit();
        try testing.expectEqualStrings("7", rows.value().at(0).?.get("v").?.string().?);
    }
    try testing.expectError(error.Rejected, pool.query("SELECT * FROM missing"));
    try testing.expectError(error.Rejected, pool.exec("NOT SQL"));

    const one = pool.acquire() orelse return error.NoLease;
    const two = pool.acquireTimeout(100) orelse return error.NoLease;
    try testing.expectEqual(@as(usize, 2), pool.inUse());
    // Both connections are out: a third lease times out.
    try testing.expect(pool.acquireTimeout(50) == null);
    try one.db.exec("INSERT INTO t VALUES (8)");
    one.release();
    try testing.expectEqual(@as(usize, 1), pool.inUse());
    // A lease is still out: the pool is not destroyed yet.
    try testing.expect(!pool.deinitTimeout(20));
    try testing.expect(pool.acquireTimeout(20) == null);
    two.release();
    try testing.expect(pool.deinitTimeout(1000));

    const again = try data.DbPool.init(path, 1);
    again.deinit();
}

const migrations = [_]data.migrate.Migration{
    .{ .version = 1, .name = "users", .up = "CREATE TABLE users (id INTEGER PRIMARY KEY);", .down = "DROP TABLE users;" },
    .{ .version = 2, .name = "posts", .up = "CREATE TABLE posts (id INTEGER PRIMARY KEY);", .down = "DROP TABLE posts;" },
    .{ .version = 3, .name = "audit", .up = "CREATE TABLE audit (id INTEGER PRIMARY KEY);" },
};

test "migrations go up, down, and stop at an irreversible one" {
    const db = try data.Db.open(":memory:");
    defer db.close();
    const handle = db.sqlite().?;
    try testing.expectEqual(@as(u31, 0), try data.migrate.version(handle));
    try data.migrate.up(handle, migrations[0..2]);
    try testing.expectEqual(@as(u31, 2), try data.migrate.version(handle));
    try data.migrate.down(handle, migrations[0..2], 1);
    try testing.expectEqual(@as(u31, 1), try data.migrate.version(handle));
    try testing.expectError(error.Rejected, db.query("SELECT * FROM posts"));
    try data.migrate.up(handle, &migrations);
    try testing.expectEqual(@as(u31, 3), try data.migrate.version(handle));
    // Version 3 has no down SQL.
    try testing.expectError(error.Rejected, data.migrate.down(handle, &migrations, 1));
    try testing.expectEqual(@as(u31, 3), try data.migrate.version(handle));

    const broken = [_]data.migrate.Migration{.{ .version = 4, .name = "bad", .up = "NOT SQL;" }};
    try testing.expectError(error.Rejected, data.migrate.up(handle, &broken));
    try testing.expectEqual(@as(u31, 3), try data.migrate.version(handle));
    const nul = [_]data.migrate.Migration{.{ .version = 5, .name = "n\x00", .up = "SELECT 1;" }};
    try testing.expectError(error.InteriorNul, data.migrate.up(handle, &nul));
    const many: [data.migrate.max_migrations + 1]data.migrate.Migration = @splat(migrations[0]);
    try testing.expectError(error.BufferTooSmall, data.migrate.up(handle, &many));
}

test "NukeDB: one handle, image out and in" {
    var buf: [128]u8 = undefined;
    const path = try scratchPath(&buf, "nuke");
    defer removeDb(path);
    // NukeDB reports mode changes on C stdout, which is the test runner's
    // channel to the build system: keep it away from there.
    const quiet = try util.Capture.begin(1);
    defer {
        var sink: [1024]u8 = undefined;
        _ = quiet.end(&sink);
    }
    try testing.expect(data.nuke.sqlite() == null);
    try testing.expect(data.nuke.serialize() == null);
    try data.nuke.init(path, 0);
    // Already running.
    try testing.expectError(error.Config, data.nuke.init(path, 0));
    const handle = data.nuke.sqlite() orelse return error.NoHandle;
    const db = data.Db.view(&struct {
        var holder: cwist.c.cwist_db = undefined;
    }.holder);
    db.raw.* = .{ .conn = handle, .pool_slot = 0 };
    try db.exec("CREATE TABLE kv (k TEXT, v TEXT); INSERT INTO kv VALUES ('a', '1');");
    try data.nuke.sync();

    const image = data.nuke.serialize() orelse return error.NoImage;
    defer image.deinit();
    try testing.expect(image.len > 0);
    // NukeDB loads its own image back, WAL marker included.
    try db.exec("DELETE FROM kv");
    try data.nuke.deserialize(image.bytes());
    {
        const rows = try db.query("SELECT v FROM kv WHERE k = 'a'");
        defer rows.deinit();
        try testing.expectEqualStrings("1", rows.value().at(0).?.get("v").?.string().?);
    }
    {
        const copy = try data.Db.openMemory(image.bytes(), true);
        defer copy.close();
        const rows = try copy.query("SELECT v FROM kv");
        defer rows.deinit();
        try testing.expectEqual(@as(usize, 1), rows.value().len());
    }

    const plain = try data.Db.open(":memory:");
    defer plain.close();
    try plain.exec("CREATE TABLE kv (k TEXT, v TEXT); INSERT INTO kv VALUES ('a', '1');");
    const plain_image = try plain.serialize();
    defer plain_image.deinit();
    try db.exec("DELETE FROM kv");
    try data.nuke.deserialize(plain_image.bytes());
    {
        const rows = try db.query("SELECT v FROM kv WHERE k = 'a'");
        defer rows.deinit();
        try testing.expectEqualStrings("1", rows.value().at(0).?.get("v").?.string().?);
    }
    try testing.expectError(error.Config, data.nuke.deserialize(""));
    try data.nuke.forceDiskMode();
    data.nuke.close();
    try testing.expect(data.nuke.sqlite() == null);
    // Closing twice is harmless.
    data.nuke.close();
}

test "the ORM over a SQL socket" {
    data.Orm.immediateCommit(true);
    defer data.Orm.immediateCommit(false);
    const orm = try data.Orm.openSqlite(":memory:");
    defer orm.close();
    orm.useDialect(.sqlite);
    try orm.exec("CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT, age INTEGER, score REAL, raw BLOB)");
    try testing.expectError(error.Rejected, orm.exec("NOT SQL"));

    const alice = try Json.parse("{\"name\":\"Alice\",\"age\":30,\"score\":1.5}");
    defer alice.deinit();
    try orm.insert("users", alice.value());
    const bob = try Json.parse("{\"name\":\"Bob\",\"age\":41,\"score\":2.5}");
    defer bob.deinit();
    try testing.expectEqual(@as(c_int, 2), try orm.insertReturning(c_int, "users", bob.value(), "id"));
    try testing.expectEqual(@as(c_long, 3), try orm.insertReturning(c_long, "users", bob.value(), "id"));
    try testing.expectEqual(@as(c_longlong, 4), try orm.insertReturning(c_longlong, "users", bob.value(), "id"));
    try testing.expectEqual(@as(i64, 5), try orm.insertReturningI64("users", bob.value(), "id"));
    {
        const name = try orm.insertReturningJson("users", bob.value(), "id");
        defer name.deinit();
        // On SQLite the value is the new row id, whatever the column.
        try testing.expectEqual(@as(?i64, 6), name.value().int(i64));
    }

    const older = try Json.parse("{\"age\":31}");
    defer older.deinit();
    try orm.update("users", older.value(), "name = 'Alice'");
    try testing.expectEqual(@as(c_int, 31), try orm.selectOne(c_int, "users", "age", "name = 'Alice'"));
    try testing.expectEqual(@as(c_long, 31), try orm.selectOne(c_long, "users", "age", "id = 1"));
    try testing.expectEqual(@as(c_longlong, 41), try orm.selectOne(c_longlong, "users", "age", "id = 2"));
    try testing.expectEqual(@as(f64, 1.5), try orm.selectOne(f64, "users", "score", "id = 1"));
    try testing.expectEqual(@as(i64, 31), try orm.selectOneI64("users", "age", "id = 1"));
    {
        const name = try orm.selectOneString("users", "name", "id = 1");
        defer name.deinit();
        try testing.expectEqualStrings("Alice", name.bytes());
    }
    {
        const value = try orm.selectOneJson("users", "name", "id = 2");
        defer value.deinit();
        const text = try value.print(false);
        defer text.deinit();
        try testing.expect(util.has(text.bytes(), "Bob"));
    }
    try testing.expectError(error.Rejected, orm.selectOne(c_int, "users", "age", "id = 999"));
    // A WHERE clause with OR is refused by the ORM.
    try testing.expectError(error.Rejected, orm.select("users", "id", "id = 1 OR 1 = 1"));
    try testing.expectError(error.InteriorNul, orm.select("users", "id\x00", null));
    {
        const rows = try orm.select("users", "id,name", "age = 41");
        defer rows.deinit();
        try testing.expectEqual(@as(usize, 5), rows.value().len());
    }
    {
        const rows = try orm.query("SELECT COUNT(*) AS n FROM users");
        defer rows.deinit();
        try testing.expectEqual(@as(?i64, 6), rows.value().at(0).?.get("n").?.int(i64));
    }
    try orm.exec("UPDATE users SET raw = x'0001ff' WHERE id = 1");
    {
        const result = try orm.queryTyped("SELECT id, name, score, raw, NULL AS gap FROM users WHERE id = 1");
        defer result.deinit();
        try testing.expectEqual(@as(usize, 1), result.rowCount());
        try testing.expectEqual(@as(usize, 5), result.columnCount());
        try testing.expectEqualStrings("name", result.columnName(1).?);
        try testing.expect(result.columnName(9) == null);
        try testing.expectEqual(@as(?usize, 2), result.columnIndex("score"));
        try testing.expect(result.columnIndex("missing") == null);
        try testing.expectEqual(@as(i64, 1), result.cell(0, 0).?.integer);
        try testing.expectEqualStrings("Alice", result.cell(0, 1).?.text);
        try testing.expectEqual(@as(f64, 1.5), result.cell(0, 2).?.real);
        try testing.expectEqualStrings("\x00\x01\xff", result.cell(0, 3).?.blob);
        try testing.expect(result.cell(0, 4).? == .null);
        try testing.expect(result.cell(1, 0) == null);
    }
    try testing.expectError(error.Rejected, orm.queryTyped("SELECT * FROM missing"));
    try orm.delete("users", "age = 41");
    {
        const rows = try orm.select("users", "id", null);
        defer rows.deinit();
        try testing.expectEqual(@as(usize, 1), rows.value().len());
    }
    // The worker opens the file: a bad path shows on the first statement.
    const bad = try data.Orm.openSqlite("/nonexistent-dir/zig/x.db");
    defer bad.close();
    try testing.expectError(error.Rejected, bad.exec("SELECT 1"));
}

test "ORM transactions without immediate commit" {
    const orm = try data.Orm.openSqlite(":memory:");
    defer orm.close();
    try orm.exec("CREATE TABLE t (v INTEGER)");
    // No transaction is open yet.
    try testing.expectError(error.Rejected, orm.commit());
    try testing.expectError(error.Rejected, orm.rollback());
    const row = try Json.parse("{\"v\":1}");
    defer row.deinit();
    try orm.exec("BEGIN");
    try orm.insert("t", row.value());
    try orm.rollback();
    {
        const rows = try orm.select("t", "v", null);
        defer rows.deinit();
        try testing.expectEqual(@as(usize, 0), rows.value().len());
    }
    try orm.exec("BEGIN");
    try orm.insert("t", row.value());
    try orm.commit();
    const rows = try orm.select("t", "v", null);
    defer rows.deinit();
    try testing.expectEqual(@as(usize, 1), rows.value().len());
}

const Counter = struct {
    ran: std.atomic.Value(u32) = .init(0),
    dropped: std.atomic.Value(u32) = .init(0),

    fn run(self: *Counter) void {
        _ = self.ran.fetchAdd(1, .monotonic);
    }

    fn drop(self: *Counter) void {
        _ = self.dropped.fetchAdd(1, .monotonic);
    }

    fn waitRan(self: *Counter, n: u32) !void {
        var tries: u32 = 0;
        while (self.ran.load(.monotonic) < n and tries < 500) : (tries += 1) _ = usleep(10 * 1000);
        try testing.expectEqual(n, self.ran.load(.monotonic));
    }
};

test "a short job ID buffer is refused before the queue is used" {
    // No queue is behind this handle, so reaching C would crash.
    const queue: data.JobQueue = .{ .raw = @ptrFromInt(0x1000) };
    var short: [data.JobQueue.min_id_len - 1]u8 = undefined;
    try testing.expectError(error.BufferTooSmall, queue.enqueueDelayed(null, "job", 0, short[0..0]));
    try testing.expectError(error.BufferTooSmall, queue.enqueueDelayed(null, "job", 0, short[0..2]));
    try testing.expectError(error.BufferTooSmall, queue.enqueueDelayed(null, "job", 0, &short));
}

test "the scheduler runs, delays and cancels jobs" {
    var counter: Counter = .{};
    {
        const scheduler = try data.Scheduler.init(2, 16);
        defer scheduler.deinit();
        try scheduler.submit(&counter, Counter.run);
        try scheduler.submit(&counter, Counter.run);
        try counter.waitRan(2);
        try scheduler.schedule(&counter, Counter.run, 30);
        try counter.waitRan(3);

        // Jobs far in the future are cancelled, each context dropped once.
        try scheduler.schedule(&counter, Counter.run, 60_000);
        try scheduler.schedule(&counter, Counter.run, 60_000);
        try testing.expectEqual(@as(usize, 2), scheduler.pendingCount());
        try testing.expectEqual(@as(usize, 2), scheduler.cancelPending(*Counter, Counter.drop));
        try testing.expectEqual(@as(u32, 2), counter.dropped.load(.monotonic));
        try testing.expectEqual(@as(usize, 0), scheduler.cancelPending(*Counter, Counter.drop));
        try scheduler.schedule(&counter, Counter.run, 60_000);
        try testing.expectEqual(@as(usize, 1), scheduler.cancelPending(*Counter, null));
        try testing.expectEqual(@as(usize, 0), scheduler.pendingCount());
    }
    try testing.expectEqual(@as(u32, 3), counter.ran.load(.monotonic));
    try testing.expectEqual(@as(u32, 2), counter.dropped.load(.monotonic));
}

test "an app hands out its database, pool and scheduler" {
    var buf: [128]u8 = undefined;
    const path = try scratchPath(&buf, "app");
    defer removeDb(path);
    var counter: Counter = .{};
    {
        var app = try cwist.App.init();
        defer app.deinit();
        try testing.expect(app.db() == null);
        try testing.expect(app.dbPool() == null);
        try testing.expect(app.redisPool() == null);
        try testing.expect(app.scheduler() == null);

        try app.useDb(path);
        const db = app.db() orelse return error.NoDb;
        try db.exec("CREATE TABLE t (v INTEGER); INSERT INTO t VALUES (3);");
        try app.useDbPool(path, 2);
        const pool = app.dbPool() orelse return error.NoPool;
        const rows = try pool.query("SELECT v FROM t");
        defer rows.deinit();
        try testing.expectEqualStrings("3", rows.value().at(0).?.get("v").?.string().?);

        try app.useScheduler(1, 8);
        const scheduler = app.scheduler() orelse return error.NoScheduler;
        try scheduler.submit(&counter, Counter.run);
        try counter.waitRan(1);
    }
}

test "database encryption: seal, open, wrong key, damage" {
    const key: data.crypt.Key = @splat(0x42);
    const other: data.crypt.Key = @splat(0x43);
    const db = try data.Db.open(":memory:");
    defer db.close();
    try db.exec("CREATE TABLE secret (v TEXT); INSERT INTO secret VALUES ('classified');");
    const image = try db.serialize();
    defer image.deinit();

    const sealed = try data.crypt.seal(&key, image.bytes());
    defer sealed.deinit();
    try testing.expect(sealed.len > image.len);
    try testing.expect(std.mem.startsWith(u8, sealed.bytes(), "CWDB"));
    try testing.expect(std.mem.indexOf(u8, sealed.bytes(), "classified") == null);

    const opened = try data.crypt.open(&key, sealed.bytes());
    defer opened.deinit();
    try testing.expectEqualSlices(u8, image.bytes(), opened.bytes());
    const restored = try data.Db.openMemory(opened.bytes(), true);
    defer restored.close();
    const rows = try restored.query("SELECT v FROM secret");
    defer rows.deinit();
    try testing.expectEqualStrings("classified", rows.value().at(0).?.get("v").?.string().?);

    try testing.expectError(error.Rejected, data.crypt.open(&other, sealed.bytes()));
    const damaged = try testing.allocator.dupe(u8, sealed.bytes());
    defer testing.allocator.free(damaged);
    damaged[damaged.len - 40] ^= 0x01;
    try testing.expectError(error.Rejected, data.crypt.open(&key, damaged));
    try testing.expectError(error.Rejected, data.crypt.open(&key, "short"));
    // A current blob is not a version 1 blob.
    try testing.expectError(error.Rejected, data.crypt.openLegacy(&key, sealed.bytes()));
}
