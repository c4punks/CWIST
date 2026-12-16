//! In-process test client: requests dispatched straight into an [`App`],
//! with a cookie jar that follows `Set-Cookie`.

use crate::http::{c_str, OwnedResponse};
use crate::support::{cstr, opt_cstr, opt_ptr};
use crate::{App, Error, Method};
use cwist_sys as sys;
use std::ffi::CString;
use std::marker::PhantomData;
use std::ptr::{self, NonNull};

/// Extra parts of a request made with [`TestClient::request`].
#[derive(Debug, Clone, Default)]
pub struct TestRequest<'a> {
    /// Request body; may be binary.
    pub body: Option<&'a [u8]>,
    /// `Content-Type` header value.
    pub content_type: Option<&'a str>,
    /// Extra request headers.
    pub headers: &'a [(&'a str, &'a str)],
    /// Cookies for this request only; they are not stored in the jar.
    pub cookies: &'a [(&'a str, &'a str)],
    /// Raw query string, e.g. `a=1&b=2`.
    pub query_string: Option<&'a str>,
}

/// A test client bound to one app, destroyed on drop.
///
/// Every request runs the app's router, middleware and handlers on the
/// calling thread and returns the response object the handler filled.
/// Cookies set by responses are kept and sent with later requests. As with
/// [`App::dispatch`], handlers cannot defer. Neither `Send` nor `Sync`.
pub struct TestClient<'app> {
    raw: NonNull<sys::cwist_test_client>,
    _app: PhantomData<&'app App>,
}

fn pairs(list: &[(&str, &str)], what: &'static str) -> Result<Vec<(CString, CString)>, Error> {
    list.iter()
        .map(|(k, v)| Ok((cstr(k, what)?, cstr(v, what)?)))
        .collect()
}

fn kv(list: &[(CString, CString)]) -> Vec<sys::cwist_test_client_kv> {
    list.iter()
        .map(|(k, v)| sys::cwist_test_client_kv {
            key: k.as_ptr(),
            value: v.as_ptr(),
        })
        .collect()
}

impl<'app> TestClient<'app> {
    /// Creates a client for `app`.
    pub fn new(app: &'app App) -> Result<TestClient<'app>, Error> {
        // SAFETY: the app is live and outlives the client ('app).
        NonNull::new(unsafe { sys::cwist_test_client_create(app.raw.as_ptr()) })
            .map(|raw| TestClient {
                raw,
                _app: PhantomData,
            })
            .ok_or(Error::Call("cwist_test_client_create"))
    }

    fn run(
        &mut self,
        f: impl FnOnce(*mut sys::cwist_test_client) -> *mut sys::cwist_http_response,
    ) -> Option<OwnedResponse> {
        let _in_memory = crate::async_response::InMemoryDispatch::enter();
        // SAFETY: the C call returns NULL or a new response the caller owns.
        unsafe { OwnedResponse::adopt(f(self.raw.as_ptr())) }
    }

    /// `GET path` (the path may carry a `?query`).
    pub fn get(&mut self, path: &str) -> Option<OwnedResponse> {
        let path = cstr(path, "path").ok()?;
        // SAFETY: the client is live; the path is valid for the call.
        self.run(|c| unsafe { sys::cwist_test_client_get(c, path.as_ptr()) })
    }

    /// `DELETE path`.
    pub fn delete(&mut self, path: &str) -> Option<OwnedResponse> {
        let path = cstr(path, "path").ok()?;
        // SAFETY: as in get.
        self.run(|c| unsafe { sys::cwist_test_client_delete(c, path.as_ptr()) })
    }

    /// `POST path` with a text body.
    pub fn post(&mut self, path: &str, body: &str) -> Option<OwnedResponse> {
        let (path, body) = (cstr(path, "path").ok()?, cstr(body, "body").ok()?);
        // SAFETY: as in get; the body is copied into the request.
        self.run(|c| unsafe { sys::cwist_test_client_post(c, path.as_ptr(), body.as_ptr()) })
    }

    /// `POST path` with a JSON body and `Content-Type: application/json`.
    pub fn post_json(&mut self, path: &str, json: &str) -> Option<OwnedResponse> {
        let (path, json) = (cstr(path, "path").ok()?, cstr(json, "body").ok()?);
        // SAFETY: as in post.
        self.run(|c| unsafe { sys::cwist_test_client_post_json(c, path.as_ptr(), json.as_ptr()) })
    }

    /// `PUT path` with a text body.
    pub fn put(&mut self, path: &str, body: &str) -> Option<OwnedResponse> {
        let (path, body) = (cstr(path, "path").ok()?, cstr(body, "body").ok()?);
        // SAFETY: as in post.
        self.run(|c| unsafe { sys::cwist_test_client_put(c, path.as_ptr(), body.as_ptr()) })
    }

    /// `PATCH path` with a text body.
    pub fn patch(&mut self, path: &str, body: &str) -> Option<OwnedResponse> {
        let (path, body) = (cstr(path, "path").ok()?, cstr(body, "body").ok()?);
        // SAFETY: as in post.
        self.run(|c| unsafe { sys::cwist_test_client_patch(c, path.as_ptr(), body.as_ptr()) })
    }

    /// A request with full control over body, headers, cookies and query.
    /// `None` for a string with an interior NUL or when the request could
    /// not be built.
    pub fn request(
        &mut self,
        method: Method,
        path: &str,
        req: &TestRequest<'_>,
    ) -> Option<OwnedResponse> {
        let path = cstr(path, "path").ok()?;
        let content_type = opt_cstr(req.content_type, "content type").ok()?;
        let query = opt_cstr(req.query_string, "query string").ok()?;
        let headers = pairs(req.headers, "header").ok()?;
        let cookies = pairs(req.cookies, "cookie").ok()?;
        let (c_headers, c_cookies) = (kv(&headers), kv(&cookies));
        // An explicit length of 0 would make C measure the body with
        // strlen, so an empty body is passed as no body at all.
        let body = req.body.filter(|b| !b.is_empty());
        let opts = sys::cwist_test_client_request_options {
            body: body.map_or(ptr::null(), |b| b.as_ptr().cast()),
            body_len: body.map_or(0, <[u8]>::len),
            content_type: opt_ptr(&content_type),
            headers: if c_headers.is_empty() {
                ptr::null()
            } else {
                c_headers.as_ptr()
            },
            header_count: c_headers.len(),
            cookies: if c_cookies.is_empty() {
                ptr::null()
            } else {
                c_cookies.as_ptr()
            },
            cookie_count: c_cookies.len(),
            query_string: opt_ptr(&query),
        };
        // SAFETY: the client is live; every pointer in opts refers to a
        // value that outlives the call; C copies what it keeps.
        self.run(|c| unsafe {
            sys::cwist_test_client_request_ex(c, method.to_sys(), path.as_ptr(), &opts)
        })
    }

    /// `POST path` as `multipart/form-data` with one file field.
    pub fn post_multipart(
        &mut self,
        path: &str,
        field_name: &str,
        file_name: &str,
        content_type: &str,
        data: &[u8],
    ) -> Option<OwnedResponse> {
        let path = cstr(path, "path").ok()?;
        let field = cstr(field_name, "field name").ok()?;
        let file = cstr(file_name, "file name").ok()?;
        let content_type = cstr(content_type, "content type").ok()?;
        // SAFETY: the client is live; strings and data are valid for the
        // call and copied into the request.
        self.run(|c| unsafe {
            sys::cwist_test_client_post_multipart(
                c,
                path.as_ptr(),
                field.as_ptr(),
                file.as_ptr(),
                content_type.as_ptr(),
                data.as_ptr().cast(),
                data.len(),
            )
        })
    }

    /// Stores a cookie in the jar; it is sent with later requests under
    /// `path` (`None` means every path).
    pub fn set_cookie(&mut self, name: &str, value: &str, path: Option<&str>) -> Result<(), Error> {
        let name = cstr(name, "cookie name")?;
        let value = cstr(value, "cookie value")?;
        let path = opt_cstr(path, "cookie path")?;
        // SAFETY: the client is live; the strings are copied.
        unsafe {
            sys::cwist_test_client_set_cookie(
                self.raw.as_ptr(),
                name.as_ptr(),
                value.as_ptr(),
                opt_ptr(&path),
            )
        };
        Ok(())
    }

    /// The value of a cookie in the jar.
    pub fn cookie(&self, name: &str) -> Option<&str> {
        let name = cstr(name, "cookie name").ok()?;
        // SAFETY: the client is live; the value is owned by the jar, which
        // changes only through `&mut self`.
        unsafe {
            c_str(sys::cwist_test_client_get_cookie(
                self.raw.as_ptr(),
                name.as_ptr(),
            ))
        }
    }

    /// Empties the cookie jar.
    pub fn clear_cookies(&mut self) {
        // SAFETY: the client is live.
        unsafe { sys::cwist_test_client_clear_cookies(self.raw.as_ptr()) };
    }
}

impl Drop for TestClient<'_> {
    fn drop(&mut self) {
        // SAFETY: the client is live and owned by this value.
        unsafe { sys::cwist_test_client_destroy(self.raw.as_ptr()) };
    }
}
