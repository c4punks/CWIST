//! Work package 4: socket-level TLS (`TlsContext`, `TlsConnection`) with
//! HTTP/1.1 and HTTP/2 on caller-owned sockets, and HTTP/2 push.
//!
//! One test stops an `App` that used the HTTPS pool first: standalone TLS
//! writes keep working in a process where such a server has shut down.

use cwist::socket::{self, TlsContext, TlsOptions, TlsProtocol};
use cwist::{App, HttpClient, Method, OwnedResponse};
use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream};
use std::os::fd::OwnedFd;
use std::path::PathBuf;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{mpsc, Mutex, MutexGuard};
use std::thread;
use std::time::{Duration, Instant};

fn repo_file(path: &str) -> String {
    PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .join("../../..")
        .join(path)
        .to_str()
        .unwrap()
        .to_owned()
}

fn cert() -> String {
    repo_file("example/othello-web/server.crt")
}

fn key() -> String {
    repo_file("example/othello-web/server.key")
}

fn text(res: &OwnedResponse) -> String {
    String::from_utf8_lossy(res.body()).into_owned()
}

/// An HTTPS client that trusts the test certificate (CN=localhost).
fn tls_client() -> HttpClient {
    let mut client = HttpClient::new().unwrap();
    client.set_ca_bundle(Some(&cert())).unwrap();
    client.set_timeout(Duration::from_secs(10));
    client
}

/// One test stops a server, which cancels the TLS writes in progress at
/// that moment, so the tests run one at a time.
fn serial() -> MutexGuard<'static, ()> {
    static SERIAL: Mutex<()> = Mutex::new(());
    SERIAL.lock().unwrap_or_else(|p| p.into_inner())
}

#[test]
fn tls_writes_work_after_an_app_has_stopped() {
    let _serial = serial();
    // An app that serves cleartext HTTP/2 runs the HTTPS pool; stop it.
    let port = TcpListener::bind("127.0.0.1:0")
        .unwrap()
        .local_addr()
        .unwrap()
        .port();
    let (tx, rx) = mpsc::channel();
    thread::spawn(move || {
        let mut app = App::new().unwrap();
        app.use_http2(true).unwrap();
        app.get("/ping", |_, res| res.set_body("pong").unwrap())
            .unwrap();
        let _ = tx.send(app.listen(port));
    });
    let deadline = Instant::now() + Duration::from_secs(10);
    loop {
        if let Ok(mut s) = TcpStream::connect(("127.0.0.1", port)) {
            let _ = s.set_read_timeout(Some(Duration::from_secs(2)));
            let _ = s.write_all(b"GET /ping HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
            let mut out = String::new();
            let _ = s.read_to_string(&mut out);
            if out.ends_with("pong") {
                break;
            }
        }
        assert!(Instant::now() < deadline, "the app did not start");
        thread::sleep(Duration::from_millis(20));
    }
    cwist::shutdown();
    rx.recv_timeout(Duration::from_secs(15))
        .expect("listen did not return")
        .expect("listen failed");

    // A standalone TLS exchange in the same process.
    let ctx = TlsContext::new(&cert(), &key()).unwrap();
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    thread::scope(|scope| {
        let ctx = &ctx;
        let server = scope.spawn(move || {
            let (stream, _) = listener.accept().unwrap();
            let mut conn = ctx.accept(OwnedFd::from(stream)).unwrap();
            let req = conn.receive_request().expect("request");
            let mut res = OwnedResponse::new().unwrap();
            res.set_body(format!("after stop {}", req.path().unwrap_or("")))
                .unwrap();
            conn.send_response(&mut res)
        });
        let client = tls_client();
        let res = client
            .request(
                Method::Get,
                &format!("https://localhost:{port}/x"),
                None,
                None,
            )
            .unwrap();
        assert_eq!((res.status(), text(&res).as_str()), (200, "after stop /x"));
        server.join().unwrap().unwrap();
    });
}

#[test]
fn tls_context_serves_http1_on_a_caller_owned_socket() {
    let _serial = serial();
    let ctx = TlsContext::new(&cert(), &key()).unwrap();
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    assert!(socket::tls_idle_timeout() > Duration::ZERO);
    assert!(socket::pending_tls_handshakes() >= 0);

    thread::scope(|scope| {
        let ctx = &ctx;
        let server = scope.spawn(move || {
            // First connection: not TLS at all, so the handshake fails and
            // the socket is closed by the binding.
            let (plain, _) = listener.accept().unwrap();
            assert!(ctx.accept(OwnedFd::from(plain)).is_err());

            // Second connection: two keep-alive requests, GET then HEAD.
            let (stream, _) = listener.accept().unwrap();
            let mut conn = ctx.accept(OwnedFd::from(stream)).unwrap();
            assert_eq!(conn.protocol(), TlsProtocol::Http11);
            assert!(!conn.uses_http2());
            let mut served = Vec::new();
            while let Some(req) = conn.receive_request() {
                served.push(format!("{:?} {}", req.method(), req.path().unwrap_or("")));
                let mut res = OwnedResponse::new().unwrap();
                res.add_header("Content-Type", "text/plain").unwrap();
                res.set_body("over tls").unwrap();
                if req.method() == Method::Head {
                    conn.send_response_head(&mut res).unwrap();
                } else {
                    conn.send_response(&mut res).unwrap();
                }
                if served.len() == 2 {
                    break;
                }
            }
            let _ = conn.is_idle();
            served
        });

        let mut garbage = TcpStream::connect(("127.0.0.1", port)).unwrap();
        garbage
            .write_all(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
            .unwrap();
        let mut sink = Vec::new();
        let _ = garbage.read_to_end(&mut sink);

        let client = tls_client();
        let url = format!("https://localhost:{port}/secure");
        let res = client.request(Method::Get, &url, None, None).unwrap();
        assert_eq!((res.status(), text(&res).as_str()), (200, "over tls"));
        let res = client.request(Method::Head, &url, None, None).unwrap();
        assert_eq!(res.status(), 200);
        assert!(res.body().is_empty());
        assert_eq!(res.header("content-length"), Some("8"));
        assert_eq!(server.join().unwrap(), ["Get /secure", "Head /secure"]);
    });

    // Reloading keeps the context usable; a bad pair is refused.
    ctx.reload(&cert(), &key()).unwrap();
    assert!(ctx.reload("/definitely/missing.pem", &key()).is_err());
    assert!(ctx.reload("a\0b", &key()).is_err());
    assert!(TlsContext::new("/definitely/missing.pem", &key()).is_err());
}

#[test]
fn tls_context_serves_http2_with_a_borrowed_handler() {
    let _serial = serial();
    let options = TlsOptions {
        http2: true,
        http3: false,
    };
    let ctx = TlsContext::with_options(&cert(), &key(), options).unwrap();
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    let hits = AtomicUsize::new(0);
    let pushes = Mutex::new(Vec::new());

    thread::scope(|scope| {
        let (ctx, hits, pushes) = (&ctx, &hits, &pushes);
        let server = scope.spawn(move || {
            let (stream, _) = listener.accept().unwrap();
            let mut conn = ctx.accept(OwnedFd::from(stream)).unwrap();
            let protocol = conn.protocol();
            if conn.uses_http2() {
                // The handler borrows from this stack frame.
                conn.serve_http2(|req, res| {
                    hits.fetch_add(1, Ordering::SeqCst);
                    if req.path() == Some("/panic") {
                        panic!("http2 handler");
                    }
                    pushes.lock().unwrap().push(
                        req.http2_push("/pushed.css", Some("text/css"), b"body{}")
                            .is_ok(),
                    );
                    res.set_body(format!("h2 {}", req.path().unwrap_or("")))
                        .unwrap();
                })
                .unwrap();
            }
            protocol
        });

        let client = tls_client();
        let base = format!("https://localhost:{port}");
        let res = client
            .request(Method::Get, &format!("{base}/a"), None, None)
            .unwrap();
        assert_eq!((res.status(), text(&res).as_str()), (200, "h2 /a"));
        let res = client
            .request(Method::Get, &format!("{base}/panic"), None, None)
            .unwrap();
        assert_eq!(res.status(), 500);
        let res = client
            .request(Method::Get, &format!("{base}/b"), None, None)
            .unwrap();
        assert_eq!(text(&res), "h2 /b");
        // Closing the client ends the connection and so the serve call.
        drop(client);
        assert_eq!(server.join().unwrap(), TlsProtocol::Http2);
    });
    assert_eq!(hits.load(Ordering::SeqCst), 3);
    // Push was attempted from both successful handlers without a crash;
    // whether it is accepted depends on the client's SETTINGS.
    assert_eq!(pushes.lock().unwrap().len(), 2);
}
