//! Health probes behind `/healthz`, `/live` and `/ready`
//! ([`App::enable_healthz`](crate::App::enable_healthz)).

use crate::support::{catch_leak, cstr};
use crate::{Error, Response};
use cwist_sys as sys;
use std::ffi::{c_void, CStr};
use std::os::raw::c_char;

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
    name: *const c_char,
    probe: Box<Probe>,
}

unsafe extern "C" fn probe_tramp(ctx: *mut c_void) -> sys::cwist_health_probe_t {
    // SAFETY: ctx is the leaked ProbeCtx of this registration; it is never
    // freed.
    let ctx = unsafe { &*ctx.cast::<ProbeCtx>() };
    // A panicking probe reports FAIL.
    let mut result = (HealthStatus::Fail, None);
    catch_leak(|| result = (ctx.probe)());
    sys::cwist_health_probe_t {
        name: ctx.name,
        status: result.0.to_sys(),
        message: result.1.map_or(std::ptr::null(), CStr::as_ptr),
    }
}

/// Registers a probe in the process-wide registry, or replaces the probe
/// already registered under `name`. Probes run in registration order on
/// whichever thread answers `/healthz`.
///
/// The probe returns its status and an optional static message. A panic in
/// it reports [`HealthStatus::Fail`].
///
/// The name and the closure are leaked on purpose: CWIST calls probes
/// outside its registry lock and has no way to tell a caller that a probe
/// has finished for the last time, so freeing them at [`unregister`] could
/// free a closure that is still running. Register long-lived probes once.
/// Fails when the registry is full.
pub fn register<F>(name: &str, probe: F) -> Result<(), Error>
where
    F: Fn() -> (HealthStatus, Option<&'static CStr>) + Send + Sync + 'static,
{
    let name: &'static CStr = Box::leak(cstr(name, "probe name")?.into_boxed_c_str());
    let ctx: &'static ProbeCtx = Box::leak(Box::new(ProbeCtx {
        name: name.as_ptr(),
        probe: Box::new(probe),
    }));
    // SAFETY: name and ctx live for the rest of the process, as the
    // registry requires; the trampoline contains panics.
    let registered = unsafe {
        sys::cwist_healthz_register(
            name.as_ptr(),
            Some(probe_tramp),
            (ctx as *const ProbeCtx).cast_mut().cast(),
        )
    };
    if registered {
        Ok(())
    } else {
        Err(Error::Call("cwist_healthz_register"))
    }
}

/// Deactivates the probe registered under `name`.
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
