//! A reactor thread for the transports that need one of their own
//! (graphql-ws connections attached by hand, WebRTC contexts sharing a
//! loop).

use crate::support::catch_leak;
use crate::Error;
use cwist_sys as sys;
use std::any::Any;
use std::cell::Cell;
use std::ffi::c_void;
use std::ptr::NonNull;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{mpsc, Arc, Mutex};
use std::time::Duration;

thread_local! {
    /// The reactor this thread runs, when it is an event loop thread.
    static LOOP_REACTOR: Cell<*mut sys::cwist_reactor_t> = const { Cell::new(std::ptr::null_mut()) };
}

/// Whether the calling thread is the run thread of some [`EventLoop`].
pub(crate) fn on_any_loop_thread() -> bool {
    LOOP_REACTOR.with(|r| !r.get().is_null())
}

struct Inner {
    reactor: NonNull<sys::cwist_reactor_t>,
    /// Objects the reactor's connections refer to (endpoints, schemas).
    /// They are kept for as long as the reactor exists and released after
    /// it is destroyed.
    pinned: Mutex<Vec<Arc<dyn Any + Send + Sync>>>,
    /// Set once something this type cannot take off the reactor again may
    /// be attached to it; the reactor is then never stopped.
    permanent: AtomicBool,
    /// The run thread, taken by `shutdown` to join it.
    thread: Mutex<Option<std::thread::JoinHandle<()>>>,
}

// SAFETY: the reactor is driven by its run thread only; other threads
// reach it through cwist_reactor_post and cwist_reactor_stop, which are
// thread-safe. The other fields are atomics or behind a Mutex.
unsafe impl Send for Inner {}
// SAFETY: as above.
unsafe impl Sync for Inner {}

impl Drop for Inner {
    fn drop(&mut self) {
        // The run thread holds an `Arc` to this value for as long as
        // cwist_reactor_run has not returned, so no thread runs the
        // reactor here: either `shutdown` stopped and joined it, or the
        // thread never started. `shutdown` only stops a reactor that has
        // nothing attached.
        // SAFETY: the reactor is live, owned, and not running; posts
        // still queued are run by the destroy call.
        unsafe { sys::cwist_reactor_destroy(self.reactor.as_ptr()) };
        // `pinned` is dropped after this, as the teardown order asks.
    }
}

/// A job posted to the run thread. `post` is first so the node pointer is
/// also the pointer CWIST links.
#[repr(C)]
struct Job {
    post: sys::cwist_reactor_post_t,
    run: Option<Box<dyn FnOnce() + Send + 'static>>,
}

unsafe extern "C" fn run_job(ctx: *mut c_void) {
    // SAFETY: ctx is the Box<Job> leaked by `EventLoop::on_loop`; CWIST
    // read the node's link before calling this and does not touch the
    // node again, so it is freed here.
    let mut job = unsafe { Box::from_raw(ctx.cast::<Job>()) };
    if let Some(run) = job.run.take() {
        catch_leak(run);
    }
}

/// A CWIST reactor running on a thread of its own.
///
/// It exists to host [`GraphqlWs`](crate::GraphqlWs) connections attached
/// by hand and [`WebRtc`](crate::WebRtc) contexts; the reactor's fd, post
/// and timer primitives stay raw only. The handle is cheap to clone.
///
/// The reactor ignores the process-wide shutdown flag
/// (`cwist_reactor_ignore_global_shutdown`): [`shutdown`](crate::shutdown),
/// SIGTERM and SIGINT stop the servers, not this loop, so its connections
/// keep working and can close cleanly.
///
/// # Teardown
///
/// A reactor does not know which connections are attached to it. It has
/// no call that closes them, and destroying it under them leaves them
/// pointing at freed memory. CWIST therefore asks whoever attached the
/// connections to tear down in this order:
///
/// 1. stop attaching connections,
/// 2. end every attached connection while the loop still runs, so that
///    its close callback runs on the loop thread,
/// 3. stop the reactor,
/// 4. join the loop thread,
/// 5. destroy the reactor, then release what the connections referred to.
///
/// [`EventLoop::shutdown`] does steps 3 to 5, and only when steps 1 and 2
/// are known to be complete:
///
/// * every [`WebRtc`](crate::WebRtc) context bound to the loop has been
///   dropped (dropping one closes its connections and waits for their
///   close callbacks), and
/// * no connection was ever attached with
///   [`GraphqlWs::attach`](crate::GraphqlWs::attach). CWIST does not hand
///   out those connections or report when they close, so a loop that
///   hosted one cannot be shown to be empty and is never stopped.
///
/// Without a successful `shutdown` the thread and the reactor stay for
/// the rest of the process, also when every handle is dropped.
///
/// `Send + Sync`.
#[derive(Clone)]
pub struct EventLoop {
    inner: Arc<Inner>,
}

impl EventLoop {
    /// Creates a reactor and starts its thread.
    pub fn spawn() -> Result<EventLoop, Error> {
        // SAFETY: no preconditions; NULL means the reactor could not be
        // created.
        let reactor = NonNull::new(unsafe { sys::cwist_reactor_create() })
            .ok_or(Error::Call("cwist_reactor_create"))?;
        // SAFETY: the reactor is live and not running yet, which is when
        // this flag may be written.
        unsafe { sys::cwist_reactor_ignore_global_shutdown(reactor.as_ptr()) };
        let inner = Arc::new(Inner {
            reactor,
            pinned: Mutex::new(Vec::new()),
            permanent: AtomicBool::new(false),
            thread: Mutex::new(None),
        });
        let on_thread = inner.clone();
        let thread = std::thread::Builder::new()
            .name("cwist-event-loop".into())
            .spawn(move || {
                LOOP_REACTOR.with(|r| r.set(on_thread.reactor.as_ptr()));
                // SAFETY: the reactor lives as long as `on_thread`, which
                // this thread holds until run has returned, and this is
                // its only run thread. run returns only after
                // cwist_reactor_stop.
                unsafe { sys::cwist_reactor_run(on_thread.reactor.as_ptr()) };
                LOOP_REACTOR.with(|r| r.set(std::ptr::null_mut()));
            })
            .map_err(|_| Error::Call("spawn the event loop thread"))?;
        *inner.thread.lock().unwrap_or_else(|p| p.into_inner()) = Some(thread);
        Ok(EventLoop { inner })
    }

    /// Stops the loop, joins its thread and destroys the reactor,
    /// following the teardown order in the type documentation.
    ///
    /// It gives the handle back without stopping anything when the loop
    /// cannot be shown to be empty: another handle exists (a clone, or a
    /// [`WebRtc`](crate::WebRtc) context bound to the loop), a connection
    /// was attached with [`GraphqlWs::attach`](crate::GraphqlWs::attach),
    /// a WebRTC context was dropped on a loop thread or in one of its own
    /// callbacks (it is then left running), an earlier call on the loop
    /// timed out, or this is the loop's own thread.
    pub fn shutdown(self) -> Result<(), EventLoop> {
        // Two references: this handle and the run thread. No clone can be
        // made while `self` is held by value here, and jobs hold none.
        if self.inner.permanent.load(Ordering::Acquire)
            || Arc::strong_count(&self.inner) != 2
            || on_any_loop_thread()
        {
            return Err(self);
        }
        let thread = self
            .inner
            .thread
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .take();
        // SAFETY: the reactor is live; stop may be called from any
        // thread. Nothing is attached (checked above), so no close
        // callback is skipped.
        unsafe { sys::cwist_reactor_stop(self.reactor()) };
        if let Some(thread) = thread {
            let _ = thread.join();
        }
        // The run thread has released its reference: dropping this one
        // destroys the reactor (Inner::drop).
        drop(self);
        Ok(())
    }

    /// Marks the loop as hosting something that cannot be taken off it,
    /// so that it is never stopped.
    pub(crate) fn keep_forever(&self) {
        self.inner.permanent.store(true, Ordering::Release);
    }

    pub(crate) fn reactor(&self) -> *mut sys::cwist_reactor_t {
        self.inner.reactor.as_ptr()
    }

    /// Keeps `object` alive for as long as the reactor exists.
    pub(crate) fn pin(&self, object: Arc<dyn Any + Send + Sync>) {
        let mut pinned = self.inner.pinned.lock().unwrap_or_else(|p| p.into_inner());
        if !pinned.iter().any(|p| Arc::ptr_eq(p, &object)) {
            pinned.push(object);
        }
    }

    /// Runs `job` on the run thread and returns its result. Registration
    /// with a reactor is only valid there, so every attach goes through
    /// this.
    ///
    /// Called on the run thread itself, the job runs inline. Otherwise the
    /// call waits for up to five seconds; on timeout (a callback is
    /// blocking the loop) it fails, the job still runs once the loop gets
    /// to it, so a job must own everything it touches, and the loop is
    /// never stopped afterwards.
    pub(crate) fn on_loop<R, F>(&self, job: F) -> Result<R, Error>
    where
        R: Send + 'static,
        F: FnOnce() -> R + Send + 'static,
    {
        if LOOP_REACTOR.with(Cell::get) == self.reactor() {
            return Ok(job());
        }
        let (tx, rx) = mpsc::channel();
        let node = Box::into_raw(Box::new(Job {
            // SAFETY: an all-zero post node is valid; cb and ctx are set
            // below before it is posted.
            post: unsafe { std::mem::zeroed() },
            run: Some(Box::new(move || {
                let _ = tx.send(job());
            })),
        }));
        // SAFETY: node is a live, leaked Job; the reactor outlives it.
        // Ownership passes to run_job once the post is accepted.
        let posted = unsafe {
            (*node).post.cb = Some(run_job);
            (*node).post.ctx = node.cast();
            sys::cwist_reactor_post(self.reactor(), &mut (*node).post)
        };
        if !posted {
            // SAFETY: the post was refused, so the node is still ours.
            drop(unsafe { Box::from_raw(node) });
            return Err(Error::Call("cwist_reactor_post"));
        }
        rx.recv_timeout(Duration::from_secs(5)).map_err(|_| {
            // The job is still queued and refers to the reactor.
            self.keep_forever();
            Error::Call("run a job on the event loop")
        })
    }
}
