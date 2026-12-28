use crate::Error;
use cwist_sys as sys;
use std::ffi::{c_void, CString};
use std::os::raw::{c_char, c_int};
use std::panic::{self, AssertUnwindSafe};
use std::ptr::NonNull;
use std::time::Duration;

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

/// Milliseconds for a C timeout where 0 selects a default or disables a timer.
///
/// Only [`Duration::ZERO`] becomes 0: any other value is rounded up to a
/// whole millisecond. `max` is the largest value of the C type and replaces
/// everything above it.
pub(crate) fn timeout_ms<T: TryFrom<u128>>(d: Duration, max: T) -> T {
    let ms = (d.as_nanos() + 999_999) / 1_000_000;
    T::try_from(ms).unwrap_or(max)
}

/// A missing timeout and an explicit zero both map to the C sentinel.
pub(crate) fn optional_timeout_ms(d: Option<Duration>) -> u64 {
    d.map_or(0, |d| timeout_ms(d, u64::MAX))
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

/// A value CWIST owns, lent for `'a`: it dereferences to `T` and does not
/// release the underlying handle when dropped.
///
/// Handles an [`App`](crate::App) keeps (its database, pools, scheduler)
/// are handed out this way.
pub struct Borrowed<'a, T> {
    inner: std::mem::ManuallyDrop<T>,
    _owner: std::marker::PhantomData<&'a T>,
}

impl<T> Borrowed<'_, T> {
    /// Wraps a view of a handle some other owner releases. The view is
    /// never dropped, so `T`'s destructor does not run.
    pub(crate) fn new(view: T) -> Self {
        Borrowed {
            inner: std::mem::ManuallyDrop::new(view),
            _owner: std::marker::PhantomData,
        }
    }
}

impl<T> std::ops::Deref for Borrowed<'_, T> {
    type Target = T;
    fn deref(&self) -> &T {
        &self.inner
    }
}

/// A cJSON tree parsed from text, deleted on drop.
pub(crate) struct JsonIn(NonNull<sys::cJSON>);

impl JsonIn {
    /// Parses `text`; an error names `what` for an interior NUL and
    /// reports invalid JSON as [`Error::Call`].
    pub(crate) fn parse(text: &str, what: &'static str) -> Result<JsonIn, Error> {
        let text = cstr(text, what)?;
        // SAFETY: text is a valid C string; the result is a new tree.
        NonNull::new(unsafe { sys::cJSON_Parse(text.as_ptr()) })
            .map(JsonIn)
            .ok_or(Error::Call("cJSON_Parse"))
    }

    pub(crate) fn as_ptr(&self) -> *mut sys::cJSON {
        self.0.as_ptr()
    }
}

impl Drop for JsonIn {
    fn drop(&mut self) {
        // SAFETY: the tree is live and owned by this guard.
        unsafe { sys::cJSON_Delete(self.0.as_ptr()) };
    }
}

/// Prints a cJSON tree in compact form. `None` when printing fails.
///
/// # Safety
/// `tree` is a live tree.
pub(crate) unsafe fn print_json(tree: *const sys::cJSON) -> Option<String> {
    // SAFETY: guaranteed by the caller. cJSON's allocator is hooked to
    // CWIST's, so the printed buffer goes to cJSON_free.
    let printed = unsafe { sys::cJSON_PrintUnformatted(tree) };
    let printed = CBuf::new(printed.cast(), sys::cJSON_free)?;
    // SAFETY: printed is a NUL-terminated string until the guard drops.
    Some(
        unsafe { std::ffi::CStr::from_ptr(printed.as_ptr().cast()) }
            .to_string_lossy()
            .into_owned(),
    )
}

/// Prints and deletes a cJSON tree CWIST handed to the caller. `None` for
/// NULL or when printing fails.
///
/// # Safety
/// `tree` is NULL or a live tree the caller owns; it is not used afterwards.
pub(crate) unsafe fn take_json(tree: *mut sys::cJSON) -> Option<String> {
    let tree = NonNull::new(tree)?;
    // SAFETY: guaranteed by the caller.
    let printed = unsafe { print_json(tree.as_ptr()) };
    // SAFETY: the tree is owned here and released once.
    unsafe { sys::cJSON_Delete(tree.as_ptr()) };
    printed
}

#[cfg(test)]
mod tests {
    use super::{optional_timeout_ms, timeout_ms};
    use std::os::raw::{c_int, c_long};
    use std::time::Duration;

    #[test]
    fn timeout_ms_reserves_zero_and_clamps() {
        let int = |d| timeout_ms(d, c_int::MAX);
        let long = |d| timeout_ms(d, c_long::MAX);

        assert_eq!((int(Duration::ZERO), long(Duration::ZERO)), (0, 0));
        for (micros, ms) in [(500, 1), (1000, 1), (1001, 2)] {
            let d = Duration::from_micros(micros);
            assert_eq!((int(d), long(d)), (ms, ms.into()), "{d:?}");
        }
        assert_eq!(int(Duration::from_nanos(1)), 1);

        let int_max = Duration::from_millis(c_int::MAX as u64);
        assert_eq!(int(int_max), c_int::MAX);
        assert_eq!(int(int_max + Duration::from_nanos(1)), c_int::MAX);
        assert_eq!(int(Duration::MAX), c_int::MAX);
        assert_eq!(long(Duration::MAX), c_long::MAX);
        assert_eq!(timeout_ms(Duration::MAX, u32::MAX), u32::MAX);
    }

    #[test]
    fn optional_timeout_ms_reserves_zero_and_clamps() {
        assert_eq!(optional_timeout_ms(None), 0);
        assert_eq!(optional_timeout_ms(Some(Duration::ZERO)), 0);
        for (nanos, ms) in [(1, 1), (500_000, 1), (1_000_000, 1), (1_000_001, 2)] {
            assert_eq!(optional_timeout_ms(Some(Duration::from_nanos(nanos))), ms);
        }
        assert_eq!(optional_timeout_ms(Some(Duration::MAX)), u64::MAX);
    }
}
