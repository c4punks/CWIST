//! Server-Sent Events: buffered events in a response body, and live
//! streams that own the connection.

use crate::support::{check, cstr, opt_cstr, opt_ptr};
use crate::{Error, Request, Response};
use cwist_sys as sys;
use std::ffi::CString;
use std::os::raw::c_int;
use std::ptr::NonNull;

/// One SSE event. Fields left `None` are omitted from the frame.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct SseEvent<'a> {
    /// `event:` field (the event type).
    pub event: Option<&'a str>,
    /// `id:` field.
    pub id: Option<&'a str>,
    /// `retry:` field in milliseconds.
    pub retry_ms: Option<u32>,
    /// `data:` payload; a multi-line payload becomes several `data:` lines.
    pub data: Option<&'a str>,
}

impl<'a> SseEvent<'a> {
    /// An unnamed event carrying `data`.
    pub fn data(data: &'a str) -> SseEvent<'a> {
        SseEvent {
            data: Some(data),
            ..SseEvent::default()
        }
    }

    /// A named event carrying `data`.
    pub fn named(event: &'a str, data: &'a str) -> SseEvent<'a> {
        SseEvent {
            event: Some(event),
            data: Some(data),
            ..SseEvent::default()
        }
    }

    fn to_raw(&self) -> Result<RawEvent, Error> {
        let event = opt_cstr(self.event, "SSE event name")?;
        let id = opt_cstr(self.id, "SSE event id")?;
        let data = opt_cstr(self.data, "SSE data")?;
        let retry_ms = match self.retry_ms {
            Some(ms) => c_int::try_from(ms).map_err(|_| Error::Call("SSE retry"))?,
            None => -1,
        };
        Ok(RawEvent {
            raw: sys::cwist_sse_event_t {
                event: opt_ptr(&event),
                id: opt_ptr(&id),
                retry_ms,
                data: opt_ptr(&data),
            },
            _strings: [event, id, data],
        })
    }
}

/// The C view of an [`SseEvent`], with the strings it points into.
struct RawEvent {
    raw: sys::cwist_sse_event_t,
    _strings: [Option<CString>; 3],
}

impl Response<'_> {
    /// Prepares the response for buffered SSE: sets the event-stream
    /// `Content-Type`, `Cache-Control: no-cache` and keep-alive. Events
    /// added afterwards are sent when the handler returns.
    pub fn sse_init(&mut self) -> Result<(), Error> {
        let res = self.live()?;
        // SAFETY: the response is live.
        check(
            unsafe { sys::cwist_sse_response_init(res) },
            "cwist_sse_response_init",
        )
    }

    /// Appends one event to the body (`cwist_sse_response_write`).
    pub fn sse_event(&mut self, event: &SseEvent<'_>) -> Result<(), Error> {
        let event = event.to_raw()?;
        let res = self.live()?;
        // SAFETY: the response is live; the event's strings are valid for
        // the call and copied into the body.
        check(
            unsafe { sys::cwist_sse_response_write(res, &event.raw) },
            "cwist_sse_response_write",
        )
    }

    /// Appends one event given field by field (`cwist_sse_response_event`).
    pub fn sse_send(
        &mut self,
        event: Option<&str>,
        id: Option<&str>,
        retry_ms: Option<u32>,
        data: &str,
    ) -> Result<(), Error> {
        let e = SseEvent {
            event,
            id,
            retry_ms,
            data: Some(data),
        }
        .to_raw()?;
        let res = self.live()?;
        // SAFETY: as in sse_event.
        check(
            unsafe {
                sys::cwist_sse_response_event(
                    res,
                    e.raw.event,
                    e.raw.id,
                    e.raw.retry_ms,
                    e.raw.data,
                )
            },
            "cwist_sse_response_event",
        )
    }

    /// Appends a comment line (`: text`), which clients ignore; useful as a
    /// keep-alive.
    pub fn sse_comment(&mut self, comment: &str) -> Result<(), Error> {
        let comment = cstr(comment, "SSE comment")?;
        let res = self.live()?;
        // SAFETY: the response is live; the comment is copied.
        check(
            unsafe { sys::cwist_sse_response_comment(res, comment.as_ptr()) },
            "cwist_sse_response_comment",
        )
    }
}

/// A live SSE stream that owns the client connection.
///
/// [`SseStream::open`] sends the response head at once and takes the socket
/// from the server, so the stream can be moved to another thread and outlive
/// the handler. Dropping it closes the socket.
///
/// `Send + Sync`: CWIST serializes writers with a mutex inside the stream.
pub struct SseStream {
    raw: NonNull<sys::cwist_sse_stream_t>,
}

// SAFETY: the C stream guards its socket with its own mutex and an atomic
// closed flag; close (Drop) needs exclusive ownership, which Rust enforces.
unsafe impl Send for SseStream {}
// SAFETY: as above; every `&self` method takes the stream mutex in C.
unsafe impl Sync for SseStream {}

impl SseStream {
    /// Turns the current request into an SSE stream. Cleartext HTTP/1.x
    /// only: `None` over HTTPS, HTTP/2 and HTTP/3, inside
    /// [`App::dispatch`](crate::App::dispatch), when the request was already
    /// upgraded, or when the head could not be sent. After a successful
    /// call the handler's response is not sent. For a `HEAD` request the
    /// stream is returned already closed, so every send fails.
    pub fn open(req: &Request<'_>) -> Option<SseStream> {
        // SAFETY: the request is the live one of the running handler call;
        // CWIST marks it upgraded and moves the socket into the stream.
        NonNull::new(unsafe { sys::cwist_sse_stream_open(req.raw().as_ptr()) })
            .map(|raw| SseStream { raw })
    }

    /// Sends one event (`cwist_sse_stream_write`). Fails once the peer is
    /// gone; the stream stays closed from then on.
    pub fn send(&self, event: &SseEvent<'_>) -> Result<(), Error> {
        let event = event.to_raw()?;
        // SAFETY: the stream is live; the strings are valid for the call.
        check(
            unsafe { sys::cwist_sse_stream_write(self.raw.as_ptr(), &event.raw) },
            "cwist_sse_stream_write",
        )
    }

    /// Sends one event given field by field (`cwist_sse_stream_send`).
    pub fn send_fields(
        &self,
        event: Option<&str>,
        id: Option<&str>,
        retry_ms: Option<u32>,
        data: &str,
    ) -> Result<(), Error> {
        let e = SseEvent {
            event,
            id,
            retry_ms,
            data: Some(data),
        }
        .to_raw()?;
        // SAFETY: as in send.
        check(
            unsafe {
                sys::cwist_sse_stream_send(
                    self.raw.as_ptr(),
                    e.raw.event,
                    e.raw.id,
                    e.raw.retry_ms,
                    e.raw.data,
                )
            },
            "cwist_sse_stream_send",
        )
    }

    /// Sends a comment line, which clients ignore; useful as a keep-alive.
    pub fn comment(&self, comment: &str) -> Result<(), Error> {
        let comment = cstr(comment, "SSE comment")?;
        // SAFETY: the stream is live; the comment is valid for the call.
        check(
            unsafe { sys::cwist_sse_stream_comment(self.raw.as_ptr(), comment.as_ptr()) },
            "cwist_sse_stream_comment",
        )
    }

    /// Closes the connection. The same as dropping the stream.
    pub fn close(self) {}
}

impl Drop for SseStream {
    fn drop(&mut self) {
        // SAFETY: the stream is live and exclusively owned here; close
        // shuts the socket down and frees the stream exactly once.
        unsafe { sys::cwist_sse_stream_close(self.raw.as_ptr()) };
    }
}
