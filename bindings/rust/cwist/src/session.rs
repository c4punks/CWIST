//! Per-request state the built-in middleware attaches to a request: signed
//! cookie sessions, flash messages, the CSRF token and JWT claims.

use crate::http::c_str;
use crate::support::{check, cstr, opt_cstr, opt_ptr, rc, take_cwist_str};
use crate::{App, Error, Request, Response};
use cwist_sys as sys;
use std::marker::PhantomData;
use std::ptr::NonNull;

/// The signed cookie session of the current request.
///
/// The request owns the session and destroys it with itself; this handle
/// only borrows it. Values are returned as owned strings, because several
/// handles to one session can exist and a `set` through one would move the
/// storage under another. Neither `Send` nor `Sync`.
pub struct Session<'r> {
    raw: NonNull<sys::cwist_session_t>,
    _request: PhantomData<&'r sys::cwist_http_request>,
}

impl Session<'_> {
    /// The value stored under `key`.
    pub fn get(&self, key: &str) -> Option<String> {
        let key = cstr(key, "session key").ok()?;
        // SAFETY: the session is live for the request; the value is copied
        // before any other call can change it.
        unsafe { c_str(sys::cwist_session_get(self.raw.as_ptr(), key.as_ptr())) }.map(str::to_owned)
    }

    /// Stores `value` under `key`. The session is then written back to the
    /// cookie when the middleware (or [`Session::commit`]) commits it.
    pub fn set(&self, key: &str, value: &str) -> Result<(), Error> {
        let key = cstr(key, "session key")?;
        let value = cstr(value, "session value")?;
        // SAFETY: the session is live; both strings are copied.
        rc(
            unsafe { sys::cwist_session_set(self.raw.as_ptr(), key.as_ptr(), value.as_ptr()) },
            "cwist_session_set",
        )
    }

    /// Removes `key`.
    pub fn delete(&self, key: &str) -> Result<(), Error> {
        let key = cstr(key, "session key")?;
        // SAFETY: the session is live.
        unsafe { sys::cwist_session_delete(self.raw.as_ptr(), key.as_ptr()) };
        Ok(())
    }

    /// Marks the session for destruction: the commit clears the cookie and
    /// the server no longer accepts the old one.
    pub fn invalidate(&self) {
        // SAFETY: the session is live.
        unsafe { sys::cwist_session_invalidate(self.raw.as_ptr()) };
    }

    /// Writes the session to the response cookie. The session middleware
    /// does this after the handler; call it yourself only for a session
    /// started with [`Request::start_session`] on an app without that
    /// middleware. An unmodified session writes no cookie. Fails when the
    /// signed session would exceed the 4096-byte cookie limit.
    pub fn commit(&self, res: &mut Response<'_>) -> Result<(), Error> {
        let res = res.live()?;
        // SAFETY: session and response are live.
        rc(
            unsafe { sys::cwist_session_commit(self.raw.as_ptr(), res) },
            "cwist_session_commit",
        )
    }
}

/// A session taken off its request with [`Request::detach_session`], for
/// work that outlives the handler (a deferred response, another thread).
///
/// This value owns the session and destroys it on drop, at any time, also
/// after the app is gone. The session middleware no longer commits it:
/// call [`OwnedSession::commit`] to write the cookie.
///
/// `Send` but not `Sync`: one thread at a time may use it.
pub struct OwnedSession {
    raw: NonNull<sys::cwist_session_t>,
    /// The app that started the session. A commit reads its signing
    /// secret and cookie settings; the pointer is only compared here.
    app: *mut sys::cwist_app,
}

// SAFETY: a detached session has no back-reference to its request and no
// thread affinity; its storage is CWIST heap memory that any thread may
// use and free, one at a time. The app pointer is never dereferenced by
// this type.
unsafe impl Send for OwnedSession {}

impl OwnedSession {
    fn view(&self) -> Session<'_> {
        Session {
            raw: self.raw,
            _request: PhantomData,
        }
    }

    /// The value stored under `key`.
    pub fn get(&self, key: &str) -> Option<String> {
        self.view().get(key)
    }

    /// Stores `value` under `key`.
    pub fn set(&mut self, key: &str, value: &str) -> Result<(), Error> {
        self.view().set(key, value)
    }

    /// Removes `key`.
    pub fn delete(&mut self, key: &str) -> Result<(), Error> {
        self.view().delete(key)
    }

    /// Marks the session for destruction; see [`Session::invalidate`].
    pub fn invalidate(&mut self) {
        self.view().invalidate();
    }

    /// Writes the session to the response cookie of a request served by
    /// the same app; see [`Session::commit`]. Nothing else commits a
    /// detached session. Fails when `req` is not being served by the app
    /// that started the session (which proves that app is alive).
    ///
    /// Limitation: this check compares raw `cwist_app` pointers
    /// (`app != self.app`). If the original `App` was dropped and a new `App`
    /// happened to be allocated at the exact same address, pointer equality
    /// cannot detect the reuse; closing that ABA gap requires a generation
    /// token in the C API.
    pub fn commit(&self, req: &Request<'_>, res: &mut Response<'_>) -> Result<(), Error> {
        // SAFETY: the request is live.
        let app = unsafe { sys::cwist_http_request_app(req.raw().as_ptr()) };
        if app.is_null() || app != self.app {
            return Err(Error::Call("cwist_session_commit"));
        }
        self.view().commit(res)
    }

    /// Writes the session to a response cookie without a request at hand,
    /// for a deferred response.
    ///
    /// # Safety
    /// The [`App`] that served the request this session was detached from
    /// has not been dropped.
    pub unsafe fn commit_unchecked(&self, res: &mut Response<'_>) -> Result<(), Error> {
        self.view().commit(res)
    }
}

impl Drop for OwnedSession {
    fn drop(&mut self) {
        // SAFETY: the session was detached, so this value is its only
        // owner; it is destroyed exactly once.
        unsafe { sys::cwist_session_destroy(self.raw.as_ptr()) };
    }
}

impl Request<'_> {
    /// Takes the session off this request: the request and the session
    /// middleware forget it, and the returned value owns it. `None` when
    /// the request has no session. A later [`Request::session`] on this
    /// request returns `None`.
    ///
    /// Takes the request mutably so that no [`Session`] borrowed from it
    /// is still in use: call it from a middleware, which has the request
    /// mutably. The flash helpers do nothing for the rest of the request.
    pub fn detach_session(&mut self) -> Option<OwnedSession> {
        // SAFETY: the request is live; a non-NULL result is owned by the
        // caller, and the exclusive borrow means no Session view of it
        // exists.
        let app = unsafe { sys::cwist_http_request_app(self.raw().as_ptr()) };
        // SAFETY: as above.
        NonNull::new(unsafe { sys::cwist_session_detach(self.raw().as_ptr()) })
            .map(|raw| OwnedSession { raw, app })
    }

    /// The session the session middleware
    /// ([`middleware::session`](crate::middleware::session)) loaded for
    /// this request, or one started with [`Request::start_session`].
    pub fn session(&self) -> Option<Session<'_>> {
        // SAFETY: from_raw's contract; the field holds NULL or the
        // request-owned session.
        let raw = unsafe { self.raw().as_ref() }.session;
        NonNull::new(raw.cast()).map(|raw| Session {
            raw,
            _request: PhantomData,
        })
    }

    /// Loads the session from the request cookie, or creates an empty one,
    /// on an app that does not run the session middleware. The request owns
    /// the result; a second call returns the same session. `None` outside a
    /// dispatch (no owning app) or when allocation fails. Call
    /// [`Session::commit`] before the handler returns.
    pub fn start_session(&self, res: &mut Response<'_>) -> Option<Session<'_>> {
        if let Some(existing) = self.session() {
            return Some(existing);
        }
        let res = res.live().ok()?;
        // SAFETY: the request is live; the result is NULL or the live app
        // that is dispatching it.
        let app = unsafe { sys::cwist_http_request_app(self.raw().as_ptr()) };
        // SAFETY: request and response are the live pair of this call; the
        // session is attached to the request, which destroys it.
        let raw = unsafe { sys::cwist_session_start(app, self.raw().as_ptr(), res) };
        NonNull::new(raw).map(|raw| Session {
            raw,
            _request: PhantomData,
        })
    }

    /// Stores a one-time flash message on the request and, when a session
    /// is active, in the session, so it survives one redirect.
    pub fn flash_set(&self, key: &str, value: &str) -> Result<(), Error> {
        let key = cstr(key, "flash key")?;
        let value = cstr(value, "flash value")?;
        // SAFETY: the request is live; both strings are copied. The flash
        // map is separate from every field the borrowing getters return.
        unsafe { sys::cwist_flash_set(self.raw().as_ptr(), key.as_ptr(), value.as_ptr()) };
        Ok(())
    }

    /// Takes a flash message: it is returned once and then gone.
    pub fn flash_get(&self, key: &str) -> Option<String> {
        let key = cstr(key, "flash key").ok()?;
        // SAFETY: the request is live; the result is a cwist_alloc string
        // whose ownership passes to the caller, freed by take_cwist_str.
        let value = unsafe {
            take_cwist_str(sys::cwist_flash_get(self.raw().as_ptr(), key.as_ptr()).cast_mut())
        }?;
        String::from_utf8(value).ok()
    }

    /// Reads a flash message without consuming it.
    pub fn flash_peek(&self, key: &str) -> Option<String> {
        let key = cstr(key, "flash key").ok()?;
        // SAFETY: the request is live; the value is copied at once.
        unsafe { c_str(sys::cwist_flash_peek(self.raw().as_ptr(), key.as_ptr())) }
            .map(str::to_owned)
    }

    /// Takes every flash message as one JSON object (`{"key":"value"}`).
    /// `None` when there are none.
    pub fn flash_pop_all_json(&self) -> Option<String> {
        // SAFETY: the request is live; the result is a cwist_alloc string.
        let json = unsafe { take_cwist_str(sys::cwist_flash_pop_all_json(self.raw().as_ptr())) }?;
        String::from_utf8(json).ok()
    }

    /// The CSRF token of this request, set by
    /// [`middleware::csrf`](crate::middleware::csrf); render it into forms
    /// (`_csrf` field) or send it back as `X-CSRF-Token`.
    pub fn csrf_token(&self) -> Option<&str> {
        // SAFETY: the request is live and owns the token.
        unsafe { c_str(sys::cwist_csrf_token(self.raw().as_ptr())) }
    }

    /// Generates a fresh signed CSRF token, updates this request so
    /// [`Request::csrf_token`] returns the new value, and sets the
    /// `Set-Cookie` header on `res`.
    ///
    /// Takes `&mut self` so no `&str` borrowed from an earlier
    /// [`Request::csrf_token`] call can remain live across the rotation.
    pub fn rotate_csrf_token(&mut self, res: &mut Response<'_>) -> Result<(), Error> {
        let res = res.live()?;
        // SAFETY: request and response are live and exclusively borrowed.
        check(
            unsafe { sys::cwist_csrf_rotate_token(self.raw().as_ptr(), res) },
            "cwist_csrf_rotate_token",
        )
    }

    /// The whole payload of the JWT that
    /// [`middleware::jwt_auth`](crate::middleware::jwt_auth) verified for
    /// this request, as compact JSON. `None` when the request is not
    /// behind that middleware.
    pub fn jwt_claims_json(&self) -> Option<String> {
        // SAFETY: the request is live; the claims are NULL or live until
        // the middleware chain returns; the payload is only printed.
        unsafe {
            let claims = sys::cwist_mw_jwt_get_claims(self.raw().as_ptr());
            if claims.is_null() {
                return None;
            }
            crate::support::print_json(crate::jwt::payload(claims))
        }
    }

    /// One claim of any type of the verified JWT as compact JSON; see
    /// [`Claims::get_json`](crate::Claims::get_json).
    pub fn jwt_claim_json(&self, key: &str) -> Option<String> {
        // SAFETY: as in jwt_claims_json; a NULL claims object gives None.
        unsafe { crate::jwt::claim_json(sys::cwist_mw_jwt_get_claims(self.raw().as_ptr()), key) }
    }

    /// A whole-number claim of the verified JWT, such as `exp`.
    pub fn jwt_claim_i64(&self, key: &str) -> Option<i64> {
        // SAFETY: as in jwt_claims_json.
        unsafe { crate::jwt::claim_f64(sys::cwist_mw_jwt_get_claims(self.raw().as_ptr()), key) }
            .and_then(crate::jwt::whole)
    }

    /// One string claim of the JWT that
    /// [`middleware::jwt_auth`](crate::middleware::jwt_auth) verified for
    /// this request. `None` when the request is not behind that middleware
    /// or the claim is absent.
    pub fn jwt_claim(&self, key: &str) -> Option<&str> {
        let key = cstr(key, "claim name").ok()?;
        // SAFETY: the request is live; the claims are released when the
        // middleware chain returns, after every borrow of this request.
        unsafe {
            let claims = sys::cwist_mw_jwt_get_claims(self.raw().as_ptr());
            if claims.is_null() {
                return None;
            }
            c_str(sys::cwist_jwt_claims_get(claims, key.as_ptr()))
        }
    }
}

impl App {
    /// Sets the HMAC-SHA256 secret that signs session cookies and CSRF
    /// tokens (32 bytes or more recommended). `None` generates a random
    /// one, which invalidates sessions at every restart. The secret is
    /// copied.
    pub fn use_session(&mut self, secret: Option<&str>) -> Result<(), Error> {
        let secret = opt_cstr(secret, "session secret")?;
        // SAFETY: the app is live; the secret is copied.
        rc(
            unsafe { sys::cwist_app_use_session(self.raw.as_ptr(), opt_ptr(&secret)) },
            "cwist_app_use_session",
        )
    }

    /// Sets the session cookie name (default `cwist_session`).
    pub fn set_session_name(&mut self, name: &str) -> Result<(), Error> {
        let name = cstr(name, "session cookie name")?;
        // SAFETY: the app is live; the name is copied.
        unsafe { sys::cwist_app_set_session_name(self.raw.as_ptr(), name.as_ptr()) };
        Ok(())
    }

    /// Sets the session lifetime in seconds (default one day). The expiry
    /// is authenticated in the cookie and enforced by the server.
    pub fn set_session_max_age(&mut self, seconds: i32) {
        // SAFETY: the app is live.
        unsafe { sys::cwist_app_set_session_max_age(self.raw.as_ptr(), seconds) };
    }
}
