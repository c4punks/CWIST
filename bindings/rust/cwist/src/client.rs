//! HTTP clients: the libcurl-backed HTTP/1.1 and HTTP/2 client and the
//! lsquic-backed HTTP/3 client.

use crate::http::{Headers, OwnedResponse};
use crate::support::{check, cstr, opt_cstr, opt_ptr, rc, timeout_ms};
use crate::{Error, Method};
use cwist_sys as sys;
use std::ptr::{self, NonNull};
use std::time::Duration;

fn body_parts(body: Option<&[u8]>) -> (*const std::os::raw::c_char, usize) {
    match body {
        Some(b) if !b.is_empty() => (b.as_ptr().cast(), b.len()),
        _ => (ptr::null(), 0),
    }
}

/// A synchronous HTTP/1.1 and HTTP/2 client (libcurl), destroyed on drop.
///
/// One client keeps its connection and TLS session between requests and
/// keeps no cookies. Configure it with `&mut self`, then share it:
/// requests on one client are serialized by CWIST, so it is `Send + Sync`
/// (use one client per thread for parallel transfers).
pub struct HttpClient {
    raw: NonNull<sys::cwist_http_client>,
}

// SAFETY: CWIST serializes requests on one client; configuration needs
// `&mut self`.
unsafe impl Send for HttpClient {}
// SAFETY: as above.
unsafe impl Sync for HttpClient {}

impl HttpClient {
    /// Creates a client.
    pub fn new() -> Result<HttpClient, Error> {
        // SAFETY: no preconditions; NULL means creation failed.
        NonNull::new(unsafe { sys::cwist_http_client_create() })
            .map(|raw| HttpClient { raw })
            .ok_or(Error::Call("cwist_http_client_create"))
    }

    /// Whether redirects are followed (default: yes). A request with
    /// custom headers is never redirected, so credentials in them are not
    /// forwarded to another origin.
    pub fn set_follow_redirects(&mut self, follow: bool) {
        // SAFETY: the client is live and exclusively borrowed.
        unsafe { sys::cwist_http_client_set_follow_redirects(self.raw.as_ptr(), follow.into()) };
    }

    /// The request timeout, rounded up to a whole millisecond (default 30 s);
    /// zero disables it.
    pub fn set_timeout(&mut self, timeout: Duration) {
        let ms = timeout_ms(timeout, std::os::raw::c_int::MAX);
        // SAFETY: as above.
        unsafe { sys::cwist_http_client_set_timeout_ms(self.raw.as_ptr(), ms) };
    }

    /// The TCP/TLS connection timeout, rounded up to a whole millisecond;
    /// zero uses the libcurl default.
    pub fn set_connect_timeout(&mut self, timeout: Duration) {
        let ms = timeout_ms(timeout, std::os::raw::c_long::MAX);
        // SAFETY: as above.
        unsafe { sys::cwist_http_client_set_connect_timeout_ms(self.raw.as_ptr(), ms) };
    }

    /// Configures an outbound HTTP/HTTPS/SOCKS proxy URL (e.g.
    /// `"http://127.0.0.1:8080"`), or clears it with `None`.
    pub fn set_proxy(&mut self, proxy_url: Option<&str>) -> Result<(), Error> {
        let proxy_url = opt_cstr(proxy_url, "proxy URL")?;
        // SAFETY: as above; the URL is copied by CWIST.
        check(
            unsafe { sys::cwist_http_client_set_proxy(self.raw.as_ptr(), opt_ptr(&proxy_url)) },
            "cwist_http_client_set_proxy",
        )
    }

    /// Configures a client TLS certificate and optional private key for mTLS.
    ///
    /// Pass `(None, None)` to clear any configured client certificate. Passing
    /// `Some(cert)` with `None` is allowed when the PEM file holds both the
    /// certificate and key; passing `(None, Some(_))` is rejected by CWIST.
    pub fn set_client_cert(
        &mut self,
        cert_path: Option<&str>,
        key_path: Option<&str>,
    ) -> Result<(), Error> {
        let cert_path = opt_cstr(cert_path, "client cert path")?;
        let key_path = opt_cstr(key_path, "client key path")?;
        // SAFETY: as above; both paths are copied by CWIST.
        check(
            unsafe {
                sys::cwist_http_client_set_client_cert(
                    self.raw.as_ptr(),
                    opt_ptr(&cert_path),
                    opt_ptr(&key_path),
                )
            },
            "cwist_http_client_set_client_cert",
        )
    }

    /// Allows `file://` URLs below `root_dir` (they are rejected by
    /// default); `None` disables them again.
    pub fn set_file_root(&mut self, root_dir: Option<&str>) -> Result<(), Error> {
        let root = opt_cstr(root_dir, "file root")?;
        // SAFETY: as above; the path is copied.
        rc(
            unsafe { sys::cwist_http_client_set_file_root(self.raw.as_ptr(), opt_ptr(&root)) },
            "cwist_http_client_set_file_root",
        )
    }

    /// The PEM CA bundle for TLS verification; `None` is the system
    /// default.
    pub fn set_ca_bundle(&mut self, path: Option<&str>) -> Result<(), Error> {
        let path = opt_cstr(path, "CA bundle path")?;
        // SAFETY: as above; the path is copied.
        unsafe { sys::cwist_http_client_set_ca_bundle(self.raw.as_ptr(), opt_ptr(&path)) };
        Ok(())
    }

    /// Caches `Alt-Svc` answers, so later requests may move to HTTP/3
    /// (default: off).
    pub fn enable_altsvc(&mut self, enabled: bool) {
        // SAFETY: as above.
        unsafe { sys::cwist_http_client_enable_altsvc(self.raw.as_ptr(), enabled.into()) };
    }

    /// The file the `Alt-Svc` cache is kept in across restarts; `None`
    /// keeps it in memory.
    pub fn set_altsvc_db(&mut self, path: Option<&str>) -> Result<(), Error> {
        let path = opt_cstr(path, "Alt-Svc cache path")?;
        // SAFETY: as above; the path is copied.
        unsafe { sys::cwist_http_client_set_altsvc_db(self.raw.as_ptr(), opt_ptr(&path)) };
        Ok(())
    }

    /// Performs a request and returns the response. `url` is absolute
    /// (`https://example.com/path`).
    pub fn request(
        &self,
        method: Method,
        url: &str,
        headers: Option<&Headers>,
        body: Option<&[u8]>,
    ) -> Result<OwnedResponse, Error> {
        let url = cstr(url, "URL")?;
        let (body, body_len) = body_parts(body);
        let mut out: *mut sys::cwist_http_response = ptr::null_mut();
        // SAFETY: the client is live (CWIST serializes concurrent
        // requests); url, headers and body are read for the call; `out`
        // receives a response this call then owns.
        let err = unsafe {
            sys::cwist_http_client_request(
                self.raw.as_ptr(),
                url.as_ptr(),
                method.to_sys(),
                headers.map_or(ptr::null_mut(), Headers::as_ptr),
                body,
                body_len,
                &mut out,
            )
        };
        // SAFETY: out is NULL or a new response nothing else owns.
        let response = unsafe { OwnedResponse::adopt(out) };
        check(err, "cwist_http_client_request")?;
        response.ok_or(Error::Call("cwist_http_client_request"))
    }
}

impl Drop for HttpClient {
    fn drop(&mut self) {
        // SAFETY: the client is live and owned by this value.
        unsafe { sys::cwist_http_client_destroy(self.raw.as_ptr()) };
    }
}

/// Counters of an [`Http3Client`]'s incoming datagram queue.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct DatagramStats {
    /// Datagrams queued so far.
    pub enqueued: u64,
    /// Datagrams taken with [`Http3Client::recv_datagram`].
    pub dequeued: u64,
    /// Datagrams dropped because the queue was full.
    pub dropped_full: u64,
    /// Datagrams dropped because memory could not be allocated.
    pub dropped_alloc: u64,
    /// Datagrams waiting now.
    pub queue_depth: usize,
}

/// A synchronous HTTP/3 client (lsquic), destroyed on drop.
///
/// It talks to one server, set with [`Http3Client::set_server`]. CWIST
/// documents no thread-safety for it, so it is neither `Send` nor `Sync`.
pub struct Http3Client {
    raw: NonNull<sys::cwist_http3_client>,
}

impl Http3Client {
    /// Creates a client.
    pub fn new() -> Result<Http3Client, Error> {
        // SAFETY: no preconditions; NULL means creation failed.
        NonNull::new(unsafe { sys::cwist_http3_client_create() })
            .map(|raw| Http3Client { raw })
            .ok_or(Error::Call("cwist_http3_client_create"))
    }

    /// The server later requests go to: `host` is used for SNI and
    /// `:authority`, `port` is the UDP port.
    pub fn set_server(&mut self, host: &str, port: u16) -> Result<(), Error> {
        let host = cstr(host, "host")?;
        // SAFETY: the client is live; the host is copied.
        rc(
            unsafe { sys::cwist_http3_client_set_server(self.raw.as_ptr(), host.as_ptr(), port) },
            "cwist_http3_client_set_server",
        )
    }

    /// Loads a PEM CA bundle; `None` reloads the system trust store.
    /// Verification stays on either way.
    pub fn set_ca_bundle(&mut self, ca_path: Option<&str>) -> Result<(), Error> {
        let path = opt_cstr(ca_path, "CA bundle path")?;
        // SAFETY: the client is live; the path is read for the call.
        rc(
            unsafe { sys::cwist_http3_client_set_ca_bundle(self.raw.as_ptr(), opt_ptr(&path)) },
            "cwist_http3_client_set_ca_bundle",
        )
    }

    /// Turns TLS certificate verification off (`true`) or back on. Off
    /// trusts any server certificate: for self-signed development setups
    /// only.
    pub fn set_insecure(&mut self, insecure: bool) {
        // SAFETY: the client is live.
        unsafe { sys::cwist_http3_client_set_insecure(self.raw.as_ptr(), insecure.into()) };
    }

    /// The request timeout, rounded up to a whole millisecond (default 30 s;
    /// zero selects the default).
    pub fn set_timeout(&mut self, timeout: Duration) {
        let ms = timeout_ms(timeout, std::os::raw::c_int::MAX);
        // SAFETY: the client is live.
        unsafe { sys::cwist_http3_client_set_timeout_ms(self.raw.as_ptr(), ms) };
    }

    /// How long to wait for the QUIC handshake and stream creation, rounded
    /// up to a whole millisecond (default 5 s; zero selects the default).
    pub fn set_connect_timeout(&mut self, timeout: Duration) {
        let ms = timeout_ms(timeout, std::os::raw::c_int::MAX);
        // SAFETY: the client is live.
        unsafe { sys::cwist_http3_client_set_conn_timeout_ms(self.raw.as_ptr(), ms) };
    }

    /// How many times a request is retried after a timeout or a lost
    /// connection, with exponential backoff.
    pub fn set_max_retries(&mut self, max_retries: u32) {
        let n = i32::try_from(max_retries).unwrap_or(i32::MAX);
        // SAFETY: the client is live.
        unsafe { sys::cwist_http3_client_set_max_retries(self.raw.as_ptr(), n) };
    }

    /// The delay before the first retry, rounded up to a whole millisecond
    /// (default 1 s); it doubles each time.
    pub fn set_retry_delay(&mut self, delay: Duration) {
        let ms = timeout_ms(delay, std::os::raw::c_int::MAX);
        // SAFETY: the client is live.
        unsafe { sys::cwist_http3_client_set_retry_delay_ms(self.raw.as_ptr(), ms) };
    }

    /// Enables 0-RTT session resumption: with a ticket from an earlier
    /// session, application data goes out in the first flight.
    pub fn enable_0rtt(&mut self, enabled: bool) {
        // SAFETY: the client is live.
        unsafe { sys::cwist_http3_client_enable_0rtt(self.raw.as_ptr(), enabled.into()) };
    }

    /// Enables QUIC datagrams (RFC 9221) without reporting failures; see
    /// [`Http3Client::enable_datagrams`] for the checked form.
    pub fn enable_datagrams_unchecked(&mut self, enabled: bool) {
        // SAFETY: the client is live.
        unsafe { sys::cwist_http3_client_enable_datagrams(self.raw.as_ptr(), enabled.into()) };
    }

    /// Enables QUIC datagrams (RFC 9221). Fails while a connection is
    /// open or when the engine cannot be recreated.
    pub fn enable_datagrams(&mut self, enabled: bool) -> Result<(), Error> {
        // SAFETY: the client is live.
        check(
            unsafe {
                sys::cwist_http3_client_enable_datagrams_checked(self.raw.as_ptr(), enabled.into())
            },
            "cwist_http3_client_enable_datagrams_checked",
        )
    }

    /// Uses raw datagrams and HTTP Datagrams on the same connection (the
    /// CWIST datagram channel), reporting only success or failure.
    pub fn enable_datagram_channel_unchecked(&mut self, enabled: bool) -> Result<(), Error> {
        // SAFETY: the client is live.
        rc(
            unsafe {
                sys::cwist_http3_client_enable_datagram_channel(self.raw.as_ptr(), enabled.into())
            },
            "cwist_http3_client_enable_datagram_channel",
        )
    }

    /// As [`Http3Client::enable_datagram_channel_unchecked`], through the
    /// checked C call.
    pub fn enable_datagram_channel(&mut self, enabled: bool) -> Result<(), Error> {
        // SAFETY: the client is live.
        check(
            unsafe {
                sys::cwist_http3_client_enable_datagram_channel_checked(
                    self.raw.as_ptr(),
                    enabled.into(),
                )
            },
            "cwist_http3_client_enable_datagram_channel_checked",
        )
    }

    /// Performs a request for `path` on the configured server, connecting
    /// first when needed, and blocks until the whole response arrived or
    /// the timeout passed.
    pub fn request(
        &mut self,
        method: Method,
        path: &str,
        headers: Option<&Headers>,
        body: Option<&[u8]>,
    ) -> Result<OwnedResponse, Error> {
        let path = cstr(path, "path")?;
        let (body, body_len) = body_parts(body);
        let mut out: *mut sys::cwist_http_response = ptr::null_mut();
        // SAFETY: the client is live and exclusively borrowed; path,
        // headers and body are read for the call; `out` receives a
        // response this call then owns.
        let err = unsafe {
            sys::cwist_http3_client_request(
                self.raw.as_ptr(),
                path.as_ptr(),
                method.to_sys(),
                headers.map_or(ptr::null_mut(), Headers::as_ptr),
                body,
                body_len,
                &mut out,
            )
        };
        // SAFETY: out is NULL or a new response nothing else owns.
        let response = unsafe { OwnedResponse::adopt(out) };
        check(err, "cwist_http3_client_request")?;
        response.ok_or(Error::Call("cwist_http3_client_request"))
    }

    /// Progresses the client's UDP and QUIC state machine, waiting up to
    /// `timeout` (at least 1 ms) for a packet. Drives any open HTTP/3
    /// connection, including raw QUIC datagrams between requests.
    pub fn poll(&mut self, timeout: Duration) -> Result<(), Error> {
        let ms = timeout_ms(timeout, std::os::raw::c_int::MAX);
        // SAFETY: the client is live; `cwist_webtransport_client_poll` drives
        // the client's QUIC engine regardless of WebTransport.
        rc(
            unsafe { sys::cwist_webtransport_client_poll(self.raw.as_ptr(), ms) },
            "cwist_webtransport_client_poll",
        )
    }

    /// Sends one unreliable datagram on the open connection. Datagrams
    /// must be enabled.
    pub fn send_datagram(&mut self, data: &[u8]) -> Result<(), Error> {
        // SAFETY: the client is live; data is copied during the call.
        rc(
            unsafe {
                sys::cwist_http3_client_send_datagram(
                    self.raw.as_ptr(),
                    data.as_ptr().cast(),
                    data.len(),
                )
            },
            "cwist_http3_client_send_datagram",
        )
    }

    /// Takes the next received datagram without blocking. `None` when none
    /// is waiting, or when the next one is larger than `max_len` (it then
    /// stays queued).
    pub fn recv_datagram(&mut self, max_len: usize) -> Option<Vec<u8>> {
        let mut buf = vec![0u8; max_len.max(1)];
        // SAFETY: the client is live; the buffer holds buf.len() bytes.
        let n = unsafe {
            sys::cwist_http3_client_recv_datagram(
                self.raw.as_ptr(),
                buf.as_mut_ptr().cast(),
                buf.len(),
            )
        };
        let n = usize::try_from(n).ok()?;
        buf.truncate(n);
        Some(buf)
    }

    /// The counters of the incoming datagram queue.
    pub fn datagram_stats(&self) -> DatagramStats {
        // SAFETY: an all-zero stats struct is valid; the call fills it
        // under the client's datagram lock.
        let stats = unsafe {
            let mut stats: sys::cwist_http3_datagram_stats = std::mem::zeroed();
            sys::cwist_http3_client_get_datagram_stats(self.raw.as_ptr(), &mut stats);
            stats
        };
        DatagramStats {
            enqueued: stats.enqueued,
            dequeued: stats.dequeued,
            dropped_full: stats.dropped_full,
            dropped_alloc: stats.dropped_alloc,
            queue_depth: stats.queue_depth,
        }
    }
}

impl Drop for Http3Client {
    fn drop(&mut self) {
        // SAFETY: the client is live and owned by this value.
        unsafe { sys::cwist_http3_client_destroy(self.raw.as_ptr()) };
    }
}
