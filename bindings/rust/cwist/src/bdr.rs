//! Big Dumb Reply: a cache of serialized responses keyed by method and
//! path.

use crate::support::{bytes, catch_leak, cstr, CBuf};
use crate::Error;
use cwist_sys as sys;
use std::ffi::{c_void, CString};
use std::ptr::{self, NonNull};
use std::sync::Mutex;

type Revalidate = dyn Fn() -> Option<Vec<u8>> + Send + Sync + 'static;

/// A standalone response cache (`cwist_bdr_t`), destroyed on drop.
///
/// Only `GET` entries are served. A blob stored with [`Bdr::put`] is
/// served once the same bytes were observed twice (the learn path);
/// [`Bdr::put_fixed`] and [`Bdr::put_revalidatable`] are served from the
/// first request. Lookups return copies, so no pin outlives a call.
///
/// `Send + Sync`: the C read and learn paths are lock-free and its janitor
/// takes its own mutex. Revalidation closures are kept by this value and
/// dropped with it, after the C cache is destroyed.
pub struct Bdr {
    raw: NonNull<sys::cwist_bdr_t>,
    /// Revalidation contexts handed to C as `arg`. The outer Box gives each
    /// closure pointer a stable address (a Vec moves its elements when it
    /// grows) until the cache is destroyed.
    #[allow(clippy::vec_box)]
    hooks: Mutex<Vec<Box<Box<Revalidate>>>>,
}

// SAFETY: see the type documentation; the hook list is behind a Mutex and
// the hooks themselves are Send + Sync.
unsafe impl Send for Bdr {}
// SAFETY: as above.
unsafe impl Sync for Bdr {}

/// Per-connection lookup state for [`Bdr::get_with_cursor`]: it remembers
/// the last served path so a repeated lookup skips the hash and bucket walk.
/// Use one per connection, with one cache.
pub struct BdrCursor {
    raw: Box<sys::cwist_bdr_cursor_t>,
}

impl BdrCursor {
    /// An empty cursor.
    pub fn new() -> BdrCursor {
        BdrCursor {
            // SAFETY: the C API asks for a zero-initialized cursor.
            raw: Box::new(unsafe { std::mem::zeroed() }),
        }
    }
}

impl Default for BdrCursor {
    fn default() -> Self {
        BdrCursor::new()
    }
}

struct Key {
    method: CString,
    path: CString,
}

fn key(method: &str, path: &str) -> Result<Key, Error> {
    Ok(Key {
        method: cstr(method, "method")?,
        path: cstr(path, "path")?,
    })
}

impl Bdr {
    /// Creates an empty cache with the default limits (32 MiB, 300 s).
    pub fn new() -> Result<Bdr, Error> {
        // SAFETY: no preconditions; NULL means allocation failed.
        NonNull::new(unsafe { sys::cwist_bdr_create() })
            .map(|raw| Bdr {
                raw,
                hooks: Mutex::new(Vec::new()),
            })
            .ok_or(Error::Call("cwist_bdr_create"))
    }

    /// Offers a serialized response to the cache. It is served after the
    /// same bytes were offered twice. The data is copied.
    pub fn put(&self, method: &str, path: &str, data: &[u8]) -> Result<(), Error> {
        let k = key(method, path)?;
        // SAFETY: the cache is live; key and data are copied.
        unsafe {
            sys::cwist_bdr_put(
                self.raw.as_ptr(),
                k.method.as_ptr(),
                k.path.as_ptr(),
                data.as_ptr().cast(),
                data.len(),
            )
        };
        Ok(())
    }

    /// Caches a response that is served from the first lookup on.
    pub fn put_fixed(&self, method: &str, path: &str, data: &[u8]) -> Result<(), Error> {
        let k = key(method, path)?;
        // SAFETY: as in put.
        unsafe {
            sys::cwist_bdr_put_fixed(
                self.raw.as_ptr(),
                k.method.as_ptr(),
                k.path.as_ptr(),
                data.as_ptr().cast(),
                data.len(),
            )
        };
        Ok(())
    }

    /// Caches a response whose source may change. Every hit calls
    /// `revalidate` first: `None` keeps serving the cached bytes, `Some`
    /// publishes the new bytes. The closure may run on any thread that
    /// looks the entry up, and lives until the cache is dropped. A panic in
    /// it is contained and keeps the cached bytes.
    pub fn put_revalidatable<F>(
        &self,
        method: &str,
        path: &str,
        data: &[u8],
        revalidate: F,
    ) -> Result<(), Error>
    where
        F: Fn() -> Option<Vec<u8>> + Send + Sync + 'static,
    {
        let k = key(method, path)?;
        let hook: Box<Box<Revalidate>> = Box::new(Box::new(revalidate));
        let arg = (&*hook as *const Box<Revalidate>)
            .cast_mut()
            .cast::<c_void>();
        self.hooks
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .push(hook);
        // SAFETY: the cache is live; key and data are copied; `arg` points
        // into a Box this value keeps until after cwist_bdr_destroy.
        unsafe {
            sys::cwist_bdr_put_revalidatable(
                self.raw.as_ptr(),
                k.method.as_ptr(),
                k.path.as_ptr(),
                data.as_ptr().cast(),
                data.len(),
                Some(revalidate_tramp),
                arg,
            )
        };
        Ok(())
    }

    /// A copy of the cached response for `method` and `path`, taken under
    /// an epoch pin (`cwist_bdr_get_pinned`), so a concurrent replacement
    /// cannot free it mid-copy.
    pub fn get(&self, method: &str, path: &str) -> Option<Vec<u8>> {
        let k = key(method, path).ok()?;
        let mut len = 0usize;
        let mut pin: *mut sys::bdr_blob_t = ptr::null_mut();
        // SAFETY: the cache is live; on a hit the blob is valid until the
        // unpin below.
        unsafe {
            let data = sys::cwist_bdr_get_pinned(
                self.raw.as_ptr(),
                k.method.as_ptr(),
                k.path.as_ptr(),
                &mut len,
                &mut pin,
            );
            let copy = (!data.is_null()).then(|| bytes(data.cast(), len).to_vec());
            if !pin.is_null() {
                sys::cwist_bdr_unpin(pin);
            }
            copy
        }
    }

    /// As [`Bdr::get`], with the per-connection fast path
    /// (`cwist_bdr_get_pinned_cursor`).
    pub fn get_with_cursor(
        &self,
        cursor: &mut BdrCursor,
        method: &str,
        path: &str,
    ) -> Option<Vec<u8>> {
        let k = key(method, path).ok()?;
        let mut len = 0usize;
        let mut pin: *mut sys::bdr_blob_t = ptr::null_mut();
        // SAFETY: as in get; the cursor is exclusively borrowed and holds no
        // ownership (CWIST validates it on every use).
        unsafe {
            let data = sys::cwist_bdr_get_pinned_cursor(
                self.raw.as_ptr(),
                k.method.as_ptr(),
                k.path.as_ptr(),
                path.len(),
                &mut len,
                &mut pin,
                &mut *cursor.raw,
            );
            let copy = (!data.is_null()).then(|| bytes(data.cast(), len).to_vec());
            if !pin.is_null() {
                sys::cwist_bdr_unpin(pin);
            }
            copy
        }
    }

    /// A copy of the cached response made by CWIST (`cwist_bdr_copy_get`).
    pub fn copy_get(&self, method: &str, path: &str) -> Option<Vec<u8>> {
        let k = key(method, path).ok()?;
        let mut len = 0usize;
        // SAFETY: the cache is live; the result is a cwist_alloc buffer of
        // `len` bytes that the guard frees.
        let buf = CBuf::new(
            unsafe {
                sys::cwist_bdr_copy_get(
                    self.raw.as_ptr(),
                    k.method.as_ptr(),
                    k.path.as_ptr(),
                    &mut len,
                )
            },
            sys::cwist_free,
        )?;
        // SAFETY: the buffer holds `len` bytes.
        Some(unsafe { bytes(buf.as_ptr().cast(), len) }.to_vec())
    }

    /// The legacy unpinned lookup (`cwist_bdr_get`). It needs `&mut self`:
    /// the pointer C returns is not protected against a concurrent
    /// replacement, and exclusive access rules one out while it is copied.
    pub fn get_unpinned(&mut self, method: &str, path: &str) -> Option<Vec<u8>> {
        let k = key(method, path).ok()?;
        let mut len = 0usize;
        // SAFETY: the cache is live and exclusively borrowed, so nothing
        // replaces the blob before it is copied.
        unsafe {
            let data = sys::cwist_bdr_get(
                self.raw.as_ptr(),
                k.method.as_ptr(),
                k.path.as_ptr(),
                &mut len,
            );
            (!data.is_null()).then(|| bytes(data.cast(), len).to_vec())
        }
    }

    /// Adjusts the guard rails: bytes kept in RAM, entry lifetime in
    /// seconds, and the hit count that forces relearning. Zero (or a
    /// non-positive age) keeps the current value.
    pub fn set_limits(&mut self, max_bytes: usize, max_entry_age_sec: i64, revalidate_hits: u64) {
        // SAFETY: the cache is live and exclusively borrowed; the limits
        // are plain fields.
        unsafe {
            sys::cwist_bdr_set_limits(
                self.raw.as_ptr(),
                max_bytes,
                max_entry_age_sec as sys::time_t,
                revalidate_hits,
            )
        };
    }
}

impl Drop for Bdr {
    fn drop(&mut self) {
        // SAFETY: the cache is live and owned; after this no hook can run,
        // so the hook list may be dropped (field drop order: after this).
        unsafe { sys::cwist_bdr_destroy(self.raw.as_ptr()) };
    }
}

unsafe extern "C" fn revalidate_tramp(
    arg: *mut c_void,
    out_data: *mut *mut c_void,
    out_len: *mut usize,
    out_free: *mut Option<unsafe extern "C" fn(*mut c_void)>,
) -> bool {
    let mut changed = false;
    catch_leak(|| {
        // SAFETY: arg is the Box<Revalidate> the owning Bdr keeps alive
        // while the cache exists.
        let hook = unsafe { &*arg.cast::<Box<Revalidate>>() };
        let Some(fresh) = hook() else {
            return;
        };
        if fresh.is_empty() {
            return;
        }
        // The cache frees the buffer with cwist_free, so it must come from
        // CWIST's allocator.
        // SAFETY: plain allocation; NULL keeps the cached bytes.
        let buf = unsafe { sys::cwist_alloc(fresh.len()) };
        if buf.is_null() {
            return;
        }
        // SAFETY: buf holds fresh.len() bytes; the out pointers are valid
        // for the call. Disown under full GC because the cache frees the
        // buffer later, possibly on another thread. A NULL releaser means
        // cwist_free.
        unsafe {
            sys::cwist_gc_scope_disown(buf);
            ptr::copy_nonoverlapping(fresh.as_ptr(), buf.cast::<u8>(), fresh.len());
            *out_data = buf;
            *out_len = fresh.len();
            *out_free = None;
        }
        changed = true;
    });
    changed
}
