//! A reactor thread for the transports that need one of their own
//! (graphql-ws endpoints, WebRTC contexts sharing a loop).

use crate::support::catch_leak;
use crate::Error;
use cwist_sys as sys;
use std::any::Any;
use std::cell::Cell;
use std::ffi::c_void;
use std::ptr::NonNull;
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
    /// They are kept for as long as the reactor exists.
    pinned: Mutex<Vec<Arc<dyn Any + Send + Sync>>>,
}

// SAFETY: the reactor is driven by its run thread only; other threads
// reach it through cwist_reactor_post, which is thread-safe. `pinned` is
// behind a Mutex.
unsafe impl Send for Inner {}
// SAFETY: as above.
unsafe impl Sync for Inner {}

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
/// It exists to host [`GraphqlWs`](crate::GraphqlWs) connections and
/// [`WebRtc`](crate::WebRtc) contexts; the reactor's fd, post and timer
/// primitives stay raw only.
///
/// The loop runs until the process exits. CWIST has no call that closes
/// the connections a reactor still drives, and destroying a reactor under
/// them would leave them pointing at freed memory, so there is no `stop`:
/// dropping every `EventLoop` handle leaves the thread and the reactor in
/// place. Create one and share it (the handle is cheap to clone).
///
/// CWIST reactors pause while a graceful shutdown is pending
/// ([`shutdown`](crate::shutdown), SIGTERM or SIGINT during a listen): the
/// loop resumes when the listen call that was shut down has returned.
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
        let inner = Arc::new(Inner {
            reactor,
            pinned: Mutex::new(Vec::new()),
        });
        let on_thread = inner.clone();
        std::thread::Builder::new()
            .name("cwist-event-loop".into())
            .spawn(move || {
                LOOP_REACTOR.with(|r| r.set(on_thread.reactor.as_ptr()));
                loop {
                    // SAFETY: the reactor lives as long as `on_thread`,
                    // which this thread holds for good, and this is its
                    // only run thread.
                    unsafe { sys::cwist_reactor_run(on_thread.reactor.as_ptr()) };
                    // run() returns only while the process-wide shutdown
                    // flag is down; wait for the next listen to clear it.
                    std::thread::sleep(Duration::from_millis(20));
                }
            })
            .map_err(|_| Error::Call("spawn the event loop thread"))?;
        Ok(EventLoop { inner })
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
    /// call waits for up to five seconds; on timeout (the loop is paused
    /// by a pending shutdown) it fails, and the job still runs once the
    /// loop resumes, so a job must own everything it touches.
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
        rx.recv_timeout(Duration::from_secs(5))
            .map_err(|_| Error::Call("run a job on the event loop"))
    }
}
