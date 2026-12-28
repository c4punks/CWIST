//! HTTPS, HTTP/2 and HTTP/3 listener configuration for [`App`].

use crate::http::consume;
use crate::{App, Error};
use cwist_sys as sys;
use std::ffi::CString;

fn cstr(s: &str, what: &'static str) -> Result<CString, Error> {
    CString::new(s).map_err(|_| Error::InteriorNul(what))
}

fn check(err: sys::cwist_error_t, op: &'static str) -> Result<(), Error> {
    if consume(err) {
        Ok(())
    } else {
        Err(Error::Call(op))
    }
}

/// Process-wide TLS counters kept by CWIST's HTTPS listener.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct TlsStats {
    /// Completed handshakes.
    pub handshakes: i64,
    /// Handshakes that resumed a session.
    pub resumed: i64,
    /// Handshakes that negotiated TLS 1.2.
    pub tls12: i64,
    /// Handshakes that negotiated TLS 1.3.
    pub tls13: i64,
    /// Connections that negotiated AES-128-GCM.
    pub aes128_gcm: i64,
    /// Connections that negotiated AES-256-GCM.
    pub aes256_gcm: i64,
    /// Connections that negotiated ChaCha20-Poly1305.
    pub chacha20: i64,
    /// Connections that negotiated any other cipher.
    pub other_ciphers: i64,
    /// TLS connections open right now.
    pub active: i64,
}

impl TlsStats {
    /// Reads the current counters.
    pub fn read() -> TlsStats {
        // SAFETY: plain reads of process-wide atomic counters.
        unsafe {
            TlsStats {
                handshakes: sys::cwist_https_tls_handshakes_total() as i64,
                resumed: sys::cwist_https_tls_handshakes_resumed_total() as i64,
                tls12: sys::cwist_https_tls_handshakes_tls12_total() as i64,
                tls13: sys::cwist_https_tls_handshakes_tls13_total() as i64,
                aes128_gcm: sys::cwist_https_tls_ciphers_aes128_gcm_total() as i64,
                aes256_gcm: sys::cwist_https_tls_ciphers_aes256_gcm_total() as i64,
                chacha20: sys::cwist_https_tls_ciphers_chacha20_total() as i64,
                other_ciphers: sys::cwist_https_tls_ciphers_other_total() as i64,
                active: sys::cwist_https_tls_connections_active() as i64,
            }
        }
    }
}

impl App {
    /// Serves this app over TLS: [`App::listen`] then accepts HTTPS on its
    /// port with the PEM certificate chain and private key at these paths.
    /// The pair is loaded and checked here, so a bad file fails now and not
    /// at `listen`. Replace the pair later with [`App::reload_tls`].
    pub fn use_https(&mut self, cert_path: &str, key_path: &str) -> Result<(), Error> {
        let cert = cstr(cert_path, "certificate path")?;
        let key = cstr(key_path, "private key path")?;
        // SAFETY: the app and paths are live for the call; CWIST copies them.
        check(
            unsafe { sys::cwist_app_use_https(self.raw.as_ptr(), cert.as_ptr(), key.as_ptr()) },
            "cwist_app_use_https",
        )
    }

    /// Offers HTTP/2 (`h2`, negotiated with ALPN) on the HTTPS listener.
    pub fn use_https2(&mut self, enabled: bool) -> Result<(), Error> {
        // SAFETY: the app is live.
        check(
            unsafe { sys::cwist_app_use_https2(self.raw.as_ptr(), enabled) },
            "cwist_app_use_https2",
        )
    }

    /// Also serves HTTP/3 over QUIC (UDP, same port) next to HTTPS.
    pub fn use_https3(&mut self, enabled: bool) -> Result<(), Error> {
        // SAFETY: the app is live.
        check(
            unsafe { sys::cwist_app_use_https3(self.raw.as_ptr(), enabled) },
            "cwist_app_use_https3",
        )
    }

    /// Accepts cleartext HTTP/2 (`h2c`: prior knowledge or `Upgrade: h2c`)
    /// on the plain TCP listener.
    pub fn use_http2(&mut self, enabled: bool) -> Result<(), Error> {
        // SAFETY: the app is live.
        check(
            unsafe { sys::cwist_app_use_http2(self.raw.as_ptr(), enabled) },
            "cwist_app_use_http2",
        )
    }

    /// Serves HTTP/3 with an ephemeral self-signed certificate (no
    /// configuration; meant for development).
    pub fn use_http3(&mut self, enabled: bool) -> Result<(), Error> {
        // SAFETY: the app is live.
        check(
            unsafe { sys::cwist_app_use_http3(self.raw.as_ptr(), enabled) },
            "cwist_app_use_http3",
        )
    }

    /// Enables the post-quantum hybrid key exchange groups and requires
    /// TLS 1.3.
    pub fn use_pqc_layer(&mut self, enabled: bool) {
        // SAFETY: the app is live.
        unsafe { sys::cwist_app_use_pqc_layer(self.raw.as_ptr(), enabled) }
    }

    /// Sets the TLS key exchange groups as a colon-separated list, e.g.
    /// `"X25519MLKEM768:X25519:P-256"`; `None` restores automatic selection.
    pub fn set_tls_groups(&mut self, groups: Option<&str>) -> Result<(), Error> {
        let groups = groups.map(|g| cstr(g, "TLS groups")).transpose()?;
        // SAFETY: the app is live; CWIST copies the string.
        unsafe {
            sys::cwist_app_set_tls_groups(
                self.raw.as_ptr(),
                groups.as_ref().map_or(std::ptr::null(), |g| g.as_ptr()),
            )
        };
        Ok(())
    }

    /// Configures TLS Encrypted Client Hello. Supported on BoringSSL builds
    /// (`OPENSSL_IS_BORINGSSL && !CWIST_TLS_MBEDTLS`); fails on builds
    /// without BoringSSL ECH support (e.g. mbedTLS) or when the key or
    /// directory paths are missing or invalid.
    pub fn use_ech(&mut self, ech_key: &str, ech_dir: &str) -> Result<(), Error> {
        let key = cstr(ech_key, "ECH key path")?;
        let dir = cstr(ech_dir, "ECH directory")?;
        // SAFETY: the app and paths are live for the call.
        check(
            unsafe { sys::cwist_app_use_ech(self.raw.as_ptr(), key.as_ptr(), dir.as_ptr()) },
            "cwist_app_use_ech",
        )
    }
}
