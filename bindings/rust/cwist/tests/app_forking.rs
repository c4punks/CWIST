//! `App::listen_forking` (`cwist_app_listen`) with one worker, which serves
//! in the calling process. It has its own test binary because it sets
//! `CWIST_WORKERS` before any other thread reads the environment.

use cwist::App;
use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::mpsc;
use std::thread;
use std::time::{Duration, Instant};

fn raw_get(port: u16, path: &str) -> String {
    let Ok(mut stream) = TcpStream::connect(("127.0.0.1", port)) else {
        return String::new();
    };
    let _ = stream.set_read_timeout(Some(Duration::from_secs(5)));
    let _ = write!(
        stream,
        "GET {path} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
    );
    let mut out = String::new();
    let _ = stream.read_to_string(&mut out);
    out
}

#[test]
fn listen_with_environment_configuration_and_one_worker() {
    // This is the only test in the binary, so no other thread is reading
    // the environment while it is changed.
    std::env::set_var("CWIST_WORKERS", "1");
    std::env::set_var("CWIST_PROFILE", "lowmem");
    // SAFETY: as above, nothing else touches the environment.
    unsafe { cwist::apply_profile() };
    assert_eq!(std::env::var("CWIST_WORKERS").as_deref(), Ok("1"));
    // SAFETY: only this test changes the drain timeout; no server runs yet.
    unsafe { cwist_sys::g_cwist_drain_timeout_sec = 0 };

    let port = TcpListener::bind("127.0.0.1:0")
        .unwrap()
        .local_addr()
        .unwrap()
        .port();
    let (tx, rx) = mpsc::channel();
    thread::spawn(move || {
        let mut app = App::new().expect("app");
        app.get("/ping", |_, res| res.set_body("pong").unwrap())
            .unwrap();
        // SAFETY: CWIST_WORKERS=1, so the call does not fork.
        let _ = tx.send(unsafe { app.listen_forking(port) });
    });
    let deadline = Instant::now() + Duration::from_secs(10);
    let mut up = false;
    while Instant::now() < deadline && !up {
        up = raw_get(port, "/ping").contains("pong");
        if !up {
            thread::sleep(Duration::from_millis(25));
        }
    }
    assert!(up, "server did not come up");
    cwist::shutdown();
    rx.recv_timeout(Duration::from_secs(15))
        .expect("listen did not return")
        .expect("listen failed");
}
