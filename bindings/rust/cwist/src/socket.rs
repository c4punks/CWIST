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
