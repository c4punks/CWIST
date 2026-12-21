/**
 * @file metrics.c
 * @brief Lock-free metrics registry and Prometheus exposition.
 */

#include <cwist/sys/metrics/metrics.h>
#include <cwist/net/http/http.h>
#include <cwist/net/http/https.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/core/mem/alloc.h>
#include "../../core/utils/number_internal.h"
#include <cwist/core/mem/gc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <cwist/sys/platform.h>
#if defined(CWIST_PLATFORM_HOSTED) && !defined(CWIST_PLATFORM_NO_PROC)
#include <sys/mman.h>
#define CWIST_METRICS_SHARED 1
#endif

/* -------------------------------------------------------------------------
 * Internal registry layout
 * ---------------------------------------------------------------------- */

struct cwist_metrics_registry {
    cwist_metric_t metrics[CWIST_METRIC_COUNT];
};

static const cwist_metric_t metric_defaults[CWIST_METRIC_COUNT] = {
    [CWIST_METRIC_URING_SQES_PENDING] = {.name = "cwist_io_uring_sqes_pending",
                                         .help = "Active io_uring SQEs waiting for kernel pickup",
                                         .type = CWIST_METRIC_GAUGE},
    [CWIST_METRIC_URING_BUFFERS_ACTIVE] = {.name = "cwist_io_uring_buffers_active",
                                           .help = "In-flight fixed buffers in io_uring pool",
                                           .type = CWIST_METRIC_GAUGE},
    [CWIST_METRIC_STREAMS_HTTP2] = {.name = "cwist_streams_http2",
                                    .help = "Active HTTP/2 streams",
                                    .type = CWIST_METRIC_GAUGE},
    [CWIST_METRIC_STREAMS_HTTP3] = {.name = "cwist_streams_http3",
                                    .help = "Active HTTP/3 streams",
                                    .type = CWIST_METRIC_GAUGE},
    [CWIST_METRIC_FLOW_WINDOW_HEALTH] = {.name = "cwist_flow_window_health",
                                         .help = "Flow-control window health (0-100)",
                                         .type = CWIST_METRIC_GAUGE},
    [CWIST_METRIC_VALIDATION_ERRORS] = {.name = "cwist_validation_errors",
                                        .help = "Validation error frequency",
                                        .type = CWIST_METRIC_COUNTER},
    [CWIST_METRIC_REQUESTS_TOTAL] = {.name = "cwist_requests_total",
                                     .help = "Total HTTP requests handled",
                                     .type = CWIST_METRIC_COUNTER},
    [CWIST_METRIC_REQUEST_DURATION_NS] = {.name = "cwist_request_duration_ns",
                                          .help = "Request duration sum in nanoseconds",
                                          .type = CWIST_METRIC_COUNTER},
    [CWIST_METRIC_HTTP_HEADER_OVERFLOW] =
        {.name = "cwist_http_header_overflow_total",
         .help = "HTTP/1.1 connections dropped because headers exceeded the read buffer",
         .type = CWIST_METRIC_COUNTER},
    [CWIST_METRIC_H2_HEADERS_DROPPED] =
        {.name = "cwist_h2_headers_dropped_total",
         .help = "HTTP/2 header fields dropped due to unresolvable HPACK index",
         .type = CWIST_METRIC_COUNTER},
    [CWIST_METRIC_HTTP_IDLE_REAPED] =
        {.name = "cwist_http_idle_reaped_total",
         .help = "Idle C1M keep-alive connections closed by the idle sweep timer",
         .type = CWIST_METRIC_COUNTER},
    [CWIST_METRIC_HTTP_CONTINUATION_SHED] =
        {.name = "cwist_http_continuation_shed_total",
         .help = "Pipelined HTTP/1.1 continuations dropped due to full reactor queue",
         .type = CWIST_METRIC_COUNTER},
    [CWIST_METRIC_TLS_HANDSHAKES_TOTAL] = {.name = "cwist_tls_handshakes_total",
                                           .help = "TLS handshakes completed (full + resumed)",
                                           .type = CWIST_METRIC_COUNTER},
    [CWIST_METRIC_TLS_HANDSHAKES_RESUMED] = {.name = "cwist_tls_handshakes_resumed_total",
                                             .help =
                                                 "TLS handshakes resumed via session ID or ticket",
                                             .type = CWIST_METRIC_COUNTER},
    [CWIST_METRIC_TLS_CONNECTIONS_ACTIVE] = {.name = "cwist_tls_connections_active",
                                             .help = "Currently established TLS connections",
                                             .type = CWIST_METRIC_GAUGE},
    [CWIST_METRIC_TLS_HANDSHAKES_TLS12] = {.name = "cwist_tls_handshakes_tls12_total",
                                           .help = "TLS handshakes that negotiated TLS 1.2",
                                           .type = CWIST_METRIC_COUNTER},
    [CWIST_METRIC_TLS_HANDSHAKES_TLS13] = {.name = "cwist_tls_handshakes_tls13_total",
                                           .help = "TLS handshakes that negotiated TLS 1.3",
                                           .type = CWIST_METRIC_COUNTER},
    [CWIST_METRIC_TLS_CIPHERS_AES128_GCM] =
        {.name = "cwist_tls_ciphers_aes128_gcm_total",
         .help = "TLS handshakes negotiated with TLS_AES_128_GCM_SHA256",
         .type = CWIST_METRIC_COUNTER},
    [CWIST_METRIC_TLS_CIPHERS_AES256_GCM] =
        {.name = "cwist_tls_ciphers_aes256_gcm_total",
         .help = "TLS handshakes negotiated with TLS_AES_256_GCM_SHA384",
         .type = CWIST_METRIC_COUNTER},
    [CWIST_METRIC_TLS_CIPHERS_CHACHA20] =
        {.name = "cwist_tls_ciphers_chacha20_total",
         .help = "TLS handshakes negotiated with TLS_CHACHA20_POLY1305_SHA256",
         .type = CWIST_METRIC_COUNTER},
    [CWIST_METRIC_TLS_CIPHERS_OTHER] = {.name = "cwist_tls_ciphers_other_total",
                                        .help = "TLS handshakes negotiated with any other cipher",
                                        .type = CWIST_METRIC_COUNTER},
};

/* -------------------------------------------------------------------------
 * Singleton registry
 * ---------------------------------------------------------------------- */

/**
 * @brief Return the process-wide singleton metrics registry.
 *
 * Initializes the registry on first call; later calls return the same
 * address. Processes forked after the first call share it. All metric atomics are zero-initialized from the metric_defaults table.
 *
 * @return Pointer to the singleton registry.
 */
static cwist_metrics_registry_t g_reg_local;
static cwist_metrics_registry_t *g_reg = &g_reg_local;
static pthread_once_t g_reg_once = PTHREAD_ONCE_INIT;

/* #1672: the registry lives in a shared anonymous mapping, so worker
 * processes forked after it exists (cwist_app_listen() creates it before
 * forking CWIST_WORKERS) update and report one set of values instead of one
 * per worker. The atomics are lock-free, so they work across processes. */
static void cwist_metrics_registry_init(void) {
#ifdef CWIST_METRICS_SHARED
    void *shared = mmap(NULL, sizeof(cwist_metrics_registry_t), PROT_READ | PROT_WRITE,
                        MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    /* Only when the atomics need no lock, which would be per process. */
    if (shared != MAP_FAILED && !atomic_is_lock_free(&g_reg_local.metrics[0].value.raw)) {
        munmap(shared, sizeof(cwist_metrics_registry_t));
        shared = MAP_FAILED;
    }
    if (shared != MAP_FAILED) g_reg = (cwist_metrics_registry_t *)shared;
#endif
    memcpy(g_reg->metrics, metric_defaults, sizeof(metric_defaults));
    for (int i = 0; i < CWIST_METRIC_COUNT; ++i) {
        atomic_init(&g_reg->metrics[i].value.raw, 0);
        atomic_init(&g_reg->metrics[i].count, 0);
        atomic_init(&g_reg->metrics[i].sum, 0);
    }
}

cwist_metrics_registry_t *cwist_metrics_registry(void) {
    pthread_once(&g_reg_once, cwist_metrics_registry_init);
    return g_reg;
}

/**
 * @brief Reset all metrics in a registry to zero.
 *
 * @param reg Registry to reset; NULL is a no-op.
 */
void cwist_metrics_reset(cwist_metrics_registry_t *reg) {
    if (!reg) return;
    for (int i = 0; i < CWIST_METRIC_COUNT; ++i) {
        atomic_store_explicit(&reg->metrics[i].value.raw, 0, memory_order_relaxed);
        atomic_store_explicit(&reg->metrics[i].count, 0, memory_order_relaxed);
        atomic_store_explicit(&reg->metrics[i].sum, 0, memory_order_relaxed);
    }
}

/* -------------------------------------------------------------------------
 * Lock-free updates
 * ---------------------------------------------------------------------- */

static bool cwist_metrics_tls_value(cwist_metric_id_t id, uintmax_t *value) {
    static const struct {
        cwist_metric_id_t id;
        long (*read)(void);
    } tls_counters[] = {
        {CWIST_METRIC_TLS_HANDSHAKES_TOTAL, cwist_https_tls_handshakes_total},
        {CWIST_METRIC_TLS_HANDSHAKES_RESUMED, cwist_https_tls_handshakes_resumed_total},
        {CWIST_METRIC_TLS_CONNECTIONS_ACTIVE, cwist_https_tls_connections_active},
        {CWIST_METRIC_TLS_HANDSHAKES_TLS12, cwist_https_tls_handshakes_tls12_total},
        {CWIST_METRIC_TLS_HANDSHAKES_TLS13, cwist_https_tls_handshakes_tls13_total},
        {CWIST_METRIC_TLS_CIPHERS_AES128_GCM, cwist_https_tls_ciphers_aes128_gcm_total},
        {CWIST_METRIC_TLS_CIPHERS_AES256_GCM, cwist_https_tls_ciphers_aes256_gcm_total},
        {CWIST_METRIC_TLS_CIPHERS_CHACHA20, cwist_https_tls_ciphers_chacha20_total},
        {CWIST_METRIC_TLS_CIPHERS_OTHER, cwist_https_tls_ciphers_other_total},
    };
    for (size_t i = 0; i < sizeof(tls_counters) / sizeof(tls_counters[0]); ++i) {
        if (tls_counters[i].id == id) {
            *value = (uintmax_t)tls_counters[i].read();
            return true;
        }
    }
    return false;
}

/**
 * @brief Increment a metric's value by one and bump its observation count.
 *
 * Lock-free relaxed atomic update; safe to call from any thread.
 *
 * @param reg Registry holding the metric; NULL is a no-op.
 * @param id Metric identifier; out-of-range ids are ignored.
 */
void cwist_metric_inc(cwist_metrics_registry_t *reg, cwist_metric_id_t id) {
    if (!reg || id < 0 || id >= CWIST_METRIC_COUNT) return;
    atomic_fetch_add_explicit(&reg->metrics[id].value.raw, 1000, memory_order_relaxed);
    atomic_fetch_add_explicit(&reg->metrics[id].count, 1, memory_order_relaxed);
}

/**
 * @brief Add a delta to a metric's value and bump its observation count.
 *
 * Lock-free relaxed atomic update; safe to call from any thread.
 *
 * @param reg Registry holding the metric; NULL is a no-op.
 * @param id Metric identifier; out-of-range ids are ignored.
 * @param delta Value increment to add.
 */
void cwist_metric_add(cwist_metrics_registry_t *reg, cwist_metric_id_t id, uintmax_t delta) {
    if (!reg || id < 0 || id >= CWIST_METRIC_COUNT || delta > UINTMAX_MAX / 1000) return;
    atomic_fetch_add_explicit(&reg->metrics[id].value.raw, delta * 1000, memory_order_relaxed);
    atomic_fetch_add_explicit(&reg->metrics[id].count, 1, memory_order_relaxed);
}

static bool cwist_metric_scaled_value(long double value, intmax_t *scaled) {
    if (!cwist_number_long_double_is_finite(value)) return false;
    /* INTMAX_MIN is an exact power of two (-2^63), so both bounds are exact
     * in IEEE binary64 and x87 80-bit long double. Check rounded < upper so
     * rounding up to 2^63 never reaches the intmax_t cast. */
    const long double lower = (long double)INTMAX_MIN;
    const long double upper = -lower;
    if (value < lower / 1000.0L || value > upper / 1000.0L) return false;
    long double rounded = roundl(value * 1000.0L);
    if (!cwist_number_long_double_is_finite(rounded) || rounded < lower || rounded >= upper) {
        return false;
    }
    *scaled = (intmax_t)rounded;
    return true;
}

/**
 * @brief Set a gauge metric to an absolute value.
 *
 * The value is stored with fixed-point scaling: the raw value is
 * roundl(value * 1000), so one unit is 0.001 in rendered output.
 *
 * @param reg Registry holding the metric; NULL is a no-op.
 * @param id Metric identifier; out-of-range ids are ignored.
 * @param value New absolute value.
 */
void cwist_metric_set(cwist_metrics_registry_t *reg, cwist_metric_id_t id, long double value) {
    if (!reg || id < 0 || id >= CWIST_METRIC_COUNT) return;
    intmax_t scaled;
    if (!cwist_metric_scaled_value(value, &scaled)) return;
    atomic_store_explicit(&reg->metrics[id].value.raw, (uintmax_t)scaled, memory_order_relaxed);
}

/**
 * @brief Observe a sample for a metric: accumulate sum and bump the count.
 *
 * The value is stored with fixed-point scaling (roundl(value * 1000)),
 * added to both the raw accumulated value and the sum, while the
 * observation count is incremented by one. Lock-free relaxed atomic
 * update; safe to call from any thread.
 *
 * @param reg Registry holding the metric; NULL is a no-op.
 * @param id Metric identifier; out-of-range ids are ignored.
 * @param value Observed sample value.
 */
void cwist_metric_observe(cwist_metrics_registry_t *reg, cwist_metric_id_t id, long double value) {
    if (!reg || id < 0 || id >= CWIST_METRIC_COUNT) return;
    intmax_t scaled;
    if (!cwist_metric_scaled_value(value, &scaled)) return;
    atomic_fetch_add_explicit(&reg->metrics[id].value.raw, (uintmax_t)scaled, memory_order_relaxed);
    atomic_fetch_add_explicit(&reg->metrics[id].count, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&reg->metrics[id].sum, (uintmax_t)scaled, memory_order_relaxed);
}

void cwist_metric_set_f64(cwist_metrics_registry_t *reg, cwist_metric_id_t id, double value) {
    cwist_metric_set(reg, id, (long double)value);
}

void cwist_metric_observe_f64(cwist_metrics_registry_t *reg, cwist_metric_id_t id, double value) {
    cwist_metric_observe(reg, id, (long double)value);
}

/**
 * @brief Read the current raw value of a metric.
 *
 * Acquire load of the stored raw (fixed-point scaled) value. For
 * CWIST_METRIC_HTTP_CONTINUATION_SHED the value is read live from the
 * net/http shed counter instead of the registry.
 *
 * @param reg Registry holding the metric; NULL returns 0.
 * @param id Metric identifier; out-of-range ids return 0.
 * @return Current raw metric value.
 */
uintmax_t cwist_metric_load(const cwist_metrics_registry_t *reg, cwist_metric_id_t id) {
    if (!reg || id < 0 || id >= CWIST_METRIC_COUNT) return 0;
    if (id == CWIST_METRIC_HTTP_CONTINUATION_SHED)
        return (uintmax_t)cwist_http_continuation_shed_count() * 1000;
    uintmax_t live = 0;
    if (cwist_metrics_tls_value(id, &live)) return live * 1000;
    return atomic_load_explicit(&reg->metrics[id].value.raw, memory_order_acquire);
}

/* -------------------------------------------------------------------------
 * Prometheus exposition
 * ---------------------------------------------------------------------- */

/**
 * @brief Map a metric type enum to its Prometheus exposition type string.
 * @param t Metric type.
 * @return Static string "counter", "gauge", "histogram", or "unknown".
 */
static const char *type_str(cwist_metric_type_t t) {
    switch (t) {
        case CWIST_METRIC_COUNTER: return "counter";
        case CWIST_METRIC_GAUGE: return "gauge";
        case CWIST_METRIC_HISTOGRAM: return "histogram";
        default: return "unknown";
    }
}

/* One metric family plus its update count. The count is its own counter
 * family with HELP/TYPE lines, so strict parsers do not see an undeclared
 * sample. Numbers are formatted by metric_u2s(): casting to unsigned long
 * wrapped the milli-unit raw value on wasm32 and 32-bit ARM, and %ju is not
 * available in every embedded printf (newlib-nano) (#971). */
#define METRIC_FMT                              \
    "# HELP %s %s\n"                            \
    "# TYPE %s %s\n"                            \
    "%s %s%s.%s\n"                              \
    "# HELP %s_count Number of updates to %s\n" \
    "# TYPE %s_count counter\n"                 \
    "%s_count %s\n\n"

#define HISTOGRAM_FMT                  \
    "# HELP %s %s\n"                   \
    "# TYPE %s histogram\n"            \
    "%s_bucket{le=\"+Inf\"} %s\n"      \
    "%s_sum %s%s.%s\n"                 \
    "%s_count %s\n\n"

/** Format @p v in decimal, zero-padded to at least @p min_digits. */
static const char *metric_u2s(uintmax_t v, int min_digits, char out[24]) {
    char *p = out + 23;
    *p = '\0';
    int n = 0;
    do {
        *--p = (char)('0' + (int)(v % 10));
        v /= 10;
        n++;
    } while ((v || n < min_digits) && p > out);
    return p;
}

/**
 * @brief Render the full registry in Prometheus text exposition format.
 *
 * HTTP shed and TLS counters are read from their live owners without
 * modifying the registry. The output buffer grows by doubling and is
 * heap-allocated; the caller owns it.
 *
 * @param reg Registry to render; NULL returns NULL.
 * @return Newly allocated NUL-terminated exposition text, or NULL on
 *         allocation or formatting failure.
 */
char *cwist_metrics_render_prometheus(const cwist_metrics_registry_t *reg) {
    if (!reg) return NULL;

    size_t cap = 4096;
    char *buf = (char *)cwist_alloc(cap);
    if (!buf) return NULL;
    size_t len = 0;

    for (int i = 0; i < CWIST_METRIC_COUNT; ++i) {
        const cwist_metric_t *m = &reg->metrics[i];
        uintmax_t raw = atomic_load_explicit(&m->value.raw, memory_order_acquire);
        uintmax_t cnt = atomic_load_explicit(&m->count, memory_order_acquire);
        uintmax_t live = 0;
        if (i == CWIST_METRIC_HTTP_CONTINUATION_SHED) {
            live = (uintmax_t)cwist_http_continuation_shed_count();
            raw = live * 1000;
            cnt = live;
        } else if (cwist_metrics_tls_value((cwist_metric_id_t)i, &live)) {
            raw = live * 1000;
            cnt = live;
        }
        uintmax_t sample = (m->type == CWIST_METRIC_HISTOGRAM)
                               ? atomic_load_explicit(&m->sum, memory_order_acquire)
                               : raw;
        const char *sign = "";
        uintmax_t whole = sample / 1000;
        uintmax_t fraction = sample % 1000;
        if ((m->type == CWIST_METRIC_GAUGE || m->type == CWIST_METRIC_HISTOGRAM) &&
            (intmax_t)sample < 0) {
            sign = "-";
            uintmax_t magnitude = (uintmax_t)(-((intmax_t)sample + 1)) + 1;
            whole = magnitude / 1000;
            fraction = magnitude % 1000;
        }

        char whole_buf[24], fraction_buf[24], cnt_buf[24];
        const char *whole_s = metric_u2s(whole, 1, whole_buf);
        const char *fraction_s = metric_u2s(fraction, 3, fraction_buf);
        const char *cnt_s = metric_u2s(cnt, 1, cnt_buf);
        int need = (m->type == CWIST_METRIC_HISTOGRAM)
                       ? snprintf(NULL, 0, HISTOGRAM_FMT, m->name, m->help, m->name, m->name,
                                  cnt_s, m->name, sign, whole_s, fraction_s, m->name, cnt_s)
                       : snprintf(NULL, 0, METRIC_FMT, m->name, m->help, m->name,
                                  type_str(m->type), m->name, sign, whole_s, fraction_s, m->name,
                                  m->name, m->name, m->name, cnt_s);
        if (need < 0) {
            cwist_free(buf);
            return NULL;
        }

        size_t required = (size_t)need + 1;
        if (required > cap - len) {
            size_t new_cap = cap;
            while (required > new_cap - len) new_cap *= 2;
            char *nb = (char *)cwist_realloc(buf, new_cap);
            if (!nb) {
                cwist_free(buf);
                return NULL;
            }
            buf = nb;
            cap = new_cap;
        }

        int written = (m->type == CWIST_METRIC_HISTOGRAM)
                          ? snprintf(buf + len, cap - len, HISTOGRAM_FMT, m->name, m->help,
                                     m->name, m->name, cnt_s, m->name, sign, whole_s, fraction_s,
                                     m->name, cnt_s)
                          : snprintf(buf + len, cap - len, METRIC_FMT, m->name, m->help, m->name,
                                     type_str(m->type), m->name, sign, whole_s, fraction_s,
                                     m->name, m->name, m->name, m->name, cnt_s);
        if (written < 0 || (size_t)written >= cap - len) {
            cwist_free(buf);
            return NULL;
        }
        len += (size_t)written;
    }

    buf[len] = '\0';
    cwist_gc_scope_disown(buf);
    return buf;
}

/**
 * @brief HTTP handler that serves the metrics registry as Prometheus text.
 *
 * On success sets the response status to 200 OK with the exposition text
 * as body and a Prometheus text Content-Type header. On render failure
 * sets 500 INTERNAL_ERROR with a "metrics render failed" body.
 *
 * @param res Response to fill; NULL is a no-op. The body sstring is
 *        assigned via cwist_sstring_assign.
 */
void cwist_metrics_serve_http(cwist_http_response *res) {
    if (!res) return;
    cwist_metrics_registry_t *reg = cwist_metrics_registry();
    char *text = cwist_metrics_render_prometheus(reg);
    if (!text) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_sstring_assign(res->body, "metrics render failed");
        return;
    }
    cwist_error_t body_err = cwist_sstring_assign(res->body, text);
    cwist_free(text);
    if (!cwist_error_is_ok(&body_err)) {
        cwist_error_dispose(&body_err);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_error_dispose(&body_err);
    cwist_error_t header_err = cwist_http_header_add(
        &res->headers, "Content-Type", "text/plain; version=0.0.4; charset=utf-8");
    if (!cwist_error_is_ok(&header_err)) {
        cwist_error_dispose(&header_err);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_error_dispose(&header_err);
    res->status_code = CWIST_HTTP_OK;
}
