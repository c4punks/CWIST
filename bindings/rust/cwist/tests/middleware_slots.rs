//! JWT secrets and Redis rate limiters each have eight process-wide slots.
//! Exercise their limits in a separate binary from other middleware tests.

use cwist::{middleware, App, Error, RedisPool};
use std::net::TcpListener;
use std::time::Duration;

#[test]
fn jwt_auth_fails_closed_when_the_secret_slots_are_full() {
    const SECRETS: [&str; 8] =
        ["slot-0", "slot-1", "slot-2", "slot-3", "slot-4", "slot-5", "slot-6", "slot-7"];
    for secret in SECRETS {
        middleware::jwt_auth(secret).expect("a free secret slot");
    }
    // A secret that is already registered reuses its slot.
    middleware::jwt_auth("slot-3").expect("the same secret reuses its slot");
    // A ninth distinct secret has nowhere to go: the factory fails instead of
    // handing out a middleware that would leave routes unauthenticated.
    assert_eq!(middleware::jwt_auth("one-too-many").unwrap_err(), Error::Middleware);

    // Middleware from the registered secrets still guards routes.
    let mut app = App::new().unwrap();
    app.use_builtin_middleware(middleware::jwt_auth("slot-0").unwrap()).unwrap();
    app.get("/r", |_req, res| res.set_body("open").unwrap()).unwrap();
    let raw = app.dispatch(b"GET /r HTTP/1.1\r\nHost: localhost\r\n\r\n").unwrap();
    let response = String::from_utf8(raw).unwrap();
    assert!(response.starts_with("HTTP/1.1 401"), "{response}");
}

#[test]
fn redis_limiter_rounds_sub_millisecond_timeouts_up() {
    // Registering the limiter needs a pool but sends no Redis commands.
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    let pool: &'static RedisPool =
        Box::leak(Box::new(RedisPool::new("127.0.0.1", port, 1).unwrap()));
    let register = |rpm, timeout| middleware::rate_limit_ip_redis(pool, rpm, None, timeout, true);

    // Fill the slots. Only a matching configuration can now be registered.
    register(1, Duration::from_millis(1)).unwrap();
    for rpm in 2..=8 {
        register(rpm, Duration::from_millis(50)).unwrap();
    }
    register(1, Duration::from_micros(500)).expect("reuses the 1 ms slot");
    register(2, Duration::ZERO).expect("reuses the default 50 ms slot");
}
