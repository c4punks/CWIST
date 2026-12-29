//! Work package 5 (Data) against real services. Each test is skipped
//! unless its environment variable is set:
//!
//! - `CWIST_REDIS_HOST` (and optionally `CWIST_REDIS_PORT`, default 6379),
//!   as the C tests use: Redis commands and the Redis job queue.
//! - `CWIST_NATS_URL`, as the C tests use: NATS publish/subscribe and the
//!   JetStream job queue.
//! - `CWIST_PG_CONNINFO` and `CWIST_MYSQL_CONNINFO`: connection strings
//!   for a scratch database. The C tests have no live PostgreSQL or MySQL
//!   test, so these two names are specific to this binding.

use cwist::{
    Error, JobQueue, JobQueueOptions, MySql, MySqlPool, Nats, PgPool, Postgres, Redis, RedisReply,
};
use std::net::TcpListener;
use std::sync::mpsc;
use std::time::Duration;

fn env(name: &str) -> Option<String> {
    let value = std::env::var(name).ok().filter(|v| !v.is_empty());
    if value.is_none() {
        eprintln!("{name} is not set, skipping");
    }
    value
}

fn redis_addr() -> Option<(String, u16)> {
    let host = env("CWIST_REDIS_HOST")?;
    let port = std::env::var("CWIST_REDIS_PORT")
        .ok()
        .and_then(|p| p.parse().ok())
        .unwrap_or(6379);
    Some((host, port))
}

fn unique(prefix: &str) -> String {
    let nanos = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap()
        .as_nanos();
    format!("{prefix}{}x{nanos}", std::process::id())
}

fn drain_queue(queue: &JobQueue<'_>) {
    queue.enqueue(b"first", Some("kind")).unwrap();
    queue.enqueue(b"with\0nul", None).unwrap();
    assert!(matches!(
        queue.enqueue(b"x", Some("a\0b")),
        Err(Error::InteriorNul(_))
    ));

    let job = queue
        .claim(Duration::from_secs(5))
        .unwrap()
        .expect("first job");
    assert_eq!(job.payload(), b"first");
    assert_eq!(job.job_type(), Some("kind"));
    assert!(!job.id().is_empty());
    assert_eq!(job.attempts(), 1);
    // Rejected: delivered again with a higher attempt count.
    job.nack().unwrap();

    let mut seen = Vec::new();
    while let Some(job) = queue.claim(Duration::from_secs(3)).unwrap() {
        if job.payload() == b"first" {
            assert!(job.attempts() >= 2);
        }
        seen.push(job.payload().to_vec());
        job.ack().unwrap();
    }
    seen.sort();
    assert_eq!(seen, [b"first".to_vec(), b"with\0nul".to_vec()]);
    assert!(queue.claim(Duration::ZERO).unwrap().is_none());
    assert_eq!(queue.dead_count().unwrap(), 0);
}

#[test]
fn redis_server_commands_and_job_queue() {
    let Some((host, port)) = redis_addr() else {
        return;
    };
    let mut redis = Redis::connect(&host, port).expect("connect");
    let key = unique("cwist-rs:test:");
    redis.set(&key, "world").unwrap();
    assert_eq!(redis.get(&key).unwrap().as_deref(), Some(&b"world"[..]));
    redis.expire(&key, Duration::from_secs(60)).unwrap();
    assert!(matches!(
        redis.command_reply(&[b"TTL", key.as_bytes()]).unwrap(),
        RedisReply::Integer(n) if n > 0
    ));
    redis.del(&key).unwrap();
    assert_eq!(redis.get(&key).unwrap(), None);
    assert_eq!(
        redis.command("PING").unwrap().as_deref(),
        Some(&b"PONG"[..])
    );

    let name = unique("rsq");
    let mut options = JobQueueOptions::new(&name);
    options.retry_delay = Some(Duration::from_millis(10));
    options.visibility_timeout = Some(Duration::from_secs(30));
    {
        let queue = JobQueue::over_redis(&mut redis, &options).expect("queue");
        drain_queue(&queue);
    }
    // The connection is usable again once the queue is gone.
    assert_eq!(
        redis.command("PING").unwrap().as_deref(),
        Some(&b"PONG"[..])
    );
    assert!(matches!(
        JobQueue::over_redis(&mut redis, &JobQueueOptions::new("a\0b")),
        Err(Error::InteriorNul(_))
    ));
}

#[test]
fn nats_publish_subscribe_and_job_queue() {
    let Some(url) = env("CWIST_NATS_URL") else {
        return;
    };
    let mut subscriber = Nats::connect(&url).expect("connect");
    let publisher = Nats::connect(&url).expect("connect");
    let subject = unique("cwist.rs.test.");
    let (tx, rx) = mpsc::channel();
    subscriber
        .subscribe(&subject, move |subject, data| {
            assert_ne!(data, b"boom", "callback failure");
            let _ = tx.send((subject.to_owned(), data.to_vec()));
        })
        .unwrap();
    // One subscription per connection.
    assert!(subscriber.subscribe(&subject, |_, _| {}).is_err());
    subscriber.flush();
    // The panic for "boom" is contained; the next message still arrives.
    publisher.publish(&subject, "boom").unwrap();
    publisher.publish(&subject, "hello").unwrap();
    publisher.flush();
    let (got_subject, data) = rx.recv_timeout(Duration::from_secs(5)).expect("message");
    assert_eq!(got_subject, subject);
    assert_eq!(data, b"hello");
    assert!(matches!(
        publisher.publish("a\0b", "x"),
        Err(Error::InteriorNul(_))
    ));
    drop(subscriber);

    let name = unique("rsq");
    let mut options = JobQueueOptions::new(&name);
    options.retry_delay = Some(Duration::from_millis(10));
    match JobQueue::over_nats(&publisher, &options) {
        Ok(queue) => drain_queue(&queue),
        Err(_) => eprintln!("the NATS server has no JetStream, skipping the job queue"),
    };
}

#[test]
fn nats_connect_failures() {
    let port = TcpListener::bind("127.0.0.1:0")
        .unwrap()
        .local_addr()
        .unwrap()
        .port();
    assert!(Nats::connect(&format!("nats://127.0.0.1:{port}")).is_err());
    assert!(matches!(
        Nats::connect("nats://a\0b"),
        Err(Error::InteriorNul(_))
    ));
}

// Both pool guards have the same methods; the pool has one slot, so the
// second lease shows that dropping the first guard returned the connection.
macro_rules! check_pool_guard {
    ($pool:ident, $conninfo:expr, $placeholder:literal) => {{
        let pool = $pool::new($conninfo, 1).expect("pool");
        let table = unique("cwist_rs_pool_");
        {
            let mut conn = pool.acquire().expect("lease");
            assert!(conn.is_connected());
            assert!(conn.ping());
            conn.exec(&format!("CREATE TABLE {table} (id INT, name TEXT)"))
                .unwrap();
            conn.begin().unwrap();
            conn.exec(&format!("INSERT INTO {table} VALUES (1, 'gone')"))
                .unwrap();
            conn.rollback().unwrap();
            conn.begin().unwrap();
            conn.exec(&format!("INSERT INTO {table} VALUES (2, 'kept')"))
                .unwrap();
            conn.commit().unwrap();
            assert!(conn.exec("NOT SQL").is_err());
            assert!(!conn.last_error().is_empty());
        }
        let mut conn = pool.acquire().expect("second lease");
        let sql = format!("SELECT name FROM {table} WHERE id > {}", $placeholder);
        let rows = conn.query_params(&sql, &[Some("0")]).unwrap();
        assert!(rows.contains("kept") && !rows.contains("gone"), "{rows}");
        conn.exec(&format!("DROP TABLE {table}")).unwrap();
    }};
}

#[test]
fn postgres_statements_parameters_and_transactions() {
    let Some(conninfo) = env("CWIST_PG_CONNINFO") else {
        return;
    };
    let mut pg = Postgres::connect(&conninfo).expect("connect");
    assert!(pg.is_connected());
    let table = unique("cwist_rs_");
    pg.exec(&format!("CREATE TABLE {table} (id INT, name TEXT)"))
        .unwrap();
    pg.query_params(
        &format!("INSERT INTO {table} VALUES ($1, $2)"),
        &[Some("1"), Some("Robert'); DROP TABLE x;--")],
    )
    .unwrap();
    let rows = pg
        .query_params(
            &format!("SELECT name FROM {table} WHERE id = $1"),
            &[Some("1")],
        )
        .unwrap();
    assert!(rows.contains("Robert'); DROP TABLE x;--"), "{rows}");

    pg.query_params(
        &format!("INSERT INTO {table} VALUES ($1, $2)"),
        &[Some("4"), None],
    )
    .unwrap();
    let null_rows = pg
        .query_params(
            &format!("SELECT id FROM {table} WHERE name IS NULL"),
            &[],
        )
        .unwrap();
    assert!(null_rows.contains('4'), "{null_rows}");

    pg.begin().unwrap();
    pg.exec(&format!("INSERT INTO {table} VALUES (2, 'tx')"))
        .unwrap();
    pg.rollback().unwrap();
    pg.begin().unwrap();
    pg.exec(&format!("INSERT INTO {table} VALUES (3, 'kept')"))
        .unwrap();
    pg.commit().unwrap();
    let rows = pg
        .query_params(&format!("SELECT name FROM {table} ORDER BY id"), &[])
        .unwrap();
    assert!(rows.contains("kept") && !rows.contains("tx"), "{rows}");

    assert!(pg.exec("NOT SQL").is_err());
    assert!(!pg.last_error().is_empty());
    assert!(matches!(pg.exec("a\0b"), Err(Error::InteriorNul(_))));
    assert!(matches!(
        pg.query_params("SELECT $1", &[Some("a\0b")]),
        Err(Error::InteriorNul(_))
    ));
    pg.exec(&format!("DROP TABLE {table}")).unwrap();

    check_pool_guard!(PgPool, &conninfo, "$1");
}

#[test]
fn mysql_statements_parameters_and_transactions() {
    let Some(conninfo) = env("CWIST_MYSQL_CONNINFO") else {
        return;
    };
    let mut mysql = MySql::connect(&conninfo).expect("connect");
    assert!(mysql.is_connected());
    let table = unique("cwist_rs_");
    mysql
        .exec(&format!("CREATE TABLE {table} (id INT, name TEXT)"))
        .unwrap();
    mysql
        .query_params(
            &format!("INSERT INTO {table} VALUES (?, ?)"),
            &[Some("1"), Some("Robert'); DROP TABLE x;--")],
        )
        .unwrap();
    let rows = mysql
        .query_params(
            &format!("SELECT name FROM {table} WHERE id = ?"),
            &[Some("1")],
        )
        .unwrap();
    assert!(rows.contains("Robert'); DROP TABLE x;--"), "{rows}");

    mysql
        .query_params(
            &format!("INSERT INTO {table} VALUES (?, ?)"),
            &[Some("4"), None],
        )
        .unwrap();
    let null_rows = mysql
        .query_params(
            &format!("SELECT id FROM {table} WHERE name IS NULL"),
            &[],
        )
        .unwrap();
    assert!(null_rows.contains('4'), "{null_rows}");

    mysql.begin().unwrap();
    mysql
        .exec(&format!("INSERT INTO {table} VALUES (2, 'tx')"))
        .unwrap();
    mysql.rollback().unwrap();
    mysql.begin().unwrap();
    mysql
        .exec(&format!("INSERT INTO {table} VALUES (3, 'kept')"))
        .unwrap();
    mysql.commit().unwrap();
    let rows = mysql
        .query_params(&format!("SELECT name FROM {table} ORDER BY id"), &[])
        .unwrap();
    assert!(rows.contains("kept"), "{rows}");

    assert!(mysql.exec("NOT SQL").is_err());
    assert!(!mysql.last_error().is_empty());
    assert!(matches!(mysql.exec("a\0b"), Err(Error::InteriorNul(_))));
    mysql.exec(&format!("DROP TABLE {table}")).unwrap();

    check_pool_guard!(MySqlPool, &conninfo, "?");
}

#[test]
fn postgres_sub_millisecond_timeout_is_not_the_default() {
    let Some(conninfo) = env("CWIST_PG_CONNINFO") else {
        return;
    };
    let mut pg = Postgres::connect(&conninfo).expect("connect");
    pg.set_timeout(Duration::from_micros(500));
    assert!(pg.exec("SELECT pg_sleep(2)").is_err());
}
