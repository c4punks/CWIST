//! Work package 2 (App) over real loopback sockets: multiport serving with
//! a per-port sub-application, the context-free and option-carrying
//! WebSocket registrations, and the per-IP rate limiter.
//!
//! CWIST's server and shutdown state are process-wide, so the tests run one
//! at a time under `SERIAL`.

use cwist::{middleware, App, EndpointOpts, Error, Message, Method, WebSocket};
use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::{mpsc, Mutex, MutexGuard};
use std::thread;
use std::time::{Duration, Instant};

static SERIAL: Mutex<()> = Mutex::new(());

fn serial() -> MutexGuard<'static, ()> {
    let guard = SERIAL.lock().unwrap_or_else(|p| p.into_inner());
    // SAFETY: only these tests touch the drain timeout; they hold SERIAL and
    // no server is running between tests.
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

fn body(response: &str) -> &str {
    response.split_once("\r\n\r\n").map_or("", |(_, b)| b)
}

/// Runs `listen` on a new thread with a `/ping` route and waits until the
/// port answers.
fn serve<S, L>(port: u16, setup: S, listen: L) -> mpsc::Receiver<Result<(), Error>>
where
    S: FnOnce(&mut App) + Send + 'static,
    L: FnOnce(App) -> Result<(), Error> + Send + 'static,
{
    let (tx, rx) = mpsc::channel();
    thread::spawn(move || {
        let mut app = App::new().expect("app");
        app.get("/ping", |_, res| res.set_body("pong").unwrap())
            .unwrap();
        setup(&mut app);
        let _ = tx.send(listen(app));
    });
    let deadline = Instant::now() + Duration::from_secs(10);
    while Instant::now() < deadline {
        if raw_get(port, "/ping").contains("pong") {
            return rx;
        }
        thread::sleep(Duration::from_millis(25));
    }
    panic!("server did not come up");
}

fn stop(rx: mpsc::Receiver<Result<(), Error>>) {
    cwist::shutdown();
    rx.recv_timeout(Duration::from_secs(15))
        .expect("listen did not return")
        .expect("listen failed");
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

/// Upgrades to a WebSocket, sends one text frame and returns the reply.
fn ws_round_trip(port: u16, path: &str, text: &str) -> String {
    let mut s = TcpStream::connect(("127.0.0.1", port)).unwrap();
    s.set_read_timeout(Some(Duration::from_secs(5))).unwrap();
    write!(
        s,
        "GET {path} HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\
         Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n"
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
    s.write_all(&masked(0x81, text.as_bytes())).unwrap();
    let (opcode, payload) = read_frame(&mut s);
    assert_eq!(opcode, 0x81);
    s.write_all(&masked(0x88, &[0x03, 0xE8])).unwrap();
    assert_eq!(read_frame(&mut s).0, 0x88);
    String::from_utf8(payload).unwrap()
}

fn echo_upper(ws: &mut WebSocket<'_>) {
    while let Some(msg) = ws.recv() {
        if let Message::Text(t) = msg {
            ws.send_text(&t.to_uppercase()).unwrap();
        }
    }
}

#[test]
fn multiport_serves_the_root_and_a_tuned_sub_app() {
    let _serial = serial();
    let (public, extra, plain) = (free_port(), free_port(), free_port());
    let rx = serve(
        public,
        move |app| {
            app.get("/who", |_, res| res.set_body("root").unwrap())
                .unwrap();
            {
                let mut sub = app.multiport_app(extra).expect("sub-app");
                sub.set_max_memspace(1 << 20);
                sub.get("/who", |_, res| res.set_body("sub").unwrap())
                    .unwrap();
                sub.get("/sub-only", |_, res| res.set_body("here").unwrap())
                    .unwrap();
            }
            // The same port returns the same sub-app.
            assert!(app.multiport_app(extra).is_some());
            assert!(app.multiport_app(0).is_none());
        },
        move |app| app.listen_multiport(public, &[extra, plain]),
    );
    assert_eq!(body(&raw_get(public, "/who")), "root");
    assert_eq!(body(&raw_get(extra, "/who")), "sub");
    assert_eq!(body(&raw_get(extra, "/sub-only")), "here");
    assert_eq!(status(&raw_get(public, "/sub-only")), 404);
    // A port without a detached sub-app serves the root's routes.
    assert_eq!(body(&raw_get(plain, "/who")), "root");
    stop(rx);

    // More ports than a descriptor holds: refused before anything binds.
    let app = App::new().unwrap();
    let too_many: Vec<u16> = (0..65).map(|i| 20000 + i).collect();
    assert!(matches!(
        app.listen_multiport(free_port(), &too_many),
        Err(Error::Listen { .. })
    ));
}

#[test]
fn websocket_registrations_with_and_without_context() {
    let _serial = serial();
    let port = free_port();
    let rx = serve(
        port,
        |app| {
            app.websocket_fn("/ws-fn", echo_upper).unwrap();
            app.websocket_fn_opt("/ws-fn-opt", EndpointOpts::DEFAULT, |ws| {
                while let Some(msg) = ws.recv() {
                    if let Message::Text(t) = msg {
                        ws.send_text(&format!("opt:{t}")).unwrap();
                    }
                }
            })
            .unwrap();
            let prefix = String::from("ctx:");
            app.websocket_opt("/ws-opt", EndpointOpts::DEFAULT, move |ws| {
                while let Some(msg) = ws.recv() {
                    if let Message::Text(t) = msg {
                        ws.send_text(&format!("{prefix}{t}")).unwrap();
                    }
                }
            })
            .unwrap();
            app.websocket_fn("/ws-panics", |_| panic!("websocket handler failure"))
                .unwrap();
            assert!(matches!(
                app.websocket_fn("/nul\0", echo_upper),
                Err(Error::InteriorNul(_))
            ));
        },
        move |app| app.listen(port),
    );
    assert_eq!(ws_round_trip(port, "/ws-fn", "hello"), "HELLO");
    assert_eq!(ws_round_trip(port, "/ws-fn-opt", "hello"), "opt:hello");
    assert_eq!(ws_round_trip(port, "/ws-opt", "hello"), "ctx:hello");

    // A panicking handler closes that connection; the server keeps serving.
    let mut s = TcpStream::connect(("127.0.0.1", port)).unwrap();
    s.set_read_timeout(Some(Duration::from_secs(5))).unwrap();
    s.write_all(
        b"GET /ws-panics HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\
          Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n",
    )
    .unwrap();
    let mut rest = Vec::new();
    let _ = s.read_to_end(&mut rest);
    assert_eq!(ws_round_trip(port, "/ws-fn", "again"), "AGAIN");
    stop(rx);
}

#[test]
fn rate_limit_counts_per_ip_and_resets() {
    let _serial = serial();
    let port = free_port();
    middleware::rate_limit_reset();
    let rx = serve(
        port,
        |app| {
            app.use_builtin_middleware(middleware::rate_limit_ip(3))
                .unwrap();
            app.route_fn(Method::Get, "/limited", |_, res| {
                res.set_body("ok").unwrap()
            })
            .unwrap();
        },
        move |app| app.listen(port),
    );
    // The readiness probe used part of the budget; start a new window.
    middleware::rate_limit_reset();
    for _ in 0..3 {
        assert_eq!(status(&raw_get(port, "/limited")), 200);
    }
    assert_eq!(status(&raw_get(port, "/limited")), 429);
    middleware::rate_limit_reset();
    assert_eq!(status(&raw_get(port, "/limited")), 200);
    middleware::rate_limit_reset();
    stop(rx);
}

#[test]
fn shutdown_handlers_install_and_restore() {
    let _serial = serial();
    cwist::install_shutdown_handlers();
    cwist::install_shutdown_handlers();
    cwist::restore_shutdown_handlers();
    cwist::restore_shutdown_handlers();
    // The handlers are back to the defaults and a server still runs.
    let port = free_port();
    let rx = serve(port, |_| {}, move |app| app.listen(port));
    stop(rx);
}
