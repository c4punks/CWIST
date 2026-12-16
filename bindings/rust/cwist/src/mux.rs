//! The standalone mux router: method and path routing without an [`App`],
//! with route groups and per-route middleware.
//!
//! The mux takes plain C function pointers with no context, so handlers
//! and middleware are function items or closures that capture nothing (see
//! [`App::route_fn`](crate::App::route_fn)).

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

    /// Registers `handler` for `method` and `path`, which may contain
    /// `:param` segments or end with `*`.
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
    /// Registers `handler` under the group prefix; prefix and `path` are
    /// joined with exactly one `/`.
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
