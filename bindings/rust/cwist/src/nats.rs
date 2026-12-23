//! NATS client: publish strings and receive one subscription's messages.

use crate::support::{bytes, catch_leak, check, cstr};
use crate::Error;
use cwist_sys as sys;
use std::ffi::{c_void, CStr};
use std::os::raw::c_char;
use std::ptr::{self, NonNull};
use std::sync::Mutex;

type MessageFn = Box<dyn FnMut(&str, &[u8]) + Send>;

/// The callback context CWIST holds a pointer to. The shell is leaked (a
/// few words per subscription); the closure inside is taken out and
/// dropped when the connection is dropped.
struct Slot {
    callback: Mutex<Option<MessageFn>>,
}

unsafe extern "C" fn on_message(
    subject: *const c_char,
    data: *const c_char,
    len: usize,
    ctx: *mut c_void,
) {
    if subject.is_null() || ctx.is_null() {
        return;
    }
    // SAFETY: ctx is a leaked Slot, valid for the rest of the process;
    // subject is a C string and data holds len bytes for this callback.
    let (slot, subject, data) = unsafe {
        (
            &*ctx.cast::<Slot>(),
            CStr::from_ptr(subject).to_string_lossy(),
            bytes(data, len),
        )
    };
    let mut guard = slot.callback.lock().unwrap_or_else(|p| p.into_inner());
    if let Some(f) = guard.as_mut() {
        catch_leak(|| f(&subject, data));
    }
}

/// A connection to a NATS server, closed on drop. `Send`, not `Sync`.
pub struct Nats {
    raw: NonNull<sys::cwist_nats_t>,
    slot: Option<&'static Slot>,
}

// SAFETY: the handle has no thread affinity; the subscription callback is
// `Send` and runs on the NATS client's thread.
unsafe impl Send for Nats {}

impl Nats {
    /// Connects to a server URL such as `nats://127.0.0.1:4222`.
    pub fn connect(url: &str) -> Result<Nats, Error> {
        let url = cstr(url, "URL")?;
        let mut raw = ptr::null_mut();
        // SAFETY: the URL is valid for the call; `raw` receives a new
        // handle this value then owns.
        let err = unsafe { sys::cwist_nats_connect(&mut raw, url.as_ptr()) };
        let nats = NonNull::new(raw).map(|raw| Nats { raw, slot: None });
        check(err, "cwist_nats_connect")?;
        nats.ok_or(Error::Call("cwist_nats_connect"))
    }

    pub(crate) fn as_ptr(&self) -> *mut sys::cwist_nats_t {
        self.raw.as_ptr()
    }

    /// Subscribes to `subject` and calls `on_message(subject, payload)`
    /// for every message, on the NATS client's thread. A connection
    /// supports one subscription; a second call fails and leaves the
    /// first in place. A panic in the callback is contained.
    ///
    /// Do not drop the connection from inside the callback.
    pub fn subscribe<F>(&mut self, subject: &str, on_message_fn: F) -> Result<(), Error>
    where
        F: FnMut(&str, &[u8]) + Send + 'static,
    {
        if self.slot.is_some() {
            return Err(Error::Call("cwist_nats_subscribe"));
        }
        let subject = cstr(subject, "subject")?;
        let slot: &'static Slot = Box::leak(Box::new(Slot {
            callback: Mutex::new(Some(Box::new(on_message_fn))),
        }));
        // SAFETY: the handle is live; the subject is copied; the context
        // is leaked and so valid for every later callback.
        let err = unsafe {
            sys::cwist_nats_subscribe(
                self.raw.as_ptr(),
                subject.as_ptr(),
                Some(on_message),
                (slot as *const Slot).cast_mut().cast(),
            )
        };
        if let Err(e) = check(err, "cwist_nats_subscribe") {
            // CWIST did not keep the context: release it.
            // SAFETY: the slot came from Box::leak above and nothing else
            // points at it.
            drop(unsafe { Box::from_raw((slot as *const Slot).cast_mut()) });
            return Err(e);
        }
        self.slot = Some(slot);
        Ok(())
    }

    /// Publishes a text message. The payload ends at the first NUL byte
    /// on the C side, so strings containing one are rejected.
    pub fn publish(&self, subject: &str, data: &str) -> Result<(), Error> {
        let (subject, data) = (cstr(subject, "subject")?, cstr(data, "message")?);
        // SAFETY: the handle is live; both strings are valid for the call.
        check(
            unsafe {
                sys::cwist_nats_publish_string(self.raw.as_ptr(), subject.as_ptr(), data.as_ptr())
            },
            "cwist_nats_publish_string",
        )
    }

    /// Publishes a binary payload (interior NUL bytes allowed) without
    /// forcing a per-message blocking flush RTT. Call [`Nats::flush_timeout`]
    /// when batch delivery confirmation is needed.
    pub fn publish_bytes(&self, subject: &str, data: &[u8]) -> Result<(), Error> {
        let subject = cstr(subject, "subject")?;
        // SAFETY: the handle is live; subject and data are read for the call.
        check(
            unsafe {
                sys::cwist_nats_publish_bytes(
                    self.raw.as_ptr(),
                    subject.as_ptr(),
                    if data.is_empty() {
                        ptr::null()
                    } else {
                        data.as_ptr().cast()
                    },
                    data.len(),
                )
            },
            "cwist_nats_publish_bytes",
        )
    }

    /// Flushes buffered messages to the server (`cwist_nats_dispatch`).
    pub fn flush(&self) {
        // SAFETY: the handle is live.
        unsafe { sys::cwist_nats_dispatch(self.raw.as_ptr()) };
    }

    /// Flushes buffered outgoing NATS messages with an optional timeout.
    /// `None` (or zero duration) uses the library default flush timeout.
    pub fn flush_timeout(&self, timeout: Option<std::time::Duration>) -> Result<(), Error> {
        let ms = timeout.map_or(0, |d| {
            std::os::raw::c_int::try_from(d.as_millis()).unwrap_or(std::os::raw::c_int::MAX)
        });
        // SAFETY: the handle is live; `ms >= 0`.
        check(
            unsafe { sys::cwist_nats_flush(self.raw.as_ptr(), ms) },
            "cwist_nats_flush",
        )
    }

    /// Unsubscribes and destroys the active subscription on this connection,
    /// waiting for any in-flight message callback to return. A no-op when
    /// there is no active subscription. Do not call from inside the message
    /// callback.
    pub fn unsubscribe(&mut self) -> Result<(), Error> {
        // SAFETY: the handle is live and exclusively borrowed.
        check(
            unsafe { sys::cwist_nats_unsubscribe(self.raw.as_ptr()) },
            "cwist_nats_unsubscribe",
        )?;
        if let Some(slot) = self.slot.take() {
            if let Ok(mut guard) = slot.callback.try_lock() {
                let callback = guard.take();
                drop(guard);
                catch_leak(|| drop(callback));
            }
        }
        Ok(())
    }
}

impl Drop for Nats {
    fn drop(&mut self) {
        // SAFETY: the handle is live and owned by this value. Destroy
        // unsubscribes and waits (bounded) for a running callback.
        unsafe { sys::cwist_nats_destroy(self.raw.as_ptr()) };
        if let Some(slot) = self.slot {
            // Release the closure. If a callback is still running (the
            // bounded wait ran out, or this is that callback), the lock is
            // taken and the closure is left in the leaked slot instead.
            if let Ok(mut guard) = slot.callback.try_lock() {
                let callback = guard.take();
                drop(guard);
                catch_leak(|| drop(callback));
            }
        }
    }
}
