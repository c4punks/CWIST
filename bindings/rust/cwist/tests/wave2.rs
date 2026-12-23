//! Unit and integration tests for the v4.7 Wave 2 safe Rust wrappers.

use cwist::healthz::{self, HealthStatus, ProbeKind};
use cwist::middleware::{self, CorsConfig};
use cwist::{
    sign, sign_ed25519, sign_es256, sign_rs256, verify, verify_ed25519_with_leeway,
    verify_es256_with_leeway, verify_rs256, App, CookieOptions, Db, DbPool, Error, GraphqlSchema,
    GraphqlWs, HttpClient, JsonBuilder, Method, MySqlPool, MySqlPoolGuard, OwnedResponse, PgPool,
    PgPoolGuard, QueryMap, SameSite,
};
use std::ffi::CStr;
use std::sync::Arc;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

const EC256_PRIV: &str = "-----BEGIN EC PRIVATE KEY-----\n\
MHcCAQEEIDC7BCqt+gWMBQEEX7581vxye5WCTZNUlp2OdYdHwbYSoAoGCCqGSM49\n\
AwEHoUQDQgAEQlZeTKbWplC+kWKJzbfp82Ig7o1N0Pdin5CkqfUEO+prdr/XnLjp\n\
vFFp2mMpAudMNv4Uw8BmpCLrUSeUF1jZKQ==\n\
-----END EC PRIVATE KEY-----\n";
const EC256_PUB: &str = "-----BEGIN PUBLIC KEY-----\n\
MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEQlZeTKbWplC+kWKJzbfp82Ig7o1N\n\
0Pdin5CkqfUEO+prdr/XnLjpvFFp2mMpAudMNv4Uw8BmpCLrUSeUF1jZKQ==\n\
-----END PUBLIC KEY-----\n";
const ED25519_PRIV: &str = "-----BEGIN PRIVATE KEY-----\n\
MC4CAQAwBQYDK2VwBCIEIOg0tgwevnUolReLx+S+Kq+tiity9wj7HtCnqnU45TLD\n\
-----END PRIVATE KEY-----\n";
const ED25519_PUB: &str = "-----BEGIN PUBLIC KEY-----\n\
MCowBQYDK2VwAyEAm1eSBuXZV0PVcazp/ZYocHlQfQJVEDOmhcRNj3X1sdI=\n\
-----END PUBLIC KEY-----\n";
const RSA2048_PRIV: &str = "-----BEGIN PRIVATE KEY-----\n\
MIIEvgIBADANBgkqhkiG9w0BAQEFAASCBKgwggSkAgEAAoIBAQD3BDjZgeCJ6SXk\n\
hRj2JlkLxgDyk1hBG9sPPM8h0WsCi4SFIsb5wfgyc9+ALaP1z8YervoNFI1Ss8KS\n\
MO04Iq7y3nOi1zi/pG4RooWmiTAyJ8pXPq5058M/4jz0Q1L7TFeJ97wUtKej+Oww\n\
ngnKLRmoIhJhUR+zkD3eJmg64VuwkjIj21s/WjNtw75nAOSysOPrOIxqh2qmNw95\n\
Q+EkmZCglsV6KgrKoJO52LeO1Ws3sVoOCVd311keJz5UmisolDPT9EQBVxlJYAZQ\n\
HgbzKvwQul6UloR5D4r8ZMrK7D4+v/OLTYTQEw8vOwAxVWe+Rk5jhwih9iqNRFK4\n\
HHlSWgHlAgMBAAECggEACkdDslFELZjk+cBMDJoF5IaFrZJR/suQ7u5h1A9pu35g\n\
skWDMAtRL5BAwY2kn+rYXJh9USQEyWcvdnPQuyA+VV7KQwFfnCHUbqlrlEVrGvsq\n\
4Tx7d+PY7QSV8rgGcOx5TAVh7x6hRyJpeZBp6d68jZF1YFVG02ryGBdTCPgtn4gw\n\
3nNEzfZUV2rYqLQkNvBes+O5I914Kz+3SVStdgcUGAE9Ji5c6wqkrx98B1qsHjEz\n\
NsN4hWLugIZOF/GEpWvzIzLPlyDWj0Is/tcguKoF2DaYVqTS1abMr4n8A4L4w7sQ\n\
b2B5Qn7NBpYAE96oi6Kw1as8VSfQbtTxD/WPzco9tQKBgQD8HzRHcYv5g7rufUHA\n\
xCx1IvGcxGFfhdZ2xxcThMAdph9fsqmBQtxU8qfIDETDS2aNuw5ePSvShExIQwsm\n\
ptK14lzbMqKdOQ/NMEiRqQUqV9Fx09gOpBZUz0O3gSz/P5fxV1d9KGD9FYR7RU/p\n\
7kARjaKKkZz9DMonXQkqrsnrRwKBgQD60On8sFDfiQr20eu9OUgapSChxUIb9Oxr\n\
6ai9OUk+fmzGbqWz7KFxZjOMxH5+WUCfFEz+l/C5EEBKEHf2blyF0L1a62QP6ND/\n\
S5GIdbrwxerYK+9rLeiQXAEbCIErB272nWR2VnyzP9L+yQfMpBF1aLVFy54HC8EO\n\
Q3Q1ooancwKBgQDqZwyQ+9V6xumN/7CZSwpWYYWnDcHGMMXDKriesgZ3ylJTA+Wq\n\
QwJcjDpHuHhZ5glT7jyei1rp34yYhpSge+tdpTZVqU8cw8eYKrLdkfo2cu1MWfv/\n\
KLmGYikAPD4clgBrJpw1xcveoRnKDhgNUzAH4dnj4RvG/RQZ4tq570XV0wKBgQDg\n\
89zY2N5ADq65vn87gJOt6ipBTSVE47/j7XZ8+FM77LHsqzKNFA+cIHjdqSJ2eeBe\n\
jRudQHMT2IKAqxKdAFCVaClc0UA2kK5aOtG1XTokVq6R4Z3jOBKc3xfSwibvi8Q3\n\
BeUjyeAf+H9qKq2HGiPadOYYSk5arW0iONeSf0lcBwKBgFRjxpyeqpXjp48aTR8c\n\
wL7BUkinFRgY8cZ2ytYjtEfRbTLCohBeaTjpLOtjY8po2j0N7z/VW3Nq/aVgZcsw\n\
rJSNUl22QbsmrKSaByoMOGJ798UsGYO+da6m2E2H/QDBel95girGTmv0Mnb/5m6c\n\
MJk3uaWj0gicc82durMbweIH\n\
-----END PRIVATE KEY-----\n";
const RSA2048_PUB: &str = "-----BEGIN PUBLIC KEY-----\n\
MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA9wQ42YHgiekl5IUY9iZZ\n\
C8YA8pNYQRvbDzzPIdFrAouEhSLG+cH4MnPfgC2j9c/GHq76DRSNUrPCkjDtOCKu\n\
8t5zotc4v6RuEaKFpokwMifKVz6udOfDP+I89ENS+0xXife8FLSno/jsMJ4Jyi0Z\n\
qCISYVEfs5A93iZoOuFbsJIyI9tbP1ozbcO+ZwDksrDj6ziMaodqpjcPeUPhJJmQ\n\
oJbFeioKyqCTudi3jtVrN7FaDglXd9dZHic+VJorKJQz0/REAVcZSWAGUB4G8yr8\n\
ELpelJaEeQ+K/GTKyuw+Pr/zi02E0BMPLzsAMVVnvkZOY4cIofYqjURSuBx5UloB\n\
5QIDAQAB\n\
-----END PUBLIC KEY-----\n";

#[test]
fn json_builder_wave2_types_and_validation() {
    let mut jb = JsonBuilder::new().expect("json builder");
    jb.begin_object();
    jb.add_int64(Some("i64"), -9_007_199_254_740_993)
        .expect("add_int64");
    jb.add_uint64(Some("u64"), u64::MAX).expect("add_uint64");
    jb.add_double(Some("dbl"), 3.25).expect("add_double");
    jb.add_raw(Some("raw"), r#"{"nested":[1,2]}"#)
        .expect("add_raw");
    // Non-finite double and empty raw JSON are rejected without corrupting state.
    assert!(jb.add_double(Some("bad"), f64::NAN).is_err());
    assert!(jb.add_double(Some("inf"), f64::INFINITY).is_err());
    assert!(jb.add_raw(Some("blank"), "   ").is_err());
    jb.end_object();

    let text = jb.as_str().expect("valid JSON");
    assert!(text.contains(r#""i64":-9007199254740993"#), "{text}");
    assert!(text.contains(r#""u64":18446744073709551615"#), "{text}");
    assert!(text.contains(r#""dbl":3.25"#), "{text}");
    assert!(text.contains(r#""raw":{"nested":[1,2]}"#), "{text}");
}

#[test]
fn query_map_get_all_returns_repeated_values_in_order() {
    let map = QueryMap::parse("tag=rust&tag=c&other=1&tag=http3").expect("parse");
    assert_eq!(map.get_all("tag"), vec!["rust", "c", "http3"]);
    assert_eq!(map.get_all("other"), vec!["1"]);
    assert!(map.get_all("missing").is_empty());
    assert!(map.get_all("bad\0key").is_empty());
}

#[test]
fn cookie_set_ex_expires_and_partitioned() {
    let mut res = OwnedResponse::new().expect("response");
    let opts = CookieOptions {
        path: Some("/".to_owned()),
        http_only: true,
        secure: true,
        same_site: Some(SameSite::None),
        ..Default::default()
    };
    res.set_cookie_ex(
        "sid",
        "abc123",
        Some(&opts),
        Some("Wed, 21 Oct 2026 07:28:00 GMT"),
        true,
    )
    .expect("set_cookie_ex partitioned");
    let hdr = res.header("Set-Cookie").expect("Set-Cookie header");
    assert!(hdr.contains("sid=abc123"), "{hdr}");
    assert!(hdr.contains("Expires=Wed, 21 Oct 2026 07:28:00 GMT"), "{hdr}");
    assert!(hdr.contains("Partitioned"), "{hdr}");

    // CHIPS requires Secure when partitioned is true.
    let insecure = CookieOptions {
        secure: false,
        ..Default::default()
    };
    assert!(res
        .set_cookie_ex("bad", "v", Some(&insecure), None, true)
        .is_err());
    assert!(res.set_cookie_ex("bad", "v", None, None, true).is_err());
}

#[test]
fn csrf_rotate_token_in_middleware() {
    let mut app = App::new().expect("app");
    app.use_session(Some("0123456789abcdef0123456789abcdef"))
        .expect("use_session");
    let csrf_mw = middleware::csrf(&app);
    app.use_builtin_middleware(csrf_mw).expect("csrf mw");
    app.use_middleware(|req, res, next| {
        if req.path() == Some("/rotate") {
            req.rotate_csrf_token(res).expect("rotate csrf");
        }
        next.run(req, res);
    })
    .expect("rotate mw");
    app.get("/rotate", |req, res| {
        let tok = req.csrf_token().unwrap_or("");
        res.set_status(200);
        let _ = res.set_body(tok);
    })
    .expect("route");

    let raw = app
        .dispatch(b"GET /rotate HTTP/1.1\r\nHost: localhost\r\n\r\n")
        .expect("dispatch");
    let text = String::from_utf8_lossy(&raw);
    assert!(text.contains("200 OK"), "{text}");
    assert!(text.contains("Set-Cookie: csrf_token="), "{text}");
}

#[test]
fn cors_config_and_waf_and_otel_headers() {
    let mw = middleware::cors_config(&CorsConfig {
        allowed_origins: &["https://app.example", "https://admin.example"],
        allow_credentials: true,
        allowed_methods: Some("GET, POST"),
        allowed_headers: Some("Content-Type, Authorization"),
        max_age_seconds: Some(600),
    })
    .expect("cors_config");

    let mut app = App::new().expect("app");
    app.use_builtin_middleware(mw).expect("use cors");
    app.get("/ping", |_, res| {
        res.set_status(200);
        let _ = res.set_body("pong");
    })
    .expect("route");

    let raw = app
        .dispatch(b"GET /ping HTTP/1.1\r\nHost: localhost\r\nOrigin: https://app.example\r\n\r\n")
        .expect("dispatch");
    let text = String::from_utf8_lossy(&raw);
    assert!(
        text.contains("Access-Control-Allow-Origin: https://app.example"),
        "{text}"
    );
    assert!(
        text.contains("Access-Control-Allow-Credentials: true"),
        "{text}"
    );

    // WAF rule + audit mode.
    middleware::waf_add_rule("x-custom-bad-sig-wave2").expect("waf_add_rule");
    assert!(!middleware::waf_is_safe(b"hello x-custom-bad-sig-wave2"));
    middleware::waf_set_audit_mode(true);
    middleware::waf_set_audit_mode(false);

    // OTel header set & remove.
    middleware::otel_set_header("Authorization", Some("Bearer test-token"))
        .expect("otel_set_header");
    middleware::otel_set_header("Authorization", None).expect("otel_set_header remove");
    assert!(matches!(
        middleware::otel_set_header("Bad\0Name", Some("v")),
        Err(Error::InteriorNul(_))
    ));
}

#[test]
fn jwt_rs256_claims_check_and_leeway() {
    let token = sign_rs256(
        r#"{"iss":"cwist","aud":["api","web"],"sub":"user-42"}"#,
        RSA2048_PRIV,
        3600,
    )
    .expect("sign_rs256");
    let claims = verify_rs256(&token, RSA2048_PUB).expect("verify_rs256");
    assert_eq!(claims.get("sub"), Some("user-42"));
    assert!(claims
        .check(Some("cwist"), Some("api"), Some("user-42"))
        .expect("check"));
    assert!(claims
        .check(Some("cwist"), Some("web"), None)
        .expect("check aud array"));
    assert!(!claims
        .check(Some("other"), Some("api"), Some("user-42"))
        .expect("check mismatch"));
    assert!(matches!(
        claims.check(Some("bad\0iss"), None, None),
        Err(Error::InteriorNul(_))
    ));

    // HS256 token rejected by RS256 verifier.
    let hs = sign(r#"{"sub":"1"}"#, "secret", 3600).expect("hs256");
    assert!(matches!(verify_rs256(&hs, RSA2048_PUB), Err(Error::InvalidToken)));
    let hs_claims = verify(&hs, "secret").expect("verify hs256");
    assert!(hs_claims.check(None, None, Some("1")).expect("check sub"));

    // ES256 and Ed25519 with leeway on a recently expired token.
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .expect("clock")
        .as_secs() as i64;
    let expired_payload = format!(r#"{{"sub":"leeway-user","exp":{}}}"#, now - 10);

    let es_tok = sign_es256(&expired_payload, EC256_PRIV, None, 0).expect("sign_es256");
    assert!(verify_es256_with_leeway(&es_tok, EC256_PUB, 0).is_err());
    let es_claims = verify_es256_with_leeway(&es_tok, EC256_PUB, 60).expect("es256 leeway");
    assert_eq!(es_claims.get("sub"), Some("leeway-user"));

    let ed_tok = sign_ed25519(&expired_payload, ED25519_PRIV, None, 0).expect("sign_ed25519");
    assert!(verify_ed25519_with_leeway(&ed_tok, ED25519_PUB, 0).is_err());
    let ed_claims = verify_ed25519_with_leeway(&ed_tok, ED25519_PUB, 60).expect("ed25519 leeway");
    assert_eq!(ed_claims.get("sub"), Some("leeway-user"));
}

#[test]
fn sqlite_text_params_and_pool_params() {
    let db = Db::open(":memory:").expect("open db");
    db.exec("CREATE TABLE kv (k TEXT, v TEXT)").expect("create");
    db.exec_text_params(
        "INSERT INTO kv (k, v) VALUES (?, ?)",
        &[Some("a"), Some("hello")],
    )
    .expect("exec_text_params");
    db.exec_text_params("INSERT INTO kv (k, v) VALUES (?, ?)", &[Some("b"), None])
        .expect("exec_text_params null");

    let rows = db
        .query_text_params("SELECT k, v FROM kv WHERE k = ?", &[Some("a")])
        .expect("query_text_params");
    assert!(rows.contains("hello"), "{rows}");

    let path = std::env::temp_dir().join(format!(
        "cwist-rust-wave2-pool-{}.sqlite",
        std::process::id()
    ));
    let pool = DbPool::new(path.to_str().expect("utf8 path"), 2).expect("pool");
    pool.exec("CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT, note TEXT)")
        .expect("create");
    pool.exec_params(
        "INSERT INTO items (name, note) VALUES (?, ?)",
        &[Some("alpha"), None],
    )
    .expect("pool exec_params");
    let pool_rows = pool
        .query_params("SELECT name, note FROM items WHERE name = ?", &[Some("alpha")])
        .expect("pool query_params");
    assert!(pool_rows.contains("alpha"), "{pool_rows}");
    drop(pool);
    std::fs::remove_file(&path).ok();
}

fn live_probe() -> (HealthStatus, &'static CStr, Option<&'static CStr>) {
    (HealthStatus::Ok, c"wave2_live", Some(c"alive"))
}

fn ready_probe() -> (HealthStatus, &'static CStr, Option<&'static CStr>) {
    (HealthStatus::Ok, c"wave2_ready", Some(c"ready"))
}

#[test]
fn healthz_probe_kinds() {
    healthz::register_fn_with_kind("wave2_live", ProbeKind::Liveness, live_probe)
        .expect("register liveness");
    healthz::register_fn_with_kind("wave2_ready", ProbeKind::Readiness, ready_probe)
        .expect("register readiness");

    let (live_ok, live_json) = healthz::check_kind(ProbeKind::Liveness);
    assert!(live_ok, "{live_json}");
    assert!(live_json.contains("wave2_live"), "{live_json}");
    assert!(!live_json.contains("wave2_ready"), "{live_json}");

    let (ready_ok, ready_json) = healthz::check_kind(ProbeKind::Readiness);
    assert!(ready_ok, "{ready_json}");
    assert!(ready_json.contains("wave2_ready"), "{ready_json}");
    assert!(!ready_json.contains("wave2_live"), "{ready_json}");

    healthz::unregister("wave2_live").expect("unregister live");
    healthz::unregister("wave2_ready").expect("unregister ready");
}

#[test]
fn http_client_and_graphql_ws_wave2_setters() {
    let mut client = HttpClient::new().expect("http client");
    client.set_connect_timeout(Duration::from_millis(1500));
    client
        .set_proxy(Some("http://127.0.0.1:8080"))
        .expect("set_proxy");
    client.set_proxy(None).expect("clear proxy");
    assert!(client.set_proxy(Some("")).is_err());
    assert!(client.set_client_cert(None, Some("/tmp/key.pem")).is_err());
    client
        .set_client_cert(None, None)
        .expect("clear client cert");

    let schema = Arc::new(GraphqlSchema::new().expect("schema"));
    let mut ws = GraphqlWs::new(schema).expect("graphql ws");
    ws.set_auth_cb(|params| params.is_some());
    ws.clear_auth_cb();
}

#[test]
fn sql_pool_send_sync_bounds() {
    fn assert_send_sync<T: Send + Sync>() {}
    fn assert_send<T: Send>() {}

    assert_send_sync::<PgPool>();
    assert_send_sync::<MySqlPool>();
    assert_send::<PgPoolGuard<'_>>();
    assert_send::<MySqlPoolGuard<'_>>();
    let _ = Method::Get;
}
