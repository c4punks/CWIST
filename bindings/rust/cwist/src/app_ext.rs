//! More of [`App`]: feature switches, named-route URLs, content-hashed
//! assets, the remaining dispatch and listen forms, and multiport serving.

use crate::http::{c_str, OwnedResponse, ParsedRequest};
use crate::query::QueryMapRef;
use crate::support::{bytes, catch_leak, check, cstr, opt_cstr, opt_ptr, take_cwist_str};
use crate::{App, Error};
use cwist_sys as sys;
use std::ffi::c_void;
use std::mem::ManuallyDrop;
use std::ops::{Deref, DerefMut};
use std::os::raw::{c_char, c_int};
use std::ptr::NonNull;

/// Why a streaming dispatch did not deliver the whole response.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StreamError {
    /// The request was malformed or the response could not be serialized.
    Dispatch,
    /// The sink returned `false`; the rest of the response was dropped.
    Aborted,
}

impl std::fmt::Display for StreamError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(match self {
            StreamError::Dispatch => "the request could not be dispatched",
            StreamError::Aborted => "the response sink aborted the dispatch",
        })
    }
}

impl std::error::Error for StreamError {}

type Sink<'a> = &'a mut dyn FnMut(&[u8]) -> bool;

/// `cwist_stream_write_fn` over a `&mut dyn FnMut(&[u8]) -> bool`. A panic
/// in the sink aborts the dispatch.
unsafe extern "C" fn sink_tramp(ctx: *mut c_void, data: *const c_char, len: usize) -> c_int {
    let mut keep_going = false;
    catch_leak(|| {
        // SAFETY: ctx is the sink reference the dispatch call passed, live
        // for the whole dispatch; data holds len bytes for this call.
        unsafe {
            let sink = &mut *ctx.cast::<Sink<'_>>();
            keep_going = sink(bytes(data, len));
        }
    });
    c_int::from(!keep_going)
}

fn stream_result(rc: c_int) -> Result<(), StreamError> {
    match rc {
        0 => Ok(()),
        -2 => Err(StreamError::Aborted),
        _ => Err(StreamError::Dispatch),
    }
}

/// A request assembled piece by piece for [`StreamRequest::dispatch`], so a
/// large body never has to exist as one buffer on the caller's side.
///
/// Dropping it without dispatching releases it. Neither `Send` nor `Sync`.
pub struct StreamRequest {
    raw: NonNull<sys::cwist_stream_req_t>,
}

impl StreamRequest {
    /// Starts a request from its head: request line and headers, up to and
    /// including the blank line. A body needs a `Content-Length` header.
    pub fn begin(head: &[u8]) -> Result<StreamRequest, Error> {
        // SAFETY: head is read for the call only; CWIST copies it.
        NonNull::new(unsafe { sys::cwist_stream_req_begin(head.as_ptr().cast(), head.len()) })
            .map(|raw| StreamRequest { raw })
            .ok_or(Error::Call("cwist_stream_req_begin"))
    }

    /// Feeds one body chunk of any size. Feeding more than the declared
    /// `Content-Length` is an error.
    pub fn feed(&mut self, chunk: &[u8]) -> Result<(), Error> {
        // SAFETY: the handle is live; the chunk is copied.
        crate::support::rc(
            unsafe {
                sys::cwist_stream_req_feed(self.raw.as_ptr(), chunk.as_ptr().cast(), chunk.len())
            },
            "cwist_stream_req_feed",
        )
    }

    /// Declares the body complete. Fails when fewer bytes were fed than
    /// `Content-Length` announced.
    pub fn end(&mut self) -> Result<(), Error> {
        // SAFETY: the handle is live.
        crate::support::rc(
            unsafe { sys::cwist_stream_req_end(self.raw.as_ptr()) },
            "cwist_stream_req_end",
        )
    }

    /// Dispatches the request through `app` and passes the serialized
    /// response to `sink` in order (head first, then body slices of at most
    /// 64 KiB). `sink` returns `false` to abort. Fails with
    /// [`StreamError::Dispatch`] when [`StreamRequest::end`] has not
    /// succeeded.
    pub fn dispatch(
        self,
        app: &App,
        mut sink: impl FnMut(&[u8]) -> bool,
    ) -> Result<(), StreamError> {
        let raw = ManuallyDrop::new(self).raw;
        let mut sink: Sink<'_> = &mut sink;
        let _in_memory = crate::async_response::InMemoryDispatch::enter();
        // SAFETY: CWIST takes ownership of the handle on every outcome; the
        // app is live; the sink reference outlives the call.
        stream_result(unsafe {
            sys::cwist_stream_req_dispatch(
                raw.as_ptr(),
                app.raw.as_ptr(),
                Some(sink_tramp),
                (&mut sink as *mut Sink<'_>).cast(),
            )
        })
    }
}

impl Drop for StreamRequest {
    fn drop(&mut self) {
        // The C API has no separate destroy: dispatching against no app
        // fails at once and releases the handle, which is how an abandoned
        // request is freed.
        unsafe extern "C" fn discard(_: *mut c_void, _: *const c_char, _: usize) -> c_int {
            1
        }
        // SAFETY: the handle is live and owned; dispatch frees it on every
        // outcome, and with a NULL app nothing is dispatched.
        unsafe {
            sys::cwist_stream_req_dispatch(
                self.raw.as_ptr(),
                std::ptr::null_mut(),
                Some(discard),
                std::ptr::null_mut(),
            )
        };
    }
}

/// A per-port sub-application of a multiport app, borrowed from its root
/// ([`App::multiport_app`]). It dereferences to [`App`] for configuration;
/// the root owns and destroys it.
pub struct SubApp<'root> {
    app: ManuallyDrop<App>,
    root: &'root mut App,
}

impl Deref for SubApp<'_> {
    type Target = App;
    fn deref(&self) -> &App {
        &self.app
    }
}

impl DerefMut for SubApp<'_> {
    fn deref_mut(&mut self) -> &mut App {
        &mut self.app
    }
}

impl Drop for SubApp<'_> {
    fn drop(&mut self) {
        // The root destroys the C sub-app, so callback state registered
        // through this view has to live as long as the root.
        self.root.keep.append(&mut self.app.keep);
    }
}

impl App {
    /// Serves Swagger UI at `mount_path`, reading the OpenAPI document from
    /// the file `openapi_json_path`.
    pub fn enable_swagger(
        &mut self,
        mount_path: &str,
        openapi_json_path: &str,
    ) -> Result<(), Error> {
        let mount = cstr(mount_path, "mount path")?;
        let json = cstr(openapi_json_path, "OpenAPI document path")?;
        // SAFETY: the app is live; CWIST copies both strings.
        unsafe { sys::cwist_app_enable_swagger(self.raw.as_ptr(), mount.as_ptr(), json.as_ptr()) };
        Ok(())
    }

    /// Caps the memory pool that holds static files, in bytes.
    pub fn set_max_memspace(&mut self, bytes: usize) {
        // SAFETY: the app is live.
        unsafe { sys::cwist_app_set_max_memspace(self.raw.as_ptr(), bytes) };
    }

    /// Sets the guard rails of the app's Big Dumb Reply cache. A zero (or,
    /// for the age, non-positive) value keeps the current setting.
    pub fn configure_bdr(
        &mut self,
        max_bytes: usize,
        max_entry_age_sec: i64,
        revalidate_hits: u64,
    ) {
        // SAFETY: the app is live.
        unsafe {
            sys::cwist_app_configure_bdr(
                self.raw.as_ptr(),
                max_bytes,
                max_entry_age_sec as sys::time_t,
                revalidate_hits,
            )
        };
    }

    /// Registers `GET /metrics`, the Prometheus text exposition.
    pub fn enable_metrics(&mut self) {
        // SAFETY: the app is live.
        unsafe { sys::cwist_app_enable_metrics(self.raw.as_ptr()) };
    }

    /// Registers `GET /healthz`, `/live` and `/ready`.
    pub fn enable_healthz(&mut self) {
        // SAFETY: the app is live.
        unsafe { sys::cwist_app_enable_healthz(self.raw.as_ptr()) };
    }

    /// The URL of the route registered under `name`, with each `:param`
    /// segment replaced by its percent-encoded value from `params`. `None`
    /// when no route has that name.
    pub fn url_for(&self, name: &str, params: Option<&QueryMapRef<'_>>) -> Option<String> {
        let name = cstr(name, "route name").ok()?;
        let params = params.map_or(std::ptr::null_mut(), QueryMapRef::as_ptr);
        // SAFETY: the app and the map are live; the result is a cwist_alloc
        // string that take_cwist_str copies and frees.
        let url = unsafe {
            take_cwist_str(sys::cwist_url_for(self.raw.as_ptr(), name.as_ptr(), params))
        }?;
        String::from_utf8(url).ok()
    }

    /// Chooses the URL prefix assets are served under (default `/assets`).
    /// Must be called before the first asset is added.
    pub fn asset_prefix(&mut self, url_prefix: &str) -> Result<(), Error> {
        let prefix = cstr(url_prefix, "asset prefix")?;
        // SAFETY: the app is live; the prefix is copied.
        check(
            unsafe { sys::cwist_app_asset_prefix(self.raw.as_ptr(), prefix.as_ptr()) },
            "cwist_app_asset_prefix",
        )
    }

    /// Registers an in-memory asset under the logical `name` (for example
    /// `css/app.css`). It is served at a URL that embeds a hash of the
    /// content, with an immutable one-year cache lifetime; see
    /// [`App::asset_url`]. `content_type` defaults to one picked from the
    /// extension. The data is copied.
    pub fn asset_add(
        &mut self,
        name: &str,
        data: &[u8],
        content_type: Option<&str>,
    ) -> Result<(), Error> {
        let name = cstr(name, "asset name")?;
        let content_type = opt_cstr(content_type, "content type")?;
        // SAFETY: the app is live; name, data and type are copied.
        check(
            unsafe {
                sys::cwist_app_asset_add(
                    self.raw.as_ptr(),
                    name.as_ptr(),
                    data.as_ptr().cast(),
                    data.len(),
                    opt_ptr(&content_type),
                )
            },
            "cwist_app_asset_add",
        )
    }

    /// Registers an asset from the file at `path`, read once now.
    pub fn asset_add_file(
        &mut self,
        name: &str,
        path: &str,
        content_type: Option<&str>,
    ) -> Result<(), Error> {
        let name = cstr(name, "asset name")?;
        let path = cstr(path, "asset file path")?;
        let content_type = opt_cstr(content_type, "content type")?;
        // SAFETY: the app is live; the strings are copied.
        check(
            unsafe {
                sys::cwist_app_asset_add_file(
                    self.raw.as_ptr(),
                    name.as_ptr(),
                    path.as_ptr(),
                    opt_ptr(&content_type),
                )
            },
            "cwist_app_asset_add_file",
        )
    }

    /// The content-hashed URL of the newest asset registered under `name`.
    /// The string belongs to the app.
    pub fn asset_url(&self, name: &str) -> Option<&str> {
        let name = cstr(name, "asset name").ok()?;
        // SAFETY: the app is live; the string is app-owned and valid until
        // the app is destroyed, which outlives the borrow of self.
        unsafe { c_str(sys::cwist_app_asset_url(self.raw.as_ptr(), name.as_ptr())) }
    }

    /// Runs an already parsed request through the router, middleware and
    /// handlers, filling `res` (`cwist_app_dispatch`). The response is left
    /// to the caller to read or serialize. As with [`App::dispatch`],
    /// handlers cannot defer here.
    pub fn dispatch_request(&self, req: &mut ParsedRequest, res: &mut OwnedResponse) {
        let _in_memory = crate::async_response::InMemoryDispatch::enter();
        // SAFETY: app, request and response are live and exclusively
        // borrowed for the call; nothing is deferred, so both objects are
        // still owned by the caller when it returns.
        unsafe {
            sys::cwist_app_dispatch(self.raw.as_ptr(), req.raw().as_ptr(), res.raw().as_ptr())
        };
    }

    /// As [`App::dispatch`], but hands the serialized response to `sink`
    /// piece by piece: the head first, then the body. A streaming producer
    /// ([`Response::stream_write`](crate::Response::stream_write)) reaches
    /// the sink while the handler is still running. `sink` returns `false`
    /// to abort.
    pub fn dispatch_stream(
        &self,
        request: &[u8],
        mut sink: impl FnMut(&[u8]) -> bool,
    ) -> Result<(), StreamError> {
        let mut sink: Sink<'_> = &mut sink;
        let _in_memory = crate::async_response::InMemoryDispatch::enter();
        // SAFETY: the app is live; request is read for the call; the sink
        // reference outlives the call and panics in it are contained.
        stream_result(unsafe {
            sys::cwist_app_dispatch_stream(
                self.raw.as_ptr(),
                request.as_ptr().cast(),
                request.len(),
                Some(sink_tramp),
                (&mut sink as *mut Sink<'_>).cast(),
            )
        })
    }

    /// Serves with the worker count and server mode taken from
    /// `CWIST_WORKERS` and `CWIST_C1M_MODE` (`cwist_app_listen`). With more
    /// than one worker CWIST forks, and this returns in every worker
    /// process when it shuts down.
    ///
    /// # Safety
    ///
    /// When more than one worker is configured the process forks: it must
    /// be single-threaded at the call, and every child continues running
    /// the caller's code after this returns. Prefer [`App::listen`], which
    /// never forks.
    pub unsafe fn listen_forking(self, port: u16) -> Result<(), Error> {
        let _guard = crate::server::ListenGuard::acquire()?;
        // SAFETY: the app is live and owned by self; the fork contract is
        // the caller's.
        let rc = unsafe { sys::cwist_app_listen(self.raw.as_ptr(), port.into()) };
        // SAFETY: the server has stopped and the guard is still held.
        unsafe { sys::cwist_shutdown_reset() };
        drop(self);
        if rc == 0 {
            Ok(())
        } else {
            Err(Error::Listen { port })
        }
    }

    /// Detaches one additional multiport port into its own sub-application
    /// for per-port settings, before [`App::listen_multiport`]. The port
    /// must be one of the extra ports passed there, not the public port.
    pub fn multiport_app(&mut self, port: u16) -> Option<SubApp<'_>> {
        let mut root = self.raw.as_ptr();
        // SAFETY: the app is live; CWIST reads the root pointer and returns
        // a sub-app the root's port group owns.
        let sub = NonNull::new(unsafe { sys::cwist_multiport_get_app(&mut root, port) })?;
        Some(SubApp {
            app: ManuallyDrop::new(App {
                raw: sub,
                keep: Vec::new(),
            }),
            root: self,
        })
    }

    /// Serves this app on `public_port` plus `extra_ports` (at most 64 in
    /// total) from one accept loop in the calling process, until a graceful
    /// shutdown. Nothing forks. Like [`App::listen`], one server runs per
    /// process.
    pub fn listen_multiport(self, public_port: u16, extra_ports: &[u16]) -> Result<(), Error> {
        let _guard = crate::server::ListenGuard::acquire()?;
        // SAFETY: the slice is read for the call; the descriptor is a plain
        // value.
        let ports = unsafe {
            sys::cwist_create_multiport_from_array(extra_ports.as_ptr(), extra_ports.len())
        };
        if !ports.valid {
            return Err(Error::Listen { port: public_port });
        }
        let mut root = self.raw.as_ptr();
        // SAFETY: the app is live and owned by self; the call blocks until
        // shutdown and joins the client threads it started.
        let rc = unsafe { sys::cwist_app_multiport(&mut root, public_port, ports) };
        // SAFETY: the server has stopped and the guard is still held.
        unsafe {
            sys::cwist_shutdown_restore_handlers();
            sys::cwist_shutdown_reset();
        }
        drop(self);
        if rc == 0 {
            Ok(())
        } else {
            Err(Error::Listen { port: public_port })
        }
    }
}

/// Fills unset `CWIST_*` tuning variables from the `CWIST_PROFILE` preset
/// (`performance`, `lowmem`, `lowlat`, `default`). [`App::listen`] does this
/// on its own; call it earlier to read the resulting values first.
///
/// # Safety
///
/// It calls `setenv`: no other thread may read or write the environment
/// during the call.
pub unsafe fn apply_profile() {
    // SAFETY: the caller guarantees exclusive access to the environment.
    unsafe { sys::cwist_apply_profile() };
}

/// Installs CWIST's SIGTERM and SIGINT handlers, which request a graceful
/// shutdown. [`App::listen`] installs them for its own duration; use this
/// to cover a longer span.
pub fn install_shutdown_handlers() {
    // SAFETY: it only replaces two signal dispositions, saving the old ones.
    unsafe { sys::cwist_shutdown_install_handlers() };
}

/// Puts back the SIGTERM and SIGINT handlers that were in place before
/// [`install_shutdown_handlers`]. Does nothing when they are not installed.
pub fn restore_shutdown_handlers() {
    // SAFETY: it only restores the two saved signal dispositions.
    unsafe { sys::cwist_shutdown_restore_handlers() };
}

/// Available (free plus reclaimable) system RAM in bytes, bounded by the
/// process's cgroup limit on Linux; 0 when detection fails.
pub fn available_ram() -> u64 {
    // SAFETY: no preconditions.
    unsafe { sys::cwist_get_available_ram() }
}

/// Whether less than `threshold_bytes` of RAM is available.
pub fn is_ram_critical(threshold_bytes: u64) -> bool {
    // SAFETY: no preconditions.
    unsafe { sys::cwist_is_ram_critical(threshold_bytes) }
}
