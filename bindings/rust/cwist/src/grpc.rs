//! gRPC over HTTP/2: server methods on an [`App`], a single-connection
//! client, a load-balancing channel with retries, and the message framing
//! helpers. Payloads are serialized protobuf messages (see
//! [`protobuf`](crate::protobuf)); the 5-byte gRPC framing is applied by
//! CWIST.
//!
//! A gRPC server is an [`App`] with HTTP/2 enabled
//! ([`App::use_http2`] for cleartext `h2c`, [`App::use_https2`] for TLS).

use crate::http::{Request, Response};
use crate::support::{bytes, catch_leak, cstr, opt_cstr, opt_ptr, optional_timeout_ms, rc, CBuf};
use crate::{App, Error};
use cwist_sys as sys;
use std::ffi::{c_void, CStr, CString};
use std::fmt;
use std::marker::PhantomData;
use std::os::raw::{c_char, c_int};
use std::ptr::{self, NonNull};
use std::time::Duration;

/// A gRPC status code.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[allow(missing_docs)]
pub enum Status {
    Ok,
    Cancelled,
    Unknown,
    InvalidArgument,
    DeadlineExceeded,
    NotFound,
    AlreadyExists,
    PermissionDenied,
    ResourceExhausted,
    FailedPrecondition,
    Aborted,
    OutOfRange,
    Unimplemented,
    Internal,
    Unavailable,
    DataLoss,
    Unauthenticated,
}

const STATUSES: [Status; 17] = [
    Status::Ok,
    Status::Cancelled,
    Status::Unknown,
    Status::InvalidArgument,
    Status::DeadlineExceeded,
    Status::NotFound,
    Status::AlreadyExists,
    Status::PermissionDenied,
    Status::ResourceExhausted,
    Status::FailedPrecondition,
    Status::Aborted,
    Status::OutOfRange,
    Status::Unimplemented,
    Status::Internal,
    Status::Unavailable,
    Status::DataLoss,
    Status::Unauthenticated,
];

impl Status {
    /// The numeric code (0 to 16).
    pub fn code(self) -> u32 {
        self as u32
    }

    /// The status for a numeric code; codes outside 0 to 16 are
    /// [`Status::Unknown`].
    pub fn from_code(code: u32) -> Status {
        STATUSES
            .get(code as usize)
            .copied()
            .unwrap_or(Status::Unknown)
    }

    fn to_sys(self) -> sys::cwist_grpc_status_t {
        self.code() as sys::cwist_grpc_status_t
    }

    fn from_sys(status: sys::cwist_grpc_status_t) -> Status {
        Status::from_code(status)
    }
}

/// A call that ended with a status other than [`Status::Ok`].
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct GrpcError {
    /// The status code.
    pub status: Status,
    /// The `grpc-message` text, if any.
    pub message: Option<String>,
}

impl GrpcError {
    /// An error with a message.
    pub fn new(status: Status, message: impl Into<String>) -> GrpcError {
        GrpcError {
            status,
            message: Some(message.into()),
        }
    }
}

impl From<Status> for GrpcError {
    fn from(status: Status) -> GrpcError {
        GrpcError {
            status,
            message: None,
        }
    }
}

impl fmt::Display for GrpcError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match &self.message {
            Some(m) => write!(f, "gRPC status {:?}: {m}", self.status),
            None => write!(f, "gRPC status {:?}", self.status),
        }
    }
}

impl std::error::Error for GrpcError {}

/// `s` as a C string, cut at the first NUL byte (status messages are
/// diagnostics; a failing handler must still be able to report).
fn lossy_cstring(s: &str) -> CString {
    let end = s.bytes().position(|b| b == 0).unwrap_or(s.len());
    CString::new(&s.as_bytes()[..end]).unwrap_or_default()
}

fn millis(d: Option<Duration>) -> u64 {
    d.map_or(0, |d| u64::try_from(d.as_millis()).unwrap_or(u64::MAX))
}

fn payload_ptr(payload: &[u8]) -> *const c_void {
    if payload.is_empty() {
        ptr::null()
    } else {
        payload.as_ptr().cast()
    }
}

/// # Safety
/// `message` is NULL or a C string live for the copy.
unsafe fn copy_message(message: *const c_char) -> Option<String> {
    if message.is_null() {
        return None;
    }
    // SAFETY: guaranteed by the caller.
    Some(
        unsafe { CStr::from_ptr(message) }
            .to_string_lossy()
            .into_owned(),
    )
}

// ---------------------------------------------------------------------
// Framing
// ---------------------------------------------------------------------

/// One length-prefixed gRPC message, borrowed from the bytes it was
/// decoded from.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Message<'a> {
    /// Whether the payload is compressed with the call's `grpc-encoding`.
    pub compressed: bool,
    /// The payload.
    pub data: &'a [u8],
}

impl<'a> Message<'a> {
    /// # Safety
    /// `data`/`len` of `m` are valid for `'a`.
    unsafe fn from_sys(m: &sys::cwist_grpc_message) -> Message<'a> {
        Message {
            compressed: m.compressed != 0,
            // SAFETY: guaranteed by the caller.
            data: unsafe { bytes(m.data.cast(), m.len) },
        }
    }
}

fn empty_message() -> sys::cwist_grpc_message {
    sys::cwist_grpc_message {
        compressed: 0,
        data: ptr::null(),
        len: 0,
    }
}

/// Frames `payload` as one gRPC message (flag byte, 4-byte length,
/// payload).
pub fn encode_message(payload: &[u8], compressed: bool) -> Result<Vec<u8>, Error> {
    let mut out: *mut u8 = ptr::null_mut();
    let mut out_len = 0usize;
    // SAFETY: payload is read for the call; on success `out` is a new
    // cwist_alloc buffer of out_len bytes this call owns.
    let code = unsafe {
        sys::cwist_grpc_encode_message(
            payload_ptr(payload),
            payload.len(),
            compressed.into(),
            &mut out,
            &mut out_len,
        )
    };
    let buf = CBuf::new(out.cast(), sys::cwist_free);
    rc(code, "cwist_grpc_encode_message")?;
    let buf = buf.ok_or(Error::Call("cwist_grpc_encode_message"))?;
    // SAFETY: the buffer holds out_len bytes until the guard drops.
    Ok(unsafe { bytes(buf.as_ptr().cast(), out_len) }.to_vec())
}

/// Decodes `frame`, which must be exactly one framed message.
pub fn decode_message(frame: &[u8]) -> Option<Message<'_>> {
    let mut out = empty_message();
    // SAFETY: frame is read for the call; `out` points into it.
    let code =
        unsafe { sys::cwist_grpc_decode_message(frame.as_ptr().cast(), frame.len(), &mut out) };
    // SAFETY: on success out.data/len lie inside `frame`.
    (code == 0).then(|| unsafe { Message::from_sys(&out) })
}

/// Decodes the message at `*offset` in a buffer of concatenated frames and
/// moves `*offset` past it. `None` at the end of the buffer or for a
/// malformed or truncated frame.
pub fn decode_next_message<'a>(frames: &'a [u8], offset: &mut usize) -> Option<Message<'a>> {
    if *offset >= frames.len() {
        return None;
    }
    let mut out = empty_message();
    // SAFETY: frames is read for the call; offset is checked by CWIST
    // against the length; `out` points into `frames`.
    let code = unsafe {
        sys::cwist_grpc_decode_next_message(frames.as_ptr().cast(), frames.len(), offset, &mut out)
    };
    // SAFETY: on success out.data/len lie inside `frames`.
    (code == 0).then(|| unsafe { Message::from_sys(&out) })
}

/// Parses a `grpc-timeout` header value (`"100m"`, `"2S"`, ...).
pub fn parse_timeout(value: &str) -> Option<Duration> {
    let value = CString::new(value).ok()?;
    let mut ms = 0u64;
    // SAFETY: value is a valid C string; ms is writable.
    (unsafe { sys::cwist_grpc_parse_timeout(value.as_ptr(), &mut ms) } == 0)
        .then(|| Duration::from_millis(ms))
}

/// An incremental decoder for gRPC frames that arrive split across
/// transport reads. `Send`, not `Sync`.
pub struct Decoder {
    raw: sys::cwist_grpc_decoder,
}

// SAFETY: the decoder owns a plain heap buffer with no thread affinity.
unsafe impl Send for Decoder {}

impl Decoder {
    /// A decoder that rejects messages larger than `max_message_size`
    /// bytes (0 selects CWIST's default limit).
    pub fn new(max_message_size: usize) -> Decoder {
        // SAFETY: an all-zero decoder is valid input for init, which
        // defines the starting state.
        let mut raw: sys::cwist_grpc_decoder = unsafe { std::mem::zeroed() };
        // SAFETY: raw is writable.
        unsafe { sys::cwist_grpc_decoder_init(&mut raw, max_message_size) };
        Decoder { raw }
    }

    /// Feeds the next bytes and calls `on_message` for every message they
    /// complete. The callback returns `true` to continue; `false` aborts.
    ///
    /// After an error (malformed or oversized frame, an abort, or a panic
    /// in the callback) the decoder state is undefined: drop it.
    pub fn feed<F>(&mut self, data: &[u8], mut on_message: F) -> Result<(), Error>
    where
        F: FnMut(Message<'_>) -> bool,
    {
        unsafe extern "C" fn tramp<F>(
            ctx: *mut c_void,
            message: *const sys::cwist_grpc_message,
        ) -> c_int
        where
            F: FnMut(Message<'_>) -> bool,
        {
            // SAFETY: ctx is the `&mut F` of the running feed call; message
            // is valid for this callback.
            let (f, message) = unsafe { (&mut *ctx.cast::<F>(), Message::from_sys(&*message)) };
            let mut go_on = false;
            catch_leak(|| go_on = f(message));
            c_int::from(!go_on)
        }
        // SAFETY: the decoder is live and exclusively borrowed; data is
        // read for the call; the callback runs only inside the call.
        rc(
            unsafe {
                sys::cwist_grpc_decoder_feed(
                    &mut self.raw,
                    data.as_ptr().cast(),
                    data.len(),
                    Some(tramp::<F>),
                    (&mut on_message as *mut F).cast(),
                )
            },
            "cwist_grpc_decoder_feed",
        )
    }
}

impl Drop for Decoder {
    fn drop(&mut self) {
        // SAFETY: the decoder is live and owned by this value.
        unsafe { sys::cwist_grpc_decoder_destroy(&mut self.raw) };
    }
}

// ---------------------------------------------------------------------
// Metadata and unary responses
// ---------------------------------------------------------------------

/// # Safety
/// `req` is a live request for `'a`.
unsafe fn metadata<'a>(req: *mut sys::cwist_http_request, key: &str) -> Option<&'a str> {
    let key = CString::new(key).ok()?;
    // SAFETY: guaranteed by the caller; the value is owned by the request.
    let value = unsafe { sys::cwist_grpc_metadata_get(req, key.as_ptr()) };
    if value.is_null() {
        return None;
    }
    // SAFETY: a non-NULL result is a C string owned by the request.
    unsafe { CStr::from_ptr(value) }.to_str().ok()
}

/// # Safety
/// `req` is a live request.
unsafe fn metadata_binary(req: *mut sys::cwist_http_request, key: &str) -> Option<Vec<u8>> {
    let key = CString::new(key).ok()?;
    let mut buf = vec![0u8; 256];
    loop {
        let mut len = 0usize;
        // SAFETY: guaranteed by the caller; buf is writable for its length.
        let code = unsafe {
            sys::cwist_grpc_metadata_get_binary(
                req,
                key.as_ptr(),
                buf.as_mut_ptr(),
                buf.len(),
                &mut len,
            )
        };
        match code {
            0 if len <= buf.len() => {
                buf.truncate(len);
                return Some(buf);
            }
            -2 if len > buf.len() => buf.resize(len, 0),
            _ => return None,
        }
    }
}

impl Request<'_> {
    /// A gRPC request metadata value (a request header, matched without
    /// regard to case).
    pub fn grpc_metadata(&self, key: &str) -> Option<&str> {
        // SAFETY: the request is live for the borrow.
        unsafe { metadata(self.raw().as_ptr(), key) }
    }

    /// A binary metadata value (a key ending in `-bin`), base64-decoded.
    pub fn grpc_metadata_binary(&self, key: &str) -> Option<Vec<u8>> {
        // SAFETY: the request is live for the borrow.
        unsafe { metadata_binary(self.raw().as_ptr(), key) }
    }
}

impl Response<'_> {
    /// Makes this a complete unary gRPC response: status, optional
    /// message and one framed payload. The route helpers do this for
    /// [`App::grpc_unary`] handlers; it is public for gRPC answered from a
    /// plain route.
    pub fn grpc_response(
        &mut self,
        status: Status,
        message: Option<&str>,
        payload: &[u8],
    ) -> Result<(), Error> {
        let message = opt_cstr(message, "status message")?;
        let res = self.live()?;
        // SAFETY: the response is live and not deferred; message and
        // payload are copied during the call.
        unsafe {
            sys::cwist_grpc_set_response(
                res,
                status.to_sys(),
                opt_ptr(&message),
                payload_ptr(payload),
                payload.len(),
            )
        };
        Ok(())
    }

    /// Makes this a gRPC error response without a payload.
    pub fn grpc_error(&mut self, status: Status, message: Option<&str>) -> Result<(), Error> {
        let message = opt_cstr(message, "status message")?;
        let res = self.live()?;
        // SAFETY: as in grpc_response.
        unsafe { sys::cwist_grpc_set_error(res, status.to_sys(), opt_ptr(&message)) };
        Ok(())
    }
}

// ---------------------------------------------------------------------
// Server
// ---------------------------------------------------------------------

type UnaryFn =
    Box<dyn Fn(&Request<'_>, &mut Response<'_>, &[u8]) -> Result<Vec<u8>, GrpcError> + Send + Sync>;
type UnaryDyn = dyn Fn(&Request<'_>, &mut Response<'_>, &[u8]) -> Result<Vec<u8>, GrpcError>;
type StreamFn = Box<dyn Fn(&mut ServerStream<'_>) + Send + Sync>;

/// A unary handler given as a plain function ([`App::grpc_unary_fn`]).
pub type UnaryHandlerFn = fn(&Request<'_>, &mut Response<'_>, &[u8]) -> Result<Vec<u8>, GrpcError>;

/// A streaming handler given as a plain function
/// ([`App::grpc_stream_fn`]).
pub type StreamHandlerFn = fn(&mut ServerStream<'_>);

unsafe extern "C" fn unary_tramp(
    req: *mut sys::cwist_http_request,
    res: *mut sys::cwist_http_response,
    message: *const sys::cwist_grpc_message,
    user_ctx: *mut c_void,
) {
    // SAFETY: user_ctx is the registered closure, which CWIST releases
    // only after every call using it has returned; the rest is passed on
    // as received.
    unsafe { run_unary(&**user_ctx.cast::<UnaryFn>(), req, res, message) };
}

unsafe extern "C" fn unary_fn_tramp(
    req: *mut sys::cwist_http_request,
    res: *mut sys::cwist_http_response,
    message: *const sys::cwist_grpc_message,
    user_ctx: *mut c_void,
) {
    // SAFETY: user_ctx is the function pointer App::grpc_unary_fn stored,
    // and function and data pointers have the same size and
    // representation on every platform CWIST supports.
    let f = unsafe { std::mem::transmute::<*mut c_void, UnaryHandlerFn>(user_ctx) };
    // SAFETY: the rest is passed on as received.
    unsafe { run_unary(&f, req, res, message) };
}

/// # Safety
/// `req`, `res` and `message` are the arguments of a unary handler call.
unsafe fn run_unary(
    f: &UnaryDyn,
    req: *mut sys::cwist_http_request,
    res: *mut sys::cwist_http_response,
    message: *const sys::cwist_grpc_message,
) {
    let (Some(req), Some(res_ptr)) = (NonNull::new(req), NonNull::new(res)) else {
        return;
    };
    // SAFETY: req, res and message are live and unshared for the call.
    let (req, mut res, data) = unsafe {
        (
            Request::from_raw(req),
            Response::from_raw(res_ptr),
            message
                .as_ref()
                .map_or(&[][..], |m| bytes(m.data.cast(), m.len)),
        )
    };
    let mut outcome = Err(GrpcError::new(Status::Internal, "handler panicked"));
    catch_leak(|| outcome = f(&req, &mut res, data));
    let Ok(res) = res.live() else { return };
    match outcome {
        // SAFETY: the response is live and not deferred; the payload is
        // copied during the call.
        Ok(payload) => unsafe {
            sys::cwist_grpc_set_response(
                res,
                sys::CWIST_GRPC_OK,
                ptr::null(),
                payload_ptr(&payload),
                payload.len(),
            )
        },
        Err(e) => {
            let message = e.message.as_deref().map(lossy_cstring);
            // SAFETY: as above; the message is copied during the call.
            unsafe { sys::cwist_grpc_set_error(res, e.status.to_sys(), opt_ptr(&message)) }
        }
    }
}

unsafe extern "C" fn release_unary(user_ctx: *mut c_void) {
    catch_leak(|| {
        // SAFETY: user_ctx came from Box::into_raw in App::grpc_unary;
        // CWIST calls the hook exactly once, after the last call.
        drop(unsafe { Box::from_raw(user_ctx.cast::<UnaryFn>()) });
    });
}

unsafe extern "C" fn release_stream(user_ctx: *mut c_void) {
    catch_leak(|| {
        // SAFETY: as in release_unary, for App::grpc_stream.
        drop(unsafe { Box::from_raw(user_ctx.cast::<StreamFn>()) });
    });
}

unsafe extern "C" fn stream_tramp(stream: *mut sys::cwist_grpc_stream, user_ctx: *mut c_void) {
    // SAFETY: user_ctx is the registered closure, which CWIST releases
    // only after every call using it has returned.
    unsafe { run_stream(&**user_ctx.cast::<StreamFn>(), stream) };
}

unsafe extern "C" fn stream_fn_tramp(stream: *mut sys::cwist_grpc_stream, user_ctx: *mut c_void) {
    // SAFETY: as in unary_fn_tramp, for App::grpc_stream_fn.
    let f = unsafe { std::mem::transmute::<*mut c_void, StreamHandlerFn>(user_ctx) };
    // SAFETY: the stream is passed on as received.
    unsafe { run_stream(&f, stream) };
}

/// # Safety
/// `stream` is the stream of a streaming handler call.
unsafe fn run_stream(f: &dyn Fn(&mut ServerStream<'_>), stream: *mut sys::cwist_grpc_stream) {
    let Some(raw) = NonNull::new(stream) else {
        return;
    };
    // The stream is live and used only by this handler thread until the
    // handler returns.
    let mut stream = ServerStream {
        raw,
        close_message: None,
        _call: PhantomData,
    };
    if !catch_leak(|| f(&mut stream)) {
        stream.close(Status::Internal, Some("handler panicked"));
    }
    // CWIST closes a stream the handler left open with its current status.
    // It does not read the close message again once the stream is closed,
    // so dropping `stream` (and the message it kept) here is safe.
}

/// One streaming call, given to an [`App::grpc_stream`] handler.
///
/// The handler reads request messages with [`ServerStream::recv`], writes
/// responses with [`ServerStream::send`] and ends the call with
/// [`ServerStream::close`]; a call the handler leaves open is closed with
/// [`Status::Ok`] when it returns.
pub struct ServerStream<'a> {
    raw: NonNull<sys::cwist_grpc_stream>,
    /// CWIST stores the pointer of the close message in the stream, so the
    /// text is kept here for the rest of the handler.
    close_message: Option<CString>,
    _call: PhantomData<&'a mut sys::cwist_grpc_stream>,
}

impl ServerStream<'_> {
    fn req(&self) -> *mut sys::cwist_http_request {
        // SAFETY: the stream is live for the handler call.
        unsafe { (*self.raw.as_ptr()).req }
    }

    /// A request metadata value (see [`Request::grpc_metadata`]).
    pub fn metadata(&self, key: &str) -> Option<&str> {
        let req = self.req();
        if req.is_null() {
            return None;
        }
        // SAFETY: the stream owns its request for the handler call.
        unsafe { metadata(req, key) }
    }

    /// A binary request metadata value (a key ending in `-bin`).
    pub fn metadata_binary(&self, key: &str) -> Option<Vec<u8>> {
        let req = self.req();
        if req.is_null() {
            return None;
        }
        // SAFETY: as in metadata.
        unsafe { metadata_binary(req, key) }
    }

    /// Sends one response message.
    pub fn send(&mut self, payload: &[u8]) -> Result<(), Error> {
        // SAFETY: the stream is live and exclusively borrowed; the payload
        // is copied or written during the call.
        rc(
            unsafe {
                sys::cwist_grpc_stream_send(self.raw.as_ptr(), payload_ptr(payload), payload.len())
            },
            "cwist_grpc_stream_send",
        )
    }

    /// Waits for the next request message. `Ok(None)` when the client has
    /// finished sending; an error when the call was cancelled, its
    /// deadline passed, or the transport failed. The bytes are valid until
    /// the next call on this stream.
    pub fn recv(&mut self) -> Result<Option<&[u8]>, Error> {
        let mut out = empty_message();
        // SAFETY: the stream is live and exclusively borrowed.
        match unsafe { sys::cwist_grpc_stream_recv(self.raw.as_ptr(), &mut out) } {
            // SAFETY: the message stays valid until the next recv, which
            // needs `&mut self` again.
            1 => Ok(Some(unsafe { bytes(out.data.cast(), out.len) })),
            0 => Ok(None),
            _ => Err(Error::Call("cwist_grpc_stream_recv")),
        }
    }

    /// Ends the call with `status` and an optional message. Later calls
    /// to `close` do nothing.
    pub fn close(&mut self, status: Status, message: Option<&str>) {
        let message = message.map(lossy_cstring);
        // SAFETY: the stream is live and exclusively borrowed. CWIST keeps
        // the message pointer in the stream; it is stored below, so it
        // stays valid until the handler has returned.
        unsafe {
            sys::cwist_grpc_stream_close(self.raw.as_ptr(), status.to_sys(), opt_ptr(&message))
        };
        // SAFETY: reading a plain field of the live stream.
        let stored = unsafe { (*self.raw.as_ptr()).status_message };
        if message.as_ref().is_some_and(|m| m.as_ptr() == stored) {
            self.close_message = message;
        }
    }

    /// Adds `grpc-retry-pushback-ms` to the trailers: a non-negative value
    /// asks the client to wait that many milliseconds before a retry, a
    /// negative one asks it not to retry.
    pub fn set_retry_pushback(&mut self, ms: i32) {
        // SAFETY: the stream is live and exclusively borrowed.
        unsafe { sys::cwist_grpc_stream_set_retry_pushback(self.raw.as_ptr(), ms) };
    }

    /// Whether the client cancelled the call or its deadline passed.
    pub fn is_cancelled(&mut self) -> bool {
        // SAFETY: the stream is live and exclusively borrowed; the call
        // may update the stream's status fields.
        unsafe { sys::cwist_grpc_stream_cancelled(self.raw.as_ptr()) != 0 }
    }

    /// The time left until the call's deadline; `None` when the client
    /// sent no `grpc-timeout`.
    pub fn deadline_remaining(&mut self) -> Option<Duration> {
        // SAFETY: the stream is live.
        let ms = unsafe { sys::cwist_grpc_stream_deadline_remaining_ms(self.raw.as_ptr()) };
        (ms != u64::MAX).then(|| Duration::from_millis(ms))
    }
}

impl App {
    /// Registers a unary method, served at `/service/method`.
    ///
    /// The handler receives the request, the response (for extra headers
    /// such as `grpc-retry-pushback-ms`) and the decompressed request
    /// message; it returns the response message or the failing status. A
    /// panic is answered with [`Status::Internal`]. Registering a method
    /// again replaces it.
    ///
    /// CWIST owns the closure and drops it exactly once, when no call can
    /// use it any more: after [`App::grpc_unregister`], after the method
    /// is registered again, when the app is dropped, or before this
    /// returns an error. Calls that are running at that point finish with
    /// the closure first, so the drop can happen on a server thread.
    pub fn grpc_unary<F>(&mut self, service: &str, method: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>, &[u8]) -> Result<Vec<u8>, GrpcError>
            + Send
            + Sync
            + 'static,
    {
        let service = cstr(service, "service")?;
        let method = cstr(method, "method")?;
        let ctx: *mut UnaryFn = Box::into_raw(Box::new(Box::new(handler)));
        // SAFETY: the app is live; the names are copied; CWIST owns ctx
        // from this call on and runs release_unary exactly once, after
        // the last call that uses it (right away when this call fails).
        rc(
            unsafe {
                sys::cwist_app_grpc_unary_ex(
                    self.raw.as_ptr(),
                    service.as_ptr(),
                    method.as_ptr(),
                    Some(unary_tramp),
                    ctx.cast(),
                    Some(release_unary),
                )
            },
            "cwist_app_grpc_unary_ex",
        )
    }

    /// Registers a streaming method, served at `/service/method`. The
    /// handler runs on a thread of its own for every call and drives the
    /// call through its [`ServerStream`]. A panic ends the call with
    /// [`Status::Internal`].
    ///
    /// CWIST owns the closure as for [`App::grpc_unary`]. A streaming call
    /// can outlive the app: the closure is then dropped on the thread of
    /// the last call, when that call ends.
    pub fn grpc_stream<F>(&mut self, service: &str, method: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&mut ServerStream<'_>) + Send + Sync + 'static,
    {
        let service = cstr(service, "service")?;
        let method = cstr(method, "method")?;
        let ctx: *mut StreamFn = Box::into_raw(Box::new(Box::new(handler)));
        // SAFETY: as in grpc_unary, with release_stream.
        rc(
            unsafe {
                sys::cwist_app_grpc_stream_ex(
                    self.raw.as_ptr(),
                    service.as_ptr(),
                    method.as_ptr(),
                    Some(stream_tramp),
                    ctx.cast(),
                    Some(release_stream),
                )
            },
            "cwist_app_grpc_stream_ex",
        )
    }

    /// [`App::grpc_unary`] for a plain function: nothing is allocated and
    /// nothing has to be released.
    pub fn grpc_unary_fn(
        &mut self,
        service: &str,
        method: &str,
        handler: UnaryHandlerFn,
    ) -> Result<(), Error> {
        let service = cstr(service, "service")?;
        let method = cstr(method, "method")?;
        // SAFETY: the app is live; the names are copied; the context is
        // the function pointer itself, which is valid for the life of the
        // program and owns nothing.
        rc(
            unsafe {
                sys::cwist_app_grpc_unary(
                    self.raw.as_ptr(),
                    service.as_ptr(),
                    method.as_ptr(),
                    Some(unary_fn_tramp),
                    handler as *mut c_void,
                )
            },
            "cwist_app_grpc_unary",
        )
    }

    /// [`App::grpc_stream`] for a plain function: nothing is allocated
    /// and nothing has to be released.
    pub fn grpc_stream_fn(
        &mut self,
        service: &str,
        method: &str,
        handler: StreamHandlerFn,
    ) -> Result<(), Error> {
        let service = cstr(service, "service")?;
        let method = cstr(method, "method")?;
        // SAFETY: as in grpc_unary_fn.
        rc(
            unsafe {
                sys::cwist_app_grpc_stream(
                    self.raw.as_ptr(),
                    service.as_ptr(),
                    method.as_ptr(),
                    Some(stream_fn_tramp),
                    handler as *mut c_void,
                )
            },
            "cwist_app_grpc_stream",
        )
    }

    /// Removes a registered method: new calls fail with
    /// [`Status::Unimplemented`], running calls finish normally, and the
    /// handler closure is dropped after the last of them. Fails when the
    /// method is not registered.
    pub fn grpc_unregister(&mut self, service: &str, method: &str) -> Result<(), Error> {
        let service = cstr(service, "service")?;
        let method = cstr(method, "method")?;
        // SAFETY: the app is live; with no release passed here, CWIST
        // runs the hook the method was registered with.
        rc(
            unsafe {
                sys::cwist_app_grpc_unregister(
                    self.raw.as_ptr(),
                    service.as_ptr(),
                    method.as_ptr(),
                    None,
                )
            },
            "cwist_app_grpc_unregister",
        )
    }

    /// Registers the standard `grpc.health.v1.Health` service (`Check`
    /// and `Watch`).
    pub fn grpc_health(&mut self) -> Result<(), Error> {
        // SAFETY: the app is live.
        rc(
            unsafe { sys::cwist_app_grpc_health(self.raw.as_ptr()) },
            "cwist_app_grpc_health",
        )
    }

    /// Sets the health of `service` (the empty name is the whole server).
    /// Callable while serving; `Watch` calls are notified.
    pub fn grpc_health_set_status(&self, service: &str, serving: bool) -> Result<(), Error> {
        let service = cstr(service, "service")?;
        // SAFETY: the app is live; the registry has its own lock.
        rc(
            unsafe {
                sys::cwist_app_grpc_health_set_status(
                    self.raw.as_ptr(),
                    service.as_ptr(),
                    serving.into(),
                )
            },
            "cwist_app_grpc_health_set_status",
        )
    }

    /// The number of running `Watch` calls; `None` when the health
    /// service is not registered.
    pub fn grpc_health_watchers(&self) -> Option<usize> {
        // SAFETY: the app is live.
        usize::try_from(unsafe { sys::cwist_app_grpc_health_watchers(self.raw.as_ptr()) }).ok()
    }

    /// Registers the `grpc.reflection.v1alpha.ServerReflection` service.
    pub fn grpc_reflection(&mut self) -> Result<(), Error> {
        // SAFETY: the app is live.
        rc(
            unsafe { sys::cwist_app_grpc_reflection(self.raw.as_ptr()) },
            "cwist_app_grpc_reflection",
        )
    }
}

// ---------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------

/// Connection settings of a [`Client`].
#[derive(Debug, Clone, Default)]
pub struct ClientOptions {
    /// The `:authority` header; `host:port` when `None`.
    pub authority: Option<String>,
    /// `false`: cleartext `h2c`; `true`: TLS with ALPN `h2`.
    pub tls: bool,
    /// TLS only: skip certificate and host name verification.
    pub insecure_skip_verify: bool,
    /// The connect timeout, rounded up to whole milliseconds.
    /// `None` and zero select the 10 s default.
    pub connect_timeout: Option<Duration>,
    /// TLS only: the SNI host name; the connect host when `None`.
    pub tls_server_name: Option<String>,
}

/// One HTTP/2 connection to a gRPC server, closed on drop. It carries one
/// call at a time, which [`Client::call`] enforces by borrowing the client
/// for the life of the [`Call`]. `Send`, not `Sync`.
pub struct Client {
    raw: NonNull<sys::cwist_grpc_client>,
}

// SAFETY: the client has no thread affinity; `&mut self` keeps its use
// exclusive.
unsafe impl Send for Client {}

impl Client {
    /// Connects and performs the HTTP/2 handshake.
    pub fn connect(host: &str, port: u16, options: &ClientOptions) -> Result<Client, Error> {
        let host = cstr(host, "host")?;
        let authority = opt_cstr(options.authority.as_deref(), "authority")?;
        let server_name = opt_cstr(options.tls_server_name.as_deref(), "TLS server name")?;
        let raw_options = sys::cwist_grpc_client_options {
            authority: opt_ptr(&authority),
            use_tls: options.tls.into(),
            verify_peer: if options.insecure_skip_verify { -1 } else { 0 },
            connect_timeout_ms: optional_timeout_ms(options.connect_timeout),
            tls_server_name: opt_ptr(&server_name),
        };
        // SAFETY: host and options are read for the call (CWIST copies the
        // strings it keeps); NULL means the connection failed.
        NonNull::new(unsafe { sys::cwist_grpc_client_connect(host.as_ptr(), port, &raw_options) })
            .map(|raw| Client { raw })
            .ok_or(Error::Call("cwist_grpc_client_connect"))
    }

    /// Whether the connection can no longer start calls (it failed or the
    /// server sent GOAWAY).
    pub fn is_dead(&mut self) -> bool {
        // SAFETY: the client is live and exclusively borrowed.
        unsafe { sys::cwist_grpc_client_dead(self.raw.as_ptr()) != 0 }
    }

    /// Starts a call to `method` (a full path, `/package.Service/Method`)
    /// with one request message. This covers unary and server-streaming
    /// methods. A positive `timeout` rounds up to whole milliseconds,
    /// becomes the `grpc-timeout` header and is enforced locally.
    /// `None` and zero set no deadline.
    pub fn call(
        &mut self,
        method: &str,
        request: &[u8],
        timeout: Option<Duration>,
    ) -> Result<Call<'_>, Error> {
        let method = cstr(method, "method")?;
        // SAFETY: the client is live and exclusively borrowed; method and
        // request are copied or sent during the call.
        let raw = unsafe {
            sys::cwist_grpc_call_start(
                self.raw.as_ptr(),
                method.as_ptr(),
                payload_ptr(request),
                request.len(),
                optional_timeout_ms(timeout),
            )
        };
        Call::adopt(raw, "cwist_grpc_call_start")
    }

    /// As [`Client::call`], for a retry: a non-zero `previous_attempts`
    /// is sent as `grpc-previous-rpc-attempts`.
    pub fn call_retry(
        &mut self,
        method: &str,
        request: &[u8],
        timeout: Option<Duration>,
        previous_attempts: u32,
    ) -> Result<Call<'_>, Error> {
        let method = cstr(method, "method")?;
        // SAFETY: as in call.
        let raw = unsafe {
            sys::cwist_grpc_call_start_ex(
                self.raw.as_ptr(),
                method.as_ptr(),
                payload_ptr(request),
                request.len(),
                optional_timeout_ms(timeout),
                previous_attempts,
            )
        };
        Call::adopt(raw, "cwist_grpc_call_start_ex")
    }
}

impl Drop for Client {
    fn drop(&mut self) {
        // SAFETY: the client is live and owned by this value; no call
        // borrows it any more.
        unsafe { sys::cwist_grpc_client_close(self.raw.as_ptr()) };
    }
}

/// A running call on a [`Client`]. Dropping it cancels the call if it has
/// not ended.
pub struct Call<'c> {
    raw: NonNull<sys::cwist_grpc_call>,
    _client: PhantomData<&'c mut Client>,
}

impl<'c> Call<'c> {
    fn adopt(raw: *mut sys::cwist_grpc_call, op: &'static str) -> Result<Call<'c>, Error> {
        NonNull::new(raw)
            .map(|raw| Call {
                raw,
                _client: PhantomData,
            })
            .ok_or(Error::Call(op))
    }

    /// Waits until the response headers arrive or the call ends. `true`
    /// when headers arrived (the call is committed and will not be
    /// retried), `false` when the call ended first.
    pub fn await_headers(&mut self) -> Result<bool, Error> {
        // SAFETY: the call is live and exclusively borrowed.
        match unsafe { sys::cwist_grpc_call_await_headers(self.raw.as_ptr()) } {
            0 => Ok(true),
            1 => Ok(false),
            _ => Err(Error::Call("cwist_grpc_call_await_headers")),
        }
    }

    /// Whether the response headers have arrived.
    pub fn is_committed(&self) -> bool {
        // SAFETY: the call is live.
        unsafe { sys::cwist_grpc_call_committed(self.raw.as_ptr()) != 0 }
    }

    /// Whether the server provably never processed the call (refused
    /// stream, or GOAWAY below this stream): it is safe to retry.
    pub fn is_refused(&self) -> bool {
        // SAFETY: the call is live.
        unsafe { sys::cwist_grpc_call_refused(self.raw.as_ptr()) != 0 }
    }

    /// The server's `grpc-retry-pushback-ms` trailer, if it sent one; a
    /// negative value asks the client not to retry.
    pub fn retry_pushback_ms(&self) -> Option<i32> {
        let mut ms = 0i32;
        // SAFETY: the call is live; ms is writable.
        (unsafe { sys::cwist_grpc_call_retry_pushback_ms(self.raw.as_ptr(), &mut ms) } == 1)
            .then_some(ms)
    }

    /// The status known so far, without waiting ([`Status::Ok`] until the
    /// trailers arrive).
    pub fn status(&self) -> Status {
        // SAFETY: the call is live.
        Status::from_sys(unsafe { sys::cwist_grpc_call_status(self.raw.as_ptr()) })
    }

    /// Waits for the next response message. `Ok(None)` when the stream
    /// ended; an error for a transport or protocol failure. The bytes are
    /// valid until the next call on this value.
    pub fn recv(&mut self) -> Result<Option<&[u8]>, Error> {
        let mut out = empty_message();
        // SAFETY: the call is live and exclusively borrowed.
        match unsafe { sys::cwist_grpc_call_recv(self.raw.as_ptr(), &mut out) } {
            // SAFETY: the message is owned by the call and valid until the
            // next recv, which needs `&mut self` again.
            1 => Ok(Some(unsafe { bytes(out.data.cast(), out.len) })),
            0 => Ok(None),
            _ => Err(Error::Call("cwist_grpc_call_recv")),
        }
    }

    /// Waits for the trailers and returns the outcome: `Ok` for
    /// [`Status::Ok`], the status and message otherwise.
    pub fn finish(&mut self) -> Result<(), GrpcError> {
        let mut message: *const c_char = ptr::null();
        // SAFETY: the call is live and exclusively borrowed; the message
        // is owned by the call and copied before the borrow ends.
        let status = Status::from_sys(unsafe {
            sys::cwist_grpc_call_finish(self.raw.as_ptr(), &mut message)
        });
        if status == Status::Ok {
            return Ok(());
        }
        Err(GrpcError {
            status,
            // SAFETY: see above.
            message: unsafe { copy_message(message) },
        })
    }

    /// Aborts the call (`RST_STREAM(CANCEL)`) unless it has ended.
    pub fn cancel(&mut self) {
        // SAFETY: the call is live and exclusively borrowed.
        unsafe { sys::cwist_grpc_call_cancel(self.raw.as_ptr()) };
    }
}

impl Drop for Call<'_> {
    fn drop(&mut self) {
        // SAFETY: the call is live and owned by this value; its client is
        // still borrowed and so still open.
        unsafe { sys::cwist_grpc_call_destroy(self.raw.as_ptr()) };
    }
}

// ---------------------------------------------------------------------
// Channel
// ---------------------------------------------------------------------

/// How a [`Channel`] picks a backend for each call.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum LbPolicy {
    /// Use the first address that connects.
    #[default]
    PickFirst,
    /// Rotate over the connected addresses.
    RoundRobin,
}

/// The connectivity state of a [`Channel`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[allow(missing_docs)]
pub enum ChannelState {
    Idle,
    Connecting,
    Ready,
    TransientFailure,
    Shutdown,
}

/// A retry policy (gRFC A6). Retries are off without one.
/// [`Channel::connect`] fails for a policy outside the limits given on
/// the fields.
#[derive(Debug, Clone, PartialEq)]
pub struct RetryPolicy {
    /// Attempts including the first: at least 2, clamped to 5.
    pub max_attempts: u32,
    /// The delay before the first retry (non-zero), randomized by 20 %.
    pub initial_backoff: Duration,
    /// The longest delay between attempts (non-zero).
    pub max_backoff: Duration,
    /// The factor the delay grows by per retry (greater than 0).
    pub backoff_multiplier: f64,
    /// The statuses that are retried (at least one).
    pub retryable: Vec<Status>,
}

/// Retry throttling (gRFC A6), per channel. [`Channel::connect`] fails
/// for values outside the limits given on the fields.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct RetryThrottle {
    /// The token bucket size, in (0, 1000].
    pub max_tokens: f64,
    /// Tokens added per successful call (greater than 0).
    pub token_ratio: f64,
}

/// Settings of a [`Channel`].
#[derive(Debug, Clone, Default)]
pub struct ChannelOptions {
    /// The `:authority` header; the target's `host:port` when `None`.
    pub authority: Option<String>,
    /// `false`: cleartext `h2c`; `true`: TLS with ALPN `h2`.
    pub tls: bool,
    /// TLS only: skip certificate and host name verification.
    pub insecure_skip_verify: bool,
    /// The connect timeout, rounded up to whole milliseconds.
    /// `None` and zero select the 10 s default.
    pub connect_timeout: Option<Duration>,
    /// The load-balancing policy.
    pub lb_policy: LbPolicy,
    /// The retry policy; `None` disables retries.
    pub retry_policy: Option<RetryPolicy>,
    /// Retry throttling; `None` disables it.
    pub retry_throttle: Option<RetryThrottle>,
    /// Requests larger than this many bytes are sent but never retried
    /// (0: 256 KiB).
    pub per_rpc_buffer_limit: u64,
    /// `false`: fail with [`Status::Unavailable`] while no backend is
    /// ready; `true`: wait until the call deadline.
    pub wait_for_ready: bool,
}

/// A gRPC channel: name resolution, one lazily connected backend per
/// address, load balancing and retries. Closed on drop.
///
/// One call runs at a time ([`Channel::call`] borrows the channel).
/// `Send`, not `Sync`.
pub struct Channel {
    raw: NonNull<sys::cwist_grpc_channel>,
}

// SAFETY: the channel has no thread affinity; `&mut self` keeps calls
// exclusive.
unsafe impl Send for Channel {}

impl Channel {
    /// Resolves `target` and creates a channel. Targets:
    /// `dns:[//authority/]host[:port]`, `ipv4:addr[:port][,...]`,
    /// `ipv6:[addr][:port][,...]`, or `host[:port]` (DNS).
    ///
    /// Fails for a target that cannot be parsed and for a retry policy or
    /// throttle outside its limits.
    pub fn connect(target: &str, options: &ChannelOptions) -> Result<Channel, Error> {
        let target = cstr(target, "target")?;
        let authority = opt_cstr(options.authority.as_deref(), "authority")?;
        let retry = options
            .retry_policy
            .as_ref()
            .map(|p| sys::cwist_grpc_retry_policy {
                max_attempts: p.max_attempts,
                initial_backoff_ms: millis(Some(p.initial_backoff)),
                max_backoff_ms: millis(Some(p.max_backoff)),
                backoff_multiplier: p.backoff_multiplier,
                retryable_status_mask: p
                    .retryable
                    .iter()
                    .fold(0, |mask, s| mask | (1u32 << s.code())),
            });
        let throttle = options
            .retry_throttle
            .map(|t| sys::cwist_grpc_retry_throttle {
                max_tokens: t.max_tokens,
                token_ratio: t.token_ratio,
            });
        let raw_options = sys::cwist_grpc_channel_options {
            authority: opt_ptr(&authority),
            use_tls: options.tls.into(),
            verify_peer: if options.insecure_skip_verify { -1 } else { 0 },
            connect_timeout_ms: optional_timeout_ms(options.connect_timeout),
            lb_policy: match options.lb_policy {
                LbPolicy::PickFirst => sys::CWIST_GRPC_LB_PICK_FIRST,
                LbPolicy::RoundRobin => sys::CWIST_GRPC_LB_ROUND_ROBIN,
            },
            retry_policy: retry.as_ref().map_or(ptr::null(), |p| p as *const _),
            retry_throttle: throttle.as_ref().map_or(ptr::null(), |t| t as *const _),
            per_rpc_buffer_limit: options.per_rpc_buffer_limit,
            wait_for_ready: options.wait_for_ready.into(),
        };
        // SAFETY: target and options (with the policies they point at) are
        // read for the call; CWIST copies what it keeps. NULL means the
        // target or an option was rejected.
        NonNull::new(unsafe { sys::cwist_grpc_channel_connect(target.as_ptr(), &raw_options) })
            .map(|raw| Channel { raw })
            .ok_or(Error::Call("cwist_grpc_channel_connect"))
    }

    /// The aggregated connectivity state.
    pub fn state(&self) -> ChannelState {
        // SAFETY: the channel is live; the state is read under its lock.
        match unsafe { sys::cwist_grpc_channel_get_state(self.raw.as_ptr()) } {
            sys::CWIST_GRPC_CHANNEL_CONNECTING => ChannelState::Connecting,
            sys::CWIST_GRPC_CHANNEL_READY => ChannelState::Ready,
            sys::CWIST_GRPC_CHANNEL_TRANSIENT_FAILURE => ChannelState::TransientFailure,
            sys::CWIST_GRPC_CHANNEL_SHUTDOWN => ChannelState::Shutdown,
            _ => ChannelState::Idle,
        }
    }

    /// Applies a JSON service config: load-balancing policy, per-method
    /// retry policy, `waitForReady` and timeout, and retry throttling.
    /// An invalid config is rejected and changes nothing.
    pub fn apply_service_config_json(&mut self, json: &str) -> Result<(), Error> {
        let json = cstr(json, "service config")?;
        // SAFETY: the channel is live and exclusively borrowed.
        rc(
            unsafe {
                sys::cwist_grpc_channel_apply_service_config_json(self.raw.as_ptr(), json.as_ptr())
            },
            "cwist_grpc_channel_apply_service_config_json",
        )
    }

    /// Starts a call to `method` (`/package.Service/Method`) with one
    /// request message, picking a backend per attempt and applying the
    /// retry policy. `timeout` is the deadline shared by all attempts.
    /// Positive timeouts round up to whole milliseconds. `None` and zero
    /// set no caller deadline, though a service config can still apply.
    /// The returned call is committed or final.
    pub fn call(
        &mut self,
        method: &str,
        request: &[u8],
        timeout: Option<Duration>,
    ) -> Result<ChannelCall<'_>, Error> {
        let method = cstr(method, "method")?;
        // SAFETY: the channel is live and exclusively borrowed; method and
        // request are copied during the call.
        let raw = unsafe {
            sys::cwist_grpc_channel_call_start(
                self.raw.as_ptr(),
                method.as_ptr(),
                payload_ptr(request),
                request.len(),
                optional_timeout_ms(timeout),
            )
        };
        NonNull::new(raw)
            .map(|raw| ChannelCall {
                raw,
                _channel: PhantomData,
            })
            .ok_or(Error::Call("cwist_grpc_channel_call_start"))
    }

    /// A unary call: returns the response message (`None` when the server
    /// sent none) or the failing status. The timeout works as in
    /// [`Channel::call`].
    pub fn unary(
        &mut self,
        method: &str,
        request: &[u8],
        timeout: Option<Duration>,
    ) -> Result<Option<Vec<u8>>, GrpcError> {
        let method = CString::new(method)
            .map_err(|_| GrpcError::new(Status::InvalidArgument, "method contains a NUL byte"))?;
        let mut response: *mut u8 = ptr::null_mut();
        let mut response_len = 0usize;
        let mut message: *mut c_char = ptr::null_mut();
        // SAFETY: the channel is live and exclusively borrowed; the
        // outputs receive cwist_alloc buffers this call owns.
        let status = Status::from_sys(unsafe {
            sys::cwist_grpc_channel_unary(
                self.raw.as_ptr(),
                method.as_ptr(),
                payload_ptr(request),
                request.len(),
                optional_timeout_ms(timeout),
                &mut response,
                &mut response_len,
                &mut message,
            )
        });
        let response = CBuf::new(response.cast(), sys::cwist_free);
        let message = CBuf::new(message.cast(), sys::cwist_free);
        if status == Status::Ok {
            // SAFETY: the buffer holds response_len bytes until the guard
            // drops.
            return Ok(response.map(|b| unsafe { bytes(b.as_ptr().cast(), response_len) }.to_vec()));
        }
        Err(GrpcError {
            status,
            // SAFETY: a non-NULL message is a C string owned by the guard.
            message: message.and_then(|m| unsafe { copy_message(m.as_ptr().cast()) }),
        })
    }
}

impl Drop for Channel {
    fn drop(&mut self) {
        // SAFETY: the channel is live and owned by this value; no call
        // borrows it any more.
        unsafe { sys::cwist_grpc_channel_close(self.raw.as_ptr()) };
    }
}

/// A running call on a [`Channel`]. Dropping it cancels the call if it has
/// not ended.
pub struct ChannelCall<'c> {
    raw: NonNull<sys::cwist_grpc_channel_call>,
    _channel: PhantomData<&'c mut Channel>,
}

impl ChannelCall<'_> {
    /// Waits for the next response message; see [`Call::recv`].
    pub fn recv(&mut self) -> Result<Option<&[u8]>, Error> {
        let mut out = empty_message();
        // SAFETY: the call is live and exclusively borrowed.
        match unsafe { sys::cwist_grpc_channel_call_recv(self.raw.as_ptr(), &mut out) } {
            // SAFETY: the message is owned by the call and valid until the
            // next recv, which needs `&mut self` again.
            1 => Ok(Some(unsafe { bytes(out.data.cast(), out.len) })),
            0 => Ok(None),
            _ => Err(Error::Call("cwist_grpc_channel_call_recv")),
        }
    }

    /// Waits for the trailers and returns the outcome; see
    /// [`Call::finish`].
    pub fn finish(&mut self) -> Result<(), GrpcError> {
        let mut message: *const c_char = ptr::null();
        // SAFETY: the call is live and exclusively borrowed; the message
        // is owned by the call and copied before the borrow ends.
        let status = Status::from_sys(unsafe {
            sys::cwist_grpc_channel_call_finish(self.raw.as_ptr(), &mut message)
        });
        if status == Status::Ok {
            return Ok(());
        }
        Err(GrpcError {
            status,
            // SAFETY: see above.
            message: unsafe { copy_message(message) },
        })
    }

    /// Aborts the call unless it has ended.
    pub fn cancel(&mut self) {
        // SAFETY: the call is live and exclusively borrowed.
        unsafe { sys::cwist_grpc_channel_call_cancel(self.raw.as_ptr()) };
    }

    /// The number of attempts made so far (transparent retries excluded).
    pub fn attempts(&self) -> u32 {
        // SAFETY: the call is live.
        unsafe { sys::cwist_grpc_channel_call_attempts(self.raw.as_ptr()) }
    }
}

impl Drop for ChannelCall<'_> {
    fn drop(&mut self) {
        // SAFETY: the call is live and owned by this value; its channel is
        // still borrowed and so still open.
        unsafe { sys::cwist_grpc_channel_call_destroy(self.raw.as_ptr()) };
    }
}
