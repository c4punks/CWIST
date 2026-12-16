use crate::Error;
use cwist_sys as sys;
use std::ffi::{c_void, CString};
use std::os::raw::{c_char, c_int};
use std::panic::{self, AssertUnwindSafe};
use std::ptr::NonNull;

/// Runs `f` inside `catch_unwind`, containing any panic at a C callback
/// boundary (extern "C" must not unwind). A caught payload is leaked rather
/// than dropped, because its destructor could panic again outside the catch.
/// Returns `false` when `f` panicked.
pub(crate) fn catch_leak(f: impl FnOnce()) -> bool {
    panic::catch_unwind(AssertUnwindSafe(f))
        .map_err(std::mem::forget)
        .is_ok()
}

/// A buffer CWIST allocated and the caller must release, freed with `free`
/// on drop (`cwist_free`, `cJSON_free`, ...). Using the guard instead of a
/// raw pointer plus a manual free makes every early-return path leak-proof.
pub(crate) struct CBuf {
    ptr: NonNull<c_void>,
    free: unsafe extern "C" fn(*mut c_void),
}

impl CBuf {
    /// Takes ownership of `ptr`, to be released with `free` on drop. Returns
    /// `None` for NULL.
    pub(crate) fn new(ptr: *mut c_void, free: unsafe extern "C" fn(*mut c_void)) -> Option<CBuf> {
        NonNull::new(ptr).map(|ptr| CBuf { ptr, free })
    }

    pub(crate) fn as_ptr(&self) -> *mut c_void {
        self.ptr.as_ptr()
    }
}

impl Drop for CBuf {
    fn drop(&mut self) {
        // SAFETY: ptr came from the C call that owns this buffer and is
        // released exactly once, here, with the free function the caller
        // paired with it.
        unsafe { (self.free)(self.ptr.as_ptr()) };
    }
}

/// `s` as a C string, or [`Error::InteriorNul`] naming `what`.
pub(crate) fn cstr(s: &str, what: &'static str) -> Result<CString, Error> {
    CString::new(s).map_err(|_| Error::InteriorNul(what))
}

/// As [`cstr`], for an optional string.
pub(crate) fn opt_cstr(s: Option<&str>, what: &'static str) -> Result<Option<CString>, Error> {
    s.map(|s| cstr(s, what)).transpose()
}

/// The pointer of an optional C string; NULL for `None`.
pub(crate) fn opt_ptr(s: &Option<CString>) -> *const c_char {
    s.as_ref().map_or(std::ptr::null(), |s| s.as_ptr())
}

/// Consumes a `cwist_error_t`; a failure becomes [`Error::Call`] naming `op`.
pub(crate) fn check(err: sys::cwist_error_t, op: &'static str) -> Result<(), Error> {
    if crate::http::consume(err) {
        Ok(())
    } else {
        Err(Error::Call(op))
    }
}

/// Maps a C status (`0` is success) to a result naming `op`.
pub(crate) fn rc(code: c_int, op: &'static str) -> Result<(), Error> {
    if code == 0 {
        Ok(())
    } else {
        Err(Error::Call(op))
    }
}

/// Copies and destroys a `cwist_sstring` CWIST handed to the caller.
///
/// # Safety
/// `s` is NULL or a live sstring the caller owns; it is not used afterwards.
pub(crate) unsafe fn take_sstring(s: *mut sys::cwist_sstring) -> Option<Vec<u8>> {
    // SAFETY: guaranteed by the caller; data/size describe the buffer.
    unsafe {
        let r = s.as_ref()?;
        let bytes = if r.data.is_null() || r.size == 0 {
            Vec::new()
        } else {
            std::slice::from_raw_parts(r.data.cast::<u8>(), r.size).to_vec()
        };
        sys::cwist_sstring_destroy(s);
        Some(bytes)
    }
}

/// Copies a NUL-terminated string CWIST allocated for the caller and
/// releases it with `cwist_free`.
///
/// # Safety
/// `p` is NULL or a NUL-terminated `cwist_alloc` buffer the caller owns.
pub(crate) unsafe fn take_cwist_str(p: *mut c_char) -> Option<Vec<u8>> {
    let buf = CBuf::new(p.cast(), sys::cwist_free)?;
    // SAFETY: guaranteed by the caller; the guard frees it after the copy.
    Some(
        unsafe { std::ffi::CStr::from_ptr(buf.as_ptr().cast()) }
            .to_bytes()
            .to_vec(),
    )
}

/// Bytes at `p`, borrowed for `'a`; empty for NULL.
///
/// # Safety
/// `p` is NULL or points to `len` bytes that stay valid and unmodified for `'a`.
pub(crate) unsafe fn bytes<'a>(p: *const c_char, len: usize) -> &'a [u8] {
    if p.is_null() || len == 0 {
        &[]
    } else {
        // SAFETY: guaranteed by the caller.
        unsafe { std::slice::from_raw_parts(p.cast::<u8>(), len) }
    }
}

/// An array of C strings for the `const char *const *list, size_t count`
/// parameters (origin allow-lists and the like).
pub(crate) struct CStrArray {
    _owned: Vec<CString>,
    ptrs: Vec<*const c_char>,
}

impl CStrArray {
    pub(crate) fn new(items: &[&str], what: &'static str) -> Result<CStrArray, Error> {
        let owned = items
            .iter()
            .map(|s| cstr(s, what))
            .collect::<Result<Vec<_>, _>>()?;
        let ptrs = owned.iter().map(|s| s.as_ptr()).collect();
        Ok(CStrArray {
            _owned: owned,
            ptrs,
        })
    }

    /// The array pointer; never NULL, so an empty list stays an empty list
    /// (C treats a NULL list as "use the default").
    pub(crate) fn as_ptr(&self) -> *const *const c_char {
        self.ptrs.as_ptr()
    }

    pub(crate) fn len(&self) -> usize {
        self.ptrs.len()
    }
}
