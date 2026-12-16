//! The standalone mux router: method and path routing without an [`App`],
//! with route groups and per-route middleware.
//!
//! Handlers are closures the router owns ([`Router::handle`]) or plain
//! functions ([`Router::handle_fn`]). Route middleware is a plain C
//! function pointer with no context, so it is a function item or a closure
//! that captures nothing (see [`App::route_fn`](crate::App::route_fn)).

use crate::app::{drop_route_ctx, route_trampoline, RouteCtx};
use crate::http::{ParsedRequest, Request, Response};
use crate::support::cstr;
use crate::{Error, Method, Next};
use cwist_sys as sys;
use std::marker::PhantomData;
use std::ptr::NonNull;

/// A router, destroyed with its routes on drop. Neither `Send` nor `Sync`.
pub struct Router {
    raw: NonNull<sys::cwist_mux_router>,
}

/// One registered route, borrowed from its [`Router`].
pub struct Route<'r> {
    raw: NonNull<sys::cwist_mux_route>,
    _router: PhantomData<&'r mut Router>,
}

/// A path prefix under which routes are registered; borrows its
/// [`Router`] and is released on drop (its routes stay).
pub struct Group<'r> {
    raw: NonNull<sys::cwist_mux_group>,
    _router: PhantomData<&'r mut Router>,
}

impl Router {
    /// Creates an empty router.
    pub fn new() -> Result<Router, Error> {
        // SAFETY: no preconditions; NULL means allocation failed.
        NonNull::new(unsafe { sys::cwist_mux_router_create() })
            .map(|raw| Router { raw })
            .ok_or(Error::Call("cwist_mux_router_create"))
    }

    /// Registers the closure `handler` for `method` and `path`, which may
    /// contain `:param` segments or end with `*`. Registering the same
    /// method and path again adds a second route; the first one keeps
    /// serving.
    ///
    /// The router owns the closure and drops it exactly once: when the
    /// router is dropped, or before this returns an error. It runs on
    /// whichever thread calls [`Router::serve`]. A panic in it answers
    /// 500.
    pub fn handle<F>(&mut self, method: Method, path: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>) + Send + Sync + 'static,
    {
        let path = cstr(path, "route path")?;
        let ctx = Box::into_raw(Box::new(RouteCtx {
            handler: Box::new(handler),
        }))
        .cast();
        // SAFETY: the router is live; the path is copied; the router owns
        // ctx from here and calls drop_route_ctx exactly once, at its
        // destroy or right away when the registration fails.
        let registered = unsafe {
            sys::cwist_mux_handle_ex(
                self.raw.as_ptr(),
                method.to_sys(),
                path.as_ptr(),
                Some(route_trampoline),
                ctx,
                Some(drop_route_ctx),
            )
        };
        if registered {
            Ok(())
        } else {
            Err(Error::Call("cwist_mux_handle_ex"))
        }
    }

    /// Registers a plain function for `method` and `path`; see
    /// [`Router::handle`] for the path syntax.
    pub fn handle_fn<F>(&mut self, method: Method, path: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>) + Copy + Send + Sync + 'static,
    {
        let path = cstr(path, "route path")?;
        // SAFETY: the router is live; the path is copied; the trampoline
        // carries no state.
        unsafe {
            sys::cwist_mux_handle(
                self.raw.as_ptr(),
                method.to_sys(),
                path.as_ptr(),
                crate::fnptr::handler(handler),
            )
        };
        Ok(())
    }

    /// The route that would serve `method` and `path`, for attaching
    /// middleware.
    pub fn find_route(&mut self, method: Method, path: &str) -> Option<Route<'_>> {
        let path = cstr(path, "route path").ok()?;
        // SAFETY: the router is live; the route belongs to it and lives as
        // long as it does.
        NonNull::new(unsafe {
            sys::cwist_mux_find_route(self.raw.as_ptr(), method.to_sys(), path.as_ptr())
        })
        .map(|raw| Route {
            raw,
            _router: PhantomData,
        })
    }

    /// A group that registers routes under `prefix`.
    pub fn group(&mut self, prefix: &str) -> Result<Group<'_>, Error> {
        let prefix = cstr(prefix, "group prefix")?;
        // SAFETY: the router is live and outlives the group; the prefix is
        // copied.
        NonNull::new(unsafe { sys::cwist_mux_group_create(self.raw.as_ptr(), prefix.as_ptr()) })
            .map(|raw| Group {
                raw,
                _router: PhantomData,
            })
            .ok_or(Error::Call("cwist_mux_group_create"))
    }

    /// Dispatches `req` to the matching route and its middleware, filling
    /// `res`. Returns `false` when no route matched (answer 404 yourself).
    /// Handlers cannot defer here.
    pub fn serve(&self, req: &mut ParsedRequest, res: &mut Response<'_>) -> bool {
        let Ok(res) = res.live() else {
            return false;
        };
        let _in_memory = crate::async_response::InMemoryDispatch::enter();
        // SAFETY: router, request and response are live and exclusively
        // borrowed for the call.
        unsafe { sys::cwist_mux_serve(self.raw.as_ptr(), req.raw().as_ptr(), res) }
    }
}

impl Drop for Router {
    fn drop(&mut self) {
        // SAFETY: the router is live and owned by this value.
        unsafe { sys::cwist_mux_router_destroy(self.raw.as_ptr()) };
    }
}

impl Route<'_> {
    /// Attaches a middleware to this route. Middleware runs in the order
    /// it was attached.
    pub fn use_middleware_fn<F>(&mut self, middleware: F)
    where
        F: Fn(&mut Request<'_>, &mut Response<'_>, Next<'_>) + Copy + Send + Sync + 'static,
    {
        // SAFETY: the route is live (its router is borrowed); the
        // trampoline carries no state.
        unsafe {
            sys::cwist_mux_route_use(self.raw.as_ptr(), crate::fnptr::middleware(middleware))
        };
    }
}

impl Group<'_> {
    /// Registers the closure `handler` under the group prefix; prefix and
    /// `path` are joined with exactly one `/`. The router owns the closure
    /// as for [`Router::handle`].
    pub fn handle<F>(&mut self, method: Method, path: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>) + Send + Sync + 'static,
    {
        let path = cstr(path, "route path")?;
        let ctx = Box::into_raw(Box::new(RouteCtx {
            handler: Box::new(handler),
        }))
        .cast();
        // SAFETY: the group and its router are live; the path is copied
        // during the call; the router owns ctx as in Router::handle.
        let registered = unsafe {
            sys::cwist_mux_group_handle_ex(
                self.raw.as_ptr(),
                method.to_sys(),
                path.as_ptr(),
                Some(route_trampoline),
                ctx,
                Some(drop_route_ctx),
            )
        };
        if registered {
            Ok(())
        } else {
            Err(Error::Call("cwist_mux_group_handle_ex"))
        }
    }

    /// Registers a plain function under the group prefix; see
    /// [`Group::handle`].
    pub fn handle_fn<F>(&mut self, method: Method, path: &str, handler: F) -> Result<(), Error>
    where
        F: Fn(&Request<'_>, &mut Response<'_>) + Copy + Send + Sync + 'static,
    {
        let path = cstr(path, "route path")?;
        // SAFETY: the group and its router are live; the path is copied.
        unsafe {
            sys::cwist_mux_group_handle(
                self.raw.as_ptr(),
                method.to_sys(),
                path.as_ptr(),
                crate::fnptr::handler(handler),
            )
        };
        Ok(())
    }
}

impl Drop for Group<'_> {
    fn drop(&mut self) {
        // SAFETY: the group is live and owned by this value; its routes
        // belong to the router.
        unsafe { sys::cwist_mux_group_destroy(self.raw.as_ptr()) };
    }
}
