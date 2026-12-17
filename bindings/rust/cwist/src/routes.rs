//! Route options and names, error handlers, WebSocket routes and static
//! directories for [`App`], on the context-carrying C registrations
//! (`cwist_app_route_ex`, `cwist_app_set_error_handler_ex`,
//! `cwist_app_register_error_handler_ex`, `cwist_app_ws_ex`,
//! `cwist_app_ws_opt_ex`), plus the context-free registrations.

use crate::app::{drop_route_ctx, route_trampoline, RouteCtx};
use crate::http::{consume, Request, Response};
use crate::support::{catch_leak, cstr};
use crate::{App, Error, Method};
use cwist_sys as sys;
use std::ffi::c_void;
use std::marker::PhantomData;
use std::os::raw::c_char;
use std::ptr::{self, NonNull};

fn method_to_sys(method: Method) -> Option<sys::cwist_http_method_t> {
    (method != Method::Unknown).then(|| method.to_sys())
}

/// Endpoint behaviour flags for [`App::route_with`] (`CWIST_ENDPOINT_*`).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct EndpointOpts(pub u32);

impl EndpointOpts {
    /// The default: a dynamic handler.
    pub const DEFAULT: EndpointOpts = EndpointOpts(sys::CWIST_DYNAMIC);
    /// The response does not depend on the request (a hint; see the C docs).
    pub const FIXED: EndpointOpts = EndpointOpts(sys::CWIST_ENDPOINT_FIXED);
    /// The endpoint streams a file; enables the `sendfile` path.
    pub const FILE: EndpointOpts = EndpointOpts(sys::CWIST_ENDPOINT_FILE);
    /// Accepted and ignored: CWIST no longer has a public fixed-response
    /// cache. Kept so code that sets the flag keeps working.
    pub const PUBLIC_FIXED: EndpointOpts = EndpointOpts(sys::CWIST_ENDPOINT_PUBLIC_FIXED);
}

impl std::ops::BitOr for EndpointOpts {
    type Output = EndpointOpts;
    fn bitor(self, rhs: EndpointOpts) -> EndpointOpts {
        EndpointOpts(self.0 | rhs.0)
    }
}

type ErrorHandler = dyn Fn(&Request<'_>, &mut Response<'_>, u16) + Send + Sync + 'static;

struct ErrorCtx {
    handler: Box<ErrorHandler>,
}

type WsHandler = dyn Fn(&mut WebSocket<'_>) + Send + Sync + 'static;

struct WsCtx {
    handler: Box<WsHandler>,
}

/// A WebSocket message: text or binary.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Message {
    /// A text message (the bytes CWIST validated as UTF-8 are kept as-is).
    Text(String),
    /// A binary message.
    Binary(Vec<u8>),
}

/// An upgraded WebSocket connection, borrowed for one handler call.
///
/// The handler runs on a thread of its own (C1M) or a pool thread, and
/// blocks in [`WebSocket::recv`]. CWIST closes the connection when the
/// handler returns.
pub struct WebSocket<'c> {
    raw: NonNull<sys::cwist_websocket>,
    _conn: PhantomData<&'c mut sys::cwist_websocket>,
}

impl<'c> WebSocket<'c> {
    /// # Safety
    /// `raw` is a connection CWIST keeps alive, and that nothing else uses,
    /// for `'c`.
    pub(crate) unsafe fn from_raw(raw: NonNull<sys::cwist_websocket>) -> WebSocket<'c> {
        WebSocket {
            raw,
            _conn: PhantomData,
        }
    }

    pub(crate) fn raw_ptr(&self) -> *mut sys::cwist_websocket {
        self.raw.as_ptr()
    }

    /// Blocks for the next text or binary message (control frames are
    /// handled by CWIST). `None` when the peer closed or the connection
    /// failed.
    pub fn recv(&mut self) -> Option<Message> {
        loop {
            // SAFETY: the connection is live for the handler call.
            let frame = unsafe { sys::cwist_websocket_receive(self.raw.as_ptr()) };
            let frame = NonNull::new(frame)?;
            // SAFETY: CWIST returned a valid frame owned by us until destroyed.
            let f = unsafe { frame.as_ref() };
            let data = if f.payload.is_null() || f.payload_len == 0 {
                Vec::new()
            } else {
                // SAFETY: payload holds payload_len bytes while the frame lives.
                unsafe { std::slice::from_raw_parts(f.payload, f.payload_len) }.to_vec()
            };
            let opcode = f.opcode;
            // SAFETY: frame came from cwist_websocket_receive and is released once.
            unsafe { sys::cwist_websocket_frame_destroy(frame.as_ptr()) };
            if opcode == sys::CWIST_WS_FRAME_TEXT {
                return Some(match String::from_utf8(data) {
                    Ok(s) => Message::Text(s),
                    Err(e) => Message::Binary(e.into_bytes()),
                });
            }
            if opcode == sys::CWIST_WS_FRAME_BINARY {
                return Some(Message::Binary(data));
            }
        }
    }

    /// The upgrade request (method, path, query, headers, path
    /// parameters; no body), copied by CWIST at the upgrade and valid while
    /// the handler runs.
    pub fn request(&self) -> Option<Request<'_>> {
        // SAFETY: the connection is live for the handler call.
        let raw = unsafe { sys::cwist_websocket_request(self.raw.as_ptr()) };
        // SAFETY: CWIST keeps the copy alive until the connection is
        // destroyed, after the handler returns, and nothing modifies it.
        NonNull::new(raw.cast_mut()).map(|raw| unsafe { Request::from_raw(raw) })
    }

    /// Sends a text message.
    pub fn send_text(&mut self, text: &str) -> Result<(), Error> {
        self.send(sys::CWIST_WS_FRAME_TEXT, text.as_bytes())
    }

    /// Sends a binary message.
    pub fn send_binary(&mut self, data: &[u8]) -> Result<(), Error> {
        self.send(sys::CWIST_WS_FRAME_BINARY, data)
    }

    fn send(&mut self, opcode: sys::cwist_ws_opcode_t, data: &[u8]) -> Result<(), Error> {
        // SAFETY: the connection is live; data is read for the call only.
        let rc = unsafe {
            sys::cwist_websocket_send(self.raw.as_ptr(), opcode, data.as_ptr(), data.len())
        };
        if rc < 0 {
            Err(Error::Call("cwist_websocket_send"))
        } else {
            Ok(())
        }
    }
}

impl App {
    /// Registers a route for any method, with endpoint options and an
    /// optional name for `cwist_url_for`. [`App::get`] and friends are this
    /// with the default options and no name.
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
        let c_method = method_to_sys(method).ok_or(Error::Route {
            path: path.to_owned(),
        })?;
        let c_path = cstr(path, "route path")?;
        let c_name = name.map(|n| cstr(n, "route name")).transpose()?;
        let ctx = Box::into_raw(Box::new(RouteCtx {
            handler: Box::new(handler),
        }))
        .cast::<c_void>();
        // SAFETY: the app is live; CWIST copies path and name; ctx ownership
        // passes to CWIST on every outcome (released through drop_route_ctx).
        let err = unsafe {
            sys::cwist_app_route_ex(
                self.raw.as_ptr(),
                c_method,
                c_path.as_ptr(),
                c_name.as_ref().map_or(ptr::null(), |n| n.as_ptr()),
                opts.0 as sys::cwist_endpoint_opt_t,
                Some(route_trampoline),
                ctx,
                Some(drop_route_ctx),
            )
        };
        if consume(err) {
            Ok(())
        } else {
            Err(Error::Route {
                path: path.to_owned(),
            })
        }
    }

    /// Installs the global error handler, called for the errors CWIST
    /// generates itself (400 for an unusable target, 404, 405) when no
    /// per-status handler matches. Replaces (and drops) the previous one.
    pub fn on_error<F>(&mut self, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>, u16) + Send + Sync + 'static,
    {
        let ctx = Box::into_raw(Box::new(ErrorCtx {
            handler: Box::new(handler),
        }))
        .cast::<c_void>();
        // SAFETY: the app is live; ctx ownership passes to CWIST on every outcome.
        let err = unsafe {
            sys::cwist_app_set_error_handler_ex(
                self.raw.as_ptr(),
                Some(error_trampoline),
                ctx,
                Some(drop_error_ctx),
            )
        };
        if consume(err) {
            Ok(())
        } else {
            Err(Error::Call("cwist_app_set_error_handler_ex"))
        }
    }

    /// Installs the error handler for one status code; it wins over
    /// [`App::on_error`].
    pub fn on_status<F>(&mut self, status: u16, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>, u16) + Send + Sync + 'static,
    {
        let ctx = Box::into_raw(Box::new(ErrorCtx {
            handler: Box::new(handler),
        }))
        .cast::<c_void>();
        // SAFETY: as in on_error.
        let err = unsafe {
            sys::cwist_app_register_error_handler_ex(
                self.raw.as_ptr(),
                status as sys::cwist_http_status_t,
                Some(error_trampoline),
                ctx,
                Some(drop_error_ctx),
            )
        };
        if consume(err) {
            Ok(())
        } else {
            Err(Error::Call("cwist_app_register_error_handler_ex"))
        }
    }

    /// Registers a blocking WebSocket route. Middleware runs on the upgrade
    /// request first. The handler gets the connection after the 101.
    pub fn websocket<F>(&mut self, path: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&mut WebSocket<'_>) + Send + Sync + 'static,
    {
        let c_path = cstr(path, "WebSocket path")?;
        let ctx = Box::into_raw(Box::new(WsCtx {
            handler: Box::new(handler),
        }))
        .cast::<c_void>();
        // SAFETY: the app is live; CWIST copies the path; ctx ownership
        // passes to CWIST on every outcome.
        let err = unsafe {
            sys::cwist_app_ws_ex(
                self.raw.as_ptr(),
                c_path.as_ptr(),
                Some(ws_trampoline),
                ctx,
                Some(drop_ws_ctx),
            )
        };
        if consume(err) {
            Ok(())
        } else {
            Err(Error::Route {
                path: path.to_owned(),
            })
        }
    }

    /// Restricts the `Origin` values a WebSocket route accepts (exact
    /// origins or `"same-origin"`; RFC 6455 section 10.2). An empty list
    /// removes the restriction.
    pub fn ws_allow_origins(&mut self, path: &str, origins: &[&str]) -> Result<(), Error> {
        let c_path = cstr(path, "WebSocket path")?;
        let owned = origins
            .iter()
            .map(|o| cstr(o, "origin"))
            .collect::<Result<Vec<_>, _>>()?;
        let ptrs: Vec<*const c_char> = owned.iter().map(|o| o.as_ptr()).collect();
        // SAFETY: the app is live; CWIST copies the strings.
        let ok = unsafe {
            sys::cwist_app_ws_allow_origins(
                self.raw.as_ptr(),
                c_path.as_ptr(),
                if ptrs.is_empty() {
                    ptr::null()
                } else {
                    ptrs.as_ptr()
                },
                ptrs.len(),
            )
        };
        if ok {
            Ok(())
        } else {
            Err(Error::Route {
                path: path.to_owned(),
            })
        }
    }

    /// Turns RFC 7692 permessage-deflate on or off for one WebSocket route.
    pub fn ws_deflate(&mut self, path: &str, enabled: bool) -> Result<(), Error> {
        let c_path = cstr(path, "WebSocket path")?;
        // SAFETY: the app is live.
        if unsafe { sys::cwist_app_ws_set_deflate(self.raw.as_ptr(), c_path.as_ptr(), enabled) } {
            Ok(())
        } else {
            Err(Error::Route {
                path: path.to_owned(),
            })
        }
    }

    /// Serves the files under `directory` at `url_prefix`, with an optional
    /// `Cache-Control` value. Responses carry `ETag`, `Last-Modified` and
    /// answer conditional requests with 304.
    pub fn static_dir(
        &mut self,
        url_prefix: &str,
        directory: &str,
        cache_control: Option<&str>,
    ) -> Result<(), Error> {
        let prefix = cstr(url_prefix, "URL prefix")?;
        let dir = cstr(directory, "directory")?;
        let err = match cache_control {
            // SAFETY: the app is live; CWIST copies the strings.
            None => unsafe {
                sys::cwist_app_static(self.raw.as_ptr(), prefix.as_ptr(), dir.as_ptr())
            },
            Some(cc) => {
                let cc = cstr(cc, "Cache-Control")?;
                // SAFETY: as above.
                unsafe {
                    sys::cwist_app_static_with_cache(
                        self.raw.as_ptr(),
                        prefix.as_ptr(),
                        dir.as_ptr(),
                        cc.as_ptr(),
                    )
                }
            }
        };
        if consume(err) {
            Ok(())
        } else {
            Err(Error::Call("cwist_app_static"))
        }
    }
}

unsafe extern "C" fn error_trampoline(
    user_ctx: *mut c_void,
    req: *mut sys::cwist_http_request,
    res: *mut sys::cwist_http_response,
    status: sys::cwist_http_status_t,
) {
    let (Some(req), Some(res)) = (NonNull::new(req), NonNull::new(res)) else {
        return;
    };
    let ran = catch_leak(|| {
        // SAFETY: user_ctx is this handler's ErrorCtx, alive until its
        // destructor runs, which CWIST never does during a call.
        let ctx = unsafe { &*user_ctx.cast::<ErrorCtx>() };
        // SAFETY: CWIST keeps req and res alive and untouched for the call.
        let request = unsafe { Request::from_raw(req) };
        let mut response = unsafe { Response::from_raw(res) };
        (ctx.handler)(&request, &mut response, status as u16);
    });
    if !ran {
        // SAFETY: only res is touched, as in the route trampoline.
        let mut response = unsafe { Response::from_raw(res) };
        response.set_status(500);
        let _ = response.set_body("Internal Server Error");
    }
}

unsafe extern "C" fn drop_error_ctx(user_ctx: *mut c_void) {
    // SAFETY: user_ctx is the ErrorCtx boxed in on_error/on_status; CWIST
    // calls this exactly once.
    let _ = catch_leak(|| drop(unsafe { Box::from_raw(user_ctx.cast::<ErrorCtx>()) }));
}

unsafe extern "C" fn ws_trampoline(user_ctx: *mut c_void, ws: *mut sys::cwist_websocket) {
    let Some(ws) = NonNull::new(ws) else {
        return;
    };
    // A panic ends the handler; CWIST then closes the connection.
    let _ = catch_leak(|| {
        // SAFETY: user_ctx is this route's WsCtx, alive while the route is.
        let ctx = unsafe { &*user_ctx.cast::<WsCtx>() };
        // SAFETY: the connection is live and exclusively ours for the call.
        let mut conn = unsafe { WebSocket::from_raw(ws) };
        (ctx.handler)(&mut conn);
    });
}

unsafe extern "C" fn drop_ws_ctx(user_ctx: *mut c_void) {
    // SAFETY: user_ctx is the WsCtx boxed in websocket(); released once.
    let _ = catch_leak(|| drop(unsafe { Box::from_raw(user_ctx.cast::<WsCtx>()) }));
}

impl EndpointOpts {
    /// Whether any bit of `flag` is set (`cwist_endpoint_has`).
    pub fn contains(self, flag: EndpointOpts) -> bool {
        // SAFETY: a pure function of two integers.
        unsafe { sys::cwist_endpoint_has_extern(self.0, flag.0) }
    }
}

type PlainRoute = unsafe extern "C" fn(*mut sys::cwist_app, *const c_char, sys::cwist_handler_func);
type OptRoute = unsafe extern "C" fn(
    *mut sys::cwist_app,
    *const c_char,
    sys::cwist_handler_func,
    sys::cwist_endpoint_opt_t,
);
type NamedRoute = unsafe extern "C" fn(
    *mut sys::cwist_app,
    *const c_char,
    *const c_char,
    sys::cwist_handler_func,
);

/// The context-free C registrations of one method, or `None` for a method
/// that has none (`HEAD`, `OPTIONS`, `CONNECT`).
fn plain_routes(method: Method) -> Option<(PlainRoute, OptRoute, NamedRoute)> {
    Some(match method {
        Method::Get => (
            sys::cwist_app_get,
            sys::cwist_app_get_opt,
            sys::cwist_app_get_named,
        ),
        Method::Post => (
            sys::cwist_app_post,
            sys::cwist_app_post_opt,
            sys::cwist_app_post_named,
        ),
        Method::Put => (
            sys::cwist_app_put,
            sys::cwist_app_put_opt,
            sys::cwist_app_put_named,
        ),
        Method::Delete => (
            sys::cwist_app_delete,
            sys::cwist_app_delete_opt,
            sys::cwist_app_delete_named,
        ),
        Method::Patch => (
            sys::cwist_app_patch,
            sys::cwist_app_patch_opt,
            sys::cwist_app_patch_named,
        ),
        _ => return None,
    })
}

/// Context-free registrations: the handler is a function item or a closure
/// that captures nothing (anything else fails to compile). CWIST stores one
/// plain function pointer, so there is no allocation and nothing to
/// release; these are the Rust forms of `cwist_app_get()` and friends,
/// their `_opt` and `_named` variants, `cwist_app_use()`,
/// `cwist_app_set_error_handler()`, `cwist_app_register_error_handler()`,
/// `cwist_app_ws()` and `cwist_app_ws_opt()`. Panics are contained exactly
/// as for the closure forms.
///
/// The C functions return nothing, so a registration CWIST could not store
/// (out of memory) is not reported here. Only `GET`, `POST`, `PUT`,
/// `DELETE` and `PATCH` have these forms; other methods return
/// [`Error::Route`] (use [`App::route_with`]).
impl App {
    /// Registers a context-free route (`cwist_app_get()` and friends).
    ///
    /// ```
    /// use cwist::{App, Method, Request, Response};
    /// fn hello(_: &Request<'_>, res: &mut Response<'_>) {
    ///     let _ = res.set_body("hello");
    /// }
    /// let mut app = App::new()?;
    /// app.route_fn(Method::Get, "/hello", hello)?;
    /// # Ok::<(), cwist::Error>(())
    /// ```
    ///
    /// A closure with captures is rejected when the crate is built:
    ///
    /// ```compile_fail
    /// let mut app = cwist::App::new().unwrap();
    /// let status = 201u16;
    /// app.route_fn(cwist::Method::Get, "/", move |_, res| res.set_status(status))
    ///     .unwrap();
    /// ```
    pub fn route_fn<F>(&mut self, method: Method, path: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>) + Copy + Send + Sync + 'static,
    {
        let (plain, _, _) = plain_routes(method).ok_or(Error::Route {
            path: path.to_owned(),
        })?;
        let c_path = cstr(path, "route path")?;
        // SAFETY: the app is live; CWIST copies the path; the trampoline
        // carries no state.
        unsafe {
            plain(
                self.raw.as_ptr(),
                c_path.as_ptr(),
                crate::fnptr::handler(handler),
            )
        };
        Ok(())
    }

    /// As [`App::route_fn`], with endpoint options (`cwist_app_get_opt()`
    /// and friends).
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
        let (_, with_opts, _) = plain_routes(method).ok_or(Error::Route {
            path: path.to_owned(),
        })?;
        let c_path = cstr(path, "route path")?;
        // SAFETY: as in route_fn.
        unsafe {
            with_opts(
                self.raw.as_ptr(),
                c_path.as_ptr(),
                crate::fnptr::handler(handler),
                opts.0 as sys::cwist_endpoint_opt_t,
            )
        };
        Ok(())
    }

    /// As [`App::route_fn`], with a route name for [`App::url_for`]
    /// (`cwist_app_get_named()` and friends).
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
        let (_, _, named) = plain_routes(method).ok_or(Error::Route {
            path: path.to_owned(),
        })?;
        let c_path = cstr(path, "route path")?;
        let c_name = cstr(name, "route name")?;
        // SAFETY: as in route_fn; the name is copied too.
        unsafe {
            named(
                self.raw.as_ptr(),
                c_path.as_ptr(),
                c_name.as_ptr(),
                crate::fnptr::handler(handler),
            )
        };
        Ok(())
    }

    /// Appends a context-free middleware (`cwist_app_use()`).
    pub fn use_middleware_fn<F>(&mut self, middleware: F)
    where
        F: Fn(&mut Request<'_>, &mut Response<'_>, crate::Next<'_>) + Copy + Send + Sync + 'static,
    {
        // SAFETY: the app is live; the trampoline carries no state.
        unsafe { sys::cwist_app_use(self.raw.as_ptr(), crate::fnptr::middleware(middleware)) };
    }

    /// Installs a context-free global error handler
    /// (`cwist_app_set_error_handler()`). It takes precedence over a
    /// handler installed with [`App::on_error`].
    pub fn on_error_fn<F>(&mut self, handler: F)
    where
        F: Fn(&Request<'_>, &mut Response<'_>, u16) + Copy + Send + Sync + 'static,
    {
        // SAFETY: as in use_middleware_fn.
        unsafe {
            sys::cwist_app_set_error_handler(
                self.raw.as_ptr(),
                crate::fnptr::error_handler(handler),
            )
        };
    }

    /// Installs a context-free error handler for one status code
    /// (`cwist_app_register_error_handler()`).
    pub fn on_status_fn<F>(&mut self, status: u16, handler: F)
    where
        F: Fn(&Request<'_>, &mut Response<'_>, u16) + Copy + Send + Sync + 'static,
    {
        // SAFETY: as in use_middleware_fn.
        unsafe {
            sys::cwist_app_register_error_handler(
                self.raw.as_ptr(),
                status as sys::cwist_http_status_t,
                crate::fnptr::error_handler(handler),
            )
        };
    }

    /// Registers a context-free blocking WebSocket route (`cwist_app_ws()`).
    pub fn websocket_fn<F>(&mut self, path: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&mut WebSocket<'_>) + Copy + Send + Sync + 'static,
    {
        let c_path = cstr(path, "WebSocket path")?;
        // SAFETY: as in route_fn.
        unsafe {
            sys::cwist_app_ws(
                self.raw.as_ptr(),
                c_path.as_ptr(),
                crate::fnptr::websocket(handler),
            )
        };
        Ok(())
    }

    /// As [`App::websocket_fn`], with endpoint options (`cwist_app_ws_opt()`).
    pub fn websocket_fn_opt<F>(
        &mut self,
        path: &str,
        opts: EndpointOpts,
        handler: F,
    ) -> Result<(), Error>
    where
        F: Fn(&mut WebSocket<'_>) + Copy + Send + Sync + 'static,
    {
        let c_path = cstr(path, "WebSocket path")?;
        // SAFETY: as in route_fn.
        unsafe {
            sys::cwist_app_ws_opt(
                self.raw.as_ptr(),
                c_path.as_ptr(),
                crate::fnptr::websocket(handler),
                opts.0 as sys::cwist_endpoint_opt_t,
            )
        };
        Ok(())
    }

    /// As [`App::websocket`], with endpoint options (`cwist_app_ws_opt_ex()`).
    pub fn websocket_opt<F>(
        &mut self,
        path: &str,
        opts: EndpointOpts,
        handler: F,
    ) -> Result<(), Error>
    where
        F: Fn(&mut WebSocket<'_>) + Send + Sync + 'static,
    {
        let c_path = cstr(path, "WebSocket path")?;
        let ctx = Box::into_raw(Box::new(WsCtx {
            handler: Box::new(handler),
        }))
        .cast::<c_void>();
        // SAFETY: the app is live; CWIST copies the path; ctx ownership
        // passes to CWIST on every outcome.
        let err = unsafe {
            sys::cwist_app_ws_opt_ex(
                self.raw.as_ptr(),
                c_path.as_ptr(),
                Some(ws_trampoline),
                opts.0 as sys::cwist_endpoint_opt_t,
                ctx,
                Some(drop_ws_ctx),
            )
        };
        if consume(err) {
            Ok(())
        } else {
            Err(Error::Route {
                path: path.to_owned(),
            })
        }
    }
}
