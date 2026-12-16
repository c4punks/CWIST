//! WebRTC data channels: an ICE-lite, DTLS and SCTP server endpoint.

use crate::event_loop::EventLoop;
use crate::support::{catch_leak, cstr};
use crate::Error;
use cwist_sys as sys;
use std::cell::Cell;
use std::ffi::{c_void, CStr};
use std::marker::PhantomData;
use std::os::raw::c_char;
use std::ptr::NonNull;
use std::sync::{Arc, RwLock};

thread_local! {
    /// Depth of WebRTC callbacks running on this thread. Freeing a context
    /// from inside one of its own callbacks would join the thread it runs
    /// on, so `WebRtc::drop` checks this.
    static IN_CALLBACK: Cell<usize> = const { Cell::new(0) };
}

struct CallbackScope;

impl CallbackScope {
    fn enter() -> CallbackScope {
        IN_CALLBACK.with(|d| d.set(d.get() + 1));
        CallbackScope
    }
}

impl Drop for CallbackScope {
    fn drop(&mut self) {
        IN_CALLBACK.with(|d| d.set(d.get() - 1));
    }
}

/// Whether a data channel message is text or binary.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DataType {
    /// A binary message (an `ArrayBuffer` or `Blob` in a browser).
    Binary,
    /// A UTF-8 string message.
    Text,
}

impl DataType {
    fn to_sys(self) -> sys::cwist_webrtc_data_type {
        match self {
            DataType::Binary => sys::CWIST_WEBRTC_DATA_BINARY,
            DataType::Text => sys::CWIST_WEBRTC_DATA_STRING,
        }
    }
}

type OnMessage = dyn Fn(&RtcConn<'_>, u16, &[u8], DataType) + Send + Sync + 'static;
type OnChannel = dyn Fn(&RtcConn<'_>, u16, &str) + Send + Sync + 'static;
type OnClose = dyn Fn(&RtcConn<'_>) + Send + Sync + 'static;

/// State shared by a context and the peers retained from it.
struct Shared {
    /// `false` once the context is being freed. Retained peers take the
    /// read side around every C call, so none is in flight during the free.
    open: RwLock<bool>,
    on_message: Option<Box<OnMessage>>,
    on_channel: Option<Box<OnChannel>>,
    on_close: Option<Box<OnClose>>,
}

/// Builds a [`WebRtc`] context: handlers first, then the UDP port.
#[derive(Default)]
pub struct WebRtcBuilder {
    on_message: Option<Box<OnMessage>>,
    on_channel: Option<Box<OnChannel>>,
    on_close: Option<Box<OnClose>>,
}

impl WebRtcBuilder {
    /// Called for every data channel message with the connection, the
    /// channel id, the payload and its type.
    pub fn on_message<F>(mut self, f: F) -> Self
    where
        F: Fn(&RtcConn<'_>, u16, &[u8], DataType) + Send + Sync + 'static,
    {
        self.on_message = Some(Box::new(f));
        self
    }

    /// Called when the remote peer opens a data channel, with its id and
    /// label.
    pub fn on_channel<F>(mut self, f: F) -> Self
    where
        F: Fn(&RtcConn<'_>, u16, &str) + Send + Sync + 'static,
    {
        self.on_channel = Some(Box::new(f));
        self
    }

    /// Called once when a connection whose SCTP association came up has
    /// closed. Sends on it fail from then on.
    pub fn on_close<F>(mut self, f: F) -> Self
    where
        F: Fn(&RtcConn<'_>) + Send + Sync + 'static,
    {
        self.on_close = Some(Box::new(f));
        self
    }

    /// Binds UDP `port` (0 picks one) and runs the context on a reactor
    /// thread of its own.
    pub fn bind(self, port: u16) -> Result<WebRtc, Error> {
        // SAFETY: no preconditions; NULL means the context could not start.
        self.finish(unsafe { sys::cwist_webrtc_ctx_new(port) }, None)
    }

    /// Binds UDP `port` and runs the context on `event_loop`, without a
    /// thread of its own. The context is created on the loop's thread;
    /// this call waits for it and fails when the loop does not answer
    /// within five seconds (a callback is blocking it).
    pub fn bind_on(self, event_loop: &EventLoop, port: u16) -> Result<WebRtc, Error> {
        struct Ctx(*mut sys::cwist_webrtc_ctx);
        // SAFETY: a new context has no thread affinity until it is used.
        unsafe impl Send for Ctx {}
        struct Reactor(*mut sys::cwist_reactor_t);
        // SAFETY: only used on the run thread of the reactor it names.
        unsafe impl Send for Reactor {}
        let reactor = Reactor(event_loop.reactor());
        let created = event_loop.on_loop(move || {
            let reactor = reactor;
            // SAFETY: this is the reactor's run thread, where registering
            // the UDP socket is valid. The WebRtc value holds a handle to
            // the loop, and the loop is stopped only when no handle but
            // one is left, so the reactor keeps running until after
            // cwist_webrtc_ctx_free.
            Ctx(unsafe { sys::cwist_webrtc_ctx_new_on(reactor.0, port) })
        })?;
        self.finish(created.0, Some(event_loop.clone()))
    }

    fn finish(
        self,
        raw: *mut sys::cwist_webrtc_ctx,
        event_loop: Option<EventLoop>,
    ) -> Result<WebRtc, Error> {
        let raw = NonNull::new(raw).ok_or(Error::Call("cwist_webrtc_ctx_new"))?;
        let shared = Arc::new(Shared {
            open: RwLock::new(true),
            on_message: self.on_message,
            on_channel: self.on_channel,
            on_close: self.on_close,
        });
        let user = Arc::as_ptr(&shared).cast_mut().cast::<c_void>();
        // SAFETY: the context is live and has answered no offer yet, which
        // is when handlers may be set; `user` points at the Shared this
        // context keeps until after cwist_webrtc_ctx_free.
        unsafe {
            sys::cwist_webrtc_ctx_set_message_handler(raw.as_ptr(), Some(message_tramp), user);
            sys::cwist_webrtc_ctx_set_channel_handler(raw.as_ptr(), Some(channel_tramp), user);
            sys::cwist_webrtc_ctx_set_close_handler(raw.as_ptr(), Some(close_tramp), user);
        }
        Ok(WebRtc {
            raw,
            shared,
            _event_loop: event_loop,
        })
    }
}

/// # Safety
/// `user` is the `Shared` of a live context.
unsafe fn shared<'a>(user: *mut c_void) -> &'a Shared {
    // SAFETY: guaranteed by the caller.
    unsafe { &*user.cast::<Shared>() }
}

unsafe extern "C" fn message_tramp(
    conn: *mut sys::cwist_webrtc_conn,
    channel_id: u16,
    data: *const u8,
    len: usize,
    kind: sys::cwist_webrtc_data_type,
    user: *mut c_void,
) {
    let Some(conn) = NonNull::new(conn) else {
        return;
    };
    let _scope = CallbackScope::enter();
    catch_leak(|| {
        // SAFETY: user is this context's Shared; conn and data are valid
        // for the callback.
        let shared = unsafe { shared(user) };
        if let Some(f) = &shared.on_message {
            let data = unsafe { crate::support::bytes(data.cast(), len) };
            let kind = if kind == sys::CWIST_WEBRTC_DATA_STRING {
                DataType::Text
            } else {
                DataType::Binary
            };
            f(&RtcConn::new(conn, user), channel_id, data, kind);
        }
    });
}

unsafe extern "C" fn channel_tramp(
    conn: *mut sys::cwist_webrtc_conn,
    channel_id: u16,
    label: *const c_char,
    user: *mut c_void,
) {
    let Some(conn) = NonNull::new(conn) else {
        return;
    };
    let _scope = CallbackScope::enter();
    catch_leak(|| {
        // SAFETY: as in message_tramp; label is NULL or NUL-terminated.
        let shared = unsafe { shared(user) };
        if let Some(f) = &shared.on_channel {
            let label = if label.is_null() {
                std::borrow::Cow::Borrowed("")
            } else {
                unsafe { CStr::from_ptr(label) }.to_string_lossy()
            };
            f(&RtcConn::new(conn, user), channel_id, &label);
        }
    });
}

unsafe extern "C" fn close_tramp(conn: *mut sys::cwist_webrtc_conn, user: *mut c_void) {
    let Some(conn) = NonNull::new(conn) else {
        return;
    };
    let _scope = CallbackScope::enter();
    catch_leak(|| {
        // SAFETY: as in message_tramp.
        let shared = unsafe { shared(user) };
        if let Some(f) = &shared.on_close {
            f(&RtcConn::new(conn, user));
        }
    });
}

/// A WebRTC data channel server context.
///
/// Signaling is the application's: pass the browser's SDP offer to
/// [`WebRtc::handle_offer`] and return the answer. Handlers run on the
/// context's reactor thread. Dropping the context closes every connection
/// and waits for the teardown; dropped from one of its own handlers or
/// on an [`EventLoop`] thread, where that wait could never end, it is
/// left running instead.
///
/// A context belongs to the process that created it; a forked child needs
/// its own. `Send + Sync`.
pub struct WebRtc {
    raw: NonNull<sys::cwist_webrtc_ctx>,
    shared: Arc<Shared>,
    _event_loop: Option<EventLoop>,
}

// SAFETY: CWIST documents offer handling and the free as callable from any
// thread; the accessors read fields fixed at creation or atomics.
unsafe impl Send for WebRtc {}
// SAFETY: as above.
unsafe impl Sync for WebRtc {}

impl WebRtc {
    /// Starts building a context.
    pub fn builder() -> WebRtcBuilder {
        WebRtcBuilder::default()
    }

    /// The UDP port the context is bound to.
    pub fn port(&self) -> u16 {
        // SAFETY: the context is live.
        unsafe { sys::cwist_webrtc_ctx_port(self.raw.as_ptr()) }
    }

    /// The local certificate fingerprint (SHA-256, colon-separated hex).
    pub fn fingerprint(&self) -> &str {
        // SAFETY: the context is live and owns the string for its life.
        let p = unsafe { sys::cwist_webrtc_ctx_fingerprint(self.raw.as_ptr()) };
        if p.is_null() {
            return "";
        }
        // SAFETY: a NUL-terminated string owned by the context.
        unsafe { CStr::from_ptr(p) }.to_str().unwrap_or("")
    }

    /// Number of connections whose SCTP association is up.
    pub fn connection_count(&self) -> usize {
        // SAFETY: the context is live.
        usize::try_from(unsafe { sys::cwist_webrtc_ctx_connection_count(self.raw.as_ptr()) })
            .unwrap_or(0)
    }

    /// Answers a browser SDP offer (ICE-lite, `setup:passive`) and returns
    /// the SDP answer. The connection then completes on the reactor
    /// thread; an answered offer whose peer never shows up is dropped
    /// after 30 seconds.
    pub fn handle_offer(&self, offer: &str) -> Result<String, Error> {
        let offer = cstr(offer, "SDP offer")?;
        let mut answer = vec![0 as c_char; 8192];
        // SAFETY: the context is live; the answer buffer holds the stated
        // number of bytes and CWIST NUL-terminates within it.
        let rc = unsafe {
            sys::cwist_webrtc_handle_offer(
                self.raw.as_ptr(),
                offer.as_ptr(),
                answer.as_mut_ptr(),
                answer.len(),
            )
        };
        crate::support::rc(rc, "cwist_webrtc_handle_offer")?;
        // Guarantee termination whatever C wrote.
        if let Some(last) = answer.last_mut() {
            *last = 0;
        }
        // SAFETY: the buffer is NUL-terminated.
        Ok(unsafe { CStr::from_ptr(answer.as_ptr()) }
            .to_string_lossy()
            .into_owned())
    }
}

impl Drop for WebRtc {
    fn drop(&mut self) {
        if IN_CALLBACK.with(Cell::get) > 0 || crate::event_loop::on_any_loop_thread() {
            // Dropped from inside a WebRTC callback or on an event loop
            // thread: the free would wait for the thread it is running
            // on. Leave the context running (and its handler state alive)
            // instead, and with it the loop it runs on.
            if let Some(event_loop) = &self._event_loop {
                event_loop.keep_forever();
            }
            std::mem::forget(self.shared.clone());
            return;
        }
        // Stop retained peers from entering C, and wait out any call that
        // is already in flight.
        *self.shared.open.write().unwrap_or_else(|p| p.into_inner()) = false;
        // SAFETY: the context is live and owned; the free closes every
        // connection, runs the close handlers on the reactor thread and
        // returns when no callback can run any more.
        unsafe { sys::cwist_webrtc_ctx_free(self.raw.as_ptr()) };
    }
}

/// A connection, borrowed for one callback on the reactor thread.
pub struct RtcConn<'c> {
    raw: NonNull<sys::cwist_webrtc_conn>,
    user: *mut c_void,
    _conn: PhantomData<&'c sys::cwist_webrtc_conn>,
}

impl RtcConn<'_> {
    fn new(raw: NonNull<sys::cwist_webrtc_conn>, user: *mut c_void) -> Self {
        RtcConn {
            raw,
            user,
            _conn: PhantomData,
        }
    }

    /// Sends a message on data channel `channel_id`. It is queued when
    /// SCTP is not ready or its buffer is full. Fails when the connection
    /// is closed, the message exceeds 262144 bytes or 4 MiB are queued.
    pub fn send(&self, channel_id: u16, data: &[u8], kind: DataType) -> Result<(), Error> {
        // SAFETY: the connection is valid for the callback; data is copied
        // or sent during the call.
        send_raw(self.raw, channel_id, data, kind)
    }

    /// Bytes accepted by `send` and not yet handed to SCTP.
    pub fn buffered_amount(&self) -> usize {
        // SAFETY: the connection is valid for the callback.
        unsafe { sys::cwist_webrtc_conn_buffered_amount(self.raw.as_ptr()) }
    }

    /// Closes the connection after the current callback round; the close
    /// handler runs afterwards.
    pub fn close(&self) {
        // SAFETY: the connection is valid for the callback.
        unsafe { sys::cwist_webrtc_conn_close(self.raw.as_ptr()) };
    }

    /// A stable identity for this connection while it exists, for keying
    /// application state.
    pub fn id(&self) -> usize {
        self.raw.as_ptr() as usize
    }

    /// Takes a reference, so the connection can be used after the callback
    /// and from other threads.
    pub fn retain(&self) -> RtcPeer {
        // SAFETY: the connection is valid for the callback; the reference
        // is dropped by RtcPeer. `user` is the context's Shared, alive
        // while callbacks run; the Arc count is raised for the new owner.
        unsafe {
            sys::cwist_webrtc_conn_retain(self.raw.as_ptr());
            Arc::increment_strong_count(self.user.cast::<Shared>());
            RtcPeer {
                raw: self.raw,
                shared: Arc::from_raw(self.user.cast::<Shared>()),
            }
        }
    }
}

fn send_raw(
    conn: NonNull<sys::cwist_webrtc_conn>,
    channel_id: u16,
    data: &[u8],
    kind: DataType,
) -> Result<(), Error> {
    // SAFETY: callers hold a valid connection (callback borrow or retained
    // reference); data is read during the call.
    let rc = unsafe {
        sys::cwist_webrtc_conn_send(
            conn.as_ptr(),
            channel_id,
            data.as_ptr(),
            data.len(),
            kind.to_sys(),
        )
    };
    crate::support::rc(rc, "cwist_webrtc_conn_send")
}

/// A retained connection ([`RtcConn::retain`]): usable from any thread
/// until dropped. After the connection or its context has closed, sends
/// fail. `Send + Sync`.
pub struct RtcPeer {
    raw: NonNull<sys::cwist_webrtc_conn>,
    shared: Arc<Shared>,
}

// SAFETY: CWIST documents send and close as callable from any thread on a
// retained connection, and the reference count is atomic.
unsafe impl Send for RtcPeer {}
// SAFETY: as above.
unsafe impl Sync for RtcPeer {}

impl RtcPeer {
    /// Sends a message; see [`RtcConn::send`].
    pub fn send(&self, channel_id: u16, data: &[u8], kind: DataType) -> Result<(), Error> {
        let open = self.shared.open.read().unwrap_or_else(|p| p.into_inner());
        if !*open {
            return Err(Error::Call("cwist_webrtc_conn_send"));
        }
        send_raw(self.raw, channel_id, data, kind)
    }

    /// Bytes accepted by `send` and not yet handed to SCTP.
    pub fn buffered_amount(&self) -> usize {
        // SAFETY: the retained reference keeps the connection memory
        // valid; this reads one atomic.
        unsafe { sys::cwist_webrtc_conn_buffered_amount(self.raw.as_ptr()) }
    }

    /// Closes the connection; the close handler runs on the reactor
    /// thread. Does nothing once the context is gone.
    pub fn close(&self) {
        let open = self.shared.open.read().unwrap_or_else(|p| p.into_inner());
        if *open {
            // SAFETY: the context is alive (the read guard holds off its
            // free) and the reference keeps the connection valid.
            unsafe { sys::cwist_webrtc_conn_close(self.raw.as_ptr()) };
        }
    }

    /// The identity [`RtcConn::id`] reported for this connection.
    pub fn id(&self) -> usize {
        self.raw.as_ptr() as usize
    }
}

impl Clone for RtcPeer {
    fn clone(&self) -> RtcPeer {
        // SAFETY: this reference keeps the connection valid; the new one
        // is dropped by the clone.
        unsafe { sys::cwist_webrtc_conn_retain(self.raw.as_ptr()) };
        RtcPeer {
            raw: self.raw,
            shared: self.shared.clone(),
        }
    }
}

impl Drop for RtcPeer {
    fn drop(&mut self) {
        // SAFETY: drops the reference this value took; CWIST frees the
        // connection memory with the last one, also after the context was
        // freed.
        unsafe { sys::cwist_webrtc_conn_release(self.raw.as_ptr()) };
    }
}
