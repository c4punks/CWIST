//! Work package 2 (App) in memory: every route form, the mux, endpoint
//! options, configuration, assets, sessions, flash, CSRF, WAF, compression,
//! rate limiting, health probes, metrics, the response cache, the logger,
//! the test client and the remaining dispatch forms.

use cwist::healthz::{self, HealthStatus};
use cwist::metrics::{self, Metric};
use cwist::{
    middleware, App, Bdr, BdrCursor, Config, EndpointOpts, Error, LogLevel, Logger, Method, Next,
    OwnedResponse, ParsedRequest, QueryMap, Request, Response, Router, StreamError, StreamRequest,
    TestClient, TestRequest,
};
use std::ffi::CStr;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};

fn request(method: &str, target: &str, extra: &str, body: &str) -> Vec<u8> {
    format!(
        "{method} {target} HTTP/1.1\r\nHost: localhost\r\n{extra}Content-Length: {}\r\n\r\n{body}",
        body.len()
    )
    .into_bytes()
}

fn send(app: &App, method: &str, target: &str, extra: &str, body: &str) -> String {
    String::from_utf8_lossy(
        &app.dispatch(&request(method, target, extra, body))
            .expect("dispatch"),
    )
    .into_owned()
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

/// The metrics registry, the rate limiter and the probe registry are
/// process-wide; tests that read them run one at a time.
fn global() -> MutexGuard<'static, ()> {
    static GLOBAL: Mutex<()> = Mutex::new(());
    GLOBAL.lock().unwrap_or_else(|p| p.into_inner())
}

fn hello(_: &Request<'_>, res: &mut Response<'_>) {
    res.set_body("hello").unwrap();
}

fn echo_method(req: &Request<'_>, res: &mut Response<'_>) {
    res.set_body(req.method().as_str()).unwrap();
}

fn tag(req: &mut Request<'_>, res: &mut Response<'_>, next: Next<'_>) {
    res.add_header("X-Tag", "fn").unwrap();
    next.run(req, res);
}

#[test]
fn context_free_routes_cover_every_method_and_variant() {
    let mut app = App::new().unwrap();
    for method in [
        Method::Get,
        Method::Post,
        Method::Put,
        Method::Delete,
        Method::Patch,
    ] {
        app.route_fn(method, "/plain", echo_method).unwrap();
        app.route_fn_opt(method, "/opt", EndpointOpts::FIXED, echo_method)
            .unwrap();
        app.route_fn_named(
            method,
            "/named/:id",
            &format!("named-{}", method.as_str()),
            echo_method,
        )
        .unwrap();
    }
    app.route_fn(Method::Get, "/closure", |_, res| {
        res.set_body("closure").unwrap()
    })
    .unwrap();
    app.use_middleware_fn(tag);

    for m in ["GET", "POST", "PUT", "DELETE", "PATCH"] {
        for target in ["/plain", "/opt", "/named/7"] {
            let out = send(&app, m, target, "", "");
            assert_eq!(status(&out), 200, "{m} {target}: {out}");
            assert_eq!(body(&out), m);
            assert!(out.contains("X-Tag: fn"), "{out}");
        }
    }
    assert_eq!(body(&send(&app, "GET", "/closure", "", "")), "closure");

    // Methods without a context-free C form are refused, not mis-registered.
    assert!(matches!(
        app.route_fn(Method::Head, "/h", hello),
        Err(Error::Route { .. })
    ));
    assert!(matches!(
        app.route_fn(Method::Get, "/nul\0", hello),
        Err(Error::InteriorNul(_))
    ));

    let mut params = QueryMap::new().unwrap();
    params.set("id", "a b").unwrap();
    assert_eq!(
        app.url_for("named-GET", Some(&params)).as_deref(),
        Some("/named/a%20b")
    );
    assert_eq!(app.url_for("missing", None), None);
    assert_eq!(app.url_for("nul\0", None), None);
}

#[test]
fn a_panicking_context_free_handler_answers_500() {
    let mut app = App::new().unwrap();
    app.route_fn(Method::Get, "/boom", |_, _| panic!("handler failure"))
        .unwrap();
    app.route_fn(Method::Get, "/ok", hello).unwrap();
    assert_eq!(status(&send(&app, "GET", "/boom", "", "")), 500);
    assert_eq!(body(&send(&app, "GET", "/ok", "", "")), "hello");
}

#[test]
fn context_free_error_handlers() {
    let mut app = App::new().unwrap();
    app.route_fn(Method::Get, "/only-get", hello).unwrap();
    // An error handler writes the whole answer, status included.
    app.on_status_fn(404, |req, res, code| {
        res.set_status(code);
        res.set_body(format!("status {code} for {}", req.path().unwrap_or("?")))
            .unwrap();
    });
    app.on_error_fn(|_, res, code| {
        res.set_status(code);
        res.set_body(format!("global {code}")).unwrap();
    });
    let missing = send(&app, "GET", "/nowhere", "", "");
    assert_eq!(status(&missing), 404, "{missing}");
    assert_eq!(body(&missing), "status 404 for /nowhere");
    let wrong_method = send(&app, "POST", "/only-get", "", "");
    assert_eq!(status(&wrong_method), 405, "{wrong_method}");
    assert_eq!(body(&wrong_method), "global 405");

    // A panicking error handler still answers.
    let mut app = App::new().unwrap();
    app.on_error_fn(|_, _, _| panic!("error handler failure"));
    assert_eq!(status(&send(&app, "GET", "/nowhere", "", "")), 500);
}

#[test]
fn endpoint_options_report_their_flags() {
    let both = EndpointOpts::FIXED | EndpointOpts::FILE;
    assert!(both.contains(EndpointOpts::FIXED));
    assert!(both.contains(EndpointOpts::FILE));
    assert!(!EndpointOpts::DEFAULT.contains(EndpointOpts::FILE));
    assert!(!EndpointOpts::PUBLIC_FIXED.contains(EndpointOpts::FIXED));
}

#[test]
fn mux_routes_groups_and_route_middleware() {
    let mut router = Router::new().unwrap();
    router
        .handle_fn(Method::Get, "/items/:id", |req, res| {
            res.set_body(format!("item {}", req.param("id").unwrap_or("?")))
                .unwrap();
        })
        .unwrap();
    {
        let mut api = router.group("/api").unwrap();
        api.handle_fn(Method::Post, "things", echo_method).unwrap();
        assert!(matches!(
            api.handle_fn(Method::Get, "x\0", hello),
            Err(Error::InteriorNul(_))
        ));
    }
    router
        .find_route(Method::Get, "/items/1")
        .expect("route")
        .use_middleware_fn(tag);
    assert!(router.find_route(Method::Get, "/absent").is_none());

    let mut req = ParsedRequest::parse(&request("GET", "/items/42", "", "")).unwrap();
    let mut res = OwnedResponse::new().unwrap();
    assert!(router.serve(&mut req, &mut res));
    assert_eq!(res.body(), b"item 42");
    assert_eq!(res.header("X-Tag"), Some("fn"));

    let mut req = ParsedRequest::parse(&request("POST", "/api/things", "", "")).unwrap();
    let mut res = OwnedResponse::new().unwrap();
    assert!(router.serve(&mut req, &mut res));
    assert_eq!(res.body(), b"POST");
    assert_eq!(res.header("X-Tag"), None);

    let mut req = ParsedRequest::parse(&request("GET", "/absent", "", "")).unwrap();
    let mut res = OwnedResponse::new().unwrap();
    assert!(!router.serve(&mut req, &mut res));
}

#[test]
fn config_reads_files_environment_and_values() {
    let mut cfg = Config::new().unwrap();
    assert_eq!(cfg.get("PORT"), None);
    assert_eq!(cfg.get_int("PORT", 8080), 8080);
    assert!(cfg.get_bool("DEBUG", true));
    cfg.set("PORT", "9000").unwrap();
    cfg.set("DEBUG", "false").unwrap();
    assert_eq!(cfg.get("PORT"), Some("9000"));
    assert_eq!(cfg.get_int("PORT", 0), 9000);
    assert!(!cfg.get_bool("DEBUG", true));
    assert!(matches!(cfg.set("a\0", "b"), Err(Error::InteriorNul(_))));
    assert_eq!(cfg.get_int("a\0", 5), 5);

    let path = std::env::temp_dir().join(format!("cwist-rs-config-{}.env", std::process::id()));
    std::fs::write(&path, "NAME=cwist\nWORKERS=4\n").unwrap();
    cfg.load_file(path.to_str().unwrap()).unwrap();
    std::fs::remove_file(&path).unwrap();
    assert_eq!(cfg.get("NAME"), Some("cwist"));
    assert_eq!(cfg.get_int("WORKERS", 0), 4);
    cfg.load_file("/nonexistent/cwist.env").unwrap();

    // PATH is set in every test environment.
    cfg.load_env(Some("PATH")).unwrap();
    assert!(cfg.get("PATH").is_some());
    cfg.load_env(None).unwrap();
}

#[test]
fn logger_writes_verbatim_and_runs_in_the_background() {
    let mut log = Logger::new("rs-test").unwrap();
    log.set_colors(false);
    log.set_level(LogLevel::Error);
    // Below the level: filtered. Percent signs are not format directives.
    log.debug("100%s %n done").unwrap();
    log.info("info").unwrap();
    log.warn("warn").unwrap();
    log.log(LogLevel::Debug, "generic %d").unwrap();
    log.set_level(LogLevel::Debug);
    log.error("an error line with %s and %n").unwrap();
    assert!(matches!(log.info("nul\0"), Err(Error::InteriorNul(_))));
    assert!(matches!(Logger::new("n\0"), Err(Error::InteriorNul(_))));

    assert!(!Logger::async_active());
    assert!(Logger::async_start(0));
    assert!(Logger::async_active());
    log.info("queued line").unwrap();
    Logger::async_flush();
    Logger::async_stop();
    assert!(!Logger::async_active());
    Logger::async_stop();
}

#[test]
fn response_cache_learns_pins_and_revalidates() {
    let mut bdr = Bdr::new().unwrap();
    assert_eq!(bdr.get("GET", "/a"), None);
    bdr.put("GET", "/a", b"alpha").unwrap();
    bdr.put("GET", "/a", b"alpha").unwrap();
    assert_eq!(bdr.get("GET", "/a").as_deref(), Some(&b"alpha"[..]));
    assert_eq!(bdr.copy_get("GET", "/a").as_deref(), Some(&b"alpha"[..]));
    assert_eq!(
        bdr.get_unpinned("GET", "/a").as_deref(),
        Some(&b"alpha"[..])
    );
    assert_eq!(bdr.copy_get("GET", "/missing"), None);
    assert_eq!(bdr.get("GET", "nul\0"), None);
    assert!(matches!(
        bdr.put("G\0", "/", b"x"),
        Err(Error::InteriorNul(_))
    ));

    bdr.put_fixed("GET", "/fixed", b"fixed body").unwrap();
    assert_eq!(
        bdr.get("GET", "/fixed").as_deref(),
        Some(&b"fixed body"[..])
    );

    let mut cursor = BdrCursor::new();
    for _ in 0..3 {
        assert_eq!(
            bdr.get_with_cursor(&mut cursor, "GET", "/fixed").as_deref(),
            Some(&b"fixed body"[..])
        );
    }
    assert_eq!(
        bdr.get_with_cursor(&mut cursor, "GET", "/a").as_deref(),
        Some(&b"alpha"[..])
    );
    assert_eq!(bdr.get_with_cursor(&mut cursor, "GET", "/missing"), None);

    let calls = Arc::new(AtomicUsize::new(0));
    let dropped = Arc::new(AtomicBool::new(false));
    struct Flag(Arc<AtomicBool>);
    impl Drop for Flag {
        fn drop(&mut self) {
            self.0.store(true, Ordering::SeqCst);
        }
    }
    let (seen, flag) = (calls.clone(), Flag(dropped.clone()));
    bdr.put_revalidatable("GET", "/live", b"v1", move || {
        let _keep = &flag;
        match seen.fetch_add(1, Ordering::SeqCst) {
            0 => None,
            1 => Some(b"v2".to_vec()),
            2 => panic!("revalidation failure"),
            _ => None,
        }
    })
    .unwrap();
    assert_eq!(bdr.get("GET", "/live").as_deref(), Some(&b"v1"[..]));
    assert_eq!(bdr.get("GET", "/live").as_deref(), Some(&b"v2"[..]));
    // A panicking hook keeps the cached bytes.
    assert_eq!(bdr.get("GET", "/live").as_deref(), Some(&b"v2"[..]));
    assert!(calls.load(Ordering::SeqCst) >= 3);

    bdr.set_limits(1 << 20, 60, 1000);
    // Shared across threads: lookups and puts run concurrently.
    let bdr = Arc::new(bdr);
    let workers: Vec<_> = (0..4)
        .map(|i| {
            let bdr = bdr.clone();
            std::thread::spawn(move || {
                let path = format!("/t{i}");
                for _ in 0..200 {
                    bdr.put("GET", &path, b"threaded").unwrap();
                    if let Some(hit) = bdr.get("GET", &path) {
                        assert_eq!(hit, b"threaded");
                    }
                }
            })
        })
        .collect();
    for w in workers {
        w.join().unwrap();
    }
    assert!(!dropped.load(Ordering::SeqCst));
    drop(bdr);
    assert!(
        dropped.load(Ordering::SeqCst),
        "the hook is released with the cache"
    );
}

#[test]
fn test_client_sends_every_request_form_and_keeps_cookies() {
    let mut app = App::new().unwrap();
    for method in [
        Method::Get,
        Method::Post,
        Method::Put,
        Method::Delete,
        Method::Patch,
    ] {
        app.route_with(method, "/echo", EndpointOpts::DEFAULT, None, |req, res| {
            let ct = req.header("Content-Type").unwrap_or("-").to_owned();
            let extra = req.header("X-Extra").unwrap_or("-").to_owned();
            let cookie = req.header("Cookie").unwrap_or("-").to_owned();
            let q = req.query("q").unwrap_or("-").to_owned();
            let mut out = format!(
                "{} ct={ct} x={extra} c={cookie} q={q} body=",
                req.method().as_str()
            )
            .into_bytes();
            out.extend_from_slice(req.body());
            res.set_body(out).unwrap();
        })
        .unwrap();
    }
    app.get("/login", |_, res| {
        res.add_header("Set-Cookie", "sid=abc; Path=/").unwrap();
    })
    .unwrap();
    app.post("/upload", |req, res| {
        let form = req.multipart().expect("multipart");
        let field = form.fields().next().expect("field");
        res.set_body(format!(
            "{}:{}:{}",
            field.name().unwrap_or("?"),
            field.filename().unwrap_or("?"),
            field.data().len()
        ))
        .unwrap();
    })
    .unwrap();

    let mut client = TestClient::new(&app).unwrap();
    let text =
        |r: Option<OwnedResponse>| String::from_utf8(r.expect("response").body().to_vec()).unwrap();

    assert_eq!(text(client.get("/echo?q=1")), "GET ct=- x=- c=- q=1 body=");
    assert_eq!(
        text(client.delete("/echo")),
        "DELETE ct=- x=- c=- q=- body="
    );
    assert_eq!(
        text(client.post("/echo", "p")),
        "POST ct=- x=- c=- q=- body=p"
    );
    assert_eq!(
        text(client.put("/echo", "u")),
        "PUT ct=- x=- c=- q=- body=u"
    );
    assert_eq!(
        text(client.patch("/echo", "a")),
        "PATCH ct=- x=- c=- q=- body=a"
    );
    assert_eq!(
        text(client.post_json("/echo", "{}")),
        "POST ct=application/json x=- c=- q=- body={}"
    );
    let full = TestRequest {
        body: Some(b"bin\0ary"),
        content_type: Some("application/octet-stream"),
        headers: &[("X-Extra", "yes")],
        cookies: &[("once", "1")],
        query_string: Some("q=opt"),
    };
    assert_eq!(
        client.request(Method::Put, "/echo", &full).unwrap().body(),
        b"PUT ct=application/octet-stream x=yes c=once=1 q=opt body=bin\0ary"
    );
    assert_eq!(
        text(client.request(Method::Get, "/echo", &TestRequest::default())),
        "GET ct=- x=- c=- q=- body="
    );
    assert_eq!(
        text(client.post_multipart(
            "/upload",
            "file",
            "a.bin",
            "application/octet-stream",
            &[0, 1, 2, 3]
        )),
        "file:a.bin:4"
    );

    // The jar follows Set-Cookie and manual edits.
    assert_eq!(client.cookie("sid"), None);
    assert_eq!(client.get("/login").unwrap().status(), 200);
    assert_eq!(client.cookie("sid"), Some("abc"));
    assert!(text(client.get("/echo")).contains("c=sid=abc"));
    client.set_cookie("theme", "dark", None).unwrap();
    assert_eq!(client.cookie("theme"), Some("dark"));
    client.clear_cookies();
    assert_eq!(client.cookie("sid"), None);
    assert_eq!(text(client.get("/echo")), "GET ct=- x=- c=- q=- body=");

    assert_eq!(client.get("/missing").unwrap().status(), 404);
    assert!(client.get("/nul\0").is_none());
    assert!(matches!(
        client.set_cookie("a\0", "b", None),
        Err(Error::InteriorNul(_))
    ));
}

#[test]
fn sessions_flash_and_csrf_round_trip_through_cookies() {
    let mut app = App::new().unwrap();
    app.use_session(Some("0123456789abcdef0123456789abcdef"))
        .unwrap();
    app.set_session_name("rs_session").unwrap();
    app.set_session_max_age(600);
    assert!(matches!(
        app.use_session(Some("a\0b")),
        Err(Error::InteriorNul(_))
    ));
    let session_mw = middleware::session(&app);
    app.use_builtin_middleware(session_mw).unwrap();
    let csrf_mw = middleware::csrf(&app);
    app.use_builtin_middleware(csrf_mw).unwrap();

    app.get("/set", |req, res| {
        let session = req.session().expect("session middleware");
        session.set("user", "ada").unwrap();
        session.set("temp", "x").unwrap();
        session.delete("temp").unwrap();
        req.flash_set("notice", "saved").unwrap();
        assert_eq!(req.flash_peek("notice").as_deref(), Some("saved"));
        res.set_body(req.csrf_token().unwrap_or("")).unwrap();
    })
    .unwrap();
    app.get("/get", |req, res| {
        let session = req.session().expect("session middleware");
        // start_session returns the session that is already attached.
        assert!(req.start_session(res).is_some());
        let user = session.get("user").unwrap_or_else(|| "-".into());
        let temp = session.get("temp").unwrap_or_else(|| "-".into());
        let flash = req.flash_get("notice").unwrap_or_else(|| "-".into());
        let again = req.flash_get("notice").unwrap_or_else(|| "-".into());
        res.set_body(format!("{user} {temp} {flash} {again}"))
            .unwrap();
    })
    .unwrap();
    app.get("/flash-json", |req, res| {
        req.flash_set("a", "1").unwrap();
        let json = req.flash_pop_all_json().unwrap_or_default();
        assert_eq!(req.flash_pop_all_json(), None);
        res.set_body(json).unwrap();
    })
    .unwrap();
    app.get("/logout", |req, _res| {
        req.session().expect("session").invalidate();
    })
    .unwrap();
    app.post("/change", |_, res| res.set_body("changed").unwrap())
        .unwrap();

    let mut client = TestClient::new(&app).unwrap();
    let text =
        |r: Option<OwnedResponse>| String::from_utf8(r.expect("response").body().to_vec()).unwrap();

    let token = text(client.get("/set"));
    assert!(!token.is_empty(), "the CSRF middleware issues a token");
    assert!(client.cookie("rs_session").is_some());
    assert_eq!(client.cookie("csrf_token"), Some(token.as_str()));
    assert_eq!(text(client.get("/get")), "ada - saved -");
    // CSRF tokens are bound to the session ID once a session cookie exists, so
    // the pre-session token from /set rotates on the first request carrying
    // rs_session and then stays stable across session/flash updates.
    let session_token = client.cookie("csrf_token").unwrap().to_owned();
    assert_ne!(session_token, token);
    assert!(text(client.get("/flash-json")).contains("\"a\":\"1\""));

    // CSRF: an unsafe request needs the session-bound token back.
    assert_eq!(client.post("/change", "").unwrap().status(), 403);
    let with_token = TestRequest {
        headers: &[("X-CSRF-Token", &session_token)],
        ..TestRequest::default()
    };
    let ok = client
        .request(Method::Post, "/change", &with_token)
        .unwrap();
    assert_eq!((ok.status(), ok.body()), (200, &b"changed"[..]));

    assert_eq!(client.get("/logout").unwrap().status(), 200);
    assert_eq!(text(client.get("/get")), "- - - -");
}

#[test]
fn a_session_started_by_hand_is_committed_by_hand() {
    let mut app = App::new().unwrap();
    app.use_session(None).unwrap();
    app.get("/visit", |req, res| {
        assert!(req.session().is_none());
        let session = req.start_session(res).expect("session");
        let n: u32 = session.get("n").and_then(|v| v.parse().ok()).unwrap_or(0);
        session.set("n", &(n + 1).to_string()).unwrap();
        session.commit(res).unwrap();
        res.set_body(n.to_string()).unwrap();
    })
    .unwrap();
    let mut client = TestClient::new(&app).unwrap();
    assert_eq!(client.get("/visit").unwrap().body(), b"0");
    assert_eq!(client.get("/visit").unwrap().body(), b"1");
    assert_eq!(client.get("/visit").unwrap().body(), b"2");

    // Outside a dispatch there is no app to take the secret from.
    let req = ParsedRequest::parse(&request("GET", "/", "", "")).unwrap();
    let mut res = OwnedResponse::new().unwrap();
    assert!(req.session().is_none());
    assert!(req.start_session(&mut res).is_none());
    assert_eq!(req.csrf_token(), None);
    assert_eq!(req.jwt_claim("sub"), None);
    assert_eq!(req.flash_get("none"), None);
}

#[test]
fn waf_screens_requests_and_escapes_html() {
    assert!(middleware::waf_is_safe(b"plain text"));
    assert!(!middleware::waf_is_safe(
        b"1 UNION SELECT password FROM users"
    ));
    assert_eq!(
        middleware::sanitize_html("<a href=\"x\">&</a>").unwrap(),
        "&lt;a href=&quot;x&quot;&gt;&amp;&lt;/a&gt;"
    );
    assert!(matches!(
        middleware::sanitize_html("a\0b"),
        Err(Error::InteriorNul(_))
    ));

    let mut app = App::new().unwrap();
    app.use_builtin_middleware(middleware::waf_lite()).unwrap();
    app.route_fn(Method::Get, "/search", hello).unwrap();
    assert_eq!(status(&send(&app, "GET", "/search?q=books", "", "")), 200);
    assert_eq!(
        status(&send(
            &app,
            "GET",
            "/search?q=1%20UNION%20SELECT%20a%20FROM%20b",
            "",
            ""
        )),
        400
    );
}

#[test]
fn compression_with_a_per_app_threshold() {
    let mut app = App::new().unwrap();
    app.use_compression(64).unwrap();
    app.route_fn(Method::Get, "/big", |_, res| {
        res.add_header("Content-Type", "text/plain").unwrap();
        res.set_body("a".repeat(4096)).unwrap();
    })
    .unwrap();
    app.route_fn(Method::Get, "/small", |_, res| {
        res.add_header("Content-Type", "text/plain").unwrap();
        res.set_body("tiny").unwrap();
    })
    .unwrap();
    let big = app
        .dispatch(&request("GET", "/big", "Accept-Encoding: gzip\r\n", ""))
        .unwrap();
    let head = String::from_utf8_lossy(&big[..big.len().min(600)]).to_ascii_lowercase();
    assert!(head.contains("content-encoding: gzip"), "{head}");
    assert!(big.len() < 2048, "the body was compressed");
    let small = send(&app, "GET", "/small", "Accept-Encoding: gzip\r\n", "");
    assert!(
        !small.to_ascii_lowercase().contains("content-encoding"),
        "{small}"
    );
    assert_eq!(body(&small), "tiny");
}

#[test]
fn jwt_claims_reach_the_handler() {
    let mut app = App::new().unwrap();
    app.use_builtin_middleware(middleware::jwt_auth("rs-binding-secret").unwrap())
        .unwrap();
    app.get("/me", |req, res| {
        let sub = req.jwt_claim("sub").unwrap_or("-").to_owned();
        let missing = req.jwt_claim("absent").is_none();
        res.set_body(format!("{sub} {missing}")).unwrap();
    })
    .unwrap();
    let token = cwist::sign("{\"sub\":\"ada\"}", "rs-binding-secret", 60).unwrap();
    let ok = send(
        &app,
        "GET",
        "/me",
        &format!("Authorization: Bearer {token}\r\n"),
        "",
    );
    assert_eq!((status(&ok), body(&ok)), (200, "ada true"));
    assert_eq!(status(&send(&app, "GET", "/me", "", "")), 401);
}

#[test]
fn health_probes_report_through_the_registry_and_the_endpoint() {
    let _global = global();
    let healthy = Arc::new(AtomicBool::new(true));
    let state = healthy.clone();
    healthz::register("rs-db", move || {
        if state.load(Ordering::SeqCst) {
            (HealthStatus::Ok, None)
        } else {
            (
                HealthStatus::Fail,
                Some(CStr::from_bytes_with_nul(b"down\0").unwrap()),
            )
        }
    })
    .unwrap();
    healthz::register("rs-cache", || (HealthStatus::Degraded, None)).unwrap();
    healthz::register("rs-panics", || panic!("probe failure")).unwrap();
    assert!(matches!(
        healthz::register("n\0", || (HealthStatus::Ok, None)),
        Err(Error::InteriorNul(_))
    ));

    let (overall, probes) = healthz::run();
    assert_eq!(
        overall,
        HealthStatus::Fail,
        "a panicking probe fails the report"
    );
    let find = |name: &str, probes: &[healthz::ProbeResult]| {
        probes
            .iter()
            .find(|p| p.name == name)
            .cloned()
            .expect("probe")
    };
    assert_eq!(find("rs-db", &probes).status, HealthStatus::Ok);
    assert_eq!(find("rs-cache", &probes).status, HealthStatus::Degraded);
    assert_eq!(find("rs-panics", &probes).status, HealthStatus::Fail);

    healthz::unregister("rs-panics").unwrap();
    assert_eq!(healthz::run().0, HealthStatus::Degraded);
    // Registering a name again replaces the probe.
    healthz::register("rs-cache", || (HealthStatus::Ok, None)).unwrap();
    assert_eq!(healthz::run().0, HealthStatus::Ok);

    let mut app = App::new().unwrap();
    app.enable_healthz();
    app.get("/custom-health", |_, res| res.healthz().unwrap())
        .unwrap();
    for path in ["/healthz", "/custom-health"] {
        let out = send(&app, "GET", path, "", "");
        assert_eq!(status(&out), 200, "{out}");
        assert!(body(&out).contains("rs-db"), "{out}");
    }
    assert_eq!(status(&send(&app, "GET", "/live", "", "")), 200);
    assert_eq!(status(&send(&app, "GET", "/ready", "", "")), 200);

    healthy.store(false, Ordering::SeqCst);
    let (overall, probes) = healthz::run();
    assert_eq!(overall, HealthStatus::Fail);
    assert_eq!(find("rs-db", &probes).message.as_deref(), Some("down"));
    let out = send(&app, "GET", "/healthz", "", "");
    assert_eq!(status(&out), 503);
    assert!(body(&out).contains("down"), "{out}");

    healthz::unregister("rs-db").unwrap();
    healthz::unregister("rs-cache").unwrap();
    assert!(healthz::run().1.iter().all(|p| !p.name.starts_with("rs-")));
}

#[test]
fn metrics_count_render_and_serve() {
    let _global = global();
    metrics::reset();
    assert_eq!(metrics::load(Metric::ValidationErrors), 0);
    metrics::inc(Metric::ValidationErrors);
    metrics::add(Metric::ValidationErrors, 2);
    assert!(metrics::load(Metric::ValidationErrors) > 0);
    let text = metrics::render_prometheus().unwrap();
    assert!(text.contains("# TYPE"), "{text}");
    assert!(text.contains("validation_errors"), "{text}");

    let mut app = App::new().unwrap();
    app.enable_metrics();
    app.get("/custom-metrics", |_, res| res.metrics().unwrap())
        .unwrap();
    for path in ["/metrics", "/custom-metrics"] {
        let out = send(&app, "GET", path, "", "");
        assert_eq!(status(&out), 200, "{out}");
        assert!(body(&out).contains("validation_errors"), "{out}");
    }
    metrics::reset();
    assert_eq!(metrics::load(Metric::ValidationErrors), 0);
}

#[test]
fn assets_are_served_under_content_hashed_urls() {
    let mut app = App::new().unwrap();
    assert!(app.asset_url("css/app.css").is_none());
    app.asset_prefix("/static").unwrap();
    app.asset_add("css/app.css", b"body{color:red}", None)
        .unwrap();
    let path = std::env::temp_dir().join(format!("cwist-rs-asset-{}.js", std::process::id()));
    std::fs::write(&path, "console.log(1)").unwrap();
    app.asset_add_file("js/app.js", path.to_str().unwrap(), Some("text/javascript"))
        .unwrap();
    std::fs::remove_file(&path).unwrap();
    assert!(app
        .asset_add_file("x.js", "/nonexistent/x.js", None)
        .is_err());
    assert!(matches!(
        app.asset_add("a\0", b"", None),
        Err(Error::InteriorNul(_))
    ));
    // The prefix is fixed once an asset exists.
    assert!(app.asset_prefix("/other").is_err());

    let css = app.asset_url("css/app.css").expect("url").to_owned();
    assert!(css.starts_with("/static/css/app."), "{css}");
    assert_ne!(css, "/static/css/app.css");
    let out = send(&app, "GET", &css, "", "");
    assert_eq!(status(&out), 200, "{out}");
    assert_eq!(body(&out), "body{color:red}");
    assert!(out.to_ascii_lowercase().contains("immutable"), "{out}");

    let js = app.asset_url("js/app.js").expect("url").to_owned();
    let out = send(&app, "GET", &js, "", "");
    assert_eq!(body(&out), "console.log(1)");
    assert!(out.contains("text/javascript"), "{out}");
    assert!(app.asset_url("missing.css").is_none());
}

#[test]
fn dispatch_forms_parsed_streamed_and_assembled() {
    let mut app = App::new().unwrap();
    app.post("/len", |req, res| {
        res.set_body(req.body().len().to_string()).unwrap();
    })
    .unwrap();
    app.get("/stream", |_, res| {
        res.stream_begin().unwrap();
        res.stream_write(b"one ").unwrap();
        res.stream_write(b"two").unwrap();
    })
    .unwrap();

    // An already parsed request and a caller-owned response.
    let mut req = ParsedRequest::parse(&request("POST", "/len", "", "abcd")).unwrap();
    let mut res = OwnedResponse::new().unwrap();
    app.dispatch_request(&mut req, &mut res);
    assert_eq!((res.status(), res.body()), (200, &b"4"[..]));

    // The serialized response arrives in pieces, head first.
    let mut pieces: Vec<Vec<u8>> = Vec::new();
    app.dispatch_stream(&request("GET", "/stream", "", ""), |chunk| {
        pieces.push(chunk.to_vec());
        true
    })
    .unwrap();
    assert!(pieces.len() >= 2, "{} pieces", pieces.len());
    let all = String::from_utf8_lossy(&pieces.concat()).into_owned();
    assert!(all.starts_with("HTTP/1.1 200"), "{all}");
    assert!(all.contains("one ") && all.contains("two"), "{all}");

    let mut seen = 0;
    assert_eq!(
        app.dispatch_stream(&request("POST", "/len", "", "abc"), |_| {
            seen += 1;
            false
        }),
        Err(StreamError::Aborted)
    );
    assert_eq!(seen, 1);
    assert_eq!(
        app.dispatch_stream(b"not http", |_| true),
        Err(StreamError::Dispatch)
    );
    // A panicking sink aborts instead of unwinding into C.
    assert_eq!(
        app.dispatch_stream(&request("POST", "/len", "", "abc"), |_| panic!(
            "sink failure"
        )),
        Err(StreamError::Aborted)
    );

    // A request body fed in chunks.
    let mut stream =
        StreamRequest::begin(b"POST /len HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\n")
            .unwrap();
    stream.feed(b"01234").unwrap();
    assert!(stream.end().is_err(), "the body is not complete yet");
    stream.feed(b"56789").unwrap();
    assert!(stream.feed(b"x").is_err(), "more than Content-Length");
    stream.end().unwrap();
    let mut out = Vec::new();
    stream
        .dispatch(&app, |chunk| {
            out.extend_from_slice(chunk);
            true
        })
        .unwrap();
    let out = String::from_utf8_lossy(&out).into_owned();
    assert_eq!((status(&out), body(&out)), (200, "10"));

    // Dispatching before the body is complete fails and releases the handle.
    let mut partial =
        StreamRequest::begin(b"POST /len HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\n\r\n")
            .unwrap();
    partial.feed(b"ab").unwrap();
    assert_eq!(partial.dispatch(&app, |_| true), Err(StreamError::Dispatch));
    // Dropped without dispatching.
    drop(StreamRequest::begin(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n").unwrap());
    assert!(StreamRequest::begin(b"").is_err());
}

#[test]
fn app_switches_and_system_information() {
    let mut app = App::new().unwrap();
    app.set_max_memspace(8 << 20);
    app.configure_bdr(1 << 20, 30, 1000);
    app.configure_bdr(0, 0, 0);
    let spec = std::env::temp_dir().join(format!("cwist-rs-openapi-{}.json", std::process::id()));
    std::fs::write(&spec, "{\"openapi\":\"3.0.0\"}").unwrap();
    app.enable_swagger("/docs", spec.to_str().unwrap()).unwrap();
    assert!(matches!(
        app.enable_swagger("/d\0", "x"),
        Err(Error::InteriorNul(_))
    ));
    let docs = send(&app, "GET", "/docs", "", "");
    std::fs::remove_file(&spec).unwrap();
    assert_eq!(status(&docs), 200, "{docs}");

    assert!(cwist::available_ram() > 0);
    assert!(!cwist::is_ram_critical(1));
    assert!(cwist::is_ram_critical(u64::MAX));
}

struct DropCounter(Arc<AtomicUsize>);

impl Drop for DropCounter {
    fn drop(&mut self) {
        self.0.fetch_add(1, Ordering::SeqCst);
    }
}

#[test]
fn mux_closure_handlers_are_owned_by_the_router() {
    let drops = Arc::new(AtomicUsize::new(0));
    let hits = Arc::new(AtomicUsize::new(0));
    let mut router = Router::new().unwrap();
    let (guard, counter) = (DropCounter(drops.clone()), hits.clone());
    router
        .handle(Method::Get, "/items/:id", move |req, res| {
            let _keep = &guard;
            let n = counter.fetch_add(1, Ordering::SeqCst) + 1;
            res.set_body(format!("{n}:{}", req.param("id").unwrap_or("?")))
                .unwrap();
        })
        .unwrap();
    {
        let mut api = router.group("/api").unwrap();
        let guard = DropCounter(drops.clone());
        api.handle(Method::Post, "things", move |req, res| {
            let _keep = &guard;
            res.set_body(req.body()).unwrap();
        })
        .unwrap();
        let guard = DropCounter(drops.clone());
        api.handle(Method::Get, "boom", move |_, _| {
            let _keep = &guard;
            panic!("mux handler failure");
        })
        .unwrap();
        // A path that cannot be passed to C: the closure is dropped here.
        let guard = DropCounter(drops.clone());
        assert!(matches!(
            api.handle(Method::Get, "x\0", move |_, _| {
                let _keep = &guard;
            }),
            Err(Error::InteriorNul(_))
        ));
    }
    let guard = DropCounter(drops.clone());
    assert!(matches!(
        router.handle(Method::Get, "y\0", move |_, _| {
            let _keep = &guard;
        }),
        Err(Error::InteriorNul(_))
    ));
    assert_eq!(drops.load(Ordering::SeqCst), 2);
    // Route middleware attaches to a closure route as to any other.
    router
        .find_route(Method::Get, "/items/1")
        .expect("route")
        .use_middleware_fn(tag);

    for expected in ["1:7", "2:7"] {
        let mut req = ParsedRequest::parse(&request("GET", "/items/7", "", "")).unwrap();
        let mut res = OwnedResponse::new().unwrap();
        assert!(router.serve(&mut req, &mut res));
        assert_eq!(res.body(), expected.as_bytes());
        assert_eq!(res.header("X-Tag"), Some("fn"));
    }
    let mut req = ParsedRequest::parse(&request("POST", "/api/things", "", "payload")).unwrap();
    let mut res = OwnedResponse::new().unwrap();
    assert!(router.serve(&mut req, &mut res));
    assert_eq!(res.body(), b"payload");
    // A panicking handler answers 500 and the router keeps serving.
    let mut req = ParsedRequest::parse(&request("GET", "/api/boom", "", "")).unwrap();
    let mut res = OwnedResponse::new().unwrap();
    assert!(router.serve(&mut req, &mut res));
    assert_eq!(res.status(), 500);

    // The three registered closures are released with the router, once.
    assert_eq!(drops.load(Ordering::SeqCst), 2);
    drop(router);
    assert_eq!(drops.load(Ordering::SeqCst), 5);
    assert_eq!(hits.load(Ordering::SeqCst), 2);
}

fn static_probe() -> (HealthStatus, &'static CStr, Option<&'static CStr>) {
    (
        HealthStatus::Degraded,
        CStr::from_bytes_with_nul(b"rs-static\0").unwrap(),
        Some(CStr::from_bytes_with_nul(b"from a function\0").unwrap()),
    )
}

#[test]
fn function_probes_keep_their_registration_names() {
    let _global = global();
    // The registry uses the key for removal. The callback reports "rs-static".
    let key = "rs-lookup";
    healthz::register_fn(key, static_probe).unwrap();
    healthz::register("rs-second", || (HealthStatus::Ok, None)).unwrap();
    let (_, both) = healthz::run();
    healthz::unregister(key).unwrap();
    let (_, remaining) = healthz::run();
    healthz::unregister("rs-second").unwrap();

    assert!(both.iter().any(|p| p.name == "rs-static"));
    assert!(both.iter().any(|p| p.name == "rs-second"));
    assert!(!remaining.iter().any(|p| p.name == "rs-static"));
    assert!(remaining.iter().any(|p| p.name == "rs-second"));
}

#[test]
fn health_probe_closures_are_released_by_the_registry() {
    let _global = global();
    let drops = Arc::new(AtomicUsize::new(0));
    let probe = |drops: &Arc<AtomicUsize>, status: HealthStatus| {
        let guard = DropCounter(drops.clone());
        move || {
            let _keep = &guard;
            (status, None)
        }
    };
    healthz::register("rs-owned", probe(&drops, HealthStatus::Ok)).unwrap();
    assert_eq!(drops.load(Ordering::SeqCst), 0);
    // A replacement releases the probe it replaces.
    healthz::register("rs-owned", probe(&drops, HealthStatus::Degraded)).unwrap();
    assert_eq!(drops.load(Ordering::SeqCst), 1);
    let (_, probes) = healthz::run();
    let owned = probes.iter().find(|p| p.name == "rs-owned").expect("probe");
    assert_eq!(owned.status, HealthStatus::Degraded);
    // Unregistering releases it; a second unregister finds nothing.
    healthz::unregister("rs-owned").unwrap();
    assert_eq!(drops.load(Ordering::SeqCst), 2);
    healthz::unregister("rs-owned").unwrap();
    assert_eq!(drops.load(Ordering::SeqCst), 2);
    assert!(healthz::run().1.iter().all(|p| p.name != "rs-owned"));

    // A name that cannot be passed to C: the closure is dropped here.
    assert!(healthz::register("n\0", probe(&drops, HealthStatus::Ok)).is_err());
    assert_eq!(drops.load(Ordering::SeqCst), 3);

    // The registry holds 16 probes; the one that does not fit is released
    // before the call returns.
    let before = healthz::run().1.len();
    let names: Vec<String> = (before..16).map(|i| format!("rs-fill-{i}")).collect();
    for name in &names {
        healthz::register(name, probe(&drops, HealthStatus::Ok)).unwrap();
    }
    assert_eq!(drops.load(Ordering::SeqCst), 3);
    assert!(healthz::register("rs-overflow", probe(&drops, HealthStatus::Ok)).is_err());
    assert_eq!(drops.load(Ordering::SeqCst), 4);
    // Every name is reported from the run, in order.
    let reported: Vec<String> = healthz::run().1.into_iter().map(|p| p.name).collect();
    assert_eq!(&reported[before..], &names[..]);
    for name in &names {
        healthz::unregister(name).unwrap();
    }
    assert_eq!(drops.load(Ordering::SeqCst), 4 + names.len());

    // A plain function owns nothing.
    healthz::register_fn("rs-static", static_probe).unwrap();
    let (_, probes) = healthz::run();
    let fixed = probes
        .iter()
        .find(|p| p.name == "rs-static")
        .expect("probe");
    assert_eq!(fixed.status, HealthStatus::Degraded);
    assert_eq!(fixed.message.as_deref(), Some("from a function"));
    let mut app = App::new().unwrap();
    app.enable_healthz();
    let out = send(&app, "GET", "/healthz", "", "");
    assert!(body(&out).contains("rs-static"), "{out}");
    healthz::unregister("rs-static").unwrap();
    assert!(healthz::run().1.iter().all(|p| p.name != "rs-static"));
    assert!(healthz::register_fn("n\0", static_probe).is_err());
}

#[test]
fn static_probe_names_support_removal_by_name() {
    let _global = global();
    let name = CStr::from_bytes_with_nul(b"rs-static\0").unwrap();
    healthz::register_static_fn(name, static_probe).unwrap();
    assert!(healthz::run().1.iter().any(|p| p.name == "rs-static"));
    healthz::unregister("rs-static").unwrap();
    assert!(healthz::run().1.iter().all(|p| p.name != "rs-static"));

    let invalid = CStr::from_bytes_with_nul(b"\xff\0").unwrap();
    assert!(matches!(
        healthz::register_static_fn(invalid, static_probe),
        Err(Error::Utf8)
    ));
}

#[test]
fn metrics_take_gauge_and_sample_values() {
    let _global = global();
    metrics::reset();
    // Values are stored scaled by 1000.
    metrics::set(Metric::FlowWindowHealth, 42.5);
    assert_eq!(metrics::load(Metric::FlowWindowHealth), 42_500);
    metrics::set(Metric::FlowWindowHealth, 7.0);
    assert_eq!(metrics::load(Metric::FlowWindowHealth), 7_000);
    // Values that cannot be stored are ignored.
    metrics::set(Metric::FlowWindowHealth, f64::NAN);
    metrics::set(Metric::FlowWindowHealth, f64::INFINITY);
    assert_eq!(metrics::load(Metric::FlowWindowHealth), 7_000);
    metrics::observe(Metric::ValidationErrors, 1.5);
    metrics::observe(Metric::ValidationErrors, 0.25);
    metrics::observe(Metric::ValidationErrors, f64::NAN);
    assert_eq!(metrics::load(Metric::ValidationErrors), 1_750);
    metrics::reset();
    assert_eq!(metrics::load(Metric::FlowWindowHealth), 0);
}

#[test]
fn jwt_payload_gives_claims_of_every_type() {
    let secret = "rs-binding-secret";
    let payload =
        r#"{"sub":"ada","admin":true,"level":7,"ratio":1.5,"roles":["a","b"],"nested":{"k":null}}"#;
    let token = cwist::sign(payload, secret, 60).unwrap();
    let claims = cwist::verify(&token, secret).unwrap();
    assert_eq!(claims.get("sub"), Some("ada"));
    assert_eq!(claims.get("level"), None, "get returns string claims only");
    assert_eq!(claims.get_i64("level"), Some(7));
    assert_eq!(claims.get_f64("ratio"), Some(1.5));
    assert_eq!(claims.get_i64("ratio"), None);
    assert_eq!(claims.get_bool("admin"), Some(true));
    assert_eq!(claims.get_bool("level"), None);
    assert_eq!(claims.get_f64("sub"), None);
    assert_eq!(claims.get_json("roles").as_deref(), Some(r#"["a","b"]"#));
    assert_eq!(claims.get_json("nested").as_deref(), Some(r#"{"k":null}"#));
    assert_eq!(claims.get_json("sub").as_deref(), Some(r#""ada""#));
    assert_eq!(claims.get_json("absent"), None);
    assert_eq!(claims.get_json("a\0b"), None);
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap()
        .as_secs() as i64;
    let exp = claims.get_i64("exp").expect("exp");
    let iat = claims.get_i64("iat").expect("iat");
    assert!((now + 50..=now + 70).contains(&exp), "{exp} vs {now}");
    assert!((now - 10..=now + 10).contains(&iat));
    let all = claims.json().unwrap();
    assert!(
        all.contains(r#""roles":["a","b"]"#) && all.contains(r#""exp":"#),
        "{all}"
    );

    // The same through the middleware. The secret is copied by CWIST: it
    // does not have to outlive the call.
    let mut app = App::new().unwrap();
    {
        let owned_secret = String::from(secret);
        app.use_builtin_middleware(middleware::jwt_auth(&owned_secret).unwrap())
            .unwrap();
    }
    app.get("/me", |req, res| {
        let all = req.jwt_claims_json().unwrap_or_default();
        assert!(all.contains(r#""admin":true"#), "{all}");
        res.set_body(format!(
            "{}|{}|{}|{}",
            req.jwt_claim_i64("level").unwrap_or(-1),
            req.jwt_claim_json("roles").unwrap_or_default(),
            req.jwt_claim_i64("exp").is_some(),
            req.jwt_claim_json("absent").is_none(),
        ))
        .unwrap();
    })
    .unwrap();
    let out = send(
        &app,
        "GET",
        "/me",
        &format!("Authorization: Bearer {token}\r\n"),
        "",
    );
    assert_eq!(
        (status(&out), body(&out)),
        (200, r#"7|["a","b"]|true|true"#)
    );

    // Outside the middleware there are no claims.
    let req = ParsedRequest::parse(&request("GET", "/", "", "")).unwrap();
    assert_eq!(req.jwt_claims_json(), None);
    assert_eq!(req.jwt_claim_json("sub"), None);
    assert_eq!(req.jwt_claim_i64("exp"), None);
}

#[test]
fn a_detached_session_outlives_its_request() {
    let kept: Arc<Mutex<Vec<cwist::OwnedSession>>> = Arc::new(Mutex::new(Vec::new()));
    let mut app = App::new().unwrap();
    app.use_session(Some("0123456789abcdef0123456789abcdef"))
        .unwrap();
    let slot = kept.clone();
    app.use_middleware(move |req, res, next| {
        if req.path() == Some("/detach") {
            assert!(req.detach_session().is_none(), "no session yet");
            req.start_session(res)
                .expect("session")
                .set("user", "ada")
                .unwrap();
            let mut owned = req.detach_session().expect("the started session");
            // The request has forgotten it.
            assert!(req.session().is_none());
            assert!(req.detach_session().is_none());
            assert_eq!(owned.get("user").as_deref(), Some("ada"));
            owned.set("visits", "1").unwrap();
            owned.set("temp", "x").unwrap();
            owned.delete("temp").unwrap();
            // Nothing else commits a detached session.
            owned.commit(req, res).unwrap();
            slot.lock().unwrap().push(owned);
        }
        next.run(req, res);
    })
    .unwrap();
    app.get("/detach", |req, res| {
        assert!(req.session().is_none());
        res.set_body("detached").unwrap();
    })
    .unwrap();
    app.get("/read", |req, res| {
        let session = req.start_session(res).expect("session");
        res.set_body(format!(
            "{}|{}|{}",
            session.get("user").unwrap_or_default(),
            session.get("visits").unwrap_or_default(),
            session.get("temp").unwrap_or_else(|| "-".into()),
        ))
        .unwrap();
    })
    .unwrap();

    let mut client = TestClient::new(&app).unwrap();
    assert_eq!(client.get("/detach").unwrap().body(), b"detached");
    // The commit reached the client: the next request loads the values.
    assert_eq!(client.get("/read").unwrap().body(), b"ada|1|-");
    drop(client);

    // The session is still usable after its request is gone.
    let mut owned = kept.lock().unwrap().pop().expect("kept session");
    assert_eq!(owned.get("user").as_deref(), Some("ada"));
    owned.set("later", "yes").unwrap();
    owned.invalidate();
    // A request that no app is serving cannot take the commit.
    let stray = ParsedRequest::parse(&request("GET", "/", "", "")).unwrap();
    let mut res = OwnedResponse::new().unwrap();
    assert!(owned.commit(&stray, &mut res).is_err());
    // SAFETY: the app that started the session is alive.
    unsafe { owned.commit_unchecked(&mut res) }.unwrap();
    assert!(res.header("Set-Cookie").is_some());

    // Dropping it after the app is gone is fine: only a commit needs the
    // app.
    drop(app);
    drop(owned);
}

#[test]
fn http3_settings_of_an_app() {
    let mut app = App::new().unwrap();
    assert!(app.http3().is_none(), "HTTP/3 is not enabled yet");
    app.use_http3(true).unwrap();
    let mut h3 = app.http3().expect("HTTP/3 context");
    h3.set_early_data(false);
    h3.set_early_data_guard(true);
    h3.set_push_enabled(true);
    h3.set_datagram_enabled(true);
    h3.set_idle_timeout(std::time::Duration::from_secs(5));
    h3.set_handshake_timeout(std::time::Duration::from_secs(5));
    h3.set_ping_period(std::time::Duration::ZERO);
    h3.set_noprogress_timeout(std::time::Duration::from_secs(30));
    h3.on_datagram(|_| {});
    h3.on_datagram_conn(|_, _| {});
    assert!(h3.last_close_error().is_none());

    // A request that did not arrive over HTTP/3 has no QUIC connection
    // and cannot push.
    app.get("/plain", |req, res| {
        assert!(req.quic_conn().is_none());
        assert!(req.http3_push("/style.css", Some("text/css")).is_err());
        assert!(req.http3_push("a\0b", None).is_err());
        res.set_body("plain").unwrap();
    })
    .unwrap();
    assert_eq!(body(&send(&app, "GET", "/plain", "", "")), "plain");
    app.use_http3(false).unwrap();
    assert!(app.http3().is_none());
}

#[test]
fn ech_is_refused_by_a_tls_library_without_it() {
    let mut app = App::new().unwrap();
    // No supported TLS backend implements ECH: the call must fail instead
    // of reporting a protection that is not there.
    assert!(app.use_ech("/nonexistent/ech.key", "/nonexistent").is_err());
    assert!(matches!(
        app.use_ech("a\0b", "/nonexistent"),
        Err(Error::InteriorNul(_))
    ));
}
