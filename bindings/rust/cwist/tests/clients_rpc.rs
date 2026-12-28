//! Work package 4 (clients and RPC): the HTTP client, the standalone
//! HTTP/3 server and client, gRPC
//! (server, client, channel, framing) and the protobuf helpers.
//!
//! Network features run over real loopback sockets with ephemeral ports,
//! against the binding's own servers. CWIST's server and shutdown state
//! are process-wide, so the tests run one at a time under `SERIAL`.

mod common;

use common::{free_port, wait_until_up};
use cwist::grpc::{self, GrpcError, Status};
use cwist::protobuf::{self, Field, Reader, Value, WireType, Writer};
use cwist::{
    App, Error, Headers, Http3Client, Http3Server, HttpClient, Method, OwnedResponse, QuicConn,
    TestClient, TestRequest,
};
use std::ffi::CString;
use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream, UdpSocket};
use std::path::PathBuf;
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

/// An `App` serving on its own thread; dropping it shuts the server down.
struct Server {
    done: mpsc::Receiver<Result<(), Error>>,
}

impl Drop for Server {
    fn drop(&mut self) {
        cwist::shutdown();
        let _ = self.done.recv_timeout(Duration::from_secs(15));
    }
}

fn serve<F>(port: u16, setup: F) -> Server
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
    wait_until_up(&rx, || {
        let mut s = TcpStream::connect(("127.0.0.1", port)).ok()?;
        s.set_read_timeout(Some(Duration::from_secs(2))).ok()?;
        s.write_all(b"GET /ping HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
            .ok()?;
        let mut out = String::new();
        s.read_to_string(&mut out).ok()?;
        out.ends_with("pong").then_some(())
    });
    Server { done: rx }
}

fn text(res: &OwnedResponse) -> String {
    String::from_utf8_lossy(res.body()).into_owned()
}

// ---------------------------------------------------------------------
// protobuf
// ---------------------------------------------------------------------

#[test]
fn protobuf_writer_and_reader_round_trip() {
    let mut w = Writer::new();
    assert!(w.is_empty());
    w.reserve(64).unwrap();
    w.write_uint64(1, 300).unwrap();
    w.write_int64(2, -2).unwrap();
    w.write_bool(3, true).unwrap();
    w.write_fixed32(4, 0xdead_beef).unwrap();
    w.write_fixed64(5, 0x0102_0304_0506_0708).unwrap();
    w.write_float(6, 1.5).unwrap();
    w.write_double(7, -2.25).unwrap();
    w.write_bytes(8, b"\x00\x01\x02").unwrap();
    w.write_string(9, "with\0nul").unwrap();
    w.write_cstr(10, &CString::new("c string").unwrap())
        .unwrap();
    w.write_uint64(11, protobuf::zigzag_encode(-7)).unwrap();
    // A field built from the low-level pieces: key, then raw payload.
    w.write_key(12, WireType::Fixed32).unwrap();
    w.write_raw32(7).unwrap();
    w.write_key(13, WireType::Fixed64).unwrap();
    w.write_raw64(9).unwrap();
    w.write_key(14, WireType::Varint).unwrap();
    w.write_varint(150).unwrap();
    assert_eq!(w.len(), w.as_bytes().len());
    // Field 1 = 300 is the canonical example encoding.
    assert_eq!(&w.as_bytes()[..3], &[0x08, 0xac, 0x02]);

    let mut r = Reader::new(w.as_bytes());
    let mut fields = Vec::new();
    while let Some(f) = r.read_field().unwrap() {
        r.skip_field(&f).unwrap();
        fields.push(f);
    }
    assert_eq!(r.position(), w.len());
    let expect = [
        Field {
            number: 1,
            value: Value::Varint(300),
        },
        Field {
            number: 2,
            value: Value::Varint(-2i64 as u64),
        },
        Field {
            number: 3,
            value: Value::Varint(1),
        },
        Field {
            number: 4,
            value: Value::Fixed32(0xdead_beef),
        },
        Field {
            number: 5,
            value: Value::Fixed64(0x0102_0304_0506_0708),
        },
        Field {
            number: 6,
            value: Value::Fixed32(1.5f32.to_bits()),
        },
        Field {
            number: 7,
            value: Value::Fixed64((-2.25f64).to_bits()),
        },
        Field {
            number: 8,
            value: Value::Bytes(b"\x00\x01\x02"),
        },
        Field {
            number: 9,
            value: Value::Bytes(b"with\0nul"),
        },
        Field {
            number: 10,
            value: Value::Bytes(b"c string"),
        },
        Field {
            number: 11,
            value: Value::Varint(13),
        },
        Field {
            number: 12,
            value: Value::Fixed32(7),
        },
        Field {
            number: 13,
            value: Value::Fixed64(9),
        },
        Field {
            number: 14,
            value: Value::Varint(150),
        },
    ];
    assert_eq!(fields, expect);
    assert_eq!(protobuf::zigzag_decode(13), -7);
    assert_eq!(
        protobuf::zigzag_decode(protobuf::zigzag_encode(i64::MIN)),
        i64::MIN
    );

    // Bare varints.
    let mut r = Reader::new(&[0xac, 0x02]);
    assert_eq!(r.read_varint().unwrap(), 300);
    assert!(r.read_varint().is_err());
}

#[test]
fn protobuf_rejects_malformed_input() {
    // Field number 0.
    assert!(Reader::new(&[0x00, 0x01]).read_field().is_err());
    // A length that runs past the input.
    assert!(Reader::new(&[0x0a, 0x05, b'a']).read_field().is_err());
    // A truncated fixed32.
    assert!(Reader::new(&[0x25, 0x01]).read_field().is_err());
    // The deprecated group wire type.
    assert!(Reader::new(&[0x0b]).read_field().is_err());
    // An unterminated varint.
    assert!(Reader::new(&[0x08, 0x80]).read_field().is_err());
    // Empty input is the end, not an error.
    assert_eq!(Reader::new(&[]).read_field().unwrap(), None);
    // Field numbers outside 1..=MAX are refused by the writer.
    let mut w = Writer::default();
    assert!(w.write_uint64(0, 1).is_err());
    assert!(w
        .write_key(protobuf::MAX_FIELD_NUMBER + 1, WireType::Len)
        .is_err());
    assert!(w
        .write_key(protobuf::MAX_FIELD_NUMBER, WireType::Len)
        .is_ok());
}

// ---------------------------------------------------------------------
// gRPC framing
// ---------------------------------------------------------------------

#[test]
fn grpc_framing_helpers() {
    let frame = grpc::encode_message(b"hello", false).unwrap();
    assert_eq!(frame, b"\x00\x00\x00\x00\x05hello");
    let m = grpc::decode_message(&frame).unwrap();
    assert!(!m.compressed);
    assert_eq!(m.data, b"hello");
    assert!(grpc::decode_message(&frame[..7]).is_none());
    assert!(grpc::decode_message(b"").is_none());

    let empty = grpc::encode_message(b"", true).unwrap();
    assert_eq!(empty, b"\x01\x00\x00\x00\x00");
    let m = grpc::decode_message(&empty).unwrap();
    assert!(m.compressed && m.data.is_empty());

    let mut both = frame.clone();
    both.extend_from_slice(&grpc::encode_message(b"world!", false).unwrap());
    let mut offset = 0;
    assert_eq!(
        grpc::decode_next_message(&both, &mut offset).unwrap().data,
        b"hello"
    );
    assert_eq!(offset, frame.len());
    assert_eq!(
        grpc::decode_next_message(&both, &mut offset).unwrap().data,
        b"world!"
    );
    assert!(grpc::decode_next_message(&both, &mut offset).is_none());
    let mut past = both.len() + 1;
    assert!(grpc::decode_next_message(&both, &mut past).is_none());

    // The incremental decoder sees the same two messages from 3-byte reads.
    let mut decoder = grpc::Decoder::new(0);
    let mut seen = Vec::new();
    for chunk in both.chunks(3) {
        decoder
            .feed(chunk, |m| {
                seen.push(m.data.to_vec());
                true
            })
            .unwrap();
    }
    assert_eq!(seen, [b"hello".to_vec(), b"world!".to_vec()]);

    // A callback that returns false, or panics, fails the feed.
    let mut decoder = grpc::Decoder::new(0);
    assert!(decoder.feed(&frame, |_| false).is_err());
    let mut decoder = grpc::Decoder::new(0);
    assert!(decoder
        .feed(&frame, |_| panic!("decoder callback"))
        .is_err());
    // A message above the limit is refused.
    let mut decoder = grpc::Decoder::new(4);
    assert!(decoder.feed(&frame, |_| true).is_err());

    assert_eq!(
        grpc::parse_timeout("100m"),
        Some(Duration::from_millis(100))
    );
    assert_eq!(grpc::parse_timeout("2S"), Some(Duration::from_secs(2)));
    assert_eq!(grpc::parse_timeout("soon"), None);
    assert_eq!(grpc::parse_timeout("1\0S"), None);

    assert_eq!(Status::from_code(5), Status::NotFound);
    assert_eq!(Status::from_code(99), Status::Unknown);
    assert_eq!(Status::Unauthenticated.code(), 16);
    let e = GrpcError::new(Status::NotFound, "no such thing");
    assert_eq!(e.to_string(), "gRPC status NotFound: no such thing");
    assert_eq!(GrpcError::from(Status::Aborted).message, None);
}

#[test]
fn grpc_response_helpers_on_a_plain_route() {
    let mut app = App::new().unwrap();
    app.post("/svc/Ok", |req, res| {
        // Not an HTTP/2 request: push is refused, not undefined.
        assert!(req
            .http2_push("/style.css", Some("text/css"), b"x")
            .is_err());
        assert!(req.grpc_metadata("x-absent").is_none());
        assert_eq!(req.grpc_metadata("X-Trace"), Some("abc"));
        assert_eq!(
            req.grpc_metadata_binary("x-blob-bin").as_deref(),
            Some(&b"hi!"[..])
        );
        assert!(req.grpc_metadata_binary("x-trace").is_none());
        res.grpc_response(Status::Ok, None, b"payload").unwrap();
    })
    .unwrap();
    app.post("/svc/Fail", |_, res| {
        assert!(res.grpc_error(Status::Internal, Some("a\0b")).is_err());
        res.grpc_error(Status::PermissionDenied, Some("no entry"))
            .unwrap();
    })
    .unwrap();
    let mut client = TestClient::new(&app).unwrap();
    let request = TestRequest {
        headers: &[("x-trace", "abc"), ("x-blob-bin", "aGkh")],
        ..Default::default()
    };
    let res = client.request(Method::Post, "/svc/Ok", &request).unwrap();
    assert_eq!(res.header("grpc-status"), Some("0"));
    assert_eq!(grpc::decode_message(res.body()).unwrap().data, b"payload");
    let res = client.post("/svc/Fail", "").unwrap();
    assert_eq!(res.header("grpc-status"), Some("7"));
    assert_eq!(res.header("grpc-message"), Some("no entry"));
}

// ---------------------------------------------------------------------
// gRPC server, client and channel over h2c
// ---------------------------------------------------------------------

fn grpc_app(app: &mut App, flaky: Arc<AtomicUsize>) {
    app.use_http2(true).unwrap();
    app.grpc_unary("test.Echo", "Say", |req, res, msg| {
        res.add_header(
            "x-seen-timeout",
            req.grpc_metadata("grpc-timeout").unwrap_or("none"),
        )
        .unwrap();
        let mut out = b"echo:".to_vec();
        out.extend_from_slice(msg);
        Ok(out)
    })
    .unwrap();
    app.grpc_unary("test.Echo", "Deny", |_, _, _| {
        Err(GrpcError::new(Status::PermissionDenied, "not for you"))
    })
    .unwrap();
    app.grpc_unary("test.Echo", "Bare", |_, _, _| Err(Status::NotFound.into()))
        .unwrap();
    app.grpc_unary("test.Echo", "Panic", |_, _, _| panic!("unary handler"))
        .unwrap();
    app.grpc_unary("test.Echo", "Gone", |_, _, _| Ok(Vec::new()))
        .unwrap();
    app.grpc_unregister("test.Echo", "Gone").unwrap();
    assert!(app.grpc_unregister("test.Echo", "Gone").is_err());
    assert!(app
        .grpc_unary("bad\0svc", "X", |_, _, _| Ok(Vec::new()))
        .is_err());
    // The first call of every pair fails with a retryable status.
    app.grpc_unary("test.Echo", "Flaky", move |_, _, _| {
        if flaky.fetch_add(1, Ordering::SeqCst) % 2 == 0 {
            Err(GrpcError::new(Status::Unavailable, "try again"))
        } else {
            Ok(b"second time".to_vec())
        }
    })
    .unwrap();
    // Server streaming: one request, `count` responses, then a status.
    app.grpc_stream("test.Echo", "Count", |stream| {
        assert!(stream
            .metadata("content-type")
            .unwrap()
            .starts_with("application/grpc"));
        assert!(stream.metadata_binary("x-none-bin").is_none());
        // A client that dropped its call early has cancelled it by now.
        let _ = stream.is_cancelled();
        let request = stream
            .recv()
            .unwrap()
            .map(<[u8]>::to_vec)
            .unwrap_or_default();
        let has_deadline = stream.deadline_remaining().is_some();
        for i in 0..request.len() {
            stream
                .send(format!("{i}:{has_deadline}").as_bytes())
                .unwrap();
        }
        assert!(stream.recv().unwrap().is_none());
        if request == b"fail" {
            stream.set_retry_pushback(-1);
            stream.close(Status::Aborted, Some("counted to four"));
            // A second close does nothing.
            stream.close(Status::Ok, None);
        }
    })
    .unwrap();
    app.grpc_stream("test.Echo", "StreamPanic", |_| panic!("stream handler"))
        .unwrap();
    assert_eq!(app.grpc_health_watchers(), None);
    app.grpc_health().unwrap();
    app.grpc_reflection().unwrap();
    assert_eq!(app.grpc_health_watchers(), Some(0));
    app.grpc_health_set_status("test.Echo", false).unwrap();
    app.grpc_health_set_status("test.Up", true).unwrap();
}

/// The `status` field of a `grpc.health.v1.HealthCheckResponse`.
fn health_status(response: &[u8]) -> u64 {
    let mut r = Reader::new(response);
    while let Some(f) = r.read_field().unwrap() {
        if let (1, Value::Varint(v)) = (f.number, f.value) {
            return v;
        }
    }
    0
}

fn health_request(service: &str) -> Vec<u8> {
    let mut w = Writer::new();
    w.write_string(1, service).unwrap();
    w.as_bytes().to_vec()
}

#[test]
fn grpc_sub_millisecond_connect_timeout_is_not_the_default() {
    let _s = serial();
    // The TCP handshake succeeds, but no peer sends HTTP/2 SETTINGS.
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    let options = grpc::ClientOptions {
        connect_timeout: Some(Duration::from_micros(500)),
        ..Default::default()
    };
    let start = Instant::now();
    assert!(grpc::Client::connect("127.0.0.1", port, &options).is_err());
    assert!(start.elapsed() < Duration::from_secs(5));
}

#[test]
fn grpc_client_calls_unary_and_streaming_methods() {
    let _s = serial();
    let port = free_port();
    let flaky = Arc::new(AtomicUsize::new(0));
    let _server = serve(port, {
        let flaky = Arc::clone(&flaky);
        move |app| grpc_app(app, flaky)
    });

    let options = grpc::ClientOptions::default();
    let mut client = grpc::Client::connect("127.0.0.1", port, &options).unwrap();
    assert!(!client.is_dead());

    // Unary: headers, one message, OK.
    let mut call = client
        .call("/test.Echo/Say", b"hi", Some(Duration::from_secs(5)))
        .unwrap();
    assert!(call.await_headers().unwrap());
    assert!(call.is_committed());
    assert!(!call.is_refused());
    assert_eq!(call.recv().unwrap(), Some(&b"echo:hi"[..]));
    assert_eq!(call.recv().unwrap(), None);
    assert_eq!(call.finish(), Ok(()));
    assert_eq!(call.status(), Status::Ok);
    assert_eq!(call.retry_pushback_ms(), None);
    call.cancel(); // After the end: no effect.
    drop(call);

    // A failing status with its message, then a bare status.
    let mut call = client.call("/test.Echo/Deny", b"", None).unwrap();
    assert_eq!(
        call.finish(),
        Err(GrpcError::new(Status::PermissionDenied, "not for you"))
    );
    drop(call);
    let mut call = client.call_retry("/test.Echo/Bare", b"", None, 1).unwrap();
    assert_eq!(call.finish().unwrap_err().status, Status::NotFound);
    drop(call);

    // A panicking handler is INTERNAL; the server keeps serving.
    let mut call = client.call("/test.Echo/Panic", b"", None).unwrap();
    assert_eq!(call.finish().unwrap_err().status, Status::Internal);
    drop(call);

    // Unregistered and unknown methods.
    let mut call = client.call("/test.Echo/Gone", b"", None).unwrap();
    assert_eq!(call.finish().unwrap_err().status, Status::Unimplemented);
    drop(call);

    // Server streaming with a deadline.
    let mut call = client
        .call("/test.Echo/Count", b"abc", Some(Duration::from_secs(5)))
        .unwrap();
    let mut got = Vec::new();
    while let Some(m) = call.recv().unwrap() {
        got.push(String::from_utf8_lossy(m).into_owned());
    }
    assert_eq!(got, ["0:true", "1:true", "2:true"]);
    assert_eq!(call.finish(), Ok(()));
    drop(call);

    // Streaming that ends with a status, a message and "do not retry".
    let mut call = client.call("/test.Echo/Count", b"fail", None).unwrap();
    let mut n = 0;
    while let Some(m) = call.recv().unwrap() {
        assert_eq!(m, format!("{n}:false").as_bytes());
        n += 1;
    }
    assert_eq!(n, 4);
    assert_eq!(
        call.finish(),
        Err(GrpcError::new(Status::Aborted, "counted to four"))
    );
    assert_eq!(call.retry_pushback_ms(), Some(-1));
    drop(call);

    // A panicking streaming handler ends its call with INTERNAL.
    let mut call = client.call("/test.Echo/StreamPanic", b"", None).unwrap();
    assert_eq!(call.finish().unwrap_err().status, Status::Internal);
    drop(call);

    // The standard health service: 1 SERVING, 2 NOT_SERVING.
    for (service, expect) in [("", 1), ("test.Up", 1), ("test.Echo", 2)] {
        let mut call = client
            .call(
                "/grpc.health.v1.Health/Check",
                &health_request(service),
                None,
            )
            .unwrap();
        let response = call.recv().unwrap().map(<[u8]>::to_vec).unwrap();
        assert_eq!(health_status(&response), expect, "service {service:?}");
        assert_eq!(call.finish(), Ok(()));
    }
    // A service with no recorded status is NOT_FOUND.
    let mut call = client
        .call(
            "/grpc.health.v1.Health/Check",
            &health_request("nobody"),
            None,
        )
        .unwrap();
    assert_eq!(call.finish().unwrap_err().status, Status::NotFound);
    drop(call);
    // Interior NUL in a method name is refused before any C call.
    assert!(matches!(
        client.call("/a\0b", b"", None),
        Err(Error::InteriorNul(_))
    ));
    // A call dropped before it ended is cancelled, and the connection
    // serves the next call: frames of the cancelled stream are skipped.
    drop(client.call("/test.Echo/Count", b"abcdef", None).unwrap());
    let mut call = client
        .call("/test.Echo/Say", b"after cancel", None)
        .unwrap();
    assert_eq!(call.recv().unwrap(), Some(&b"echo:after cancel"[..]));
    assert_eq!(call.finish(), Ok(()));
    drop(call);
    // A request larger than the initial 65535-byte window.
    let big = vec![b'x'; 200_000];
    let mut call = client.call("/test.Echo/Say", &big, None).unwrap();
    assert_eq!(call.recv().unwrap().map(<[u8]>::len), Some(big.len() + 5));
    assert_eq!(call.finish(), Ok(()));
    drop(call);
    drop(client);

    // Nothing listens here.
    let dead = free_port();
    let quick = grpc::ClientOptions {
        connect_timeout: Some(Duration::from_millis(500)),
        authority: Some("example.test".into()),
        ..Default::default()
    };
    assert!(grpc::Client::connect("127.0.0.1", dead, &quick).is_err());
}

#[test]
fn grpc_channel_balances_and_retries() {
    let _s = serial();
    let port = free_port();
    let flaky = Arc::new(AtomicUsize::new(0));
    let _server = serve(port, {
        let flaky = Arc::clone(&flaky);
        move |app| grpc_app(app, flaky)
    });
    let target = format!("ipv4:127.0.0.1:{port}");

    // No retry policy: a failing status is returned as is.
    let mut plain = grpc::Channel::connect(&target, &grpc::ChannelOptions::default()).unwrap();
    assert_eq!(plain.state(), grpc::ChannelState::Idle);
    assert_eq!(
        plain.unary("/test.Echo/Say", b"one", Some(Duration::from_secs(5))),
        Ok(Some(b"echo:one".to_vec()))
    );
    assert_eq!(plain.state(), grpc::ChannelState::Ready);
    assert_eq!(
        plain.unary("/test.Echo/Deny", b"", None),
        Err(GrpcError::new(Status::PermissionDenied, "not for you"))
    );
    assert_eq!(
        plain
            .unary("/test.Echo/Flaky", b"", None)
            .unwrap_err()
            .status,
        Status::Unavailable
    );
    assert_eq!(flaky.load(Ordering::SeqCst), 1);
    assert_eq!(
        plain.unary("/bad\0method", b"", None).unwrap_err().status,
        Status::InvalidArgument
    );
    // Streaming through the channel.
    let mut call = plain.call("/test.Echo/Count", b"ab", None).unwrap();
    assert_eq!(call.recv().unwrap(), Some(&b"0:false"[..]));
    assert_eq!(call.recv().unwrap(), Some(&b"1:false"[..]));
    assert_eq!(call.recv().unwrap(), None);
    assert_eq!(call.finish(), Ok(()));
    assert_eq!(call.attempts(), 1);
    call.cancel();
    drop(call);
    // Service config: an invalid one is rejected and changes nothing.
    assert!(plain.apply_service_config_json("{not json").is_err());
    assert!(plain
        .apply_service_config_json(r#"{"methodConfig":[{"name":[{"service":"test.Echo"}],"retryPolicy":{"maxAttempts":1}}]}"#)
        .is_err());
    assert!(plain.apply_service_config_json("a\0b").is_err());
    flaky.store(0, Ordering::SeqCst);
    plain
        .apply_service_config_json(
            r#"{"loadBalancingConfig":[{"round_robin":{}}],
                "methodConfig":[{"name":[{"service":"test.Echo","method":"Flaky"}],
                  "retryPolicy":{"maxAttempts":3,"initialBackoff":"0.01s","maxBackoff":"0.05s",
                                 "backoffMultiplier":2,"retryableStatusCodes":["UNAVAILABLE"]}}]}"#,
        )
        .unwrap();
    assert_eq!(
        plain.unary("/test.Echo/Flaky", b"", Some(Duration::from_secs(5))),
        Ok(Some(b"second time".to_vec()))
    );
    assert_eq!(flaky.load(Ordering::SeqCst), 2);
    // A call dropped before its end is cancelled, and the channel serves
    // the next call.
    drop(plain.call("/test.Echo/Count", b"abcdef", None).unwrap());
    assert_eq!(
        plain.unary("/test.Echo/Say", b"next", Some(Duration::from_secs(5))),
        Ok(Some(b"echo:next".to_vec()))
    );
    drop(plain);

    // The same policy through the options, observed on a call.
    flaky.store(0, Ordering::SeqCst);
    let options = grpc::ChannelOptions {
        lb_policy: grpc::LbPolicy::RoundRobin,
        retry_policy: Some(grpc::RetryPolicy {
            max_attempts: 3,
            initial_backoff: Duration::from_millis(10),
            max_backoff: Duration::from_millis(50),
            backoff_multiplier: 2.0,
            retryable: vec![Status::Unavailable],
        }),
        retry_throttle: Some(grpc::RetryThrottle {
            max_tokens: 10.0,
            token_ratio: 0.5,
        }),
        connect_timeout: Some(Duration::from_secs(2)),
        ..Default::default()
    };
    let mut retrying = grpc::Channel::connect(&target, &options).unwrap();
    let mut call = retrying
        .call("/test.Echo/Flaky", b"", Some(Duration::from_secs(5)))
        .unwrap();
    assert_eq!(call.recv().unwrap(), Some(&b"second time"[..]));
    assert_eq!(call.finish(), Ok(()));
    assert_eq!(call.attempts(), 2);
    drop(call);
    drop(retrying);

    // A retry policy or throttle outside the gRFC A6 limits is refused.
    let good_policy = grpc::RetryPolicy {
        max_attempts: 3,
        initial_backoff: Duration::from_millis(10),
        max_backoff: Duration::from_millis(50),
        backoff_multiplier: 2.0,
        retryable: vec![Status::Unavailable],
    };
    let bad_policies = [
        grpc::RetryPolicy {
            max_attempts: 1,
            ..good_policy.clone()
        },
        grpc::RetryPolicy {
            initial_backoff: Duration::ZERO,
            ..good_policy.clone()
        },
        grpc::RetryPolicy {
            max_backoff: Duration::ZERO,
            ..good_policy.clone()
        },
        grpc::RetryPolicy {
            backoff_multiplier: 0.0,
            ..good_policy.clone()
        },
        grpc::RetryPolicy {
            backoff_multiplier: f64::NAN,
            ..good_policy.clone()
        },
        grpc::RetryPolicy {
            retryable: Vec::new(),
            ..good_policy.clone()
        },
    ];
    for policy in bad_policies {
        let options = grpc::ChannelOptions {
            retry_policy: Some(policy.clone()),
            ..Default::default()
        };
        assert!(
            grpc::Channel::connect(&target, &options).is_err(),
            "{policy:?}"
        );
    }
    for (max_tokens, token_ratio) in [(0.0, 0.5), (1001.0, 0.5), (10.0, 0.0), (f64::NAN, 0.5)] {
        let options = grpc::ChannelOptions {
            retry_policy: Some(good_policy.clone()),
            retry_throttle: Some(grpc::RetryThrottle {
                max_tokens,
                token_ratio,
            }),
            ..Default::default()
        };
        assert!(
            grpc::Channel::connect(&target, &options).is_err(),
            "throttle {max_tokens} {token_ratio}"
        );
    }

    // Bad targets are refused; a dead backend fails fast.
    assert!(grpc::Channel::connect("unknown-scheme:x", &grpc::ChannelOptions::default()).is_err());
    assert!(grpc::Channel::connect("a\0b", &grpc::ChannelOptions::default()).is_err());
    let quick = grpc::ChannelOptions {
        connect_timeout: Some(Duration::from_millis(300)),
        ..Default::default()
    };
    let mut dead =
        grpc::Channel::connect(&format!("ipv4:127.0.0.1:{}", free_port()), &quick).unwrap();
    assert_eq!(
        dead.unary("/test.Echo/Say", b"", Some(Duration::from_secs(2)))
            .unwrap_err()
            .status,
        Status::Unavailable
    );
    assert_eq!(dead.state(), grpc::ChannelState::TransientFailure);
}

struct DropCounter(Arc<AtomicUsize>);

impl Drop for DropCounter {
    fn drop(&mut self) {
        self.0.fetch_add(1, Ordering::SeqCst);
    }
}

fn plain_unary(
    _: &cwist::Request<'_>,
    _: &mut cwist::Response<'_>,
    message: &[u8],
) -> Result<Vec<u8>, GrpcError> {
    if message == b"deny" {
        return Err(Status::FailedPrecondition.into());
    }
    let mut out = b"fn:".to_vec();
    out.extend_from_slice(message);
    Ok(out)
}

fn plain_stream(stream: &mut grpc::ServerStream<'_>) {
    let request = stream
        .recv()
        .unwrap()
        .map(<[u8]>::to_vec)
        .unwrap_or_default();
    for chunk in request.chunks(2) {
        if stream.send(chunk).is_err() {
            return;
        }
    }
}

#[test]
fn grpc_handlers_are_released_when_their_registration_ends() {
    let _s = serial();
    let port = free_port();
    let drops = Arc::new(AtomicUsize::new(0));
    let entered = Arc::new(AtomicUsize::new(0));
    let (dropped, running) = (drops.clone(), entered.clone());
    let server = serve(port, move |app| {
        app.use_http2(true).unwrap();
        let unary = |drops: &Arc<AtomicUsize>, tag: &'static str| {
            let guard = DropCounter(drops.clone());
            move |_: &cwist::Request<'_>, _: &mut cwist::Response<'_>, _: &[u8]| {
                let _keep = &guard;
                Ok(tag.as_bytes().to_vec())
            }
        };
        // Registering a method again releases the handler it replaces.
        app.grpc_unary("test.Own", "Twice", unary(&dropped, "first"))
            .unwrap();
        assert_eq!(dropped.load(Ordering::SeqCst), 0);
        app.grpc_unary("test.Own", "Twice", unary(&dropped, "second"))
            .unwrap();
        assert_eq!(dropped.load(Ordering::SeqCst), 1);
        // Unregistering releases it at once when no call is running.
        app.grpc_unary("test.Own", "Gone", unary(&dropped, "gone"))
            .unwrap();
        app.grpc_unregister("test.Own", "Gone").unwrap();
        assert_eq!(dropped.load(Ordering::SeqCst), 2);
        // A refused registration releases the handler before it returns:
        // an empty name here, a name CWIST never sees there.
        assert!(app.grpc_unary("", "X", unary(&dropped, "x")).is_err());
        assert_eq!(dropped.load(Ordering::SeqCst), 3);
        assert!(app
            .grpc_unary("bad\0svc", "X", unary(&dropped, "x"))
            .is_err());
        assert_eq!(dropped.load(Ordering::SeqCst), 4);

        let guard = DropCounter(dropped.clone());
        app.grpc_stream("test.Own", "Slow", move |stream| {
            let _keep = &guard;
            running.fetch_add(1, Ordering::SeqCst);
            let _ = stream.recv();
            // Outlive the server: the closure must stay valid until this
            // returns.
            thread::sleep(Duration::from_millis(400));
            let _ = stream.send(b"late");
            running.fetch_add(1, Ordering::SeqCst);
        })
        .unwrap();
        let guard = DropCounter(dropped.clone());
        assert!(app
            .grpc_stream("", "X", move |_| {
                let _keep = &guard;
            })
            .is_err());
        assert_eq!(dropped.load(Ordering::SeqCst), 5);

        // Plain functions own nothing.
        app.grpc_unary_fn("test.Fn", "Say", plain_unary).unwrap();
        app.grpc_stream_fn("test.Fn", "Split", plain_stream)
            .unwrap();
        assert!(app.grpc_unary_fn("bad\0svc", "X", plain_unary).is_err());
        assert!(app.grpc_stream_fn("bad\0svc", "X", plain_stream).is_err());
    });

    let options = grpc::ClientOptions::default();
    let mut client = grpc::Client::connect("127.0.0.1", port, &options).unwrap();
    let mut call = client.call("/test.Own/Twice", b"", None).unwrap();
    assert_eq!(call.recv().unwrap(), Some(&b"second"[..]));
    assert_eq!(call.finish(), Ok(()));
    drop(call);
    let mut call = client.call("/test.Own/Gone", b"", None).unwrap();
    assert_eq!(call.finish().unwrap_err().status, Status::Unimplemented);
    drop(call);
    let mut call = client.call("/test.Fn/Say", b"hi", None).unwrap();
    assert_eq!(call.recv().unwrap(), Some(&b"fn:hi"[..]));
    assert_eq!(call.finish(), Ok(()));
    drop(call);
    let mut call = client.call("/test.Fn/Say", b"deny", None).unwrap();
    assert_eq!(
        call.finish().unwrap_err().status,
        Status::FailedPrecondition
    );
    drop(call);
    let mut call = client.call("/test.Fn/Split", b"abcde", None).unwrap();
    let mut parts = Vec::new();
    while let Some(m) = call.recv().unwrap() {
        parts.push(m.to_vec());
    }
    assert_eq!(parts, [&b"ab"[..], b"cd", b"e"]);
    assert_eq!(call.finish(), Ok(()));
    drop(call);

    // Start a streaming call and stop the server while its handler runs.
    let call = client.call("/test.Own/Slow", b"go", None).unwrap();
    let deadline = Instant::now() + Duration::from_secs(5);
    while entered.load(Ordering::SeqCst) == 0 {
        assert!(Instant::now() < deadline, "the handler did not start");
        thread::sleep(Duration::from_millis(5));
    }
    drop(call);
    drop(client);
    assert_eq!(drops.load(Ordering::SeqCst), 5);
    drop(server);
    // The replaced unary handler and the streaming handler are released
    // once the app is gone and the last call has returned, never before
    // the handler has finished.
    let deadline = Instant::now() + Duration::from_secs(10);
    while drops.load(Ordering::SeqCst) < 7 {
        assert!(Instant::now() < deadline, "handlers were not released");
        thread::sleep(Duration::from_millis(10));
    }
    assert_eq!(entered.load(Ordering::SeqCst), 2);
    assert_eq!(drops.load(Ordering::SeqCst), 7);
}

#[test]
fn app_http3_route_reaches_the_quic_connection() {
    let _s = serial();
    // This app uses the same port for TCP and the dual-stack QUIC socket.
    let port = (0..16)
        .map(|_| free_port())
        .find(|&port| match UdpSocket::bind(("::", port)) {
            Ok(_) => true,
            Err(err) if err.kind() == std::io::ErrorKind::AddrInUse => false,
            Err(err) => panic!("UDP bind failed: {err}"),
        })
        .expect("no port available for both TCP and UDP");
    let datagrams = Arc::new(Mutex::new(Vec::<Vec<u8>>::new()));
    let seen = Arc::clone(&datagrams);
    let _server = serve(port, move |app| {
        app.use_http3(true).unwrap();
        let mut h3 = app.http3().expect("HTTP/3 context");
        h3.set_datagram_enabled(true);
        h3.set_push_enabled(true);
        h3.set_idle_timeout(Duration::from_secs(5));
        h3.on_datagram_conn(move |conn, data| {
            let mut reply = b"re:".to_vec();
            reply.extend_from_slice(data);
            let _ = conn.send_datagram(&reply);
            seen.lock().unwrap().push(data.to_vec());
        });
        app.get("/h3", |req, res| {
            let conn = req.quic_conn();
            let sent = conn.map(|c| c.send_datagram(b"from-handler").is_ok());
            let pushed = req.http3_push("/pushed.css", Some("text/css")).is_ok();
            res.set_body(format!("{:?} {pushed}", sent)).unwrap();
        })
        .unwrap();
    });

    // Over HTTP/1.1 the same route has no QUIC connection.
    let client = HttpClient::new().unwrap();
    let res = client
        .request(
            Method::Get,
            &format!("http://127.0.0.1:{port}/h3"),
            None,
            None,
        )
        .unwrap();
    assert_eq!(text(&res), "None false");

    let mut h3 = Http3Client::new().unwrap();
    h3.set_server("127.0.0.1", port).unwrap();
    h3.set_insecure(true);
    h3.set_timeout(Duration::from_secs(10));
    h3.set_connect_timeout(Duration::from_secs(5));
    h3.enable_datagrams(true).unwrap();
    let res = h3.request(Method::Get, "/h3", None, None).unwrap();
    assert_eq!(res.status(), 200);
    let body = text(&res);
    assert!(body.starts_with("Some(true)"), "{body}");

    // The handler's datagram and the echo of ours arrive; requests drive
    // the client engine.
    h3.send_datagram(b"ping").unwrap();
    let deadline = Instant::now() + Duration::from_secs(10);
    let mut got = Vec::new();
    while !(got.contains(&b"from-handler".to_vec()) && got.contains(&b"re:ping".to_vec())) {
        assert!(Instant::now() < deadline, "datagrams missing: {got:?}");
        let _ = h3.request(Method::Get, "/ping", None, None).unwrap();
        while let Some(d) = h3.recv_datagram(1200) {
            got.push(d);
        }
        thread::sleep(Duration::from_millis(20));
    }
    assert_eq!(*datagrams.lock().unwrap(), [b"ping".to_vec()]);
}

// ---------------------------------------------------------------------
// HTTP client
// ---------------------------------------------------------------------

#[test]
fn http_client_against_the_binding_server() {
    let _s = serial();
    let port = free_port();
    let _server = serve(port, |app| {
        app.post("/echo", |req, res| {
            res.add_header("x-method", "post").unwrap();
            res.add_header("x-token", req.header("x-token").unwrap_or(""))
                .unwrap();
            res.set_body(req.body()).unwrap();
        })
        .unwrap();
        app.get("/old", |_, res| {
            res.set_status(302);
            res.add_header("Location", "/ping").unwrap();
        })
        .unwrap();
        app.get("/slow", |_, res| {
            thread::sleep(Duration::from_millis(1500));
            res.set_body("late").unwrap();
        })
        .unwrap();
    });
    let base = format!("http://127.0.0.1:{port}");

    let mut client = HttpClient::new().unwrap();
    let res = client
        .request(Method::Get, &format!("{base}/ping"), None, None)
        .unwrap();
    assert_eq!((res.status(), text(&res).as_str()), (200, "pong"));

    let mut headers = Headers::new();
    headers.add("X-Token", "s3cret").unwrap();
    let res = client
        .request(
            Method::Post,
            &format!("{base}/echo"),
            Some(&headers),
            Some(b"bin\0ary"),
        )
        .unwrap();
    assert_eq!(res.status(), 200);
    assert_eq!(res.body(), b"bin\0ary");
    assert_eq!(res.header("x-method"), Some("post"));
    assert_eq!(res.header("x-token"), Some("s3cret"));

    // Redirects are followed by default and can be turned off.
    let res = client
        .request(Method::Get, &format!("{base}/old"), None, None)
        .unwrap();
    assert_eq!((res.status(), text(&res).as_str()), (200, "pong"));
    client.set_follow_redirects(false);
    let res = client
        .request(Method::Get, &format!("{base}/old"), None, None)
        .unwrap();
    assert_eq!(res.status(), 302);
    assert_eq!(res.header("location"), Some("/ping"));

    let res = client
        .request(Method::Get, &format!("{base}/missing"), None, None)
        .unwrap();
    assert_eq!(res.status(), 404);

    // The timeout ends a slow request with an error.
    client.set_timeout(Duration::from_millis(300));
    assert!(client
        .request(Method::Get, &format!("{base}/slow"), None, None)
        .is_err());
    client.set_timeout(Duration::from_secs(10));

    // file:// is refused until a root is set, and only below that root.
    let dir = PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join("clients_rpc_files");
    std::fs::create_dir_all(&dir).unwrap();
    let file = dir.join("note.txt");
    std::fs::write(&file, "from disk").unwrap();
    let file_url = format!("file://{}", file.to_str().unwrap());
    assert!(client.request(Method::Get, &file_url, None, None).is_err());
    client.set_file_root(Some(dir.to_str().unwrap())).unwrap();
    let res = client.request(Method::Get, &file_url, None, None).unwrap();
    assert_eq!(text(&res), "from disk");
    assert!(client
        .request(Method::Get, "file:///etc/hostname", None, None)
        .is_err());
    client.set_file_root(None).unwrap();
    assert!(client.request(Method::Get, &file_url, None, None).is_err());

    // Alt-Svc cache settings and string checks.
    client.enable_altsvc(true);
    client
        .set_altsvc_db(Some(dir.join("altsvc.txt").to_str().unwrap()))
        .unwrap();
    client.set_altsvc_db(None).unwrap();
    client.enable_altsvc(false);
    client.set_ca_bundle(None).unwrap();
    assert!(client.set_ca_bundle(Some("a\0b")).is_err());
    assert!(client.set_file_root(Some("a\0b")).is_err());
    assert!(matches!(
        client.request(Method::Get, "http://a\0b/", None, None),
        Err(Error::InteriorNul(_))
    ));
    // A refused connection is an error, not a response.
    let dead = free_port();
    assert!(client
        .request(
            Method::Get,
            &format!("http://127.0.0.1:{dead}/"),
            None,
            None
        )
        .is_err());

    // One client shared by threads: requests are serialized by CWIST.
    let client = Arc::new(client);
    let workers: Vec<_> = (0..4)
        .map(|_| {
            let client = Arc::clone(&client);
            let url = format!("{base}/ping");
            thread::spawn(move || {
                let res = client.request(Method::Get, &url, None, None).unwrap();
                text(&res)
            })
        })
        .collect();
    for w in workers {
        assert_eq!(w.join().unwrap(), "pong");
    }
}

// ---------------------------------------------------------------------
// HTTP/3
// ---------------------------------------------------------------------

#[test]
fn sub_millisecond_connect_timeout_is_not_the_default() {
    let _s = serial();
    // The kernel accepts the TCP connection, but nothing answers the TLS
    // handshake, so only a timeout ends the request.
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let url = format!("https://{}/", listener.local_addr().unwrap());
    let mut client = HttpClient::new().unwrap();
    client.set_timeout(Duration::from_secs(10));
    client.set_connect_timeout(Duration::from_micros(500));
    let start = Instant::now();
    assert!(client.request(Method::Get, &url, None, None).is_err());
    assert!(start.elapsed() < Duration::from_secs(5));
}

#[test]
fn http3_server_and_client_exchange_requests_and_datagrams() {
    let _s = serial();
    let mut server = Http3Server::ephemeral().unwrap();
    server.set_early_data(false);
    server.set_early_data_guard(true);
    server.set_push_enabled(true);
    server.set_datagram_enabled(true);
    server.set_idle_timeout(Duration::from_secs(5));
    server.set_handshake_timeout(Duration::from_secs(5));
    server.set_ping_period(Duration::ZERO);
    server.set_noprogress_timeout(Duration::from_secs(30));
    assert!(server
        .reload("/definitely/missing.pem", "/definitely/missing.key")
        .is_err());
    assert!(server.last_close_error().is_none());

    let datagrams = Arc::new(Mutex::new(Vec::<(QuicConn, Vec<u8>)>::new()));
    // Replaced by the connection-aware callback below.
    server.on_datagram(|_| {});
    server.on_datagram_conn({
        let datagrams = Arc::clone(&datagrams);
        move |conn, data| {
            let mut reply = b"re:".to_vec();
            reply.extend_from_slice(data);
            let _ = conn.send_datagram(&reply);
            datagrams.lock().unwrap().push((conn, data.to_vec()));
        }
    });

    let udp = UdpSocket::bind("127.0.0.1:0").unwrap();
    let port = udp.local_addr().unwrap().port();
    let stop = server.stop_handle();
    let serving = thread::spawn(move || {
        let mut pushes = Vec::new();
        let result = server.serve(&udp, |req, res| {
            if req.path() == Some("/panic") {
                panic!("http3 handler");
            }
            pushes.push(req.push("/pushed.css", Some("text/css")).is_ok());
            res.add_header("x-h3", "yes").unwrap();
            let mut body = format!("{:?} {} ", req.method(), req.path().unwrap_or("")).into_bytes();
            body.extend_from_slice(req.body());
            res.set_body(&body).unwrap();
        });
        (result, pushes.len(), server)
    });

    let mut client = Http3Client::new().unwrap();
    client.set_server("127.0.0.1", port).unwrap();
    client.set_insecure(true);
    client.set_timeout(Duration::from_secs(10));
    client.set_connect_timeout(Duration::from_secs(5));
    client.set_max_retries(2);
    client.set_retry_delay(Duration::from_millis(100));
    client.enable_0rtt(false);
    client.enable_datagrams_unchecked(false);
    client.enable_datagrams(true).unwrap();
    assert_eq!(client.datagram_stats(), Default::default());
    assert!(client.recv_datagram(64).is_none());
    assert!(client.set_server("a\0b", port).is_err());

    let res = client.request(Method::Get, "/hello", None, None).unwrap();
    assert_eq!(res.status(), 200);
    assert_eq!(text(&res), "Get /hello ");
    assert_eq!(res.header("x-h3"), Some("yes"));
    let mut headers = Headers::new();
    headers.add("x-extra", "1").unwrap();
    let res = client
        .request(Method::Post, "/submit", Some(&headers), Some(b"payload"))
        .unwrap();
    assert_eq!(text(&res), "Post /submit payload");
    let res = client.request(Method::Get, "/panic", None, None).unwrap();
    assert_eq!(res.status(), 500);

    // A connection is open now, so the datagram mode can no longer change.
    assert!(client.enable_datagrams(false).is_err());
    assert!(client.enable_datagram_channel(true).is_err());
    assert!(client.enable_datagram_channel_unchecked(true).is_err());

    // Datagram to the server; a request then drives the client engine so
    // the echo can arrive.
    client.send_datagram(b"ping-1").unwrap();
    let deadline = Instant::now() + Duration::from_secs(10);
    let echo = loop {
        let _ = client.request(Method::Get, "/hello", None, None).unwrap();
        if let Some(d) = client.recv_datagram(1200) {
            break d;
        }
        assert!(Instant::now() < deadline, "no datagram echo");
        thread::sleep(Duration::from_millis(20));
    };
    assert_eq!(echo, b"re:ping-1");
    let stats = client.datagram_stats();
    assert_eq!(
        (stats.enqueued, stats.dequeued, stats.queue_depth),
        (1, 1, 0)
    );
    let seen = datagrams.lock().unwrap().clone();
    assert_eq!(seen.len(), 1);
    assert_eq!(seen[0].1, b"ping-1");
    let conn = seen[0].0;

    drop(client);
    stop.stop();
    let (result, handled, server) = serving.join().unwrap();
    result.unwrap();
    assert!(handled >= 3);
    // The connection is gone: a kept identifier fails instead of crashing.
    assert!(conn.send_datagram(b"late").is_err());
    assert!(conn.send_datagram(b"").is_err());
    let _ = server.last_close_error();
    drop(server);
    // The stop handle may outlive the server.
    stop.stop();
}
