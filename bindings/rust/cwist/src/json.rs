//! Incremental JSON text builder (`cwist_json_builder`).

use crate::http::c_str;
use crate::support::{check, cstr, opt_cstr, opt_ptr};
use crate::Error;
use cwist_sys as sys;
use std::ptr::NonNull;

/// Builds JSON text piece by piece, destroyed on drop.
///
/// Inside an object pass `Some(key)`; inside an array pass `None`. The
/// builder does not check nesting: unbalanced calls produce unbalanced
/// text. Strings are JSON-escaped by CWIST. Neither `Send` nor `Sync`.
///
/// ```
/// let mut jb = cwist::JsonBuilder::new()?;
/// jb.begin_object();
/// jb.add_string(Some("message"), "hi")?;
/// jb.add_int(Some("code"), 200)?;
/// jb.end_object();
/// assert_eq!(jb.as_str(), Some(r#"{"message":"hi","code":200}"#));
/// # Ok::<(), cwist::Error>(())
/// ```
pub struct JsonBuilder {
    raw: NonNull<sys::cwist_json_builder>,
}

impl JsonBuilder {
    /// Creates an empty builder.
    pub fn new() -> Result<JsonBuilder, Error> {
        // SAFETY: no preconditions; NULL means allocation failed.
        NonNull::new(unsafe { sys::cwist_json_builder_create() })
            .map(|raw| JsonBuilder { raw })
            .ok_or(Error::Call("cwist_json_builder_create"))
    }

    /// Writes `{`.
    pub fn begin_object(&mut self) {
        // SAFETY: the builder is live.
        unsafe { sys::cwist_json_begin_object(self.raw.as_ptr()) };
    }

    /// Writes `"key":{`, a member whose value is an object.
    pub fn begin_object_key(&mut self, key: &str) -> Result<(), Error> {
        let key = cstr(key, "JSON key")?;
        // SAFETY: the builder is live; the key is copied.
        unsafe { sys::cwist_json_begin_object_key(self.raw.as_ptr(), key.as_ptr()) };
        Ok(())
    }

    /// Writes `}`.
    pub fn end_object(&mut self) {
        // SAFETY: the builder is live.
        unsafe { sys::cwist_json_end_object(self.raw.as_ptr()) };
    }

    /// Writes `"key":[`, or `[` without a key.
    pub fn begin_array(&mut self, key: Option<&str>) -> Result<(), Error> {
        let key = opt_cstr(key, "JSON key")?;
        // SAFETY: the builder is live; the key is copied.
        unsafe { sys::cwist_json_begin_array(self.raw.as_ptr(), opt_ptr(&key)) };
        Ok(())
    }

    /// Writes `]`.
    pub fn end_array(&mut self) {
        // SAFETY: the builder is live.
        unsafe { sys::cwist_json_end_array(self.raw.as_ptr()) };
    }

    /// Adds a string value.
    pub fn add_string(&mut self, key: Option<&str>, value: &str) -> Result<(), Error> {
        let key = opt_cstr(key, "JSON key")?;
        let value = cstr(value, "JSON string")?;
        // SAFETY: the builder is live; both strings are copied.
        unsafe { sys::cwist_json_add_string(self.raw.as_ptr(), opt_ptr(&key), value.as_ptr()) };
        Ok(())
    }

    /// Adds an integer value.
    pub fn add_int(&mut self, key: Option<&str>, value: i32) -> Result<(), Error> {
        let key = opt_cstr(key, "JSON key")?;
        // SAFETY: the builder is live; the key is copied.
        unsafe { sys::cwist_json_add_int(self.raw.as_ptr(), opt_ptr(&key), value) };
        Ok(())
    }

    /// Adds `true` or `false`.
    pub fn add_bool(&mut self, key: Option<&str>, value: bool) -> Result<(), Error> {
        let key = opt_cstr(key, "JSON key")?;
        // SAFETY: the builder is live; the key is copied.
        unsafe { sys::cwist_json_add_bool(self.raw.as_ptr(), opt_ptr(&key), value) };
        Ok(())
    }

    /// Adds `null`.
    pub fn add_null(&mut self, key: Option<&str>) -> Result<(), Error> {
        let key = opt_cstr(key, "JSON key")?;
        // SAFETY: the builder is live; the key is copied.
        unsafe { sys::cwist_json_add_null(self.raw.as_ptr(), opt_ptr(&key)) };
        Ok(())
    }

    /// Adds a signed 64-bit integer value.
    pub fn add_int64(&mut self, key: Option<&str>, value: i64) -> Result<(), Error> {
        let key = opt_cstr(key, "JSON key")?;
        // SAFETY: the builder is live; the key is copied.
        check(
            unsafe { sys::cwist_json_add_int64(self.raw.as_ptr(), opt_ptr(&key), value) },
            "cwist_json_add_int64",
        )
    }

    /// Adds an unsigned 64-bit integer value.
    pub fn add_uint64(&mut self, key: Option<&str>, value: u64) -> Result<(), Error> {
        let key = opt_cstr(key, "JSON key")?;
        // SAFETY: the builder is live; the key is copied.
        check(
            unsafe { sys::cwist_json_add_uint64(self.raw.as_ptr(), opt_ptr(&key), value) },
            "cwist_json_add_uint64",
        )
    }

    /// Adds a finite IEEE-754 double value. Non-finite values (`NaN`,
    /// `+/-Infinity`) return an error without corrupting the builder state.
    pub fn add_double(&mut self, key: Option<&str>, value: f64) -> Result<(), Error> {
        let key = opt_cstr(key, "JSON key")?;
        // SAFETY: the builder is live; the key is copied.
        check(
            unsafe { sys::cwist_json_add_double(self.raw.as_ptr(), opt_ptr(&key), value) },
            "cwist_json_add_double",
        )
    }

    /// Adds a pre-serialized raw JSON value verbatim. Empty or whitespace-only
    /// text is rejected without corrupting the builder state.
    pub fn add_raw(&mut self, key: Option<&str>, raw_json: &str) -> Result<(), Error> {
        let key = opt_cstr(key, "JSON key")?;
        let raw_json = cstr(raw_json, "raw JSON")?;
        // SAFETY: the builder is live; both strings are copied.
        check(
            unsafe {
                sys::cwist_json_add_raw(self.raw.as_ptr(), opt_ptr(&key), raw_json.as_ptr())
            },
            "cwist_json_add_raw",
        )
    }

    /// The text built so far, or `None` if an append failed (CWIST never
    /// hands out truncated JSON) or nothing has been written.
    pub fn as_str(&self) -> Option<&str> {
        // SAFETY: the builder is live; the buffer changes only through
        // `&mut self`.
        unsafe { c_str(sys::cwist_json_get_raw(self.raw.as_ptr())) }
    }
}

impl Drop for JsonBuilder {
    fn drop(&mut self) {
        // SAFETY: the builder is live and owned by this value.
        unsafe { sys::cwist_json_builder_destroy(self.raw.as_ptr()) };
    }
}
