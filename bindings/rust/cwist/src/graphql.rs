//! GraphQL: query and mutation execution, and subscriptions over the
//! `graphql-transport-ws` WebSocket subprotocol.
//!
//! JSON crosses this API as text: resolvers receive their arguments and
//! the request variables as compact JSON and return their result as JSON.

use crate::event_loop::EventLoop;
use crate::http::{ParsedRequest, Request, Response};
use crate::support::{catch_leak, check, cstr, take_sstring, timeout_ms, CBuf, CStrArray};
use crate::{App, Error};
use cwist_sys as sys;
use std::ffi::{c_void, CStr, CString};
use std::os::fd::{AsFd, AsRawFd, IntoRawFd, OwnedFd};
use std::os::raw::c_char;
use std::ptr::{self, NonNull};
use std::sync::Arc;
use std::time::Duration;

/// `json` as compact text; `None` for NULL or when printing fails.
///
/// # Safety
/// `json` is NULL or a live cJSON tree.
unsafe fn print_json(json: *const sys::cJSON) -> Option<String> {
    if json.is_null() {
        return None;
    }
    // SAFETY: guaranteed by the caller; the printed buffer comes from
    // cJSON's (hooked) allocator and goes back through cJSON_free.
    let printed = CBuf::new(
        unsafe { sys::cJSON_PrintUnformatted(json) }.cast(),
        sys::cJSON_free,
    )?;
    // SAFETY: cJSON printed a NUL-terminated string.
    Some(
        unsafe { CStr::from_ptr(printed.as_ptr().cast()) }
            .to_string_lossy()
            .into_owned(),
    )
}

/// An owned cJSON tree parsed from text, deleted on drop.
struct JsonTree(NonNull<sys::cJSON>);

impl JsonTree {
    fn parse(text: &str) -> Option<JsonTree> {
        let text = CString::new(text).ok()?;
        // SAFETY: text is a valid C string; NULL means invalid JSON.
        NonNull::new(unsafe { sys::cJSON_Parse(text.as_ptr()) }).map(JsonTree)
    }

    fn into_raw(self) -> *mut sys::cJSON {
        std::mem::ManuallyDrop::new(self).0.as_ptr()
    }
}

impl Drop for JsonTree {
    fn drop(&mut self) {
        // SAFETY: the tree is live and owned by this value.
        unsafe { sys::cJSON_Delete(self.0.as_ptr()) };
    }
}

type Resolver = dyn Fn(Option<&str>, Option<&str>) -> Option<String> + Send + Sync + 'static;

unsafe extern "C" fn resolver_tramp(
    args: *const sys::cJSON,
    variables: *const sys::cJSON,
    ctx: *mut c_void,
) -> *mut sys::cJSON {
    let mut out = ptr::null_mut();
    catch_leak(|| {
        // SAFETY: ctx is the boxed resolver its schema keeps alive; args
        // and variables are NULL or live trees borrowed for this call.
        let (resolver, args, variables) = unsafe {
            (
                &*ctx.cast::<Box<Resolver>>(),
                print_json(args),
                print_json(variables),
            )
        };
        if let Some(result) = resolver(args.as_deref(), variables.as_deref()) {
            // Invalid JSON from the resolver is a null field.
            out = JsonTree::parse(&result).map_or(ptr::null_mut(), JsonTree::into_raw);
        }
    });
    out
}

/// A GraphQL schema: top-level query and mutation fields with their
/// resolvers. Destroyed on drop.
///
/// Register fields first (`&mut self`), then execute from any thread:
/// the type is `Send + Sync`, and execution only reads the schema.
/// Resolvers run on the executing thread.
pub struct GraphqlSchema {
    raw: NonNull<sys::cwist_graphql_schema_t>,
    /// Resolver closures handed to C as `ctx`. The outer Box keeps each
    /// closure pointer at a stable address; a replaced resolver stays here
    /// until the schema is dropped.
    #[allow(clippy::vec_box)]
    resolvers: Vec<Box<Box<Resolver>>>,
}

// SAFETY: the C schema is immutable while shared (registration needs
// `&mut self`), and the resolvers are Send + Sync.
unsafe impl Send for GraphqlSchema {}
// SAFETY: as above.
unsafe impl Sync for GraphqlSchema {}

impl GraphqlSchema {
    /// Creates an empty schema.
    pub fn new() -> Result<GraphqlSchema, Error> {
        // SAFETY: no preconditions; NULL means allocation failed.
        NonNull::new(unsafe { sys::cwist_graphql_schema_create() })
            .map(|raw| GraphqlSchema {
                raw,
                resolvers: Vec::new(),
            })
            .ok_or(Error::Call("cwist_graphql_schema_create"))
    }

    fn add<F>(&mut self, field: &str, resolver: F, mutation: bool) -> Result<(), Error>
    where
        F: Fn(Option<&str>, Option<&str>) -> Option<String> + Send + Sync + 'static,
    {
        let field = cstr(field, "field name")?;
        let boxed: Box<Box<Resolver>> = Box::new(Box::new(resolver));
        let ctx = (&*boxed as *const Box<Resolver>)
            .cast_mut()
            .cast::<c_void>();
        self.resolvers.push(boxed);
        // SAFETY: the schema is live and exclusively borrowed; the field
        // name is copied; ctx points into a box kept until after
        // cwist_graphql_schema_destroy.
        let ok = unsafe {
            if mutation {
                sys::cwist_graphql_add_mutation(
                    self.raw.as_ptr(),
                    field.as_ptr(),
                    Some(resolver_tramp),
                    ctx,
                )
            } else {
                sys::cwist_graphql_add_query(
                    self.raw.as_ptr(),
                    field.as_ptr(),
                    Some(resolver_tramp),
                    ctx,
                )
            }
        };
        if ok {
            Ok(())
        } else {
            Err(Error::Call("cwist_graphql_add_query"))
        }
    }

    /// Registers or replaces a top-level query field.
    ///
    /// The resolver receives the field arguments and the request variables
    /// as JSON objects in text form (`None` when there are none) and
    /// returns the field value as JSON text. When it returns `None` or
    /// invalid JSON, or panics, the field resolves to `null`.
    pub fn add_query<F>(&mut self, field: &str, resolver: F) -> Result<(), Error>
    where
        F: Fn(Option<&str>, Option<&str>) -> Option<String> + Send + Sync + 'static,
    {
        self.add(field, resolver, false)
    }

    /// Registers or replaces a top-level mutation field; see
    /// [`GraphqlSchema::add_query`].
    pub fn add_mutation<F>(&mut self, field: &str, resolver: F) -> Result<(), Error>
    where
        F: Fn(Option<&str>, Option<&str>) -> Option<String> + Send + Sync + 'static,
    {
        self.add(field, resolver, true)
    }

    /// Executes a request body (`{"query": .., "variables": ..,
    /// "operationName": ..}`) and returns the response JSON. GraphQL-level
    /// failures are part of that JSON; `Err` means the request could not
    /// be processed at all.
    pub fn execute(&self, request_json: &str) -> Result<String, Error> {
        let request = cstr(request_json, "GraphQL request")?;
        let mut out: *mut sys::cwist_sstring = ptr::null_mut();
        // SAFETY: the schema is live; the request is read for the call;
        // `out` receives a string this call then owns.
        let err =
            unsafe { sys::cwist_graphql_execute(self.raw.as_ptr(), request.as_ptr(), &mut out) };
        // SAFETY: out is NULL or an sstring owned here; taken exactly once.
        let json = unsafe { take_sstring(out) };
        check(err, "cwist_graphql_execute")?;
        String::from_utf8(json.ok_or(Error::Call("cwist_graphql_execute"))?)
            .map_err(|_| Error::Utf8)
    }

    /// Answers an HTTP request (a JSON body or `application/graphql`) with
    /// the execution result; the adapter for a `POST` route.
    pub fn serve(&self, req: &Request<'_>, res: &mut Response<'_>) -> Result<(), Error> {
        let res = res.live()?;
        // SAFETY: schema, request and response are live for the call; the
        // request is only read.
        unsafe { sys::cwist_graphql_serve(self.raw.as_ptr(), req.raw().as_ptr(), res) };
        Ok(())
    }
}

impl Drop for GraphqlSchema {
    fn drop(&mut self) {
        // SAFETY: the schema is live and owned; no resolver runs after
        // this, so the boxes may be dropped next.
        unsafe { sys::cwist_graphql_schema_destroy(self.raw.as_ptr()) };
    }
}

/// The root field of a `subscription` operation, from
/// [`parse_subscription`].
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SubscriptionField {
    /// The root field name.
    pub field: String,
    /// Its arguments as a JSON object in text form, when it has any.
    pub args: Option<String>,
}

/// Parses GraphQL source that starts with the `subscription` keyword.
/// `variables` (a JSON object in text form) resolves `$var` references.
/// `None` when the source is not a subscription with a root field.
pub fn parse_subscription(query: &str, variables: Option<&str>) -> Option<SubscriptionField> {
    let query = CString::new(query).ok()?;
    let variables = match variables {
        Some(text) => Some(JsonTree::parse(text)?),
        None => None,
    };
    let mut field = [0 as c_char; 256];
    let mut args: *mut sys::cJSON = ptr::null_mut();
    // SAFETY: the buffers are valid for the call; `args` receives a tree
    // this call then owns.
    let ok = unsafe {
        sys::cwist_graphql_parse_subscription(
            query.as_ptr(),
            variables.as_ref().map_or(ptr::null(), |v| v.0.as_ptr()),
            field.as_mut_ptr(),
            field.len(),
            &mut args,
        )
    };
    let args = NonNull::new(args).map(JsonTree);
    if !ok {
        return None;
    }
    // SAFETY: CWIST wrote a NUL-terminated name within the buffer.
    let field = unsafe { CStr::from_ptr(field.as_ptr()) }
        .to_string_lossy()
        .into_owned();
    // SAFETY: the tree is live until `args` drops.
    let args = args.and_then(|tree| unsafe { print_json(tree.0.as_ptr()) });
    Some(SubscriptionField { field, args })
}

/// The broker topics one subscription listens to; the return value of a
/// subscription resolver.
pub struct EventSource {
    raw: NonNull<sys::cwist_graphql_event_source_t>,
}

impl EventSource {
    /// Creates an event source without topics.
    pub fn new() -> Result<EventSource, Error> {
        // SAFETY: no preconditions; NULL means allocation failed.
        NonNull::new(unsafe { sys::cwist_graphql_event_source_create() })
            .map(|raw| EventSource { raw })
            .ok_or(Error::Call("cwist_graphql_event_source_create"))
    }

    /// Adds a topic: events published to it reach the subscription.
    pub fn add_topic(&mut self, topic: &str) -> Result<(), Error> {
        let topic = cstr(topic, "topic")?;
        // SAFETY: the source is live; the topic is copied.
        if unsafe { sys::cwist_graphql_event_source_add_topic(self.raw.as_ptr(), topic.as_ptr()) } {
            Ok(())
        } else {
            Err(Error::Call("cwist_graphql_event_source_add_topic"))
        }
    }

    /// An event source listening to `topic`.
    pub fn topic(topic: &str) -> Result<EventSource, Error> {
        let mut source = EventSource::new()?;
        source.add_topic(topic)?;
        Ok(source)
    }

    fn into_raw(self) -> *mut sys::cwist_graphql_event_source_t {
        std::mem::ManuallyDrop::new(self).raw.as_ptr()
    }
}

impl Drop for EventSource {
    fn drop(&mut self) {
        // SAFETY: the source is live and still owned (a source returned
        // from a resolver was passed to CWIST with into_raw instead).
        unsafe { sys::cwist_graphql_event_source_destroy(self.raw.as_ptr()) };
    }
}

/// Publishes an event to the in-process broker; it becomes the field value
/// of one `next` message per matching subscription (`null` for `None`).
/// Callable from any thread; delivery happens on each connection's reactor
/// thread. Returns the number of messages queued.
pub fn graphql_publish(topic: &str, payload_json: Option<&str>) -> Result<usize, Error> {
    let topic = cstr(topic, "topic")?;
    let payload = match payload_json {
        Some(text) => Some(JsonTree::parse(text).ok_or(Error::Call("parse the event payload"))?),
        None => None,
    };
    // SAFETY: the topic is read for the call; the payload is borrowed and
    // deleted by `payload` afterwards.
    Ok(unsafe {
        sys::cwist_graphql_publish(
            topic.as_ptr(),
            payload.as_ref().map_or(ptr::null(), |p| p.0.as_ptr()),
        )
    })
}

type Subscribe = dyn Fn(Option<&str>, Option<&str>) -> Option<EventSource> + Send + Sync + 'static;

unsafe extern "C" fn subscribe_tramp(
    args: *const sys::cJSON,
    variables: *const sys::cJSON,
    ctx: *mut c_void,
) -> *mut sys::cwist_graphql_event_source_t {
    let mut out = ptr::null_mut();
    catch_leak(|| {
        // SAFETY: as in resolver_tramp.
        let (subscribe, args, variables) = unsafe {
            (
                &*ctx.cast::<Box<Subscribe>>(),
                print_json(args),
                print_json(variables),
            )
        };
        if let Some(source) = subscribe(args.as_deref(), variables.as_deref()) {
            out = source.into_raw();
        }
    });
    out
}

type AuthFn = dyn Fn(Option<&str>) -> bool + Send + Sync + 'static;

unsafe extern "C" fn auth_tramp(connection_params: *const sys::cJSON, ctx: *mut c_void) -> bool {
    let mut accepted = false;
    catch_leak(|| {
        if ctx.is_null() {
            return;
        }
        // SAFETY: ctx is the boxed auth closure kept alive by GraphqlWs until
        // after cwist_graphql_ws_destroy; connection_params is NULL or a live
        // cJSON object borrowed for this call.
        let (auth, params) = unsafe { (&*ctx.cast::<Box<AuthFn>>(), print_json(connection_params)) };
        accepted = auth(params.as_deref());
    });
    accepted
}

/// A graphql-ws endpoint: subscription fields over the
/// `graphql-transport-ws` WebSocket subprotocol.
///
/// Set it up with `&mut self` (subscription fields, limits), wrap it in an
/// [`Arc`], then hand upgraded sockets to [`GraphqlWs::attach`]. Publish
/// events with [`graphql_publish`]. The endpoint keeps its schema alive,
/// and an [`EventLoop`] it was attached to keeps the endpoint alive.
/// `Send + Sync`.
pub struct GraphqlWs {
    raw: NonNull<sys::cwist_graphql_ws_t>,
    #[allow(clippy::vec_box)]
    subscriptions: Vec<Box<Box<Subscribe>>>,
    #[allow(clippy::vec_box)]
    auth_cbs: Vec<Box<Box<AuthFn>>>,
    _schema: Arc<GraphqlSchema>,
}

// SAFETY: registration needs `&mut self`; a shared endpoint is only read by
// the reactor threads, and the subscription closures are Send + Sync.
unsafe impl Send for GraphqlWs {}
// SAFETY: as above.
unsafe impl Sync for GraphqlWs {}

fn init_timeout_ms(timeout: Duration) -> u64 {
    // cwist_graphql_ws_attach_ex multiplies by 1,000 for its microsecond timer.
    timeout_ms(timeout, u64::MAX).min(u64::MAX / 1_000)
}

impl GraphqlWs {
    /// Creates an endpoint bound to `schema`.
    pub fn new(schema: Arc<GraphqlSchema>) -> Result<GraphqlWs, Error> {
        // SAFETY: the schema is live and outlives the endpoint (the Arc is
        // stored in it and dropped after the endpoint is destroyed).
        NonNull::new(unsafe { sys::cwist_graphql_ws_create(schema.raw.as_ptr()) })
            .map(|raw| GraphqlWs {
                raw,
                subscriptions: Vec::new(),
                auth_cbs: Vec::new(),
                _schema: schema,
            })
            .ok_or(Error::Call("cwist_graphql_ws_create"))
    }

    /// Registers an authentication callback invoked during `connection_init`.
    ///
    /// The callback receives the `payload` JSON object from `connection_init`
    /// as compact JSON text (`None` when omitted) and returns `true` to
    /// accept (`connection_ack`) or `false` to reject (close code `4401`). A
    /// panic in the callback is caught at the C boundary and treated as
    /// `false`.
    pub fn set_auth_cb<F>(&mut self, auth: F)
    where
        F: Fn(Option<&str>) -> bool + Send + Sync + 'static,
    {
        let boxed: Box<Box<AuthFn>> = Box::new(Box::new(auth));
        let ctx = (&*boxed as *const Box<AuthFn>)
            .cast_mut()
            .cast::<c_void>();
        self.auth_cbs.push(boxed);
        // SAFETY: the endpoint is live and exclusively borrowed; ctx points
        // into a box kept alive until after cwist_graphql_ws_destroy.
        unsafe {
            sys::cwist_graphql_ws_set_auth_cb(self.raw.as_ptr(), Some(auth_tramp), ctx);
        }
    }

    /// Disables any custom `connection_init` authentication callback
    /// installed with [`GraphqlWs::set_auth_cb`].
    pub fn clear_auth_cb(&mut self) {
        // SAFETY: the endpoint is live and exclusively borrowed.
        unsafe {
            sys::cwist_graphql_ws_set_auth_cb(self.raw.as_ptr(), None, ptr::null_mut());
        }
    }

    /// Limits the open subscriptions per connection (default 100; 0 removes
    /// the limit).
    pub fn set_max_operations(&mut self, max: usize) {
        // SAFETY: the endpoint is live and exclusively borrowed.
        unsafe { sys::cwist_graphql_ws_set_max_operations(self.raw.as_ptr(), max) };
    }

    /// Registers or replaces a subscription field. The resolver runs on the
    /// reactor thread once per `subscribe` operation, with the field
    /// arguments and the message's variables as JSON text, and returns the
    /// topics to listen to. `None` (or a panic) rejects the operation with
    /// an `error` message.
    pub fn add_subscription<F>(&mut self, field: &str, subscribe: F) -> Result<(), Error>
    where
        F: Fn(Option<&str>, Option<&str>) -> Option<EventSource> + Send + Sync + 'static,
    {
        let field = cstr(field, "field name")?;
        let boxed: Box<Box<Subscribe>> = Box::new(Box::new(subscribe));
        let ctx = (&*boxed as *const Box<Subscribe>)
            .cast_mut()
            .cast::<c_void>();
        self.subscriptions.push(boxed);
        // SAFETY: the endpoint is live and exclusively borrowed; the name
        // is copied; ctx points into a box kept until after
        // cwist_graphql_ws_destroy.
        let ok = unsafe {
            sys::cwist_graphql_ws_add_subscription(
                self.raw.as_ptr(),
                field.as_ptr(),
                Some(subscribe_tramp),
                ctx,
            )
        };
        if ok {
            Ok(())
        } else {
            Err(Error::Call("cwist_graphql_ws_add_subscription"))
        }
    }

    /// Validates `req` as a graphql-ws handshake and fills `res` with the
    /// 101 answer that selects `graphql-transport-ws`, without sending
    /// anything. `origins` is the `Origin` allow-list; `None` applies the
    /// WebSocket default. Returns `false` on refusal (403 for a refused
    /// origin).
    pub fn upgrade_response(
        req: &Request<'_>,
        res: &mut Response<'_>,
        origins: Option<&[&str]>,
    ) -> bool {
        let Ok(res) = res.live() else {
            return false;
        };
        match origins {
            // SAFETY: request and response are live for the call.
            None => unsafe { sys::cwist_graphql_ws_upgrade_response(req.raw().as_ptr(), res) },
            Some(list) => match CStrArray::new(list, "origin") {
                // SAFETY: as above; the list is read for the call only.
                Ok(list) => unsafe {
                    sys::cwist_graphql_ws_upgrade_response_ex(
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

    /// Performs the graphql-ws handshake for `req` on `conn` and sends the
    /// answer. On `true` pass the socket to [`GraphqlWs::attach`] next.
    pub fn upgrade(req: &mut ParsedRequest, conn: &impl AsFd, origins: Option<&[&str]>) -> bool {
        let fd = conn.as_fd().as_raw_fd();
        match origins {
            // SAFETY: the request is live; the fd is open for the call.
            None => unsafe { sys::cwist_graphql_ws_upgrade(req.raw().as_ptr(), fd) },
            Some(list) => match CStrArray::new(list, "origin") {
                // SAFETY: as above; the list is read for the call only.
                Ok(list) => unsafe {
                    sys::cwist_graphql_ws_upgrade_ex(
                        req.raw().as_ptr(),
                        fd,
                        list.as_ptr(),
                        list.len(),
                    )
                },
                Err(_) => false,
            },
        }
    }

    /// Hands an upgraded socket to the endpoint, driven by `event_loop`.
    /// The socket belongs to CWIST from here on, on success and on failure.
    /// The registration runs on the loop's thread; this call waits for it
    /// (up to five seconds while a callback blocks the loop, after which
    /// it fails and the socket is attached when the loop gets to it).
    ///
    /// A loop that had a connection attached this way can no longer be
    /// stopped ([`EventLoop::shutdown`]). [`App::graphql_ws`] serves the
    /// endpoint on an app route without an event loop.
    ///
    /// `initial` holds bytes already read past the upgrade request.
    /// `init_timeout` is how long the client has to send `connection_init`
    /// before the connection is closed with 4408. `None` selects the
    /// 5 s default, zero disables the timer and positive durations round
    /// up to whole milliseconds, capped to fit the microsecond timer.
    pub fn attach(
        self: &Arc<Self>,
        conn: impl Into<OwnedFd>,
        event_loop: &EventLoop,
        initial: &[u8],
        init_timeout: Option<Duration>,
    ) -> Result<(), Error> {
        // The connection cannot be closed or observed from here, so the
        // loop must run for good, and the endpoint its connections use
        // must live as long.
        event_loop.keep_forever();
        event_loop.pin(self.clone());
        let conn: OwnedFd = conn.into();
        let endpoint = self.clone();
        let initial = initial.to_vec();
        let reactor = SendPtr(event_loop.reactor());
        // Registration with a reactor belongs on its run thread.
        let attached = event_loop.on_loop(move || {
            let reactor = reactor;
            // A job that never runs drops `conn` and closes the socket.
            let fd = conn.into_raw_fd();
            let initial_ptr = if initial.is_empty() {
                ptr::null()
            } else {
                initial.as_ptr()
            };
            // SAFETY: the endpoint and the reactor are live and pinned
            // together; ownership of the fd passes to CWIST, which closes
            // it on failure; `initial` is read during the call.
            unsafe {
                match init_timeout {
                    None => sys::cwist_graphql_ws_attach(
                        endpoint.raw.as_ptr(),
                        fd,
                        reactor.0,
                        initial_ptr,
                        initial.len(),
                    ),
                    Some(timeout) => sys::cwist_graphql_ws_attach_ex(
                        endpoint.raw.as_ptr(),
                        fd,
                        reactor.0,
                        initial_ptr,
                        initial.len(),
                        init_timeout_ms(timeout),
                    ),
                }
            }
        })?;
        if attached {
            Ok(())
        } else {
            Err(Error::Call("cwist_graphql_ws_attach"))
        }
    }
}

/// A reactor pointer moved into a job for that reactor's own run thread.
struct SendPtr(*mut sys::cwist_reactor_t);
// SAFETY: the pointer is only used on the run thread of the reactor it
// names, which the job's EventLoop keeps alive.
unsafe impl Send for SendPtr {}

impl App {
    /// Serves `endpoint` at GET `path` as a `graphql-transport-ws`
    /// WebSocket route: the app upgrades the socket and drives the
    /// connection on its own reactors. An upgrade request that does not
    /// offer the subprotocol is answered with 400. Middleware runs for
    /// the upgrade request, and [`App::ws_allow_origins`] and
    /// [`App::ws_deflate`] apply to `path`. Registering `path` again
    /// replaces the route.
    ///
    /// The route needs the reactor server ([`App::listen`]; under
    /// [`App::listen_forking`] with `CWIST_C1M_MODE=0` an upgrade is
    /// answered with 501).
    ///
    /// The app keeps a reference to the endpoint (and through it to the
    /// schema and the subscription resolvers) until it is dropped.
    /// Resolvers run on reactor threads. [`graphql_publish`] reaches the
    /// connections of the calling process only: under
    /// [`App::listen_forking`] publish from the worker that holds the
    /// connection, for example from a request handler.
    pub fn graphql_ws(&mut self, path: &str, endpoint: &Arc<GraphqlWs>) -> Result<(), Error> {
        let c_path = cstr(path, "route path")?;
        // SAFETY: the app and the endpoint are live; the path is copied.
        // The route takes its own reference on the C endpoint; the Rust
        // side of it (resolvers, schema) is kept below until after
        // cwist_app_destroy.
        let err = unsafe {
            sys::cwist_app_graphql_ws(self.raw.as_ptr(), c_path.as_ptr(), endpoint.raw.as_ptr())
        };
        if !crate::http::consume(err) {
            return Err(Error::Route {
                path: path.to_owned(),
            });
        }
        self.keep.push(Box::new(endpoint.clone()));
        Ok(())
    }
}

impl Drop for GraphqlWs {
    fn drop(&mut self) {
        // This releases the reference cwist_graphql_ws_create returned.
        // An endpoint attached to an event loop is pinned by it and never
        // gets here; one served by an app route is kept by the app until
        // after cwist_app_destroy, when no resolver can run any more.
        // SAFETY: the endpoint is live and this value owns one reference.
        unsafe { sys::cwist_graphql_ws_destroy(self.raw.as_ptr()) };
    }
}

#[cfg(test)]
mod tests {
    use super::{init_timeout_ms, Duration};

    #[test]
    fn init_timeout_fits_the_microsecond_timer() {
        let max_ms = u64::MAX / 1_000;
        let last = Duration::from_millis(max_ms);
        let tick = Duration::from_nanos(1);
        assert_eq!(init_timeout_ms(Duration::ZERO), 0);
        assert_eq!(init_timeout_ms(tick), 1);
        assert_eq!(init_timeout_ms(last), max_ms);
        assert_eq!(init_timeout_ms(last + tick), max_ms);
        assert_eq!(init_timeout_ms(Duration::MAX), max_ms);
    }
}
