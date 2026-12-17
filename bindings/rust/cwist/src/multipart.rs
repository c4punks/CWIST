//! `multipart/form-data` bodies (RFC 7578).

use crate::support::{bytes, cstr, take_cwist_str};
use crate::Request;
use cwist_sys as sys;
use std::ffi::CStr;
use std::marker::PhantomData;
use std::os::raw::c_char;
use std::ptr::NonNull;

/// A parsed multipart body, destroyed on drop. Fields borrow it.
///
/// Neither `Send` nor `Sync`.
pub struct Multipart {
    raw: NonNull<sys::cwist_multipart_result>,
}

/// One part of a [`Multipart`] body.
#[derive(Debug, Clone, Copy)]
pub struct Field<'a> {
    raw: &'a sys::cwist_multipart_field,
}

fn text<'a>(p: *const c_char) -> Option<&'a [u8]> {
    // SAFETY: field strings are NULL or NUL-terminated and live as long as
    // the parse result the field borrows.
    (!p.is_null()).then(|| unsafe { CStr::from_ptr(p) }.to_bytes())
}

impl<'a> Field<'a> {
    /// The form field name.
    pub fn name(&self) -> Option<&'a str> {
        std::str::from_utf8(text(self.raw.name)?).ok()
    }

    /// The file name of an uploaded file; `None` for a plain field.
    pub fn filename(&self) -> Option<&'a str> {
        std::str::from_utf8(text(self.raw.filename)?).ok()
    }

    /// The part's own `Content-Type`, if it sent one.
    pub fn content_type(&self) -> Option<&'a str> {
        std::str::from_utf8(text(self.raw.content_type)?).ok()
    }

    /// The part body; may be binary.
    pub fn data(&self) -> &'a [u8] {
        // SAFETY: data holds data_len bytes while the parse result lives.
        unsafe { bytes(self.raw.data, self.raw.data_len) }
    }
}

/// Iterator over the fields of a [`Multipart`] body.
pub struct Fields<'a> {
    next: *const sys::cwist_multipart_field,
    _owner: PhantomData<&'a Multipart>,
}

impl<'a> Iterator for Fields<'a> {
    type Item = Field<'a>;
    fn next(&mut self) -> Option<Field<'a>> {
        // SAFETY: the list nodes belong to the parse result borrowed for 'a.
        let raw = unsafe { self.next.as_ref() }?;
        self.next = raw.next;
        Some(Field { raw })
    }
}

impl Multipart {
    /// Parses `body` with the given `boundary` (without leading hyphens).
    /// `None` for malformed input, a boundary with a NUL byte, or
    /// allocation failure.
    pub fn parse(body: &[u8], boundary: &str) -> Option<Multipart> {
        let boundary = cstr(boundary, "boundary").ok()?;
        // SAFETY: body and boundary are read for the call only; the result
        // owns copies of everything it refers to.
        let raw = unsafe {
            sys::cwist_multipart_parse(body.as_ptr().cast(), body.len(), boundary.as_ptr())
        };
        NonNull::new(raw).map(|raw| Multipart { raw })
    }

    /// The boundary parameter of a `Content-Type` header value, e.g.
    /// `multipart/form-data; boundary=xyz` gives `xyz`.
    pub fn boundary(content_type: &str) -> Option<String> {
        let content_type = cstr(content_type, "content type").ok()?;
        // SAFETY: content_type is a valid C string; the result is a
        // cwist_alloc buffer that take_cwist_str copies and frees.
        let b = unsafe {
            take_cwist_str(sys::cwist_multipart_extract_boundary(content_type.as_ptr()))
        }?;
        String::from_utf8(b).ok()
    }

    /// The parts in the order they appear in the body.
    pub fn fields(&self) -> Fields<'_> {
        Fields {
            // SAFETY: the result is live and owned by self.
            next: unsafe { self.raw.as_ref() }.fields,
            _owner: PhantomData,
        }
    }
}

impl Drop for Multipart {
    fn drop(&mut self) {
        // SAFETY: the result is live and owned by this value.
        unsafe { sys::cwist_multipart_result_destroy(self.raw.as_ptr()) };
    }
}

impl Request<'_> {
    /// Parses the body as `multipart/form-data`, taking the boundary from
    /// the `Content-Type` header. `None` when the request is not multipart
    /// or the body is malformed.
    pub fn multipart(&self) -> Option<Multipart> {
        let boundary = Multipart::boundary(self.header("Content-Type")?)?;
        Multipart::parse(self.body(), &boundary)
    }
}
