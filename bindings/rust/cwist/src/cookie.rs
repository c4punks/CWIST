//! Cookies: parsing a `Cookie` header, encoding values and writing
//! `Set-Cookie` headers.

use crate::http::c_str;
use crate::query::QueryMap;
use crate::support::{check, cstr, opt_cstr, opt_ptr, rc, take_cwist_str};
use crate::{Error, Request, Response};
use cwist_sys as sys;
use std::ffi::CString;
use std::os::raw::c_int;

/// `SameSite` attribute of a cookie.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SameSite {
    /// `SameSite=Strict`
    Strict,
    /// `SameSite=Lax`
    Lax,
    /// `SameSite=None` (browsers require `Secure` with it)
    None,
}

impl SameSite {
    /// The attribute value as a static NUL-terminated string.
    fn as_ptr(self) -> *const std::os::raw::c_char {
        let text: &'static [u8] = match self {
            SameSite::Strict => b"Strict\0",
            SameSite::Lax => b"Lax\0",
            SameSite::None => b"None\0",
        };
        text.as_ptr().cast()
    }
}

/// Attributes of a cookie written with [`Response::set_cookie`] or removed
/// with [`Response::delete_cookie_with`].
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct CookieOptions {
    /// `Path` attribute.
    pub path: Option<String>,
    /// `Domain` attribute.
    pub domain: Option<String>,
    /// `Max-Age` in seconds; `None` (or a value that is not positive) omits it.
    pub max_age_seconds: Option<i32>,
    /// `HttpOnly` attribute.
    pub http_only: bool,
    /// `Secure` attribute.
    pub secure: bool,
    /// `SameSite` attribute.
    pub same_site: Option<SameSite>,
}

/// The C view of a [`CookieOptions`], with the strings it points into.
struct RawOptions {
    raw: sys::cwist_cookie_options,
    _path: Option<CString>,
    _domain: Option<CString>,
}

impl CookieOptions {
    fn to_raw(&self) -> Result<RawOptions, Error> {
        let path = opt_cstr(self.path.as_deref(), "cookie path")?;
        let domain = opt_cstr(self.domain.as_deref(), "cookie domain")?;
        Ok(RawOptions {
            raw: sys::cwist_cookie_options {
                path: opt_ptr(&path),
                domain: opt_ptr(&domain),
                max_age_seconds: self.max_age_seconds.unwrap_or(0) as c_int,
                http_only: self.http_only,
                secure: self.secure,
                same_site: self.same_site.map_or(std::ptr::null(), SameSite::as_ptr),
            },
            _path: path,
            _domain: domain,
        })
    }
}

/// The cookies of one `Cookie` header, percent-decoded; the first
/// occurrence of a name wins. Owned; lookups borrow it.
pub struct Cookies {
    map: QueryMap<'static>,
}

impl Cookies {
    /// Parses a `Cookie` header value (`a=1; b=2`).
    pub fn parse(header: &str) -> Result<Cookies, Error> {
        let header = cstr(header, "Cookie header")?;
        let map = QueryMap::new()?;
        // SAFETY: the map is live; CWIST copies what it keeps.
        unsafe { sys::cwist_cookie_parse(map.as_ptr(), header.as_ptr()) };
        Ok(Cookies { map })
    }

    /// The decoded value of cookie `name`.
    pub fn get(&self, name: &str) -> Option<&str> {
        let name = CString::new(name).ok()?;
        // SAFETY: the map is live; the value is owned by it.
        unsafe { c_str(sys::cwist_cookie_get(self.map.as_ptr(), name.as_ptr())) }
    }

    /// Every cookie as `(name, value)` pairs, sorted by name.
    pub fn pairs(&self) -> Vec<(String, String)> {
        self.map.pairs()
    }
}

/// Percent-encodes `value` for use as a cookie value.
pub fn cookie_encode(value: &str) -> Result<String, Error> {
    let value = cstr(value, "cookie value")?;
    // SAFETY: value is a valid C string; the result is a cwist_alloc buffer
    // that take_cwist_str copies and frees.
    let out = unsafe { take_cwist_str(sys::cwist_cookie_encode(value.as_ptr())) }
        .ok_or(Error::Call("cwist_cookie_encode"))?;
    String::from_utf8(out).map_err(|_| Error::Utf8)
}

/// Percent-decodes a cookie value. `None` for an encoded NUL (`%00`).
pub fn cookie_decode(value: &str) -> Option<Vec<u8>> {
    let c_value = CString::new(value).ok()?;
    // Decoding never grows the text, so len + 1 bytes hold any result.
    let mut out = vec![0u8; value.len() + 1];
    // SAFETY: out is writable for its length; CWIST writes at most that.
    let n =
        unsafe { sys::cwist_cookie_decode(c_value.as_ptr(), out.as_mut_ptr().cast(), out.len()) };
    out.truncate(usize::try_from(n).ok()?);
    Some(out)
}

impl Request<'_> {
    /// The request's cookies, parsed from its `Cookie` header. A request
    /// without that header gives an empty set.
    pub fn cookies(&self) -> Result<Cookies, Error> {
        Cookies::parse(self.header("Cookie").unwrap_or(""))
    }
}

impl Response<'_> {
    /// Adds a `Set-Cookie` header. The value is percent-encoded by CWIST.
    pub fn set_cookie(
        &mut self,
        name: &str,
        value: &str,
        opts: &CookieOptions,
    ) -> Result<(), Error> {
        let name = cstr(name, "cookie name")?;
        let value = cstr(value, "cookie value")?;
        let opts = opts.to_raw()?;
        let res = self.live()?;
        // SAFETY: the response is live; the strings and the options struct
        // are valid for the call and copied by CWIST.
        rc(
            unsafe { sys::cwist_cookie_set(res, name.as_ptr(), value.as_ptr(), &opts.raw) },
            "cwist_cookie_set",
        )
    }

    /// Adds a `Set-Cookie` header with optional RFC 6265 `Expires` HTTP-date
    /// and CHIPS `Partitioned` attributes.
    ///
    /// When `partitioned` is `true`, CHIPS requires `opts` to be `Some` with
    /// `opts.secure == true`; otherwise CWIST rejects the call without
    /// modifying the response.
    pub fn set_cookie_ex(
        &mut self,
        name: &str,
        value: &str,
        opts: Option<&CookieOptions>,
        expires_http_date: Option<&str>,
        partitioned: bool,
    ) -> Result<(), Error> {
        let name = cstr(name, "cookie name")?;
        let value = cstr(value, "cookie value")?;
        let raw_opts = opts.map(CookieOptions::to_raw).transpose()?;
        let expires = opt_cstr(expires_http_date, "cookie Expires date")?;
        let res = self.live()?;
        // SAFETY: the response is live; all strings and the optional options
        // struct are valid for the call and copied by CWIST.
        check(
            unsafe {
                sys::cwist_cookie_set_ex(
                    res,
                    name.as_ptr(),
                    value.as_ptr(),
                    raw_opts
                        .as_ref()
                        .map_or(std::ptr::null(), |o| &o.raw as *const _),
                    opt_ptr(&expires),
                    partitioned,
                )
            },
            "cwist_cookie_set_ex",
        )
    }

    /// Adds a `Set-Cookie` header that deletes cookie `name` (default path).
    pub fn delete_cookie(&mut self, name: &str) -> Result<(), Error> {
        let name = cstr(name, "cookie name")?;
        let res = self.live()?;
        // SAFETY: the response is live; the name is copied.
        rc(
            unsafe { sys::cwist_cookie_delete(res, name.as_ptr()) },
            "cwist_cookie_delete",
        )
    }

    /// Deletes a cookie that was set with a path, domain or security
    /// attributes: a browser removes it only when those match.
    pub fn delete_cookie_with(&mut self, name: &str, opts: &CookieOptions) -> Result<(), Error> {
        let name = cstr(name, "cookie name")?;
        let opts = opts.to_raw()?;
        let res = self.live()?;
        // SAFETY: as in set_cookie.
        rc(
            unsafe { sys::cwist_cookie_delete_ex(res, name.as_ptr(), &opts.raw) },
            "cwist_cookie_delete_ex",
        )
    }
}
