//! Real-socket round trips for the wrapper areas added on the
//! context-carrying C API: HTTPS, WebSocket routes, error handlers, routes
//! with options and names, static files, CORS; plus SQLite parameter
//! binding. CWIST's server state is process-wide, so the socket tests run
//! one at a time under `SERIAL`.

use cwist::{middleware, App, EndpointOpts, Error, Message, Method, Value};
use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream};
use std::path::PathBuf;
use std::process::Command;
use std::sync::{mpsc, Mutex, MutexGuard};
use std::thread;
use std::time::{Duration, Instant};

static SERIAL: Mutex<()> = Mutex::new(());

fn serial() -> MutexGuard<'static, ()> {
    let guard = SERIAL.lock().unwrap_or_else(|p| p.into_inner());
    // SAFETY: only these tests touch the drain timeout, under SERIAL.
    unsafe { cwist_sys::g_cwist_drain_timeout_sec = 0 };
    guard
}

fn free_port() -> u16 {
    TcpListener::bind("127.0.0.1:0")
        .unwrap()
        .local_addr()
        .unwrap()
        .port()
}

fn repo_root() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../..")
}

struct Server {
    done: mpsc::Receiver<Result<(), Error>>,
}

impl Drop for Server {
    fn drop(&mut self) {
        cwist::shutdown();
        let _ = self.done.recv_timeout(Duration::from_secs(15));
    }
}

/// Builds an app on its own thread, adds `/ping`, applies `setup`, listens,
/// and waits until `probe` sees it up.
fn serve<F>(port: u16, tls: bool, setup: F) -> Server
where
    F: FnOnce(&mut App) + Send + 'static,
{
    let (tx, rx) = mpsc::channel();
    thread::spawn(move || {
        let mut app = App::new().expect("app");
        app.get("/ping", |_, res| res.set_body("pong").unwrap())
            .unwrap();
        setup(&mut app);
        let _ = tx.send(app.listen(port));
    });
    let server = Server { done: rx };
    let deadline = Instant::now() + Duration::from_secs(10);
    loop {
        let up = if tls {
            curl_tls(port, "/ping")
                .map(|b| b == "pong")
                .unwrap_or(false)
        } else {
            raw(
                port,
                "GET /ping HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
            )
            .is_some()
        };
        if up {
            return server;
        }
        assert!(Instant::now() < deadline, "server did not come up");
        thread::sleep(Duration::from_millis(25));
    }
}

fn raw(port: u16, request: &str) -> Option<String> {
    let mut s = TcpStream::connect(("127.0.0.1", port)).ok()?;
    s.set_read_timeout(Some(Duration::from_secs(5))).ok()?;
    s.write_all(request.as_bytes()).ok()?;
    let mut out = Vec::new();
    s.read_to_end(&mut out).ok()?;
    Some(String::from_utf8_lossy(&out).into_owned())
}

fn get(port: u16, path: &str, extra: &str) -> (u16, String, String) {
    let r = raw(
        port,
        &format!("GET {path} HTTP/1.1\r\nHost: x\r\n{extra}Connection: close\r\n\r\n"),
    )
    .expect("request failed");
    let status = r[9..12].parse().unwrap();
    let (head, body) = r.split_once("\r\n\r\n").unwrap();
    (status, head.to_ascii_lowercase(), body.to_owned())
}

fn curl_tls(port: u16, path: &str) -> Option<String> {
    let out = Command::new("curl")
        .args(["-sk", "--http1.1", "--max-time", "5"])
        .arg(format!("https://127.0.0.1:{port}{path}"))
        .output()
        .ok()?;
    out.status
        .success()
        .then(|| String::from_utf8_lossy(&out.stdout).into_owned())
}

#[test]
fn https_round_trip() {
    let _s = serial();
    let port = free_port();
    let cert = repo_root().join("example/othello-web/server.crt");
    let key = repo_root().join("example/othello-web/server.key");
    let _srv = serve(port, true, move |app| {
        app.use_https(cert.to_str().unwrap(), key.to_str().unwrap())
            .unwrap();
        app.get("/secure", |_, res| res.set_body("over tls").unwrap())
            .unwrap();
    });
    assert_eq!(curl_tls(port, "/secure").as_deref(), Some("over tls"));
}

#[test]
fn use_https_rejects_a_missing_certificate() {
    let mut app = App::new().unwrap();
    assert!(app
        .use_https("/nonexistent/cert.pem", "/nonexistent/key.pem")
        .is_err());
}

fn masked(head0: u8, payload: &[u8]) -> Vec<u8> {
    let mask = [0x37u8, 0xfa, 0x21, 0x3d];
    let mut f = vec![head0, 0x80 | payload.len() as u8];
    f.extend_from_slice(&mask);
    f.extend(payload.iter().enumerate().map(|(i, b)| b ^ mask[i % 4]));
    f
}

fn read_frame(s: &mut TcpStream) -> (u8, Vec<u8>) {
    let mut h = [0u8; 2];
    s.read_exact(&mut h).unwrap();
    let mut p = vec![0u8; (h[1] & 0x7f) as usize];
    s.read_exact(&mut p).unwrap();
    (h[0], p)
}

#[test]
fn websocket_echo_with_closure_state() {
    let _s = serial();
    let port = free_port();
    let _srv = serve(port, false, |app| {
        let prefix = String::from("rs:");
        app.websocket("/ws", move |ws| {
            let path = ws.request().and_then(|r| r.path().map(str::to_owned));
            assert_eq!(path.as_deref(), Some("/ws"));
            while let Some(msg) = ws.recv() {
                match msg {
                    Message::Text(t) => ws.send_text(&format!("{prefix}{t}")).unwrap(),
                    Message::Binary(b) => ws.send_binary(&b).unwrap(),
                }
            }
        })
        .unwrap();
        app.ws_deflate("/ws", false).unwrap();
        app.websocket("/ws-origin", |_| {}).unwrap();
        app.ws_allow_origins("/ws-origin", &["https://good.example"])
            .unwrap();
        assert!(app.ws_deflate("/not-a-ws-route", false).is_err());
    });

    let mut s = TcpStream::connect(("127.0.0.1", port)).unwrap();
    s.set_read_timeout(Some(Duration::from_secs(5))).unwrap();
    s.write_all(
        b"GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\
          Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n",
    )
    .unwrap();
    let mut head = Vec::new();
    let mut b = [0u8; 1];
    while !head.ends_with(b"\r\n\r\n") {
        s.read_exact(&mut b).unwrap();
        head.push(b[0]);
    }
    let head = String::from_utf8(head).unwrap();
    assert!(head.starts_with("HTTP/1.1 101"), "{head}");
    assert!(head.contains("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="), "{head}");

    s.write_all(&masked(0x81, b"hello")).unwrap();
    assert_eq!(read_frame(&mut s), (0x81, b"rs:hello".to_vec()));
    s.write_all(&masked(0x82, &[1, 2, 3])).unwrap();
    assert_eq!(read_frame(&mut s), (0x82, vec![1, 2, 3]));
    s.write_all(&masked(0x88, &[0x03, 0xE8])).unwrap();
    assert_eq!(read_frame(&mut s).0, 0x88);

    let (status, _, _) = get(
        port,
        "/ws-origin",
        "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\
         Sec-WebSocket-Version: 13\r\nOrigin: https://evil.example\r\n",
    );
    assert_eq!(status, 403);
}

#[test]
fn error_handlers_routes_with_options_and_static_files() {
    let _s = serial();
    let port = free_port();
    let dir = std::env::temp_dir().join(format!("cwist-rs-static-{port}"));
    std::fs::create_dir_all(&dir).unwrap();
    std::fs::write(dir.join("a.txt"), "static a").unwrap();
    let dir_s = dir.to_str().unwrap().to_owned();
    let _srv = serve(port, false, move |app| {
        app.route_with(
            Method::Get,
            "/items/:id",
            EndpointOpts::DEFAULT,
            Some("item"),
            |req, res| {
                res.set_body(format!("item {}", req.param("id").unwrap_or("?")))
                    .unwrap();
            },
        )
        .unwrap();
        app.route_with(
            Method::Put,
            "/items/:id",
            EndpointOpts::FIXED,
            None,
            |_, res| {
                res.set_status(204);
            },
        )
        .unwrap();
        app.route_with(Method::Get, "/boom", EndpointOpts::DEFAULT, None, |_, _| {
            panic!("boom")
        })
        .unwrap();
        app.on_status(404, |req, res, status| {
            res.set_status(status);
            res.set_body(format!("no {}", req.path().unwrap_or("?")))
                .unwrap();
        })
        .unwrap();
        app.on_error(|_, res, status| {
            res.set_status(status);
            res.set_body(format!("global {status}")).unwrap();
        })
        .unwrap();
        app.static_dir("/files", &dir_s, Some("public, max-age=60"))
            .unwrap();
    });

    assert_eq!(get(port, "/items/9", "").2, "item 9");
    let put = raw(
        port,
        "PUT /items/9 HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
    )
    .unwrap();
    assert!(put.starts_with("HTTP/1.1 204"), "{put}");
    assert_eq!(get(port, "/boom", "").0, 500);
    let (status, _, body) = get(port, "/nope", "");
    assert_eq!((status, body.as_str()), (404, "no /nope"));
    let del = raw(
        port,
        "DELETE /items/9 HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
    )
    .unwrap();
    assert!(
        del.starts_with("HTTP/1.1 405") && del.ends_with("global 405"),
        "{del}"
    );

    let (status, head, body) = get(port, "/files/a.txt", "");
    assert_eq!((status, body.as_str()), (200, "static a"));
    assert!(head.contains("cache-control: public, max-age=60"), "{head}");
    let etag = head
        .lines()
        .find_map(|l| l.strip_prefix("etag:"))
        .expect("etag")
        .trim()
        .to_owned();
    assert_eq!(
        get(port, "/files/a.txt", &format!("If-None-Match: {etag}\r\n")).0,
        304
    );
}

#[test]
fn cors_allow_origin_answers_preflight_for_its_origin_only() {
    let mut app = App::new().unwrap();
    app.use_builtin_middleware(middleware::cors_allow_origin("https://app.example").unwrap())
        .unwrap();
    app.get("/api", |_, res| res.set_body("ok").unwrap())
        .unwrap();
    // Middleware runs for routed requests only: without an OPTIONS route on
    // the path, CWIST answers the preflight with 405 before the chain runs.
    app.route_with(
        Method::Options,
        "/api",
        EndpointOpts::DEFAULT,
        None,
        |_, res| res.set_status(204),
    )
    .unwrap();
    let ok = String::from_utf8(
        app.dispatch(
            b"OPTIONS /api HTTP/1.1\r\nHost: x\r\nOrigin: https://app.example\r\n\
                       Access-Control-Request-Method: GET\r\n\r\n",
        )
        .unwrap(),
    )
    .unwrap();
    assert!(ok.starts_with("HTTP/1.1 204"), "{ok}");
    assert!(
        ok.contains("Access-Control-Allow-Origin: https://app.example"),
        "{ok}"
    );
    let other = String::from_utf8(
        app.dispatch(b"GET /api HTTP/1.1\r\nHost: x\r\nOrigin: https://evil.example\r\n\r\n")
            .unwrap(),
    )
    .unwrap();
    assert!(!other.contains("Access-Control-Allow-Origin"), "{other}");
    assert!(middleware::cors_allow_origin("a\0b").is_err());
}

#[test]
fn sqlite_parameters_are_bound_not_parsed() {
    let db = cwist::Db::open(":memory:").unwrap();
    db.exec("CREATE TABLE users(id INTEGER PRIMARY KEY, name TEXT, score REAL, avatar BLOB)")
        .unwrap();
    let evil = "Robert'); DROP TABLE users;--";
    let n = db
        .exec_params(
            "INSERT INTO users(name, score, avatar) VALUES (?, ?, ?)",
            &[evil.into(), 1.5.into(), vec![0u8, 1, 2].into()],
        )
        .unwrap();
    assert_eq!(n, 1);
    db.exec_params(
        "INSERT INTO users(name, score, avatar) VALUES (?, ?, ?)",
        &[Value::from("b"), Value::Null, Value::Null],
    )
    .unwrap();
    let rows = db
        .query_params(
            "SELECT id, name, score, avatar FROM users WHERE name = ?",
            &[evil.into()],
        )
        .unwrap();
    assert_eq!(rows.len(), 1);
    assert_eq!(rows[0].get("name"), Some(&Value::Text(evil.to_owned())));
    assert_eq!(rows[0].get("score"), Some(&Value::Real(1.5)));
    assert_eq!(rows[0].get("avatar"), Some(&Value::Blob(vec![0, 1, 2])));
    assert_eq!(rows[0].get("id"), Some(&Value::Integer(1)));
    assert_eq!(
        db.query_params("SELECT count(*) AS n FROM users", &[])
            .unwrap()[0]
            .get("n"),
        Some(&Value::Integer(2))
    );
    // Placeholder count must match.
    assert!(db
        .exec_params("INSERT INTO users(name) VALUES (?)", &[])
        .is_err());
    assert!(db
        .query_params("SELECT * FROM nope WHERE x = ?", &[1i64.into()])
        .is_err());
}
