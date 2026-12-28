//! Protocol-level server features: HTTP/2 server push and a standalone
//! HTTP/3 (QUIC) server loop with datagrams.
//!
//! An [`App`](crate::App) serves HTTP/2 and HTTP/3 by itself
//! ([`App::use_https2`](crate::App::use_https2),
//! [`App::use_https3`](crate::App::use_https3)); [`Http3Server`] is for
//! code that owns the UDP socket and wants the QUIC settings and datagrams.

use crate::http::{Request, Response};
use crate::support::{catch_leak, check, cstr, opt_cstr, opt_ptr, rc, timeout_ms};
use crate::Error;
use cwist_sys as sys;
use std::any::Any;
use std::ffi::c_void;
use std::ops::Deref;
use std::os::fd::{AsFd, AsRawFd};
use std::os::raw::c_int;
use std::ptr::{self, NonNull};
use std::sync::atomic::{AtomicI32, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

impl Request<'_> {
    /// Pushes a resource to the client with HTTP/2 server push
    /// (`PUSH_PROMISE` for `GET path`, then the response `data`).
    ///
    /// Works only in the route handler of a request that arrived over
    /// HTTP/2 from a client that allows push; anywhere else it fails. The
    /// request needs a `Host` header, which becomes the promised
    /// `:authority`.
    pub fn http2_push(
        &self,
        path: &str,
        content_type: Option<&str>,
        data: &[u8],
    ) -> Result<(), Error> {
        let path = cstr(path, "path")?;
        let content_type = opt_cstr(content_type, "content type")?;
        // SAFETY: the request is live for the handler call; CWIST finds the
        // HTTP/2 connection through a field only its HTTP/2 layer sets and
        // refuses other requests. Path, type and data are read before the
        // call returns.
        rc(
            unsafe {
                sys::cwist_http2_push_resource(
                    self.raw().as_ptr(),
                    path.as_ptr(),
                    opt_ptr(&content_type),
                    if data.is_empty() {
                        ptr::null()
                    } else {
                        data.as_ptr()
                    },
                    data.len(),
                )
            },
            "cwist_http2_push_resource",
        )
    }
}

impl Request<'_> {
    /// Promises `GET path` to the client with HTTP/3 server push.
    ///
    /// Works only inside the handler of a request that arrived over
    /// HTTP/3, on the thread running that handler, with push enabled
    /// ([`AppHttp3::set_push_enabled`], [`Http3Server::set_push_enabled`])
    /// and accepted by the client. Anywhere else it fails: for a request
    /// that came over HTTP/1.1 or HTTP/2, and in the completion of a
    /// deferred response.
    pub fn http3_push(&self, path: &str, content_type: Option<&str>) -> Result<(), Error> {
        let path = cstr(path, "path")?;
        let content_type = opt_cstr(content_type, "content type")?;
        // SAFETY: the request is live; CWIST refuses any request that is
        // not the HTTP/3 request being handled on this thread. The strings
        // are read during the call.
        rc(
            unsafe {
                sys::cwist_http3_push_resource(
                    self.raw().as_ptr(),
                    path.as_ptr(),
                    opt_ptr(&content_type),
                )
            },
            "cwist_http3_push_resource",
        )
    }

    /// The QUIC connection this request arrived on, for sending the
    /// client a datagram with [`QuicConn::send_datagram`] now or later.
    /// `None` unless this is an HTTP/3 request and the call is made
    /// inside its handler, on the thread running it.
    pub fn quic_conn(&self) -> Option<QuicConn> {
        // SAFETY: the request is live; the result is an identifier that
        // is never dereferenced here.
        let conn = unsafe { sys::cwist_http3_request_conn(self.raw().as_ptr()) };
        (!conn.is_null()).then_some(QuicConn(conn as usize))
    }
}

type AppDatagramFn = Box<dyn Fn(&[u8]) + Send + Sync>;
type AppDatagramConnFn = Box<dyn Fn(QuicConn, &[u8]) + Send + Sync>;

/// The HTTP/3 settings of an [`App`](crate::App) that
/// [`App::use_http3`](crate::App::use_http3) or
/// [`App::use_https3`](crate::App::use_https3) enabled; from
/// [`App::http3`](crate::App::http3).
///
/// It borrows the app mutably, so nothing here can be called while the
/// app is listening: the server loop reads these settings without
/// synchronization, some only when it starts. A later `use_http3`,
/// `use_https3` or `use_https` call creates a new HTTP/3 context with
/// default settings, so configure after the last of them.
///
/// [`App::listen_forking`](crate::App::listen_forking) serves in worker
/// processes, each with a copy of these settings; a multiport listener
/// copies them when it starts.
pub struct AppHttp3<'a> {
    app: &'a mut crate::App,
    raw: NonNull<sys::cwist_http3_context>,
}

impl crate::App {
    /// The HTTP/3 settings of this app. `None` when HTTP/3 is not enabled
    /// on it (or CWIST was built without HTTP/3).
    pub fn http3(&mut self) -> Option<AppHttp3<'_>> {
        // SAFETY: the app is live; the context is borrowed from it and
        // stays valid while the app is mutably borrowed by the view,
        // which rules out the calls that recreate it.
        let raw = NonNull::new(unsafe { sys::cwist_app_http3_context(self.raw.as_ptr()) })?;
        Some(AppHttp3 { app: self, raw })
    }
}

impl AppHttp3<'_> {
    fn raw(&self) -> *mut sys::cwist_http3_context {
        self.raw.as_ptr()
    }

    /// Accepts 0-RTT early data (default: off). Early data can be
    /// replayed by an attacker; see [`AppHttp3::set_early_data_guard`].
    pub fn set_early_data(&mut self, enabled: bool) {
        // SAFETY: the context is live and no server loop runs on it (the
        // app is exclusively borrowed).
        unsafe { sys::cwist_http3_set_early_data(self.raw(), enabled) };
    }

    /// With the guard on (the default once early data is enabled), a
    /// request that arrived as early data is served only when its method
    /// is idempotent.
    pub fn set_early_data_guard(&mut self, enabled: bool) {
        // SAFETY: as in set_early_data.
        unsafe { sys::cwist_http3_set_early_data_guard(self.raw(), enabled.into()) };
    }

    /// Enables HTTP/3 server push (default: off); see
    /// [`Request::http3_push`].
    pub fn set_push_enabled(&mut self, enabled: bool) {
        // SAFETY: as in set_early_data.
        unsafe { sys::cwist_http3_set_push_enabled(self.raw(), enabled.into()) };
    }

    /// Enables the QUIC datagram extension (default: off).
    pub fn set_datagram_enabled(&mut self, enabled: bool) {
        // SAFETY: as in set_early_data.
        unsafe { sys::cwist_http3_set_datagram_enabled(self.raw(), enabled.into()) };
    }

    /// Closes connections idle for longer than this; see
    /// [`Http3Server::set_idle_timeout`].
    pub fn set_idle_timeout(&mut self, timeout: Duration) {
        let ms = timeout_ms(timeout, c_int::MAX);
        // SAFETY: as in set_early_data.
        unsafe { sys::cwist_http3_set_idle_timeout(self.raw(), ms) };
    }

    /// Drops connections whose handshake takes longer than this, rounded up
    /// to a whole millisecond (zero: lsquic default, 10 s).
    pub fn set_handshake_timeout(&mut self, timeout: Duration) {
        let ms = timeout_ms(timeout, c_int::MAX);
        // SAFETY: as in set_early_data.
        unsafe { sys::cwist_http3_set_handshake_timeout(self.raw(), ms) };
    }

    /// Sends keep-alive PING frames at this interval, rounded up to a whole
    /// millisecond (zero: none).
    pub fn set_ping_period(&mut self, period: Duration) {
        let ms = timeout_ms(period, c_int::MAX);
        // SAFETY: as in set_early_data.
        unsafe { sys::cwist_http3_set_ping_period(self.raw(), ms) };
    }

    /// Ends connections that make no progress for this long, rounded up to a
    /// whole millisecond (zero: lsquic default, 60 s).
    pub fn set_noprogress_timeout(&mut self, timeout: Duration) {
        let ms = timeout_ms(timeout, c_int::MAX);
        // SAFETY: as in set_early_data.
        unsafe { sys::cwist_http3_set_noprogress_timeout(self.raw(), ms) };
    }

    fn keep<T: Any + Send + Sync>(&mut self, hook: Box<T>) -> *mut c_void {
        let ptr: *const T = &*hook;
        self.app.keep.push(hook);
        ptr.cast_mut().cast()
    }

    /// Calls `f` with the payload of every received datagram, on the
    /// HTTP/3 loop thread (in the worker process that received it). A
    /// later registration replaces this one. A panic in `f` is contained.
    ///
    /// The app keeps the closure until it is dropped, also when the
    /// callback has been replaced.
    pub fn on_datagram<F>(&mut self, f: F)
    where
        F: Fn(&[u8]) + Send + Sync + 'static,
    {
        unsafe extern "C" fn tramp(data: *const c_void, len: usize, user_ctx: *mut c_void) {
            // SAFETY: user_ctx is the boxed closure the app keeps until
            // after cwist_app_destroy; data holds len bytes for the call.
            let (f, data) = unsafe {
                (
                    &*user_ctx.cast::<AppDatagramFn>(),
                    crate::support::bytes(data.cast(), len),
                )
            };
            catch_leak(|| f(data));
        }
        let user_ctx = self.keep::<AppDatagramFn>(Box::new(Box::new(f)));
        // SAFETY: the context is live and not served; user_ctx stays
        // valid until after the app, and so every context of it, is
        // destroyed.
        unsafe { sys::cwist_http3_set_datagram_callback(self.raw(), Some(tramp), user_ctx) };
    }

    /// As [`AppHttp3::on_datagram`], also naming the connection, so the
    /// callback (or any thread, later) can answer with
    /// [`QuicConn::send_datagram`]. While this callback is set, raw and
    /// datagram-channel payloads go only here.
    pub fn on_datagram_conn<F>(&mut self, f: F)
    where
        F: Fn(QuicConn, &[u8]) + Send + Sync + 'static,
    {
        unsafe extern "C" fn tramp(
            conn: *mut c_void,
            data: *const c_void,
            len: usize,
            user_ctx: *mut c_void,
        ) {
            // SAFETY: as in on_datagram.
            let (f, data) = unsafe {
                (
                    &*user_ctx.cast::<AppDatagramConnFn>(),
                    crate::support::bytes(data.cast(), len),
                )
            };
            catch_leak(|| f(QuicConn(conn as usize), data));
        }
        let user_ctx = self.keep::<AppDatagramConnFn>(Box::new(Box::new(f)));
        // SAFETY: as in on_datagram.
        unsafe { sys::cwist_http3_set_datagram_conn_callback(self.raw(), Some(tramp), user_ctx) };
    }

    /// The last `CONNECTION_CLOSE` frame a peer sent, for diagnostics
    /// after a listen call has returned. `None` when no peer closed a
    /// connection with a frame, and always in the parent of
    /// [`App::listen_forking`](crate::App::listen_forking): the frame is
    /// recorded in the process that served the connection.
    pub fn last_close_error(&self) -> Option<QuicCloseError> {
        // SAFETY: the context is live and no loop runs on it.
        unsafe { last_close_error(self.raw()) }
    }
}

type DatagramFn = Box<dyn FnMut(&[u8]) + Send>;
type DatagramConnFn = Box<dyn FnMut(QuicConn, &[u8]) + Send>;

/// Owns the C context; shared by the server and its stop handles.
struct Ctx {
    raw: NonNull<sys::cwist_http3_context>,
    /// Datagram closures the C context points at. Entries are only added,
    /// and dropped after the context is destroyed.
    hooks: Mutex<Vec<Box<dyn Any + Send>>>,
}

// SAFETY: the context is configured and served through `&mut Http3Server`
// only; other threads reach it through `Http3Stop`, which does one atomic
// store, and the hook list is behind a mutex.
unsafe impl Send for Ctx {}
// SAFETY: as above.
unsafe impl Sync for Ctx {}

impl Drop for Ctx {
    fn drop(&mut self) {
        // SAFETY: the context is live and owned by this value; no server
        // loop runs on it, because a loop borrows the server that holds an
        // `Arc` to this value. The hooks are dropped after this call.
        unsafe { sys::cwist_http3_destroy_context(self.raw.as_ptr()) };
    }
}

/// The last `CONNECTION_CLOSE` frame a peer sent to an [`Http3Server`] or
/// to the HTTP/3 listener of an app.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct QuicCloseError {
    /// `true` for an HTTP/3 application error, `false` for a QUIC
    /// transport error (or when the kind is unknown).
    pub application: bool,
    /// The error code.
    pub code: u64,
    /// The peer's reason phrase.
    pub reason: String,
}

/// A QUIC connection named by a datagram callback or by
/// [`Request::quic_conn`], used to send it a datagram with
/// [`QuicConn::send_datagram`].
///
/// It is an identifier, not an owner: it may be kept and used from any
/// thread. Once the connection has closed, sending fails; if QUIC has
/// reused the identifier for a newer connection of the same process, the
/// datagram goes to that one.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct QuicConn(usize);

impl QuicConn {
    /// Queues one unreliable datagram for the connection (non-blocking).
    /// Fails for an empty payload, a closed connection, or when datagrams
    /// were not negotiated.
    pub fn send_datagram(&self, data: &[u8]) -> Result<(), Error> {
        // SAFETY: CWIST looks the pointer value up in its connection
        // registry under a lock and never dereferences an unknown one; the
        // payload is copied during the call.
        rc(
            unsafe {
                sys::cwist_http3_send_datagram(
                    self.0 as *mut c_void,
                    data.as_ptr().cast(),
                    data.len(),
                )
            },
            "cwist_http3_send_datagram",
        )
    }
}

/// A request given to an [`Http3Server::serve`] handler. It dereferences
/// to [`Request`].
pub struct Http3Request<'a> {
    req: Request<'a>,
}

impl<'a> Deref for Http3Request<'a> {
    type Target = Request<'a>;
    fn deref(&self) -> &Request<'a> {
        &self.req
    }
}

impl Http3Request<'_> {
    /// Promises `GET path` to the client with HTTP/3 server push; the
    /// same call as [`Request::http3_push`].
    pub fn push(&self, path: &str, content_type: Option<&str>) -> Result<(), Error> {
        self.req.http3_push(path, content_type)
    }
}

/// Stops the [`Http3Server::serve`] loop of the server it came from, from
/// any thread. `Send + Sync + Clone`.
#[derive(Clone)]
pub struct Http3Stop {
    ctx: Arc<Ctx>,
}

impl Http3Stop {
    /// Asks a running `serve` to return. `serve` raises the flag again
    /// when it starts, so a stop requested before the loop runs is lost:
    /// stop after the server has answered, or retry.
    pub fn stop(&self) {
        // SAFETY: the context is live while this handle holds its `Arc`.
        // `running` is the flag the C header documents as cleared from
        // another thread with an atomic store; `AtomicI32` has the layout
        // of the C `int` field bindgen generated.
        unsafe {
            let field = ptr::addr_of_mut!((*self.ctx.raw.as_ptr()).running);
            (*field.cast::<AtomicI32>()).store(0, Ordering::Release);
        }
    }
}

/// A standalone HTTP/3 server: TLS and QUIC settings plus a blocking
/// serve loop on a UDP socket the caller owns.
///
/// `Send`: it may be built on one thread and served on another. Handlers
/// and datagram callbacks run on the thread that calls
/// [`Http3Server::serve`].
pub struct Http3Server {
    ctx: Arc<Ctx>,
}

impl Http3Server {
    fn adopt(
        raw: *mut sys::cwist_http3_context,
        err: sys::cwist_error_t,
        op: &'static str,
    ) -> Result<Http3Server, Error> {
        let ctx = NonNull::new(raw).map(|raw| Http3Server {
            ctx: Arc::new(Ctx {
                raw,
                hooks: Mutex::new(Vec::new()),
            }),
        });
        check(err, op)?;
        ctx.ok_or(Error::Call(op))
    }

    /// A server with the PEM certificate chain and private key at these
    /// paths.
    pub fn new(cert_path: &str, key_path: &str) -> Result<Http3Server, Error> {
        let cert = cstr(cert_path, "certificate path")?;
        let key = cstr(key_path, "private key path")?;
        let mut raw = ptr::null_mut();
        // SAFETY: the paths are valid C strings for the call; `raw`
        // receives a new context this value then owns.
        let err = unsafe { sys::cwist_http3_init_context(&mut raw, cert.as_ptr(), key.as_ptr()) };
        Self::adopt(raw, err, "cwist_http3_init_context")
    }

    /// A server with a self-signed certificate generated now (development).
    pub fn ephemeral() -> Result<Http3Server, Error> {
        let mut raw = ptr::null_mut();
        // SAFETY: `raw` receives a new context this value then owns.
        let err = unsafe { sys::cwist_http3_init_context_ephemeral(&mut raw) };
        Self::adopt(raw, err, "cwist_http3_init_context_ephemeral")
    }

    fn raw(&self) -> *mut sys::cwist_http3_context {
        self.ctx.raw.as_ptr()
    }

    /// Replaces the certificate chain and key; new connections use the
    /// new pair, and on failure the old one keeps serving.
    pub fn reload(&mut self, cert_path: &str, key_path: &str) -> Result<(), Error> {
        let cert = cstr(cert_path, "certificate path")?;
        let key = cstr(key_path, "private key path")?;
        // SAFETY: the context is live; the swap is done under its lock.
        check(
            unsafe { sys::cwist_http3_reload_context(self.raw(), cert.as_ptr(), key.as_ptr()) },
            "cwist_http3_reload_context",
        )
    }

    /// Accepts 0-RTT early data (default: off). Early data can be
    /// replayed by an attacker; see
    /// [`Http3Server::set_early_data_guard`].
    pub fn set_early_data(&mut self, enabled: bool) {
        // SAFETY: the context is live and exclusively borrowed.
        unsafe { sys::cwist_http3_set_early_data(self.raw(), enabled) };
    }

    /// With the guard on (the default once early data is enabled), a
    /// request that arrived as early data is served only when its method
    /// is idempotent.
    pub fn set_early_data_guard(&mut self, enabled: bool) {
        // SAFETY: as above.
        unsafe { sys::cwist_http3_set_early_data_guard(self.raw(), enabled.into()) };
    }

    /// Enables HTTP/3 server push (default: off); see
    /// [`Http3Request::push`].
    pub fn set_push_enabled(&mut self, enabled: bool) {
        // SAFETY: as above.
        unsafe { sys::cwist_http3_set_push_enabled(self.raw(), enabled.into()) };
    }

    /// Enables the QUIC datagram extension (default: off).
    pub fn set_datagram_enabled(&mut self, enabled: bool) {
        // SAFETY: as above.
        unsafe { sys::cwist_http3_set_datagram_enabled(self.raw(), enabled.into()) };
    }

    /// Closes connections idle for longer than this. Zero selects the
    /// lsquic default (30 s); the value is rounded up to whole seconds and
    /// capped at 600 s.
    pub fn set_idle_timeout(&mut self, timeout: Duration) {
        let ms = timeout_ms(timeout, c_int::MAX);
        // SAFETY: as above.
        unsafe { sys::cwist_http3_set_idle_timeout(self.raw(), ms) };
    }

    /// Drops connections whose handshake takes longer than this, rounded up
    /// to a whole millisecond (zero: lsquic default, 10 s).
    pub fn set_handshake_timeout(&mut self, timeout: Duration) {
        let ms = timeout_ms(timeout, c_int::MAX);
        // SAFETY: as above.
        unsafe { sys::cwist_http3_set_handshake_timeout(self.raw(), ms) };
    }

    /// Sends keep-alive PING frames at this interval, rounded up to a whole
    /// millisecond (zero: none).
    pub fn set_ping_period(&mut self, period: Duration) {
        let ms = timeout_ms(period, c_int::MAX);
        // SAFETY: as above.
        unsafe { sys::cwist_http3_set_ping_period(self.raw(), ms) };
    }

    /// Ends connections that make no progress for this long, rounded up to a
    /// whole millisecond (zero: lsquic default, 60 s).
    pub fn set_noprogress_timeout(&mut self, timeout: Duration) {
        let ms = timeout_ms(timeout, c_int::MAX);
        // SAFETY: as above.
        unsafe { sys::cwist_http3_set_noprogress_timeout(self.raw(), ms) };
    }

    fn keep<T: Any + Send>(&self, hook: Box<T>) -> *mut c_void {
        let mut hook = hook;
        let ptr: *mut T = &mut *hook;
        self.ctx
            .hooks
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .push(hook);
        ptr.cast()
    }

    /// Calls `f` with the payload of every received datagram. A later
    /// registration replaces this one. A panic in `f` is contained.
    pub fn on_datagram<F>(&mut self, f: F)
    where
        F: FnMut(&[u8]) + Send + 'static,
    {
        unsafe extern "C" fn tramp(data: *const c_void, len: usize, user_ctx: *mut c_void) {
            // SAFETY: user_ctx is the boxed closure the context keeps
            // until it is destroyed; callbacks run one at a time on the
            // serve thread. data holds len bytes for the call.
            let (f, data) = unsafe {
                (
                    &mut *user_ctx.cast::<DatagramFn>(),
                    crate::support::bytes(data.cast(), len),
                )
            };
            catch_leak(|| f(data));
        }
        let user_ctx = self.keep::<DatagramFn>(Box::new(Box::new(f)));
        // SAFETY: the context is live; user_ctx stays valid until the
        // context is destroyed.
        unsafe { sys::cwist_http3_set_datagram_callback(self.raw(), Some(tramp), user_ctx) };
    }

    /// As [`Http3Server::on_datagram`], also naming the connection, so the
    /// callback (or any thread, later) can answer with
    /// [`QuicConn::send_datagram`]. When both callbacks are registered,
    /// this one receives the datagrams.
    pub fn on_datagram_conn<F>(&mut self, f: F)
    where
        F: FnMut(QuicConn, &[u8]) + Send + 'static,
    {
        unsafe extern "C" fn tramp(
            conn: *mut c_void,
            data: *const c_void,
            len: usize,
            user_ctx: *mut c_void,
        ) {
            // SAFETY: as in on_datagram.
            let (f, data) = unsafe {
                (
                    &mut *user_ctx.cast::<DatagramConnFn>(),
                    crate::support::bytes(data.cast(), len),
                )
            };
            catch_leak(|| f(QuicConn(conn as usize), data));
        }
        let user_ctx = self.keep::<DatagramConnFn>(Box::new(Box::new(f)));
        // SAFETY: as in on_datagram.
        unsafe { sys::cwist_http3_set_datagram_conn_callback(self.raw(), Some(tramp), user_ctx) };
    }

    /// A handle that stops [`Http3Server::serve`] from another thread.
    pub fn stop_handle(&self) -> Http3Stop {
        Http3Stop {
            ctx: Arc::clone(&self.ctx),
        }
    }

    /// Serves HTTP/3 on the bound UDP socket until an [`Http3Stop`] or a
    /// process shutdown ([`shutdown`](crate::shutdown)) ends the loop. The
    /// socket stays open and owned by the caller.
    ///
    /// `handler` runs on this thread for every request, one at a time. A
    /// panic in it is contained and answered with 500.
    pub fn serve<S, F>(&mut self, socket: &S, mut handler: F) -> Result<(), Error>
    where
        S: AsFd,
        F: FnMut(&Http3Request<'_>, &mut Response<'_>),
    {
        unsafe extern "C" fn tramp<F>(
            user_ctx: *mut c_void,
            req: *mut sys::cwist_http_request,
            res: *mut sys::cwist_http_response,
        ) where
            F: FnMut(&Http3Request<'_>, &mut Response<'_>),
        {
            let (Some(req), Some(res)) = (NonNull::new(req), NonNull::new(res)) else {
                return;
            };
            // SAFETY: user_ctx is the `&mut F` of the running serve call,
            // used only by this loop thread and never re-entered; CWIST
            // keeps req and res live and unshared for the call.
            let (f, req, mut res) = unsafe {
                (
                    &mut *user_ctx.cast::<F>(),
                    Http3Request {
                        req: Request::from_raw(req),
                    },
                    Response::from_raw(res),
                )
            };
            if !catch_leak(|| f(&req, &mut res)) {
                res.set_status(500);
            }
        }
        // SAFETY: context and socket are live for the call and the context
        // is exclusively borrowed. Handlers run on this thread inside the
        // call, so `handler` outlives every use of the context pointer.
        check(
            unsafe {
                sys::cwist_http3_server_loop(
                    socket.as_fd().as_raw_fd(),
                    self.raw(),
                    Some(tramp::<F>),
                    (&mut handler as *mut F).cast(),
                )
            },
            "cwist_http3_server_loop",
        )
    }

    /// The last `CONNECTION_CLOSE` frame any peer sent, for diagnostics
    /// after [`Http3Server::serve`] has returned. `None` when no peer
    /// closed a connection with a frame.
    pub fn last_close_error(&self) -> Option<QuicCloseError> {
        // SAFETY: the context is live and no loop runs (serve borrows the
        // server mutably).
        unsafe { last_close_error(self.raw()) }
    }
}

/// Reads the recorded close frame of a context.
///
/// # Safety
/// `ctx` is a live context no server loop is running on.
unsafe fn last_close_error(ctx: *const sys::cwist_http3_context) -> Option<QuicCloseError> {
    let mut application = false;
    let mut code = 0u64;
    let mut reason = [0u8; 256];
    // SAFETY: guaranteed by the caller; the outputs are writable for
    // their sizes.
    let rc = unsafe {
        sys::cwist_http3_last_close_error(
            ctx,
            &mut application,
            &mut code,
            reason.as_mut_ptr().cast(),
            reason.len(),
        )
    };
    if rc != 0 {
        return None;
    }
    let end = reason.iter().position(|&b| b == 0).unwrap_or(reason.len());
    Some(QuicCloseError {
        application,
        code,
        reason: String::from_utf8_lossy(&reason[..end]).into_owned(),
    })
}
