//! Built-in CWIST middleware factories exposed as ordinary Rust values.
//!
//! Each function returns a [`BuiltinMiddleware`] that can be passed to
//! [`App::use_builtin_middleware`](crate::App::use_builtin_middleware). They do
//! not allocate on the Rust side beyond a few small stack values.
//!
//! ```no_run
//! use cwist::App;
//!
//! let mut app = App::new().unwrap();
//! app.use_builtin_middleware(cwist::middleware::request_id(None)).unwrap();
//! app.use_builtin_middleware(cwist::middleware::access_log(cwist::middleware::LogFormat::Combined))
//!     .unwrap();
//! ```

use crate::Error;
use cwist_sys as sys;
use std::ffi::CString;
use std::sync::Once;

/// A built-in CWIST middleware, ready for
/// [`App::use_builtin_middleware`](crate::App::use_builtin_middleware).
///
/// Only the factories in this module create one, so CWIST only ever calls
/// its own middleware. Any other C function pointer cannot be passed in from
/// safe code; it would need its own unsafe contract:
///
/// ```compile_fail
/// let mut app = cwist::App::new().unwrap();
/// app.use_builtin_middleware(None).unwrap();
/// ```
///
/// ```compile_fail
/// unsafe extern "C" fn mine(
///     _req: *mut cwist_sys::cwist_http_request,
///     _res: *mut cwist_sys::cwist_http_response,
///     _next: cwist_sys::cwist_handler_func,
/// ) {
/// }
/// let mut app = cwist::App::new().unwrap();
/// app.use_builtin_middleware(Some(mine)).unwrap();
/// ```
#[derive(Debug, Clone, Copy)]
pub struct BuiltinMiddleware {
    func: unsafe extern "C" fn(
        *mut sys::cwist_http_request,
        *mut sys::cwist_http_response,
        sys::cwist_handler_func,
    ),
}

impl BuiltinMiddleware {
    /// Wraps what a CWIST factory returned, or `None` if it returned NULL.
    fn from_factory(func: sys::cwist_middleware_func) -> Option<BuiltinMiddleware> {
        func.map(|func| BuiltinMiddleware { func })
    }

    /// For factories that never return NULL.
    fn from_static(func: sys::cwist_middleware_func) -> BuiltinMiddleware {
        Self::from_factory(func).expect("CWIST middleware factory returned NULL")
    }

    pub(crate) fn as_sys(self) -> sys::cwist_middleware_func {
        Some(self.func)
    }
}

/// Access-log output format.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[non_exhaustive]
pub enum LogFormat {
    /// Common log format.
    Common,
    /// Combined log format.
    Combined,
    /// JSON log format.
    Json,
}

impl LogFormat {
    fn to_sys(self) -> sys::cwist_log_format_t {
        match self {
            LogFormat::Common => sys::CWIST_LOG_COMMON,
            LogFormat::Combined => sys::CWIST_LOG_COMBINED,
            LogFormat::Json => sys::CWIST_LOG_JSON,
        }
    }
}

/// Request ID middleware.
///
/// Currently the `header_name` parameter is ignored by CWIST and the header
/// is always `X-Request-Id`.
pub fn request_id(_header_name: Option<&str>) -> BuiltinMiddleware {
    // SAFETY: cwist_mw_request_id returns a static function pointer; the
    // header_name argument is currently unused.
    BuiltinMiddleware::from_static(unsafe { sys::cwist_mw_request_id(std::ptr::null()) })
}

/// Access-log middleware.
pub fn access_log(format: LogFormat) -> BuiltinMiddleware {
    // SAFETY: cwist_mw_access_log returns a static function pointer.
    BuiltinMiddleware::from_static(unsafe { sys::cwist_mw_access_log(format.to_sys()) })
}

/// Per-IP fixed-window rate limiter.
///
/// `requests_per_minute` defaults to 60 if zero or negative.
pub fn rate_limit_ip(requests_per_minute: i32) -> BuiltinMiddleware {
    // SAFETY: cwist_mw_rate_limit_ip returns a static function pointer.
    BuiltinMiddleware::from_static(unsafe { sys::cwist_mw_rate_limit_ip(requests_per_minute) })
}

/// Prometheus metrics collection middleware.
pub fn metrics() -> BuiltinMiddleware {
    // SAFETY: cwist_mw_metrics returns a static function pointer.
    BuiltinMiddleware::from_static(unsafe { sys::cwist_mw_metrics() })
}

/// Same-origin-only CORS middleware.
///
/// It adds no `Access-Control-Allow-Origin` header, so browsers keep
/// cross-origin requests blocked; it exists for compatibility with the C
/// entry point `cwist_mw_cors`. To allow cross-origin requests use
/// [`cors_allow_origin`].
pub fn cors() -> BuiltinMiddleware {
    // SAFETY: cwist_mw_cors returns a static function pointer.
    BuiltinMiddleware::from_static(unsafe { sys::cwist_mw_cors() })
}

/// CORS middleware that allows one exact origin (for example
/// `"https://app.example"`), or every origin with `"*"`.
///
/// Requests whose `Origin` matches receive the CORS headers, and a matching
/// `OPTIONS` preflight is answered with `204 No Content`. Middleware runs for
/// routed requests only, so the path needs an `OPTIONS` route (for example
/// `app.route_with(Method::Options, path, ..)`); without one CWIST answers
/// the preflight with `405` before the middleware runs. Other origins get
/// no CORS headers and continue through the chain. CWIST copies the origin
/// and keeps at most eight distinct origins per process; past that this
/// returns [`Error::Middleware`]. An origin containing a NUL byte returns
/// [`Error::InteriorNul`].
pub fn cors_allow_origin(origin: &str) -> Result<BuiltinMiddleware, Error> {
    let origin = CString::new(origin).map_err(|_| Error::InteriorNul("CORS origin"))?;
    // SAFETY: the origin is live for the call and CWIST copies it; the
    // factory returns a static function pointer or NULL.
    BuiltinMiddleware::from_factory(unsafe { sys::cwist_mw_cors_allow_origin(origin.as_ptr()) })
        .ok_or(Error::Middleware)
}

/// Configuration for [`cors_config`].
#[derive(Debug, Clone, Default)]
pub struct CorsConfig<'a> {
    /// Allowed `Origin` values (exact strings or `"*"`).
    pub allowed_origins: &'a [&'a str],
    /// Whether `Access-Control-Allow-Credentials: true` is emitted.
    pub allow_credentials: bool,
    /// Optional `Access-Control-Allow-Methods` header value.
    pub allowed_methods: Option<&'a str>,
    /// Optional `Access-Control-Allow-Headers` header value.
    pub allowed_headers: Option<&'a str>,
    /// Preflight cache lifetime in seconds (`None` uses CWIST's default of 86400).
    pub max_age_seconds: Option<i32>,
}

/// Configurable CORS middleware supporting multiple allowed origins,
/// credentials, custom methods/headers and preflight `Max-Age`.
///
/// CWIST copies the strings and keeps a bounded number of configurations per
/// process; invalid configurations or exhausted slots return
/// [`Error::Middleware`].
pub fn cors_config(config: &CorsConfig<'_>) -> Result<BuiltinMiddleware, Error> {
    let origins = crate::support::CStrArray::new(config.allowed_origins, "CORS origin")?;
    let methods = crate::support::opt_cstr(config.allowed_methods, "CORS allowed methods")?;
    let headers = crate::support::opt_cstr(config.allowed_headers, "CORS allowed headers")?;
    let max_age = config.max_age_seconds.unwrap_or(-1);
    // SAFETY: all strings and the origin array are live for the call and
    // copied by CWIST; the factory returns a static function pointer or NULL.
    BuiltinMiddleware::from_factory(unsafe {
        sys::cwist_mw_cors_config(
            if origins.len() == 0 {
                std::ptr::null()
            } else {
                origins.as_ptr()
            },
            origins.len(),
            config.allow_credentials,
            crate::support::opt_ptr(&methods),
            crate::support::opt_ptr(&headers),
            max_age,
        )
    })
    .ok_or(Error::Middleware)
}

/// JWT bearer-token authentication middleware.
///
/// CWIST keeps at most eight distinct secrets per process. Past that this
/// returns [`Error::Middleware`], so an app cannot end up serving without the
/// authentication it asked for. A secret containing a NUL byte returns
/// [`Error::InteriorNul`].
///
/// The secret is copied: it does not have to outlive the call.
pub fn jwt_auth(secret: &str) -> Result<BuiltinMiddleware, Error> {
    let secret = CString::new(secret).map_err(|_| Error::InteriorNul("JWT secret"))?;
    // SAFETY: cwist_mw_jwt_auth copies the secret and returns a static
    // function pointer, or NULL when its secret slots are full.
    BuiltinMiddleware::from_factory(unsafe { sys::cwist_mw_jwt_auth(secret.as_ptr()) })
        .ok_or(Error::Middleware)
}

/// Response compression middleware.
///
/// Compresses successful (2xx) responses with the first encoding the client
/// accepts, in the order gzip, deflate, br, zstd, and sets `Content-Encoding`.
/// Responses with a body smaller than `min_body_size` bytes, and deferred
/// responses (see [`AsyncResponse`](crate::AsyncResponse)), are sent as they
/// are. CWIST keeps one threshold per process: the last call sets it for
/// every app.
pub fn compress(min_body_size: usize) -> BuiltinMiddleware {
    // CWIST compresses only with registered backends and registers none by
    // itself. The registry is process-wide and unsynchronised, so register
    // the built-in ones exactly once, here: any server running this
    // middleware got it from an earlier call, which completed the
    // registration first.
    static BACKENDS: Once = Once::new();
    BACKENDS.call_once(|| {
        // SAFETY: the backend getters return static descriptors; the Once
        // makes these the only registry writes from the safe API.
        unsafe {
            sys::cwist_compress_register_backend(sys::cwist_compress_backend_gzip());
            sys::cwist_compress_register_backend(sys::cwist_compress_backend_deflate());
            sys::cwist_compress_register_backend(sys::cwist_compress_backend_brotli());
            sys::cwist_compress_register_backend(sys::cwist_compress_backend_zstd());
        }
    });
    // SAFETY: cwist_mw_compress returns a static function pointer.
    BuiltinMiddleware::from_static(unsafe { sys::cwist_mw_compress(min_body_size) })
}

/// OpenTelemetry tracing middleware with OTLP/HTTP export.
///
/// The first configuration fixes the process-wide exporter; later calls reuse
/// it. Export is fail-open and never fails or blocks a request on collector
/// errors. Strings are copied by CWIST.
pub fn otel_trace(
    endpoint: Option<&str>,
    service_name: Option<&str>,
    queue_cap: usize,
    batch_size: usize,
) -> Result<BuiltinMiddleware, Error> {
    let endpoint = endpoint
        .map(|s| CString::new(s).map_err(|_| Error::InteriorNul("OTLP endpoint")))
        .transpose()?;
    let service_name = service_name
        .map(|s| CString::new(s).map_err(|_| Error::InteriorNul("service name")))
        .transpose()?;
    let cfg = sys::cwist_otel_cfg_t {
        endpoint: endpoint.as_ref().map_or(std::ptr::null(), |s| s.as_ptr()),
        service_name: service_name
            .as_ref()
            .map_or(std::ptr::null(), |s| s.as_ptr()),
        queue_cap,
        batch_size,
    };
    // SAFETY: all strings are live for the call and CWIST copies them.
    BuiltinMiddleware::from_factory(unsafe { sys::cwist_mw_otel_trace(&cfg) })
        .ok_or(Error::Middleware)
}

/// Sets or removes a custom HTTP header sent on OTLP/HTTP trace exports.
///
/// Pass `Some(value)` to set `name: value` (both must not contain CR/LF or
/// NUL bytes) or `None` to remove `name`.
pub fn otel_set_header(name: &str, value: Option<&str>) -> Result<(), Error> {
    let name = CString::new(name).map_err(|_| Error::InteriorNul("OTLP header name"))?;
    let value = crate::support::opt_cstr(value, "OTLP header value")?;
    // SAFETY: both strings are valid for the call and copied by CWIST.
    crate::support::check(
        unsafe { sys::cwist_otel_set_header(name.as_ptr(), crate::support::opt_ptr(&value)) },
        "cwist_otel_set_header",
    )
}

/// CSRF protection with the double-submit cookie pattern.
///
/// Safe requests (`GET`, `HEAD`, `OPTIONS`) get a `csrf_token` cookie when
/// they have none; unsafe requests must send the same value back as the
/// `X-CSRF-Token` header or a `_csrf` form field, or they are answered 403.
/// Handlers read the token with
/// [`Request::csrf_token`](crate::Request::csrf_token).
///
/// Tokens are signed with the app's session secret
/// ([`App::use_session`](crate::App::use_session)); without one a random
/// key is created now, which invalidates tokens at every restart.
pub fn csrf(app: &crate::App) -> BuiltinMiddleware {
    // SAFETY: the app is live; the factory returns a static function.
    BuiltinMiddleware::from_static(unsafe { sys::cwist_mw_csrf(app.raw.as_ptr()) })
}

/// Session middleware: loads the signed session cookie before the handler
/// and commits it afterwards. Handlers use
/// [`Request::session`](crate::Request::session). Creates a random session
/// secret when the app has none.
pub fn session(app: &crate::App) -> BuiltinMiddleware {
    // SAFETY: the app is live; the factory returns a static function.
    BuiltinMiddleware::from_static(unsafe { sys::cwist_mw_session(app.raw.as_ptr()) })
}

/// Signature-based request screening (WAF-lite): requests whose path,
/// query, header names or text bodies match an attack signature get 400.
/// A best-effort tripwire, not a security boundary.
pub fn waf_lite() -> BuiltinMiddleware {
    // SAFETY: the factory returns a static function.
    BuiltinMiddleware::from_static(unsafe { sys::cwist_mw_waf_lite() })
}

/// Whether `input` passes the WAF-lite signature screen.
pub fn waf_is_safe(input: &[u8]) -> bool {
    // SAFETY: input is read for its length only.
    unsafe { sys::cwist_waf_is_safe(input.as_ptr().cast(), input.len()) }
}

/// Appends a custom ASCII attack signature rule to the process-wide WAF-lite
/// screen. Fails on an empty pattern, interior NUL, or rule-table exhaustion.
pub fn waf_add_rule(pattern: &str) -> Result<(), Error> {
    let pattern = CString::new(pattern).map_err(|_| Error::InteriorNul("WAF rule pattern"))?;
    // SAFETY: pattern is a valid C string and copied by CWIST.
    crate::support::rc(
        unsafe { sys::cwist_waf_add_rule(pattern.as_ptr()) },
        "cwist_waf_add_rule",
    )
}

/// Toggles WAF-lite audit (detect-only) mode.
///
/// When `audit_only` is `true`, flagged requests are logged and marked with
/// `X-WAF-Audit: flagged` instead of being blocked with `400`.
pub fn waf_set_audit_mode(audit_only: bool) {
    // SAFETY: process-wide atomic/locked flag in CWIST.
    unsafe { sys::cwist_waf_set_audit_mode(audit_only) };
}

/// Escapes `input` for safe inclusion in HTML text and attribute values.
pub fn sanitize_html(input: &str) -> Result<String, Error> {
    let input = CString::new(input).map_err(|_| Error::InteriorNul("HTML input"))?;
    // SAFETY: input is a valid C string; the result is a cwist_alloc
    // string that take_cwist_str copies and frees.
    let out = unsafe { crate::support::take_cwist_str(sys::cwist_sanitize_html(input.as_ptr())) }
        .ok_or(Error::Call("cwist_sanitize_html"))?;
    String::from_utf8(out).map_err(|_| Error::Utf8)
}

/// Clears the process-local table of the per-IP rate limiter
/// ([`rate_limit_ip`]), so every client starts a new window.
pub fn rate_limit_reset() {
    // SAFETY: the table is internally locked.
    unsafe { sys::cwist_mw_rate_limit_reset() };
}

impl crate::App {
    /// Appends the compression middleware with its own size threshold
    /// (`cwist_mw_compress_ex`), unlike [`compress`], whose threshold is
    /// process-wide. The app owns the middleware state and releases it.
    pub fn use_compression(&mut self, min_body_size: usize) -> Result<(), Error> {
        let mut ctx: *mut std::ffi::c_void = std::ptr::null_mut();
        let mut destroy: sys::cwist_middleware_ctx_destroy_func = None;
        // SAFETY: the out pointers are valid; cwist_mw_compress_ex registers
        // the default backends itself and returns the middleware together
        // with its context and destructor.
        let mw = unsafe { sys::cwist_mw_compress_ex(min_body_size, &mut ctx, &mut destroy) };
        if mw.is_none() {
            return Err(Error::Middleware);
        }
        // SAFETY: the app is live; ownership of ctx passes to it with the
        // destructor the factory supplied, on every outcome.
        let err = unsafe { sys::cwist_app_use_ex(self.raw.as_ptr(), None, mw, ctx, destroy) };
        if crate::http::consume(err) {
            Ok(())
        } else {
            Err(Error::Middleware)
        }
    }
}

/// Per-IP rate limiter with a 60-second window shared through Redis (one
/// atomic Lua command per request), for several server processes behind
/// one limit.
///
/// The client is the socket peer; forwarded headers are ignored. A
/// rejected request gets 429 with `Retry-After`. When Redis cannot be
/// reached within `timeout`, requests are rejected if `fail_closed` is set
/// and let through otherwise. Positive timeouts round up to whole
/// milliseconds (at most 60 s) and zero selects the 50 ms default.
/// `key_prefix` defaults to `"cwist:rl:"`.
///
/// CWIST keeps the configuration, including the pool, for the rest of the
/// process, which is why the pool is `'static` (for example
/// `Box::leak(Box::new(pool))`). It supports eight distinct
/// configurations per process; an equal configuration reuses its slot.
/// Use a dedicated pool on database 0 without `AUTH`, and serve with one
/// worker so the pool is not shared across a fork.
pub fn rate_limit_ip_redis(
    pool: &'static crate::redis::RedisPool,
    requests_per_minute: u32,
    key_prefix: Option<&str>,
    timeout: std::time::Duration,
    fail_closed: bool,
) -> Result<BuiltinMiddleware, Error> {
    let prefix = crate::support::opt_cstr(key_prefix, "key prefix")?;
    let cfg = sys::cwist_rate_limit_redis_cfg_t {
        pool: pool.as_ptr(),
        requests_per_minute: i32::try_from(requests_per_minute).unwrap_or(i32::MAX),
        key_prefix: crate::support::opt_ptr(&prefix),
        timeout_ms: crate::support::timeout_ms(timeout, u32::MAX),
        fail_closed,
    };
    // SAFETY: the configuration is read for the call (CWIST copies the
    // prefix); the pool it keeps is 'static. The result is NULL or a
    // static function pointer.
    let mw = unsafe { sys::cwist_mw_rate_limit_ip_redis(&cfg) };
    if mw.is_none() {
        return Err(Error::Middleware);
    }
    Ok(BuiltinMiddleware::from_static(mw))
}
