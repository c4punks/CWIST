//! Reverse proxy: forwards HTTP/1.1, HTTP/2 and HTTP/3 requests to
//! HTTP/1.1 upstreams, and relays raw TCP and UDP ports.
//!
//! CWIST keeps the proxy rules and settings process-wide, so at most one
//! [`Proxy`] exists at a time; dropping it clears the rules and restores
//! the default settings.

use crate::support::{check, cstr, rc, timeout_ms};
use crate::Error;
use cwist_sys as sys;
use std::ffi::CString;
use std::os::raw::c_int;
use std::ptr;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;

static ACTIVE: AtomicBool = AtomicBool::new(false);

/// The proxy configuration of this process: settings plus forwarding
/// rules, served by [`Proxy::listen`]. `Send`, not `Sync`.
pub struct Proxy {
    /// Path strings the C settings point at; dropped after the reset in
    /// `Drop` has cleared those pointers.
    cert: Option<CString>,
    key: Option<CString>,
    upstream_ca: Option<CString>,
}

impl Proxy {
    /// Takes the process-wide proxy configuration, starting from the
    /// defaults. Fails while another `Proxy` exists.
    pub fn new() -> Result<Proxy, Error> {
        ACTIVE
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .map_err(|_| Error::Call("Proxy::new: a Proxy already exists"))?;
        // SAFETY: this value now is the only user of the proxy globals and
        // no proxy is serving.
        unsafe { sys::cwist_proxy_reset() };
        Ok(Proxy {
            cert: None,
            key: None,
            upstream_ca: None,
        })
    }

    /// Runs `f` on the C settings.
    fn config(&mut self, f: impl FnOnce(&mut sys::cwist_proxy_config)) {
        // SAFETY: `ACTIVE` makes this value the only Rust user of the
        // settings and `&mut self` the only thread; CWIST reads them only
        // inside cwist_proxy_listen, which also borrows or consumes self.
        f(unsafe { &mut *ptr::addr_of_mut!(sys::cwist_proxy) });
    }

    /// Serves HTTP/2: `h2` over TLS, `h2c` prior knowledge in cleartext.
    pub fn set_http2(&mut self, enabled: bool) {
        self.config(|c| c.h2_enabled = enabled);
    }

    /// Serves HTTP/3 on the UDP side of each origin port.
    pub fn set_http3(&mut self, enabled: bool) {
        self.config(|c| c.h3_enabled = enabled);
    }

    /// Lets clients move to the newest enabled protocol (`Alt-Svc`, ALPN).
    pub fn set_http_auto_promote(&mut self, enabled: bool) {
        self.config(|c| c.http_auto_promote = enabled);
    }

    /// The PEM certificate chain and key of the front listeners. Required
    /// by `https://` origins and not allowed with `http://` ones.
    pub fn set_tls(&mut self, cert_path: &str, key_path: &str) -> Result<(), Error> {
        let cert = cstr(cert_path, "certificate path")?;
        let key = cstr(key_path, "private key path")?;
        let (cert_ptr, key_ptr) = (cert.as_ptr(), key.as_ptr());
        self.config(|c| {
            c.cert_path = cert_ptr;
            c.key_path = key_ptr;
        });
        // The heap buffers the settings point at move into self; the old
        // ones are released only now that nothing points at them.
        self.cert = Some(cert);
        self.key = Some(key);
        Ok(())
    }

    /// Sends the client's `Host` upstream instead of the target authority.
    pub fn set_preserve_host(&mut self, enabled: bool) {
        self.config(|c| c.preserve_host = enabled);
    }

    /// The upstream connect timeout, rounded up to a whole millisecond
    /// (default 5 s).
    pub fn set_connect_timeout(&mut self, timeout: Duration) {
        self.config(|c| c.connect_timeout_ms = timeout_ms(timeout, c_int::MAX));
    }

    /// The timeout of a whole upstream exchange, rounded up to a whole
    /// millisecond (default 30 s).
    pub fn set_timeout(&mut self, timeout: Duration) {
        self.config(|c| c.timeout_ms = timeout_ms(timeout, c_int::MAX));
    }

    /// The largest upstream response body accepted (default 64 MiB).
    pub fn set_max_response_bytes(&mut self, bytes: usize) {
        self.config(|c| c.max_response_bytes = bytes);
    }

    /// The number of upstream worker threads per process (default 8).
    pub fn set_workers(&mut self, workers: usize) {
        self.config(|c| c.workers = workers);
    }

    /// Requires hybrid post-quantum key exchange on the front listeners
    /// and on every `https://` upstream.
    pub fn set_tls_auto_promote(&mut self, enabled: bool) {
        self.config(|c| c.tls_auto_promote = enabled);
    }

    /// The PEM CA bundle that verifies `https://` upstreams; `None` uses
    /// the system store.
    pub fn set_upstream_ca(&mut self, path: Option<&str>) -> Result<(), Error> {
        let ca = crate::support::opt_cstr(path, "CA bundle path")?;
        let ca_ptr = crate::support::opt_ptr(&ca);
        self.config(|c| c.upstream_ca_path = ca_ptr);
        self.upstream_ca = ca;
        Ok(())
    }

    /// Forwards requests for `origin` + `origin_route` to `target` +
    /// `target_route`. `origin` is `scheme://host[:port]` as the client
    /// names it; `target` is `http://host:port`, `https://host:port` or
    /// `host:port`. The longest matching route wins.
    pub fn route(
        &mut self,
        origin: &str,
        origin_route: &str,
        target: &str,
        target_route: &str,
    ) -> Result<(), Error> {
        let origin = cstr(origin, "origin")?;
        let origin_route = cstr(origin_route, "origin route")?;
        let target = cstr(target, "target")?;
        let target_route = cstr(target_route, "target route")?;
        // SAFETY: the strings are valid for the call; CWIST copies them.
        check(
            unsafe {
                sys::cwist_proxy_route(
                    origin.as_ptr(),
                    origin_route.as_ptr(),
                    target.as_ptr(),
                    target_route.as_ptr(),
                )
            },
            "cwist_proxy_route",
        )
    }

    /// Forwards every host and path on `origin_port` to
    /// `127.0.0.1:target_port`.
    pub fn port_forward(&mut self, origin_port: u16, target_port: u16) -> Result<(), Error> {
        // SAFETY: no pointer arguments.
        check(
            unsafe { sys::cwist_proxy_port_forward(origin_port, target_port) },
            "cwist_proxy_port_forward",
        )
    }

    /// Relays the raw TCP port `origin_port` to `target_host:target_port`.
    pub fn tcp_forward(
        &mut self,
        origin_port: u16,
        target_host: &str,
        target_port: u16,
    ) -> Result<(), Error> {
        let host = cstr(target_host, "target host")?;
        // SAFETY: the host is valid for the call; CWIST copies it.
        check(
            unsafe { sys::cwist_proxy_tcp_forward(origin_port, host.as_ptr(), target_port) },
            "cwist_proxy_tcp_forward",
        )
    }

    /// Relays the UDP port `origin_port` to `target_host:target_port`,
    /// with one upstream session per client address.
    pub fn udp_forward(
        &mut self,
        origin_port: u16,
        target_host: &str,
        target_port: u16,
    ) -> Result<(), Error> {
        let host = cstr(target_host, "target host")?;
        // SAFETY: as in tcp_forward.
        check(
            unsafe { sys::cwist_proxy_udp_forward(origin_port, host.as_ptr(), target_port) },
            "cwist_proxy_udp_forward",
        )
    }

    /// Serves every registered port until the process shuts down
    /// ([`shutdown`](crate::shutdown), SIGTERM or SIGINT), then clears the
    /// proxy configuration. Fails when nothing is registered or a listener
    /// cannot start, and while an [`App`](crate::App) is listening.
    ///
    /// # Safety
    ///
    /// HTTP rules are served through `cwist_app_listen`, which forks one
    /// worker per core unless `CWIST_WORKERS=1` is set in the environment.
    /// When it forks, the process must be single-threaded at the call, and
    /// every worker continues running the caller's code after this
    /// returns. With `CWIST_WORKERS=1`, or with only TCP and UDP rules,
    /// nothing forks and the call has no further requirements.
    pub unsafe fn listen(self) -> Result<(), Error> {
        let _guard = crate::server::ListenGuard::acquire()?;
        // SAFETY: the settings and rules are complete and owned by self,
        // which is consumed; forking is the caller's responsibility.
        let code = unsafe { sys::cwist_proxy_listen() };
        // SAFETY: the server has stopped and the guard is still held.
        unsafe { sys::cwist_shutdown_reset() };
        rc(code, "cwist_proxy_listen")
    }
}

impl Drop for Proxy {
    fn drop(&mut self) {
        // SAFETY: no proxy is serving (listen consumes the value and has
        // returned). The reset drops the rules and restores the default
        // settings, so nothing points at the path strings dropped next.
        unsafe { sys::cwist_proxy_reset() };
        ACTIVE.store(false, Ordering::Release);
    }
}
