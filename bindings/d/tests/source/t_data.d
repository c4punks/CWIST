/**
 * Work package 5: NukeDB and snapshot transfer over loopback, and the
 * clients of external services. Redis, NATS, PostgreSQL and MySQL tests run
 * only when their environment variable names a server:
 *
 *   CWIST_REDIS_HOST (and CWIST_REDIS_PORT)   as in tests/test_redis.c
 *   CWIST_NATS_URL                            as in tests/test_durable_queue.c
 *   CWIST_PG_CONNINFO, CWIST_MYSQL_CONNINFO   connection strings (the C tests
 *                                             have no live-server case)
 */
module t_data;

import app;
import cwist;

import core.atomic : atomicLoad, atomicOp, atomicStore;
import core.thread : Thread;
import core.time : dur;
import std.conv : to;
import std.file : exists, mkdirRecurse, rmdirRecurse, tempDir;
import std.format : format;
import std.json : JSONValue;
import std.path : buildPath;
import std.process : environment;
import std.stdio : writeln;

string scratch(string name)
{
    auto dir = buildPath(tempDir, "cwist-d-tests", name);
    if (dir.exists)
        rmdirRecurse(dir);
    mkdirRecurse(dir);
    return dir;
}

void testNukeAndSync()
{
    auto dir = scratch("nuke");
    auto path = buildPath(dir, "store.db");
    auto migrations = [Migration(1, "notes", "CREATE TABLE notes(id INTEGER PRIMARY KEY, body TEXT)", "DROP TABLE notes")];

    assert(nukeHandle() is null);
    nukeInit(path, 0);
    assert(nukeHandle() !is null);
    migrateUp(nukeHandle(), migrations);
    assert(migrateVersion(nukeHandle()) == 1);
    nukeSync(); // the serialized image is the mirror: refresh it after writing through the handle
    {
        auto view = Db.openMemory(nukeSerialize());
        assert(view.query("SELECT count(*) AS n FROM notes")[0]["n"].str == "0");
    }
    // Replace the store with an image built elsewhere; it persists like a write.
    {
        auto other = Db.open(":memory:");
        other.exec("CREATE TABLE notes(id INTEGER PRIMARY KEY, body TEXT)");
        other.exec("INSERT INTO notes(body) VALUES ('from image')");
        nukeDeserialize(other.serialize());
    }
    nukeSync();
    nukeForceDiskMode();
    auto image = nukeSerialize();
    {
        auto view = Db.openMemory(image, true);
        assert(view.query("SELECT body FROM notes")[0]["body"].str == "from image");
    }
    nukeClose();
    nukeClose();
    assert(nukeHandle() is null);
    {
        auto disk = Db.open(path);
        assert(disk.query("SELECT body FROM notes")[0]["body"].str == "from image");
    }

    // The same store as the application database.
    {
        auto a = App.create();
        a.useNukeDb(path, 0);
        auto adb = a.db;
        assert(!adb.isNull);
        adb.exec("INSERT INTO notes(body) VALUES ('via app')");
        assert(adb.query("SELECT count(*) AS n FROM notes")[0]["n"].str == "2");
    }
    nukeClose();

    // Snapshot transfer: one sealed image to the first client that knows the key.
    DbKey key;
    foreach (i, ref b; key.kek)
        b = cast(ubyte)(i * 7);
    DbKey wrong;
    auto source = Db.openMemory(image);
    const port = freePort();
    Throwable serveError;
    auto server = new Thread({
        try
            dbSyncServe(source.handle, key, port);
        catch (Throwable t)
            serveError = t;
    });
    server.start();
    ubyte[] pulled;
    bool rejected;
    foreach (attempt; 0 .. 200)
    {
        try
        {
            if (!rejected)
            {
                // A client without the key is turned away and does not use up the snapshot.
                try
                    dbSyncPull("127.0.0.1", port, wrong);
                catch (CwistException e)
                {
                    if (e.msg != "db sync: network error")
                        rejected = true;
                    else
                        throw e;
                }
            }
            pulled = dbSyncPull("127.0.0.1", port, key);
            break;
        }
        catch (CwistException)
            Thread.sleep(dur!"msecs"(25));
    }
    server.join();
    assert(serveError is null, serveError is null ? "" : serveError.msg);
    assert(rejected && pulled.length > 0);
    auto copy = Db.openMemory(pulled, true);
    assert(copy.query("SELECT body FROM notes")[0]["body"].str == "from image");
    bool refused;
    try
        dbSyncPull("127.0.0.1", port, key); // the server is gone
    catch (CwistException)
        refused = true;
    assert(refused);
    writeln("ok: NukeDB (init, sync, image round trip, app database) and sealed snapshot transfer");
}

void testRedis()
{
    auto host = environment.get("CWIST_REDIS_HOST");
    if (host is null)
    {
        writeln("skip: Redis tests (CWIST_REDIS_HOST is not set)");
        return;
    }
    const port = environment.get("CWIST_REDIS_PORT", "6379").to!ushort;
    enum k = "cwist:d:test:";

    auto r = Redis.connect(host, port);
    r.timeout(5000).select(0);
    assert(r.command("PING") == "PONG");
    r.set(k ~ "a", "one");
    assert(r.get(k ~ "a") == "one");
    r.setex(k ~ "b", "two", 30);
    r.expire(k ~ "a", 30);
    r.del(k ~ "b");
    assert(r.get(k ~ "b") is null);
    // Binary-safe arguments and values.
    r.command("SET", k ~ "bin", "x\0y");
    assert(r.command("GET", k ~ "bin") == cast(const(ubyte)[]) "x\0y");
    r.command("DEL", k ~ "list");
    r.command("RPUSH", k ~ "list", "1", "2");
    auto range = r.reply("LRANGE", k ~ "list", "0", "-1");
    assert(range.type == '*' && range.elements.length == 2 && range.elements[1].text == "2");
    assert(r.reply("GET", k ~ "missing").isNull);
    bool failed;
    try
        r.reply("NOSUCHCOMMAND");
    catch (CwistException)
        failed = true;
    assert(failed);

    // Pub/sub on a dedicated connection, stopped by closing it from here.
    shared int got;
    auto sub = Redis.connect(host, port);
    auto subPtr = sub.ptr;
    auto listener = new Thread({
        sub.subscribe([k ~ "chan"], (const(char)[] channel, const(char)[] message) {
            if (message == "hello")
                atomicOp!"+="(got, 1);
            else
                throw new Exception("handler failed");
        });
    });
    listener.start();
    foreach (attempt; 0 .. 200)
    {
        r.publish(k ~ "chan", "boom"); // a failing handler drops only that message
        r.publish(k ~ "chan", "hello");
        if (atomicLoad(got) > 0)
            break;
        Thread.sleep(dur!"msecs"(25));
    }
    assert(atomicLoad(got) > 0);
    cwist_redis_close(subPtr);
    listener.join();
    sub.forget();

    // Pool.
    auto pool = RedisPool.create(host, port, 4);
    pool.set(k ~ "p", "v");
    assert(pool.get(k ~ "p") == "v");
    pool.setex(k ~ "q", "w", 30);
    pool.publish(k ~ "chan", "nobody");
    assert(pool.command("GET", k ~ "q") == cast(const(ubyte)[]) "w");
    assert(pool.reply(2000, "INCR", k ~ "n").type == ':');
    pool.del(k ~ "p");
    assert(pool.get(k ~ "p") is null);

    // Shared rate limit, and the app-owned pool.
    r.command("DEL", k ~ "rl:127.0.0.1");
    auto srv = Server.start((ref App app) {
        app.useRedis(host, port, 2);
        assert(!app.redisPool.isNull);
        app.use(redisRateLimitMiddleware(pool, RedisRateLimit(20, k ~ "rl:", 500, true)));
        app.get("/kv", (Request req, Response res) {
            auto p = app.redisPool;
            p.set(k ~ "app", "from handler");
            res.body = p.get(k ~ "app");
        });
    });
    assert(get(srv.port, "/kv").body == "from handler");
    int limited;
    foreach (i; 0 .. 40)
        if (get(srv.port, "/ping").status == 429)
            limited++;
    srv.stop();
    assert(limited > 0, "the Redis rate limiter must trip");

    // Durable queue on a Redis stream.
    const qname = format("dtest%d", port + cast(int)(MonoTimeNow() & 0xffff));
    auto q = JobQueue.overRedis(r, JobQueueOptions(qname, "worker-d", 30_000, 2, 0));
    q.enqueue("payload\0bytes", "resize");
    Job job;
    assert(q.claim(2000, job));
    assert(job.payload == cast(const(ubyte)[]) "payload\0bytes" && job.type == "resize" && job.attempts == 1 && job.id.length);
    q.nack(job);
    assert(job.isNull);
    Job again;
    assert(q.claim(2000, again) && again.attempts == 2);
    q.ack(again);
    Job none;
    assert(!q.claim(0, none));
    assert(q.deadCount == 0);
    q.close();
    writeln("ok: Redis (commands, binary arguments, reply trees, pub/sub, pool, rate limit, durable queue)");
}

long MonoTimeNow()
{
    import core.time : MonoTime;

    return MonoTime.currTime.ticks;
}

void testNats()
{
    auto url = environment.get("CWIST_NATS_URL");
    if (url is null)
    {
        writeln("skip: NATS tests (CWIST_NATS_URL is not set)");
        return;
    }
    shared int got;
    auto sub = Nats.connect(url);
    auto pub = Nats.connect(url);
    assert(sub.native !is null);
    sub.subscribe("cwist.d.test", (const(char)[] subject, const(ubyte)[] data) {
        if (subject == "cwist.d.test" && data == cast(const(ubyte)[]) "hello")
            atomicOp!"+="(got, 1);
    });
    bool second;
    try
        sub.subscribe("cwist.d.other", (const(char)[] s, const(ubyte)[] d) {});
    catch (CwistException)
        second = true;
    assert(second, "one subscription per handle");
    foreach (attempt; 0 .. 200)
    {
        pub.publish("cwist.d.test", "hello");
        sub.dispatch();
        if (atomicLoad(got) > 0)
            break;
        Thread.sleep(dur!"msecs"(25));
    }
    assert(atomicLoad(got) > 0);

    // Durable queue on JetStream (the server must have it enabled).
    try
    {
        auto q = JobQueue.overNats(pub, JobQueueOptions(format("dtest%d", MonoTimeNow() & 0xffff), null, 30_000, 2, 0));
        q.enqueue("job", "tag");
        Job job;
        assert(q.claim(2000, job) && job.payload == cast(const(ubyte)[]) "job" && job.type == "tag");
        q.ack(job);
        q.close();
        writeln("ok: NATS (publish, subscribe, dispatch, JetStream job queue)");
    }
    catch (CwistException e)
        writeln("ok: NATS (publish, subscribe, dispatch); JetStream queue not available: ", e.msg);
    sub.close();
    pub.close();
}

void sqlRoundTrip(C)(ref C c, string placeholder)
{
    c.exec("DROP TABLE IF EXISTS cwist_d_test");
    c.exec("CREATE TABLE cwist_d_test(id INT PRIMARY KEY, name VARCHAR(64))");
    c.begin();
    c.query("INSERT INTO cwist_d_test(id, name) VALUES (" ~ (placeholder == "?" ? "?" : format(placeholder, 1)) ~ ", " ~ (placeholder == "?" ? "?" : format(placeholder, 2)) ~ ")",
            ["1", "Robert'); DROP TABLE cwist_d_test;--"]);
    c.commit();
    c.begin();
    c.exec("INSERT INTO cwist_d_test(id, name) VALUES (2, 'gone')");
    c.rollback();
    auto rows = c.query("SELECT id, name FROM cwist_d_test ORDER BY id");
    assert(rows.array.length == 1 && rows[0]["name"].str == "Robert'); DROP TABLE cwist_d_test;--");
    bool failed;
    try
        c.exec("NOT SQL");
    catch (CwistException)
        failed = true;
    assert(failed && c.lastError.length > 0 && c.connected);
    c.exec("DROP TABLE cwist_d_test");
    c.close();
    c.close();
    assert(!c.connected);
}

/// On a pool query and on a leased connection, `null` reaches the server as SQL NULL and "" as empty text.
void sqlNullParams(P)(ref P pool, string sql)
{
    auto lease = pool.acquire();
    foreach (rows; [pool.query(sql, [null, ""]), lease.query(sql, [null, ""])])
    {
        assert(rows[0]["a"].isNull, "null must stay SQL NULL: " ~ rows.toString);
        assert(rows[0]["b"].str == "", "empty text must stay empty text: " ~ rows.toString);
    }
}

void testSqlServers()
{
    auto pg = environment.get("CWIST_PG_CONNINFO");
    if (pg is null)
        writeln("skip: PostgreSQL tests (CWIST_PG_CONNINFO is not set)");
    else
    {
        {
            auto pool = PostgresPool.create(pg, 2);
            sqlNullParams(pool, "SELECT $1::text AS a, $2::text AS b");
        }
        auto c = Postgres.connect(pg);
        sqlRoundTrip(c, "$%d");
        auto pool = PostgresPool.create(pg, 1);
        sqlLeaseClose!cwist_pg_pool_release(pool);
        writeln("ok: PostgreSQL (exec, parameters, transactions, errors)");
    }
    auto my = environment.get("CWIST_MYSQL_CONNINFO");
    if (my is null)
        writeln("skip: MySQL tests (CWIST_MYSQL_CONNINFO is not set)");
    else
    {
        {
            auto pool = MySqlPool.create(my, 2);
            sqlNullParams(pool, "SELECT ? AS a, ? AS b");
        }
        auto c = MySql.connect(my);
        sqlRoundTrip(c, "?");
        auto pool = MySqlPool.create(my, 1);
        sqlLeaseClose!cwist_mysql_pool_release(pool);
        writeln("ok: MySQL (exec, parameters, transactions, errors)");
    }
}

/**
 * Closing a lease, or the connection view inside it, must not lose the slot
 * of a one-slot pool. `giveBack` is the C release function: on failure it
 * frees the slot, so the test reports the bug instead of blocking.
 */
void sqlLeaseClose(alias giveBack, P)(ref P pool)
{
    foreach (closeView; [false, true])
    {
        auto lease = pool.acquire();
        auto slot = lease.ptr;
        if (closeView)
            lease.tupleof[0].close();
        else
            lease.close();
        bool closed;
        try
            lease.exec("SELECT 1");
        catch (CwistException)
            closed = true;
        assert(closed, "a closed lease must not run SQL");
        lease.release();
        lease.release();

        shared bool acquired;
        auto next = new Thread({
            auto again = pool.acquire();
            atomicStore(acquired, true);
            again.exec("SELECT 1");
        });
        next.start();
        foreach (i; 0 .. 200)
        {
            if (atomicLoad(acquired))
                break;
            Thread.sleep(dur!"msecs"(25));
        }
        const returned = atomicLoad(acquired);
        if (!returned)
            giveBack(pool.ptr, slot);
        next.join();
        assert(returned, "release after close must return the slot to the pool");
    }
}
