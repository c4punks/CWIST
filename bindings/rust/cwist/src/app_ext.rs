//! More of [`App`]: feature switches, named-route URLs, content-hashed
//! assets, the remaining dispatch and listen forms, and multiport serving.

use crate::grpc::{GrpcError, ServerStream, StreamHandlerFn, UnaryHandlerFn};
use crate::http::{c_str, Method, OwnedResponse, ParsedRequest, Request, Response};
use crate::middleware::BuiltinMiddleware;
use crate::query::QueryMapRef;
use crate::support::{bytes, catch_leak, check, cstr, opt_cstr, opt_ptr, take_cwist_str};
use crate::{
    App, AsyncWebSocket, AsyncWsHandler, AsyncWsMessageFn, EndpointOpts, Error, GraphqlWs, Message,
    Next, OpenApiMeta, RdbmsProvider, WebSocket,
};
use cwist_sys as sys;
use std::ffi::c_void;
use std::mem::ManuallyDrop;
use std::ops::Deref;
use std::os::raw::{c_char, c_int};
use std::ptr::NonNull;
use std::sync::Arc;
use std::time::Duration;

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
        // SAFETY: the handle is live, owned and was not dispatched
        // (dispatch takes `self` and skips this Drop).
        unsafe { sys::cwist_stream_req_destroy(self.raw.as_ptr()) };
    }
}

/// A per-port sub-application of a multiport app, borrowed from its root
/// ([`App::multiport_app`]).
///
/// The root owns and destroys the underlying C sub-application, so `SubApp`
/// dereferences immutably to [`App`] for read-only inspection and exposes
/// configuration methods directly instead of implementing `DerefMut` (which
/// would allow moving the inner `App` out via `std::mem::replace` or
/// `std::mem::swap` and destroying a root-owned handle).
///
/// ```compile_fail
/// use cwist::App;
///
/// let mut root = App::new().unwrap();
/// let mut sub = root.multiport_app(8081).unwrap();
/// let _stolen: App = std::mem::replace(&mut *sub, App::new().unwrap());
/// ```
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

impl SubApp<'_> {
    /// Registers a `GET` route on this sub-app; see [`App::get`].
    pub fn get<F>(&mut self, path: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>) + Send + Sync + 'static,
    {
        self.app.get(path, handler)
    }

    /// Registers a `POST` route on this sub-app; see [`App::post`].
    pub fn post<F>(&mut self, path: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>) + Send + Sync + 'static,
    {
        self.app.post(path, handler)
    }

    /// Registers a `PUT` route on this sub-app; see [`App::put`].
    pub fn put<F>(&mut self, path: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>) + Send + Sync + 'static,
    {
        self.app.put(path, handler)
    }

    /// Registers a `DELETE` route on this sub-app; see [`App::delete`].
    pub fn delete<F>(&mut self, path: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>) + Send + Sync + 'static,
    {
        self.app.delete(path, handler)
    }

    /// Registers a `PATCH` route on this sub-app; see [`App::patch`].
    pub fn patch<F>(&mut self, path: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>) + Send + Sync + 'static,
    {
        self.app.patch(path, handler)
    }

    /// Registers a route with explicit method, options and optional name; see [`App::route_with`].
    pub fn route_with<F>(
        &mut self,
        method: Method,
        path: &str,
        opts: EndpointOpts,
        name: Option<&str>,
        handler: F,
    ) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>) + Send + Sync + 'static,
    {
        self.app.route_with(method, path, opts, name, handler)
    }

    /// Registers a context-free route; see [`App::route_fn`].
    pub fn route_fn<F>(&mut self, method: Method, path: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>) + Copy + Send + Sync + 'static,
    {
        self.app.route_fn(method, path, handler)
    }

    /// Registers a context-free route with options; see [`App::route_fn_opt`].
    pub fn route_fn_opt<F>(
        &mut self,
        method: Method,
        path: &str,
        opts: EndpointOpts,
        handler: F,
    ) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>) + Copy + Send + Sync + 'static,
    {
        self.app.route_fn_opt(method, path, opts, handler)
    }

    /// Registers a named context-free route; see [`App::route_fn_named`].
    pub fn route_fn_named<F>(
        &mut self,
        method: Method,
        path: &str,
        name: &str,
        handler: F,
    ) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>) + Copy + Send + Sync + 'static,
    {
        self.app.route_fn_named(method, path, name, handler)
    }

    /// Appends a middleware to this sub-app; see [`App::use_middleware`].
    pub fn use_middleware<F>(&mut self, middleware: F) -> Result<(), Error>
    where
        F: Fn(&mut Request<'_>, &mut Response<'_>, Next<'_>) + Send + Sync + 'static,
    {
        self.app.use_middleware(middleware)
    }

    /// Appends a context-free middleware to this sub-app; see [`App::use_middleware_fn`].
    pub fn use_middleware_fn<F>(&mut self, middleware: F)
    where
        F: Fn(&mut Request<'_>, &mut Response<'_>, Next<'_>) + Copy + Send + Sync + 'static,
    {
        self.app.use_middleware_fn(middleware)
    }

    /// Appends a built-in middleware to this sub-app; see [`App::use_builtin_middleware`].
    pub fn use_builtin_middleware(&mut self, mw: BuiltinMiddleware) -> Result<(), Error> {
        self.app.use_builtin_middleware(mw)
    }

    /// Registers a fallback error handler; see [`App::on_error`].
    pub fn on_error<F>(&mut self, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>, u16) + Send + Sync + 'static,
    {
        self.app.on_error(handler)
    }

    /// Registers a context-free fallback error handler; see [`App::on_error_fn`].
    pub fn on_error_fn<F>(&mut self, handler: F)
    where
        F: Fn(&Request<'_>, &mut Response<'_>, u16) + Copy + Send + Sync + 'static,
    {
        self.app.on_error_fn(handler)
    }

    /// Registers a per-status error handler; see [`App::on_status`].
    pub fn on_status<F>(&mut self, status: u16, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>, u16) + Send + Sync + 'static,
    {
        self.app.on_status(status, handler)
    }

    /// Registers a context-free per-status error handler; see [`App::on_status_fn`].
    pub fn on_status_fn<F>(&mut self, status: u16, handler: F)
    where
        F: Fn(&Request<'_>, &mut Response<'_>, u16) + Copy + Send + Sync + 'static,
    {
        self.app.on_status_fn(status, handler)
    }

    /// Registers a WebSocket route; see [`App::websocket`].
    pub fn websocket<F>(&mut self, path: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&mut WebSocket<'_>) + Send + Sync + 'static,
    {
        self.app.websocket(path, handler)
    }

    /// Registers a WebSocket route with options; see [`App::websocket_opt`].
    pub fn websocket_opt<F>(
        &mut self,
        path: &str,
        opts: EndpointOpts,
        handler: F,
    ) -> Result<(), Error>
    where
        F: Fn(&mut WebSocket<'_>) + Send + Sync + 'static,
    {
        self.app.websocket_opt(path, opts, handler)
    }

    /// Registers a context-free WebSocket route; see [`App::websocket_fn`].
    pub fn websocket_fn<F>(&mut self, path: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&mut WebSocket<'_>) + Copy + Send + Sync + 'static,
    {
        self.app.websocket_fn(path, handler)
    }

    /// Registers a context-free WebSocket route with options; see [`App::websocket_fn_opt`].
    pub fn websocket_fn_opt<F>(
        &mut self,
        path: &str,
        opts: EndpointOpts,
        handler: F,
    ) -> Result<(), Error>
    where
        F: Fn(&mut WebSocket<'_>) + Copy + Send + Sync + 'static,
    {
        self.app.websocket_fn_opt(path, opts, handler)
    }

    /// Registers an async WebSocket route; see [`App::websocket_async`].
    pub fn websocket_async<F>(&mut self, path: &str, on_message: F) -> Result<(), Error>
    where
        F: Fn(&mut AsyncWebSocket<'_>, Message) + Send + Sync + 'static,
    {
        self.app.websocket_async(path, on_message)
    }

    /// Registers a context-free async WebSocket route; see [`App::websocket_async_fn`].
    pub fn websocket_async_fn(
        &mut self,
        path: &str,
        on_message: AsyncWsMessageFn,
    ) -> Result<(), Error> {
        self.app.websocket_async_fn(path, on_message)
    }

    /// Registers an async WebSocket route with full lifecycle callbacks; see [`App::websocket_async_handler`].
    pub fn websocket_async_handler<H>(&mut self, path: &str, handler: H) -> Result<(), Error>
    where
        H: AsyncWsHandler,
    {
        self.app.websocket_async_handler(path, handler)
    }

    /// Sets allowed Origin values for a WebSocket route; see [`App::ws_allow_origins`].
    pub fn ws_allow_origins(&mut self, path: &str, origins: &[&str]) -> Result<(), Error> {
        self.app.ws_allow_origins(path, origins)
    }

    /// Enables or disables permessage-deflate for a WebSocket route; see [`App::ws_deflate`].
    pub fn ws_deflate(&mut self, path: &str, enabled: bool) -> Result<(), Error> {
        self.app.ws_deflate(path, enabled)
    }

    /// Serves static files from `directory`; see [`App::static_dir`].
    pub fn static_dir(
        &mut self,
        url_prefix: &str,
        directory: &str,
        cache_control: Option<&str>,
    ) -> Result<(), Error> {
        self.app.static_dir(url_prefix, directory, cache_control)
    }

    /// Serves Swagger UI; see [`App::enable_swagger`].
    pub fn enable_swagger(
        &mut self,
        mount_path: &str,
        openapi_json_path: &str,
    ) -> Result<(), Error> {
        self.app.enable_swagger(mount_path, openapi_json_path)
    }

    /// Caps the static-file memory pool; see [`App::set_max_memspace`].
    pub fn set_max_memspace(&mut self, bytes: usize) {
        self.app.set_max_memspace(bytes)
    }

    /// Configures the Big Dumb Reply cache; see [`App::configure_bdr`].
    pub fn configure_bdr(
        &mut self,
        max_bytes: usize,
        max_entry_age_sec: i64,
        revalidate_hits: u64,
    ) {
        self.app
            .configure_bdr(max_bytes, max_entry_age_sec, revalidate_hits)
    }

    /// Registers `GET /metrics`; see [`App::enable_metrics`].
    pub fn enable_metrics(&mut self) {
        self.app.enable_metrics()
    }

    /// Registers health endpoints; see [`App::enable_healthz`].
    pub fn enable_healthz(&mut self) {
        self.app.enable_healthz()
    }

    /// Sets the asset URL prefix; see [`App::asset_prefix`].
    pub fn asset_prefix(&mut self, url_prefix: &str) -> Result<(), Error> {
        self.app.asset_prefix(url_prefix)
    }

    /// Registers an in-memory asset; see [`App::asset_add`].
    pub fn asset_add(
        &mut self,
        name: &str,
        data: &[u8],
        content_type: Option<&str>,
    ) -> Result<(), Error> {
        self.app.asset_add(name, data, content_type)
    }

    /// Registers an asset from disk; see [`App::asset_add_file`].
    pub fn asset_add_file(
        &mut self,
        name: &str,
        path: &str,
        content_type: Option<&str>,
    ) -> Result<(), Error> {
        self.app.asset_add_file(name, path, content_type)
    }

    /// Serves an OpenAPI 3.1 document; see [`App::enable_openapi`].
    pub fn enable_openapi(
        &mut self,
        json_path: Option<&str>,
        meta: OpenApiMeta<'_>,
    ) -> Result<(), Error> {
        self.app.enable_openapi(json_path, meta)
    }

    /// Annotates an OpenAPI operation; see [`App::openapi_annotate`].
    pub fn openapi_annotate(
        &mut self,
        method: &str,
        path: &str,
        summary: Option<&str>,
        tags: Option<&str>,
    ) -> Result<(), Error> {
        self.app.openapi_annotate(method, path, summary, tags)
    }

    /// Serves a graphql-ws endpoint; see [`App::graphql_ws`].
    pub fn graphql_ws(&mut self, path: &str, endpoint: &Arc<GraphqlWs>) -> Result<(), Error> {
        self.app.graphql_ws(path, endpoint)
    }

    /// Registers a unary gRPC method; see [`App::grpc_unary`].
    pub fn grpc_unary<F>(&mut self, service: &str, method: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>, &[u8]) -> Result<Vec<u8>, GrpcError>
            + Send
            + Sync
            + 'static,
    {
        self.app.grpc_unary(service, method, handler)
    }

    /// Registers a streaming gRPC method; see [`App::grpc_stream`].
    pub fn grpc_stream<F>(&mut self, service: &str, method: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&mut ServerStream<'_>) + Send + Sync + 'static,
    {
        self.app.grpc_stream(service, method, handler)
    }

    /// Registers a context-free unary gRPC method; see [`App::grpc_unary_fn`].
    pub fn grpc_unary_fn(
        &mut self,
        service: &str,
        method: &str,
        handler: UnaryHandlerFn,
    ) -> Result<(), Error> {
        self.app.grpc_unary_fn(service, method, handler)
    }

    /// Registers a context-free streaming gRPC method; see [`App::grpc_stream_fn`].
    pub fn grpc_stream_fn(
        &mut self,
        service: &str,
        method: &str,
        handler: StreamHandlerFn,
    ) -> Result<(), Error> {
        self.app.grpc_stream_fn(service, method, handler)
    }

    /// Unregisters a gRPC method; see [`App::grpc_unregister`].
    pub fn grpc_unregister(&mut self, service: &str, method: &str) -> Result<(), Error> {
        self.app.grpc_unregister(service, method)
    }

    /// Enables the gRPC health service; see [`App::grpc_health`].
    pub fn grpc_health(&mut self) -> Result<(), Error> {
        self.app.grpc_health()
    }

    /// Enables gRPC server reflection; see [`App::grpc_reflection`].
    pub fn grpc_reflection(&mut self) -> Result<(), Error> {
        self.app.grpc_reflection()
    }

    /// Configures TLS for this sub-app; see [`App::use_https`].
    pub fn use_https(&mut self, cert_path: &str, key_path: &str) -> Result<(), Error> {
        self.app.use_https(cert_path, key_path)
    }

    /// Reloads TLS credentials; see [`App::reload_tls`].
    pub fn reload_tls(&mut self, cert_path: &str, key_path: &str) -> Result<(), Error> {
        self.app.reload_tls(cert_path, key_path)
    }

    /// Enables or disables HTTP/2 over TLS; see [`App::use_https2`].
    pub fn use_https2(&mut self, enabled: bool) -> Result<(), Error> {
        self.app.use_https2(enabled)
    }

    /// Enables or disables HTTP/3 over TLS; see [`App::use_https3`].
    pub fn use_https3(&mut self, enabled: bool) -> Result<(), Error> {
        self.app.use_https3(enabled)
    }

    /// Enables or disables cleartext HTTP/2; see [`App::use_http2`].
    pub fn use_http2(&mut self, enabled: bool) -> Result<(), Error> {
        self.app.use_http2(enabled)
    }

    /// Enables or disables HTTP/3; see [`App::use_http3`].
    pub fn use_http3(&mut self, enabled: bool) -> Result<(), Error> {
        self.app.use_http3(enabled)
    }

    /// Enables or disables the post-quantum TLS layer; see [`App::use_pqc_layer`].
    pub fn use_pqc_layer(&mut self, enabled: bool) {
        self.app.use_pqc_layer(enabled)
    }

    /// Configures TLS key-exchange groups; see [`App::set_tls_groups`].
    pub fn set_tls_groups(&mut self, groups: Option<&str>) -> Result<(), Error> {
        self.app.set_tls_groups(groups)
    }

    /// Configures Encrypted Client Hello; see [`App::use_ech`].
    pub fn use_ech(&mut self, ech_key: &str, ech_dir: &str) -> Result<(), Error> {
        self.app.use_ech(ech_key, ech_dir)
    }

    /// Configures session signing; see [`App::use_session`].
    pub fn use_session(&mut self, secret: Option<&str>) -> Result<(), Error> {
        self.app.use_session(secret)
    }

    /// Sets the session cookie name; see [`App::set_session_name`].
    pub fn set_session_name(&mut self, name: &str) -> Result<(), Error> {
        self.app.set_session_name(name)
    }

    /// Sets the session max age; see [`App::set_session_max_age`].
    pub fn set_session_max_age(&mut self, seconds: i32) {
        self.app.set_session_max_age(seconds)
    }

    /// Attaches a SQLite database; see [`App::use_db`].
    pub fn use_db(&mut self, path: &str) -> Result<(), Error> {
        self.app.use_db(path)
    }

    /// Attaches a SQLite pool; see [`App::use_db_pool`].
    pub fn use_db_pool(&mut self, path: &str, max_conns: usize) -> Result<(), Error> {
        self.app.use_db_pool(path, max_conns)
    }

    /// Attaches NukeDB; see [`App::use_nuke_db`].
    pub fn use_nuke_db(
        &mut self,
        path: &str,
        sync_interval: Option<Duration>,
    ) -> Result<(), Error> {
        self.app.use_nuke_db(path, sync_interval)
    }

    /// Attaches a Redis pool; see [`App::use_redis`].
    pub fn use_redis(&mut self, host: &str, port: u16, max_conns: usize) -> Result<(), Error> {
        self.app.use_redis(host, port, max_conns)
    }

    /// Attaches a background scheduler; see [`App::use_scheduler`].
    pub fn use_scheduler(
        &mut self,
        worker_count: usize,
        queue_capacity: usize,
    ) -> Result<(), Error> {
        self.app.use_scheduler(worker_count, queue_capacity)
    }

    /// Auto-mounts an RDBMS endpoint; see [`App::auto_rdbms`].
    pub fn auto_rdbms(&mut self, port: u16) -> bool {
        self.app.auto_rdbms(port)
    }

    /// Mounts a specific RDBMS provider; see [`App::mount_rdbms`].
    pub fn mount_rdbms(&mut self, provider: RdbmsProvider, port: u16) -> bool {
        self.app.mount_rdbms(provider, port)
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
