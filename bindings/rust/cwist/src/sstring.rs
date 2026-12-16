//! Owned wrapper for CWIST's `cwist_sstring`.

use crate::http::consume;
use crate::support::cstr;
use crate::Error;
use cwist_sys as sys;
use std::cmp::Ordering;
use std::os::raw::c_char;
use std::ptr::NonNull;
use std::slice;

/// A growable string owned by CWIST, destroyed on drop.
///
/// `assign` and `append` copy their input; any `&str` is accepted, embedded
/// NUL bytes included. `SString` is neither `Send` nor `Sync`: the C object
/// has no internal locking.
///
/// # Ownership
///
/// The string header comes from `cwist_sstring_create` ([`SString::new`]) or
/// is a Rust allocation initialised with `cwist_sstring_init`
/// ([`SString::new_inline`], [`SString::new_escaped`]). In both cases the
/// character buffer belongs to CWIST's allocator and is released by
/// `cwist_sstring_destroy` on drop; the Rust-allocated header is then freed
/// by Rust.
pub struct SString {
    raw: NonNull<sys::cwist_sstring>,
    /// The header is a `Box` made by this crate (`cwist_sstring_init` path).
    inline: bool,
}

fn status(err: sys::cwist_error_t) -> Result<(), Error> {
    if consume(err) {
        Ok(())
    } else {
        Err(Error::SString)
    }
}

impl SString {
    /// Creates an empty string, or returns `None` if allocation failed.
    pub fn new() -> Option<SString> {
        // SAFETY: no preconditions; NULL means allocation failed.
        let raw = unsafe { sys::cwist_sstring_create() };
        NonNull::new(raw).map(|raw| SString { raw, inline: false })
    }

    /// Creates an empty string whose header lives in Rust memory and is
    /// set up with `cwist_sstring_init`.
    pub fn new_inline() -> SString {
        Self::boxed(sys::cwist_sstring_init)
    }

    /// As [`SString::new_inline`], set up with `cwist_sstring_init_escaped`:
    /// the string's own append hook, used by [`SString::append_hooked`],
    /// HTML-escapes what it appends.
    pub fn new_escaped() -> SString {
        Self::boxed(sys::cwist_sstring_init_escaped)
    }

    fn boxed(init: unsafe extern "C" fn(*mut sys::cwist_sstring) -> sys::cwist_error_t) -> SString {
        // SAFETY: an all-zero cwist_sstring is a valid value (NULL data, no
        // hooks); init then fills every field.
        let header: Box<sys::cwist_sstring> = Box::new(unsafe { std::mem::zeroed() });
        let raw = NonNull::from(Box::leak(header));
        // SAFETY: raw is a live, writable header; init cannot fail for non-NULL.
        consume(unsafe { init(raw.as_ptr()) });
        SString { raw, inline: true }
    }

    /// Creates a string that views `text` without copying it. The first
    /// mutating call detaches the contents into owned storage. A C string is
    /// required because C code may read the buffer up to its NUL.
    pub fn borrowed(text: &'static std::ffi::CStr) -> Result<SString, Error> {
        let s = SString::new().ok_or(Error::SString)?;
        // SAFETY: the sstring is live; `text` is 'static, so it outlives it,
        // and CWIST never writes through or frees a borrowed buffer.
        status(unsafe {
            sys::cwist_sstring_borrow(s.raw.as_ptr(), text.as_ptr(), text.to_bytes().len())
        })?;
        Ok(s)
    }

    /// Creates a string that adopts a `cwist_alloc` buffer holding a copy of
    /// `bytes` (`cwist_sstring_adopt_len`): the buffer is handed over without
    /// a second copy inside CWIST and freed with the string.
    pub fn adopted(bytes: &[u8]) -> Result<SString, Error> {
        Self::adopted_region(0, bytes)
    }

    /// Creates a string that views `bytes` at `offset` inside one adopted
    /// `cwist_alloc` buffer (`cwist_sstring_adopt_region`). The `offset`
    /// bytes in front are zeroed headroom that stays allocated with it.
    pub fn adopted_region(offset: usize, bytes: &[u8]) -> Result<SString, Error> {
        let s = SString::new().ok_or(Error::SString)?;
        let total = offset
            .checked_add(bytes.len())
            .and_then(|n| n.checked_add(1))
            .ok_or(Error::SString)?;
        // SAFETY: no preconditions; NULL means allocation failed.
        let base = unsafe { sys::cwist_alloc(total) }.cast::<u8>();
        if base.is_null() {
            return Err(Error::SString);
        }
        // SAFETY: base holds `total` bytes: headroom, payload and the NUL.
        unsafe {
            std::ptr::write_bytes(base, 0, offset);
            std::ptr::copy_nonoverlapping(bytes.as_ptr(), base.add(offset), bytes.len());
            *base.add(offset + bytes.len()) = 0;
        }
        // SAFETY: base came from cwist_alloc with the NUL slot in place; on
        // success the sstring owns it. Both calls fail only for a NULL
        // string, so the buffer is never left without an owner.
        let err = unsafe {
            if offset == 0 {
                sys::cwist_sstring_adopt_len(s.raw.as_ptr(), base.cast(), bytes.len())
            } else {
                sys::cwist_sstring_adopt_region(s.raw.as_ptr(), base.cast(), offset, bytes.len())
            }
        };
        status(err)?;
        Ok(s)
    }

    fn get(&self) -> &sys::cwist_sstring {
        // SAFETY: self.raw is a live sstring owned by this struct.
        unsafe { self.raw.as_ref() }
    }

    /// Replaces the contents with a copy of `s`.
    pub fn assign(&mut self, s: &str) -> Result<(), Error> {
        // SAFETY: the sstring is live; CWIST copies the bytes.
        status(unsafe {
            sys::cwist_sstring_assign_len(self.raw.as_ptr(), s.as_ptr().cast(), s.len())
        })
    }

    /// Appends a copy of `s` to the contents.
    pub fn append(&mut self, s: &str) -> Result<(), Error> {
        // SAFETY: as in assign.
        status(unsafe {
            sys::cwist_sstring_append_len(self.raw.as_ptr(), s.as_ptr().cast(), s.len())
        })
    }

    /// Replaces the contents through the NUL-terminated `cwist_sstring_assign`.
    /// A string with an interior NUL returns [`Error::InteriorNul`].
    pub fn assign_cstr(&mut self, s: &str) -> Result<(), Error> {
        let s = cstr(s, "string")?;
        // SAFETY: the sstring is live; CWIST copies the C string.
        status(unsafe { sys::cwist_sstring_assign(self.raw.as_ptr(), s.as_ptr()) })
    }

    /// Appends through the NUL-terminated `cwist_sstring_append`.
    pub fn append_cstr(&mut self, s: &str) -> Result<(), Error> {
        let s = cstr(s, "string")?;
        // SAFETY: as in assign_cstr.
        status(unsafe { sys::cwist_sstring_append(self.raw.as_ptr(), s.as_ptr()) })
    }

    /// Appends `s` with `&`, `<`, `>`, `"` and `'` HTML-escaped.
    pub fn append_escaped(&mut self, s: &str) -> Result<(), Error> {
        let s = cstr(s, "string")?;
        // SAFETY: as in assign_cstr.
        status(unsafe { sys::cwist_sstring_append_escaped(self.raw.as_ptr(), s.as_ptr()) })
    }

    /// Appends the contents of `other`.
    pub fn append_sstring(&mut self, other: &SString) -> Result<(), Error> {
        // SAFETY: both sstrings are live and distinct (&mut self).
        status(unsafe { sys::cwist_sstring_append_sstring(self.raw.as_ptr(), other.raw.as_ptr()) })
    }

    /// Appends the contents of `other`, HTML-escaped.
    pub fn append_sstring_escaped(&mut self, other: &SString) -> Result<(), Error> {
        // SAFETY: as in append_sstring.
        status(unsafe {
            sys::cwist_sstring_append_sstring_escaped(self.raw.as_ptr(), other.raw.as_ptr())
        })
    }

    /// Appends `other` through the string's own append hook: plain for
    /// [`SString::new`] and [`SString::new_inline`], escaping for
    /// [`SString::new_escaped`].
    pub fn append_hooked(&mut self, other: &SString) -> Result<(), Error> {
        match self.get().append {
            // SAFETY: the hook is one of CWIST's own append functions, set by
            // create/init; both sstrings are live and distinct.
            Some(hook) => status(unsafe { hook(self.raw.as_ptr(), other.raw.as_ptr()) }),
            None => Err(Error::SString),
        }
    }

    /// Replaces the contents with a copy of `other`.
    pub fn copy_from(&mut self, other: &SString) -> Result<(), Error> {
        // SAFETY: as in append_sstring.
        status(unsafe { sys::cwist_sstring_copy_sstring(self.raw.as_ptr(), other.raw.as_ptr()) })
    }

    /// Removes leading ASCII whitespace.
    pub fn ltrim(&mut self) -> Result<(), Error> {
        // SAFETY: the sstring is live.
        status(unsafe { sys::cwist_sstring_ltrim(self.raw.as_ptr()) })
    }

    /// Removes trailing ASCII whitespace.
    pub fn rtrim(&mut self) -> Result<(), Error> {
        // SAFETY: the sstring is live.
        status(unsafe { sys::cwist_sstring_rtrim(self.raw.as_ptr()) })
    }

    /// Removes ASCII whitespace at both ends.
    pub fn trim(&mut self) -> Result<(), Error> {
        // SAFETY: the sstring is live.
        status(unsafe { sys::cwist_sstring_trim(self.raw.as_ptr()) })
    }

    /// Changes the buffer capacity to `size` bytes. Growing keeps the
    /// contents and the length; shrinking below the current length fails
    /// unless `truncate` is set, which cuts the contents to `size` bytes.
    pub fn resize(&mut self, size: usize, truncate: bool) -> Result<(), Error> {
        // SAFETY: the sstring is live.
        status(unsafe { sys::cwist_sstring_change_size(self.raw.as_ptr(), size, truncate) })
    }

    /// The length in bytes as CWIST reports it (`cwist_sstring_get_size`).
    pub fn len(&self) -> usize {
        // SAFETY: the sstring is live.
        unsafe { sys::cwist_sstring_get_size(self.raw.as_ptr()) }
    }

    /// Whether the string is empty.
    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    /// Compares with `other` like `strcmp`. `other` is cut at its first NUL
    /// byte, as C would read it; an interior NUL returns an error instead.
    pub fn compare(&self, other: &str) -> Result<Ordering, Error> {
        let other = cstr(other, "string")?;
        // SAFETY: the sstring and the C string are live for the call.
        Ok(unsafe { sys::cwist_sstring_compare(self.raw.as_ptr(), other.as_ptr()) }.cmp(&0))
    }

    /// Compares with another `SString` like `strcmp`.
    pub fn compare_sstring(&self, other: &SString) -> Ordering {
        // SAFETY: both sstrings are live; the call only reads them.
        unsafe { sys::cwist_sstring_compare_sstring(self.raw.as_ptr(), other.raw.as_ptr()) }.cmp(&0)
    }

    /// A new string holding up to `len` bytes starting at byte `start`, or
    /// `None` when `start` is past the end or allocation failed.
    pub fn substr(&self, start: usize, len: usize) -> Option<SString> {
        let start = i32::try_from(start).ok()?;
        let len = i32::try_from(len).unwrap_or(i32::MAX);
        // SAFETY: the sstring is live; the result is a new owned sstring.
        let raw = unsafe { sys::cwist_sstring_substr(self.raw.as_ptr(), start, len) };
        NonNull::new(raw).map(|raw| SString { raw, inline: false })
    }

    /// The bytes from byte `location` to the first NUL (`cwist_sstring_seek`),
    /// or `None` when `location` is out of range.
    pub fn suffix_from(&self, location: usize) -> Option<Vec<u8>> {
        let location = i32::try_from(location).ok()?;
        self.copy_out(|s, buf| {
            // SAFETY: see copy_out.
            unsafe { sys::cwist_sstring_seek(s, buf, location) }
        })
    }

    /// A copy of the contents up to the first NUL (`cwist_sstring_copy`), or
    /// `None` for a string that has no buffer yet.
    pub fn to_c_bytes(&self) -> Option<Vec<u8>> {
        self.copy_out(|s, buf| {
            // SAFETY: see copy_out.
            unsafe { sys::cwist_sstring_copy(s, buf) }
        })
    }

    /// Runs a C copy-out that writes at most `size + 1` bytes (contents up
    /// to the first NUL, then a NUL) into a buffer of that size.
    fn copy_out(
        &self,
        f: impl FnOnce(*mut sys::cwist_sstring, *mut c_char) -> sys::cwist_error_t,
    ) -> Option<Vec<u8>> {
        // Both C functions copy strlen(data) - location + 1 bytes at most,
        // and strlen(data) <= size because data[size] is the NUL slot.
        let mut buf = vec![0u8; self.get().size.checked_add(1)?];
        if !consume(f(self.raw.as_ptr(), buf.as_mut_ptr().cast())) {
            return None;
        }
        let end = buf.iter().position(|&b| b == 0).unwrap_or(buf.len());
        buf.truncate(end);
        Some(buf)
    }

    /// The current contents.
    pub fn as_bytes(&self) -> &[u8] {
        let s = self.get();
        if s.data.is_null() {
            return &[];
        }
        // SAFETY: data/size describe the sstring's own live buffer.
        unsafe { slice::from_raw_parts(s.data as *const u8, s.size) }
    }

    /// The current contents as UTF-8, if valid.
    pub fn as_str(&self) -> Option<&str> {
        std::str::from_utf8(self.as_bytes()).ok()
    }
}

impl Default for SString {
    fn default() -> Self {
        SString::new().expect("cwist_sstring_create failed")
    }
}

impl Drop for SString {
    fn drop(&mut self) {
        // SAFETY: the sstring is live and owned by this struct. For an
        // inline header destroy frees the character buffer only, and the
        // header goes back to the Box it came from.
        unsafe {
            sys::cwist_sstring_destroy(self.raw.as_ptr());
            if self.inline {
                drop(Box::from_raw(self.raw.as_ptr()));
            }
        }
    }
}
