//! Work package 3 (Realtime): WebSocket (fragments, sequenced messages,
//! caller-owned upgrades, the handshake as a response, the reactor route),
//! GraphQL execution, graphql-ws subscriptions, WebRTC contexts and
//! LiveMsg, over real sockets.
//!
//! CWIST's server and shutdown state are process-wide, so tests that
//! listen run one at a time under `SERIAL`.

use cwist::socket::RequestReader;
use cwist::{
    graphql_publish, parse_subscription, App, AsyncSend, AsyncWebSocket, DataType, Error,
    EventLoop, EventSource, GraphqlSchema, GraphqlWs, LiveCodec, LiveMessage, LiveMsg, LiveReply,
    Message, OwnedResponse, OwnedWebSocket, ParsedRequest, WebRtc,
};
use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream};
use std::os::unix::net::UnixStream;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{mpsc, Arc, Mutex, MutexGuard};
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

const HANDSHAKE: &str = "Upgrade: websocket\r\nConnection: Upgrade\r\n\
     Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n";
const ACCEPT: &str = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";

fn upgrade_request(path: &str, extra: &str) -> String {
    format!("GET {path} HTTP/1.1\r\nHost: localhost\r\n{HANDSHAKE}{extra}\r\n")
}

/// Reads the response head; returns it as text.
fn read_head(s: &mut impl Read) -> String {
    let mut head = Vec::new();
    let mut b = [0u8; 1];
    while !head.ends_with(b"\r\n\r\n") {
        if s.read(&mut b).unwrap_or(0) == 0 {
            break;
        }
        head.push(b[0]);
    }
    String::from_utf8_lossy(&head).into_owned()
}

/// A masked client frame with the given first byte (FIN and opcode).
fn masked(head0: u8, payload: &[u8]) -> Vec<u8> {
    let mask = [0x37u8, 0xfa, 0x21, 0x3d];
    let mut f = vec![head0];
    if payload.len() < 126 {
        f.push(0x80 | payload.len() as u8);
    } else {
        f.push(0x80 | 126);
        f.extend_from_slice(&(payload.len() as u16).to_be_bytes());
    }
    f.extend_from_slice(&mask);
    f.extend(payload.iter().enumerate().map(|(i, b)| b ^ mask[i % 4]));
    f
}

/// Reads one unmasked server frame: (first byte, payload).
fn read_frame(s: &mut impl Read) -> (u8, Vec<u8>) {
    let mut h = [0u8; 2];
    s.read_exact(&mut h).unwrap();
    let mut len = (h[1] & 0x7f) as usize;
    if len == 126 {
        let mut ext = [0u8; 2];
        s.read_exact(&mut ext).unwrap();
        len = u16::from_be_bytes(ext) as usize;
    }
    let mut p = vec![0u8; len];
    s.read_exact(&mut p).unwrap();
    (h[0], p)
}

fn ws_connect(port: u16, path: &str) -> TcpStream {
    let mut s = TcpStream::connect(("127.0.0.1", port)).unwrap();
    s.set_read_timeout(Some(Duration::from_secs(5))).unwrap();
    s.write_all(upgrade_request(path, "").as_bytes()).unwrap();
    let head = read_head(&mut s);
    assert!(head.starts_with("HTTP/1.1 101"), "{head}");
    s
}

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

fn wait_until(what: &str, mut ready: impl FnMut() -> bool) {
    let deadline = Instant::now() + Duration::from_secs(10);
    while Instant::now() < deadline {
        if ready() {
            return;
        }
        thread::sleep(Duration::from_millis(25));
    }
    panic!("timed out waiting for {what}");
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
    wait_until("the server", || raw_get(port, "/ping").contains("pong"));
    rx
}

fn stop(rx: mpsc::Receiver<Result<(), Error>>) {
    cwist::shutdown();
    rx.recv_timeout(Duration::from_secs(15))
        .expect("listen did not return")
        .expect("listen failed");
}

#[test]
fn blocking_route_fragments_sequenced_messages_and_close() {
    let _serial = serial();
    let port = free_port();
    let rx = serve(port, |app| {
        app.websocket("/ws", |ws| {
            ws.send_text_fragments(&[b"frag", b"", b"mented"]).unwrap();
            ws.send_binary_fragments(&[&[1, 2], &[3]]).unwrap();
            ws.send_binary_fragments(&[]).unwrap();
            ws.send_sequenced(b"0123456789", 4).unwrap();
            assert!(ws.send_sequenced(b"x", 0).is_err());
            // The client echoes the sequenced frames back, out of order.
            let whole = ws.recv_sequenced().expect("sequenced message");
            ws.send_binary(&whole).unwrap();
            ws.close();
            ws.close();
            assert!(ws.send_text("after close").is_err());
        })
        .unwrap();
    });

    let mut s = ws_connect(port, "/ws");
    // Text in three frames: TEXT without FIN, CONTINUATION, CONTINUATION+FIN.
    assert_eq!(read_frame(&mut s), (0x01, b"frag".to_vec()));
    assert_eq!(read_frame(&mut s), (0x00, Vec::new()));
    assert_eq!(read_frame(&mut s), (0x80, b"mented".to_vec()));
    assert_eq!(read_frame(&mut s), (0x02, vec![1, 2]));
    assert_eq!(read_frame(&mut s), (0x80, vec![3]));
    // Zero fragments: one empty message.
    assert_eq!(read_frame(&mut s), (0x82, Vec::new()));
    // Ten bytes in chunks of four: three sequenced binary frames.
    let chunks: Vec<Vec<u8>> = (0..3)
        .map(|_| {
            let (head, payload) = read_frame(&mut s);
            assert_eq!(head, 0x82);
            payload
        })
        .collect();
    assert_eq!(chunks.iter().map(Vec::len).sum::<usize>(), 10 + 3 * 8);
    for chunk in chunks.iter().rev() {
        s.write_all(&masked(0x82, chunk)).unwrap();
    }
    assert_eq!(read_frame(&mut s), (0x82, b"0123456789".to_vec()));
    assert_eq!(read_frame(&mut s).0, 0x88);
    stop(rx);
}

#[test]
fn upgrade_on_a_caller_owned_socket() {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    let server = thread::spawn(move || {
        let mut outcomes = Vec::new();
        for origins in [
            None,
            Some(&["https://good.example"][..]),
            Some(&["https://good.example"][..]),
        ] {
            let (conn, _) = listener.accept().unwrap();
            let mut req = RequestReader::new().receive(&conn).expect("request");
            match OwnedWebSocket::upgrade(&mut req, conn, origins) {
                Ok(mut ws) => {
                    let mut ws = ws.socket();
                    let path = ws.request().and_then(|r| r.path().map(str::to_owned));
                    match ws.recv() {
                        Some(Message::Text(t)) => ws
                            .send_text(&format!("{}:{t}", path.unwrap_or_default()))
                            .unwrap(),
                        other => panic!("unexpected message {other:?}"),
                    }
                    ws.close();
                    outcomes.push(true);
                }
                // Refused: CWIST answered and the socket came back.
                Err(conn) => {
                    drop(conn);
                    outcomes.push(false);
                }
            }
        }
        outcomes
    });

    let mut s = ws_connect(port, "/owned");
    s.write_all(&masked(0x81, b"hi")).unwrap();
    assert_eq!(read_frame(&mut s), (0x81, b"/owned:hi".to_vec()));
    assert_eq!(read_frame(&mut s).0, 0x88);

    let mut s = TcpStream::connect(("127.0.0.1", port)).unwrap();
    s.set_read_timeout(Some(Duration::from_secs(5))).unwrap();
    s.write_all(upgrade_request("/listed", "Origin: https://good.example\r\n").as_bytes())
        .unwrap();
    assert!(read_head(&mut s).starts_with("HTTP/1.1 101"));
    s.write_all(&masked(0x81, b"ok")).unwrap();
    assert_eq!(read_frame(&mut s), (0x81, b"/listed:ok".to_vec()));

    let mut s = TcpStream::connect(("127.0.0.1", port)).unwrap();
    s.set_read_timeout(Some(Duration::from_secs(5))).unwrap();
    s.write_all(upgrade_request("/listed", "Origin: https://evil.example\r\n").as_bytes())
        .unwrap();
    assert!(read_head(&mut s).starts_with("HTTP/1.1 403"));

    assert_eq!(server.join().unwrap(), [true, true, false]);
}

#[test]
fn the_handshake_as_a_plain_response() {
    let req = ParsedRequest::parse(upgrade_request("/ws", "").as_bytes()).unwrap();
    let mut res = OwnedResponse::new().unwrap();
    assert!(res.websocket_accept(&req, None));
    assert_eq!(res.status(), 101);
    assert_eq!(res.header("Sec-WebSocket-Accept"), Some(ACCEPT));

    let foreign =
        ParsedRequest::parse(upgrade_request("/ws", "Origin: https://evil.example\r\n").as_bytes())
            .unwrap();
    let mut res = OwnedResponse::new().unwrap();
    assert!(!res.websocket_accept(&foreign, None));
    assert_eq!(res.status(), 403);
    let mut res = OwnedResponse::new().unwrap();
    assert!(res.websocket_accept(&foreign, Some(&["https://evil.example"])));
    let mut res = OwnedResponse::new().unwrap();
    assert!(res.websocket_accept(&foreign, Some(&["*"])));
    // An empty list rejects everything; a NUL in an entry is refused.
    let mut res = OwnedResponse::new().unwrap();
    assert!(!res.websocket_accept(&req, Some(&[])));
    let mut res = OwnedResponse::new().unwrap();
    assert!(!res.websocket_accept(&req, Some(&["bad\0origin"])));

    let plain = ParsedRequest::parse(b"GET /ws HTTP/1.1\r\nHost: localhost\r\n\r\n").unwrap();
    let mut res = OwnedResponse::new().unwrap();
    assert!(!res.websocket_accept(&plain, None));
}

#[test]
fn reactor_route_delivers_messages_to_a_closure() {
    let _serial = serial();
    let port = free_port();
    let seen = Arc::new(AtomicUsize::new(0));
    let counter = seen.clone();
    let rx = serve(port, move |app| {
        app.websocket_async("/async", move |ws, message| {
            let n = counter.fetch_add(1, Ordering::SeqCst) + 1;
            let path = ws.request().and_then(|r| r.path().map(str::to_owned));
            match message {
                Message::Text(t) if t == "bye" => ws.close(),
                Message::Text(t) if t == "boom" => panic!("async handler failure"),
                Message::Text(t) => {
                    let reply = format!("{n}:{}:{t}", path.unwrap_or_default());
                    assert_eq!(ws.send_text(&reply).unwrap(), AsyncSend::Queued);
                }
                Message::Binary(b) => {
                    assert_eq!(ws.send_binary(&b).unwrap(), AsyncSend::Queued);
                }
            }
        })
        .unwrap();
        assert!(matches!(
            app.websocket_async("/nul\0", |_, _| {}),
            Err(Error::InteriorNul(_))
        ));
    });

    let mut s = ws_connect(port, "/async");
    s.write_all(&masked(0x81, b"one")).unwrap();
    assert_eq!(read_frame(&mut s), (0x81, b"1:/async:one".to_vec()));
    s.write_all(&masked(0x82, &[9, 8, 7])).unwrap();
    assert_eq!(read_frame(&mut s), (0x82, vec![9, 8, 7]));
    s.write_all(&masked(0x81, b"bye")).unwrap();
    assert_eq!(read_frame(&mut s).0, 0x88);

    // A panicking callback closes its own connection only.
    let mut s = ws_connect(port, "/async");
    s.write_all(&masked(0x81, b"boom")).unwrap();
    assert_eq!(read_frame(&mut s).0, 0x88);
    let mut s = ws_connect(port, "/async");
    s.write_all(&masked(0x81, b"again")).unwrap();
    assert_eq!(read_frame(&mut s), (0x81, b"5:/async:again".to_vec()));
    assert_eq!(seen.load(Ordering::SeqCst), 5);
    stop(rx);
}

/// Records what a reactor route saw, per connection.
struct Recorder {
    events: Arc<Mutex<Vec<String>>>,
    open: Mutex<Vec<usize>>,
    _guard: DropCounter,
}

struct DropCounter(Arc<AtomicUsize>);

impl Drop for DropCounter {
    fn drop(&mut self) {
        self.0.fetch_add(1, Ordering::SeqCst);
    }
}

impl cwist::AsyncWsHandler for Recorder {
    fn on_open(&self, ws: &mut AsyncWebSocket<'_>) {
        self.open.lock().unwrap().push(ws.id());
        let path = ws.request().and_then(|r| r.path().map(str::to_owned));
        self.events
            .lock()
            .unwrap()
            .push(format!("open {}", path.unwrap_or_default()));
        assert_eq!(ws.send_text("welcome").unwrap(), AsyncSend::Queued);
    }

    fn on_message(&self, ws: &mut AsyncWebSocket<'_>, message: Message) {
        // The id is the one on_open saw.
        assert!(self.open.lock().unwrap().contains(&ws.id()));
        match message {
            Message::Text(t) if t == "bye" => ws.close(),
            Message::Text(t) if t == "boom" => panic!("async handler failure"),
            Message::Text(t) => {
                self.events.lock().unwrap().push(format!("message {t}"));
                ws.send_text(&t.to_uppercase()).unwrap();
            }
            Message::Binary(b) => {
                ws.send_binary(&b).unwrap();
            }
        }
    }

    fn on_close(&self, ws: &mut AsyncWebSocket<'_>) {
        let id = ws.id();
        let mut open = self.open.lock().unwrap();
        let before = open.len();
        open.retain(|&o| o != id);
        assert_eq!(open.len() + 1, before, "close for a connection that opened");
        // A send here is allowed; whether it still reaches the peer is
        // not defined.
        let _ = ws.send_text("late");
        self.events.lock().unwrap().push("close".into());
    }
}

fn shout(ws: &mut AsyncWebSocket<'_>, message: Message) {
    if let Message::Text(t) = message {
        let _ = ws.send_text(&format!("fn:{t}"));
    }
}

#[test]
fn reactor_route_reports_open_and_close_to_an_owned_handler() {
    let _serial = serial();
    let port = free_port();
    let events = Arc::new(Mutex::new(Vec::new()));
    let drops = Arc::new(AtomicUsize::new(0));
    let (seen, dropped) = (events.clone(), drops.clone());
    let rx = serve(port, move |app| {
        let handler = |events: &Arc<Mutex<Vec<String>>>, drops: &Arc<AtomicUsize>| Recorder {
            events: events.clone(),
            open: Mutex::new(Vec::new()),
            _guard: DropCounter(drops.clone()),
        };
        // Registering the path again releases the handler it replaces.
        app.websocket_async_handler("/events", handler(&seen, &dropped))
            .unwrap();
        assert_eq!(dropped.load(Ordering::SeqCst), 0);
        app.websocket_async_handler("/events", handler(&seen, &dropped))
            .unwrap();
        assert_eq!(dropped.load(Ordering::SeqCst), 1);
        // A path that cannot be passed to C: the handler is dropped here.
        assert!(matches!(
            app.websocket_async_handler("/nul\0", handler(&seen, &dropped)),
            Err(Error::InteriorNul(_))
        ));
        assert_eq!(dropped.load(Ordering::SeqCst), 2);
        app.websocket_async_fn("/fn", shout).unwrap();
        assert!(app.websocket_async_fn("/nul\0", shout).is_err());
    });
    let closes = || {
        events
            .lock()
            .unwrap()
            .iter()
            .filter(|e| *e == "close")
            .count()
    };

    // Open, two messages, close handshake.
    let mut s = ws_connect(port, "/events");
    assert_eq!(read_frame(&mut s), (0x81, b"welcome".to_vec()));
    s.write_all(&masked(0x81, b"one")).unwrap();
    assert_eq!(read_frame(&mut s), (0x81, b"ONE".to_vec()));
    s.write_all(&masked(0x82, &[1, 2, 3])).unwrap();
    assert_eq!(read_frame(&mut s), (0x82, vec![1, 2, 3]));
    s.write_all(&masked(0x81, b"bye")).unwrap();
    assert_eq!(read_frame(&mut s).0, 0x88);
    drop(s);
    wait_until("the first close", || closes() == 1);
    assert_eq!(
        *events.lock().unwrap(),
        ["open /events", "message one", "close"]
    );

    // A peer that disconnects without a close frame, and a connection
    // whose callback panics, are closed and reported as well.
    let mut s = ws_connect(port, "/events");
    assert_eq!(read_frame(&mut s), (0x81, b"welcome".to_vec()));
    drop(s);
    let mut s = ws_connect(port, "/events");
    assert_eq!(read_frame(&mut s), (0x81, b"welcome".to_vec()));
    s.write_all(&masked(0x81, b"boom")).unwrap();
    assert_eq!(read_frame(&mut s).0, 0x88);
    drop(s);
    wait_until("the other closes", || closes() == 3);
    assert_eq!(
        events
            .lock()
            .unwrap()
            .iter()
            .filter(|e| e.starts_with("open"))
            .count(),
        3
    );

    // The plain-function form.
    let mut s = ws_connect(port, "/fn");
    s.write_all(&masked(0x81, b"hi")).unwrap();
    assert_eq!(read_frame(&mut s), (0x81, b"fn:hi".to_vec()));
    drop(s);

    // The handler is released when the app is dropped, after listen.
    assert_eq!(drops.load(Ordering::SeqCst), 2);
    stop(rx);
    wait_until("the handler release", || drops.load(Ordering::SeqCst) == 3);
}

fn schema() -> GraphqlSchema {
    let mut schema = GraphqlSchema::new().unwrap();
    schema
        .add_query("hello", |args, _| {
            let name = args
                .and_then(|a| a.split("\"name\":\"").nth(1).map(str::to_owned))
                .and_then(|rest| rest.split('"').next().map(str::to_owned))
                .unwrap_or_else(|| "world".into());
            Some(format!("\"hello {name}\""))
        })
        .unwrap();
    schema
        .add_query("vars", |_, variables| {
            Some(variables.unwrap_or("null").to_owned())
        })
        .unwrap();
    schema
        .add_query("broken", |_, _| Some("{not json".into()))
        .unwrap();
    schema.add_query("absent", |_, _| None).unwrap();
    schema
        .add_query("panics", |_, _| panic!("resolver failure"))
        .unwrap();
    let total = AtomicUsize::new(0);
    schema
        .add_mutation("add", move |_, _| {
            Some((total.fetch_add(1, Ordering::SeqCst) + 1).to_string())
        })
        .unwrap();
    schema
}

#[test]
fn graphql_queries_mutations_and_the_http_adapter() {
    let mut schema = schema();
    assert!(matches!(
        schema.add_query("nul\0", |_, _| None),
        Err(Error::InteriorNul(_))
    ));
    // Replacing a field keeps the schema consistent.
    schema.add_query("absent", |_, _| None).unwrap();

    let out = schema.execute(r#"{"query":"{ hello }"}"#).unwrap();
    assert!(out.contains(r#""hello":"hello world""#), "{out}");
    let out = schema
        .execute(r#"{"query":"{ hello(name: \"ada\") }"}"#)
        .unwrap();
    assert!(out.contains("hello ada"), "{out}");
    let out = schema
        .execute(r#"{"query":"query Q { vars }","variables":{"n":3}}"#)
        .unwrap();
    assert!(out.contains(r#""vars":{"n":3}"#), "{out}");
    let out = schema.execute(r#"{"query":"mutation { add }"}"#).unwrap();
    assert!(out.contains(r#""add":1"#), "{out}");
    let out = schema.execute(r#"{"query":"mutation { add }"}"#).unwrap();
    assert!(out.contains(r#""add":2"#), "{out}");
    // A resolver that returns nothing, returns invalid JSON or panics
    // resolves its field to null.
    for field in ["broken", "absent", "panics"] {
        let out = schema
            .execute(&format!(r#"{{"query":"{{ {field} }}"}}"#))
            .unwrap();
        assert!(
            out.contains(&format!(r#""{field}":null"#)),
            "{field}: {out}"
        );
    }
    let unknown = schema.execute(r#"{"query":"{ unknown }"}"#);
    assert!(unknown.map_or(true, |out| out.contains("errors")));
    assert!(matches!(
        schema.execute("nul\0"),
        Err(Error::InteriorNul(_))
    ));

    // Shared across threads and served from a route.
    let schema = Arc::new(schema);
    let workers: Vec<_> = (0..4)
        .map(|_| {
            let schema = schema.clone();
            thread::spawn(move || {
                for _ in 0..50 {
                    assert!(schema
                        .execute(r#"{"query":"{ hello }"}"#)
                        .unwrap()
                        .contains("hello world"));
                }
            })
        })
        .collect();
    for w in workers {
        w.join().unwrap();
    }
    let mut app = App::new().unwrap();
    let served = schema.clone();
    app.post("/graphql", move |req, res| served.serve(req, res).unwrap())
        .unwrap();
    let body = r#"{"query":"{ hello }"}"#;
    let request = format!(
        "POST /graphql HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\nContent-Length: {}\r\n\r\n{body}",
        body.len()
    );
    let out = String::from_utf8(app.dispatch(request.as_bytes()).unwrap()).unwrap();
    assert!(out.starts_with("HTTP/1.1 200"), "{out}");
    assert!(out.contains("hello world"), "{out}");
}

#[test]
fn subscription_source_is_parsed() {
    let parsed =
        parse_subscription("subscription { counter(topic: \"a\") { value } }", None).unwrap();
    assert_eq!(parsed.field, "counter");
    assert_eq!(parsed.args.as_deref(), Some(r#"{"topic":"a"}"#));
    let parsed = parse_subscription(
        "subscription S($t: String) { counter(topic: $t) }",
        Some(r#"{"t":"from-vars"}"#),
    )
    .unwrap();
    assert_eq!(parsed.args.as_deref(), Some(r#"{"topic":"from-vars"}"#));
    let bare = parse_subscription("subscription { ticks }", None).unwrap();
    assert_eq!((bare.field.as_str(), bare.args), ("ticks", None));
    assert_eq!(parse_subscription("query { hello }", None), None);
    assert_eq!(parse_subscription("subscription { a }", Some("{bad")), None);
    assert_eq!(parse_subscription("nul\0", None), None);
}

fn read_json(s: &mut impl Read) -> String {
    let (head, payload) = read_frame(s);
    assert_eq!(head, 0x81, "expected a text frame");
    String::from_utf8(payload).unwrap()
}

#[test]
fn graphql_ws_subscriptions_over_an_event_loop() {
    let _serial = serial();
    let schema = Arc::new(schema());
    let mut gws = GraphqlWs::new(schema).unwrap();
    gws.set_max_operations(2);
    gws.add_subscription("counter", |args, _variables| {
        let topic = args
            .and_then(|a| a.split("\"topic\":\"").nth(1).map(str::to_owned))
            .and_then(|rest| rest.split('"').next().map(str::to_owned))
            .unwrap_or_else(|| "rs-default".into());
        if topic == "reject" {
            return None;
        }
        if topic == "panic" {
            panic!("subscription resolver failure");
        }
        let mut source = EventSource::new().ok()?;
        source.add_topic(&topic).ok()?;
        assert!(source.add_topic("nul\0").is_err());
        Some(source)
    })
    .unwrap();
    assert!(matches!(
        gws.add_subscription("n\0", |_, _| None),
        Err(Error::InteriorNul(_))
    ));
    // An event source that is never returned is released on drop.
    drop(EventSource::topic("unused").unwrap());
    let gws = Arc::new(gws);

    // The handshake, as a response and on a socket.
    let offered = "Sec-WebSocket-Protocol: chat, graphql-transport-ws\r\n";
    let req = ParsedRequest::parse(upgrade_request("/graphql", offered).as_bytes()).unwrap();
    let mut res = OwnedResponse::new().unwrap();
    assert!(GraphqlWs::upgrade_response(&req, &mut res, None));
    assert_eq!(res.status(), 101);
    assert_eq!(
        res.header("Sec-WebSocket-Protocol"),
        Some("graphql-transport-ws")
    );
    let mut res = OwnedResponse::new().unwrap();
    assert!(GraphqlWs::upgrade_response(&req, &mut res, Some(&["*"])));
    let not_offered = ParsedRequest::parse(upgrade_request("/graphql", "").as_bytes()).unwrap();
    let mut res = OwnedResponse::new().unwrap();
    assert!(!GraphqlWs::upgrade_response(&not_offered, &mut res, None));
    let mut res = OwnedResponse::new().unwrap();
    assert!(!GraphqlWs::upgrade_response(&req, &mut res, Some(&[])));

    let event_loop = EventLoop::spawn().unwrap();
    let connect = |origins: Option<&[&str]>| -> Option<UnixStream> {
        let (server, mut client) = UnixStream::pair().unwrap();
        client
            .set_read_timeout(Some(Duration::from_secs(5)))
            .unwrap();
        let mut req =
            ParsedRequest::parse(upgrade_request("/graphql", offered).as_bytes()).unwrap();
        if !GraphqlWs::upgrade(&mut req, &server, origins) {
            return None;
        }
        assert!(read_head(&mut client).starts_with("HTTP/1.1 101"));
        gws.attach(server, &event_loop, &[], None).unwrap();
        Some(client)
    };
    assert!(connect(Some(&[])).is_none());
    let mut a = connect(None).expect("upgrade");
    let mut b = connect(Some(&["*"])).expect("upgrade");

    for s in [&mut a, &mut b] {
        s.write_all(&masked(0x81, br#"{"type":"connection_init"}"#))
            .unwrap();
        assert!(read_json(s).contains("connection_ack"));
    }
    let subscribe = |id: &str, topic: &str| {
        format!(
            r#"{{"id":"{id}","type":"subscribe","payload":{{"query":"subscription {{ counter(topic: \"{topic}\") }}"}}}}"#
        )
    };
    a.write_all(&masked(0x81, subscribe("1", "rs-news").as_bytes()))
        .unwrap();
    b.write_all(&masked(0x81, subscribe("7", "rs-other").as_bytes()))
        .unwrap();
    // Rejected and panicking resolvers answer with an operation error.
    a.write_all(&masked(0x81, subscribe("2", "reject").as_bytes()))
        .unwrap();
    let rejected = read_json(&mut a);
    assert!(
        rejected.contains(r#""type":"error""#) && rejected.contains(r#""id":"2""#),
        "{rejected}"
    );
    a.write_all(&masked(0x81, subscribe("3", "panic").as_bytes()))
        .unwrap();
    let panicked = read_json(&mut a);
    assert!(
        panicked.contains(r#""type":"error""#) && panicked.contains(r#""id":"3""#),
        "{panicked}"
    );

    // Subscriptions register on the reactor thread; publish until one lands.
    wait_until("the rs-news subscription", || {
        graphql_publish("rs-news", Some(r#"{"value":1}"#)).unwrap() == 1
    });
    let next = read_json(&mut a);
    assert!(
        next.contains(r#""type":"next""#) && next.contains(r#""id":"1""#),
        "{next}"
    );
    assert!(next.contains(r#""counter":{"value":1}"#), "{next}");
    wait_until("the rs-other subscription", || {
        graphql_publish("rs-other", None).unwrap() == 1
    });
    assert!(read_json(&mut b).contains(r#""counter":null"#));
    assert_eq!(graphql_publish("rs-nobody", Some("1")).unwrap(), 0);
    assert!(graphql_publish("rs-news", Some("{bad")).is_err());
    assert!(matches!(
        graphql_publish("n\0", None),
        Err(Error::InteriorNul(_))
    ));

    // Client complete ends the subscription.
    a.write_all(&masked(0x81, br#"{"id":"1","type":"complete"}"#))
        .unwrap();
    wait_until("the unsubscribe", || {
        graphql_publish("rs-news", Some("2")).unwrap() == 0
    });

    // A connection that never sends connection_init is closed with 4408.
    // A positive fraction of a millisecond must still arm the timer.
    for timeout in [Duration::from_millis(50), Duration::from_micros(500)] {
        let (server, mut idle) = UnixStream::pair().unwrap();
        idle.set_read_timeout(Some(Duration::from_secs(5))).unwrap();
        gws.attach(server, &event_loop, &[], Some(timeout)).unwrap();
        let (head, payload) = read_frame(&mut idle);
        assert_eq!(head, 0x88);
        assert_eq!(u16::from_be_bytes([payload[0], payload[1]]), 4408);
    }

    // Bytes read past the upgrade are replayed from `initial`.
    let (server, mut early) = UnixStream::pair().unwrap();
    early
        .set_read_timeout(Some(Duration::from_secs(5)))
        .unwrap();
    let initial = masked(0x81, br#"{"type":"connection_init"}"#);
    gws.attach(server, &event_loop, &initial, Some(Duration::ZERO))
        .unwrap();
    assert!(read_json(&mut early).contains("connection_ack"));
}

#[test]
fn graphql_ws_is_served_on_an_app_route() {
    let _serial = serial();
    let port = free_port();
    let resolver_drops = Arc::new(AtomicUsize::new(0));
    let guard = DropCounter(resolver_drops.clone());
    let rx = serve(port, move |app| {
        let mut gws = GraphqlWs::new(Arc::new(schema())).unwrap();
        gws.add_subscription("counter", move |_args, _variables| {
            let _keep = &guard;
            EventSource::topic("rs-route").ok()
        })
        .unwrap();
        let gws = Arc::new(gws);
        app.graphql_ws("/graphql", &gws).unwrap();
        assert!(matches!(
            app.graphql_ws("/nul\0", &gws),
            Err(Error::InteriorNul(_))
        ));
        // The app keeps the endpoint: the caller's handle may go now.
        drop(gws);
    });

    // An upgrade that does not offer the subprotocol is refused.
    let mut plain = TcpStream::connect(("127.0.0.1", port)).unwrap();
    plain
        .set_read_timeout(Some(Duration::from_secs(5)))
        .unwrap();
    plain
        .write_all(upgrade_request("/graphql", "").as_bytes())
        .unwrap();
    assert!(read_head(&mut plain).starts_with("HTTP/1.1 400"));

    let mut s = TcpStream::connect(("127.0.0.1", port)).unwrap();
    s.set_read_timeout(Some(Duration::from_secs(5))).unwrap();
    let offered = "Sec-WebSocket-Protocol: graphql-transport-ws\r\n";
    s.write_all(upgrade_request("/graphql", offered).as_bytes())
        .unwrap();
    let head = read_head(&mut s);
    assert!(head.starts_with("HTTP/1.1 101"), "{head}");
    assert!(
        head.to_ascii_lowercase()
            .contains("sec-websocket-protocol: graphql-transport-ws"),
        "{head}"
    );
    s.write_all(&masked(0x81, br#"{"type":"connection_init"}"#))
        .unwrap();
    assert!(read_json(&mut s).contains("connection_ack"));
    s.write_all(&masked(
        0x81,
        br#"{"id":"1","type":"subscribe","payload":{"query":"subscription { counter }"}}"#,
    ))
    .unwrap();
    // The server runs in this process, so a publish from here reaches it.
    wait_until("the subscription", || {
        graphql_publish("rs-route", Some(r#"{"value":5}"#)).unwrap() == 1
    });
    let next = read_json(&mut s);
    assert!(
        next.contains(r#""type":"next""#) && next.contains(r#""counter":{"value":5}"#),
        "{next}"
    );
    s.write_all(&masked(0x81, br#"{"id":"1","type":"complete"}"#))
        .unwrap();
    wait_until("the unsubscribe", || {
        graphql_publish("rs-route", Some("1")).unwrap() == 0
    });
    s.write_all(&masked(0x88, &1000u16.to_be_bytes())).unwrap();
    // Events published before the unsubscribe landed may still arrive.
    while read_frame(&mut s).0 != 0x88 {}
    drop(s);

    assert_eq!(resolver_drops.load(Ordering::SeqCst), 0);
    stop(rx);
    // The endpoint and its resolver go with the app.
    wait_until("the endpoint release", || {
        resolver_drops.load(Ordering::SeqCst) == 1
    });
}

#[test]
fn event_loop_shutdown_follows_the_teardown_order() {
    let _serial = serial();
    // An empty loop stops, joins and is destroyed.
    let event_loop = EventLoop::spawn().unwrap();
    assert!(event_loop.shutdown().is_ok());

    // Another handle keeps the loop.
    let event_loop = EventLoop::spawn().unwrap();
    let clone = event_loop.clone();
    let event_loop = event_loop.shutdown().expect_err("a clone exists");
    drop(clone);

    // A WebRTC context bound to the loop holds a handle; dropping it
    // closes its connections and frees the loop to stop.
    let rtc = WebRtc::builder().bind_on(&event_loop, 0).unwrap();
    let event_loop = event_loop.shutdown().expect_err("a context is bound");
    drop(rtc);
    assert!(event_loop.shutdown().is_ok());

    // A graphql-ws connection attached by hand cannot be closed or
    // observed from here, so its loop is kept for good.
    let event_loop = EventLoop::spawn().unwrap();
    let mut gws = GraphqlWs::new(Arc::new(schema())).unwrap();
    gws.add_subscription("counter", |_, _| None).unwrap();
    let gws = Arc::new(gws);
    let (server, mut client) = UnixStream::pair().unwrap();
    client
        .set_read_timeout(Some(Duration::from_secs(5)))
        .unwrap();
    gws.attach(server, &event_loop, &[], None).unwrap();
    client
        .write_all(&masked(0x81, br#"{"type":"connection_init"}"#))
        .unwrap();
    assert!(read_json(&mut client).contains("connection_ack"));
    let event_loop = event_loop.shutdown().expect_err("a connection is attached");
    // The loop still serves the connection.
    client
        .write_all(&masked(0x81, br#"{"type":"ping"}"#))
        .unwrap();
    assert!(read_json(&mut client).contains("pong"));
    drop(event_loop);

    // The loop ignores the process-wide shutdown flag: it keeps working
    // while a server is being stopped and after it.
    let port = free_port();
    let rx = serve(port, |_| {});
    let event_loop = EventLoop::spawn().unwrap();
    stop(rx);
    let rtc = WebRtc::builder().bind_on(&event_loop, 0).unwrap();
    drop(rtc);
    assert!(event_loop.shutdown().is_ok());
}

const OFFER: &str = "v=0\r\n\
o=- 1234 2 IN IP4 192.0.2.1\r\n\
s=-\r\n\
t=0 0\r\n\
a=group:BUNDLE data\r\n\
m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n\
c=IN IP4 0.0.0.0\r\n\
a=mid:data\r\n\
a=ice-ufrag:remoteu\r\n\
a=ice-pwd:remotepassword1234567890\r\n\
a=fingerprint:sha-256 AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99\r\n\
a=setup:actpass\r\n\
a=sctp-port:5000\r\n";

#[test]
fn webrtc_context_answers_offers() {
    let _serial = serial();
    let rtc = WebRtc::builder()
        .on_message(|conn, channel, data, kind| {
            let _ = conn.send(channel, data, kind);
            let _ = conn.buffered_amount();
            let _ = conn.id();
        })
        .on_channel(|conn, channel, label| {
            let peer = conn.retain();
            let _ = peer.clone().send(channel, label.as_bytes(), DataType::Text);
            let _ = (peer.id(), peer.buffered_amount());
            peer.close();
        })
        .on_close(|conn| conn.close())
        .bind(0)
        .expect("WebRTC context");
    assert_ne!(rtc.port(), 0);
    let fingerprint = rtc.fingerprint().to_owned();
    assert_eq!(fingerprint.split(':').count(), 32, "{fingerprint}");
    assert_eq!(rtc.connection_count(), 0);

    let answer = rtc.handle_offer(OFFER).expect("answer");
    assert!(answer.contains("a=setup:passive"), "{answer}");
    assert!(answer.contains(&fingerprint), "{answer}");
    assert!(answer.contains("a=ice-lite"), "{answer}");
    assert!(rtc.handle_offer("not an sdp offer").is_err());
    assert!(matches!(
        rtc.handle_offer("nul\0"),
        Err(Error::InteriorNul(_))
    ));
    // Offers are answered from any thread.
    let rtc = Arc::new(rtc);
    let remote = rtc.clone();
    thread::spawn(move || remote.handle_offer(OFFER).map(|_| ()))
        .join()
        .unwrap()
        .unwrap();
    drop(rtc);

    // A context on a shared event loop, freed while the loop keeps running.
    let event_loop = EventLoop::spawn().unwrap();
    let shared = WebRtc::builder()
        .bind_on(&event_loop, 0)
        .expect("context on a loop");
    assert_ne!(shared.port(), 0);
    assert!(shared.handle_offer(OFFER).is_ok());
    drop(shared);
    let again = WebRtc::builder()
        .bind_on(&event_loop, 0)
        .expect("second context");
    drop(again);
}

#[test]
fn livemsg_over_websocket_replies_and_broadcasts() {
    let _serial = serial();
    let port = free_port();
    let connects = Arc::new(AtomicUsize::new(0));
    let disconnects = Arc::new(Mutex::new(Vec::new()));
    let ids = Arc::new(Mutex::new(Vec::new()));
    let (c, d, i) = (connects.clone(), disconnects.clone(), ids.clone());
    let live = LiveMsg::websocket(port)
        .ws_path("/live")
        .on_connect(move |peer| {
            c.fetch_add(1, Ordering::SeqCst);
            i.lock().unwrap().push(peer.id());
            peer.send_raw(b"welcome").unwrap();
        })
        .on_disconnect(move |id| d.lock().unwrap().push(id))
        .build(|peer, message| match message {
            LiveMessage::Raw(b"silent") => None,
            LiveMessage::Raw(b"panic") => panic!("message handler failure"),
            LiveMessage::Raw(b"all") => {
                peer.for_each_peer(|other| other.send_raw(b"broadcast").unwrap());
                None
            }
            LiveMessage::Raw(data) => {
                let mut out = b"echo:".to_vec();
                out.extend_from_slice(data);
                Some(LiveReply::Raw(out))
            }
            LiveMessage::Json(_) => unreachable!("raw codec"),
        })
        .expect("livemsg runtime");
    assert!(live.webrtc_offer(OFFER).is_err(), "not a WebRTC runtime");
    let live = Arc::new(live);
    let runner = live.clone();
    let (tx, rx) = mpsc::channel();
    thread::spawn(move || {
        let result = runner.run();
        // Release this handle before reporting, so that the test thread
        // holds the last one and its drop is what destroys the runtime.
        drop(runner);
        let _ = tx.send(result);
    });
    wait_until("the livemsg listener", || {
        TcpStream::connect(("127.0.0.1", port)).is_ok()
    });

    let mut a = ws_connect(port, "/live");
    assert_eq!(read_frame(&mut a), (0x82, b"welcome".to_vec()));
    let mut b = ws_connect(port, "/live");
    assert_eq!(read_frame(&mut b), (0x82, b"welcome".to_vec()));

    a.write_all(&masked(0x82, b"hello")).unwrap();
    assert_eq!(read_frame(&mut a), (0x82, b"echo:hello".to_vec()));
    a.write_all(&masked(0x82, b"silent")).unwrap();
    a.write_all(&masked(0x82, b"panic")).unwrap();
    a.write_all(&masked(0x82, b"all")).unwrap();
    assert_eq!(read_frame(&mut a), (0x82, b"broadcast".to_vec()));
    assert_eq!(read_frame(&mut b), (0x82, b"broadcast".to_vec()));

    drop(a);
    wait_until("the disconnect callback", || {
        !disconnects.lock().unwrap().is_empty()
    });
    assert!(ids
        .lock()
        .unwrap()
        .contains(&disconnects.lock().unwrap()[0]));
    assert_eq!(connects.load(Ordering::SeqCst), 2);

    cwist::shutdown();
    rx.recv_timeout(Duration::from_secs(15))
        .expect("run did not return")
        .expect("run failed");
    assert!(live.run().is_err(), "a runtime runs once");
    drop(b);
    drop(live);
    // The peer still connected at destroy is reported too.
    let (connected, gone) = (
        ids.lock().unwrap().clone(),
        disconnects.lock().unwrap().clone(),
    );
    assert_eq!(gone.len(), 2, "connected {connected:?}, gone {gone:?}");
}

#[test]
fn livemsg_json_codec_validates_and_replies_as_text() {
    let _serial = serial();
    let port = free_port();
    let live = Arc::new(
        LiveMsg::websocket(port)
            .codec(LiveCodec::Json)
            .build(|peer, message| {
                let LiveMessage::Json(text) = message else {
                    unreachable!("json codec");
                };
                if text.contains("push") {
                    peer.send_json(r#"{ "pushed" : true }"#).unwrap();
                    assert!(peer.send_json("{bad").is_err());
                    return Some(LiveReply::Json("{not json".into()));
                }
                Some(LiveReply::Json(format!(r#"{{ "got": {text} }}"#)))
            })
            .expect("livemsg runtime"),
    );
    let runner = live.clone();
    let (tx, rx) = mpsc::channel();
    thread::spawn(move || {
        let result = runner.run();
        // Release this handle before reporting, so that the test thread
        // holds the last one and its drop is what destroys the runtime.
        drop(runner);
        let _ = tx.send(result);
    });
    wait_until("the livemsg listener", || {
        TcpStream::connect(("127.0.0.1", port)).is_ok()
    });

    let mut s = ws_connect(port, "/");
    s.write_all(&masked(0x81, br#"{ "n" : 1 }"#)).unwrap();
    assert_eq!(read_frame(&mut s), (0x81, br#"{"got":{"n":1}}"#.to_vec()));
    // An invalid JSON reply sends nothing; the pushed message still arrives.
    s.write_all(&masked(0x81, br#"{"push":1}"#)).unwrap();
    assert_eq!(read_frame(&mut s), (0x81, br#"{"pushed":true}"#.to_vec()));
    // Input that is not JSON closes the connection with 1007.
    s.write_all(&masked(0x81, b"not json")).unwrap();
    let (head, payload) = read_frame(&mut s);
    assert_eq!(head, 0x88);
    assert_eq!(u16::from_be_bytes([payload[0], payload[1]]), 1007);

    cwist::shutdown();
    rx.recv_timeout(Duration::from_secs(15))
        .expect("run did not return")
        .expect("run failed");
}

#[test]
fn livemsg_over_webrtc_answers_offers() {
    let live = LiveMsg::webrtc(free_port())
        .udp_port(0)
        .signaling_path(None)
        .build(|_, _| None)
        .expect("livemsg runtime");
    let answer = live.webrtc_offer(OFFER).expect("answer");
    assert!(answer.contains("a=setup:passive"), "{answer}");
    assert!(live.webrtc_offer("garbage").is_err());
    assert!(matches!(
        live.webrtc_offer("n\0"),
        Err(Error::InteriorNul(_))
    ));
    drop(live);
    let with_route = LiveMsg::webrtc(free_port())
        .signaling_path(Some("/offer"))
        .build(|_, _| None)
        .expect("livemsg runtime");
    drop(with_route);
    assert!(LiveMsg::websocket(0)
        .ws_path("bad\0path")
        .build(|_, _| None)
        .is_err());
}
