//! Work package 4: the reverse proxy, over real loopback sockets.
//!
//! `Proxy::listen` serves through `cwist_app_listen`, which forks one
//! worker per core by default. This binary holds a single test that sets
//! `CWIST_WORKERS=1` before anything else runs, so nothing forks.

use cwist::proxy::Proxy;
use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream, UdpSocket};
use std::sync::mpsc;
use std::thread;
use std::time::{Duration, Instant};

fn free_port() -> u16 {
    TcpListener::bind("127.0.0.1:0")
        .unwrap()
        .local_addr()
        .unwrap()
        .port()
}

/// A minimal HTTP/1.1 upstream: answers every request with its request
/// line and `Host` header, then closes.
fn upstream() -> u16 {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    thread::spawn(move || {
        for stream in listener.incoming() {
            let Ok(mut stream) = stream else { continue };
            thread::spawn(move || {
                let _ = stream.set_read_timeout(Some(Duration::from_secs(5)));
                let mut head = Vec::new();
                let mut byte = [0u8; 1];
                while !head.ends_with(b"\r\n\r\n") {
                    match stream.read(&mut byte) {
                        Ok(1) => head.push(byte[0]),
                        _ => return,
                    }
                }
                let head = String::from_utf8_lossy(&head).into_owned();
                let line = head.lines().next().unwrap_or("").to_owned();
                let host = head
                    .lines()
                    .find_map(|l| {
                        l.strip_prefix("Host: ")
                            .or_else(|| l.strip_prefix("host: "))
                    })
                    .unwrap_or("")
                    .to_owned();
                let body = format!("{line}|{host}");
                let _ = write!(
                    stream,
                    "HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
                    body.len()
                );
            });
        }
    });
    port
}

/// A UDP upstream that answers every datagram with `re:` + payload.
fn udp_upstream() -> u16 {
    let socket = UdpSocket::bind("127.0.0.1:0").unwrap();
    let port = socket.local_addr().unwrap().port();
    thread::spawn(move || {
        let mut buf = [0u8; 1500];
        while let Ok((n, from)) = socket.recv_from(&mut buf) {
            let mut reply = b"re:".to_vec();
            reply.extend_from_slice(&buf[..n]);
            let _ = socket.send_to(&reply, from);
        }
    });
    port
}

fn get(port: u16, path: &str, host: &str) -> Option<(u16, String)> {
    let mut s = TcpStream::connect(("127.0.0.1", port)).ok()?;
    s.set_read_timeout(Some(Duration::from_secs(5))).ok()?;
    write!(
        s,
        "GET {path} HTTP/1.1\r\nHost: {host}\r\nConnection: close\r\n\r\n"
    )
    .ok()?;
    let mut out = String::new();
    let _ = s.read_to_string(&mut out);
    let status = out.get(9..12)?.parse().ok()?;
    let body = out.split_once("\r\n\r\n").map_or("", |(_, b)| b).to_owned();
    Some((status, body))
}

#[test]
fn proxy_forwards_http_tcp_and_udp() {
    // Before any other thread exists in this process.
    std::env::set_var("CWIST_WORKERS", "1");
    // SAFETY: no server is running; this only shortens the drain at exit.
    unsafe { cwist_sys::g_cwist_drain_timeout_sec = 0 };

    let up = upstream();
    let udp_up = udp_upstream();
    let (forward, named, tcp, udp) = (free_port(), free_port(), free_port(), free_port());

    let mut proxy = Proxy::new().unwrap();
    // The configuration is process-wide: one Proxy at a time.
    assert!(Proxy::new().is_err());
    proxy.set_http2(true);
    proxy.set_http3(false);
    proxy.set_http_auto_promote(false);
    proxy.set_preserve_host(false);
    proxy.set_connect_timeout(Duration::from_secs(2));
    proxy.set_timeout(Duration::from_secs(5));
    proxy.set_max_response_bytes(1 << 20);
    proxy.set_workers(2);
    proxy.set_tls_auto_promote(false);
    proxy.set_upstream_ca(None).unwrap();
    assert!(proxy.set_upstream_ca(Some("a\0b")).is_err());
    assert!(proxy.set_tls("a\0b", "key.pem").is_err());

    proxy.port_forward(forward, up).unwrap();
    let origin = format!("http://localhost:{named}");
    let target = format!("127.0.0.1:{up}");
    proxy.route(&origin, "/api", &target, "/v1").unwrap();
    // A duplicate rule, a target with a path and an interior NUL fail.
    assert!(proxy.route(&origin, "/api", &target, "/v1").is_err());
    assert!(proxy
        .route(&origin, "/x", "http://127.0.0.1:1/path", "/")
        .is_err());
    assert!(proxy.route("http://a\0b", "/", &target, "/").is_err());
    proxy.tcp_forward(tcp, "127.0.0.1", up).unwrap();
    assert!(proxy.tcp_forward(tcp, "127.0.0.1", up).is_err());
    assert!(proxy.tcp_forward(free_port(), "a\0b", up).is_err());
    proxy.udp_forward(udp, "127.0.0.1", udp_up).unwrap();
    assert!(proxy.udp_forward(free_port(), "a\0b", udp_up).is_err());

    let (tx, rx) = mpsc::channel();
    thread::spawn(move || {
        // SAFETY: CWIST_WORKERS=1 is set, so the proxy does not fork.
        let _ = tx.send(unsafe { proxy.listen() });
    });

    // Port forward: any Host, the path unchanged.
    let deadline = Instant::now() + Duration::from_secs(10);
    let (status, body) = loop {
        if let Some(answer) = get(forward, "/hello?x=1", "whatever") {
            if answer.0 == 200 {
                break answer;
            }
        }
        assert!(Instant::now() < deadline, "proxy did not come up");
        thread::sleep(Duration::from_millis(25));
    };
    assert_eq!(status, 200);
    assert!(body.starts_with("GET /hello?x=1 HTTP/1.1|"), "{body}");

    // Named origin: the route prefix is rewritten, the upstream sees the
    // target authority, and other hosts or paths are refused.
    let host = format!("localhost:{named}");
    let (status, body) = get(named, "/api/users?id=7", &host).unwrap();
    assert_eq!(status, 200);
    assert_eq!(body, format!("GET /v1/users?id=7 HTTP/1.1|127.0.0.1:{up}"));
    assert_eq!(get(named, "/other", &host).unwrap().0, 404);
    assert_eq!(get(named, "/api/users", "elsewhere.test").unwrap().0, 421);

    // Raw TCP relay: bytes pass through unchanged.
    let (status, body) = get(tcp, "/raw", "kept.test").unwrap();
    assert_eq!(status, 200);
    assert_eq!(body, "GET /raw HTTP/1.1|kept.test");

    // UDP relay with the datagram boundary preserved.
    let client = UdpSocket::bind("127.0.0.1:0").unwrap();
    client
        .set_read_timeout(Some(Duration::from_secs(5)))
        .unwrap();
    client.send_to(b"ping", ("127.0.0.1", udp)).unwrap();
    let mut buf = [0u8; 64];
    let (n, _) = client.recv_from(&mut buf).unwrap();
    assert_eq!(&buf[..n], b"re:ping");

    cwist::shutdown();
    rx.recv_timeout(Duration::from_secs(20))
        .expect("proxy did not stop")
        .unwrap();

    // The configuration was released with the proxy: a new one starts
    // empty, and has nothing to serve.
    let empty = Proxy::new().unwrap();
    // SAFETY: nothing is registered, so nothing is served or forked.
    assert!(unsafe { empty.listen() }.is_err());
    drop(Proxy::new().unwrap());
}
