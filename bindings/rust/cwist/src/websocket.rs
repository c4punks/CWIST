//! More WebSocket: fragmented and sequenced messages, connections upgraded
//! on a caller-owned socket, the handshake as a plain response, and the
//! callback-shaped (reactor) route.

use crate::http::{ParsedRequest, Request, Response};
use crate::routes::{Message, WebSocket};
use crate::support::{catch_leak, cstr, CBuf, CStrArray};
use crate::{App, Error};
use cwist_sys as sys;
use std::ffi::c_void;
use std::marker::PhantomData;
use std::os::fd::{AsRawFd, OwnedFd};
use std::ptr::{self, NonNull};

impl WebSocket<'_> {
    fn send_fragments(
        &mut self,
        opcode: sys::cwist_ws_opcode_t,
        fragments: &[&[u8]],
    ) -> Result<(), Error> {
        let list: Vec<sys::cwist_ws_fragment> = fragments
            .iter()
            .map(|f| sys::cwist_ws_fragment {
                data: f.as_ptr(),
                len: f.len(),
            })
            .collect();
        // SAFETY: the connection is live; the fragment bytes are read for
        // the call only.
        let rc = unsafe {
            sys::cwist_websocket_send_fragments(self.raw_ptr(), opcode, list.as_ptr(), list.len())
        };
        crate::support::rc(rc, "cwist_websocket_send_fragments")
    }

    /// Sends one text message as RFC 6455 fragments, one frame per piece.
    /// A piece may split a UTF-8 sequence; the joined message is what the
    /// peer validates. If this fails part way the peer holds an unfinished
    /// message: close the connection.
    pub fn send_text_fragments(&mut self, fragments: &[&[u8]]) -> Result<(), Error> {
        self.send_fragments(sys::CWIST_WS_FRAME_TEXT, fragments)
    }

    /// Sends one binary message as RFC 6455 fragments, one frame per piece.
    pub fn send_binary_fragments(&mut self, fragments: &[&[u8]]) -> Result<(), Error> {
        self.send_fragments(sys::CWIST_WS_FRAME_BINARY, fragments)
    }

    /// Sends `data` as CWIST sequenced binary frames of at most
    /// `chunk_payload_size` payload bytes (must be above 0). The peer
    /// reassembles them with [`WebSocket::recv_sequenced`] even when frames
    /// arrive out of order.
    pub fn send_sequenced(&mut self, data: &[u8], chunk_payload_size: u16) -> Result<(), Error> {
        // SAFETY: the connection is live; data is read for the call only.
        let rc = unsafe {
            sys::cwist_websocket_send_sequenced(
                self.raw_ptr(),
                data.as_ptr(),
                data.len(),
                chunk_payload_size,
            )
        };
        crate::support::rc(rc, "cwist_websocket_send_sequenced")
    }

    /// Blocks until one sequenced message has arrived completely and
    /// returns its payload. `None` on error or when the connection closed
    /// first.
    pub fn recv_sequenced(&mut self) -> Option<Vec<u8>> {
        let mut len = 0usize;
        // SAFETY: the connection is live; the result is a cwist_alloc
        // buffer of `len` bytes that the guard frees.
        let buf = CBuf::new(
            unsafe { sys::cwist_websocket_receive_sequenced(self.raw_ptr(), &mut len) }.cast(),
            sys::cwist_free,
        )?;
        // SAFETY: the buffer holds `len` bytes.
        Some(unsafe { crate::support::bytes(buf.as_ptr().cast(), len) }.to_vec())
    }

    /// Sends a CLOSE frame. Later sends fail; [`WebSocket::recv`] returns
    /// `None` once the peer answers. Calling it again does nothing.
    pub fn close(&mut self) {
        // SAFETY: the connection is live.
        unsafe { sys::cwist_websocket_close(self.raw_ptr()) };
    }
}

/// A WebSocket connection upgraded on a socket the caller accepted
/// ([`OwnedWebSocket::upgrade`]). Dropping it releases the connection state
/// and closes the socket.
///
/// `Send` but not `Sync`: one thread at a time drives a blocking
/// connection.
pub struct OwnedWebSocket {
    raw: NonNull<sys::cwist_websocket>,
    // Declared after `raw` only for readability; Drop orders the release.
    conn: OwnedFd,
}

// SAFETY: the connection state is plain heap data tied to the fd, with no
// thread affinity; `&mut self` methods keep use exclusive.
unsafe impl Send for OwnedWebSocket {}

impl OwnedWebSocket {
    /// Performs the server handshake for `req` on `conn` and sends the 101
    /// response.
    ///
    /// `origins` is the `Origin` allow-list (exact origins, `"same-origin"`
    /// or `"*"`); `None` applies the default policy
    /// (`CWIST_WS_ALLOWED_ORIGINS`, else same-origin). A refused request is
    /// answered (403 or 426) and the socket is handed back.
    pub fn upgrade(
        req: &mut ParsedRequest,
        conn: impl Into<OwnedFd>,
        origins: Option<&[&str]>,
    ) -> Result<OwnedWebSocket, OwnedFd> {
        let conn: OwnedFd = conn.into();
        let raw = match origins {
            None => {
                // SAFETY: the request is live and exclusively borrowed; the
                // fd is open and stays owned by `conn`.
                unsafe { sys::cwist_websocket_upgrade(req.raw().as_ptr(), conn.as_raw_fd()) }
            }
            Some(list) => match CStrArray::new(list, "origin") {
                // SAFETY: as above; the list is read for the call only.
                Ok(list) => unsafe {
                    sys::cwist_websocket_upgrade_ex(
                        req.raw().as_ptr(),
                        conn.as_raw_fd(),
                        list.as_ptr(),
                        list.len(),
                    )
                },
                Err(_) => ptr::null_mut(),
            },
        };
        match NonNull::new(raw) {
            Some(raw) => Ok(OwnedWebSocket { raw, conn }),
            None => Err(conn),
        }
    }

    /// The connection, for sending and receiving.
    pub fn socket(&mut self) -> WebSocket<'_> {
        // SAFETY: the connection is live while self is, and the exclusive
        // borrow of self keeps this the only user.
        unsafe { WebSocket::from_raw(self.raw) }
    }
}

impl Drop for OwnedWebSocket {
    fn drop(&mut self) {
        // SAFETY: the connection is live and owned; destroy releases its
        // state without closing the socket, which `conn` closes next.
        unsafe { sys::cwist_websocket_destroy(self.raw.as_ptr()) };
        let _ = &self.conn;
    }
}

impl Response<'_> {
    /// Validates `req` as a WebSocket handshake and fills this (empty)
    /// response with the 101 answer, without sending anything. On refusal
    /// it returns `false` and the response carries 403 or 426 where one
    /// applies. `origins` is as for [`OwnedWebSocket::upgrade`].
    pub fn websocket_accept(&mut self, req: &Request<'_>, origins: Option<&[&str]>) -> bool {
        let Ok(res) = self.live() else {
            return false;
        };
        match origins {
            // SAFETY: request and response are live for the call; CWIST
            // only reads the request.
            None => unsafe { sys::cwist_websocket_upgrade_response(req.raw().as_ptr(), res) },
            Some(list) => match CStrArray::new(list, "origin") {
                // SAFETY: as above; the list is read for the call only.
                Ok(list) => unsafe {
                    sys::cwist_websocket_upgrade_response_ex(
                        req.raw().as_ptr(),
                        res,
                        list.as_ptr(),
                        list.len(),
                    )
                },
                Err(_) => false,
            },
        }
    }
}

/// What happened to a message handed to [`AsyncWebSocket::send_text`] or
/// [`AsyncWebSocket::send_binary`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum AsyncSend {
    /// Sent, or queued behind earlier data.
    Queued,
    /// The connection's send queue is full; nothing was queued. The
    /// connection stays open (close a slow consumer if that suits).
    Backpressure,
}

/// A connection on a callback-shaped WebSocket route
/// ([`App::websocket_async`], [`App::websocket_async_handler`]), borrowed
/// for one callback on the reactor thread. Sends never block.
pub struct AsyncWebSocket<'c> {
    raw: NonNull<sys::cwist_websocket_async>,
    _conn: PhantomData<&'c mut sys::cwist_websocket_async>,
}

impl AsyncWebSocket<'_> {
    fn send(&mut self, opcode: sys::cwist_ws_opcode_t, data: &[u8]) -> Result<AsyncSend, Error> {
        // SAFETY: the connection is live for the callback; data is copied
        // into the frame buffer during the call.
        let rc = unsafe {
            sys::cwist_websocket_async_send(self.raw.as_ptr(), opcode, data.as_ptr(), data.len())
        };
        match rc {
            0 => Ok(AsyncSend::Queued),
            r if r == sys::CWIST_WEBSOCKET_ASYNC_SEND_BACKPRESSURE as i32 => {
                Ok(AsyncSend::Backpressure)
            }
            _ => Err(Error::Call("cwist_websocket_async_send")),
        }
    }

    /// Sends a text message without blocking.
    pub fn send_text(&mut self, text: &str) -> Result<AsyncSend, Error> {
        self.send(sys::CWIST_WS_FRAME_TEXT, text.as_bytes())
    }

    /// Sends a binary message without blocking.
    pub fn send_binary(&mut self, data: &[u8]) -> Result<AsyncSend, Error> {
        self.send(sys::CWIST_WS_FRAME_BINARY, data)
    }

    /// Starts the close handshake. The connection is released after the
    /// current callback returns.
    pub fn close(&mut self) {
        // SAFETY: the connection is live for the callback, the documented
        // place to call this from.
        unsafe { sys::cwist_websocket_async_close(self.raw.as_ptr()) };
    }

    /// A number that identifies this connection among the open ones, the
    /// same in every callback of the connection. A later connection can
    /// get the number of one that has closed.
    pub fn id(&self) -> usize {
        self.raw.as_ptr() as usize
    }

    /// The upgrade request (no body), valid for the connection's life.
    pub fn request(&self) -> Option<Request<'_>> {
        // SAFETY: the connection is live for the callback; CWIST keeps the
        // copy until the connection is torn down, after this borrow.
        let raw = unsafe { sys::cwist_websocket_async_request(self.raw.as_ptr()) };
        NonNull::new(raw.cast_mut()).map(|raw| unsafe { Request::from_raw(raw) })
    }
}

/// The callbacks of a callback-shaped WebSocket route
/// ([`App::websocket_async_handler`]). One value serves every connection
/// of the route, so it keeps per-connection state in a map keyed by
/// [`AsyncWebSocket::id`], behind its own lock.
///
/// For one connection the calls never overlap and come in this order:
/// `on_open` once, `on_message` per complete text or binary message,
/// `on_close` once. Connections live on different reactor threads, so
/// calls for different connections run at the same time. No callback may
/// block.
pub trait AsyncWsHandler: Send + Sync + 'static {
    /// A connection finished its upgrade.
    fn on_open(&self, ws: &mut AsyncWebSocket<'_>) {
        let _ = ws;
    }

    /// A complete text or binary message arrived.
    fn on_message(&self, ws: &mut AsyncWebSocket<'_>, message: Message);

    /// The connection is gone: after the close handshake, a protocol
    /// error, a peer disconnect or an idle timeout. It is the last call
    /// for the connection; a message sent here may not reach the peer. It
    /// runs exactly once for
    /// every connection `on_open` ran for, with one exception: a
    /// connection that is still open when the server stops is not torn
    /// down and gets no `on_close`.
    fn on_close(&self, ws: &mut AsyncWebSocket<'_>) {
        let _ = ws;
    }
}

/// [`App::websocket_async`]: a message closure as a handler.
struct MessageOnly<F>(F);

impl<F> AsyncWsHandler for MessageOnly<F>
where
    F: Fn(&mut AsyncWebSocket<'_>, Message) + Send + Sync + 'static,
{
    fn on_message(&self, ws: &mut AsyncWebSocket<'_>, message: Message) {
        (self.0)(ws, message);
    }
}

/// What CWIST holds as the route's `user_data`: a thin pointer to the
/// boxed handler.
type AsyncCtx = Box<dyn AsyncWsHandler>;

/// Runs one handler callback for `ws`; a panic closes the connection.
///
/// # Safety
/// `user_data` is the live `AsyncCtx` of the route and `ws` is NULL or the
/// connection this callback was invoked for.
unsafe fn with_conn(
    ws: *mut sys::cwist_websocket_async,
    user_data: *mut c_void,
    call: impl FnOnce(&dyn AsyncWsHandler, &mut AsyncWebSocket<'_>),
) {
    let Some(ws) = NonNull::new(ws) else {
        return;
    };
    let ran = catch_leak(|| {
        // SAFETY: guaranteed by the caller.
        let handler = unsafe { &*user_data.cast::<AsyncCtx>() };
        let mut conn = AsyncWebSocket {
            raw: ws,
            _conn: PhantomData,
        };
        call(&**handler, &mut conn);
    });
    if !ran {
        // SAFETY: ws is live for this call; closing is idempotent.
        unsafe { sys::cwist_websocket_async_close(ws.as_ptr()) };
    }
}

unsafe extern "C" fn on_open_tramp(ws: *mut sys::cwist_websocket_async, user_data: *mut c_void) {
    // SAFETY: user_data is the AsyncCtx registered with the route, which
    // the app releases only after the server has stopped; ws is live.
    unsafe { with_conn(ws, user_data, |handler, conn| handler.on_open(conn)) };
}

unsafe extern "C" fn on_close_tramp(ws: *mut sys::cwist_websocket_async, user_data: *mut c_void) {
    // SAFETY: as in on_open_tramp; ws is valid until this returns.
    unsafe { with_conn(ws, user_data, |handler, conn| handler.on_close(conn)) };
}

unsafe extern "C" fn drop_async_ctx(user_data: *mut c_void) {
    catch_leak(|| {
        // SAFETY: user_data came from Box::into_raw in
        // App::websocket_async_handler; CWIST runs the hook exactly once.
        drop(unsafe { Box::from_raw(user_data.cast::<AsyncCtx>()) });
    });
}

/// Copies a text or binary message out of `frame` and releases the frame.
/// `None` for NULL and for other frame kinds.
///
/// # Safety
/// `frame` is NULL or a frame the caller owns; it is not used afterwards.
unsafe fn take_frame(frame: *mut sys::cwist_ws_frame) -> Option<Message> {
    NonNull::new(frame).and_then(|frame| {
        // SAFETY: CWIST passes a valid frame this callback owns.
        let f = unsafe { frame.as_ref() };
        let data = if f.payload.is_null() || f.payload_len == 0 {
            Vec::new()
        } else {
            // SAFETY: payload holds payload_len bytes while the frame lives.
            unsafe { std::slice::from_raw_parts(f.payload, f.payload_len) }.to_vec()
        };
        let opcode = f.opcode;
        // SAFETY: released exactly once, here.
        unsafe { sys::cwist_websocket_frame_destroy(frame.as_ptr()) };
        match opcode {
            sys::CWIST_WS_FRAME_TEXT => Some(match String::from_utf8(data) {
                Ok(text) => Message::Text(text),
                Err(e) => Message::Binary(e.into_bytes()),
            }),
            sys::CWIST_WS_FRAME_BINARY => Some(Message::Binary(data)),
            _ => None,
        }
    })
}

unsafe extern "C" fn on_message_tramp(
    ws: *mut sys::cwist_websocket_async,
    frame: *mut sys::cwist_ws_frame,
    user_data: *mut c_void,
) {
    // SAFETY: frame is the frame this callback owns.
    let message = unsafe { take_frame(frame) };
    let Some(message) = message else {
        return;
    };
    // SAFETY: as in on_open_tramp.
    unsafe {
        with_conn(ws, user_data, |handler, conn| {
            handler.on_message(conn, message)
        })
    };
}

/// A message callback given as a plain function
/// ([`App::websocket_async_fn`]).
pub type AsyncWsMessageFn = fn(&mut AsyncWebSocket<'_>, Message);

unsafe extern "C" fn on_message_fn_tramp(
    ws: *mut sys::cwist_websocket_async,
    frame: *mut sys::cwist_ws_frame,
    user_data: *mut c_void,
) {
    // SAFETY: frame is the frame this callback owns.
    let Some(message) = (unsafe { take_frame(frame) }) else {
        return;
    };
    let Some(ws) = NonNull::new(ws) else {
        return;
    };
    // SAFETY: user_data is the function pointer App::websocket_async_fn
    // stored, and function and data pointers have the same size and
    // representation on every platform CWIST supports.
    let f = unsafe { std::mem::transmute::<*mut c_void, AsyncWsMessageFn>(user_data) };
    let ran = catch_leak(|| {
        let mut conn = AsyncWebSocket {
            raw: ws,
            _conn: PhantomData,
        };
        f(&mut conn, message);
    });
    if !ran {
        // SAFETY: ws is live for this call.
        unsafe { sys::cwist_websocket_async_close(ws.as_ptr()) };
    }
}

impl App {
    /// [`App::websocket_async`] for a plain function: nothing is
    /// allocated and nothing has to be released. The C registration
    /// returns nothing, so a failed one (out of memory) is not reported.
    pub fn websocket_async_fn(
        &mut self,
        path: &str,
        on_message: AsyncWsMessageFn,
    ) -> Result<(), Error> {
        let c_path = cstr(path, "WebSocket path")?;
        // SAFETY: the app is live; the path is copied; the context is the
        // function pointer itself, valid for the life of the program.
        unsafe {
            sys::cwist_app_ws_async(
                self.raw.as_ptr(),
                c_path.as_ptr(),
                Some(on_message_fn_tramp),
                on_message as *mut c_void,
            )
        };
        Ok(())
    }

    /// Registers a callback-shaped WebSocket route with a message
    /// callback only; see [`App::websocket_async_handler`], which this
    /// calls, for the rules.
    pub fn websocket_async<F>(&mut self, path: &str, on_message: F) -> Result<(), Error>
    where
        F: Fn(&mut AsyncWebSocket<'_>, Message) + Send + Sync + 'static,
    {
        self.websocket_async_handler(path, MessageOnly(on_message))
    }

    /// Registers a callback-shaped WebSocket route with open, message and
    /// close callbacks.
    ///
    /// The callbacks run on reactor threads and must not block.
    /// [`App::listen`] always serves on the reactor; under
    /// [`App::listen_forking`] with `CWIST_C1M_MODE=0` (the thread-pool
    /// server) the route answers 501, and [`App::websocket`] is the form
    /// to use.
    ///
    /// A connection is only reachable inside its callbacks; tell
    /// connections apart with [`AsyncWebSocket::id`]. A panic in a
    /// callback closes that connection.
    ///
    /// The app owns the handler and drops it exactly once: when the app
    /// is dropped, when the same path is registered again as a GET or
    /// WebSocket route, or before this returns an error.
    pub fn websocket_async_handler<H>(&mut self, path: &str, handler: H) -> Result<(), Error>
    where
        H: AsyncWsHandler,
    {
        let c_path = cstr(path, "WebSocket path")?;
        let ctx: *mut AsyncCtx = Box::into_raw(Box::new(Box::new(handler)));
        // SAFETY: the app is live; the path is copied; the app owns ctx
        // from this call on and runs drop_async_ctx exactly once (right
        // away on failure). Registration needs `&mut App`, so no server
        // is running on this app and no callback can still use a context
        // this call replaces.
        let err = unsafe {
            sys::cwist_app_ws_async_ex(
                self.raw.as_ptr(),
                c_path.as_ptr(),
                Some(on_open_tramp),
                Some(on_message_tramp),
                Some(on_close_tramp),
                ctx.cast(),
                Some(drop_async_ctx),
            )
        };
        if crate::http::consume(err) {
            Ok(())
        } else {
            Err(Error::Route {
                path: path.to_owned(),
            })
        }
    }
}
