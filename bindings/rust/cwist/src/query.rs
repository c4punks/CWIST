//! Query-string maps (`cwist_query_map`): the decoded parameters of a
//! request, and standalone maps parsed from a raw query string.

use crate::http::c_str;
use crate::support::{catch_leak, cstr, rc};
use crate::{Arena, Error};
use cwist_sys as sys;
use std::ffi::{c_void, CStr, CString};
use std::marker::PhantomData;
use std::ops::Deref;
use std::os::raw::c_char;
use std::ptr::NonNull;

/// A read-only view of a `cwist_query_map` that something else owns: a
/// request's query or path parameters, or an owned [`QueryMap`].
///
/// Values borrow the view. Neither `Send` nor `Sync`.
pub struct QueryMapRef<'a> {
    raw: NonNull<sys::cwist_query_map>,
    _owner: PhantomData<&'a sys::cwist_query_map>,
}

impl<'a> QueryMapRef<'a> {
    /// # Safety
    /// `raw` is NULL or a map that stays alive and unmodified for `'a`.
    pub(crate) unsafe fn from_raw(raw: *mut sys::cwist_query_map) -> Option<QueryMapRef<'a>> {
        NonNull::new(raw).map(|raw| QueryMapRef {
            raw,
            _owner: PhantomData,
        })
    }

    pub(crate) fn as_ptr(&self) -> *mut sys::cwist_query_map {
        self.raw.as_ptr()
    }

    /// The value stored for `key`, if present and valid UTF-8.
    pub fn get(&self, key: &str) -> Option<&str> {
        let key = CString::new(key).ok()?;
        // SAFETY: the map is live; the value is owned by it and stays valid
        // while the view is borrowed.
        unsafe { c_str(sys::cwist_query_map_get(self.raw.as_ptr(), key.as_ptr())) }
    }

    /// All values stored for `key` in parse order (skipping entries that are
    /// not valid UTF-8). Values borrow the map.
    pub fn get_all(&self, key: &str) -> Vec<&str> {
        let Ok(key) = CString::new(key) else {
            return Vec::new();
        };
        // SAFETY: the map is live; passing NULL/0 queries the total count.
        let total = unsafe {
            sys::cwist_query_map_get_all(self.raw.as_ptr(), key.as_ptr(), std::ptr::null_mut(), 0)
        };
        if total == 0 {
            return Vec::new();
        }
        let mut ptrs: Vec<*const c_char> = vec![std::ptr::null(); total];
        // SAFETY: the map is live and unmodified; `ptrs` holds `total` slots
        // and receives borrowed pointers owned by the map.
        let count = unsafe {
            sys::cwist_query_map_get_all(self.raw.as_ptr(), key.as_ptr(), ptrs.as_mut_ptr(), total)
        };
        ptrs.into_iter()
            .take(count.min(total))
            // SAFETY: each non-NULL entry is a C string owned by the map,
            // valid for the lifetime of `&self`.
            .filter_map(|p| unsafe { c_str(p) })
            .collect()
    }

    /// Calls `visit(key, value)` for every entry, in bucket order.
    pub fn for_each(&self, mut visit: impl FnMut(&[u8], &[u8])) {
        unsafe extern "C" fn tramp(key: *const c_char, value: *const c_char, ctx: *mut c_void) {
            catch_leak(|| {
                // SAFETY: ctx is the `&mut dyn FnMut` for_each passed, live
                // for the whole iteration; key and value are C strings (or
                // NULL) owned by the map.
                unsafe {
                    let visit = &mut *ctx.cast::<&mut dyn FnMut(&[u8], &[u8])>();
                    let text = |p: *const c_char| -> &[u8] {
                        if p.is_null() {
                            &[]
                        } else {
                            CStr::from_ptr(p).to_bytes()
                        }
                    };
                    visit(text(key), text(value));
                }
            });
        }
        let mut visit: &mut dyn FnMut(&[u8], &[u8]) = &mut visit;
        // SAFETY: the map is live; ctx points at `visit`, which outlives the
        // call; a panic in the visitor is caught inside the trampoline.
        unsafe {
            sys::cwist_query_map_foreach(
                self.raw.as_ptr(),
                Some(tramp),
                (&mut visit as *mut &mut dyn FnMut(&[u8], &[u8])).cast(),
            )
        };
    }

    /// Every entry as owned `(key, value)` pairs (lossy UTF-8), sorted by key.
    pub fn pairs(&self) -> Vec<(String, String)> {
        let mut out = Vec::new();
        self.for_each(|k, v| {
            out.push((
                String::from_utf8_lossy(k).into_owned(),
                String::from_utf8_lossy(v).into_owned(),
            ));
        });
        out.sort();
        out
    }
}

/// An owned `cwist_query_map`, destroyed on drop. Dereferences to
/// [`QueryMapRef`] for lookups and iteration.
///
/// `'arena` is `'static` for a heap map; a map made with
/// [`QueryMap::new_in`] borrows its [`Arena`] and cannot outlive it.
pub struct QueryMap<'arena> {
    view: QueryMapRef<'arena>,
}

impl QueryMap<'static> {
    /// Creates an empty heap-allocated map.
    pub fn new() -> Result<QueryMap<'static>, Error> {
        // SAFETY: no preconditions; NULL means allocation failed.
        Self::adopt(
            unsafe { sys::cwist_query_map_create() },
            "cwist_query_map_create",
        )
    }

    /// Parses `raw_query` (`a=1&b=2`, percent-encoded) into a new map.
    /// Returns an error for an encoded NUL byte (`%00`).
    pub fn parse(raw_query: &str) -> Result<QueryMap<'static>, Error> {
        let mut map = QueryMap::new()?;
        map.parse_checked(raw_query)?;
        Ok(map)
    }
}

impl<'arena> QueryMap<'arena> {
    fn adopt(raw: *mut sys::cwist_query_map, op: &'static str) -> Result<Self, Error> {
        // SAFETY: the new map is owned by the value being built.
        unsafe { QueryMapRef::from_raw(raw) }
            .map(|view| QueryMap { view })
            .ok_or(Error::Call(op))
    }

    /// Creates an empty map whose storage comes from `arena`, falling back
    /// to the heap when the arena is full.
    pub fn new_in(arena: &'arena Arena) -> Result<QueryMap<'arena>, Error> {
        // SAFETY: the arena is live and outlives the map ('arena).
        Self::adopt(
            unsafe { sys::cwist_query_map_create_in_arena(arena.as_ptr().cast()) },
            "cwist_query_map_create_in_arena",
        )
    }

    /// Adds the pairs of `raw_query` to the map. Entries with an encoded NUL
    /// are skipped silently; use [`QueryMap::parse_checked`] to reject them.
    pub fn parse_lenient(&mut self, raw_query: &str) -> Result<(), Error> {
        let raw = cstr(raw_query, "query string")?;
        // SAFETY: the map is live; CWIST copies what it keeps.
        unsafe { sys::cwist_query_map_parse(self.view.as_ptr(), raw.as_ptr()) };
        Ok(())
    }

    /// Adds the pairs of `raw_query` to the map, failing on an encoded NUL
    /// byte or an allocation error.
    pub fn parse_checked(&mut self, raw_query: &str) -> Result<(), Error> {
        let raw = cstr(raw_query, "query string")?;
        // SAFETY: as in parse_lenient.
        rc(
            unsafe { sys::cwist_query_map_parse_checked(self.view.as_ptr(), raw.as_ptr()) },
            "cwist_query_map_parse_checked",
        )
    }

    /// Stores `value` under `key`, replacing an earlier value.
    pub fn set(&mut self, key: &str, value: &str) -> Result<(), Error> {
        let key = cstr(key, "query key")?;
        let value = cstr(value, "query value")?;
        // SAFETY: the map is live; CWIST copies both strings.
        unsafe { sys::cwist_query_map_set(self.view.as_ptr(), key.as_ptr(), value.as_ptr()) };
        Ok(())
    }

    /// Removes `key` if present.
    pub fn delete(&mut self, key: &str) -> Result<(), Error> {
        let key = cstr(key, "query key")?;
        // SAFETY: the map is live.
        unsafe { sys::cwist_query_map_delete(self.view.as_ptr(), key.as_ptr()) };
        Ok(())
    }

    /// Removes every entry.
    pub fn clear(&mut self) {
        // SAFETY: the map is live.
        unsafe { sys::cwist_query_map_clear(self.view.as_ptr()) };
    }
}

impl<'arena> Deref for QueryMap<'arena> {
    type Target = QueryMapRef<'arena>;
    fn deref(&self) -> &QueryMapRef<'arena> {
        &self.view
    }
}

impl Drop for QueryMap<'_> {
    fn drop(&mut self) {
        // SAFETY: the map is live and owned by this value.
        unsafe { sys::cwist_query_map_destroy(self.view.as_ptr()) };
    }
}
