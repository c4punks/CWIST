//! Work package 5 (Data): the SQLite pool, the handles an App owns,
//! migrations, NukeDB, sealed images and sync, the ORM helpers, the Redis
//! client and pool, and the SQL server clients.
//!
//! The Redis wrappers run against a small RESP2 server implemented in
//! this file, on a loopback socket. Tests against real services are in
//! `data_services.rs` and are skipped unless their environment variable
//! is set.

use cwist::{
    middleware, App, Db, DbCrypt, DbPool, Error, Migration, MySql, Nats, Nuke, NukeError, Orm,
    OrmDialect, OrmValue, Postgres, RdbmsProvider, Redis, RedisPool, RedisReply, TestClient,
};
use std::collections::HashMap;
use std::io::{BufRead, BufReader, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::ops::ControlFlow;
use std::path::PathBuf;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{mpsc, Arc, Mutex, MutexGuard};
use std::thread;
use std::time::{Duration, Instant};

static SERIAL: Mutex<()> = Mutex::new(());

fn serial() -> MutexGuard<'static, ()> {
    SERIAL.lock().unwrap_or_else(|p| p.into_inner())
}

fn tmp(name: &str) -> PathBuf {
    let path = std::env::temp_dir().join(format!("cwist-rs-data-{name}-{}.db", std::process::id()));
    remove_db(&path);
    path
}

fn remove_db(path: &std::path::Path) {
    for suffix in ["", "-wal", "-shm", "-journal"] {
        let _ = std::fs::remove_file(format!("{}{suffix}", path.display()));
    }
}

fn free_port() -> u16 {
    TcpListener::bind("127.0.0.1:0")
        .unwrap()
        .local_addr()
        .unwrap()
        .port()
}

#[test]
fn pool_leases_and_returns_connections() {
    let path = tmp("pool");
    let pool = DbPool::new(path.to_str().unwrap(), 2).unwrap();
    pool.exec("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)")
        .unwrap();
    pool.exec("INSERT INTO t (name) VALUES ('a'), ('b')")
        .unwrap();
    assert!(pool.exec("NOT SQL").is_err());
    assert!(pool.query("SELECT * FROM missing").is_err());
    let rows = pool.query("SELECT name FROM t ORDER BY id").unwrap();
    assert_eq!(rows, r#"[{"name":"a"},{"name":"b"}]"#);
    assert!(matches!(pool.exec("a\0b"), Err(Error::InteriorNul(_))));

    assert_eq!(pool.in_use(), 0);
    {
        let first = pool.acquire().expect("first");
        let second = pool
            .acquire_timeout(Duration::from_secs(1))
            .expect("second");
        assert_eq!(pool.in_use(), 2);
        // The pool is exhausted: a bounded wait gives up.
        assert!(pool.acquire_timeout(Duration::from_millis(50)).is_none());
        // A lease is a Db.
        first.exec("INSERT INTO t (name) VALUES ('c')").unwrap();
        assert!(second
            .query("SELECT count(*) AS n FROM t")
            .unwrap()
            .contains('3'));
        drop(first);
        assert_eq!(pool.in_use(), 1);
        // The returned connection can be taken again.
        let again = pool.acquire_timeout(Duration::from_secs(1)).expect("again");
        assert_eq!(pool.in_use(), 2);
        drop(again);
    }
    assert_eq!(pool.in_use(), 0);

    // Shared across threads.
    let pool = Arc::new(pool);
    let workers: Vec<_> = (0..4)
        .map(|i| {
            let pool = Arc::clone(&pool);
            thread::spawn(move || {
                let db = pool.acquire().expect("lease");
                db.exec(&format!("INSERT INTO t (name) VALUES ('w{i}')"))
                    .unwrap();
            })
        })
        .collect();
    for w in workers {
        w.join().unwrap();
    }
    assert!(pool
        .query("SELECT count(*) AS n FROM t")
        .unwrap()
        .contains('7'));
    let pool = Arc::try_unwrap(pool).ok().expect("sole owner");
    assert!(pool.close_timeout(Duration::from_secs(1)).is_ok());

    assert!(DbPool::new("/nonexistent-dir/x/y.db", 1).is_err());
    assert!(matches!(DbPool::new("a\0b", 1), Err(Error::InteriorNul(_))));
    remove_db(&path);
}

#[test]
fn app_owns_database_pool_and_scheduler() {
    let _serial = serial();
    let path = tmp("app");
    let pool_path = tmp("app-pool");
    let mut app = App::new().unwrap();
    assert!(app.db().is_none());
    assert!(app.db_pool().is_none());
    assert!(app.redis_pool().is_none());
    assert!(app.scheduler().is_none());

    app.use_db(path.to_str().unwrap()).unwrap();
    app.use_db_pool(pool_path.to_str().unwrap(), 2).unwrap();
    app.use_scheduler(1, 16).unwrap();
    assert!(matches!(app.use_db("a\0b"), Err(Error::InteriorNul(_))));
    assert!(matches!(
        app.use_db_pool("a\0b", 1),
        Err(Error::InteriorNul(_))
    ));
    assert!(matches!(
        app.use_redis("a\0b", 1, 1),
        Err(Error::InteriorNul(_))
    ));

    {
        let db = app.db().expect("db");
        db.exec("CREATE TABLE notes (body TEXT)").unwrap();
        db.exec("INSERT INTO notes VALUES ('from app')").unwrap();
        let pool = app.db_pool().expect("pool");
        pool.exec("CREATE TABLE pooled (n INTEGER)").unwrap();
        pool.exec("INSERT INTO pooled VALUES (41)").unwrap();
        let (tx, rx) = mpsc::channel();
        assert!(app.scheduler().expect("scheduler").spawn(move || {
            let _ = tx.send(7);
        }));
        assert_eq!(rx.recv_timeout(Duration::from_secs(5)).unwrap(), 7);
    }

    let (tx, rx) = mpsc::channel::<u32>();
    let tx = Mutex::new(tx);
    app.get("/data", move |req, res| {
        let notes = req
            .db()
            .expect("request db")
            .query("SELECT body FROM notes")
            .unwrap();
        let pool = req.db_pool().expect("request pool");
        let lease = pool.acquire().expect("lease");
        lease.exec("UPDATE pooled SET n = n + 1").unwrap();
        let pooled = lease.query("SELECT n FROM pooled").unwrap();
        let tx = tx.lock().unwrap().clone();
        assert!(req.scheduler().expect("request scheduler").spawn(move || {
            let _ = tx.send(9);
        }));
        assert!(req.redis_pool().is_none());
        res.set_body(format!("{notes} {pooled}")).unwrap();
    })
    .unwrap();

    let mut client = TestClient::new(&app).unwrap();
    let response = client.get("/data").expect("response");
    assert_eq!(
        String::from_utf8(response.body().to_vec()).unwrap(),
        r#"[{"body":"from app"}] [{"n":"42"}]"#
    );
    assert_eq!(rx.recv_timeout(Duration::from_secs(5)).unwrap(), 9);
    drop(client);
    drop(app);
    remove_db(&path);
    remove_db(&pool_path);
}

#[test]
fn rdbms_probe_reports_nothing_on_a_closed_port() {
    let _serial = serial();
    let port = free_port();
    assert_eq!(RdbmsProvider::probe_port(port), None);
    assert_eq!(RdbmsProvider::Postgres.name(), "PostgreSQL");
    for provider in [
        RdbmsProvider::MySql,
        RdbmsProvider::MariaDb,
        RdbmsProvider::Oracle,
        RdbmsProvider::MsSql,
    ] {
        assert!(!provider.name().is_empty());
    }
    let mut app = App::new().unwrap();
    assert!(!app.auto_rdbms(port));
    // Mounting records the runtime for the app without connecting.
    let _ = app.mount_rdbms(RdbmsProvider::Postgres, port);
}

#[test]
fn migrations_apply_in_order_and_roll_back() {
    let path = tmp("migrate");
    let db = Db::open(path.to_str().unwrap()).unwrap();
    assert_eq!(db.migrate_version().unwrap(), 0);
    let migrations = [
        Migration {
            version: 2,
            name: "add email",
            up_sql: "ALTER TABLE users ADD COLUMN email TEXT",
            down_sql: Some("ALTER TABLE users DROP COLUMN email"),
        },
        Migration {
            version: 1,
            name: "create users",
            up_sql: "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT)",
            down_sql: Some("DROP TABLE users"),
        },
    ];
    db.migrate_up(&migrations).unwrap();
    assert_eq!(db.migrate_version().unwrap(), 2);
    db.exec("INSERT INTO users (name, email) VALUES ('a', 'a@example.com')")
        .unwrap();
    // Applying again changes nothing.
    db.migrate_up(&migrations).unwrap();
    assert_eq!(db.migrate_version().unwrap(), 2);

    db.migrate_down(&migrations, 1).unwrap();
    assert_eq!(db.migrate_version().unwrap(), 1);
    assert!(db
        .exec("INSERT INTO users (name, email) VALUES ('b', 'x')")
        .is_err());
    db.migrate_down(&migrations, 0).unwrap();
    assert_eq!(db.migrate_version().unwrap(), 0);
    assert!(db.query("SELECT * FROM users").is_err());

    // A failing migration is rolled back and reported.
    let broken = [
        Migration {
            version: 1,
            name: "ok",
            up_sql: "CREATE TABLE a (x INTEGER)",
            down_sql: None,
        },
        Migration {
            version: 2,
            name: "broken",
            up_sql: "CREATE TABLE b (x INTEGER); THIS IS NOT SQL",
            down_sql: None,
        },
    ];
    assert!(db.migrate_up(&broken).is_err());
    assert_eq!(db.migrate_version().unwrap(), 1);
    assert!(db.query("SELECT * FROM b").is_err());
    // Version 1 has no down SQL: the rollback refuses.
    assert!(db.migrate_down(&broken, 0).is_err());
    assert_eq!(db.migrate_version().unwrap(), 1);

    let nul = [Migration {
        version: 3,
        name: "nul",
        up_sql: "SELECT 1\0",
        down_sql: None,
    }];
    assert!(matches!(db.migrate_up(&nul), Err(Error::InteriorNul(_))));
    drop(db);
    remove_db(&path);
}

#[test]
fn nuke_db_is_a_process_wide_singleton_and_persists() {
    let _serial = serial();
    let path = tmp("nuke");
    let path_str = path.to_str().unwrap();
    assert_eq!(Nuke::init("a\0b", None).err(), Some(NukeError::InteriorNul));
    let image;
    {
        let mut nuke = Nuke::init(path_str, None).expect("init");
        assert_eq!(
            Nuke::init(path_str, None).err(),
            Some(NukeError::AlreadyActive)
        );
        // An app cannot take NukeDB over while the value exists.
        let mut app = App::new().unwrap();
        assert!(app.use_nuke_db(path_str, None).is_err());
        drop(app);

        nuke.db().exec("CREATE TABLE kv (k TEXT, v TEXT)").unwrap();
        nuke.db().exec("INSERT INTO kv VALUES ('a', '1')").unwrap();
        nuke.sync().unwrap();
        image = nuke.serialize().unwrap();
        assert!(image.starts_with(b"SQLite format 3\0"));

        nuke.db().exec("INSERT INTO kv VALUES ('b', '2')").unwrap();
        assert!(nuke
            .db()
            .query("SELECT count(*) AS n FROM kv")
            .unwrap()
            .contains('2'));
        // Restoring the image drops the second row.
        nuke.deserialize(&image).unwrap();
        assert_eq!(
            nuke.db().query("SELECT k, v FROM kv").unwrap(),
            r#"[{"k":"a","v":"1"}]"#
        );
        assert!(nuke.deserialize(&[]).is_err());
        nuke.force_disk_mode().unwrap();
        nuke.db().exec("INSERT INTO kv VALUES ('c', '3')").unwrap();
    }
    // Closed: the data is in the file, and NukeDB can be started again.
    {
        let db = Db::open(path_str).unwrap();
        assert!(db
            .query("SELECT count(*) AS n FROM kv")
            .unwrap()
            .contains('2'));
    }
    {
        let mut app = App::new().unwrap();
        app.use_nuke_db(path_str, Some(Duration::from_secs(60)))
            .unwrap();
        assert_eq!(
            Nuke::init(path_str, None).err(),
            Some(NukeError::AlreadyActive)
        );
        let db = app.db().expect("app db");
        db.exec("INSERT INTO kv VALUES ('d', '4')").unwrap();
        assert!(db
            .query("SELECT count(*) AS n FROM kv")
            .unwrap()
            .contains('3'));
    }
    let nuke = Nuke::init(path_str, None).expect("init after app");
    assert!(nuke
        .db()
        .query("SELECT count(*) AS n FROM kv")
        .unwrap()
        .contains('3'));
    drop(nuke);
    remove_db(&path);
}

#[test]
fn sealed_images_round_trip_and_detect_tampering() {
    let db = Db::open(":memory:").unwrap();
    db.exec("CREATE TABLE secret (v TEXT)").unwrap();
    db.exec("INSERT INTO secret VALUES ('classified')").unwrap();
    let image = db.serialize().unwrap();

    let key = DbCrypt::new([7u8; 32]);
    let sealed = key.seal(&image).unwrap();
    assert_ne!(sealed, image);
    assert!(sealed.len() > image.len());
    // A random data key and IV per blob.
    assert_ne!(key.seal(&image).unwrap(), sealed);
    assert_eq!(key.open(&sealed).unwrap(), image);

    assert!(DbCrypt::new([8u8; 32]).open(&sealed).is_err());
    let mut tampered = sealed.clone();
    let last = tampered.len() - 1;
    tampered[last] ^= 1;
    assert!(key.open(&tampered).is_err());
    assert!(key.open(&sealed[..10]).is_err());
    assert!(key.open(&[]).is_err());
    assert!(key.open_legacy(&[]).is_err());
    assert!(key.open_legacy(b"short").is_err());

    let restored = Db::open_memory(&key.open(&sealed).unwrap(), true).unwrap();
    assert_eq!(
        restored.query("SELECT v FROM secret").unwrap(),
        r#"[{"v":"classified"}]"#
    );
}

#[test]
fn database_sync_serves_one_sealed_image() {
    let _serial = serial();
    let port = free_port();
    let server = thread::spawn(move || {
        let db = Db::open(":memory:").unwrap();
        db.exec("CREATE TABLE t (v INTEGER)").unwrap();
        db.exec("INSERT INTO t VALUES (99)").unwrap();
        db.sync_serve(&DbCrypt::new([3u8; 32]), port)
    });
    let key = DbCrypt::new([3u8; 32]);
    let deadline = Instant::now() + Duration::from_secs(10);
    let image = loop {
        match key.sync_pull("127.0.0.1", port) {
            Ok(image) => break image,
            Err(e) => {
                assert!(Instant::now() < deadline, "sync_pull kept failing: {e:?}");
                thread::sleep(Duration::from_millis(50));
            }
        }
    };
    server.join().unwrap().expect("sync_serve");
    let db = Db::open_memory(&image, true).unwrap();
    assert_eq!(db.query("SELECT v FROM t").unwrap(), r#"[{"v":"99"}]"#);

    // Nothing listens any more.
    assert!(key.sync_pull("127.0.0.1", port).is_err());
    assert!(matches!(
        key.sync_pull("a\0b", port),
        Err(Error::InteriorNul(_))
    ));
}

#[test]
fn orm_helpers_cover_crud_and_scalars() {
    let _serial = serial();
    let path = tmp("orm");
    let orm = Orm::open(path.to_str().unwrap()).unwrap();
    Orm::set_immediate_commit(true);
    orm.use_dialect(OrmDialect::Sqlite);
    orm.exec(
        "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT, age INTEGER, score REAL, big INTEGER)",
    )
    .unwrap();

    orm.insert("users", r#"{"name":"Alice","age":30,"score":1.5}"#)
        .unwrap();
    assert_eq!(
        orm.insert_returning_i64("users", r#"{"name":"Bob","age":41}"#, "id")
            .unwrap(),
        2
    );
    assert_eq!(
        orm.insert_returning_i32("users", r#"{"name":"Carol","age":52}"#, "id")
            .unwrap(),
        3
    );
    assert_eq!(
        orm.insert_returning_long("users", r#"{"name":"Dan","age":63}"#, "id")
            .unwrap(),
        4
    );
    assert_eq!(
        orm.insert_returning_llong("users", r#"{"name":"Eve","age":74}"#, "id")
            .unwrap(),
        5
    );
    assert_eq!(
        // SQLite reports the last insert id under the requested name.
        orm.insert_returning_json("users", r#"{"name":"Fay","age":85}"#, "id")
            .unwrap(),
        "6"
    );
    assert!(matches!(
        orm.insert("users", "{not json"),
        Err(Error::Call(_)) | Err(Error::Database)
    ));
    assert!(orm.insert("missing", r#"{"a":1}"#).is_err());
    assert!(matches!(
        orm.insert("us\0ers", "{}"),
        Err(Error::InteriorNul(_))
    ));

    let rows = orm.select("users", "name, age", Some("age > 80")).unwrap();
    assert_eq!(rows, r#"[{"name":"Fay","age":85}]"#);
    assert!(orm
        .query("SELECT count(*) AS n FROM users")
        .unwrap()
        .contains('6'));
    assert!(orm.select("missing", "*", None).is_err());

    let alice = Some("name = 'Alice'");
    assert_eq!(orm.select_one_i64("users", "age", alice).unwrap(), 30);
    assert_eq!(orm.select_one_i32("users", "age", alice).unwrap(), 30);
    assert_eq!(orm.select_one_long("users", "age", alice).unwrap(), 30);
    assert_eq!(orm.select_one_llong("users", "age", alice).unwrap(), 30);
    assert_eq!(orm.select_one_f64("users", "score", alice).unwrap(), 1.5);
    assert_eq!(
        orm.select_one_string("users", "name", alice).unwrap(),
        "Alice"
    );
    assert_eq!(orm.select_one_json("users", "age", alice).unwrap(), "30");
    assert!(orm
        .select_one_i64("users", "age", Some("name = 'Nobody'"))
        .is_err());
    assert!(orm
        .select_one_string("users", "name", Some("name = 'Nobody'"))
        .is_err());

    // Exact above 2^53.
    let big = 9_007_199_254_740_993i64;
    orm.exec(&format!(
        "UPDATE users SET big = {big} WHERE name = 'Alice'"
    ))
    .unwrap();
    assert_eq!(orm.select_one_i64("users", "big", alice).unwrap(), big);

    orm.update("users", r#"{"age":31}"#, alice).unwrap();
    assert_eq!(orm.select_one_i64("users", "age", alice).unwrap(), 31);
    orm.delete("users", Some("age > 60")).unwrap();
    let typed = orm.query_typed("SELECT count(*) FROM users").unwrap();
    assert_eq!(typed.get(0, 0), Some(OrmValue::Integer(3)));
    orm.delete("users", None).unwrap();
    assert_eq!(orm.select("users", "*", None).unwrap(), "[]");

    // Explicit transactions.
    Orm::set_immediate_commit(false);
    assert!(orm.rollback().is_err(), "no transaction is open");
    orm.exec("BEGIN").unwrap();
    orm.insert("users", r#"{"name":"Tx","age":1}"#).unwrap();
    orm.rollback().unwrap();
    orm.exec("BEGIN").unwrap();
    orm.insert("users", r#"{"name":"Kept","age":2}"#).unwrap();
    orm.commit().unwrap();
    assert_eq!(
        orm.select("users", "name", None).unwrap(),
        r#"[{"name":"Kept"}]"#
    );
    drop(orm);
    remove_db(&path);
}

// ---------------------------------------------------------------------
// A minimal RESP2 server
// ---------------------------------------------------------------------

#[derive(Default)]
struct FakeRedis {
    keys: Mutex<HashMap<Vec<u8>, Vec<u8>>>,
    commands: Mutex<Vec<String>>,
    evals: AtomicUsize,
}

fn read_command(reader: &mut BufReader<TcpStream>) -> Option<Vec<Vec<u8>>> {
    let mut line = String::new();
    if reader.read_line(&mut line).ok()? == 0 {
        return None;
    }
    let line = line.trim_end();
    let Some(count) = line.strip_prefix('*') else {
        return Some(line.split(' ').map(|p| p.as_bytes().to_vec()).collect());
    };
    let mut args = Vec::new();
    for _ in 0..count.parse::<usize>().ok()? {
        let mut head = String::new();
        reader.read_line(&mut head).ok()?;
        let len: usize = head.trim_end().strip_prefix('$')?.parse().ok()?;
        let mut data = vec![0u8; len + 2];
        reader.read_exact(&mut data).ok()?;
        data.truncate(len);
        args.push(data);
    }
    Some(args)
}

fn bulk(out: &mut Vec<u8>, data: &[u8]) {
    out.extend_from_slice(format!("${}\r\n", data.len()).as_bytes());
    out.extend_from_slice(data);
    out.extend_from_slice(b"\r\n");
}

fn fake_redis_connection(state: Arc<FakeRedis>, stream: TcpStream) {
    let mut writer = stream.try_clone().unwrap();
    let mut reader = BufReader::new(stream);
    while let Some(args) = read_command(&mut reader) {
        let Some(name) = args.first() else { continue };
        let name = String::from_utf8_lossy(name).to_uppercase();
        state.commands.lock().unwrap().push(name.clone());
        let mut out = Vec::new();
        match name.as_str() {
            _ if args.get(1).map(Vec::as_slice) == Some(b"wrongtype") => {
                out.extend_from_slice(b"-WRONGTYPE not a string\r\n")
            }
            "PING" => out.extend_from_slice(b"+PONG\r\n"),
            "SET" => {
                state
                    .keys
                    .lock()
                    .unwrap()
                    .insert(args[1].clone(), args[2].clone());
                out.extend_from_slice(b"+OK\r\n");
            }
            "SETEX" => {
                state
                    .keys
                    .lock()
                    .unwrap()
                    .insert(args[1].clone(), args[3].clone());
                out.extend_from_slice(b"+OK\r\n");
            }
            "AUTH" if args.last().map(Vec::as_slice) == Some(b"bad") => {
                out.extend_from_slice(b"-WRONGPASS invalid password\r\n")
            }
            "SELECT" if args[1] == b"99" => out.extend_from_slice(b"-ERR DB index\r\n"),
            "AUTH" | "SELECT" => out.extend_from_slice(b"+OK\r\n"),
            "GET" => match state.keys.lock().unwrap().get(&args[1]) {
                Some(v) => bulk(&mut out, v),
                None => out.extend_from_slice(b"$-1\r\n"),
            },
            "DEL" => {
                let n = usize::from(state.keys.lock().unwrap().remove(&args[1]).is_some());
                out.extend_from_slice(format!(":{n}\r\n").as_bytes());
            }
            "EXPIRE" => out.extend_from_slice(b":1\r\n"),
            "PUBLISH" => out.extend_from_slice(b":0\r\n"),
            "ECHO" => bulk(&mut out, &args[1]),
            "MIXED" => {
                out.extend_from_slice(b"*4\r\n");
                bulk(&mut out, b"a\0b");
                out.extend_from_slice(b":7\r\n$-1\r\n*2\r\n+nested\r\n-ERR inner\r\n");
            }
            "EMPTY" => out.extend_from_slice(b"*0\r\n"),
            "EVAL" => {
                let n = state.evals.fetch_add(1, Ordering::SeqCst) + 1;
                out.extend_from_slice(format!("*2\r\n:{n}\r\n:42000\r\n").as_bytes());
            }
            "SUBSCRIBE" => {
                for (i, channel) in args[1..].iter().enumerate() {
                    out.extend_from_slice(b"*3\r\n");
                    bulk(&mut out, b"subscribe");
                    bulk(&mut out, channel);
                    out.extend_from_slice(format!(":{}\r\n", i + 1).as_bytes());
                }
                for (channel, text) in [(&args[1], "first"), (&args[1], "boom"), (&args[2], "last")]
                {
                    out.extend_from_slice(b"*3\r\n");
                    bulk(&mut out, b"message");
                    bulk(&mut out, channel);
                    bulk(&mut out, text.as_bytes());
                }
                let _ = writer.write_all(&out);
                if args[1] == b"hold" {
                    // Keep the connection open until the client closes it.
                    let mut rest = Vec::new();
                    let _ = std::io::Read::read_to_end(&mut reader, &mut rest);
                    state.commands.lock().unwrap().push("CLOSED".into());
                }
                // Closing the connection ends the subscriber's loop.
                return;
            }
            _ => out.extend_from_slice(b"-ERR unknown command\r\n"),
        }
        if writer.write_all(&out).is_err() {
            return;
        }
    }
}

fn fake_redis() -> (u16, Arc<FakeRedis>) {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    let state = Arc::new(FakeRedis::default());
    let shared = Arc::clone(&state);
    thread::spawn(move || {
        for stream in listener.incoming().flatten() {
            let state = Arc::clone(&shared);
            thread::spawn(move || fake_redis_connection(state, stream));
        }
    });
    (port, state)
}

#[test]
fn redis_connection_commands_and_replies() {
    let (port, state) = fake_redis();
    let mut redis = Redis::connect("127.0.0.1", port).unwrap();
    redis.set_timeout(Duration::from_secs(5)).unwrap();
    redis.auth(Some("user"), "secret").unwrap();
    redis.auth(None, "secret").unwrap();
    redis.select(2).unwrap();

    redis.set("k", "v").unwrap();
    assert_eq!(redis.get("k").unwrap().as_deref(), Some(&b"v"[..]));
    redis.setex("ttl", "x", Duration::from_secs(30)).unwrap();
    redis.expire("k", Duration::from_secs(30)).unwrap();
    redis.publish("news", "hello").unwrap();
    redis.del("k").unwrap();
    assert_eq!(redis.get("k").unwrap(), None);

    assert_eq!(
        redis.command("PING").unwrap().as_deref(),
        Some(&b"PONG"[..])
    );
    assert_eq!(
        redis.command("GET ttl").unwrap().as_deref(),
        Some(&b"x"[..])
    );
    // An error reply is flattened to "no string".
    assert_eq!(redis.command("NOPE").unwrap(), None);

    // Binary-safe arguments and replies.
    let payload = b"with space\0and nul";
    assert_eq!(
        redis.command_argv(&[b"ECHO", payload]).unwrap().as_deref(),
        Some(&payload[..])
    );
    redis.command_argv(&[b"SET", b"bin", payload]).unwrap();
    assert_eq!(
        redis.command_argv(&[b"GET", b"bin"]).unwrap().as_deref(),
        Some(&payload[..])
    );
    assert!(redis.command_argv(&[]).is_err());
    assert_eq!(redis.command_argv(&[b"NOPE"]).unwrap(), None);

    assert_eq!(
        redis.command_reply(&[b"MIXED"]).unwrap(),
        RedisReply::Array(vec![
            RedisReply::Bulk(b"a\0b".to_vec()),
            RedisReply::Integer(7),
            RedisReply::Nil,
            RedisReply::Array(vec![
                RedisReply::Status("nested".into()),
                RedisReply::Error("ERR inner".into()),
            ]),
        ])
    );
    assert_eq!(
        redis.command_reply(&[b"EMPTY"]).unwrap(),
        RedisReply::Array(vec![])
    );
    assert_eq!(
        redis.command_reply(&[b"PING"]).unwrap(),
        RedisReply::Status("PONG".into())
    );
    assert_eq!(
        redis.command_reply(&[b"GET", b"none"]).unwrap(),
        RedisReply::Nil
    );
    // A top-level error reply is returned with its text.
    assert_eq!(
        redis.command_reply(&[b"NOPE"]).unwrap(),
        RedisReply::Error("ERR unknown command".into())
    );

    // The typed commands fail on an error reply and stay in sync.
    assert!(redis.auth(None, "bad").is_err());
    assert!(redis.auth(Some("user"), "bad").is_err());
    assert!(redis.select(99).is_err());
    assert!(redis.get("wrongtype").is_err());
    assert!(redis.set("wrongtype", "v").is_err());
    assert!(redis
        .setex("wrongtype", "v", Duration::from_secs(1))
        .is_err());
    assert!(redis.del("wrongtype").is_err());
    assert!(redis.expire("wrongtype", Duration::from_secs(1)).is_err());
    assert!(redis.publish("wrongtype", "m").is_err());
    // The text form keeps the legacy result: no value.
    assert_eq!(redis.command("GET wrongtype").unwrap(), None);
    // A complete RESP frame is sent as written.
    assert_eq!(
        redis.command("*1\r\n$4\r\nPING\r\n").unwrap().as_deref(),
        Some(&b"PONG"[..])
    );
    // The connection is still in sync.
    assert_eq!(
        redis.command_reply(&[b"PING"]).unwrap(),
        RedisReply::Status("PONG".into())
    );
    assert!(redis.command_reply(&[]).is_err());

    assert!(matches!(redis.set("a\0b", "v"), Err(Error::InteriorNul(_))));
    assert!(matches!(redis.get("a\0b"), Err(Error::InteriorNul(_))));
    assert!(matches!(redis.command("a\0b"), Err(Error::InteriorNul(_))));
    assert!(matches!(
        redis.auth(None, "a\0b"),
        Err(Error::InteriorNul(_))
    ));
    drop(redis);
    let seen = state.commands.lock().unwrap().clone();
    for expected in [
        "AUTH", "SELECT", "SET", "GET", "SETEX", "EXPIRE", "PUBLISH", "DEL",
    ] {
        assert!(seen.iter().any(|c| c == expected), "{expected} not sent");
    }

    assert!(Redis::connect("127.0.0.1", free_port()).is_err());
    assert!(matches!(
        Redis::connect("a\0b", 1),
        Err(Error::InteriorNul(_))
    ));
}

#[test]
fn redis_subscribe_delivers_until_the_connection_ends() {
    let (port, _state) = fake_redis();
    let mut redis = Redis::connect("127.0.0.1", port).unwrap();
    redis.set_timeout(Duration::from_secs(5)).unwrap();
    let mut seen = Vec::new();
    // The mock server abruptly closes the socket after delivering the final
    // message, so subscribe() reports the unexpected peer disconnect (#1931).
    assert!(redis
        .subscribe(&["news", "sport"], |channel, message| {
            // A panic is contained and the loop goes on.
            assert_ne!(message, "boom", "callback failure");
            seen.push(format!("{channel}:{message}"));
            ControlFlow::Continue(())
        })
        .is_err());
    assert_eq!(seen, ["news:first", "sport:last"]);

    let redis = Redis::connect("127.0.0.1", port).unwrap();
    assert!(redis
        .subscribe(&[], |_, _| ControlFlow::Continue(()))
        .is_err());
    let redis = Redis::connect("127.0.0.1", port).unwrap();
    assert!(matches!(
        redis.subscribe(&["a\0b"], |_, _| ControlFlow::Continue(())),
        Err(Error::InteriorNul(_))
    ));
}

#[test]
fn redis_subscribe_stops_when_the_callback_breaks() {
    let (port, state) = fake_redis();
    // The server keeps this connection open, so only the callback's Break
    // (which closes the connection from inside the callback) can end the
    // loop before the 30 s read timeout.
    let redis = Redis::connect("127.0.0.1", port).unwrap();
    let mut seen = Vec::new();
    let started = std::time::Instant::now();
    redis
        .subscribe(&["hold", "other"], |channel, message| {
            seen.push(format!("{channel}:{message}"));
            ControlFlow::Break(())
        })
        .unwrap();
    // Messages already buffered are not delivered after the Break.
    assert_eq!(seen, ["hold:first"]);
    assert!(started.elapsed() < Duration::from_secs(10));
    // The server saw the connection close.
    let deadline = std::time::Instant::now() + Duration::from_secs(5);
    while !state.commands.lock().unwrap().iter().any(|c| c == "CLOSED") {
        assert!(
            std::time::Instant::now() < deadline,
            "connection not closed"
        );
        thread::sleep(Duration::from_millis(10));
    }
}

#[test]
fn redis_pool_commands() {
    let (port, _state) = fake_redis();
    let pool = RedisPool::new("127.0.0.1", port, 2).unwrap();
    pool.set("k", "v").unwrap();
    assert_eq!(pool.get("k").unwrap().as_deref(), Some(&b"v"[..]));
    pool.setex("ttl", "x", Duration::from_secs(5)).unwrap();
    pool.publish("news", "hi").unwrap();
    pool.del("k").unwrap();
    assert_eq!(pool.get("k").unwrap(), None);
    assert_eq!(
        pool.command_argv(&[b"ECHO", b"a\0b"]).unwrap().as_deref(),
        Some(&b"a\0b"[..])
    );
    assert!(pool.command_argv(&[]).is_err());
    let timeout = Duration::from_secs(5);
    assert_eq!(
        pool.command_reply(&[b"MIXED"], timeout).unwrap(),
        RedisReply::Array(vec![
            RedisReply::Bulk(b"a\0b".to_vec()),
            RedisReply::Integer(7),
            RedisReply::Nil,
            RedisReply::Array(vec![
                RedisReply::Status("nested".into()),
                RedisReply::Error("ERR inner".into()),
            ]),
        ])
    );
    assert!(pool.command_reply(&[b"NOPE"], timeout).is_err());
    assert_eq!(
        pool.command_reply(&[b"PING"], timeout).unwrap(),
        RedisReply::Status("PONG".into())
    );
    // A zero budget is rejected.
    assert!(pool.command_reply(&[b"PING"], Duration::ZERO).is_err());
    assert!(matches!(pool.set("a\0b", "v"), Err(Error::InteriorNul(_))));

    // Shared across threads.
    let pool = Arc::new(pool);
    let workers: Vec<_> = (0..4)
        .map(|i| {
            let pool = Arc::clone(&pool);
            thread::spawn(move || pool.set(&format!("t{i}"), "1").unwrap())
        })
        .collect();
    for w in workers {
        w.join().unwrap();
    }
    assert_eq!(pool.get("t3").unwrap().as_deref(), Some(&b"1"[..]));
    assert!(matches!(
        RedisPool::new("a\0b", 1, 1),
        Err(Error::InteriorNul(_))
    ));
}

fn raw_get(port: u16, path: &str) -> String {
    let Ok(mut stream) = TcpStream::connect(("127.0.0.1", port)) else {
        return String::new();
    };
    let _ = stream.set_read_timeout(Some(Duration::from_secs(5)));
    if write!(
        stream,
        "GET {path} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
    )
    .is_err()
    {
        return String::new();
    }
    let mut out = String::new();
    let _ = stream.read_to_string(&mut out);
    out
}

fn status(response: &str) -> u16 {
    response
        .split(' ')
        .nth(1)
        .and_then(|s| s.parse().ok())
        .unwrap_or(0)
}

#[test]
fn app_redis_pool_and_shared_rate_limit() {
    let _serial = serial();
    // SAFETY: the tests that serve hold SERIAL; no server is running.
    unsafe { cwist_sys::g_cwist_drain_timeout_sec = 0 };
    let (redis_port, state) = fake_redis();
    let limiter_pool: &'static RedisPool = Box::leak(Box::new(
        RedisPool::new("127.0.0.1", redis_port, 2).unwrap(),
    ));
    assert!(
        middleware::rate_limit_ip_redis(limiter_pool, 0, None, Duration::from_secs(1), true)
            .is_err()
    );
    assert!(matches!(
        middleware::rate_limit_ip_redis(
            limiter_pool,
            3,
            Some("a\0b"),
            Duration::from_secs(1),
            true
        ),
        Err(Error::InteriorNul(_))
    ));

    let port = free_port();
    let (tx, rx) = mpsc::channel();
    thread::spawn(move || {
        let mut app = App::new().expect("app");
        app.use_redis("127.0.0.1", redis_port, 2).unwrap();
        app.redis_pool()
            .expect("pool")
            .set("greeting", "hello")
            .unwrap();
        app.get("/ping", |_, res| res.set_body("pong").unwrap())
            .unwrap();
        let limiter = middleware::rate_limit_ip_redis(
            limiter_pool,
            3,
            Some("cwist-rs:rl:"),
            Duration::from_secs(2),
            true,
        )
        .unwrap();
        app.use_builtin_middleware(limiter).unwrap();
        app.get("/greeting", |req, res| {
            let value = req
                .redis_pool()
                .expect("request pool")
                .get("greeting")
                .unwrap();
            res.set_body(String::from_utf8(value.unwrap()).unwrap())
                .unwrap();
        })
        .unwrap();
        let _ = tx.send(app.listen(port));
    });
    // The fake server counts every EVAL as one request of the same
    // window, so exactly three requests pass, whichever they are.
    let deadline = Instant::now() + Duration::from_secs(10);
    let mut statuses = Vec::new();
    while statuses.len() < 5 {
        let response = raw_get(port, "/greeting");
        match status(&response) {
            0 => {
                assert!(Instant::now() < deadline, "server did not come up");
                thread::sleep(Duration::from_millis(25));
            }
            200 => {
                assert!(response.ends_with("hello"), "{response}");
                statuses.push(200);
            }
            429 => {
                assert!(
                    response.to_ascii_lowercase().contains("retry-after: 42"),
                    "{response}"
                );
                statuses.push(429);
            }
            other => panic!("unexpected status {other}: {response}"),
        }
    }
    assert_eq!(statuses, [200, 200, 200, 429, 429]);
    assert_eq!(state.evals.load(Ordering::SeqCst), 5);
    cwist::shutdown();
    rx.recv_timeout(Duration::from_secs(15))
        .expect("listen did not return")
        .expect("listen failed");
}

#[test]
fn sql_server_clients_report_connection_failures() {
    let port = free_port();
    assert!(Postgres::connect("").is_err());
    assert!(Postgres::connect(&format!(
        "host=127.0.0.1 port={port} dbname=nonexistent connect_timeout=1"
    ))
    .is_err());
    assert!(matches!(
        Postgres::connect("host=a\0b"),
        Err(Error::InteriorNul(_))
    ));
    assert!(MySql::connect("").is_err());
    assert!(MySql::connect(&format!(
        "host=127.0.0.1 port={port} user=root dbname=nonexistent"
    ))
    .is_err());
    assert!(MySql::connect(&format!("mysql://root:secret@127.0.0.1:{port}/nonexistent")).is_err());
    assert!(matches!(
        MySql::connect("host=a\0b"),
        Err(Error::InteriorNul(_))
    ));
}

#[test]
fn nats_sub_millisecond_flush_timeout_is_not_the_default() {
    // A NATS server that answers the PING of the handshake and no later one,
    // so only a timeout ends the flush.
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    thread::spawn(move || {
        let (mut stream, _) = listener.accept().unwrap();
        stream
            .write_all(b"INFO {\"server_id\":\"test\",\"max_payload\":1048576}\r\n")
            .unwrap();
        let mut lines = BufReader::new(stream.try_clone().unwrap()).lines();
        assert!(lines.by_ref().flatten().any(|line| line == "PING"));
        stream.write_all(b"PONG\r\n").unwrap();
        lines.for_each(drop);
    });
    let nats = Nats::connect(&format!("nats://127.0.0.1:{port}")).unwrap();
    let start = Instant::now();
    assert!(nats
        .flush_timeout(Some(Duration::from_micros(500)))
        .is_err());
    assert!(start.elapsed() < Duration::from_secs(5));
}
