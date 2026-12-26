#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/middleware.h>
#include <cwist/net/http/http.h>
#include "../../net/http/http_date_internal.h"
#include <cwist/core/macros.h>
#include <cwist/core/utils/json_builder.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/siphash/siphash.h>
#include <cwist/sys/platform.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <sys/types.h>
#include <strings.h>
#include <time.h>
#include <sys/time.h>
#include <unistd.h>
#include <errno.h>
#if defined(CWIST_PLATFORM_HOSTED) && !defined(CWIST_PLATFORM_NO_PROC)
#include <sys/mman.h>
#endif
#include <pthread.h>
#include "../../net/http/async_internal.h"
#include "log_async.h"

/**
 * @file middleware.c
 * @brief Built-in middleware implementations for request IDs, logging, rate limits, CORS, and JWT
 * auth.
 */

static pthread_mutex_t rid_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint8_t rid_key[16];
static uint64_t rid_counter = 0;
static bool rid_keyed = false;
#ifndef CWIST_PLATFORM_NO_PROC
static pid_t rid_pid = 0;
#endif

/**
 * @brief Generate a short pseudo-random request identifier for logging and tracing.
 * @param id Receives 16 identifier characters and a NUL terminator.
 *
 * Writes into the caller's buffer so the middleware has no allocation that
 * can fail on a request path (#341). Each process keys SipHash from the
 * entropy source (re-keyed after fork) and hashes a per-process counter.
 * The old time(NULL) ^ pthread_self() seed was identical in forked workers
 * that took their first request in the same second, so they emitted the
 * same ID sequence.
 */
static void generate_request_id(char id[17]) {
    static const char charset[] = "abcdefghijklmnopqrstuvwxyz0123456789";

    pthread_mutex_lock(&rid_mutex);
#ifndef CWIST_PLATFORM_NO_PROC
    pid_t pid = getpid();
    if (!rid_keyed || rid_pid != pid) {
        cwist_generate_hash_seed(rid_key);
        rid_pid = pid;
        rid_keyed = true;
    }
#else
    if (!rid_keyed) {
        cwist_generate_hash_seed(rid_key);
        rid_keyed = true;
    }
#endif
    uint64_t n = rid_counter++;
    uint8_t key[16];
    memcpy(key, rid_key, sizeof(key));
    pthread_mutex_unlock(&rid_mutex);

    for (int half = 0; half < 2; half++) {
        uint64_t in = (n << 1) | (uint64_t)half;
        uint64_t v = siphash24(&in, sizeof(in), key);
        for (int i = 0; i < 8; i++) {
            id[half * 8 + i] = charset[v % (sizeof(charset) - 1)];
            v /= (sizeof(charset) - 1);
        }
    }
    id[16] = '\0';
}

static bool request_id_is_valid(const char *rid) {
    if (!rid || !*rid) return false;
    size_t len = strlen(rid);
    if (len > 128) return false;
    for (const unsigned char *p = (const unsigned char *)rid; *p; p++) {
        if (!isalnum(*p) && *p != '.' && *p != '_' && *p != '-') return false;
    }
    return true;
}

/**
 * @brief Attach an X-Request-Id header to both the request and the response.
 * @param req Incoming HTTP request.
 * @param res Outgoing HTTP response.
 * @param next Next middleware or final handler in the chain.
 */
void cwist_mw_request_id_handler(cwist_http_request *req, cwist_http_response *res,
                                 cwist_handler_func next) {
    const char *header_name = "X-Request-Id";
    const char *rid = cwist_http_header_get(req->headers, header_name);
    char generated[17];

    if (!request_id_is_valid(rid)) {
        generate_request_id(generated);
        rid = generated;
        cwist_http_header_add(&req->headers, header_name, rid);
    }

    /* header_add copies the value, so neither the request's own header nor
     * the stack buffer has to outlive this call. */
    cwist_http_header_add(&res->headers, header_name, rid);

    next(req, res);
}

/**
 * @brief Return the built-in request ID middleware.
 * @param header_name NULL or "X-Request-Id"; other names are unsupported.
 * @return Middleware function pointer, or NULL for an unsupported header name.
 */
cwist_middleware_func cwist_mw_request_id(const char *header_name) {
    if (header_name && strcasecmp(header_name, "X-Request-Id") != 0) return NULL;
    return cwist_mw_request_id_handler;
}

/* --- Access Log Middleware --- */

static pthread_mutex_t log_mutex = PTHREAD_MUTEX_INITIALIZER;

/**
 * @brief Write one access-log line to stdout.
 * The line is formatted once and queued for the async log writer when
 * cwist_log_async_start() is active; otherwise it goes to stdout under
 * log_mutex as before.
 * @param fmt printf-style format of the whole line, newline included.
 */
static void access_log_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void access_log_printf(const char *fmt, ...) {
    char stack_buf[1024];
    char *line = stack_buf;
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(stack_buf, sizeof(stack_buf), fmt, args);
    va_end(args);
    if (n < 0) return;
    if ((size_t)n >= sizeof(stack_buf)) {
        line = cwist_alloc((size_t)n + 1);
        if (!line) return;
        va_start(args, fmt);
        vsnprintf(line, (size_t)n + 1, fmt, args);
        va_end(args);
    }
    if (!cwist_log_async_submit(STDOUT_FILENO, line, (size_t)n)) {
        pthread_mutex_lock(&log_mutex);
        fwrite(line, 1, (size_t)n, stdout);
        pthread_mutex_unlock(&log_mutex);
    }
    if (line != stack_buf) cwist_free(line);
}

static char *access_log_escape(const char *input, bool json) {
    if (!input) return cwist_strdup("-");
    size_t len = strlen(input);
    if (len > (SIZE_MAX - 1) / 6) return NULL;
    char *escaped = cwist_alloc(len * 6 + 1);
    if (!escaped) return NULL;
    size_t out = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)input[i];
        if (c == '"' || c == '\\') {
            escaped[out++] = '\\';
            escaped[out++] = (char)c;
        } else if (c < 0x20 || c == 0x7f) {
            if (json) {
                out += (size_t)snprintf(escaped + out, 7, "\\u%04x", c);
            } else {
                out += (size_t)snprintf(escaped + out, 5, "\\x%02x", c);
            }
        } else {
            escaped[out++] = (char)c;
        }
    }
    escaped[out] = '\0';
    return escaped;
}

/**
 * @brief Format a timestamp in Common Log Format: dd/Mon/yyyy:HH:MM:SS +zzzz
 *        in local time.
 * @param buf Output buffer.
 * @param len Size of @p buf in bytes.
 * @param tv Timestamp to format.
 */
static void format_clf_time(char *buf, size_t len, const struct timeval *tv) {
    struct tm tm;
    localtime_r(&tv->tv_sec, &tm);
    char tzbuf[8];
    strftime(tzbuf, sizeof(tzbuf), "%z", &tm);
    int mon = tm.tm_mon >= 0 && tm.tm_mon < 12 ? tm.tm_mon : 0;
    snprintf(buf, len, "%02d/%s/%04d:%02d:%02d:%02d %s", tm.tm_mday, cwist_http_month_names[mon],
             tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec, tzbuf);
}

/**
 * @brief Format a timestamp in UTC ISO 8601 with millisecond precision:
 *        yyyy-MM-ddTHH:MM:SS.mmmZ.
 * @param buf Output buffer.
 * @param len Size of @p buf in bytes.
 * @param tv Timestamp to format.
 */
static void format_iso8601_time(char *buf, size_t len, const struct timeval *tv) {
    struct tm tm;
    gmtime_r(&tv->tv_sec, &tm);
    strftime(buf, len, "%Y-%m-%dT%H:%M:%S", &tm);
    size_t pos = strlen(buf);
    snprintf(buf + pos, len - pos, ".%03ldZ", tv->tv_usec / 1000);
}

/**
 * @brief Resolve the request ID to log, preferring the response headers.
 *
 * After next() a deferred response belongs to its cwist_async completion,
 * which may be writing it on another thread right now (cwist_async_respond(),
 * the timeout job). The access logs then do not read it: status and size are
 * logged as unknown and the request id comes from the request,
 * where cwist_mw_request_id() also puts it.
 *
 * @param req Incoming HTTP request.
 * @param res Outgoing HTTP response.
 * @return Header value of X-Request-Id, or NULL if absent.
 */
static const char *access_log_request_id(cwist_http_request *req, cwist_http_response *res) {
    cwist_http_header_node *headers = cwist_async_res_deferred(res) ? req->headers : res->headers;
    const char *rid = cwist_http_header_get(headers, "X-Request-Id");
    if (!rid && headers != req->headers) rid = cwist_http_header_get(req->headers, "X-Request-Id");
    return rid;
}

/**
 * @brief Render response status code and body size as strings for access logs.
 *
 * The size is that of the body the server sends: none for HEAD and for a
 * status that forbids content, otherwise the file stream, pointer body or
 * string body, in the order the serializers check them (#1978).
 * @param req Request being answered.
 * @param res Outgoing HTTP response.
 * @param unknown Placeholder written to both outputs when @p res is deferred
 *        and its status/size cannot be read safely.
 * @param status Output buffer for the status code.
 * @param status_len Size of @p status in bytes.
 * @param bytes Output buffer for the response body size.
 * @param bytes_len Size of @p bytes in bytes.
 */
static void access_log_status_bytes(const cwist_http_request *req, const cwist_http_response *res,
                                    const char *unknown, char *status, size_t status_len,
                                    char *bytes, size_t bytes_len) {
    if (cwist_async_res_deferred(res)) {
        snprintf(status, status_len, "%s", unknown);
        snprintf(bytes, bytes_len, "%s", unknown);
        return;
    }
    snprintf(status, status_len, "%d", (int)res->status_code);
    size_t size = 0;
    if (req->method != CWIST_HTTP_HEAD && !CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code)) {
        if (res->use_file_stream)
            size = res->file_stream_len;
        else if (res->is_ptr_body)
            size = res->ptr_body_len;
        else if (res->body)
            size = res->body->size;
    }
    snprintf(bytes, bytes_len, "%zu", size);
}

/**
 * @brief Common Log Format access-log middleware; prints one line per request
 *        to stdout after the handler completes.
 * @param req Incoming HTTP request.
 * @param res Outgoing HTTP response.
 * @param next Next middleware or final handler in the chain.
 */
static void cwist_mw_access_log_common_handler(cwist_http_request *req, cwist_http_response *res,
                                               cwist_handler_func next) {
    struct timeval start, end;
    gettimeofday(&start, NULL);
    next(req, res);
    gettimeofday(&end, NULL);

    const char *rid = access_log_request_id(req, res);
    cwist_sstring *ip = cwist_http_request_client_ip(req);
    const char *ip_str = ip ? ip->data : "-";

    char time_buf[64];
    format_clf_time(time_buf, sizeof(time_buf), &end);

    char status[16], res_bytes[32];
    access_log_status_bytes(req, res, "-", status, sizeof(status), res_bytes, sizeof(res_bytes));

    char *rid_text = access_log_escape(rid, false);
    char *path = access_log_escape(req->path ? req->path->data : "-", false);
    char *query = access_log_escape(req->query ? req->query->data : "", false);
    if (rid_text && path && query) {
        access_log_printf("%s - %s [%s] \"%s %s%s%s %s\" %s %s\n", ip_str, rid_text, time_buf,
                          cwist_http_method_to_string(req->method), path, query[0] ? "?" : "",
                          query, req->version ? req->version->data : "HTTP/1.1", status, res_bytes);
    }
    cwist_free(rid_text);
    cwist_free(path);
    cwist_free(query);

    if (ip) cwist_sstring_destroy(ip);
}

/**
 * @brief Combined Log Format access-log middleware; like the common format but
 *        also logs Referer and User-Agent, one line per request to stdout.
 * @param req Incoming HTTP request.
 * @param res Outgoing HTTP response.
 * @param next Next middleware or final handler in the chain.
 */
static void cwist_mw_access_log_combined_handler(cwist_http_request *req, cwist_http_response *res,
                                                 cwist_handler_func next) {
    struct timeval start, end;
    gettimeofday(&start, NULL);
    next(req, res);
    gettimeofday(&end, NULL);

    const char *rid = access_log_request_id(req, res);
    cwist_sstring *ip = cwist_http_request_client_ip(req);
    const char *ip_str = ip ? ip->data : "-";

    char time_buf[64];
    format_clf_time(time_buf, sizeof(time_buf), &end);

    const char *referer = cwist_http_header_get(req->headers, "Referer");
    const char *user_agent = cwist_http_header_get(req->headers, "User-Agent");
    char status[16], res_bytes[32];
    access_log_status_bytes(req, res, "-", status, sizeof(status), res_bytes, sizeof(res_bytes));

    char *rid_text = access_log_escape(rid, false);
    char *path = access_log_escape(req->path ? req->path->data : "-", false);
    char *query = access_log_escape(req->query ? req->query->data : "", false);
    char *referer_text = access_log_escape(referer, false);
    char *agent_text = access_log_escape(user_agent, false);
    if (rid_text && path && query && referer_text && agent_text) {
        access_log_printf("%s - %s [%s] \"%s %s%s%s %s\" %s %s \"%s\" \"%s\"\n", ip_str, rid_text,
                          time_buf, cwist_http_method_to_string(req->method), path,
                          query[0] ? "?" : "", query,
                          req->version ? req->version->data : "HTTP/1.1", status, res_bytes,
                          referer_text, agent_text);
    }
    cwist_free(rid_text);
    cwist_free(path);
    cwist_free(query);
    cwist_free(referer_text);
    cwist_free(agent_text);

    if (ip) cwist_sstring_destroy(ip);
}

/**
 * @brief JSON access-log middleware; prints one JSON object per request to
 *        stdout, including status, duration, and request/response byte counts.
 * @param req Incoming HTTP request.
 * @param res Outgoing HTTP response.
 * @param next Next middleware or final handler in the chain.
 */
static void cwist_mw_access_log_json_handler(cwist_http_request *req, cwist_http_response *res,
                                             cwist_handler_func next) {
    struct timespec mono_start, mono_end;
    clock_gettime(CLOCK_MONOTONIC, &mono_start);
    next(req, res);
    clock_gettime(CLOCK_MONOTONIC, &mono_end);
    struct timeval end;
    gettimeofday(&end, NULL);
    long msec = (long)((mono_end.tv_sec - mono_start.tv_sec) * 1000 +
                       (mono_end.tv_nsec - mono_start.tv_nsec) / 1000000);
    if (msec < 0) msec = 0;

    const char *rid = access_log_request_id(req, res);
    cwist_sstring *ip = cwist_http_request_client_ip(req);
    const char *ip_str = ip ? ip->data : "-";

    char time_buf[64];
    format_iso8601_time(time_buf, sizeof(time_buf), &end);

    size_t req_bytes = req->body ? req->body->size : 0;
    char status[16], res_bytes[32];
    access_log_status_bytes(req, res, "null", status, sizeof(status), res_bytes,
                            sizeof(res_bytes));

    char *rid_text = access_log_escape(rid, true);
    char *path = access_log_escape(req->path ? req->path->data : "-", true);
    char *query = access_log_escape(req->query ? req->query->data : "", true);
    char *version = access_log_escape(req->version ? req->version->data : "HTTP/1.1", true);
    if (rid_text && path && query && version) {
        access_log_printf(
            "{\"time\":\"%s\",\"client\":\"%s\",\"rid\":\"%s\",\"method\":\"%s\",\"path\":\"%s%s%s\",\"protocol\":\"%s\",\"status\":%s,\"duration_ms\":%ld,\"req_bytes\":%zu,\"res_bytes\":%s}\n",
            time_buf, ip_str, rid_text, cwist_http_method_to_string(req->method), path,
            query[0] ? "?" : "", query, version, status, msec, req_bytes, res_bytes);
    }
    cwist_free(rid_text);
    cwist_free(path);
    cwist_free(query);
    cwist_free(version);

    if (ip) cwist_sstring_destroy(ip);
}

/**
 * @brief Return the built-in access-log middleware.
 * @param format Log format selector (COMMON, COMBINED, JSON).
 * @return Middleware function pointer for access logging.
 */
cwist_middleware_func cwist_mw_access_log(cwist_log_format_t format) {
    switch (format) {
        case CWIST_LOG_COMMON: return cwist_mw_access_log_common_handler;
        case CWIST_LOG_COMBINED: return cwist_mw_access_log_combined_handler;
        case CWIST_LOG_JSON: return cwist_mw_access_log_json_handler;
        default: return cwist_mw_access_log_common_handler;
    }
}

/* --- Metrics Middleware --- */

#include <cwist/sys/metrics/metrics.h>

/**
 * @brief Increment request counter and observe duration for Prometheus metrics.
 * @param req Incoming HTTP request.
 * @param res Outgoing HTTP response.
 * @param next Next middleware or final handler in the chain.
 */
void cwist_mw_metrics_handler(cwist_http_request *req, cwist_http_response *res,
                              cwist_handler_func next) {
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    next(req, res);
    clock_gettime(CLOCK_MONOTONIC, &end);
    long duration_ns = (end.tv_sec - start.tv_sec) * 1000000000L + (end.tv_nsec - start.tv_nsec);
    cwist_metrics_registry_t *reg = cwist_metrics_registry();
    if (reg) {
        cwist_metric_inc(reg, CWIST_METRIC_REQUESTS_TOTAL);
        cwist_metric_add(reg, CWIST_METRIC_REQUEST_DURATION_NS, (uintmax_t)duration_ns);
    }
}

/**
 * @brief Return the built-in metrics collection middleware.
 * @return Middleware function pointer for request metrics.
 */
cwist_middleware_func cwist_mw_metrics(void) {
    return cwist_mw_metrics_handler;
}

/* --- Rate Limiter Middleware --- */

#include <ttak/limit/limit.h>
#include <ttak/timing/timing.h>
#ifndef CWIST_PLATFORM_NO_SOCKETS
#include <arpa/inet.h>
#endif

#define IP_BUCKET_IDLE_MS 600000

typedef struct {
    char ip[46];
    int slot;
    uint64_t last_used_ms;
    ttak_token_bucket_t bucket;
    bool active;
} ip_bucket_t;

#define MAX_IP_BUCKETS 1024
#define CWIST_RATE_LIMIT_MAX_CFGS 8

/* #1671: the buckets live in a shared anonymous mapping made when the
 * library loads, so the limit holds across forked workers (CWIST_WORKERS)
 * instead of once per worker. The mutex is process-shared and, where the
 * platform has it, robust: a worker that dies holding it does not stop the
 * others. Without the mapping (WASM, or mmap failure) the table is per
 * process, as before.
 *
 * #1707: each limiter slot owns its own bucket array and an overflow bucket
 * so rotating IPs on one route cannot evict or reset active buckets on the
 * same route or another slot. */
typedef struct {
    int count;
    ip_bucket_t overflow;
    ip_bucket_t buckets[MAX_IP_BUCKETS];
} ip_slot_table_t;

typedef struct {
    pthread_mutex_t lock;
    ip_slot_table_t slots[CWIST_RATE_LIMIT_MAX_CFGS];
} ip_bucket_table_t;

static ip_bucket_table_t ip_table_local = {.lock = PTHREAD_MUTEX_INITIALIZER};
static ip_bucket_table_t *ip_table = &ip_table_local;

static void rate_table_clear_locked(void) {
    for (int s = 0; s < CWIST_RATE_LIMIT_MAX_CFGS; s++) {
        ip_table->slots[s].count = 0;
        ip_table->slots[s].overflow.active = false;
    }
}

#if defined(CWIST_PLATFORM_HOSTED) && !defined(CWIST_PLATFORM_NO_PROC)
__attribute__((constructor)) static void rate_limit_table_share(void) {
    ip_bucket_table_t *shared =
        mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) return;
    pthread_mutexattr_t attr;
    bool ok = pthread_mutexattr_init(&attr) == 0;
    ok = ok && pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED) == 0;
#if defined(__linux__) || defined(__FreeBSD__)
    ok = ok && pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST) == 0;
#endif
    ok = ok && pthread_mutex_init(&shared->lock, &attr) == 0;
    pthread_mutexattr_destroy(&attr);
    if (!ok) {
        munmap(shared, sizeof(*shared));
        return;
    }
    ip_table = shared;
}
#endif

static void rate_lock(void) {
    int rc = pthread_mutex_lock(&ip_table->lock);
#if defined(__linux__) || defined(__FreeBSD__)
    if (rc == EOWNERDEAD) {
        /* The owner died mid-update: start the table over. */
        rate_table_clear_locked();
        pthread_mutex_consistent(&ip_table->lock);
    }
#else
    (void)rc;
#endif
}

static void rate_unlock(void) {
    pthread_mutex_unlock(&ip_table->lock);
}

static void rate_limit_ip_key(const char *input, char output[46]) {
#ifndef CWIST_PLATFORM_NO_SOCKETS
    struct in6_addr addr;
    if (input && inet_pton(AF_INET6, input, &addr) == 1) {
        memset(addr.s6_addr + 8, 0, 8);
        if (inet_ntop(AF_INET6, &addr, output, 46)) return;
    }
#endif
    snprintf(output, 46, "%s", input ? input : "");
}

/**
 * @brief Per-IP token-bucket rate-limit handler; rejects with 429 when the
 *        client exceeds the allowed requests per minute.
 *
 * The rate is passed in, not through req->private_data: inside the app's
 * middleware chain that field holds the chain's own state, which next()
 * reads.
 *
 * @param req Incoming HTTP request.
 * @param res Outgoing HTTP response.
 * @param next Next middleware or final handler in the chain.
 * @param slot Limiter configuration instance.
 * @param rpm Allowed requests per minute (token bucket refill rate).
 */
static void cwist_mw_rate_limit_ip_handler(cwist_http_request *req, cwist_http_response *res,
                                           cwist_handler_func next, int slot, int rpm) {
    if (slot < 0 || slot >= CWIST_RATE_LIMIT_MAX_CFGS) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    if (rpm <= 0) rpm = 60;

    cwist_sstring *ip = cwist_http_request_client_ip(req);
    char key[46];
    if (ip && ip->data && ip->data[0]) {
        rate_limit_ip_key(ip->data, key);
    } else {
        snprintf(key, sizeof(key), "%s", "unknown");
    }
    if (ip) cwist_sstring_destroy(ip);

    rate_lock();
    uint64_t now = ttak_get_tick_count();
    ip_slot_table_t *st = &ip_table->slots[slot];
    ip_bucket_t *found = NULL, *free_slot = NULL;
    for (int i = 0; i < st->count; i++) {
        ip_bucket_t *entry = &st->buckets[i];
        if (!entry->active) {
            if (!free_slot) free_slot = entry;
            continue;
        }
        if (now >= entry->last_used_ms && now - entry->last_used_ms > IP_BUCKET_IDLE_MS) {
            entry->active = false;
            if (!free_slot) free_slot = entry;
            continue;
        }
        if (strcmp(entry->ip, key) == 0) {
            found = entry;
            break;
        }
    }

    if (!found) {
        if (free_slot) {
            found = free_slot;
        } else if (st->count < MAX_IP_BUCKETS) {
            found = &st->buckets[st->count++];
        }
        if (found) {
            snprintf(found->ip, sizeof(found->ip), "%s", key);
            found->slot = slot;
            found->active = true;
            double rate = rpm / 60.0;
            ttak_token_bucket_init(&found->bucket, rate, (double)rpm);
        } else {
            /* Table is full of active (non-idle) entries: route unseen IPs to
             * this slot's shared overflow bucket instead of evicting or
             * resetting an active bucket. */
            found = &st->overflow;
            if (!found->active ||
                (now >= found->last_used_ms && now - found->last_used_ms > IP_BUCKET_IDLE_MS)) {
                snprintf(found->ip, sizeof(found->ip), "%s", "overflow");
                found->slot = slot;
                found->active = true;
                double rate = rpm / 60.0;
                ttak_token_bucket_init(&found->bucket, rate, (double)rpm);
            }
        }
    }
    found->last_used_ms = now;

    bool allowed = ttak_token_bucket_consume(&found->bucket, 1.0);
    double tokens_left = found->bucket.tokens;
    double refill_rate = found->bucket.refill_rate;
    /* Seconds until one token is back, from the bucket's own state and
     * rounded up: "60 / rpm" rounded down, so clients retried early (#989). */
    long retry_after = 1;
    if (!allowed && refill_rate > 0.0) {
        double missing = 1.0 - tokens_left;
        if (missing < 0.0) missing = 0.0;
        double secs = missing / refill_rate;
        if (secs > 86400.0) secs = 86400.0;
        retry_after = (long)secs;
        if ((double)retry_after < secs) retry_after++;
        if (retry_after < 1) retry_after = 1;
    }
    long remaining = allowed ? (tokens_left > 0.0 ? (long)tokens_left : 0) : 0;
    if (remaining > rpm) remaining = rpm;
    if (remaining < 0) remaining = 0;
    long reset_delta = 0;
    if (refill_rate > 0.0) {
        double deficit = (double)rpm - tokens_left;
        if (deficit > 0.0) {
            double secs = deficit / refill_rate;
            if (secs > 86400.0) secs = 86400.0;
            reset_delta = (long)secs;
            if ((double)reset_delta < secs) reset_delta++;
        }
    }
    if (!allowed && reset_delta < retry_after) reset_delta = retry_after;
    rate_unlock();

    time_t now_epoch = time(NULL);
    long long reset_epoch = (now_epoch > 0 ? (long long)now_epoch : 0) + reset_delta;
    char limit_buf[24], rem_buf[24], reset_buf[32];
    snprintf(limit_buf, sizeof(limit_buf), "%d", rpm);
    snprintf(rem_buf, sizeof(rem_buf), "%ld", remaining);
    snprintf(reset_buf, sizeof(reset_buf), "%lld", reset_epoch);
    {
        cwist_error_t err = cwist_http_header_add(&res->headers, "X-RateLimit-Limit", limit_buf);
        cwist_error_dispose(&err);
        err = cwist_http_header_add(&res->headers, "X-RateLimit-Remaining", rem_buf);
        cwist_error_dispose(&err);
        err = cwist_http_header_add(&res->headers, "X-RateLimit-Reset", reset_buf);
        cwist_error_dispose(&err);
    }

    if (!allowed) {
        res->status_code = 429;
        cwist_sstring_assign(res->body, "Too Many Requests");
        char retry_buf[24];
        snprintf(retry_buf, sizeof(retry_buf), "%ld", retry_after);
        cwist_error_t err = cwist_http_header_add(&res->headers, "Retry-After", retry_buf);
        cwist_error_dispose(&err);
        return;
    }

    next(req, res);
}

typedef struct {
    int rpm;
} rate_limit_cfg_t;

static rate_limit_cfg_t s_rate_cfgs[CWIST_RATE_LIMIT_MAX_CFGS];
static int s_rate_cfg_count = 0;
static pthread_mutex_t s_rate_cfg_mutex = PTHREAD_MUTEX_INITIALIZER;

#define CWIST_RATE_LIMIT_DEFINE_WRAPPER(N)                                                      \
    static void cwist_mw_rate_limit_wrap_##N(cwist_http_request *req, cwist_http_response *res, \
                                             cwist_handler_func next) {                         \
        cwist_mw_rate_limit_ip_handler(req, res, next, N, s_rate_cfgs[N].rpm);                  \
    }

CWIST_RATE_LIMIT_DEFINE_WRAPPER(0)
CWIST_RATE_LIMIT_DEFINE_WRAPPER(1)
CWIST_RATE_LIMIT_DEFINE_WRAPPER(2)
CWIST_RATE_LIMIT_DEFINE_WRAPPER(3)
CWIST_RATE_LIMIT_DEFINE_WRAPPER(4)
CWIST_RATE_LIMIT_DEFINE_WRAPPER(5)
CWIST_RATE_LIMIT_DEFINE_WRAPPER(6)
CWIST_RATE_LIMIT_DEFINE_WRAPPER(7)

static cwist_middleware_func s_rate_wrappers[CWIST_RATE_LIMIT_MAX_CFGS] = {
    cwist_mw_rate_limit_wrap_0, cwist_mw_rate_limit_wrap_1, cwist_mw_rate_limit_wrap_2,
    cwist_mw_rate_limit_wrap_3, cwist_mw_rate_limit_wrap_4, cwist_mw_rate_limit_wrap_5,
    cwist_mw_rate_limit_wrap_6, cwist_mw_rate_limit_wrap_7,
};

/**
 * @brief Reset all per-IP rate-limiter buckets, clearing tracked clients.
 */
void cwist_mw_rate_limit_reset(void) {
    rate_lock();
    rate_table_clear_locked();
    rate_unlock();
}

/**
 * @brief Return an independent per-IP rate-limiter middleware instance.
 *
 * Every call allocates a distinct limiter configuration, including repeated
 * calls with the same rate. Returns NULL when all configuration slots are used.
 *
 * @param requests_per_minute Allowed requests per minute (token bucket rate);
 *        values <= 0 fall back to 60.
 * @return Middleware function pointer for per-IP rate limiting, or NULL.
 */
cwist_middleware_func cwist_mw_rate_limit_ip(int requests_per_minute) {
    if (requests_per_minute <= 0) requests_per_minute = 60;

    pthread_mutex_lock(&s_rate_cfg_mutex);
    if (s_rate_cfg_count >= CWIST_RATE_LIMIT_MAX_CFGS) {
        pthread_mutex_unlock(&s_rate_cfg_mutex);
        fprintf(stderr, "[CWIST] cwist_mw_rate_limit_ip: maximum config slots exceeded\n");
        return NULL;
    }

    int slot = s_rate_cfg_count++;
    s_rate_cfgs[slot].rpm = requests_per_minute;

    pthread_mutex_unlock(&s_rate_cfg_mutex);
    return s_rate_wrappers[slot];
}

/* --- CORS Middleware --- */

#define CWIST_CORS_DEFAULT_METHODS "GET, POST, PUT, DELETE, PATCH, OPTIONS, HEAD"
#define CWIST_CORS_DEFAULT_HEADERS "Content-Type, Authorization, X-Request-Id, X-CSRF-Token"
#define CWIST_CORS_DEFAULT_MAX_AGE 86400

typedef struct {
    char **origins;
    size_t origin_count;
    bool allow_credentials;
    char *allowed_methods;
    char *allowed_headers;
    int max_age_seconds;
} cors_cfg_t;

static bool cors_str_safe(const char *s) {
    return s && *s && !strchr(s, '\r') && !strchr(s, '\n');
}

static bool cors_add_header(cwist_http_response *res, const char *key, const char *value) {
    cwist_error_t err = cwist_http_header_add(&res->headers, key, value);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    if (!ok) res->status_code = CWIST_HTTP_INTERNAL_ERROR;
    return ok;
}

static void cors_handler_with_cfg(cwist_http_request *req, cwist_http_response *res,
                                  cwist_handler_func next, const cors_cfg_t *cfg) {
    if (!req || !res) return;
    const char *origin = cwist_http_header_get(req->headers, "Origin");
    const char *matched_acao = NULL;
    bool has_wildcard = false;
    if (cfg && cfg->origins && cfg->origin_count > 0) {
        for (size_t i = 0; i < cfg->origin_count; i++) {
            const char *allowed = cfg->origins[i];
            if (!allowed) continue;
            if (strcmp(allowed, "*") == 0 && !cfg->allow_credentials) {
                has_wildcard = true;
                if (origin && !matched_acao) matched_acao = "*";
                break;
            }
            if (origin && !matched_acao && strcmp(origin, allowed) == 0) {
                matched_acao = allowed;
            }
        }
    }

    if (!matched_acao) {
        if (cfg && cfg->origins && cfg->origin_count > 0 && !has_wildcard) {
            if (!cors_add_header(res, "Vary", "Origin")) return;
        }
        if (next) next(req, res);
        return;
    }

    if (!cors_add_header(res, "Access-Control-Allow-Origin", matched_acao)) return;
    if (strcmp(matched_acao, "*") != 0 && !cors_add_header(res, "Vary", "Origin")) return;
    if (cfg->allow_credentials && !cors_add_header(res, "Access-Control-Allow-Credentials", "true"))
        return;

    if (req->method == CWIST_HTTP_OPTIONS &&
        cwist_http_header_get(req->headers, "Access-Control-Request-Method")) {
        char max_age_buf[24];
        snprintf(max_age_buf, sizeof(max_age_buf), "%d", cfg->max_age_seconds);
        const char *methods =
            cfg->allowed_methods ? cfg->allowed_methods : CWIST_CORS_DEFAULT_METHODS;
        const char *headers =
            cfg->allowed_headers ? cfg->allowed_headers : CWIST_CORS_DEFAULT_HEADERS;
        if (!cors_add_header(res, "Access-Control-Allow-Methods", methods) ||
            !cors_add_header(res, "Access-Control-Allow-Headers", headers) ||
            !cors_add_header(res, "Access-Control-Max-Age", max_age_buf))
            return;
        res->status_code = CWIST_HTTP_NO_CONTENT;
        return;
    }

    if (next) next(req, res);
}

void cwist_mw_cors_handler(cwist_http_request *req, cwist_http_response *res,
                           cwist_handler_func next) {
    cors_handler_with_cfg(req, res, next, NULL);
}

#define CWIST_CORS_MAX_CFGS 16
static cors_cfg_t s_cors_cfgs[CWIST_CORS_MAX_CFGS];
static int s_cors_cfg_count;
static pthread_mutex_t s_cors_cfg_mutex = PTHREAD_MUTEX_INITIALIZER;

#define CWIST_CORS_DEFINE_WRAPPER(N)                                                      \
    static void cwist_mw_cors_wrap_##N(cwist_http_request *req, cwist_http_response *res, \
                                       cwist_handler_func next) {                         \
        cors_handler_with_cfg(req, res, next, &s_cors_cfgs[N]);                           \
    }
CWIST_CORS_DEFINE_WRAPPER(0)
CWIST_CORS_DEFINE_WRAPPER(1)
CWIST_CORS_DEFINE_WRAPPER(2)
CWIST_CORS_DEFINE_WRAPPER(3)
CWIST_CORS_DEFINE_WRAPPER(4)
CWIST_CORS_DEFINE_WRAPPER(5)
CWIST_CORS_DEFINE_WRAPPER(6)
CWIST_CORS_DEFINE_WRAPPER(7)
CWIST_CORS_DEFINE_WRAPPER(8)
CWIST_CORS_DEFINE_WRAPPER(9)
CWIST_CORS_DEFINE_WRAPPER(10)
CWIST_CORS_DEFINE_WRAPPER(11)
CWIST_CORS_DEFINE_WRAPPER(12)
CWIST_CORS_DEFINE_WRAPPER(13)
CWIST_CORS_DEFINE_WRAPPER(14)
CWIST_CORS_DEFINE_WRAPPER(15)

static cwist_middleware_func s_cors_wrappers[CWIST_CORS_MAX_CFGS] = {
    cwist_mw_cors_wrap_0,  cwist_mw_cors_wrap_1,  cwist_mw_cors_wrap_2,  cwist_mw_cors_wrap_3,
    cwist_mw_cors_wrap_4,  cwist_mw_cors_wrap_5,  cwist_mw_cors_wrap_6,  cwist_mw_cors_wrap_7,
    cwist_mw_cors_wrap_8,  cwist_mw_cors_wrap_9,  cwist_mw_cors_wrap_10, cwist_mw_cors_wrap_11,
    cwist_mw_cors_wrap_12, cwist_mw_cors_wrap_13, cwist_mw_cors_wrap_14, cwist_mw_cors_wrap_15,
};

static bool cors_cfg_equals(const cors_cfg_t *cfg, const char *const *origins, size_t origin_count,
                            bool allow_credentials, const char *methods, const char *headers,
                            int max_age_seconds) {
    if (cfg->origin_count != origin_count || cfg->allow_credentials != allow_credentials ||
        cfg->max_age_seconds != max_age_seconds)
        return false;
    if (strcmp(cfg->allowed_methods, methods) != 0 || strcmp(cfg->allowed_headers, headers) != 0)
        return false;
    for (size_t i = 0; i < origin_count; i++) {
        if (strcmp(cfg->origins[i], origins[i]) != 0) return false;
    }
    return true;
}

cwist_middleware_func cwist_mw_cors_config(const char *const *allowed_origins, size_t origin_count,
                                           bool allow_credentials, const char *allowed_methods,
                                           const char *allowed_headers, int max_age_seconds) {
    if (!allowed_origins || origin_count == 0 || origin_count > SIZE_MAX / sizeof(char *))
        return NULL;
    for (size_t i = 0; i < origin_count; i++) {
        if (!cors_str_safe(allowed_origins[i])) return NULL;
        if (allow_credentials && strcmp(allowed_origins[i], "*") == 0) return NULL;
    }

    const char *methods = allowed_methods ? allowed_methods : CWIST_CORS_DEFAULT_METHODS;
    const char *headers = allowed_headers ? allowed_headers : CWIST_CORS_DEFAULT_HEADERS;
    if (!cors_str_safe(methods) || !cors_str_safe(headers)) return NULL;
    int max_age = max_age_seconds < 0 ? CWIST_CORS_DEFAULT_MAX_AGE : max_age_seconds;

    pthread_mutex_lock(&s_cors_cfg_mutex);
    for (int i = 0; i < s_cors_cfg_count; i++) {
        if (cors_cfg_equals(&s_cors_cfgs[i], allowed_origins, origin_count, allow_credentials,
                            methods, headers, max_age)) {
            cwist_middleware_func existing = s_cors_wrappers[i];
            pthread_mutex_unlock(&s_cors_cfg_mutex);
            return existing;
        }
    }
    if (s_cors_cfg_count >= CWIST_CORS_MAX_CFGS) {
        pthread_mutex_unlock(&s_cors_cfg_mutex);
        return NULL;
    }

    char **origins_copy = (char **)cwist_alloc(origin_count * sizeof(char *));
    char *methods_copy = cwist_strdup(methods);
    char *headers_copy = cwist_strdup(headers);
    if (!origins_copy || !methods_copy || !headers_copy) {
        cwist_free(origins_copy);
        cwist_free(methods_copy);
        cwist_free(headers_copy);
        pthread_mutex_unlock(&s_cors_cfg_mutex);
        return NULL;
    }
    memset(origins_copy, 0, origin_count * sizeof(char *));
    for (size_t i = 0; i < origin_count; i++) {
        origins_copy[i] = cwist_strdup(allowed_origins[i]);
        if (!origins_copy[i]) {
            for (size_t j = 0; j < i; j++) cwist_free(origins_copy[j]);
            cwist_free(origins_copy);
            cwist_free(methods_copy);
            cwist_free(headers_copy);
            pthread_mutex_unlock(&s_cors_cfg_mutex);
            return NULL;
        }
    }

    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(origins_copy);
        for (size_t i = 0; i < origin_count; i++) cwist_gc_scope_disown(origins_copy[i]);
        cwist_gc_scope_disown(methods_copy);
        cwist_gc_scope_disown(headers_copy);
    }

    int slot = s_cors_cfg_count++;
    s_cors_cfgs[slot] = (cors_cfg_t){
        .origins = origins_copy,
        .origin_count = origin_count,
        .allow_credentials = allow_credentials,
        .allowed_methods = methods_copy,
        .allowed_headers = headers_copy,
        .max_age_seconds = max_age,
    };
    cwist_middleware_func middleware = s_cors_wrappers[slot];
    pthread_mutex_unlock(&s_cors_cfg_mutex);
    return middleware;
}

cwist_middleware_func cwist_mw_cors_allow_origin(const char *allowed_origin) {
    if (!allowed_origin) return NULL;
    return cwist_mw_cors_config(&allowed_origin, 1, false, NULL, NULL, CWIST_CORS_DEFAULT_MAX_AGE);
}

cwist_middleware_func cwist_mw_cors(void) {
    return cwist_mw_cors_handler;
}

/* --- JWT Authentication Middleware --- */

/*
 * The decoded claims of a request reach downstream handlers through a
 * per-thread stack of contexts, one per JWT middleware currently running,
 * each tagged with its request.  req->private_data is not used: inside the
 * app's middleware chain it holds the chain's own state, which next() and
 * the final route handler read.
 *
 * Each context is stack-allocated in the middleware frame and is only valid
 * while the rest of the chain runs synchronously inside next(); claims are
 * destroyed when next() returns, so no pointer to them escapes to
 * asynchronous code.
 */

typedef struct cwist_jwt_ctx {
    const cwist_http_request *req; ///< Request these claims belong to.
    cwist_jwt_claims *claims;      ///< Decoded claims; owned by the middleware frame.
    struct cwist_jwt_ctx *outer;   ///< Enclosing JWT context on this thread.
} cwist_jwt_ctx_t;

#if (defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L)
static _Thread_local cwist_jwt_ctx_t *t_jwt_ctx = NULL;
#elif defined(__GNUC__) || defined(__clang__)
static __thread cwist_jwt_ctx_t *t_jwt_ctx = NULL;
#endif

#ifdef CWIST_JWT
/**
 * @brief Validate a bearer token and expose its decoded claims to downstream handlers.
 * @param req Incoming HTTP request.
 * @param res Outgoing HTTP response.
 * @param next Next middleware or final handler in the chain.
 * @param secret Signing secret of the slot this middleware was created for.
 */
static void cwist_mw_jwt_auth_handler(cwist_http_request *req, cwist_http_response *res,
                                      cwist_handler_func next, const char *secret) {
    if (!req || !res) return;
    /* Extract Bearer token from Authorization header */
    char *auth_header = cwist_http_header_get(req->headers, "Authorization");
    if (!auth_header) {
        res->status_code = CWIST_HTTP_UNAUTHORIZED;
        cwist_sstring_assign(res->body, "{\"error\":\"Missing Authorization header\"}");
        cwist_http_header_add(&res->headers, "Content-Type", "application/json");
        cwist_http_header_add(&res->headers, "WWW-Authenticate", "Bearer realm=\"api\"");
        return;
    }

    /* Expect "Bearer <token>" (scheme is case-insensitive per RFC 6750) */
    if (strncasecmp(auth_header, "Bearer ", 7) != 0) {
        res->status_code = CWIST_HTTP_UNAUTHORIZED;
        cwist_sstring_assign(res->body, "{\"error\":\"Invalid Authorization scheme\"}");
        cwist_http_header_add(&res->headers, "Content-Type", "application/json");
        cwist_http_header_add(&res->headers, "WWW-Authenticate",
                              "Bearer realm=\"api\", error=\"invalid_request\"");
        return;
    }

    const char *token = auth_header + 7;
    while (*token == ' ' || *token == '\t') token++;

    cwist_jwt_claims *claims = cwist_jwt_verify(token, secret);
    if (!claims) {
        res->status_code = CWIST_HTTP_UNAUTHORIZED;
        cwist_sstring_assign(res->body, "{\"error\":\"Invalid or expired token\"}");
        cwist_http_header_add(&res->headers, "Content-Type", "application/json");
        cwist_http_header_add(&res->headers, "WWW-Authenticate",
                              "Bearer realm=\"api\", error=\"invalid_token\"");
        return;
    }

    /* Publish the claims to downstream handlers on this thread for the
     * duration of the rest of the chain. */
    cwist_jwt_ctx_t ctx = {.req = req, .claims = claims, .outer = t_jwt_ctx};
    t_jwt_ctx = &ctx;

    if (next) next(req, res);

    t_jwt_ctx = ctx.outer;
    cwist_jwt_claims_destroy(claims);
}

typedef struct {
    /* Copy of the registered secret, owned by the table. A slot is never
     * rewritten or freed: its wrapper function may be installed in an app
     * for the rest of the process. */
    const char *secret;
} cwist_jwt_mw_cfg_t;

/* We keep a small static table of registered secrets.  A server rarely needs
 * more than a handful of distinct signing keys.  8 slots cover the common case
 * (e.g. one per audience / service) without dynamic allocation.  If more are
 * needed, increase CWIST_JWT_MAX_SECRETS and add the corresponding wrapper. */
#define CWIST_JWT_MAX_SECRETS 8

static cwist_jwt_mw_cfg_t s_jwt_cfgs[CWIST_JWT_MAX_SECRETS];
static int s_jwt_cfg_count = 0;
static pthread_mutex_t s_jwt_cfg_mutex = PTHREAD_MUTEX_INITIALIZER;

/* One wrapper function per registered secret slot, because
 * cwist_middleware_func is a plain function pointer that cannot carry the
 * secret itself. */
#define CWIST_JWT_DEFINE_WRAPPER(N)                                                      \
    static void cwist_mw_jwt_wrap_##N(cwist_http_request *req, cwist_http_response *res, \
                                      cwist_handler_func next) {                         \
        cwist_mw_jwt_auth_handler(req, res, next, s_jwt_cfgs[N].secret);                 \
    }

CWIST_JWT_DEFINE_WRAPPER(0)
CWIST_JWT_DEFINE_WRAPPER(1)
CWIST_JWT_DEFINE_WRAPPER(2)
CWIST_JWT_DEFINE_WRAPPER(3)
CWIST_JWT_DEFINE_WRAPPER(4)
CWIST_JWT_DEFINE_WRAPPER(5)
CWIST_JWT_DEFINE_WRAPPER(6)
CWIST_JWT_DEFINE_WRAPPER(7)

static cwist_middleware_func s_jwt_wrappers[CWIST_JWT_MAX_SECRETS] = {
    cwist_mw_jwt_wrap_0, cwist_mw_jwt_wrap_1, cwist_mw_jwt_wrap_2, cwist_mw_jwt_wrap_3,
    cwist_mw_jwt_wrap_4, cwist_mw_jwt_wrap_5, cwist_mw_jwt_wrap_6, cwist_mw_jwt_wrap_7,
};
#endif /* CWIST_JWT */

/**
 * @brief Register a JWT secret in a static slot and return the matching middleware wrapper.
 * @param secret Signing secret used to verify bearer tokens. Copied once per
 *        distinct value; a repeated secret reuses its slot, so repeated calls
 *        do not grow memory.
 * @return Middleware wrapper bound to the supplied secret, or NULL on overflow,
 *         allocation failure, or when the JWT module is compiled out
 *         (CWIST_JWT=0).
 */
cwist_middleware_func cwist_mw_jwt_auth(const char *secret) {
#ifdef CWIST_JWT
    if (!secret) return NULL;
    /* An empty secret would make every token signed with a zero-length
     * HMAC key valid (#1508). Fail closed. */
    if (secret[0] == '\0') {
        fprintf(stderr, "[CWIST] cwist_mw_jwt_auth: empty secret rejected\n");
        return NULL;
    }
    if (strlen(secret) < 32) {
        fprintf(stderr, "[CWIST] cwist_mw_jwt_auth: warning: HS256 secret is shorter than 32 bytes "
                        "(RFC 7518 section 3.2 requires at least 256 bits)\n");
    }

    pthread_mutex_lock(&s_jwt_cfg_mutex);

    /* Reuse existing slot for the same secret */
    for (int i = 0; i < s_jwt_cfg_count; i++) {
        if (s_jwt_cfgs[i].secret && strcmp(s_jwt_cfgs[i].secret, secret) == 0) {
            pthread_mutex_unlock(&s_jwt_cfg_mutex);
            return s_jwt_wrappers[i];
        }
    }

    if (s_jwt_cfg_count >= CWIST_JWT_MAX_SECRETS) {
        pthread_mutex_unlock(&s_jwt_cfg_mutex);
        fprintf(stderr, "[CWIST] cwist_mw_jwt_auth: maximum secret slots exceeded\n");
        return NULL;
    }

    /* The caller's buffer may be gone when a request arrives (a binding
     * passes a temporary string): keep our own copy. It lives as long as
     * the wrapper can run, which is the rest of the process. */
    char *copy = cwist_strdup(secret);
    if (!copy) {
        pthread_mutex_unlock(&s_jwt_cfg_mutex);
        return NULL;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);
    int slot = s_jwt_cfg_count;
    s_jwt_cfgs[slot].secret = copy;
    s_jwt_cfg_count = slot + 1;

    pthread_mutex_unlock(&s_jwt_cfg_mutex);
    return s_jwt_wrappers[slot];
#else
    /* JWT compiled out (CWIST_JWT=0): no wrapper can verify tokens. */
    (void)secret;
    return NULL;
#endif
}

/**
 * @brief Retrieve the claims the JWT middleware decoded for a request.
 * @param req Request currently executing behind the JWT middleware.
 * @return Active decoded claims, or NULL when the request is not inside JWT auth
 *         on this thread.
 */
const cwist_jwt_claims *cwist_mw_jwt_get_claims(const cwist_http_request *req) {
    if (!req) return NULL;
    for (const cwist_jwt_ctx_t *ctx = t_jwt_ctx; ctx; ctx = ctx->outer) {
        if (ctx->req == req) return ctx->claims;
    }
    return NULL;
}
