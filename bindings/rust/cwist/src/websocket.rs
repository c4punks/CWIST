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
/// ([`App::websocket_async`]), borrowed for one callback on the reactor
/// thread. Sends never block.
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

    /// The upgrade request (no body), valid for the connection's life.
    pub fn request(&self) -> Option<Request<'_>> {
        // SAFETY: the connection is live for the callback; CWIST keeps the
        // copy until the connection is torn down, after this borrow.
        let raw = unsafe { sys::cwist_websocket_async_request(self.raw.as_ptr()) };
        NonNull::new(raw.cast_mut()).map(|raw| unsafe { Request::from_raw(raw) })
    }
}

type OnMessage = dyn Fn(&mut AsyncWebSocket<'_>, Message) + Send + Sync + 'static;

/// Keeps one `websocket_async` closure alive in `App::keep`; `user_data`
/// points at the inner box.
struct AsyncCtx(Box<Box<OnMessage>>);

unsafe extern "C" fn on_message_tramp(
    ws: *mut sys::cwist_websocket_async,
    frame: *mut sys::cwist_ws_frame,
    user_data: *mut c_void,
) {
    // The callback owns the frame: copy it out and release it first, so no
    // path below can leak it.
    let message = NonNull::new(frame).and_then(|frame| {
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
    });
    let (Some(ws), Some(message)) = (NonNull::new(ws), message) else {
        return;
    };
    let ran = catch_leak(|| {
        // SAFETY: user_data is the boxed closure the owning App keeps until
        // after cwist_app_destroy; ws is live for this call.
        let handler = unsafe { &*user_data.cast::<Box<OnMessage>>() };
        let mut conn = AsyncWebSocket {
            raw: ws,
            _conn: PhantomData,
        };
        handler(&mut conn, message);
    });
    if !ran {
        // A panicking handler closes its connection.
        // SAFETY: ws is live for this call.
        unsafe { sys::cwist_websocket_async_close(ws.as_ptr()) };
    }
}

impl App {
    /// Registers a callback-shaped WebSocket route (`cwist_app_ws_async`).
    ///
    /// `on_message` runs on the reactor thread once per complete text or
    /// binary message and must not block. [`App::listen`] always serves on
    /// the reactor; under [`App::listen_forking`] with `CWIST_C1M_MODE=0`
    /// (the thread-pool server) the route answers 501, and
    /// [`App::websocket`] is the form to use.
    ///
    /// The connection is only reachable inside the callback: CWIST does not
    /// report when it closes, so no handle outlives a call. A panic in the
    /// callback closes that connection. The app keeps the closure until it
    /// is dropped. The C registration returns nothing, so a failed one
    /// (out of memory) is not reported.
    pub fn websocket_async<F>(&mut self, path: &str, on_message: F) -> Result<(), Error>
    where
        F: Fn(&mut AsyncWebSocket<'_>, Message) + Send + Sync + 'static,
    {
        let c_path = cstr(path, "WebSocket path")?;
        let ctx = AsyncCtx(Box::new(Box::new(on_message)));
        let user_data = (&*ctx.0 as *const Box<OnMessage>)
            .cast_mut()
            .cast::<c_void>();
        self.keep.push(Box::new(ctx));
        // SAFETY: the app is live; the path is copied; user_data points
        // into a box `keep` holds until after cwist_app_destroy.
        unsafe {
            sys::cwist_app_ws_async(
                self.raw.as_ptr(),
                c_path.as_ptr(),
                Some(on_message_tramp),
                user_data,
            )
        };
        Ok(())
    }
}
