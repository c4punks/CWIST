//! The process-wide Prometheus metrics registry.

use crate::{Error, Response};
use cwist_sys as sys;
use std::ffi::{c_void, CStr};

/// One of the framework's predefined metrics.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[non_exhaustive]
pub enum Metric {
    /// io_uring submissions waiting for the kernel.
    UringSqesPending,
    /// In-flight io_uring fixed buffers.
    UringBuffersActive,
    /// Active HTTP/2 streams.
    StreamsHttp2,
    /// Active HTTP/3 streams.
    StreamsHttp3,
    /// Flow-control window health (0 to 100).
    FlowWindowHealth,
    /// Validation errors.
    ValidationErrors,
    /// HTTP requests handled.
    RequestsTotal,
    /// Sum of request durations in nanoseconds.
    RequestDurationNs,
    /// HTTP/1 connections dropped for oversized headers.
    HttpHeaderOverflow,
    /// HTTP/2 header fields dropped for an unresolvable HPACK index.
    H2HeadersDropped,
    /// Pipelined continuations dropped because the reactor queue was full.
    HttpContinuationShed,
    /// TLS handshakes completed.
    TlsHandshakesTotal,
    /// TLS handshakes resumed.
    TlsHandshakesResumed,
    /// Established TLS connections.
    TlsConnectionsActive,
    /// Idle keep-alive connections closed by the sweep timer.
    HttpIdleReaped,
}

impl Metric {
    fn to_sys(self) -> sys::cwist_metric_id_t {
        match self {
            Metric::UringSqesPending => sys::CWIST_METRIC_URING_SQES_PENDING,
            Metric::UringBuffersActive => sys::CWIST_METRIC_URING_BUFFERS_ACTIVE,
            Metric::StreamsHttp2 => sys::CWIST_METRIC_STREAMS_HTTP2,
            Metric::StreamsHttp3 => sys::CWIST_METRIC_STREAMS_HTTP3,
            Metric::FlowWindowHealth => sys::CWIST_METRIC_FLOW_WINDOW_HEALTH,
            Metric::ValidationErrors => sys::CWIST_METRIC_VALIDATION_ERRORS,
            Metric::RequestsTotal => sys::CWIST_METRIC_REQUESTS_TOTAL,
            Metric::RequestDurationNs => sys::CWIST_METRIC_REQUEST_DURATION_NS,
            Metric::HttpHeaderOverflow => sys::CWIST_METRIC_HTTP_HEADER_OVERFLOW,
            Metric::H2HeadersDropped => sys::CWIST_METRIC_H2_HEADERS_DROPPED,
            Metric::HttpContinuationShed => sys::CWIST_METRIC_HTTP_CONTINUATION_SHED,
            Metric::TlsHandshakesTotal => sys::CWIST_METRIC_TLS_HANDSHAKES_TOTAL,
            Metric::TlsHandshakesResumed => sys::CWIST_METRIC_TLS_HANDSHAKES_RESUMED,
            Metric::TlsConnectionsActive => sys::CWIST_METRIC_TLS_CONNECTIONS_ACTIVE,
            Metric::HttpIdleReaped => sys::CWIST_METRIC_HTTP_IDLE_REAPED,
        }
    }
}

fn registry() -> *mut sys::cwist_metrics_registry_t {
    // SAFETY: returns the lazily created process-wide registry.
    unsafe { sys::cwist_metrics_registry() }
}

/// Adds 1 to a counter. Thread-safe (atomic).
pub fn inc(metric: Metric) {
    // SAFETY: the registry is process-wide and updated atomically.
    unsafe { sys::cwist_metric_inc(registry(), metric.to_sys()) };
}

/// Adds `delta` to a counter. Thread-safe (atomic).
// uintmax_t is u64 here but not necessarily everywhere.
#[allow(clippy::useless_conversion)]
pub fn add(metric: Metric, delta: u64) {
    // SAFETY: as in inc.
    unsafe { sys::cwist_metric_add(registry(), metric.to_sys(), delta.into()) };
}

/// The current raw value of a metric. Counters are stored scaled by 1000.
// uintmax_t is u64 here but not necessarily everywhere.
#[allow(clippy::useless_conversion)]
pub fn load(metric: Metric) -> u64 {
    // SAFETY: as in inc.
    unsafe { sys::cwist_metric_load(registry(), metric.to_sys()) }.into()
}

/// Sets a gauge to `value`. The value is stored as `round(value * 1000)`;
/// NaN, an infinity or a value outside the storable range is ignored.
/// Thread-safe (atomic).
pub fn set(metric: Metric, value: f64) {
    // SAFETY: as in inc.
    unsafe { sys::cwist_metric_set_f64(registry(), metric.to_sys(), value) };
}

/// Records one sample of a summary metric: `value` is added to the
/// metric's value and sum and its count goes up by one. NaN, an infinity
/// or a value outside the storable range is ignored. Thread-safe (atomic).
pub fn observe(metric: Metric, value: f64) {
    // SAFETY: as in inc.
    unsafe { sys::cwist_metric_observe_f64(registry(), metric.to_sys(), value) };
}

/// Resets every metric to zero.
pub fn reset() {
    // SAFETY: as in inc.
    unsafe { sys::cwist_metrics_reset(registry()) };
}

/// The registry in Prometheus text exposition format.
pub fn render_prometheus() -> Result<String, Error> {
    // SAFETY: the registry is live; the result is a cwist_alloc buffer
    // released with cwist_free below.
    let text = unsafe { sys::cwist_metrics_render_prometheus(registry()) };
    if text.is_null() {
        return Err(Error::Call("cwist_metrics_render_prometheus"));
    }
    // SAFETY: text is a NUL-terminated string we own until the free below.
    let out = unsafe { CStr::from_ptr(text) }
        .to_string_lossy()
        .into_owned();
    // SAFETY: text came from CWIST's allocator and is not used afterwards.
    unsafe { sys::cwist_free(text.cast::<c_void>()) };
    Ok(out)
}

impl Response<'_> {
    /// Fills the response with the current Prometheus snapshot and its
    /// `Content-Type`.
    pub fn metrics(&mut self) -> Result<(), Error> {
        let res = self.live()?;
        // SAFETY: the response is live.
        unsafe { sys::cwist_metrics_serve_http(res) };
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn render_prometheus_returns_text_and_frees_via_cwist_free() {
        inc(Metric::RequestsTotal);
        let text = render_prometheus().expect("render_prometheus");
        assert!(text.contains("cwist_requests_total"));
    }
}
