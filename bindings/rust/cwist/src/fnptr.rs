//! Context-free C callbacks from zero-sized Rust callables.
//!
//! The plain CWIST registrations (`cwist_app_get`, `cwist_app_use`,
//! `cwist_mux_handle`, ...) take a bare C function pointer and no context.
//! A Rust function item or a closure that captures nothing is a zero-sized
//! value whose whole identity is its type, so a generic `extern "C"`
//! trampoline monomorphized for that type can call it without any stored
//! state: no global, no table, no allocation and nothing to destroy.

use crate::app::Next;
use crate::http::{Request, Response};
use crate::routes::WebSocket;
use crate::support::catch_leak;
use cwist_sys as sys;
use std::marker::PhantomData;
use std::ptr::NonNull;

struct AssertZeroSized<F>(PhantomData<F>);

impl<F> AssertZeroSized<F> {
    const OK: () = assert!(
        std::mem::size_of::<F>() == 0,
        "this registration takes a function item or a closure that captures nothing; \
         use the closure-taking method for a handler with state"
    );
}

/// Fails the build when `F` has a size, and proves an `F` exists.
fn witness<F: Copy>(_f: F) {
    #[allow(clippy::let_unit_value)]
    let () = AssertZeroSized::<F>::OK;
}

/// Produces the one value of the zero-sized `F`.
///
/// # Safety
/// `F` is zero-sized and `Copy`, and a value of it has existed (checked by
/// [`witness`] when the trampoline was handed to C), so this is a copy of
/// that value: a zero-sized type has no bytes to initialize.
unsafe fn conjure<F: Copy>() -> F {
    // SAFETY: guaranteed by the caller; reading a zero-sized value needs
    // only a non-null aligned pointer.
    unsafe { NonNull::<F>::dangling().as_ptr().read() }
}

fn answer_500(res: NonNull<sys::cwist_http_response>) {
    // SAFETY: res is the live response of the running call; only it is
    // touched. Failures are ignored: this is already the error path.
    let mut response = unsafe { Response::from_raw(res) };
    response.set_status(500);
    let _ = response.set_body("Internal Server Error");
}

/// A `cwist_handler_func` that calls `f`. A panic answers 500.
pub(crate) fn handler<F>(f: F) -> sys::cwist_handler_func
where
    F: Fn(&Request<'_>, &mut Response<'_>) + Copy + Send + Sync + 'static,
{
    unsafe extern "C" fn tramp<F>(
        req: *mut sys::cwist_http_request,
        res: *mut sys::cwist_http_response,
    ) where
        F: Fn(&Request<'_>, &mut Response<'_>) + Copy + Send + Sync + 'static,
    {
        let (Some(req), Some(res)) = (NonNull::new(req), NonNull::new(res)) else {
            return;
        };
        let ran = catch_leak(|| {
            // SAFETY: see conjure; CWIST keeps req and res alive and
            // untouched for the call.
            let (f, request, mut response) = unsafe {
                (
                    conjure::<F>(),
                    Request::from_raw(req),
                    Response::from_raw(res),
                )
            };
            f(&request, &mut response);
        });
        if !ran {
            answer_500(res);
        }
    }
    witness(f);
    Some(tramp::<F>)
}

/// A `cwist_middleware_func` that calls `f`. A panic answers 500 without
/// continuing the chain.
pub(crate) fn middleware<F>(f: F) -> sys::cwist_middleware_func
where
    F: Fn(&mut Request<'_>, &mut Response<'_>, Next<'_>) + Copy + Send + Sync + 'static,
{
    unsafe extern "C" fn tramp<F>(
        req: *mut sys::cwist_http_request,
        res: *mut sys::cwist_http_response,
        next: sys::cwist_handler_func,
    ) where
        F: Fn(&mut Request<'_>, &mut Response<'_>, Next<'_>) + Copy + Send + Sync + 'static,
    {
        let (Some(req), Some(res)) = (NonNull::new(req), NonNull::new(res)) else {
            return;
        };
        let ran = catch_leak(|| {
            // SAFETY: as in handler; `next` is the chain function of this call.
            let (f, mut request, mut response) = unsafe {
                (
                    conjure::<F>(),
                    Request::from_raw(req),
                    Response::from_raw(res),
                )
            };
            f(&mut request, &mut response, Next::new(next, req, res));
        });
        if !ran {
            answer_500(res);
        }
    }
    witness(f);
    Some(tramp::<F>)
}

/// A `cwist_error_handler_func` that calls `f`. A panic answers 500.
pub(crate) fn error_handler<F>(f: F) -> sys::cwist_error_handler_func
where
    F: Fn(&Request<'_>, &mut Response<'_>, u16) + Copy + Send + Sync + 'static,
{
    unsafe extern "C" fn tramp<F>(
        req: *mut sys::cwist_http_request,
        res: *mut sys::cwist_http_response,
        status: sys::cwist_http_status_t,
    ) where
        F: Fn(&Request<'_>, &mut Response<'_>, u16) + Copy + Send + Sync + 'static,
    {
        let (Some(req), Some(res)) = (NonNull::new(req), NonNull::new(res)) else {
            return;
        };
        let ran = catch_leak(|| {
            // SAFETY: as in handler.
            let (f, request, mut response) = unsafe {
                (
                    conjure::<F>(),
                    Request::from_raw(req),
                    Response::from_raw(res),
                )
            };
            f(&request, &mut response, status as u16);
        });
        if !ran {
            answer_500(res);
        }
    }
    witness(f);
    Some(tramp::<F>)
}

/// A `cwist_ws_handler_func` that calls `f`. A panic ends the handler;
/// CWIST then closes the connection.
pub(crate) fn websocket<F>(f: F) -> sys::cwist_ws_handler_func
where
    F: Fn(&mut WebSocket<'_>) + Copy + Send + Sync + 'static,
{
    unsafe extern "C" fn tramp<F>(ws: *mut sys::cwist_websocket)
    where
        F: Fn(&mut WebSocket<'_>) + Copy + Send + Sync + 'static,
    {
        let Some(ws) = NonNull::new(ws) else {
            return;
        };
        catch_leak(|| {
            // SAFETY: see conjure; the connection is live for the call.
            let (f, mut conn) = unsafe { (conjure::<F>(), WebSocket::from_raw(ws)) };
            f(&mut conn);
        });
    }
    witness(f);
    Some(tramp::<F>)
}
