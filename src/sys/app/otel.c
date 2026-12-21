/**
 * @file otel.c
 * @brief OpenTelemetry tracing middleware (#402).
 *
 * The middleware records one SERVER span per request and pushes it onto a
 * bounded ring; a background thread drains the ring in batches and POSTs
 * them to the collector as OTLP/HTTP JSON.  Export is fail-open: a full ring
 * drops its oldest span and a failed POST drops the batch, so the collector
 * never slows or fails a request.
 *
 * The exporter thread is started by the first span a process records, and a
 * pthread_atfork child hook forgets the parent's thread and spans, so every
 * worker process exports its own spans.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/middleware.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/net/http/http.h>
#include <cwist/net/http/http_client.h>
#include <cwist/net/http/async.h>
#include "../../net/http/async_internal.h"
#include <cjson/cJSON.h>
#include <openssl/rand.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define OTEL_DEFAULT_ENDPOINT "http://localhost:4318/v1/traces"
#define OTEL_DEFAULT_SERVICE "cwist"
#define OTEL_DEFAULT_QUEUE 512U
#define OTEL_DEFAULT_BATCH 64U
#define OTEL_EXPORT_TIMEOUT_MS 2000
#define OTEL_SHUTDOWN_BUDGET_MS 2000
#define OTEL_TRACE_ID_HEX 32U
#define OTEL_SPAN_ID_HEX 16U

typedef struct {
    char trace_id[OTEL_TRACE_ID_HEX + 1];
    char span_id[OTEL_SPAN_ID_HEX + 1];
    char parent_span_id[OTEL_SPAN_ID_HEX + 1]; /* "" for a root span */
    cwist_http_method_t method;
    char path[256];
    int status;
    uint64_t start_ns;
    uint64_t end_ns;
} otel_span_t;

/* Configuration is fixed by the first cwist_mw_otel_trace() call; the
 * middleware is a plain function pointer, so there is one exporter per
 * process.  g_otel_lock guards the ring and the writer state. */
static struct {
    char *endpoint;
    char *service_name;
    size_t batch;
    otel_span_t *ring;
    size_t cap;
    size_t head;
    size_t count;
    bool configured;
    bool exporter_alive;
    bool exporter_stop;
    uint64_t stop_deadline_ns;
    bool atexit_registered;
    bool atfork_registered;
    pthread_t exporter;
} g_otel;
static pthread_mutex_t g_otel_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_otel_work = PTHREAD_COND_INITIALIZER;

/* Trace context of the requests running on this thread, innermost first, for
 * cwist_mw_otel_get_trace_id() (same scheme as cwist_mw_jwt_get_claims()). */
typedef struct otel_ctx {
    const cwist_http_request *req;
    const char *trace_id;
    struct otel_ctx *outer;
} otel_ctx;
static _Thread_local otel_ctx *t_otel_ctx;

static uint64_t otel_unix_nanos(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t otel_mono_nanos(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static bool otel_is_hex(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

static bool otel_is_zero(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s[i] != '0') return false;
    }
    return true;
}

/* Random non-zero id of `nibbles` lowercase hex digits. */
static void otel_random_id(char *out, size_t nibbles) {
    static const char hex[] = "0123456789abcdef";
    uint8_t bytes[OTEL_TRACE_ID_HEX / 2];
    do {
        if (RAND_bytes(bytes, (int)(nibbles / 2)) != 1) memset(bytes, 0x5a, sizeof(bytes));
        for (size_t i = 0; i < nibbles / 2; i++) {
            out[2 * i] = hex[bytes[i] >> 4];
            out[2 * i + 1] = hex[bytes[i] & 0xF];
        }
        out[nibbles] = '\0';
    } while (otel_is_zero(out, nibbles));
}

/* W3C trace-context: "vv-<32 hex trace-id>-<16 hex parent-id>-ff", version
 * not "ff", ids not all zero.  Later versions may append "-..." fields. */
static bool otel_parse_traceparent(const char *h, char *trace_id, char *parent_id) {
    if (!h || strlen(h) < 55) return false;
    if (!otel_is_hex(h, 2) || strncmp(h, "ff", 2) == 0 || h[2] != '-') return false;
    if (!otel_is_hex(h + 3, OTEL_TRACE_ID_HEX) || otel_is_zero(h + 3, OTEL_TRACE_ID_HEX) ||
        h[35] != '-')
        return false;
    if (!otel_is_hex(h + 36, OTEL_SPAN_ID_HEX) || otel_is_zero(h + 36, OTEL_SPAN_ID_HEX) ||
        h[52] != '-')
        return false;
    if (!otel_is_hex(h + 53, 2) || (h[55] != '\0' && (strncmp(h, "00", 2) == 0 || h[55] != '-')))
        return false;
    memcpy(trace_id, h + 3, OTEL_TRACE_ID_HEX);
    trace_id[OTEL_TRACE_ID_HEX] = '\0';
    memcpy(parent_id, h + 36, OTEL_SPAN_ID_HEX);
    parent_id[OTEL_SPAN_ID_HEX] = '\0';
    return true;
}

static cJSON *otel_attr(const char *key, cJSON *value, const char *type) {
    cJSON *a = cJSON_CreateObject();
    if (!a || !cJSON_AddStringToObject(a, "key", key)) {
        cJSON_Delete(value);
        cJSON_Delete(a);
        return NULL;
    }
    cJSON *object = cJSON_AddObjectToObject(a, "value");
    if (!object || !cJSON_AddItemToObject(object, type, value)) {
        cJSON_Delete(value);
        cJSON_Delete(a);
        return NULL;
    }
    return a;
}

static bool otel_add_attr(cJSON *array, const char *key, cJSON *value, const char *type) {
    cJSON *a = otel_attr(key, value, type);
    if (!a || !cJSON_AddItemToArray(array, a)) {
        cJSON_Delete(a);
        return false;
    }
    return true;
}

/* OTLP/HTTP JSON body for `n` spans (uint64 fields are strings per the
 * protobuf JSON mapping). */
static char *otel_encode_spans(const otel_span_t *spans, size_t n) {
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    cJSON *resource_spans = cJSON_AddArrayToObject(root, "resourceSpans");
    cJSON *rs = cJSON_CreateObject();
    if (!resource_spans || !rs || !cJSON_AddItemToArray(resource_spans, rs)) {
        cJSON_Delete(rs);
        goto oom;
    }
    cJSON *resource = cJSON_AddObjectToObject(rs, "resource");
    cJSON *rattrs = resource ? cJSON_AddArrayToObject(resource, "attributes") : NULL;
    if (!rattrs || !otel_add_attr(rattrs, "service.name", cJSON_CreateString(g_otel.service_name),
                                  "stringValue"))
        goto oom;
    cJSON *scope_spans = cJSON_AddArrayToObject(rs, "scopeSpans");
    cJSON *ss = cJSON_CreateObject();
    if (!scope_spans || !ss || !cJSON_AddItemToArray(scope_spans, ss)) {
        cJSON_Delete(ss);
        goto oom;
    }
    cJSON *scope = cJSON_AddObjectToObject(ss, "scope");
    cJSON *out = cJSON_AddArrayToObject(ss, "spans");
    if (!scope || !out || !cJSON_AddStringToObject(scope, "name", "cwist")) goto oom;

    for (size_t i = 0; i < n; i++) {
        const otel_span_t *s = &spans[i];
        const char *method = cwist_http_method_to_string(s->method);
        char num[24];
        cJSON *span = cJSON_CreateObject();
        if (!span) goto oom;
        bool ok = cJSON_AddStringToObject(span, "traceId", s->trace_id) &&
                  cJSON_AddStringToObject(span, "spanId", s->span_id) &&
                  (!s->parent_span_id[0] ||
                   cJSON_AddStringToObject(span, "parentSpanId", s->parent_span_id)) &&
                  cJSON_AddStringToObject(span, "name", method) &&
                  cJSON_AddNumberToObject(span, "kind", 2);
        snprintf(num, sizeof(num), "%llu", (unsigned long long)s->start_ns);
        ok = ok && cJSON_AddStringToObject(span, "startTimeUnixNano", num);
        snprintf(num, sizeof(num), "%llu", (unsigned long long)s->end_ns);
        ok = ok && cJSON_AddStringToObject(span, "endTimeUnixNano", num);
        cJSON *attrs = cJSON_AddArrayToObject(span, "attributes");
        ok = ok && attrs &&
             otel_add_attr(attrs, "http.request.method", cJSON_CreateString(method), "stringValue") &&
             otel_add_attr(attrs, "url.path", cJSON_CreateString(s->path), "stringValue");
        snprintf(num, sizeof(num), "%d", s->status);
        ok = ok && otel_add_attr(attrs, "http.response.status_code", cJSON_CreateString(num), "intValue");
        if (ok && s->status >= 500) {
            cJSON *status = cJSON_AddObjectToObject(span, "status");
            ok = status && cJSON_AddNumberToObject(status, "code", 2);
        }
        if (!ok || !cJSON_AddItemToArray(out, span)) {
            cJSON_Delete(span);
            goto oom;
        }
    }
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return body;

oom:
    cJSON_Delete(root);
    return NULL;
}

static void otel_export_batch(cwist_http_client *client, const otel_span_t *spans, size_t n) {
    char *body = otel_encode_spans(spans, n);
    if (!body) return;
    cwist_http_header_node *headers = NULL;
    cwist_error_t header_err = cwist_http_header_add(&headers, "Content-Type", "application/json");
    if (!cwist_error_is_ok(&header_err)) {
        cwist_error_dispose(&header_err);
        cwist_http_header_free_all(headers);
        cJSON_free(body);
        return;
    }
    cwist_error_dispose(&header_err);
    cwist_http_response *res = NULL;
    cwist_error_t request_err = cwist_http_client_request(client, g_otel.endpoint, CWIST_HTTP_POST,
                                                          headers, body, strlen(body), &res);
    cwist_error_dispose(&request_err);
    if (res) cwist_http_response_destroy(res);
    cwist_http_header_free_all(headers);
    cJSON_free(body);
}

static void *otel_exporter_main(void *arg) {
    (void)arg;
    cwist_http_client *client = cwist_http_client_create();
    otel_span_t *batch = cwist_alloc_array(g_otel.batch, sizeof(*batch));
    if (client) cwist_http_client_set_timeout_ms(client, OTEL_EXPORT_TIMEOUT_MS);

    pthread_mutex_lock(&g_otel_lock);
    for (;;) {
        while (g_otel.count == 0 && !g_otel.exporter_stop)
            pthread_cond_wait(&g_otel_work, &g_otel_lock);
        if (g_otel.count == 0 && g_otel.exporter_stop) break;
        int batch_timeout_ms = OTEL_EXPORT_TIMEOUT_MS;
        if (g_otel.exporter_stop && g_otel.stop_deadline_ns > 0) {
            uint64_t now = otel_mono_nanos();
            if (now >= g_otel.stop_deadline_ns) {
                g_otel.count = 0;
                break;
            }
            uint64_t rem_ms = (g_otel.stop_deadline_ns - now) / 1000000ULL;
            if (rem_ms == 0) rem_ms = 1;
            if (rem_ms < (uint64_t)batch_timeout_ms) batch_timeout_ms = (int)rem_ms;
        }
        size_t n = g_otel.count < g_otel.batch ? g_otel.count : g_otel.batch;
        for (size_t i = 0; i < n; i++) {
            if (batch) batch[i] = g_otel.ring[g_otel.head];
            g_otel.head = (g_otel.head + 1) % g_otel.cap;
        }
        g_otel.count -= n;
        pthread_mutex_unlock(&g_otel_lock);
        if (client && batch) {
            cwist_http_client_set_timeout_ms(client, batch_timeout_ms);
            otel_export_batch(client, batch, n);
        }
        pthread_mutex_lock(&g_otel_lock);
    }
    pthread_mutex_unlock(&g_otel_lock);
    if (client) cwist_http_client_destroy(client);
    cwist_free(batch);
    return NULL;
}

static void otel_shutdown(void) {
    pthread_mutex_lock(&g_otel_lock);
    if (!g_otel.configured) {
        pthread_mutex_unlock(&g_otel_lock);
        return;
    }
    g_otel.exporter_stop = true;
    g_otel.stop_deadline_ns = otel_mono_nanos() + (uint64_t)OTEL_SHUTDOWN_BUDGET_MS * 1000000ULL;
    bool join = g_otel.exporter_alive;
    pthread_t exporter = g_otel.exporter;
    pthread_cond_broadcast(&g_otel_work);
    pthread_mutex_unlock(&g_otel_lock);

    if (join) pthread_join(exporter, NULL);

    pthread_mutex_lock(&g_otel_lock);
    cwist_free(g_otel.endpoint);
    cwist_free(g_otel.service_name);
    cwist_free(g_otel.ring);
    g_otel.endpoint = NULL;
    g_otel.service_name = NULL;
    g_otel.ring = NULL;
    g_otel.cap = g_otel.head = g_otel.count = 0;
    g_otel.configured = false;
    g_otel.exporter_alive = false;
    pthread_mutex_unlock(&g_otel_lock);
}

static void otel_atfork_prepare(void) {
    pthread_mutex_lock(&g_otel_lock);
}

static void otel_atfork_parent(void) {
    pthread_mutex_unlock(&g_otel_lock);
}

/* The parent exports its own queued spans; the child starts empty and spawns
 * its exporter on its first span. */
static void otel_atfork_child(void) {
    g_otel.head = g_otel.count = 0;
    g_otel.exporter_alive = false;
    g_otel.exporter_stop = false;
    g_otel.stop_deadline_ns = 0;
    pthread_cond_init(&g_otel_work, NULL);
    pthread_mutex_unlock(&g_otel_lock);
}

static void otel_enqueue(const otel_span_t *span) {
    pthread_mutex_lock(&g_otel_lock);
    if (!g_otel.configured || !g_otel.ring || g_otel.cap == 0 || g_otel.exporter_stop) {
        pthread_mutex_unlock(&g_otel_lock);
        return;
    }
    if (!g_otel.exporter_alive)
        g_otel.exporter_alive =
            pthread_create(&g_otel.exporter, NULL, otel_exporter_main, NULL) == 0;
    if (g_otel.exporter_alive) {
        if (g_otel.count == g_otel.cap) { /* full: drop the oldest */
            g_otel.head = (g_otel.head + 1) % g_otel.cap;
            g_otel.count--;
        }
        g_otel.ring[(g_otel.head + g_otel.count) % g_otel.cap] = *span;
        g_otel.count++;
        pthread_cond_signal(&g_otel_work);
    }
    pthread_mutex_unlock(&g_otel_lock);
}

static void otel_complete(cwist_async *a, void *ctx) {
    otel_span_t *span = ctx;
    cwist_http_response *res = cwist_async_final_response(a);
    span->end_ns = otel_unix_nanos();
    span->status = res ? (int)res->status_code : 0;
    otel_enqueue(span);
    cwist_free(span);
}

static void otel_middleware(cwist_http_request *req, cwist_http_response *res,
                            cwist_handler_func next) {
    otel_span_t span = {.method = req->method, .start_ns = otel_unix_nanos()};
    if (!otel_parse_traceparent(cwist_http_header_get(req->headers, "traceparent"), span.trace_id,
                                span.parent_span_id))
        otel_random_id(span.trace_id, OTEL_TRACE_ID_HEX);
    otel_random_id(span.span_id, OTEL_SPAN_ID_HEX);
    snprintf(span.path, sizeof(span.path), "%s",
             req->path && req->path->data ? req->path->data : "/");

    otel_ctx ctx = {.req = req, .trace_id = span.trace_id, .outer = t_otel_ctx};
    t_otel_ctx = &ctx;
    next(req, res);
    t_otel_ctx = ctx.outer;
    bool deferred = cwist_async_res_deferred(res);
    if (deferred) {
        otel_span_t *pending = cwist_alloc(sizeof(*pending));
        if (pending) {
            *pending = span;
            if (cwist_full_gc_enabled()) cwist_gc_scope_disown(pending);
            if (cwist_async_add_completion_hook(res->async, otel_complete, pending)) return;
            cwist_free(pending);
        }
    }

    span.end_ns = otel_unix_nanos();
    span.status = deferred ? 0 : (int)res->status_code;
    otel_enqueue(&span);
}

cwist_middleware_func cwist_mw_otel_trace(const cwist_otel_cfg_t *cfg) {
    pthread_mutex_lock(&g_otel_lock);
    if (!g_otel.configured) {
        const char *endpoint = cfg && cfg->endpoint ? cfg->endpoint : OTEL_DEFAULT_ENDPOINT;
        const char *service = cfg && cfg->service_name ? cfg->service_name : OTEL_DEFAULT_SERVICE;
        size_t cap = cfg && cfg->queue_cap ? cfg->queue_cap : OTEL_DEFAULT_QUEUE;
        size_t batch = cfg && cfg->batch_size ? cfg->batch_size : OTEL_DEFAULT_BATCH;
        g_otel.endpoint = cwist_strdup(endpoint);
        g_otel.service_name = cwist_strdup(service);
        g_otel.ring = cwist_alloc_array(cap, sizeof(*g_otel.ring));
        if (cwist_full_gc_enabled()) {
            if (g_otel.endpoint) cwist_gc_scope_disown(g_otel.endpoint);
            if (g_otel.service_name) cwist_gc_scope_disown(g_otel.service_name);
            if (g_otel.ring) cwist_gc_scope_disown(g_otel.ring);
        }
        bool atfork_ok = g_otel.atfork_registered;
        if (!atfork_ok && g_otel.endpoint && g_otel.service_name && g_otel.ring) {
            atfork_ok =
                pthread_atfork(otel_atfork_prepare, otel_atfork_parent, otel_atfork_child) == 0;
            if (atfork_ok) g_otel.atfork_registered = true;
        }
        bool atexit_ok = g_otel.atexit_registered;
        if (!atexit_ok && atfork_ok) {
            atexit_ok = atexit(otel_shutdown) == 0;
            if (atexit_ok) g_otel.atexit_registered = true;
        }
        if (g_otel.endpoint && g_otel.service_name && g_otel.ring && atfork_ok && atexit_ok) {
            g_otel.cap = cap;
            g_otel.batch = batch < cap ? batch : cap;
            g_otel.exporter_stop = false;
            g_otel.stop_deadline_ns = 0;
            g_otel.configured = true;
        } else {
            cwist_free(g_otel.endpoint);
            cwist_free(g_otel.service_name);
            cwist_free(g_otel.ring);
            g_otel.endpoint = g_otel.service_name = NULL;
            g_otel.ring = NULL;
        }
    }
    bool ok = g_otel.configured;
    pthread_mutex_unlock(&g_otel_lock);
    return ok ? otel_middleware : NULL;
}

const char *cwist_mw_otel_get_trace_id(const cwist_http_request *req) {
    if (!req) return NULL;
    for (const otel_ctx *ctx = t_otel_ctx; ctx; ctx = ctx->outer) {
        if (ctx->req == req) return ctx->trace_id;
    }
    return NULL;
}
