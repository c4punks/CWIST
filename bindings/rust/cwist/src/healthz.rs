//! Health probes behind `/healthz`, `/live` and `/ready`
//! ([`App::enable_healthz`](crate::App::enable_healthz)).

use crate::support::{catch_leak, check, cstr};
use crate::{Error, Response};
use cwist_sys as sys;
use std::cell::RefCell;
use std::ffi::{c_void, CStr, CString};
use std::os::raw::{c_char, c_int};

/// Health of one subsystem, or of all of them together.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum HealthStatus {
    /// Healthy.
    Ok,
    /// Working, but impaired.
    Degraded,
    /// Down or unreachable.
    Fail,
}

impl HealthStatus {
    fn to_sys(self) -> sys::cwist_health_status_t {
        match self {
            HealthStatus::Ok => sys::CWIST_HEALTH_OK,
            HealthStatus::Degraded => sys::CWIST_HEALTH_DEGRADED,
            HealthStatus::Fail => sys::CWIST_HEALTH_FAIL,
        }
    }

    fn from_sys(s: sys::cwist_health_status_t) -> HealthStatus {
        match s {
            sys::CWIST_HEALTH_OK => HealthStatus::Ok,
            sys::CWIST_HEALTH_DEGRADED => HealthStatus::Degraded,
            _ => HealthStatus::Fail,
        }
    }
}

/// The result of one probe, from [`run`].
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProbeResult {
    /// Probe name.
    pub name: String,
    /// What the probe reported.
    pub status: HealthStatus,
    /// Optional detail.
    pub message: Option<String>,
}

type Probe = dyn Fn() -> (HealthStatus, Option<&'static CStr>) + Send + Sync + 'static;

struct ProbeCtx {
    name: CString,
    probe: Box<Probe>,
}

/// How many probe names a thread keeps. The registry holds at most 16
/// probes, so one evaluation writes at most 16 slots.
const NAME_SLOTS: usize = 64;

thread_local! {
    /// The names this thread reported last. CWIST reads the `name` of a
    /// probe result after every probe has run, when the probe's context
    /// may already be released, so the name cannot point into the
    /// context: each call copies it into the next slot here, which stays
    /// untouched for the following `NAME_SLOTS - 1` probe calls of this
    /// thread.
    static NAMES: RefCell<(Vec<CString>, usize)> = const { RefCell::new((Vec::new(), 0)) };
}

fn park_name(name: &CStr) -> *const c_char {
    NAMES.with(|names| {
        let (slots, next) = &mut *names.borrow_mut();
        let at = *next;
        *next = (at + 1) % NAME_SLOTS;
        if at < slots.len() {
            slots[at] = name.to_owned();
        } else {
            slots.push(name.to_owned());
        }
        slots[at].as_ptr()
    })
}

unsafe extern "C" fn probe_tramp(ctx: *mut c_void) -> sys::cwist_health_probe_t {
    // SAFETY: ctx is the ProbeCtx of this registration, alive until
    // drop_probe runs, which CWIST does only after the last call.
    let ctx = unsafe { &*ctx.cast::<ProbeCtx>() };
    // A panicking probe reports FAIL.
    let mut result = (HealthStatus::Fail, None);
    // Never NULL: CWIST prints it without a check.
    let mut name: *const c_char = b"\0".as_ptr().cast();
    catch_leak(|| {
        name = park_name(&ctx.name);
        result = (ctx.probe)();
    });
    sys::cwist_health_probe_t {
        name,
        status: result.0.to_sys(),
        message: result.1.map_or(std::ptr::null(), CStr::as_ptr),
    }
}

unsafe extern "C" fn drop_probe(ctx: *mut c_void) {
    catch_leak(|| {
        // SAFETY: ctx came from Box::into_raw in `register`; CWIST calls
        // this hook exactly once per registration.
        drop(unsafe { Box::from_raw(ctx.cast::<ProbeCtx>()) });
    });
}

/// Registers a probe in the process-wide registry, or replaces the probe
/// already registered under `name`. Probes run in registration order on
/// whichever thread answers `/healthz`.
///
/// The probe returns its status and an optional static message. A panic in
/// it reports [`HealthStatus::Fail`].
///
/// The registry owns the closure and drops it exactly once: at
/// [`unregister`], when another probe replaces it under the same name, or
/// before this returns an error (the registry is full). CWIST waits for a
/// running call of the probe before it drops it. A probe that is still
/// registered when the process exits is never dropped, because the
/// registry is never torn down.
pub fn register<F>(name: &str, probe: F) -> Result<(), Error>
where
    F: Fn() -> (HealthStatus, Option<&'static CStr>) + Send + Sync + 'static,
{
    let name = cstr(name, "probe name")?;
    let name_ptr = name.as_ptr();
    let ctx = Box::into_raw(Box::new(ProbeCtx {
        name,
        probe: Box::new(probe),
    }));
    // SAFETY: CWIST copies the name (name_ptr points into the boxed
    // context, which is live here); the registry owns ctx from this call
    // on and runs drop_probe exactly once, right away on failure.
    let registered = unsafe {
        sys::cwist_healthz_register_ex(name_ptr, Some(probe_tramp), ctx.cast(), Some(drop_probe))
    };
    if registered {
        Ok(())
    } else {
        Err(Error::Call("cwist_healthz_register_ex"))
    }
}

/// A plain function for [`register_fn`] or [`register_static_fn`].
pub type ProbeFn = fn() -> (HealthStatus, &'static CStr, Option<&'static CStr>);

unsafe extern "C" fn probe_fn_tramp(ctx: *mut c_void) -> sys::cwist_health_probe_t {
    // SAFETY: ctx is the registered function pointer, and function
    // and data pointers have the same size and representation on every
    // platform CWIST supports.
    let probe = unsafe { std::mem::transmute::<*mut c_void, ProbeFn>(ctx) };
    let mut result: (HealthStatus, &'static CStr, Option<&'static CStr>) =
        (HealthStatus::Fail, Default::default(), None);
    catch_leak(|| result = probe());
    sys::cwist_health_probe_t {
        name: result.1.as_ptr(),
        status: result.0.to_sys(),
        message: result.2.map_or(std::ptr::null(), CStr::as_ptr),
    }
}

/// Registers a plain function. The registry copies `name` for replacement
/// and removal. The function returns its status, a static name for the
/// report and an optional static message.
pub fn register_fn(name: &str, probe: ProbeFn) -> Result<(), Error> {
    let name = cstr(name, "probe name")?;
    // SAFETY: register_ex copies the temporary CString before it returns.
    // The function pointer is valid for the life of the program.
    let registered = unsafe {
        sys::cwist_healthz_register_ex(
            name.as_ptr(),
            Some(probe_fn_tramp),
            probe as *mut c_void,
            None,
        )
    };
    if registered {
        Ok(())
    } else {
        Err(Error::Call("cwist_healthz_register_ex"))
    }
}

/// Like [`register_fn`], but borrows a static UTF-8 C string so registration
/// needs no allocation.
pub fn register_static_fn(name: &'static CStr, probe: ProbeFn) -> Result<(), Error> {
    // The caller must be able to pass the same name to unregister(&str).
    name.to_str().map_err(|_| Error::Utf8)?;
    // SAFETY: both the borrowed name and the function pointer are static.
    let registered = unsafe {
        sys::cwist_healthz_register(name.as_ptr(), Some(probe_fn_tramp), probe as *mut c_void)
    };
    if registered {
        Ok(())
    } else {
        Err(Error::Call("cwist_healthz_register"))
    }
}

/// Probe kind filter for liveness and readiness checks.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ProbeKind {
    /// Liveness probes only (`CWIST_HEALTHZ_LIVENESS`).
    Liveness,
    /// Readiness probes only (`CWIST_HEALTHZ_READINESS`).
    Readiness,
    /// Both liveness and readiness probes (`CWIST_HEALTHZ_ALL`).
    All,
}

impl ProbeKind {
    fn to_sys(self) -> c_int {
        match self {
            ProbeKind::Liveness => sys::CWIST_HEALTHZ_LIVENESS as c_int,
            ProbeKind::Readiness => sys::CWIST_HEALTHZ_READINESS as c_int,
            ProbeKind::All => sys::CWIST_HEALTHZ_ALL as c_int,
        }
    }
}

/// Registers a plain-function probe tagged with a [`ProbeKind`] (liveness,
/// readiness, or both) in the process-wide registry.
///
/// Like [`register_fn`], nothing is allocated on the Rust side and a panic in
/// the probe is caught at the C boundary and reported as [`HealthStatus::Fail`].
pub fn register_fn_with_kind(name: &str, kind: ProbeKind, probe: ProbeFn) -> Result<(), Error> {
    let name = cstr(name, "probe name")?;
    // SAFETY: NULL targets the default global registry; the name is copied;
    // the context is the function pointer itself, valid for the life of the
    // program; `probe_fn_tramp` catches any panic.
    check(
        unsafe {
            sys::cwist_healthz_add_probe_ex(
                std::ptr::null_mut(),
                name.as_ptr(),
                Some(probe_fn_tramp),
                probe as *mut c_void,
                kind.to_sys(),
            )
        },
        "cwist_healthz_add_probe_ex",
    )
}

/// Evaluates all probes matching `kind` and returns `(is_ok, json_body)`.
///
/// `is_ok` is `true` only when every matching probe reported
/// [`HealthStatus::Ok`]. `json_body` holds the serialized JSON summary
/// (`{"status":...,"probes":[...]}`).
pub fn check_kind(kind: ProbeKind) -> (bool, String) {
    // Up to 16 probes are supported by the registry; 16 KiB comfortably holds
    // the serialized JSON summary.
    let mut buf = vec![0u8; 16 * 1024];
    // SAFETY: NULL targets the default global registry; `buf` is writable for
    // its length and NUL-terminated by CWIST on return.
    let healthy = unsafe {
        sys::cwist_healthz_check_kind(
            std::ptr::null_mut(),
            kind.to_sys(),
            buf.as_mut_ptr().cast(),
            buf.len(),
        )
    };
    // SAFETY: CWIST always NUL-terminates `buf` when `out_cap > 0`.
    let json = unsafe { CStr::from_ptr(buf.as_ptr().cast()) }
        .to_string_lossy()
        .into_owned();
    (healthy, json)
}

/// Removes the probe registered under `name` and drops its closure.
pub fn unregister(name: &str) -> Result<(), Error> {
    let name = cstr(name, "probe name")?;
    // SAFETY: the name is only compared for the call.
    unsafe { sys::cwist_healthz_unregister(name.as_ptr()) };
    Ok(())
}

/// Runs every probe and returns their results with the overall status:
/// `Ok` only when all are, `Fail` when any failed, `Degraded` otherwise.
pub fn run() -> (HealthStatus, Vec<ProbeResult>) {
    const MAX: usize = 64;
    // SAFETY: an all-zero probe result (NULL strings, status 0) is valid.
    let mut probes: [sys::cwist_health_probe_t; MAX] = unsafe { std::mem::zeroed() };
    let mut count = 0usize;
    let mut overall = sys::CWIST_HEALTH_OK;
    // SAFETY: the array holds MAX entries; the out pointers are valid.
    unsafe { sys::cwist_healthz_run(probes.as_mut_ptr(), MAX, &mut count, &mut overall) };
    let text = |p: *const c_char| {
        // SAFETY: names and messages are NULL or NUL-terminated strings
        // that outlive the run (registered names, static messages).
        (!p.is_null()).then(|| unsafe { CStr::from_ptr(p) }.to_string_lossy().into_owned())
    };
    let results = probes[..count.min(MAX)]
        .iter()
        .map(|p| ProbeResult {
            name: text(p.name).unwrap_or_default(),
            status: HealthStatus::from_sys(p.status),
            message: text(p.message),
        })
        .collect();
    (HealthStatus::from_sys(overall), results)
}

impl Response<'_> {
    /// Fills the response with the health report as JSON: 200 when every
    /// probe is healthy, 503 otherwise.
    pub fn healthz(&mut self) -> Result<(), Error> {
        let res = self.live()?;
        // SAFETY: the response is live.
        unsafe { sys::cwist_app_healthz(res) };
        Ok(())
    }
}
