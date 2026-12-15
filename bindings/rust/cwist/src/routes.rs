//! Route options and names, error handlers, WebSocket routes and static
//! directories for [`App`], on the context-carrying C registrations
//! (`cwist_app_route_ex`, `cwist_app_set_error_handler_ex`,
//! `cwist_app_register_error_handler_ex`, `cwist_app_ws_opt_ex`).

use crate::app::{drop_route_ctx, route_trampoline, RouteCtx};
use crate::http::{consume, Request, Response};
use crate::support::catch_leak;
use crate::{App, Error, Method};
use cwist_sys as sys;
use std::ffi::{c_void, CString};
use std::marker::PhantomData;
use std::os::raw::c_char;
use std::ptr::{self, NonNull};

fn cstr(s: &str, what: &'static str) -> Result<CString, Error> {
    CString::new(s).map_err(|_| Error::InteriorNul(what))
}

fn method_to_sys(method: Method) -> Option<sys::cwist_http_method_t> {
    Some(match method {
        Method::Get => sys::CWIST_HTTP_GET,
        Method::Post => sys::CWIST_HTTP_POST,
        Method::Put => sys::CWIST_HTTP_PUT,
        Method::Delete => sys::CWIST_HTTP_DELETE,
        Method::Patch => sys::CWIST_HTTP_PATCH,
        Method::Head => sys::CWIST_HTTP_HEAD,
        Method::Options => sys::CWIST_HTTP_OPTIONS,
        Method::Connect => sys::CWIST_HTTP_CONNECT,
        Method::Unknown => return None,
    })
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

impl WebSocket<'_> {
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
            sys::cwist_app_ws_opt_ex(
                self.raw.as_ptr(),
                c_path.as_ptr(),
                Some(ws_trampoline),
                0,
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
        let mut conn = WebSocket {
            raw: ws,
            _conn: PhantomData,
        };
        (ctx.handler)(&mut conn);
    });
}

unsafe extern "C" fn drop_ws_ctx(user_ctx: *mut c_void) {
    // SAFETY: user_ctx is the WsCtx boxed in websocket(); released once.
    let _ = catch_leak(|| drop(unsafe { Box::from_raw(user_ctx.cast::<WsCtx>()) }));
}
