//! Socket tests for the data wrappers (work package 5): database sync
//! over loopback, and Redis, PostgreSQL, MySQL and NATS.
//!
//! The tests that need a server run only when their environment variable
//! is set and are skipped otherwise:
//!   CWIST_REDIS_HOST / CWIST_REDIS_PORT   Redis or Valkey (as the C tests)
//!   CWIST_NATS_URL                        NATS; JetStream for the queue
//!   CWIST_PG_CONNINFO                     PostgreSQL connection string
//!   CWIST_MYSQL_CONNINFO                  MySQL or MariaDB connection string

const std = @import("std");
const cwist = @import("cwist");
const t = @import("socket_test.zig");

const testing = std.testing;
const data = cwist.data;

fn env(name: [*:0]const u8) ?[:0]const u8 {
    const value = std.c.getenv(name) orelse return null;
    return std.mem.span(value);
}

const SyncServer = struct {
    db: *cwist.c.sqlite3,
    key: *const data.crypt.Key,
    port: u16,
    result: cwist.Error!void = {},

    fn run(self: *SyncServer) void {
        self.result = data.sync.serve(self.db, self.key, self.port);
    }
};

test "database sync sends a sealed image over loopback" {
    const key: data.crypt.Key = @splat(0x5a);
    const db = try data.Db.open(":memory:");
    defer db.close();
    try db.exec("CREATE TABLE t (v TEXT); INSERT INTO t VALUES ('synced');");

    var server: SyncServer = .{ .db = db.sqlite().?, .key = &key, .port = try t.pickPort() };
    const thread = try std.Thread.spawn(.{}, SyncServer.run, .{&server});
    var image: ?data.MallocBytes = null;
    var tries: u32 = 0;
    while (image == null and tries < 200) : (tries += 1) {
        image = data.sync.pull("127.0.0.1", server.port, &key) catch blk: {
            t.sleepMs(25);
            break :blk null;
        };
    }
    thread.join();
    try server.result;
    const got = image orelse return error.NoImage;
    defer got.deinit();
    const copy = try data.Db.openMemory(got.bytes(), true);
    defer copy.close();
    const rows = try copy.query("SELECT v FROM t");
    defer rows.deinit();
    try testing.expectEqualStrings("synced", rows.value().at(0).?.get("v").?.string().?);

    // Nothing listens any more.
    try testing.expectError(error.Rejected, data.sync.pull("127.0.0.1", server.port, &key));
    try testing.expectError(error.InteriorNul, data.sync.pull("127.0\x00.0.1", server.port, &key));
}

test "connecting to a closed port fails cleanly" {
    const port = try t.pickPort();
    var buf: [160]u8 = undefined;
    try testing.expectError(error.Rejected, data.Redis.connect("127.0.0.1", port));
    try testing.expectError(error.Rejected, data.RedisPool.init("127.0.0.1", port, 2));
    try testing.expectError(error.Rejected, data.Nats.connect(try std.mem.printSentinel(&buf, "nats://127.0.0.1:{d}", .{port}, 0)));
    try testing.expectError(error.Rejected, data.Pg.connect(try std.mem.printSentinel(&buf, "host=127.0.0.1 port={d} dbname=x user=x connect_timeout=2", .{port}, 0)));
    try testing.expectError(error.Rejected, data.MySql.connect(try std.mem.printSentinel(&buf, "host=127.0.0.1 port={d} dbname=x user=x password=x", .{port}, 0)));
    try testing.expectError(error.InteriorNul, data.Redis.connect("127\x00", port));
}

const RedisTarget = struct { host: [:0]const u8, port: u16 };

fn redisTarget() ?RedisTarget {
    const host = env("CWIST_REDIS_HOST");
    const port = env("CWIST_REDIS_PORT");
    if (host == null and port == null) return null;
    return .{
        .host = host orelse "127.0.0.1",
        .port = if (port) |p| std.fmt.parseInt(u16, p, 10) catch return null else 6379,
    };
}

fn keyName(buf: []u8, comptime name: []const u8) ![:0]const u8 {
    return std.mem.printSentinel(buf, "cwist-zig:{d}:" ++ name, .{std.c.getpid()}, 0);
}

test "Redis: commands on one connection" {
    const target = redisTarget() orelse return error.SkipZigTest;
    const redis = try data.Redis.connect(target.host, target.port);
    defer redis.close();
    try redis.setTimeoutMs(5000);
    try redis.select(0);
    // The server refuses these credentials: AUTH fails, and the
    // connection stays usable.
    try testing.expectError(error.Rejected, redis.commandReply(&.{ "AUTH", "cwist-zig-nobody", "wrong" }));
    try testing.expectError(error.Rejected, redis.auth("cwist-zig-nobody", "wrong"));
    try testing.expectError(error.Rejected, redis.auth(null, "wrong"));
    try testing.expectError(error.Rejected, redis.select(99999));
    var kbuf: [64]u8 = undefined;
    const key = try keyName(&kbuf, "plain");
    try redis.set(key, "value");
    {
        const got = (try redis.get(key)) orelse return error.Missing;
        defer got.deinit();
        try testing.expectEqualStrings("value", got.bytes());
    }
    try redis.expire(key, 60);
    try redis.setex(key, "short", 60);
    {
        const got = (try redis.get(key)) orelse return error.Missing;
        defer got.deinit();
        try testing.expectEqualStrings("short", got.bytes());
    }
    try redis.del(key);
    try testing.expect((try redis.get(key)) == null);
    try testing.expectError(error.InteriorNul, redis.set("a\x00b", "v"));
    {
        // Plain text; CWIST adds the line end.
        const pong = (try redis.command("PING")) orelse return error.Missing;
        defer pong.deinit();
        try testing.expectEqualStrings("PONG", pong.bytes());
    }

    // Binary-safe arguments and replies.
    const blob = "a\x00b\r\nc";
    {
        const stored = try redis.commandArgs(&.{ "SET", key, blob });
        if (stored) |o| o.deinit();
        const got = (try redis.commandArgs(&.{ "GET", key })) orelse return error.Missing;
        defer got.deinit();
        try testing.expectEqualSlices(u8, blob, got.ptr[0..got.len]);
    }
    try testing.expectError(error.Config, redis.commandArgs(&.{}));
    // The flattened reply of an error or an array is null.
    try testing.expect((try redis.commandArgs(&.{"NOSUCHCOMMAND"})) == null);
    try testing.expect((try redis.command("*1\r\n$13\r\nNOSUCHCOMMAND\r\n")) == null);
    try testing.expect((try redis.command("NOSUCHCOMMAND")) == null);
    {
        // The typed helpers fail on a server error reply: the key holds
        // a list, so GET answers WRONGTYPE.
        var lbuf: [64]u8 = undefined;
        const list = try keyName(&lbuf, "list");
        const pushed = try redis.commandArgs(&.{ "RPUSH", list, "a" });
        if (pushed) |o| o.deinit();
        try testing.expectError(error.Rejected, redis.get(list));
        // SETEX fails on an expire time the server refuses.
        try testing.expectError(error.Rejected, redis.setex(list, "v", 0));
        // The connection is still in sync.
        try redis.del(list);
        try testing.expect((try redis.get(list)) == null);
    }
    {
        const reply = try redis.commandReply(&.{ "MGET", key, "cwist-zig:absent" });
        defer reply.deinit();
        try testing.expectEqual(data.RedisReply.Kind.array, reply.kind());
        try testing.expectEqual(@as(usize, 2), reply.len());
        try testing.expectEqualSlices(u8, blob, reply.at(0).?.str().?);
        try testing.expect(reply.at(1).?.str() == null);
        try testing.expect(reply.at(2) == null);
    }
    {
        const reply = try redis.commandReply(&.{ "STRLEN", key });
        defer reply.deinit();
        try testing.expectEqual(data.RedisReply.Kind.integer, reply.kind());
        try testing.expectEqual(@as(i64, blob.len), reply.integer());
    }
    try testing.expectError(error.Rejected, redis.commandReply(&.{"NOSUCHCOMMAND"}));
    try redis.del(key);
}

const Inbox = struct {
    conn: data.Redis,
    channel: [:0]const u8,
    seen: std.atomic.Value(u32) = .init(0),
    matched: std.atomic.Value(bool) = .init(false),

    fn onMessage(self: *Inbox, channel: [:0]const u8, message: [:0]const u8) void {
        if (std.mem.eql(u8, channel, self.channel) and std.mem.eql(u8, message, "hello")) self.matched.store(true, .release);
        _ = self.seen.fetchAdd(1, .release);
    }

    fn run(self: *Inbox) void {
        self.conn.subscribe(&.{self.channel}, self, onMessage) catch {};
    }
};

test "Redis: publish reaches a subscriber, close ends it" {
    const target = redisTarget() orelse return error.SkipZigTest;
    var cbuf: [64]u8 = undefined;
    var inbox: Inbox = .{ .conn = try data.Redis.connect(target.host, target.port), .channel = try keyName(&cbuf, "chan") };
    try testing.expectError(error.Config, inbox.conn.subscribe(&.{}, &inbox, Inbox.onMessage));
    const thread = try std.Thread.spawn(.{}, Inbox.run, .{&inbox});

    const publisher = try data.Redis.connect(target.host, target.port);
    defer publisher.close();
    var tries: u32 = 0;
    while (inbox.seen.load(.acquire) == 0 and tries < 200) : (tries += 1) {
        try publisher.publish(inbox.channel, "hello");
        t.sleepMs(25);
    }
    // Closing the subscriber's connection from here ends its loop.
    inbox.conn.close();
    thread.join();
    try testing.expect(inbox.matched.load(.acquire));
}

const SelfClosing = struct {
    conn: data.Redis,
    channel: [:0]const u8,
    seen: std.atomic.Value(u32) = .init(0),
    done: std.atomic.Value(bool) = .init(false),

    fn onMessage(self: *SelfClosing, _: [:0]const u8, _: [:0]const u8) void {
        // Closing from inside the callback ends the subscription.
        if (self.seen.fetchAdd(1, .release) == 0) self.conn.close();
    }

    fn run(self: *SelfClosing) void {
        self.conn.subscribe(&.{self.channel}, self, onMessage) catch {};
        self.done.store(true, .release);
    }
};

test "Redis: a subscriber may close its connection from the callback" {
    const target = redisTarget() orelse return error.SkipZigTest;
    var cbuf: [64]u8 = undefined;
    var sub: SelfClosing = .{ .conn = try data.Redis.connect(target.host, target.port), .channel = try keyName(&cbuf, "self") };
    const thread = try std.Thread.spawn(.{}, SelfClosing.run, .{&sub});
    const publisher = try data.Redis.connect(target.host, target.port);
    defer publisher.close();
    var tries: u32 = 0;
    while (!sub.done.load(.acquire) and tries < 200) : (tries += 1) {
        try publisher.publish(sub.channel, "stop");
        t.sleepMs(25);
    }
    thread.join();
    try testing.expect(sub.done.load(.acquire));
    try testing.expectEqual(@as(u32, 1), sub.seen.load(.acquire));
}

test "Redis: the pool" {
    const target = redisTarget() orelse return error.SkipZigTest;
    const pool = try data.RedisPool.init(target.host, target.port, 2);
    defer pool.deinit();
    var kbuf: [64]u8 = undefined;
    const key = try keyName(&kbuf, "pool");
    try pool.set(key, "pooled");
    {
        const got = (try pool.get(key)) orelse return error.Missing;
        defer got.deinit();
        try testing.expectEqualStrings("pooled", got.bytes());
    }
    try pool.setex(key, "brief", 60);
    try pool.publish("cwist-zig:nobody", "x");
    {
        const got = (try pool.commandArgs(&.{ "GET", key })) orelse return error.Missing;
        defer got.deinit();
        try testing.expectEqualStrings("brief", got.bytes());
    }
    {
        const reply = try pool.commandReplyTimeout(&.{ "EXISTS", key }, 2000);
        defer reply.deinit();
        try testing.expectEqual(@as(i64, 1), reply.integer());
    }
    // A zero budget is refused; a Redis error reply is an error.
    try testing.expectError(error.Rejected, pool.commandReplyTimeout(&.{ "EXISTS", key }, 0));
    try testing.expectError(error.Rejected, pool.commandReplyTimeout(&.{"NOSUCHCOMMAND"}, 2000));
    try pool.del(key);
    try testing.expect((try pool.get(key)) == null);
}

fn exerciseQueue(queue: data.JobQueue, comptime retries: bool) !void {
    try testing.expect((try queue.claim(0)) == null);
    try queue.enqueue("pay\x00load", "email");
    try queue.enqueue("second", null);

    const first = (try queue.claim(2000)) orelse return error.NoJob;
    try testing.expectEqualSlices(u8, "pay\x00load", first.payload());
    try testing.expectEqualStrings("email", first.kind().?);
    try testing.expect(first.id() != null);
    try testing.expectEqual(@as(u32, 1), first.attempts());
    try queue.ack(first);

    const second = (try queue.claim(2000)) orelse return error.NoJob;
    try testing.expectEqualStrings("second", second.payload());
    try testing.expect(second.kind() == null);
    try testing.expectEqual(@as(u64, 0), try queue.deadCount());
    if (retries) {
        // Two deliveries allowed: the nacked job comes back once, then
        // is dead-lettered.
        try queue.nack(second);
        const again = (try queue.claim(2000)) orelse return error.NoJob;
        try testing.expectEqual(@as(u32, 2), again.attempts());
        try queue.nack(again);
        try testing.expect((try queue.claim(200)) == null);
        try testing.expectEqual(@as(u64, 1), try queue.deadCount());
    } else {
        try queue.ack(second);
    }

    // A job released without ack or nack stays claimed until its
    // visibility timeout.
    try queue.enqueue("third", null);
    const third = (try queue.claim(2000)) orelse return error.NoJob;
    third.deinit();
}

test "the durable job queue on Redis" {
    const target = redisTarget() orelse return error.SkipZigTest;
    const redis = try data.Redis.connect(target.host, target.port);
    defer redis.close();
    var nbuf: [64]u8 = undefined;
    const name = try std.mem.printSentinel(&nbuf, "zigq{d}", .{std.c.getpid()}, 0);
    try testing.expectError(error.InteriorNul, data.JobQueue.initRedis(redis, .{ .name = "a\x00b" }));
    const queue = try data.JobQueue.initRedis(redis, .{ .name = name, .consumer = "zig", .visibility_timeout_ms = 60_000, .max_retries = 2 });
    defer queue.deinit();
    defer {
        var kbuf: [4][96]u8 = undefined;
        inline for (.{ "s", "a", "delay", "dead" }, 0..) |suffix, i| {
            if (std.mem.printSentinel(&kbuf[i], "cwist:jq:{s}:" ++ suffix, .{name}, 0)) |k| redis.del(k) catch {} else |_| {}
        }
    }
    try exerciseQueue(queue, true);
}

test "a short job ID buffer leaves the queue unchanged" {
    const target = redisTarget() orelse return error.SkipZigTest;
    const redis = try data.Redis.connect(target.host, target.port);
    defer redis.close();
    var nbuf: [64]u8 = undefined;
    const name = try std.mem.printSentinel(&nbuf, "zigid{d}", .{std.c.getpid()}, 0);
    const queue = try data.JobQueue.initRedis(redis, .{ .name = name, .consumer = "zig" });
    defer queue.deinit();
    var sbuf: [96]u8 = undefined;
    const stream = try std.mem.printSentinel(&sbuf, "cwist:jq:{s}:s", .{name}, 0);
    defer redis.del(stream) catch {};
    var dbuf: [96]u8 = undefined;
    const delayed = try std.mem.printSentinel(&dbuf, "cwist:jq:{s}:delay", .{name}, 0);
    defer redis.del(delayed) catch {};

    var short: [data.JobQueue.min_id_len - 1]u8 = undefined;
    for ([_]usize{ 0, 1, 2, short.len }) |len| {
        try testing.expectError(error.BufferTooSmall, queue.enqueueDelayed(null, "job", 120_000, short[0..len]));
    }
    try testing.expectEqual(@as(usize, 0), try sortedSetLen(redis, delayed));

    var a: [data.JobQueue.min_id_len]u8 = undefined;
    var b: [data.JobQueue.min_id_len]u8 = undefined;
    const first = (try queue.enqueueDelayed(null, "job", 120_000, &a)) orelse return error.NoId;
    const second = (try queue.enqueueDelayed(null, "job", 120_000, &b)) orelse return error.NoId;
    try testing.expect(first.len > 0);
    try testing.expect(!std.mem.eql(u8, first, second));
    try testing.expect((try queue.enqueueDelayed(null, "job", 120_000, null)) == null);
    try testing.expectEqual(@as(usize, 3), try sortedSetLen(redis, delayed));
}

/// Members of the sorted set at `key`, 0 when it does not exist.
fn sortedSetLen(redis: data.Redis, key: [:0]const u8) !usize {
    const reply = (try redis.commandArgs(&.{ "ZCARD", key })) orelse return error.Missing;
    defer reply.deinit();
    return std.fmt.parseInt(usize, reply.ptr[0..reply.len], 10);
}

fn hello(_: void, _: cwist.Request, res: cwist.Response) !void {
    try res.setBody("ok");
}

test "the Redis-backed rate limiter and the app's Redis pool" {
    const target = redisTarget() orelse return error.SkipZigTest;
    var pbuf: [64]u8 = undefined;
    const prefix = try keyName(&pbuf, "rl:");
    var app = try cwist.App.init();
    defer app.deinit();
    try app.useRedis(target.host, target.port, 2);
    const pool = app.redisPool() orelse return error.NoPool;
    try pool.set("cwist-zig:app", "1");
    try pool.del("cwist-zig:app");

    try testing.expectError(error.Middleware, app.useBuiltinMiddleware(cwist.middleware.rateLimitIpRedis(.{ .pool = pool, .requests_per_minute = 2, .key_prefix = "a\x00b" })));
    try app.useBuiltinMiddleware(cwist.middleware.rateLimitIpRedis(.{ .pool = pool, .requests_per_minute = 2, .key_prefix = prefix, .timeout_ms = 1000, .fail_closed = true }));
    try app.get("/", {}, hello);
    const srv = try t.Server.start(&app, false);
    defer srv.stop();
    var buf: [1024]u8 = undefined;
    try testing.expect(std.mem.startsWith(u8, try t.get(&buf, srv.port, "/", ""), "HTTP/1.1 200"));
    try testing.expect(std.mem.startsWith(u8, try t.get(&buf, srv.port, "/", ""), "HTTP/1.1 200"));
    try testing.expect(std.mem.startsWith(u8, try t.get(&buf, srv.port, "/", ""), "HTTP/1.1 429"));
}

const NatsInbox = struct {
    seen: std.atomic.Value(u32) = .init(0),
    matched: std.atomic.Value(bool) = .init(false),

    fn onMessage(self: *NatsInbox, subject: [:0]const u8, bytes: []const u8) void {
        if (std.mem.eql(u8, subject, "cwist.zig.test") and std.mem.eql(u8, bytes, "hello")) self.matched.store(true, .release);
        _ = self.seen.fetchAdd(1, .release);
    }
};

test "NATS: publish, subscribe, dispatch" {
    const url = env("CWIST_NATS_URL") orelse return error.SkipZigTest;
    var inbox: NatsInbox = .{};
    const nats = try data.Nats.connect(url);
    try testing.expect(nats.native() != null);
    try nats.subscribe("cwist.zig.test", &inbox, NatsInbox.onMessage);
    // One subscription per connection.
    try testing.expectError(error.Rejected, nats.subscribe("cwist.zig.other", &inbox, NatsInbox.onMessage));
    try testing.expectError(error.InteriorNul, nats.publishString("a\x00b", "x"));
    try nats.publishString("cwist.zig.test", "hello");
    nats.dispatch();
    var tries: u32 = 0;
    while (inbox.seen.load(.acquire) == 0 and tries < 200) : (tries += 1) t.sleepMs(25);
    // No callback runs after deinit returns.
    nats.deinit();
    try testing.expect(inbox.matched.load(.acquire));
}

test "the durable job queue on NATS JetStream" {
    const url = env("CWIST_NATS_URL") orelse return error.SkipZigTest;
    const nats = try data.Nats.connect(url);
    defer nats.deinit();
    var nbuf: [64]u8 = undefined;
    const name = try std.mem.printSentinel(&nbuf, "zigq{d}", .{std.c.getpid()}, 0);
    // Without JetStream the queue cannot be created: skip.
    const queue = data.JobQueue.initNats(nats, .{ .name = name, .visibility_timeout_ms = 60_000 }) catch return error.SkipZigTest;
    defer queue.deinit();
    try exerciseQueue(queue, false);
}

fn exerciseSql(conn: anytype) !void {
    try testing.expect(conn.isConnected());
    conn.exec("DROP TABLE IF EXISTS cwist_zig_t") catch {};
    try conn.exec("CREATE TABLE cwist_zig_t (id INT PRIMARY KEY, name VARCHAR(40), note VARCHAR(40))");
    defer conn.exec("DROP TABLE cwist_zig_t") catch {};
    try testing.expectError(error.Rejected, conn.exec("NOT SQL"));
    try testing.expect(conn.lastError().len > 0);
    try testing.expectError(error.InteriorNul, conn.exec("SELECT 1\x00"));

    try conn.begin();
    try conn.exec("INSERT INTO cwist_zig_t (id, name) VALUES (1, 'kept')");
    try conn.commit();
    try conn.begin();
    try conn.exec("INSERT INTO cwist_zig_t (id, name) VALUES (2, 'dropped')");
    try conn.rollback();

    const placeholders = @TypeOf(conn) == data.Pg;
    {
        const inserted = try conn.execParams(
            if (placeholders) "INSERT INTO cwist_zig_t (id, name, note) VALUES ($1, $2, $3)" else "INSERT INTO cwist_zig_t (id, name, note) VALUES (?, ?, ?)",
            &.{ "3", "it's; -- quoted", null },
        );
        if (inserted) |rows| rows.deinit();
    }
    {
        const rows = (try conn.execParams(
            if (placeholders) "SELECT id, name, note FROM cwist_zig_t WHERE id >= $1 ORDER BY id" else "SELECT id, name, note FROM cwist_zig_t WHERE id >= ? ORDER BY id",
            &.{"1"},
        )) orelse return error.NoRows;
        defer rows.deinit();
        try testing.expectEqual(@as(usize, 2), rows.value().len());
        try testing.expectEqualStrings("kept", rows.value().at(0).?.get("name").?.string().?);
        const last = rows.value().at(1).?;
        try testing.expectEqualStrings("it's; -- quoted", last.get("name").?.string().?);
        try testing.expect(last.get("note").?.isNull());
    }
    {
        const rows = (try conn.execParams("SELECT name FROM cwist_zig_t ORDER BY id", &.{})) orelse return error.NoRows;
        defer rows.deinit();
        try testing.expectEqual(@as(usize, 2), rows.value().len());
    }
    try testing.expectError(error.Rejected, conn.execParams("SELECT * FROM cwist_zig_missing", &.{}));
    const many: [65]?[:0]const u8 = @splat("x");
    try testing.expectError(error.BufferTooSmall, conn.execParams("SELECT 1", &many));
}

test "PostgreSQL" {
    const conninfo = env("CWIST_PG_CONNINFO") orelse return error.SkipZigTest;
    const pg = try data.Pg.connect(conninfo);
    defer pg.disconnect();
    try exerciseSql(pg);
}

test "MySQL" {
    const conninfo = env("CWIST_MYSQL_CONNINFO") orelse return error.SkipZigTest;
    const mysql = try data.MySql.connect(conninfo);
    defer mysql.disconnect();
    try exerciseSql(mysql);
}
