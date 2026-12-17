//! Work package 1 (HTTP core) over real loopback sockets: live SSE streams,
//! streaming producers on the wire, the peer address, deferred responses,
//! and the socket-level helpers.
//!
//! CWIST's server and shutdown state are process-wide, so the tests that
//! listen run one at a time under `SERIAL`.

use cwist::socket::{self, ReceiveError, RequestReader};
use cwist::{App, AsyncResponse, ConnectionStats, Error, OwnedResponse, SseEvent, SseStream};
use std::io::{BufRead, BufReader, Read, Write};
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

fn serve<F>(port: u16, setup: F) -> mpsc::Receiver<Result<(), Error>>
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

fn connect(port: u16, path: &str) -> Option<TcpStream> {
    let mut stream = TcpStream::connect(("127.0.0.1", port)).ok()?;
    stream.set_read_timeout(Some(Duration::from_secs(5))).ok()?;
    write!(
        stream,
        "GET {path} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
    )
    .ok()?;
    Some(stream)
}

fn raw_get(port: u16, path: &str) -> String {
    let Some(mut stream) = connect(port, path) else {
        return String::new();
    };
    let mut out = String::new();
    let _ = stream.read_to_string(&mut out);
    out
}

#[test]
fn a_live_sse_stream_outlives_its_handler() {
    let _serial = serial();
    let port = free_port();
    let (stream_tx, stream_rx) = mpsc::channel::<SseStream>();
    let stream_tx = Mutex::new(stream_tx);
    let rx = serve(port, move |app| {
        app.get("/events", move |req, _res| {
            let stream = SseStream::open(req).expect("stream");
            // A second open on the same request is refused.
            assert!(SseStream::open(req).is_none());
            stream.send(&SseEvent::data("from handler")).unwrap();
            stream_tx.lock().unwrap().send(stream).unwrap();
        })
        .unwrap();
    });

    let client = connect(port, "/events").unwrap();
    let mut reader = BufReader::new(client);
    let stream = stream_rx.recv_timeout(Duration::from_secs(5)).unwrap();
    // The handler has returned; the stream is used from this thread.
    stream.comment("keep-alive").unwrap();
    stream.send(&SseEvent::named("tick", "1")).unwrap();
    stream
        .send_fields(Some("done"), Some("9"), Some(250), "bye")
        .unwrap();
    assert_eq!(
        stream.comment("a\0"),
        Err(Error::InteriorNul("SSE comment"))
    );
    stream.close();

    let mut text = String::new();
    reader.read_to_string(&mut text).unwrap();
    assert!(text.starts_with("HTTP/1.1 200 OK\r\n"), "{text}");
    assert!(text.contains("Content-Type: text/event-stream"), "{text}");
    let events = text.split_once("\r\n\r\n").unwrap().1;
    assert_eq!(
        events,
        "data: from handler\n\n: keep-alive\n\nevent: tick\ndata: 1\n\n\
id: 9\nevent: done\nretry: 250\ndata: bye\n\n"
    );
    stop(rx);
}

#[test]
fn sending_on_a_stream_whose_peer_left_fails() {
    let _serial = serial();
    let port = free_port();
    let (stream_tx, stream_rx) = mpsc::channel::<SseStream>();
    let stream_tx = Mutex::new(stream_tx);
    let rx = serve(port, move |app| {
        app.get("/events", move |req, _res| {
            stream_tx
                .lock()
                .unwrap()
                .send(SseStream::open(req).unwrap())
                .unwrap();
        })
        .unwrap();
    });
    let client = connect(port, "/events").unwrap();
    let stream = stream_rx.recv_timeout(Duration::from_secs(5)).unwrap();
    drop(client);
    let deadline = Instant::now() + Duration::from_secs(5);
    let mut failed = false;
    while Instant::now() < deadline && !failed {
        failed = stream.send(&SseEvent::data("x")).is_err();
        thread::sleep(Duration::from_millis(10));
    }
    assert!(failed, "a send to a closed peer kept succeeding");
    // Once closed, it stays closed.
    assert!(stream.comment("late").is_err());
    drop(stream);
    stop(rx);
}

#[test]
fn a_streaming_producer_delivers_chunks_while_the_handler_runs() {
    let _serial = serial();
    let port = free_port();
    let (go_tx, go_rx) = mpsc::channel::<()>();
    let go_rx = Mutex::new(go_rx);
    let rx = serve(port, move |app| {
        app.get("/stream", move |_, res| {
            res.add_header("X-Before", "yes").unwrap();
            res.stream_begin().unwrap();
            res.stream_write(b"first").unwrap();
            // Wait until the client has seen the first chunk.
            go_rx
                .lock()
                .unwrap()
                .recv_timeout(Duration::from_secs(5))
                .unwrap();
            res.stream_write(b"second").unwrap();
            res.stream_end().unwrap();
        })
        .unwrap();
        app.get("/ip", |req, res| {
            res.set_body(req.client_ip().unwrap_or_default()).unwrap();
        })
        .unwrap();
    });

    let mut reader = BufReader::new(connect(port, "/stream").unwrap());
    let mut line = String::new();
    let mut head = String::new();
    while reader.read_line(&mut line).unwrap() > 0 && line != "\r\n" {
        head.push_str(&line);
        line.clear();
    }
    assert!(head.contains("Transfer-Encoding: chunked"), "{head}");
    assert!(head.contains("X-Before: yes"), "{head}");
    let mut chunk = [0u8; 10];
    reader.read_exact(&mut chunk).unwrap();
    assert_eq!(&chunk, b"5\r\nfirst\r\n");
    go_tx.send(()).unwrap();
    let mut rest = String::new();
    reader.read_to_string(&mut rest).unwrap();
    assert_eq!(rest, "6\r\nsecond\r\n0\r\n\r\n");

    let ip = raw_get(port, "/ip");
    assert!(ip.ends_with("127.0.0.1"), "{ip}");
    stop(rx);
}

#[test]
fn a_producer_can_wait_for_the_dispatch_handoff() {
    let _serial = serial();
    let port = free_port();
    let rx = serve(port, |app| {
        app.get("/later", |req, res| {
            let pending = AsyncResponse::defer(req, res).expect("defer");
            thread::spawn(move || {
                pending.wait_dispatched();
                assert!(pending.respond(200, "text/plain", "after handoff"));
            });
        })
        .unwrap();
    });
    assert!(raw_get(port, "/later").ends_with("after handoff"));
    let stats = ConnectionStats::read();
    assert!(stats.inflight >= 0 && stats.continuations_shed >= 0);
    assert!(!stats.tcp_cork);
    stop(rx);
}

#[test]
fn socket_helpers_serve_one_connection_by_hand() {
    let listener = socket::listen_ipv4("127.0.0.1", 0, 16).unwrap();
    let listener = TcpListener::from(listener);
    let port = listener.local_addr().unwrap().port();
    let server = thread::spawn(move || {
        let (conn, _) = listener.accept().unwrap();
        assert_eq!(socket::peer_ip(&conn).as_deref(), Some("127.0.0.1"));
        let mut reader = RequestReader::new();
        // Two pipelined requests arrive in one write.
        let first = reader.receive(&conn).unwrap();
        assert_eq!(first.path(), Some("/one"));
        assert_eq!(first.body(), b"abc");
        let mut res = OwnedResponse::new().unwrap();
        res.set_body("first").unwrap();
        socket::send_response(&conn, &mut res).unwrap();
        let second = reader.receive(&conn).unwrap();
        assert_eq!(second.path(), Some("/two"));
        let mut head = OwnedResponse::new().unwrap();
        head.set_body("not sent").unwrap();
        socket::send_response_head(&conn, &mut head).unwrap();
        // The peer then sends garbage.
        let err = reader.receive(&conn).err().unwrap();
        assert_eq!(err, ReceiveError::Malformed);
        socket::send_error(&conn, err.status().unwrap(), Some("bad request line")).unwrap();
    });

    let mut client = TcpStream::connect(("127.0.0.1", port)).unwrap();
    client
        .set_read_timeout(Some(Duration::from_secs(5)))
        .unwrap();
    client
        .write_all(
            b"POST /one HTTP/1.1\r\nHost: h\r\nContent-Length: 3\r\n\r\nabc\
HEAD /two HTTP/1.1\r\nHost: h\r\n\r\n",
        )
        .unwrap();
    let mut buf = Vec::new();
    let mut tmp = [0u8; 4096];
    while !String::from_utf8_lossy(&buf).contains("Content-Length: 8") {
        let n = client.read(&mut tmp).unwrap();
        assert!(n > 0, "connection closed early");
        buf.extend_from_slice(&tmp[..n]);
    }
    client.write_all(b"\x01\x02 nonsense\r\n\r\n").unwrap();
    client.read_to_end(&mut buf).unwrap();
    server.join().unwrap();
    let text = String::from_utf8_lossy(&buf);
    assert!(text.starts_with("HTTP/1.1 200 OK"), "{text}");
    assert!(text.contains("first"), "{text}");
    assert!(!text.contains("not sent"), "{text}");
    assert!(text.contains("HTTP/1.1 400"), "{text}");
    assert!(text.ends_with("bad request line"), "{text}");
    assert_eq!(ReceiveError::Eof.status(), None);
}

#[test]
fn listening_sockets_report_errors() {
    assert!(socket::listen_ipv4("not an address", 0, 8).is_err());
    assert!(socket::listen_ipv4("a\0b", 0, 8).is_err());
    let dual = socket::listen_dual("::", 0, 8);
    if let Ok(fd) = dual {
        // Dual stack: an IPv4 client reaches the IPv6 listener.
        let listener = TcpListener::from(fd);
        let port = listener.local_addr().unwrap().port();
        assert!(TcpStream::connect(("127.0.0.1", port)).is_ok());
    }
    assert!(socket::listen_dual("not an address", 0, 8).is_err());
    // A closed peer reads as EOF.
    let listener = TcpListener::from(socket::listen_ipv4("127.0.0.1", 0, 8).unwrap());
    let port = listener.local_addr().unwrap().port();
    drop(TcpStream::connect(("127.0.0.1", port)).unwrap());
    let (conn, _) = listener.accept().unwrap();
    assert_eq!(
        RequestReader::default().receive(&conn).err(),
        Some(ReceiveError::Eof)
    );
}
