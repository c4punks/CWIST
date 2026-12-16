use crate::query::QueryMapRef;
use crate::support::{bytes, catch_leak, check, cstr, opt_cstr, opt_ptr, take_sstring, CBuf};
use crate::Error;
use cwist_sys as sys;
use std::ffi::{c_void, CStr, CString};
use std::marker::PhantomData;
use std::ops::{Deref, DerefMut};
use std::os::raw::{c_char, c_int};
use std::ptr::{self, NonNull};

/// HTTP request method.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[non_exhaustive]
pub enum Method {
    /// `GET`
    Get,
    /// `POST`
    Post,
    /// `PUT`
    Put,
    /// `DELETE`
    Delete,
    /// `PATCH`
    Patch,
    /// `HEAD`
    Head,
    /// `OPTIONS`
    Options,
    /// `CONNECT`
    Connect,
    /// A method CWIST did not recognise.
    Unknown,
}

impl Method {
    pub(crate) fn from_sys(m: sys::cwist_http_method_t) -> Method {
        match m {
            m if m == sys::CWIST_HTTP_GET => Method::Get,
            m if m == sys::CWIST_HTTP_POST => Method::Post,
            m if m == sys::CWIST_HTTP_PUT => Method::Put,
            m if m == sys::CWIST_HTTP_DELETE => Method::Delete,
            m if m == sys::CWIST_HTTP_PATCH => Method::Patch,
            m if m == sys::CWIST_HTTP_HEAD => Method::Head,
            m if m == sys::CWIST_HTTP_OPTIONS => Method::Options,
            m if m == sys::CWIST_HTTP_CONNECT => Method::Connect,
            _ => Method::Unknown,
        }
    }

    pub(crate) fn to_sys(self) -> sys::cwist_http_method_t {
        match self {
            Method::Get => sys::CWIST_HTTP_GET,
            Method::Post => sys::CWIST_HTTP_POST,
            Method::Put => sys::CWIST_HTTP_PUT,
            Method::Delete => sys::CWIST_HTTP_DELETE,
            Method::Patch => sys::CWIST_HTTP_PATCH,
            Method::Head => sys::CWIST_HTTP_HEAD,
            Method::Options => sys::CWIST_HTTP_OPTIONS,
            Method::Connect => sys::CWIST_HTTP_CONNECT,
            Method::Unknown => sys::CWIST_HTTP_UNKNOWN,
        }
    }

    /// The method token as CWIST writes it, e.g. `"GET"`.
    pub fn as_str(self) -> &'static str {
        // SAFETY: the function returns a pointer to a static string.
        unsafe { c_str(sys::cwist_http_method_to_string(self.to_sys())) }.unwrap_or("UNKNOWN")
    }

    /// Parses a method token (case-sensitive, as HTTP requires). Anything
    /// CWIST does not implement is [`Method::Unknown`].
    pub fn parse(token: &str) -> Method {
        // SAFETY: the bytes are read for the call only.
        Method::from_sys(unsafe {
            sys::cwist_http_string_to_method_len(token.as_ptr().cast(), token.len())
        })
    }

    /// As [`Method::parse`], through the NUL-terminated C entry point.
    pub fn parse_cstr(token: &CStr) -> Method {
        // SAFETY: token is a valid C string for the call.
        Method::from_sys(unsafe { sys::cwist_http_string_to_method(token.as_ptr()) })
    }
}

/// The standard reason phrase of an HTTP status code (`404` gives
/// `"Not Found"`), or `None` for a code CWIST has no phrase for.
pub fn status_reason(status: u16) -> Option<&'static str> {
    // SAFETY: the function returns a static string or NULL.
    unsafe { c_str(sys::cwist_http_status_reason(c_int::from(status))) }
}

/// Formats seconds since the Unix epoch as an HTTP-date
/// (`Sun, 06 Nov 1994 08:49:37 GMT`).
pub fn format_http_date(unix_seconds: i64) -> String {
    let mut buf = [0u8; 64];
    // SAFETY: buf is writable for its length; CWIST NUL-terminates within it.
    unsafe {
        sys::cwist_http_format_date(
            unix_seconds as sys::time_t,
            buf.as_mut_ptr().cast(),
            buf.len(),
        )
    };
    let end = buf.iter().position(|&b| b == 0).unwrap_or(0);
    String::from_utf8_lossy(&buf[..end]).into_owned()
}

/// Parses an HTTP-date (IMF-fixdate, RFC 850 or asctime form) into seconds
/// since the Unix epoch. `None` when the text is not a valid date.
pub fn parse_http_date(text: &str) -> Option<i64> {
    let text = CString::new(text).ok()?;
    // SAFETY: text is a valid C string for the call.
    let t = unsafe { sys::cwist_http_parse_date(text.as_ptr()) };
    (t != -1).then_some(t as i64)
}

/// Checks a `cwist_error_t` and releases it, as C callers must.
pub(crate) fn consume(mut err: sys::cwist_error_t) -> bool {
    // SAFETY: err is a valid value returned by CWIST; dispose frees only a
    // JSON payload it owns and leaves the struct valid.
    unsafe {
        let ok = sys::cwist_error_is_ok_extern(&err);
        sys::cwist_error_dispose(&mut err);
        ok
    }
}

/// A NUL-terminated C string returned by CWIST, borrowed for `'a`, if it
/// is present and valid UTF-8.
///
/// # Safety
/// `p` is NULL or a NUL-terminated string that stays valid during `'a`.
pub(crate) unsafe fn c_str<'a>(p: *const std::os::raw::c_char) -> Option<&'a str> {
    if p.is_null() {
        return None;
    }
    // SAFETY: guaranteed by the caller.
    unsafe { CStr::from_ptr(p) }.to_str().ok()
}

/// A length-carrying C string getter of a request (`cwist_http_request_path`
/// and friends).
type RequestField =
    unsafe extern "C" fn(*const sys::cwist_http_request, *mut usize) -> *const c_char;

/// The request passed to a route handler.
///
/// Borrows CWIST's request object for one handler call. Values its getters
/// return borrow the `Request` itself, so they cannot outlive the call, and
/// in middleware they cannot be held across [`Next::run`](crate::Next::run),
/// which takes the request mutably: the rest of the chain may rewrite the
/// fields they point into. Read them again after `run` returns, or copy them
/// first with [`Request::to_owned`].
///
/// Neither `Send` nor `Sync`: CWIST runs one handler call on one thread.
pub struct Request<'a> {
    raw: NonNull<sys::cwist_http_request>,
    _borrow: PhantomData<&'a sys::cwist_http_request>,
}

impl<'a> Request<'a> {
    /// # Safety
    /// `raw` points to a request that CWIST keeps alive for `'a`, and that
    /// nothing else modifies while this value is borrowed (a `&mut Request`
    /// handed to the rest of a middleware chain may modify it).
    pub(crate) unsafe fn from_raw(raw: NonNull<sys::cwist_http_request>) -> Self {
        Request {
            raw,
            _borrow: PhantomData,
        }
    }

    pub(crate) fn raw(&self) -> NonNull<sys::cwist_http_request> {
        self.raw
    }

    fn get(&self) -> &sys::cwist_http_request {
        // SAFETY: from_raw's contract.
        unsafe { self.raw.as_ref() }
    }

    fn field(&self, getter: RequestField) -> &[u8] {
        let mut len = 0usize;
        // SAFETY: the request is live; the returned pointer is borrowed from
        // it and holds `len` bytes until the field changes, which needs
        // `&mut self`.
        unsafe { bytes(getter(self.raw.as_ptr(), &mut len), len) }
    }

    /// The request method.
    pub fn method(&self) -> Method {
        // SAFETY: the request is live.
        Method::from_sys(unsafe { sys::cwist_http_request_method(self.raw.as_ptr()) })
    }

    /// The request path without the query string, e.g. `/users/7`, or
    /// `None` if it is not valid UTF-8.
    pub fn path(&self) -> Option<&str> {
        std::str::from_utf8(self.field(sys::cwist_http_request_path)).ok()
    }

    /// The protocol version, e.g. `HTTP/1.1`, if CWIST recorded one.
    pub fn version(&self) -> Option<&str> {
        let v = self.field(sys::cwist_http_request_version);
        if v.is_empty() {
            return None;
        }
        std::str::from_utf8(v).ok()
    }

    /// The request body.
    pub fn body(&self) -> &[u8] {
        self.field(sys::cwist_http_request_body)
    }

    /// The value of a request header (case-insensitive name), if present and
    /// valid UTF-8.
    pub fn header(&self, name: &str) -> Option<&str> {
        let name = CString::new(name).ok()?;
        // SAFETY: the request is live; the value is owned by its header list.
        unsafe {
            c_str(sys::cwist_http_request_header(
                self.raw.as_ptr(),
                name.as_ptr(),
            ))
        }
    }

    /// The 32-character OpenTelemetry trace ID for this request, if it is
    /// running behind [`middleware::otel_trace`](crate::middleware::otel_trace).
    pub fn otel_trace_id(&self) -> Option<&str> {
        // SAFETY: CWIST keeps the ID valid for this handler call.
        unsafe { c_str(sys::cwist_mw_otel_get_trace_id(self.raw.as_ptr())) }
    }

    /// A path parameter captured by a `:name` segment of the route.
    pub fn param(&self, name: &str) -> Option<&str> {
        let name = CString::new(name).ok()?;
        // SAFETY: the request is live; the value is owned by its parameter map.
        unsafe {
            c_str(sys::cwist_http_request_path_param(
                self.raw.as_ptr(),
                name.as_ptr(),
            ))
        }
    }

    /// A query-string parameter (`?name=value`), percent-decoded.
    pub fn query(&self, name: &str) -> Option<&str> {
        let name = CString::new(name).ok()?;
        // SAFETY: as in param.
        unsafe {
            c_str(sys::cwist_http_request_query_param(
                self.raw.as_ptr(),
                name.as_ptr(),
            ))
        }
    }

    /// Every decoded query parameter, as a borrowed map.
    pub fn query_params(&self) -> Option<QueryMapRef<'_>> {
        // SAFETY: the map belongs to the request and lives as long as it.
        unsafe { QueryMapRef::from_raw(self.get().query_params) }
    }

    /// Every path parameter of the matched route, as a borrowed map.
    pub fn path_params(&self) -> Option<QueryMapRef<'_>> {
        // SAFETY: as in query_params.
        unsafe { QueryMapRef::from_raw(self.get().path_params) }
    }

    /// Calls `visit(name, value)` for every request header in list order,
    /// until it returns `false`. Returns the number of headers visited.
    pub fn for_each_header(&self, mut visit: impl FnMut(&[u8], &[u8]) -> bool) -> usize {
        unsafe extern "C" fn tramp(
            ctx: *mut c_void,
            name: *const c_char,
            name_len: usize,
            value: *const c_char,
            value_len: usize,
        ) -> c_int {
            let mut stop = true;
            catch_leak(|| {
                // SAFETY: ctx is the `&mut dyn FnMut` for_each_header passed,
                // live for the whole iteration; the pointers hold the given
                // lengths for this call.
                unsafe {
                    let visit = &mut *ctx.cast::<&mut dyn FnMut(&[u8], &[u8]) -> bool>();
                    stop = !visit(bytes(name, name_len), bytes(value, value_len));
                }
            });
            c_int::from(stop)
        }
        let mut visit: &mut dyn FnMut(&[u8], &[u8]) -> bool = &mut visit;
        // SAFETY: the request is live; ctx points at `visit`, which outlives
        // the call; a panic in the visitor is caught and stops the iteration.
        unsafe {
            sys::cwist_http_request_foreach_header(
                self.raw.as_ptr(),
                Some(tramp),
                (&mut visit as *mut &mut dyn FnMut(&[u8], &[u8]) -> bool).cast(),
            )
        }
    }

    /// Every request header as `(name, value)` pairs, in the order CWIST
    /// stores them. Pairs that are not valid UTF-8 are skipped.
    pub fn headers(&self) -> Vec<(&str, &str)> {
        let mut raw: Vec<(*const u8, usize, *const u8, usize)> = Vec::new();
        self.for_each_header(|k, v| {
            raw.push((k.as_ptr(), k.len(), v.as_ptr(), v.len()));
            true
        });
        raw.into_iter()
            .filter_map(|(k, kl, v, vl)| {
                // SAFETY: the header strings belong to the request and stay
                // valid while it is borrowed (from_raw's contract); the
                // visitor only narrowed their lifetime to one call.
                let (k, v) = unsafe {
                    (
                        std::slice::from_raw_parts(k, kl),
                        std::slice::from_raw_parts(v, vl),
                    )
                };
                Some((std::str::from_utf8(k).ok()?, std::str::from_utf8(v).ok()?))
            })
            .collect()
    }

    /// The raw query string without the leading `?`, e.g. `a=1&b=2`.
    pub fn query_string(&self) -> Option<&str> {
        std::str::from_utf8(self.field(sys::cwist_http_request_query)).ok()
    }

    /// The peer address as text (HTTP/1, HTTP/2 or HTTP/3; IPv4-mapped IPv6
    /// is shown as IPv4), or `None` when it is unknown, as it is for an
    /// in-memory dispatch.
    pub fn client_ip(&self) -> Option<String> {
        // SAFETY: the request is live; the result is a new sstring we own.
        let ip = unsafe { take_sstring(sys::cwist_http_request_client_ip(self.raw.as_ptr())) }?;
        String::from_utf8(ip).ok()
    }

    /// Whether the connection stays open after this exchange.
    pub fn keep_alive(&self) -> bool {
        self.get().keep_alive
    }

    /// The HTTP/2 or HTTP/3 stream ID; 0 for HTTP/1.x.
    pub fn stream_id(&self) -> u32 {
        self.get().stream_id
    }

    /// Whether the client asked for an HTML fragment instead of a full page
    /// (`HX-Request: true` or a `Turbo-Frame` header).
    pub fn wants_fragment(&self) -> bool {
        // SAFETY: the request is live.
        unsafe { sys::cwist_http_request_wants_fragment(self.raw.as_ptr()) }
    }

    /// The element id a fragment request will swap the answer into
    /// (`Turbo-Frame`, then `HX-Target`), if the client sent one.
    pub fn fragment_target(&self) -> Option<&str> {
        // SAFETY: the request is live and owns the returned string.
        unsafe { c_str(sys::cwist_http_request_fragment_target(self.raw.as_ptr())) }
    }

    /// Copies the method, path, query string, headers and body, so they can
    /// be kept past the handler call or across [`Next::run`](crate::Next::run).
    pub fn to_owned(&self) -> OwnedRequest {
        OwnedRequest {
            method: self.method(),
            path: self.path().unwrap_or_default().to_owned(),
            query: self.query_string().unwrap_or_default().to_owned(),
            headers: self
                .headers()
                .into_iter()
                .map(|(k, v)| (k.to_owned(), v.to_owned()))
                .collect(),
            body: self.body().to_vec(),
        }
    }
}

/// A copy of a request, made with [`Request::to_owned`].
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct OwnedRequest {
    /// The request method.
    pub method: Method,
    /// The path without the query string.
    pub path: String,
    /// The raw query string without the leading `?`.
    pub query: String,
    /// Header `(name, value)` pairs in the order CWIST stored them.
    pub headers: Vec<(String, String)>,
    /// The request body.
    pub body: Vec<u8>,
}

impl OwnedRequest {
    /// The first header named `name`, compared case-insensitively.
    pub fn header(&self, name: &str) -> Option<&str> {
        self.headers
            .iter()
            .find(|(k, _)| k.eq_ignore_ascii_case(name))
            .map(|(_, v)| v.as_str())
    }
}

/// A request object owned by Rust: parsed from bytes or created empty, and
/// destroyed on drop. Dereferences to [`Request`] for the getters.
///
/// Neither `Send` nor `Sync`.
pub struct ParsedRequest {
    req: Request<'static>,
}

impl ParsedRequest {
    /// Takes ownership of a request CWIST allocated for the caller.
    ///
    /// # Safety
    /// `raw` is NULL or a live request nothing else owns or modifies.
    pub(crate) unsafe fn adopt(raw: *mut sys::cwist_http_request) -> Option<ParsedRequest> {
        // SAFETY: the request is owned by the new value until drop, so it is
        // live and unmodified for as long as `req` can be borrowed.
        NonNull::new(raw).map(|raw| ParsedRequest {
            req: unsafe { Request::from_raw(raw) },
        })
    }

    /// Creates an empty request (`cwist_http_request_create`).
    pub fn new() -> Result<ParsedRequest, Error> {
        // SAFETY: no preconditions; the result is a new request we own.
        unsafe { Self::adopt(sys::cwist_http_request_create()) }
            .ok_or(Error::Call("cwist_http_request_create"))
    }

    /// Parses one HTTP/1.x request from `raw`; the body may be binary.
    /// `None` when the bytes are not a valid request.
    pub fn parse(raw: &[u8]) -> Option<ParsedRequest> {
        // SAFETY: raw is read for the call only; CWIST copies what it keeps
        // and returns a new request the caller owns.
        unsafe {
            Self::adopt(sys::cwist_http_parse_request_len(
                raw.as_ptr().cast(),
                raw.len(),
            ))
        }
    }

    /// As [`ParsedRequest::parse`], through the NUL-terminated
    /// `cwist_http_parse_request`.
    pub fn parse_cstr(raw: &CStr) -> Option<ParsedRequest> {
        // SAFETY: raw is a valid C string for the call; the result is a new
        // request the caller owns.
        unsafe { Self::adopt(sys::cwist_http_parse_request(raw.as_ptr())) }
    }
}

impl Deref for ParsedRequest {
    type Target = Request<'static>;
    fn deref(&self) -> &Request<'static> {
        &self.req
    }
}

impl Drop for ParsedRequest {
    fn drop(&mut self) {
        // SAFETY: the request is live and owned by this value.
        unsafe { sys::cwist_http_request_destroy(self.req.raw.as_ptr()) };
    }
}

/// The response a route handler fills in.
///
/// Borrows CWIST's response object for one handler call. Neither `Send` nor
/// `Sync`.
pub struct Response<'a> {
    raw: NonNull<sys::cwist_http_response>,
    _borrow: PhantomData<&'a mut sys::cwist_http_response>,
}

impl<'a> Response<'a> {
    /// # Safety
    /// `raw` points to a response that CWIST keeps alive, and that nothing
    /// else accesses, for `'a`.
    pub(crate) unsafe fn from_raw(raw: NonNull<sys::cwist_http_response>) -> Self {
        Response {
            raw,
            _borrow: PhantomData,
        }
    }

    pub(crate) fn raw(&self) -> NonNull<sys::cwist_http_response> {
        self.raw
    }

    /// The response pointer for a mutating C call, or [`Error::Deferred`]
    /// once it has been deferred: from then on an
    /// [`AsyncResponse`](crate::AsyncResponse) completion may write it from
    /// another thread, so Rust must not touch it again.
    pub(crate) fn live(&mut self) -> Result<*mut sys::cwist_http_response, Error> {
        if self.is_deferred() {
            Err(Error::Deferred)
        } else {
            Ok(self.raw.as_ptr())
        }
    }

    /// As [`Response::live`], for reads.
    fn readable(&self) -> Option<*const sys::cwist_http_response> {
        (!self.is_deferred()).then_some(self.raw.as_ptr().cast_const())
    }

    /// Whether [`AsyncResponse::defer`](crate::AsyncResponse::defer) took this
    /// response. A deferred response is answered by its `AsyncResponse`:
    /// [`status`](Self::status) returns 0, [`set_status`](Self::set_status)
    /// does nothing, getters return nothing and the other setters return
    /// [`Error::Deferred`].
    pub fn is_deferred(&self) -> bool {
        // SAFETY: from_raw's contract. Only cwist_async_defer writes this
        // field, on the thread running the handler (this one); completions on
        // other threads never do, so reading it alone cannot race with them.
        unsafe { self.raw.as_ref() }.deferred
    }

    /// The current status code, or 0 once the response has been deferred.
    pub fn status(&self) -> u16 {
        match self.readable() {
            // SAFETY: the response is live and not deferred.
            Some(res) => {
                u16::try_from(unsafe { sys::cwist_http_response_status(res) }).unwrap_or(0)
            }
            None => 0,
        }
    }

    /// Sets the status code, e.g. `201`. Does nothing once the response has
    /// been deferred.
    pub fn set_status(&mut self, code: u16) {
        if let Ok(res) = self.live() {
            // SAFETY: the response is live and not deferred.
            unsafe { sys::cwist_http_response_set_status(res, code.into()) };
        }
    }

    /// Replaces the response body with a copy of `body`. A zero-copy body
    /// or a pending file stream set earlier is dropped.
    pub fn set_body(&mut self, body: impl AsRef<[u8]>) -> Result<(), Error> {
        let body = body.as_ref();
        let res = self.live()?;
        // SAFETY: the response is live; CWIST copies the bytes.
        if unsafe { sys::cwist_http_response_set_body(res, body.as_ptr().cast(), body.len()) } == 0
        {
            Ok(())
        } else {
            Err(Error::Body)
        }
    }

    /// The current body: the zero-copy body when one is set, the buffered
    /// body otherwise (a file stream or producer stream is not included).
    /// Empty once the response has been deferred.
    pub fn body(&self) -> &[u8] {
        let Some(res) = self.readable() else {
            return &[];
        };
        let mut len = 0usize;
        // SAFETY: the response is live; the body stays valid until it is
        // replaced, which needs `&mut self`.
        unsafe { bytes(sys::cwist_http_response_body(res, &mut len).cast(), len) }
    }

    /// Adds a response header. CWIST copies both strings and rejects names or
    /// values containing CR or LF.
    pub fn add_header(&mut self, name: &str, value: &str) -> Result<(), Error> {
        let name = CString::new(name).map_err(|_| Error::InteriorNul("header name"))?;
        let value = CString::new(value).map_err(|_| Error::InteriorNul("header value"))?;
        let res = self.live()?;
        // SAFETY: the header list head belongs to the live response; CWIST
        // copies both strings before returning.
        let err = unsafe {
            sys::cwist_http_header_add(&mut (*res).headers, name.as_ptr(), value.as_ptr())
        };
        if consume(err) {
            Ok(())
        } else {
            Err(Error::Header)
        }
    }

    /// As [`Response::add_header`], storing the header in the response's
    /// arena when it has one (`cwist_http_response_header_add`), which saves
    /// two heap allocations per header.
    pub fn add_header_in_arena(&mut self, name: &str, value: &str) -> Result<(), Error> {
        let name = CString::new(name).map_err(|_| Error::InteriorNul("header name"))?;
        let value = CString::new(value).map_err(|_| Error::InteriorNul("header value"))?;
        let res = self.live()?;
        // SAFETY: the response is live; CWIST copies both strings.
        let err =
            unsafe { sys::cwist_http_response_header_add(res, name.as_ptr(), value.as_ptr()) };
        if consume(err) {
            Ok(())
        } else {
            Err(Error::Header)
        }
    }

    /// The first response header named `name` (case-insensitive).
    pub fn header(&self, name: &str) -> Option<&str> {
        let name = CString::new(name).ok()?;
        // SAFETY: the response is live; the value is owned by its header
        // list, which changes only through `&mut self`.
        unsafe {
            c_str(sys::cwist_http_response_header(
                self.readable()?,
                name.as_ptr(),
            ))
        }
    }

    /// Removes every header named `name`; returns how many were removed.
    pub fn remove_header(&mut self, name: &str) -> Result<usize, Error> {
        let name = cstr(name, "header name")?;
        let res = self.live()?;
        // SAFETY: the header list head belongs to the live response.
        Ok(unsafe { sys::cwist_http_header_remove(&mut (*res).headers, name.as_ptr()) })
    }

    /// Uses `body` as the response body without copying it
    /// (`cwist_http_response_set_body_ptr`).
    pub fn set_body_static(&mut self, body: &'static [u8]) -> Result<(), Error> {
        let res = self.live()?;
        // SAFETY: the response is live; a 'static slice is valid until the
        // response is sent, whenever that is.
        unsafe { sys::cwist_http_response_set_body_ptr(res, body.as_ptr().cast(), body.len()) };
        Ok(())
    }

    /// Uses the bytes of `body` as the response body without copying them
    /// (`cwist_http_response_set_body_ptr_managed`). CWIST owns `body` from
    /// here and drops it exactly once: after the response is sent, when the
    /// body is replaced, or when the response is destroyed. That may happen
    /// on another thread, hence `Send`.
    pub fn set_body_shared<T>(&mut self, body: T) -> Result<(), Error>
    where
        T: AsRef<[u8]> + Send + 'static,
    {
        unsafe extern "C" fn cleanup<T>(_ptr: *const c_void, _len: usize, ctx: *mut c_void) {
            // SAFETY: ctx is the Box<T> leaked below; CWIST runs the hook once.
            catch_leak(|| drop(unsafe { Box::from_raw(ctx.cast::<T>()) }));
        }
        let res = self.live()?;
        let boxed = Box::into_raw(Box::new(body));
        // SAFETY: boxed is live and never moved or accessed again before the
        // cleanup hook drops it, so the slice it lends stays valid until then.
        let view: &[u8] = unsafe { (*boxed).as_ref() };
        // SAFETY: the response is live; ownership of boxed passes to it
        // together with the hook that releases it.
        unsafe {
            sys::cwist_http_response_set_body_ptr_managed(
                res,
                view.as_ptr().cast(),
                view.len(),
                Some(cleanup::<T>),
                boxed.cast(),
            )
        };
        Ok(())
    }

    /// Sets the `Alt-Svc` value advertised with this response, e.g.
    /// `h3=":443"; ma=86400`.
    pub fn set_alt_svc(&mut self, alt_svc: &str) -> Result<(), Error> {
        let alt_svc = cstr(alt_svc, "Alt-Svc value")?;
        let res = self.live()?;
        // SAFETY: the response is live; CWIST copies the string.
        unsafe { sys::cwist_http_response_set_alt_svc(res, alt_svc.as_ptr()) };
        Ok(())
    }

    /// Adds the default security headers (CSP, X-Frame-Options,
    /// Permissions-Policy and others) that are not already present.
    pub fn add_security_headers(&mut self) -> Result<(), Error> {
        let res = self.live()?;
        // SAFETY: the response is live.
        unsafe { sys::cwist_http_response_add_security_headers(res) };
        Ok(())
    }

    /// Adds `Strict-Transport-Security`. For HTTPS responses only (RFC 6797
    /// forbids it over plain HTTP).
    pub fn add_hsts(&mut self) -> Result<(), Error> {
        let res = self.live()?;
        // SAFETY: the response is live.
        unsafe { sys::cwist_http_response_add_hsts(res) };
        Ok(())
    }

    /// Answers with the file at `path`, buffered or streamed with
    /// `sendfile` as CWIST decides. `content_type` overrides the type
    /// guessed from the file name. Returns the file size.
    pub fn send_file(&mut self, path: &str, content_type: Option<&str>) -> Result<usize, Error> {
        let path = cstr(path, "file path")?;
        let content_type = opt_cstr(content_type, "content type")?;
        let res = self.live()?;
        let mut size = 0usize;
        // SAFETY: the response is live; CWIST copies the strings.
        check(
            unsafe {
                sys::cwist_http_response_send_file(
                    res,
                    path.as_ptr(),
                    opt_ptr(&content_type),
                    &mut size,
                )
            },
            "cwist_http_response_send_file",
        )?;
        Ok(size)
    }

    /// Switches the response to a chunked body the handler produces piece
    /// by piece. A body assigned before is discarded. On a cleartext HTTP/1
    /// socket the head goes out with the first write and each chunk as it is
    /// written; elsewhere the chunks are buffered until the handler returns.
    pub fn stream_begin(&mut self) -> Result<(), Error> {
        let res = self.live()?;
        // SAFETY: the response is live.
        crate::support::rc(
            unsafe { sys::cwist_http_response_stream_begin(res) },
            "cwist_http_response_stream_begin",
        )
    }

    /// Writes one chunk of a stream started with [`Response::stream_begin`].
    /// Fails before `stream_begin`, after `stream_end`, or when the peer is
    /// gone.
    pub fn stream_write(&mut self, chunk: &[u8]) -> Result<(), Error> {
        let res = self.live()?;
        // SAFETY: the response is live; the chunk is copied or sent before
        // the call returns.
        crate::support::rc(
            unsafe {
                sys::cwist_http_response_stream_write(res, chunk.as_ptr().cast(), chunk.len())
            },
            "cwist_http_response_stream_write",
        )
    }

    /// Ends the stream. Without it CWIST ends the stream when the handler
    /// returns.
    pub fn stream_end(&mut self) -> Result<(), Error> {
        let res = self.live()?;
        // SAFETY: the response is live.
        crate::support::rc(
            unsafe { sys::cwist_http_response_stream_end(res) },
            "cwist_http_response_stream_end",
        )
    }

    /// Serializes the response as HTTP/1.x bytes: status line, headers and
    /// body. A producer stream is ended first. Fails for a file-stream body,
    /// which needs a socket.
    pub fn serialize(&mut self) -> Result<Vec<u8>, Error> {
        let res = self.live()?;
        let mut out: *mut c_char = ptr::null_mut();
        let mut len = 0usize;
        // SAFETY: the response is live; on success `out` is a cwist_alloc
        // buffer of `len` bytes that the guard releases.
        let rc = unsafe { sys::cwist_http_response_serialize(res, &mut out, &mut len) };
        let buf = CBuf::new(out.cast(), sys::cwist_free);
        match (rc, buf) {
            // SAFETY: the buffer holds `len` bytes.
            (0, Some(buf)) => Ok(unsafe { bytes(buf.as_ptr().cast(), len) }.to_vec()),
            _ => Err(Error::Call("cwist_http_response_serialize")),
        }
    }

    /// The status line and header block alone, as CWIST would send them, or
    /// `None` when they exceed the 8 KiB header limit.
    pub fn serialize_head(&mut self) -> Option<Vec<u8>> {
        let res = self.live().ok()?;
        let mut buf = vec![0u8; sys::CWIST_HTTP_MAX_HEADER_SIZE as usize];
        // SAFETY: the response is live; buf is writable for its length.
        let n =
            unsafe { sys::cwist_http_serialize_headers(res, buf.as_mut_ptr().cast(), buf.len()) };
        if n == 0 || n > buf.len() {
            return None;
        }
        buf.truncate(n);
        Some(buf)
    }

    /// The whole response as one string, for logging and debugging
    /// (`cwist_http_stringify_response`).
    pub fn stringify(&mut self) -> Option<Vec<u8>> {
        let res = self.live().ok()?;
        // SAFETY: the response is live; the result is a new sstring we own.
        unsafe { take_sstring(sys::cwist_http_stringify_response(res)) }
    }
}

/// An owned HTTP response allocated by CWIST.
///
/// This is useful when completing a deferred response with a fully constructed
/// response object via [`AsyncResponse::respond_with`](crate::AsyncResponse::respond_with).
/// The response is destroyed automatically when this value is dropped, unless
/// ownership is explicitly transferred to CWIST. It dereferences to
/// [`Response`], which carries the setters and getters.
pub struct OwnedResponse {
    res: Response<'static>,
}

impl OwnedResponse {
    /// Creates a new empty response, or returns an error if allocation fails.
    pub fn new() -> Result<OwnedResponse, Error> {
        // SAFETY: cwist_http_response_create allocates a response with body and
        // headers initialized; NULL means allocation failed.
        let raw = unsafe { sys::cwist_http_response_create() };
        NonNull::new(raw)
            // SAFETY: this value owns the response until drop.
            .map(|raw| OwnedResponse {
                res: unsafe { Response::from_raw(raw) },
            })
            .ok_or(Error::Body)
    }

    pub(crate) fn raw(&self) -> NonNull<sys::cwist_http_response> {
        self.res.raw
    }

    /// Takes ownership of a response CWIST allocated for the caller.
    ///
    /// # Safety
    /// `raw` is NULL or a live heap response nothing else owns.
    pub(crate) unsafe fn adopt(raw: *mut sys::cwist_http_response) -> Option<OwnedResponse> {
        // SAFETY: guaranteed by the caller.
        NonNull::new(raw).map(|raw| OwnedResponse {
            res: unsafe { Response::from_raw(raw) },
        })
    }

    /// Sets the status code, e.g. `201`.
    pub fn set_status(&mut self, code: u16) {
        self.res.set_status(code);
    }

    /// Replaces the response body.
    pub fn set_body(&mut self, body: impl AsRef<[u8]>) -> Result<(), Error> {
        self.res.set_body(body)
    }

    /// Adds a response header. CWIST copies both strings and rejects names or
    /// values containing CR or LF.
    pub fn add_header(&mut self, name: &str, value: &str) -> Result<(), Error> {
        self.res.add_header(name, value)
    }
}

impl Deref for OwnedResponse {
    type Target = Response<'static>;
    fn deref(&self) -> &Response<'static> {
        &self.res
    }
}

impl DerefMut for OwnedResponse {
    fn deref_mut(&mut self) -> &mut Response<'static> {
        &mut self.res
    }
}

impl Drop for OwnedResponse {
    fn drop(&mut self) {
        // SAFETY: self.raw is a live response allocated by CWIST.
        unsafe { sys::cwist_http_response_destroy(self.res.raw.as_ptr()) };
    }
}

/// A response allocated inside an [`Arena`](crate::Arena)
/// (`cwist_http_response_create_in_arena`). It borrows the arena, so it
/// cannot outlive it; dropping it releases its body and headers and leaves
/// the arena to its owner. Dereferences to [`Response`].
pub struct ArenaResponse<'arena> {
    res: Response<'arena>,
}

impl<'arena> ArenaResponse<'arena> {
    /// Creates an empty response in `arena`.
    pub fn new(arena: &'arena crate::Arena) -> Result<ArenaResponse<'arena>, Error> {
        // SAFETY: the arena is live and outlives the response ('arena).
        let raw = unsafe { sys::cwist_http_response_create_in_arena(arena.as_ptr().cast()) };
        NonNull::new(raw)
            // SAFETY: this value owns the response until drop.
            .map(|raw| ArenaResponse {
                res: unsafe { Response::from_raw(raw) },
            })
            .ok_or(Error::Body)
    }
}

impl<'arena> Deref for ArenaResponse<'arena> {
    type Target = Response<'arena>;
    fn deref(&self) -> &Response<'arena> {
        &self.res
    }
}

impl<'arena> DerefMut for ArenaResponse<'arena> {
    fn deref_mut(&mut self) -> &mut Response<'arena> {
        &mut self.res
    }
}

impl Drop for ArenaResponse<'_> {
    fn drop(&mut self) {
        // SAFETY: the response is live; destroy leaves the borrowed arena alone.
        unsafe { sys::cwist_http_response_destroy(self.res.raw.as_ptr()) };
    }
}

/// A standalone header list (`cwist_http_header_node` chain), freed on drop.
/// Lookups are case-insensitive. Neither `Send` nor `Sync`.
pub struct Headers {
    head: *mut sys::cwist_http_header_node,
}

impl Headers {
    /// An empty list.
    pub fn new() -> Headers {
        Headers {
            head: ptr::null_mut(),
        }
    }

    pub(crate) fn as_ptr(&self) -> *mut sys::cwist_http_header_node {
        self.head
    }

    /// Prepends a header. Names or values with CR or LF are rejected.
    pub fn add(&mut self, name: &str, value: &str) -> Result<(), Error> {
        let name = cstr(name, "header name")?;
        let value = cstr(value, "header value")?;
        // SAFETY: head is this list's own head; CWIST copies both strings.
        let err =
            unsafe { sys::cwist_http_header_add(&mut self.head, name.as_ptr(), value.as_ptr()) };
        if consume(err) {
            Ok(())
        } else {
            Err(Error::Header)
        }
    }

    /// The first value stored for `name`.
    pub fn get(&self, name: &str) -> Option<&str> {
        let name = CString::new(name).ok()?;
        // SAFETY: the list is live; the value is owned by it and changes
        // only through `&mut self`.
        unsafe { c_str(sys::cwist_http_header_get(self.head, name.as_ptr())) }
    }

    /// Removes every header named `name`; returns how many were removed.
    pub fn remove(&mut self, name: &str) -> Result<usize, Error> {
        let name = cstr(name, "header name")?;
        // SAFETY: head is this list's own head.
        Ok(unsafe { sys::cwist_http_header_remove(&mut self.head, name.as_ptr()) })
    }
}

impl Default for Headers {
    fn default() -> Self {
        Headers::new()
    }
}

impl Drop for Headers {
    fn drop(&mut self) {
        // SAFETY: the list is owned by this value and released once.
        unsafe { sys::cwist_http_header_free_all(self.head) };
    }
}
