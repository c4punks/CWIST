//! LiveMsg: a small message runtime over WebSocket or WebRTC data
//! channels (experimental in CWIST). One peer is one WebSocket connection
//! or one data channel; every callback runs on the transport's reactor
//! thread.

use crate::support::{catch_leak, cstr, opt_cstr, take_cwist_str, CBuf};
use crate::Error;
use cwist_sys as sys;
use std::ffi::{c_void, CStr, CString};
use std::marker::PhantomData;
use std::os::raw::{c_char, c_int};
use std::ptr::{self, NonNull};
use std::sync::atomic::{AtomicBool, Ordering};

/// How messages are framed and checked.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LiveCodec {
    /// Opaque bytes; replies are sent as binary messages.
    Raw,
    /// Every incoming message must be JSON (anything else closes the
    /// WebSocket with 1007); replies are sent as text messages.
    Json,
}

/// One incoming message.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LiveMessage<'m> {
    /// The message bytes ([`LiveCodec::Raw`]).
    Raw(&'m [u8]),
    /// The message as compact JSON text ([`LiveCodec::Json`]); CWIST has
    /// already parsed and validated it.
    Json(&'m str),
}

/// The reply to one message.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum LiveReply {
    /// Bytes sent as they are.
    Raw(Vec<u8>),
    /// JSON text; it is parsed and sent in compact form. Invalid JSON
    /// sends nothing.
    Json(String),
}

/// Why a message could not be queued for a peer.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LiveSendError {
    /// The peer's send queue is full (4 MiB); try again later.
    Backpressure,
    /// The message exceeds 256 KiB.
    TooLarge,
    /// The JSON text is not valid JSON.
    InvalidJson,
    /// The transport refused the message (closed connection, I/O error).
    Failed,
}

impl std::fmt::Display for LiveSendError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(match self {
            LiveSendError::Backpressure => "the peer's send queue is full",
            LiveSendError::TooLarge => "the message exceeds the 256 KiB limit",
            LiveSendError::InvalidJson => "the message is not valid JSON",
            LiveSendError::Failed => "the transport refused the message",
        })
    }
}

impl std::error::Error for LiveSendError {}

fn send_result(rc: c_int) -> Result<(), LiveSendError> {
    const EAGAIN: c_int = 11;
    const EMSGSIZE_LINUX: c_int = 90;
    const EMSGSIZE_BSD: c_int = 40;
    const EAGAIN_BSD: c_int = 35;
    match -rc {
        0 => Ok(()),
        EAGAIN | EAGAIN_BSD => Err(LiveSendError::Backpressure),
        EMSGSIZE_LINUX | EMSGSIZE_BSD => Err(LiveSendError::TooLarge),
        _ => Err(LiveSendError::Failed),
    }
}

/// An owned cJSON tree parsed from text.
struct Json(NonNull<sys::cJSON>);

impl Json {
    fn parse(text: &str) -> Option<Json> {
        let text = CString::new(text).ok()?;
        // SAFETY: a valid C string; NULL means invalid JSON.
        NonNull::new(unsafe { sys::cJSON_Parse(text.as_ptr()) }).map(Json)
    }
}

impl Drop for Json {
    fn drop(&mut self) {
        // SAFETY: the tree is live and owned by this value.
        unsafe { sys::cJSON_Delete(self.0.as_ptr()) };
    }
}

/// A connected peer, borrowed for one callback on the reactor thread.
pub struct LivePeer<'c> {
    raw: NonNull<sys::cwist_livemsg_peer>,
    _peer: PhantomData<&'c sys::cwist_livemsg_peer>,
}

impl LivePeer<'_> {
    fn new(raw: NonNull<sys::cwist_livemsg_peer>) -> Self {
        LivePeer {
            raw,
            _peer: PhantomData,
        }
    }

    /// An identity for this peer, stable from its connect callback to its
    /// disconnect callback, for keying application state.
    pub fn id(&self) -> usize {
        self.raw.as_ptr() as usize
    }

    /// Queues a message for this peer without blocking: binary under
    /// [`LiveCodec::Raw`], text under [`LiveCodec::Json`].
    pub fn send_raw(&self, data: &[u8]) -> Result<(), LiveSendError> {
        // SAFETY: the peer is live for the callback; data is copied into
        // the transport's queue during the call.
        send_result(unsafe {
            sys::cwist_livemsg_send_raw(self.raw.as_ptr(), data.as_ptr().cast(), data.len())
        })
    }

    /// Queues JSON text for this peer, in compact form.
    pub fn send_json(&self, json: &str) -> Result<(), LiveSendError> {
        let tree = Json::parse(json).ok_or(LiveSendError::InvalidJson)?;
        // SAFETY: the peer is live for the callback; the tree is borrowed.
        send_result(unsafe { sys::cwist_livemsg_send_json(self.raw.as_ptr(), tree.0.as_ptr()) })
    }

    /// Calls `visit` for every peer connected to the same runtime, this
    /// one included; the way to broadcast.
    pub fn for_each_peer(&self, mut visit: impl FnMut(&LivePeer<'_>)) {
        unsafe extern "C" fn tramp(peer: *mut sys::cwist_livemsg_peer, arg: *mut c_void) {
            let Some(peer) = NonNull::new(peer) else {
                return;
            };
            catch_leak(|| {
                // SAFETY: arg is the visitor reference for_each_peer
                // passed, live for the whole iteration.
                let visit = unsafe { &mut *arg.cast::<&mut dyn FnMut(&LivePeer<'_>)>() };
                visit(&LivePeer::new(peer));
            });
        }
        let mut visit: &mut dyn FnMut(&LivePeer<'_>) = &mut visit;
        // SAFETY: the peer is live, so its runtime is; this runs on the
        // transport's reactor thread, where the peer list is stable.
        unsafe {
            let ctx = sys::cwist_livemsg_peer_ctx(self.raw.as_ptr());
            sys::cwist_livemsg_foreach_peer(
                ctx,
                Some(tramp),
                (&mut visit as *mut &mut dyn FnMut(&LivePeer<'_>)).cast(),
            );
        }
    }
}

type OnMessage =
    dyn Fn(&LivePeer<'_>, LiveMessage<'_>) -> Option<LiveReply> + Send + Sync + 'static;
type OnConnect = dyn Fn(&LivePeer<'_>) + Send + Sync + 'static;
type OnDisconnect = dyn Fn(usize) + Send + Sync + 'static;

struct Handlers {
    /// Whether the runtime uses the JSON codec (then `msg` is a cJSON tree).
    json: bool,
    on_message: Box<OnMessage>,
    on_connect: Option<Box<OnConnect>>,
    on_disconnect: Option<Box<OnDisconnect>>,
}

/// A reply parked in the message arena between `process` and `respond`.
#[repr(C)]
#[derive(Clone, Copy)]
struct Parked {
    json: bool,
    len: usize,
}

unsafe extern "C" fn process_tramp(
    peer: *mut sys::cwist_livemsg_peer,
    msg: *const c_void,
    len: usize,
    result: *mut *mut c_void,
    user_data: *mut c_void,
) -> c_int {
    let mut status = sys::CWIST_LIVEMSG_NO_REPLY as c_int;
    let Some(peer) = NonNull::new(peer) else {
        return status;
    };
    catch_leak(|| {
        // SAFETY: user_data is the Handlers its runtime keeps alive.
        let handlers = unsafe { &*user_data.cast::<Handlers>() };
        // SAFETY (the unsafe blocks below): under the JSON codec msg is a
        // live cJSON tree, else it is `len` bytes; both are valid for
        // this call.
        let is_json = handlers.json;
        let text;
        let message = if is_json {
            let printed = CBuf::new(
                unsafe { sys::cJSON_PrintUnformatted(msg.cast()) }.cast(),
                sys::cJSON_free,
            );
            let Some(printed) = printed else {
                return;
            };
            text = unsafe { CStr::from_ptr(printed.as_ptr().cast()) }
                .to_string_lossy()
                .into_owned();
            LiveMessage::Json(&text)
        } else {
            LiveMessage::Raw(unsafe { crate::support::bytes(msg.cast(), len) })
        };
        let Some(reply) = (handlers.on_message)(&LivePeer::new(peer), message) else {
            return;
        };
        let (json, bytes) = match reply {
            LiveReply::Raw(bytes) => (false, bytes),
            LiveReply::Json(text) => (true, text.into_bytes()),
        };
        // Park the reply in the message arena: it lives until respond
        // returns and is released with the arena on every path.
        let header = std::mem::size_of::<Parked>();
        let Some(total) = header.checked_add(bytes.len()) else {
            return;
        };
        // SAFETY: the peer is inside its message callback, where the arena
        // exists; NULL (reply too large for it) drops the reply.
        let slot = unsafe { sys::cwist_livemsg_alloc(peer.as_ptr(), total) };
        if slot.is_null() {
            return;
        }
        // SAFETY: slot holds header + bytes.len() bytes.
        unsafe {
            slot.cast::<Parked>().write_unaligned(Parked {
                json,
                len: bytes.len(),
            });
            ptr::copy_nonoverlapping(bytes.as_ptr(), slot.cast::<u8>().add(header), bytes.len());
            *result = slot;
        }
        status = sys::CWIST_LIVEMSG_OK as c_int;
    });
    status
}

unsafe extern "C" fn respond_tramp(
    _peer: *mut sys::cwist_livemsg_peer,
    result: *mut c_void,
    reply: *mut sys::cwist_livemsg_reply,
    _user_data: *mut c_void,
) -> c_int {
    if result.is_null() {
        return sys::CWIST_LIVEMSG_NO_REPLY as c_int;
    }
    // SAFETY: result is the slot process_tramp filled, valid until this
    // returns.
    let (parked, data) = unsafe {
        let parked = result.cast::<Parked>().read_unaligned();
        let data = result.cast::<u8>().add(std::mem::size_of::<Parked>());
        (parked, std::slice::from_raw_parts(data, parked.len))
    };
    let rc = if parked.json {
        match std::str::from_utf8(data).ok().and_then(Json::parse) {
            // SAFETY: reply is the live reply buffer of this call; the
            // tree is borrowed.
            Some(tree) => unsafe { sys::cwist_livemsg_reply_set_json(reply, tree.0.as_ptr()) },
            None => return sys::CWIST_LIVEMSG_NO_REPLY as c_int,
        }
    } else {
        // SAFETY: as above; the bytes are copied.
        unsafe { sys::cwist_livemsg_reply_write(reply, data.as_ptr().cast(), data.len()) }
    };
    if rc == 0 {
        sys::CWIST_LIVEMSG_OK as c_int
    } else {
        sys::CWIST_LIVEMSG_NO_REPLY as c_int
    }
}

unsafe extern "C" fn connect_tramp(peer: *mut sys::cwist_livemsg_peer, user_data: *mut c_void) {
    let Some(peer) = NonNull::new(peer) else {
        return;
    };
    catch_leak(|| {
        // SAFETY: user_data is the Handlers its runtime keeps alive; the
        // peer is live for the call.
        let handlers = unsafe { &*user_data.cast::<Handlers>() };
        if let Some(f) = &handlers.on_connect {
            f(&LivePeer::new(peer));
        }
    });
}

unsafe extern "C" fn disconnect_tramp(peer: *mut sys::cwist_livemsg_peer, user_data: *mut c_void) {
    catch_leak(|| {
        // SAFETY: as in connect_tramp. Only the peer's address is used:
        // its transport may already be gone.
        let handlers = unsafe { &*user_data.cast::<Handlers>() };
        if let Some(f) = &handlers.on_disconnect {
            f(peer as usize);
        }
    });
}

/// Configures a [`LiveMsg`] runtime.
pub struct LiveMsgBuilder {
    transport: u32,
    codec: LiveCodec,
    port: u16,
    udp_port: u16,
    ws_path: Option<String>,
    signaling_path: Option<Option<String>>,
    on_connect: Option<Box<OnConnect>>,
    on_disconnect: Option<Box<OnDisconnect>>,
}

impl LiveMsgBuilder {
    fn new(transport: u32, port: u16) -> LiveMsgBuilder {
        LiveMsgBuilder {
            transport,
            codec: LiveCodec::Raw,
            port,
            udp_port: 0,
            ws_path: None,
            signaling_path: None,
            on_connect: None,
            on_disconnect: None,
        }
    }

    /// The message codec (default [`LiveCodec::Raw`]).
    pub fn codec(mut self, codec: LiveCodec) -> Self {
        self.codec = codec;
        self
    }

    /// The WebSocket route (default `/`).
    pub fn ws_path(mut self, path: &str) -> Self {
        self.ws_path = Some(path.to_owned());
        self
    }

    /// The UDP port of the WebRTC transport (default 0: an ephemeral one).
    pub fn udp_port(mut self, port: u16) -> Self {
        self.udp_port = port;
        self
    }

    /// The `POST` route that answers SDP offers under the WebRTC transport
    /// (default `/signal`). `None` registers no route; pass offers to
    /// [`LiveMsg::webrtc_offer`] yourself.
    pub fn signaling_path(mut self, path: Option<&str>) -> Self {
        self.signaling_path = Some(path.map(str::to_owned));
        self
    }

    /// Called when a peer connects.
    pub fn on_connect<F>(mut self, f: F) -> Self
    where
        F: Fn(&LivePeer<'_>) + Send + Sync + 'static,
    {
        self.on_connect = Some(Box::new(f));
        self
    }

    /// Called when a peer has disconnected, with the [`LivePeer::id`] it
    /// had. The peer can no longer be sent to.
    pub fn on_disconnect<F>(mut self, f: F) -> Self
    where
        F: Fn(usize) + Send + Sync + 'static,
    {
        self.on_disconnect = Some(Box::new(f));
        self
    }

    /// Creates the runtime. `on_message` runs for every incoming message
    /// and returns the reply to send back, or `None` for no reply. A panic
    /// in it sends no reply. Fails when the transport is not built into
    /// libcwist or its resources cannot be created.
    pub fn build<F>(self, on_message: F) -> Result<LiveMsg, Error>
    where
        F: Fn(&LivePeer<'_>, LiveMessage<'_>) -> Option<LiveReply> + Send + Sync + 'static,
    {
        let ws_path = opt_cstr(self.ws_path.as_deref(), "WebSocket path")?;
        let signaling = match &self.signaling_path {
            Some(Some(path)) => Some(Some(cstr(path, "signaling path")?)),
            Some(None) => Some(None),
            None => None,
        };
        let handlers = Box::new(Handlers {
            json: self.codec == LiveCodec::Json,
            on_message: Box::new(on_message),
            on_connect: self.on_connect,
            on_disconnect: self.on_disconnect,
        });
        // SAFETY: an all-zero config is what config_init starts from.
        let mut config: sys::cwist_livemsg_config = unsafe { std::mem::zeroed() };
        // SAFETY: config is a valid, exclusively borrowed struct.
        unsafe { sys::cwist_livemsg_config_init(&mut config, self.transport) };
        config.codec = match self.codec {
            LiveCodec::Raw => sys::CWIST_LIVEMSG_CODEC_RAW,
            LiveCodec::Json => sys::CWIST_LIVEMSG_CODEC_JSON,
        };
        config.port = self.port;
        config.udp_port = self.udp_port;
        if let Some(path) = &ws_path {
            config.ws_path = path.as_ptr();
        }
        match &signaling {
            Some(Some(path)) => config.signaling_path = path.as_ptr(),
            Some(None) => config.signaling_path = ptr::null(),
            None => {}
        }
        config.process = Some(process_tramp);
        config.respond = Some(respond_tramp);
        config.on_connect = Some(connect_tramp);
        config.on_disconnect = Some(disconnect_tramp);
        config.user_data = (&*handlers as *const Handlers).cast_mut().cast();
        // SAFETY: the config is complete; CWIST copies it and both path
        // strings; user_data points at Handlers the returned value keeps
        // until after cwist_livemsg_destroy.
        NonNull::new(unsafe { sys::cwist_livemsg_create(&config) })
            .map(|raw| LiveMsg {
                raw,
                ran: AtomicBool::new(false),
                _handlers: handlers,
            })
            .ok_or(Error::Call("cwist_livemsg_create"))
    }
}

/// A LiveMsg runtime: an HTTP listener plus one message transport.
///
/// [`LiveMsg::run`] serves until a graceful shutdown
/// ([`shutdown`](crate::shutdown), SIGTERM or SIGINT). Dropping the runtime
/// stops the transport, reports the remaining peers as disconnected and
/// releases everything. `Send + Sync`, so another thread can answer SDP
/// offers while one thread runs the listener.
pub struct LiveMsg {
    raw: NonNull<sys::cwist_livemsg_ctx>,
    ran: AtomicBool,
    _handlers: Box<Handlers>,
}

// SAFETY: the context's configuration is fixed at creation; the listener
// is run by one thread (guarded by `ran` and the process-wide listen
// guard), and offer handling is documented as callable from any thread.
unsafe impl Send for LiveMsg {}
// SAFETY: as above.
unsafe impl Sync for LiveMsg {}

impl LiveMsg {
    /// A runtime whose peers are WebSocket connections, listening on
    /// `port`.
    pub fn websocket(port: u16) -> LiveMsgBuilder {
        LiveMsgBuilder::new(sys::CWIST_LIVEMSG_TRANSPORT_WS, port)
    }

    /// A runtime whose peers are WebRTC data channels; `port` is the HTTP
    /// port of the signaling route.
    pub fn webrtc(port: u16) -> LiveMsgBuilder {
        LiveMsgBuilder::new(sys::CWIST_LIVEMSG_TRANSPORT_WEBRTC, port)
    }

    /// Serves until a graceful shutdown. A runtime runs once; a second
    /// call fails. Like [`App::listen`](crate::App::listen), one server
    /// runs per process.
    pub fn run(&self) -> Result<(), Error> {
        let _guard = crate::server::ListenGuard::acquire()?;
        if self.ran.swap(true, Ordering::SeqCst) {
            return Err(Error::Call("cwist_livemsg_run"));
        }
        // SAFETY: the runtime is live; the call blocks in this thread
        // until shutdown and joins the threads it started.
        let rc = unsafe { sys::cwist_livemsg_run(self.raw.as_ptr()) };
        // SAFETY: the server has stopped and the guard is still held.
        unsafe { sys::cwist_shutdown_reset() };
        crate::support::rc(rc, "cwist_livemsg_run")
    }

    /// Answers an SDP offer under the WebRTC transport and returns the
    /// SDP answer, for applications that carry signaling themselves.
    pub fn webrtc_offer(&self, offer_sdp: &str) -> Result<String, Error> {
        let offer = cstr(offer_sdp, "SDP offer")?;
        let mut answer: *mut c_char = ptr::null_mut();
        // SAFETY: the runtime is live; `answer` receives a cwist_alloc
        // string this call then owns.
        let rc = unsafe {
            sys::cwist_livemsg_webrtc_offer(self.raw.as_ptr(), offer.as_ptr(), &mut answer)
        };
        // SAFETY: answer is NULL or a string owned here; freed exactly once.
        let answer = unsafe { take_cwist_str(answer) };
        crate::support::rc(rc, "cwist_livemsg_webrtc_offer")?;
        String::from_utf8(answer.ok_or(Error::Call("cwist_livemsg_webrtc_offer"))?)
            .map_err(|_| Error::Utf8)
    }
}

impl Drop for LiveMsg {
    fn drop(&mut self) {
        // SAFETY: the runtime is live and owned; destroy stops the
        // transport and calls the disconnect handler for remaining peers,
        // after which no callback runs and the handlers may be dropped.
        unsafe { sys::cwist_livemsg_destroy(self.raw.as_ptr()) };
    }
}
