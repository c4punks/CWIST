//! Socket-level HTTP/1.x helpers, for code that runs its own accept loop
//! instead of [`App::listen`](crate::App::listen): listening sockets,
//! reading one request from a connection, and sending a response on it.
//!
//! Descriptors are passed as [`AsFd`] borrows; nothing here closes a
//! descriptor it did not create.

use crate::http::{ParsedRequest, Response};
use crate::support::{check, cstr, opt_cstr, opt_ptr, take_sstring};
use crate::Error;
use cwist_sys as sys;
use std::os::fd::{AsFd, AsRawFd, FromRawFd, OwnedFd};
use std::os::raw::c_int;

/// Why [`RequestReader::receive`] returned no request.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[non_exhaustive]
pub enum ReceiveError {
    /// The peer closed the connection or sent nothing: close quietly.
    Eof,
    /// Bad request line, `Host` rules or framing: answer 400.
    Malformed,
    /// The header block exceeds the read buffer: answer 431.
    HeaderOverflow,
    /// `Content-Length` exceeds the body limit: answer 413.
    BodyTooLarge,
    /// Unsupported transfer coding: answer 501.
    TransferEncodingUnsupported,
    /// Unsupported `Expect` value: answer 417.
    ExpectFailed,
    /// HTTP major version other than 1: answer 505.
    VersionUnsupported,
    /// A method longer than any CWIST implements: answer 501.
    MethodNotImplemented,
    /// The request line exceeds the read buffer: answer 414.
    UriTooLong,
}

impl ReceiveError {
    fn from_sys(e: sys::cwist_http_parse_error_t) -> ReceiveError {
        match e {
            sys::CWIST_HTTP_PARSE_MALFORMED => ReceiveError::Malformed,
            sys::CWIST_HTTP_PARSE_HEADER_OVERFLOW => ReceiveError::HeaderOverflow,
            sys::CWIST_HTTP_PARSE_BODY_TOO_LARGE => ReceiveError::BodyTooLarge,
            sys::CWIST_HTTP_PARSE_TE_UNSUPPORTED => ReceiveError::TransferEncodingUnsupported,
            sys::CWIST_HTTP_PARSE_EXPECT_FAILED => ReceiveError::ExpectFailed,
            sys::CWIST_HTTP_PARSE_VERSION_UNSUPPORTED => ReceiveError::VersionUnsupported,
            sys::CWIST_HTTP_PARSE_METHOD_NOT_IMPLEMENTED => ReceiveError::MethodNotImplemented,
            sys::CWIST_HTTP_PARSE_URI_TOO_LONG => ReceiveError::UriTooLong,
            _ => ReceiveError::Eof,
        }
    }

    /// The status code to answer with before closing, if any.
    pub fn status(self) -> Option<u16> {
        Some(match self {
            ReceiveError::Eof => return None,
            ReceiveError::Malformed => 400,
            ReceiveError::HeaderOverflow => 431,
            ReceiveError::BodyTooLarge => 413,
            ReceiveError::TransferEncodingUnsupported | ReceiveError::MethodNotImplemented => 501,
            ReceiveError::ExpectFailed => 417,
            ReceiveError::VersionUnsupported => 505,
            ReceiveError::UriTooLong => 414,
        })
    }
}

fn listening(fd: c_int, op: &'static str) -> Result<OwnedFd, Error> {
    if fd < 0 {
        return Err(Error::Call(op));
    }
    // SAFETY: CWIST returned a new listening socket that nothing else owns.
    Ok(unsafe { OwnedFd::from_raw_fd(fd) })
}

/// Creates an IPv4 TCP socket bound to `address:port` and listening with
/// the given backlog. Port 0 picks a free port.
pub fn listen_ipv4(address: &str, port: u16, backlog: u16) -> Result<OwnedFd, Error> {
    let address = cstr(address, "address")?;
    // SAFETY: an all-zero sockaddr_in is valid; CWIST fills it.
    let mut addr: sys::sockaddr_in = unsafe { std::mem::zeroed() };
    // SAFETY: addr is writable and address is a valid C string for the call.
    let fd = unsafe { sys::cwist_make_socket_ipv4(&mut addr, address.as_ptr(), port, backlog) };
    listening(fd, "cwist_make_socket_ipv4")
}

/// Creates a dual-stack IPv6 TCP socket bound to `address:port` (`"::"`,
/// or `"0.0.0.0"` for any address) and listening.
pub fn listen_dual(address: &str, port: u16, backlog: u16) -> Result<OwnedFd, Error> {
    let address = cstr(address, "address")?;
    // SAFETY: an all-zero sockaddr_in6 is valid; CWIST fills it.
    let mut addr: sys::sockaddr_in6 = unsafe { std::mem::zeroed() };
    // SAFETY: as in listen_ipv4.
    let fd = unsafe { sys::cwist_make_socket_dual(&mut addr, address.as_ptr(), port, backlog) };
    listening(fd, "cwist_make_socket_dual")
}

/// Reads HTTP/1.x requests from one blocking connection, keeping pipelined
/// bytes between calls. Use one reader per connection.
pub struct RequestReader {
    buf: Vec<u8>,
    len: usize,
}

impl RequestReader {
    /// A reader with CWIST's default 16 KiB buffer.
    pub fn new() -> RequestReader {
        RequestReader {
            buf: vec![0; sys::CWIST_HTTP_READ_BUFFER_SIZE as usize],
            len: 0,
        }
    }

    /// Blocks until one complete request has arrived on `conn` (bounded by
    /// CWIST's header and body timeouts) and returns it. The request owns
    /// its data; it does not borrow the reader.
    pub fn receive(&mut self, conn: &impl AsFd) -> Result<ParsedRequest, ReceiveError> {
        let mut err = sys::CWIST_HTTP_PARSE_EOF;
        // SAFETY: the descriptor is open for the call; buf is writable for
        // its length and `len` bytes of it are initialized leftovers.
        let raw = unsafe {
            sys::cwist_http_receive_request(
                conn.as_fd().as_raw_fd(),
                self.buf.as_mut_ptr().cast(),
                self.buf.len(),
                &mut self.len,
                &mut err,
            )
        };
        // SAFETY: a non-NULL result is a new request the caller owns.
        unsafe { ParsedRequest::adopt(raw) }.ok_or_else(|| ReceiveError::from_sys(err))
    }
}

impl Default for RequestReader {
    fn default() -> Self {
        RequestReader::new()
    }
}

/// Sends `res` (head and body) on `conn`.
pub fn send_response(conn: &impl AsFd, res: &mut Response<'_>) -> Result<(), Error> {
    let res = res.live()?;
    // SAFETY: the descriptor is open and the response live for the call.
    check(
        unsafe { sys::cwist_http_send_response(conn.as_fd().as_raw_fd(), res) },
        "cwist_http_send_response",
    )
}

/// Sends only the status line and headers of `res`, as a `HEAD` reply:
/// `Content-Length` still reflects the body, which is released unsent.
pub fn send_response_head(conn: &impl AsFd, res: &mut Response<'_>) -> Result<(), Error> {
    let res = res.live()?;
    // SAFETY: as in send_response.
    check(
        unsafe { sys::cwist_http_send_response_head(conn.as_fd().as_raw_fd(), res) },
        "cwist_http_send_response_head",
    )
}

/// Sends a minimal `Connection: close` error response; `message` defaults
/// to the status reason phrase.
pub fn send_error(conn: &impl AsFd, status: u16, message: Option<&str>) -> Result<(), Error> {
    let message = opt_cstr(message, "error message")?;
    // SAFETY: the descriptor is open; the message is valid for the call.
    unsafe {
        sys::cwist_http_send_error_response(
            conn.as_fd().as_raw_fd(),
            c_int::from(status),
            opt_ptr(&message),
        )
    };
    Ok(())
}

/// The peer address of a connected socket as text.
pub fn peer_ip(conn: &impl AsFd) -> Option<String> {
    // SAFETY: the descriptor is open; the result is a new sstring we own.
    let ip = unsafe { take_sstring(sys::cwist_get_client_ip_from_fd(conn.as_fd().as_raw_fd())) }?;
    String::from_utf8(ip).ok()
}

/// Protocols a [`TlsContext`] offers through ALPN besides HTTP/1.1.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct TlsOptions {
    /// Offer `h2`.
    pub http2: bool,
    /// Advertise HTTP/3 (`Alt-Svc`) on connections of this context.
    pub http3: bool,
}

/// The protocol a TLS connection negotiated.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[non_exhaustive]
pub enum TlsProtocol {
    /// Nothing was negotiated.
    None,
    /// HTTP/1.1.
    Http11,
    /// HTTP/2 (`h2`).
    Http2,
    /// HTTP/3.
    Http3,
}

/// A TLS server context (certificate, key and ALPN settings) for code that
/// runs its own accept loop, destroyed on drop.
///
/// `Send + Sync`: accepting and reloading take the context's own lock.
/// Connections borrow the context, so it outlives them.
pub struct TlsContext {
    raw: std::ptr::NonNull<sys::cwist_https_context>,
}

// SAFETY: CWIST guards the certificate swap with a lock and the context is
// otherwise read-only after creation.
unsafe impl Send for TlsContext {}
// SAFETY: as above.
unsafe impl Sync for TlsContext {}

impl TlsContext {
    /// Loads the PEM certificate chain and private key (HTTP/1.1 only).
    pub fn new(cert_path: &str, key_path: &str) -> Result<TlsContext, Error> {
        let cert = cstr(cert_path, "certificate path")?;
        let key = cstr(key_path, "private key path")?;
        let mut raw = std::ptr::null_mut();
        // SAFETY: the paths are valid C strings for the call; `raw`
        // receives a new context this value then owns.
        let err = unsafe { sys::cwist_https_init_context(&mut raw, cert.as_ptr(), key.as_ptr()) };
        Self::adopt(raw, err, "cwist_https_init_context")
    }

    /// As [`TlsContext::new`], with the ALPN protocols in `options`.
    pub fn with_options(
        cert_path: &str,
        key_path: &str,
        options: TlsOptions,
    ) -> Result<TlsContext, Error> {
        let cert = cstr(cert_path, "certificate path")?;
        let key = cstr(key_path, "private key path")?;
        let options = sys::cwist_https_options {
            enable_http2: options.http2,
            enable_http3: options.http3,
        };
        let mut raw = std::ptr::null_mut();
        // SAFETY: as in `new`; options are read for the call and no
        // application is attached.
        let err = unsafe {
            sys::cwist_https_init_context_with_options(
                &mut raw,
                cert.as_ptr(),
                key.as_ptr(),
                &options,
                std::ptr::null_mut(),
            )
        };
        Self::adopt(raw, err, "cwist_https_init_context_with_options")
    }

    fn adopt(
        raw: *mut sys::cwist_https_context,
        err: sys::cwist_error_t,
        op: &'static str,
    ) -> Result<TlsContext, Error> {
        let ctx = std::ptr::NonNull::new(raw).map(|raw| TlsContext { raw });
        check(err, op)?;
        ctx.ok_or(Error::Call(op))
    }

    /// Replaces the certificate chain and key. New handshakes use the new
    /// pair; on failure the old pair keeps serving.
    pub fn reload(&self, cert_path: &str, key_path: &str) -> Result<(), Error> {
        let cert = cstr(cert_path, "certificate path")?;
        let key = cstr(key_path, "private key path")?;
        // SAFETY: the context is live; the swap is done under its lock.
        check(
            unsafe {
                sys::cwist_https_reload_context(
                    self.raw.as_ptr(),
                    cert.as_ptr(),
                    key.as_ptr(),
                    std::ptr::null_mut(),
                )
            },
            "cwist_https_reload_context",
        )
    }

    /// Runs the TLS handshake on an accepted socket (blocking, bounded by
    /// CWIST's handshake timeout). The connection owns the socket and
    /// closes it on drop; when the handshake fails the socket is closed
    /// here.
    pub fn accept(&self, socket: OwnedFd) -> Result<TlsConnection<'_>, Error> {
        let mut conn = std::ptr::null_mut();
        // SAFETY: the context is live and the descriptor open; on success
        // `conn` is a new connection that owns the descriptor.
        let err =
            unsafe { sys::cwist_https_accept(self.raw.as_ptr(), socket.as_raw_fd(), &mut conn) };
        let ok = crate::http::consume(err);
        match std::ptr::NonNull::new(conn) {
            Some(raw) if ok => {
                // The connection closes the descriptor from now on.
                let _ = std::os::fd::IntoRawFd::into_raw_fd(socket);
                Ok(TlsConnection {
                    raw,
                    _ctx: std::marker::PhantomData,
                })
            }
            // On failure CWIST frees its TLS state and leaves the
            // descriptor open; dropping `socket` closes it.
            _ => Err(Error::Call("cwist_https_accept")),
        }
    }
}

impl Drop for TlsContext {
    fn drop(&mut self) {
        // SAFETY: the context is live, owned by this value, and no
        // connection borrows it any more.
        unsafe { sys::cwist_https_destroy_context(self.raw.as_ptr()) };
    }
}

/// One accepted TLS connection. Dropping it sends `close_notify` and
/// closes the socket. `Send`, not `Sync`.
///
/// A write that is in progress at the moment an [`App`](crate::App)
/// serving TLS or cleartext HTTP/2 stops in the same process is
/// cancelled and fails; writes started after that work as before.
pub struct TlsConnection<'ctx> {
    raw: std::ptr::NonNull<sys::cwist_https_connection>,
    _ctx: std::marker::PhantomData<&'ctx TlsContext>,
}

// SAFETY: the connection has no thread affinity; `&mut self` keeps its use
// exclusive.
unsafe impl Send for TlsConnection<'_> {}

impl TlsConnection<'_> {
    /// The protocol negotiated in the handshake.
    pub fn protocol(&self) -> TlsProtocol {
        // SAFETY: the connection is live.
        match unsafe { sys::cwist_https_connection_protocol(self.raw.as_ptr()) } {
            sys::CWIST_HTTPS_PROTOCOL_HTTP11 => TlsProtocol::Http11,
            sys::CWIST_HTTPS_PROTOCOL_HTTP2 => TlsProtocol::Http2,
            sys::CWIST_HTTPS_PROTOCOL_HTTP3 => TlsProtocol::Http3,
            _ => TlsProtocol::None,
        }
    }

    /// Whether the peer negotiated `h2`: serve it with
    /// [`TlsConnection::serve_http2`] instead of reading HTTP/1 requests.
    pub fn uses_http2(&self) -> bool {
        // SAFETY: the connection is live.
        unsafe { sys::cwist_https_connection_uses_http2(self.raw.as_ptr()) }
    }

    /// Whether no TLS bytes are buffered and the socket has nothing to
    /// read.
    pub fn is_idle(&mut self) -> bool {
        // SAFETY: the connection is live and exclusively borrowed.
        unsafe { sys::cwist_https_conn_idle(self.raw.as_ptr()) }
    }

    /// Reads one HTTP/1.x request. `None` when the peer closed the
    /// connection or sent a bad request; CWIST has then already answered
    /// with the matching error status, so close the connection.
    pub fn receive_request(&mut self) -> Option<ParsedRequest> {
        // SAFETY: the connection is live and exclusively borrowed; a
        // non-NULL result is a new request the caller owns.
        unsafe { ParsedRequest::adopt(sys::cwist_https_receive_request(self.raw.as_ptr())) }
    }

    /// Sends `res` (head and body).
    pub fn send_response(&mut self, res: &mut Response<'_>) -> Result<(), Error> {
        let res = res.live()?;
        // SAFETY: connection and response are live for the call.
        check(
            unsafe { sys::cwist_https_send_response(self.raw.as_ptr(), res) },
            "cwist_https_send_response",
        )
    }

    /// Sends only the status line and headers of `res`, as a `HEAD` reply.
    pub fn send_response_head(&mut self, res: &mut Response<'_>) -> Result<(), Error> {
        let res = res.live()?;
        // SAFETY: as in send_response.
        check(
            unsafe { sys::cwist_https_send_response_head(self.raw.as_ptr(), res) },
            "cwist_https_send_response_head",
        )
    }

    /// Serves the connection as HTTP/2 until the peer closes it or the
    /// process shuts down, calling `handler` for every request.
    ///
    /// Handlers run on CWIST's HTTP/2 handler threads, several at a time,
    /// so the closure is `Sync`. Every handler has returned when this
    /// returns. A panic in a handler is contained and answered with 500.
    pub fn serve_http2<F>(&mut self, handler: F) -> Result<(), Error>
    where
        F: Fn(&crate::Request<'_>, &mut Response<'_>) + Sync,
    {
        unsafe extern "C" fn tramp<F>(
            user_ctx: *mut std::ffi::c_void,
            req: *mut sys::cwist_http_request,
            res: *mut sys::cwist_http_response,
        ) where
            F: Fn(&crate::Request<'_>, &mut Response<'_>) + Sync,
        {
            let (Some(req), Some(res)) = (std::ptr::NonNull::new(req), std::ptr::NonNull::new(res))
            else {
                return;
            };
            // SAFETY: user_ctx is the `&F` serve_http2 passed, which
            // outlives the serve call and so every handler invocation;
            // CWIST keeps req and res live and unshared for the call.
            let (f, req, mut res_ref) = unsafe {
                (
                    &*user_ctx.cast::<F>(),
                    crate::Request::from_raw(req),
                    Response::from_raw(res),
                )
            };
            if !crate::support::catch_leak(|| f(&req, &mut res_ref)) {
                res_ref.set_status(500);
            }
        }
        // SAFETY: the connection is live and exclusively borrowed. It was
        // accepted outside the HTTPS pool, so CWIST neither parks nor hands
        // it to another thread: the call returns only after the session is
        // destroyed, which joins every running handler. `handler` therefore
        // outlives all uses of the context pointer.
        check(
            unsafe {
                sys::cwist_http2_serve_connection(
                    self.raw.as_ptr(),
                    (&handler as *const F).cast_mut().cast(),
                    Some(tramp::<F>),
                )
            },
            "cwist_http2_serve_connection",
        )
    }
}

impl Drop for TlsConnection<'_> {
    fn drop(&mut self) {
        // SAFETY: the connection is live and owned by this value; closing
        // releases it and its socket.
        unsafe { sys::cwist_https_close_connection(self.raw.as_ptr()) };
    }
}

/// TLS handshakes in progress on the HTTPS server, process-wide.
// c_long is i64 here and i32 on other targets.
#[allow(clippy::useless_conversion)]
pub fn pending_tls_handshakes() -> i64 {
    // SAFETY: no preconditions; it reads a counter.
    i64::from(unsafe { sys::cwist_https_pending_handshakes() })
}

/// The idle timeout the HTTPS server applies to keep-alive connections.
pub fn tls_idle_timeout() -> std::time::Duration {
    // SAFETY: no preconditions; it reads the configured value.
    std::time::Duration::from_millis(unsafe { sys::cwist_https_idle_timeout_ms() })
}
