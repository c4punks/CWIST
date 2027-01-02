/**
 * @file grpc.c
 * @brief Unary gRPC over HTTP/2 support.
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <cwist/net/grpc/grpc.h>
#include <cwist/sys/app/app.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include "../../sys/app/app_route_internal.h"
#include "grpc_status_message.h"
#include "../http/cond_clock.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <zlib.h>

extern void cwist_http2_stream_abort_send(cwist_h2_stream *stream);

#define GRPC_SESSION_QUEUE_MAX_MSGS 4096u

typedef struct cwist_grpc_route {
    char *path;
    int streaming;
    int builtin;
    cwist_grpc_unary_handler_func handler;
    cwist_grpc_stream_handler_func stream_handler;
    void *user_ctx;
    struct cwist_grpc_route *next;
    /* Set by the _ex registrations or by unregister; runs with user_ctx when
     * refs drops to 0, so never under a call that still uses the context. */
    cwist_grpc_release_func release;
    /* Cloned routes pin the source route so its release hook waits for them. */
    struct cwist_grpc_route *owner;
    atomic_int refs;                 /* 1 while registered + 1 per in-flight call/clone */
} cwist_grpc_route;

/* Copy of a route's dispatch fields, taken under grpc_routes_lock so a call
 * never reads a route that a concurrent registration is rewriting. */
typedef struct grpc_route_view {
    int streaming;
    int builtin;
    cwist_grpc_unary_handler_func handler;
    cwist_grpc_stream_handler_func stream_handler;
    void *user_ctx;
} grpc_route_view;

typedef struct cwist_grpc_health_state {
    char *service;
    int serving;
    struct cwist_grpc_health_state *next;
} cwist_grpc_health_state;

/* Shared health registry: status list plus the notification machinery that
 * long-lived Watch streams wait on. */
typedef struct cwist_grpc_health_registry {
    pthread_mutex_t mu;
    pthread_cond_t cond;          /* signalled when generation advances */
    cwist_grpc_health_state *states;
    uint64_t generation;          /* bumped on every status change */
    atomic_int watchers;          /* active streaming Watch calls */
    atomic_int refs;              /* creator + each Check/Watch route */
    int shutdown;                 /* set under mu when the service is unregistered */
} cwist_grpc_health_registry;

/* Guards every app's grpc_routes list. Lookups take it shared; registration
 * and unregistration take it exclusive. Handlers never run under it. */
static pthread_rwlock_t grpc_routes_lock = PTHREAD_RWLOCK_INITIALIZER;

static int grpc_register_route(cwist_app *app, const char *service, const char *method,
                               int streaming, cwist_grpc_unary_handler_func unary_handler,
                               cwist_grpc_stream_handler_func stream_handler, void *user_ctx,
                               int builtin);

/* --- Incremental HTTP/2 streaming sessions --- */

typedef struct grpc_qnode {
    uint8_t *data;
    size_t len;
    struct grpc_qnode *next;
} grpc_qnode;

typedef struct cwist_grpc_session cwist_grpc_session;

struct cwist_grpc_session {
    pthread_mutex_t mu;    /* inbound queue, eof, cancelled */
    pthread_cond_t cond;
    pthread_mutex_t wmu;   /* outbound writes and h2s lifetime */
    cwist_h2_stream *h2s;  /* NULL once the transport detaches */
    void *conn_ctx;        /* cwist_grpc_h2_conn_ctx */
    cwist_grpc_decoder decoder;
    int encoding;          /* 0 identity, 1 gzip */
    int resp_encoding;     /* 0 identity, 1 gzip */
    grpc_qnode *qhead;
    grpc_qnode *qtail;
    size_t queued_bytes;      /* decoded bytes waiting in the queue (#1503) */
    size_t queued_count;      /* messages waiting in the queue */
    size_t received_count;    /* messages ever queued on this call */
    size_t max_messages;      /* 0 = unlimited; 1 for health Watch */
    cwist_grpc_status_t push_status; /* why the last push was refused, or OK */
    const char *push_message;
    int eof;
    int cancelled;
    /* Why the transport ended the call (deadline, bad frame), under mu. The
     * transport never writes the handler's public stream fields: the
     * handler copies this into stream.status on its own thread
     * (grpc_stream_adopt_fail_locked), and the trailers always carry it. */
    int fail_set;
    cwist_grpc_status_t fail_status;
    const char *fail_message;
    int trailers_sent;
    atomic_int trailers_pending; /* dispatcher deferred trailers while handler holds wmu */
    int headers_sent;      /* response HEADERS are delayed until first DATA/trailers (gRFC A6) */
    int decode_failed;
    cwist_grpc_stream stream; /* public stream object (embeds req) */
    uint8_t *recv_buf;        /* backing store for the last recv message */
    cwist_grpc_stream_handler_func handler;
    void *user_ctx;
    struct cwist_grpc_route *route; /* pinned until the handler thread finishes */
    atomic_int refs;          /* transport side + handler thread */
    struct cwist_grpc_session *next;
};

static void grpc_session_send_trailers(cwist_grpc_session *session, cwist_grpc_status_t status,
                                       const char *message);

/** @brief Cancel the call and record why, if no reason was recorded yet.
 *
 * Caller holds session->mu. Wakes blocked receivers.
 *
 * @param session Session to cancel.
 * @param status Final gRPC status; CWIST_GRPC_OK records no reason.
 * @param message Status message (static storage); may be NULL. */
static void grpc_session_cancel_locked(cwist_grpc_session *session, cwist_grpc_status_t status,
                                       const char *message) {
    session->cancelled = 1;
    __atomic_store_n(&session->stream.cancelled, 1, __ATOMIC_RELEASE);
    if (status != CWIST_GRPC_OK && !session->fail_set) {
        session->fail_set = 1;
        session->fail_status = status;
        session->fail_message = message;
    }
    pthread_cond_broadcast(&session->cond);
}

/** @brief Handler thread: copy the transport's failure into the stream.
 *
 * Caller holds session->mu and runs on the handler thread, which owns the
 * public stream fields. A stream the handler already closed keeps its
 * status.
 *
 * @param session Session whose stream is updated. */
static void grpc_stream_adopt_fail_locked(cwist_grpc_session *session) {
    if (!session->fail_set || session->stream.closed) return;
    session->stream.status = session->fail_status;
    session->stream.status_message = session->fail_message;
}

/** @brief Check whether a Content-Type header value selects gRPC.
 *
 * @param content_type Header value; may be NULL.
 * @retval 1 Value is "application/grpc" optionally followed by "+" or ";".
 * @retval 0 NULL value or a non-gRPC content type. */
static int grpc_content_type_is_grpc(const char *content_type) {
    if (!content_type) return 0;
    return strncmp(content_type, "application/grpc", 16) == 0 &&
           (content_type[16] == '\0' || content_type[16] == '+' || content_type[16] == ';');
}

/** @brief Look up a registered gRPC route by request path.
 *
 * @param app App owning the route list; may be NULL.
 * @param path Request path to match; may be NULL.
 * @return Matching route, or NULL when no route matches. */
static cwist_grpc_route *grpc_find_route(cwist_app *app, const char *path) {
    if (!app || !path) return NULL;
    cwist_grpc_route *route = (cwist_grpc_route *)app->grpc_routes;
    while (route) {
        if (route->path && strcmp(route->path, path) == 0) return route;
        route = route->next;
    }
    return NULL;
}

static void grpc_health_registry_unref(cwist_grpc_health_registry *reg) {
    if (atomic_fetch_sub(&reg->refs, 1) != 1) return;
    cwist_grpc_health_state *state = reg->states;
    while (state) {
        cwist_grpc_health_state *next = state->next;
        cwist_free(state->service);
        cwist_free(state);
        state = next;
    }
    pthread_mutex_destroy(&reg->mu);
    pthread_cond_destroy(&reg->cond);
    cwist_free(reg);
}

/** @brief Free a route and whatever its handler context owns. */
static void grpc_route_release(cwist_grpc_route *route);

static void grpc_route_free(cwist_grpc_route *route) {
    if (route->builtin == 1 || route->builtin == 2)
        grpc_health_registry_unref(route->user_ctx);
    else if (!route->builtin && route->release)
        route->release(route->user_ctx);
    if (route->owner) grpc_route_release(route->owner);
    cwist_free(route->path);
    cwist_free(route);
}

/** @brief Drop one reference; the last one frees the route. NULL is ignored. */
static void grpc_route_release(cwist_grpc_route *route) {
    if (route && atomic_fetch_sub(&route->refs, 1) == 1) grpc_route_free(route);
}

/** @brief Find a route and pin it for one call.
 *
 * @param view Receives a copy of the dispatch fields.
 * @return The pinned route (release it with grpc_route_release()), or NULL. */
static cwist_grpc_route *grpc_route_acquire(cwist_app *app, const char *path,
                                            grpc_route_view *view) {
    pthread_rwlock_rdlock(&grpc_routes_lock);
    cwist_grpc_route *route = grpc_find_route(app, path);
    if (route) {
        atomic_fetch_add(&route->refs, 1);
        view->streaming = route->streaming;
        view->builtin = route->builtin;
        view->handler = route->handler;
        view->stream_handler = route->stream_handler;
        view->user_ctx = route->user_ctx;
    }
    pthread_rwlock_unlock(&grpc_routes_lock);
    return route;
}

/** @brief Unlink a route from @p app. Caller holds grpc_routes_lock exclusively.
 * @return The unlinked route, still holding its registration reference. */
static cwist_grpc_route *grpc_unlink_route_locked(cwist_app *app, const char *path) {
    cwist_grpc_route **link = (cwist_grpc_route **)&app->grpc_routes;
    while (*link) {
        cwist_grpc_route *route = *link;
        if (route->path && strcmp(route->path, path) == 0) {
            *link = route->next;
            route->next = NULL;
            return route;
        }
        link = &route->next;
    }
    return NULL;
}

/** @brief Current monotonic clock in milliseconds.
 *
 * @return Milliseconds elapsed since an unspecified epoch (CLOCK_MONOTONIC). */
static uint64_t grpc_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static uint64_t grpc_deadline_after(uint64_t timeout_ms) {
    uint64_t now = grpc_now_ms();
    return timeout_ms > UINT64_MAX - now ? UINT64_MAX : now + timeout_ms;
}

/** @brief Case-insensitively fetch a request header value.
 *
 * @param req Request to search; may be NULL.
 * @param key Header name to match; may be NULL.
 * @return Header value, or NULL when absent or on NULL input. */
static const char *grpc_header_get(cwist_http_request *req, const char *key) {
    if (!req || !key) return NULL;
    for (cwist_http_header_node *h = req->headers; h; h = h->next) {
        if (h->key && h->key->data && h->value && h->value->data &&
            strcasecmp(h->key->data, key) == 0)
            return h->value->data;
    }
    return NULL;
}

/** @brief Parse a gRPC timeout value into milliseconds.
 *
 * Accepts the gRPC "TimeoutValue Unit" form with units H, M, S, m, u, n
 * (hours down to nanoseconds); sub-millisecond values round up so a positive
 * timeout never becomes zero.
 *
 * @param value Timeout string, e.g. "10S" or "500m"; may be NULL.
 * @param out_ms Receives the timeout in milliseconds.
 * @retval 0 Parsed successfully.
 * @retval -1 NULL input, malformed value, or unsupported unit. */
int cwist_grpc_parse_timeout(const char *value, uint64_t *out_ms) {
    if (!value || !out_ms) return -1;
    size_t len = strlen(value);
    if (len < 2 || len > 9) return -1; /* up to 8 digits + unit */
    char unit = value[len - 1];
    uint64_t to_ms_num = 1, to_ms_den = 1;
    switch (unit) {
        case 'H': to_ms_num = 3600000; break;
        case 'M': to_ms_num = 60000; break;
        case 'S': to_ms_num = 1000; break;
        case 'm': to_ms_num = 1; break;
        case 'u':
            to_ms_num = 1;
            to_ms_den = 1000;
            break;
        case 'n':
            to_ms_num = 1;
            to_ms_den = 1000000;
            break;
        default: return -1;
    }
    uint64_t v = 0;
    for (size_t i = 0; i + 1 < len; i++) {
        if (!isdigit((unsigned char)value[i])) return -1;
        v = v * 10 + (uint64_t)(value[i] - '0');
    }
    /* Round sub-millisecond units up so a positive timeout never becomes 0. */
    uint64_t ms = (v * to_ms_num + to_ms_den - 1) / to_ms_den;
    if (v > 0 && ms == 0) ms = 1;
    *out_ms = ms;
    return 0;
}

/** @brief Determine the grpc-encoding declared by the request.
 *
 * @param req Request to inspect.
 * @return 0 for identity/absent, 1 for gzip, -1 for unsupported encodings
 *         (which must be rejected with UNIMPLEMENTED). */
static int grpc_request_encoding(cwist_http_request *req) {
    const char *enc = grpc_header_get(req, "grpc-encoding");
    if (!enc || strcmp(enc, "identity") == 0) return 0;
    if (strcmp(enc, "gzip") == 0) return 1;
    return -1;
}

/** @brief Check whether the client advertised gzip in grpc-accept-encoding.
 *
 * Tolerates whitespace and multiple comma-separated tokens.
 *
 * @param req Request to inspect.
 * @retval 1 gzip is accepted by the client.
 * @retval 0 Header absent or gzip not listed. */
static int grpc_client_accepts_gzip(cwist_http_request *req) {
    const char *ae = grpc_header_get(req, "grpc-accept-encoding");
    if (!ae) return 0;
    while (*ae) {
        while (*ae == ' ' || *ae == '\t' || *ae == ',') ae++;
        if (!*ae) break;
        const char *start = ae;
        while (*ae && *ae != ',' && *ae != ' ' && *ae != '\t') ae++;
        size_t len = (size_t)(ae - start);
        if (len == 4 && strncasecmp(start, "gzip", 4) == 0) return 1;
    }
    return 0;
}

/** @brief Gzip-compress a buffer with zlib.
 *
 * @param in Input bytes; may be NULL when @p in_len is 0.
 * @param in_len Input length in bytes.
 * @param out Receives a newly allocated buffer (caller frees with cwist_free()).
 * @param out_len Receives the compressed length in bytes.
 * @retval 0 Compression succeeded.
 * @retval -1 zlib initialization or compression failure. */
static int grpc_gzip_deflate(const uint8_t *in, size_t in_len, uint8_t **out, size_t *out_len) {
    if (in_len > UINT_MAX) return -1;
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8,
                     Z_DEFAULT_STRATEGY) != Z_OK)
        return -1;
    uLong bound = deflateBound(&zs, (uLong)in_len);
    if (bound > SIZE_MAX - 32 || (size_t)bound + 32 > (size_t)UINT_MAX) {
        deflateEnd(&zs);
        return -1;
    }
    size_t cap = (size_t)bound + 32;
    if (cap < 64) cap = 64;
    uint8_t *buf = (uint8_t *)cwist_alloc(cap);
    if (!buf) {
        deflateEnd(&zs);
        return -1;
    }
    zs.next_in = (Bytef *)in;
    zs.avail_in = (uInt)in_len;
    zs.next_out = buf;
    zs.avail_out = (uInt)cap;
    int zrc = deflate(&zs, Z_FINISH);
    if (zrc != Z_STREAM_END) {
        deflateEnd(&zs);
        cwist_free(buf);
        return -1;
    }
    *out_len = cap - zs.avail_out;
    deflateEnd(&zs);
    *out = buf;
    return 0;
}

/** @brief Decompress a gzip buffer with zlib.
 *
 * The output buffer grows geometrically up to the HTTP body limit. One extra
 * byte of capacity distinguishes an exact-limit message from oversized output.
 *
 * @param in Compressed input bytes.
 * @param in_len Compressed length in bytes.
 * @param out Receives a newly allocated buffer (caller frees with cwist_free()).
 * @param out_len Receives the decompressed length in bytes.
 * @retval 0 Decompression succeeded.
 * @retval -1 zlib failure, corrupt input, or allocation failure.
 * @retval -2 Decompressed output exceeds CWIST_HTTP_MAX_BODY_SIZE. */
static int grpc_gzip_inflate_max(const uint8_t *in, size_t in_len, size_t max_out, uint8_t **out,
                                 size_t *out_len) {
    if (in_len > UINT_MAX) return -1;
    if (max_out > (size_t)CWIST_HTTP_MAX_BODY_SIZE) max_out = (size_t)CWIST_HTTP_MAX_BODY_SIZE;
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) return -1;
    const size_t max_cap = max_out + 1;
    size_t cap = 8192;
    if (in_len <= max_out) {
        size_t suggested = in_len * 3 + 1024;
        if (suggested > cap) cap = suggested;
    }
    if (cap > max_cap) cap = max_cap;
    uint8_t *buf = (uint8_t *)cwist_alloc(cap);
    if (!buf) {
        inflateEnd(&zs);
        return -1;
    }
    zs.next_in = (Bytef *)in;
    zs.avail_in = (uInt)in_len;
    size_t used = 0;
    int zrc = Z_OK;
    while (zrc == Z_OK) {
        if (used == cap) {
            size_t next_cap = cap <= max_cap / 2 ? cap * 2 : max_cap;
            if (next_cap > max_cap) next_cap = max_cap;
            uint8_t *nb = (uint8_t *)cwist_realloc(buf, next_cap);
            if (!nb) {
                cwist_free(buf);
                inflateEnd(&zs);
                return -1;
            }
            buf = nb;
            cap = next_cap;
        }
        zs.next_out = buf + used;
        zs.avail_out = (uInt)(cap - used);
        zrc = inflate(&zs, Z_NO_FLUSH);
        used = cap - zs.avail_out;
        if (used > max_out) {
            cwist_free(buf);
            inflateEnd(&zs);
            return -2;
        }
    }
    inflateEnd(&zs);
    if (zrc != Z_STREAM_END) {
        cwist_free(buf);
        return -1;
    }
    *out = buf;
    *out_len = used;
    return 0;
}

/** @brief Decompress a compressed-flag message according to grpc-encoding.
 *
 * On success the message points at an owned buffer returned in @p owned
 * (caller frees). Returns 0 on success, -1 for an unsupported encoding or
 * corrupt payload, and -2 when the decompressed message exceeds @p max_out
 * (capped at CWIST_HTTP_MAX_BODY_SIZE). */
static int grpc_message_inflate(cwist_http_request *req, cwist_grpc_message *message,
                                size_t max_out, uint8_t **owned) {
    *owned = NULL;
    if (!message->compressed) return 0;
    if (grpc_request_encoding(req) != 1) return -1;
    uint8_t *plain = NULL;
    size_t plain_len = 0;
    int rc = grpc_gzip_inflate_max(message->data, message->len, max_out, &plain, &plain_len);
    if (rc != 0) return rc;
    message->data = plain;
    message->len = plain_len;
    message->compressed = 0;
    *owned = plain;
    return 0;
}

/** @brief Map a base64 character to its 6-bit value.
 *
 * @param c Character to decode.
 * @return Value 0-63, or -1 when the character is not in the base64 alphabet. */
static int grpc_b64_val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/** @brief Decode a base64 string (with optional '=' padding) into bytes.
 *
 * Decoding stops at the first '=' padding character.
 *
 * @param in Base64 input text.
 * @param in_len Input length in bytes.
 * @param out Output buffer.
 * @param out_cap Capacity of @p out in bytes.
 * @param out_len Receives the decoded length in bytes.
 * @retval 0 Decoding succeeded.
 * @retval -1 Invalid character encountered.
 * @retval -2 Output buffer too small. */
static int grpc_base64_decode(const char *in, size_t in_len, uint8_t *out, size_t out_cap,
                              size_t *out_len) {
    uint32_t acc = 0;
    int bits = 0;
    size_t used = 0;
    for (size_t i = 0; i < in_len; i++) {
        if (in[i] == '=') break;
        int v = grpc_b64_val((unsigned char)in[i]);
        if (v < 0) return -1;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (used >= out_cap) return -2;
            out[used++] = (uint8_t)(acc >> bits);
        }
    }
    *out_len = used;
    return 0;
}

/** @brief Fetch a metadata header value from a gRPC request.
 *
 * @param req Request to search; may be NULL.
 * @param key Header name to match; may be NULL.
 * @return Header value, or NULL when absent or on NULL input. */
const char *cwist_grpc_metadata_get(cwist_http_request *req, const char *key) {
    return grpc_header_get(req, key);
}

/** @brief Decode a binary ("-bin" suffixed) metadata header from base64.
 *
 * @param req Request to search; may be NULL.
 * @param key Metadata key; must end in "-bin".
 * @param out Output buffer for the decoded bytes.
 * @param out_cap Capacity of @p out in bytes.
 * @param out_len Receives the decoded length in bytes.
 * @retval 0 Decoding succeeded.
 * @retval -1 NULL input, key without "-bin" suffix, missing header, or
 *         decode failure (see grpc_base64_decode for -2 overflow). */
int cwist_grpc_metadata_get_binary(cwist_http_request *req, const char *key, uint8_t *out,
                                   size_t out_cap, size_t *out_len) {
    if (!req || !key || !out_len) return -1;
    size_t key_len = strlen(key);
    if (key_len < 4 || strcmp(key + key_len - 4, "-bin") != 0) return -1;
    const char *value = grpc_header_get(req, key);
    if (!value) return -1;
    return grpc_base64_decode(value, strlen(value), out, out_cap, out_len);
}

/** @brief Dispatch a unary gRPC request to its registered handler.
 *
 * Validates content-type, body, and grpc-encoding, decodes (and when needed
 * inflates) the request message, invokes the route handler, then opportunistically
 * gzip-compresses the response body when the client advertised
 * grpc-accept-encoding: gzip.  All protocol errors are written into @p res
 * as gRPC error responses.
 *
 * @param req Incoming unary request.
 * @param res Response object the handler fills in. */
static void grpc_set_internal_error(cwist_http_response *res, const char *message);

static bool grpc_add_header(cwist_http_response *res, const char *key, const char *value) {
    cwist_error_t err = cwist_http_header_add(&res->headers, key, value);
    bool ok = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    return ok;
}

static void grpc_dispatch_unary_route(cwist_http_request *req, cwist_http_response *res,
                                      const grpc_route_view *route) {
    if (!route->handler) {
        cwist_grpc_set_error(res, CWIST_GRPC_UNIMPLEMENTED, "gRPC method not registered");
        return;
    }

    uint64_t deadline_ms = 0;
    int has_deadline = 0;
    const char *timeout = grpc_header_get(req, "grpc-timeout");
    if (timeout) {
        uint64_t timeout_ms = 0;
        if (cwist_grpc_parse_timeout(timeout, &timeout_ms) == 0) {
            has_deadline = 1;
            if (timeout_ms == 0) {
                cwist_grpc_set_error(res, CWIST_GRPC_DEADLINE_EXCEEDED, "deadline exceeded");
                return;
            }
            deadline_ms = grpc_deadline_after(timeout_ms);
        }
    }

    const char *ct = cwist_http_header_get(req->headers, "content-type");
    if (!grpc_content_type_is_grpc(ct)) {
        ct = cwist_http_header_get(req->headers, "Content-Type");
    }
    if (!grpc_content_type_is_grpc(ct)) {
        cwist_grpc_set_error(res, CWIST_GRPC_INVALID_ARGUMENT,
                             "content-type must be application/grpc");
        return;
    }

    if (!req->body || !req->body->data) {
        cwist_grpc_set_error(res, CWIST_GRPC_INVALID_ARGUMENT, "missing gRPC request body");
        return;
    }

    cwist_grpc_message message;
    if (cwist_grpc_decode_message(req->body->data, req->body->size, &message) != 0) {
        cwist_grpc_set_error(res, CWIST_GRPC_INVALID_ARGUMENT, "malformed gRPC message frame");
        return;
    }
    if (grpc_request_encoding(req) < 0) {
        cwist_grpc_set_error(res, CWIST_GRPC_UNIMPLEMENTED, "unsupported grpc-encoding");
        return;
    }
    uint8_t *inflated = NULL;
    int inflate_rc = grpc_message_inflate(req, &message, (size_t)CWIST_HTTP_MAX_BODY_SIZE,
                                          &inflated);
    if (inflate_rc != 0) {
        if (inflate_rc == -2)
            cwist_grpc_set_error(res, CWIST_GRPC_RESOURCE_EXHAUSTED,
                                 "decompressed gRPC message exceeds size limit");
        else
            cwist_grpc_set_error(res, CWIST_GRPC_UNIMPLEMENTED,
                                 "unsupported compressed gRPC message");
        return;
    }

    if (has_deadline && grpc_now_ms() >= deadline_ms) {
        cwist_free(inflated);
        cwist_grpc_set_error(res, CWIST_GRPC_DEADLINE_EXCEEDED, "deadline exceeded");
        return;
    }

    route->handler(req, res, &message, route->user_ctx);
    cwist_free(inflated);

    if (has_deadline && grpc_now_ms() >= deadline_ms) {
        cwist_http_header_remove(&res->headers, "content-type");
        cwist_http_header_remove(&res->headers, "grpc-accept-encoding");
        cwist_http_header_remove(&res->headers, "grpc-encoding");
        cwist_http_header_remove(&res->headers, "grpc-status");
        cwist_http_header_remove(&res->headers, "grpc-message");
        cwist_grpc_set_error(res, CWIST_GRPC_DEADLINE_EXCEEDED, "deadline exceeded");
        return;
    }

    if (grpc_client_accepts_gzip(req) && res->body && res->body->size >= 5) {
        cwist_grpc_message resp_msg;
        if (cwist_grpc_decode_message(res->body->data, res->body->size, &resp_msg) == 0 &&
            !resp_msg.compressed && resp_msg.len > 0) {
            uint8_t *cbuf = NULL;
            size_t clen = 0;
            if (grpc_gzip_deflate(resp_msg.data, resp_msg.len, &cbuf, &clen) == 0) {
                uint8_t *new_frame = NULL;
                size_t new_frame_len = 0;
                if (cwist_grpc_encode_message(cbuf, clen, 1, &new_frame, &new_frame_len) == 0) {
                    cwist_error_t body_err =
                        cwist_sstring_assign_len(res->body, (char *)new_frame, new_frame_len);
                    cwist_free(new_frame);
                    if (!cwist_error_is_ok(&body_err)) {
                        cwist_error_dispose(&body_err);
                        grpc_set_internal_error(res, "failed to store compressed response");
                    } else {
                        cwist_error_dispose(&body_err);
                        cwist_http_header_remove(&res->headers, "grpc-encoding");
                        if (!grpc_add_header(res, "grpc-encoding", "gzip"))
                            grpc_set_internal_error(res, "failed to build gRPC metadata");
                    }
                }
                cwist_free(cbuf);
            }
        }
    }
}

/** @brief Buffered unary dispatch; pins the route for the duration of the call. */
static void grpc_dispatch_unary(cwist_http_request *req, cwist_http_response *res) {
    if (!req || !res || !req->app || !req->path || !req->path->data) return;
    grpc_route_view view;
    cwist_grpc_route *route = grpc_route_acquire(req->app, req->path->data, &view);
    if (!route) {
        cwist_grpc_set_error(res, CWIST_GRPC_UNIMPLEMENTED, "gRPC method not registered");
        return;
    }
    grpc_dispatch_unary_route(req, res, &view);
    grpc_route_release(route);
}

/** @brief Validate the gRPC framing of a request before buffered dispatch.
 *
 * On failure a matching gRPC error (INVALID_ARGUMENT or UNIMPLEMENTED) is
 * written into @p res.
 *
 * @retval 0 Request is well-formed.
 * @retval -1 Validation failed; @p res carries the error response. */
static int grpc_validate_request(cwist_http_request *req, cwist_http_response *res) {
    const char *ct = cwist_http_header_get(req->headers, "content-type");
    if (!grpc_content_type_is_grpc(ct)) {
        ct = cwist_http_header_get(req->headers, "Content-Type");
    }
    if (!grpc_content_type_is_grpc(ct)) {
        cwist_grpc_set_error(res, CWIST_GRPC_INVALID_ARGUMENT,
                             "content-type must be application/grpc");
        return -1;
    }
    if (!req->body || !req->body->data) {
        cwist_grpc_set_error(res, CWIST_GRPC_INVALID_ARGUMENT, "missing gRPC request body");
        return -1;
    }
    if (grpc_request_encoding(req) < 0) {
        cwist_grpc_set_error(res, CWIST_GRPC_UNIMPLEMENTED, "unsupported grpc-encoding");
        return -1;
    }
    return 0;
}

/** @brief Dispatch a buffered client-streaming gRPC request to its handler.
 *
 * Decodes every message in the request body (inflating compressed ones when
 * grpc-encoding: gzip), computes the grpc-timeout deadline, then invokes the
 * streaming handler with a pre-populated cwist_grpc_stream and closes the
 * stream with the handler's final status.  All protocol and allocation
 * failures are written into @p res as gRPC error responses.
 *
 * @param req Incoming request whose body holds concatenated length-prefixed
 *        messages.
 * @param res Response object filled from the handler's stream state. */
static void grpc_dispatch_stream_route(cwist_http_request *req, cwist_http_response *res,
                                       const grpc_route_view *route) {
    if (!route->stream_handler) {
        cwist_grpc_set_error(res, CWIST_GRPC_UNIMPLEMENTED, "gRPC stream method not registered");
        return;
    }
    if (grpc_validate_request(req, res) != 0) return;

    size_t offset = 0;
    size_t cap = 4;
    size_t count = 0;
    size_t decoded_bytes = 0;
    cwist_grpc_message *messages = (cwist_grpc_message *)cwist_alloc(cap * sizeof(*messages));
    if (!messages) {
        cwist_grpc_set_error(res, CWIST_GRPC_RESOURCE_EXHAUSTED,
                             "failed to allocate gRPC stream messages");
        return;
    }

    while (offset < req->body->size) {
        if (count >= GRPC_SESSION_QUEUE_MAX_MSGS) {
            cwist_free(messages);
            cwist_grpc_set_error(res, CWIST_GRPC_RESOURCE_EXHAUSTED,
                                 "gRPC stream exceeds message count limit");
            return;
        }
        if (count == cap) {
            cap *= 2;
            cwist_grpc_message *next =
                (cwist_grpc_message *)cwist_realloc(messages, cap * sizeof(*messages));
            if (!next) {
                cwist_free(messages);
                cwist_grpc_set_error(res, CWIST_GRPC_RESOURCE_EXHAUSTED,
                                     "failed to grow gRPC stream messages");
                return;
            }
            messages = next;
        }
        if (cwist_grpc_decode_next_message(req->body->data, req->body->size, &offset,
                                           &messages[count]) != 0) {
            cwist_free(messages);
            cwist_grpc_set_error(res, CWIST_GRPC_INVALID_ARGUMENT, "malformed gRPC stream frame");
            return;
        }
        if (!messages[count].compressed) {
            if (messages[count].len > CWIST_HTTP_MAX_BODY_SIZE - decoded_bytes) {
                cwist_free(messages);
                cwist_grpc_set_error(res, CWIST_GRPC_RESOURCE_EXHAUSTED,
                                     "decoded gRPC stream exceeds aggregate size limit");
                return;
            }
            decoded_bytes += messages[count].len;
        }
        count++;
    }

    /* Decompress any compressed-flag messages when grpc-encoding: gzip. */
    uint8_t **owned CWIST_DEFER_FREE = NULL;
    int has_compressed = 0;
    for (size_t i = 0; i < count; i++)
        if (messages[i].compressed) {
            has_compressed = 1;
            break;
        }
    if (has_compressed) {
        owned = (uint8_t **)cwist_alloc(count * sizeof(*owned));
        if (!owned) {
            cwist_free(messages);
            cwist_grpc_set_error(res, CWIST_GRPC_RESOURCE_EXHAUSTED,
                                 "failed to allocate inflate state");
            return;
        }
        memset(owned, 0, count * sizeof(*owned));
        for (size_t i = 0; i < count; i++) {
            if (!messages[i].compressed) continue;
            size_t budget = (size_t)CWIST_HTTP_MAX_BODY_SIZE - decoded_bytes;
            int inflate_rc = grpc_message_inflate(req, &messages[i], budget, &owned[i]);
            if (inflate_rc == 0 && messages[i].len > budget)
                inflate_rc = -2;
            if (inflate_rc == 0) decoded_bytes += messages[i].len;
            if (inflate_rc != 0) {
                for (size_t j = 0; j < count; j++) cwist_free(owned[j]);
                cwist_free(messages);
                if (inflate_rc == -2)
                    cwist_grpc_set_error(res, CWIST_GRPC_RESOURCE_EXHAUSTED,
                                         "decompressed gRPC message exceeds size limit");
                else
                    cwist_grpc_set_error(res, CWIST_GRPC_UNIMPLEMENTED,
                                         "unsupported compressed gRPC message");
                return;
            }
        }
    }

    uint64_t deadline_ms = 0;
    const char *timeout = grpc_header_get(req, "grpc-timeout");
    if (timeout) {
        uint64_t timeout_ms = 0;
        if (cwist_grpc_parse_timeout(timeout, &timeout_ms) == 0)
            deadline_ms = grpc_deadline_after(timeout_ms);
    }

    res->status_code = CWIST_HTTP_OK;
    bool metadata_ok =
        grpc_add_header(res, "content-type", "application/grpc") &&
        grpc_add_header(res, "grpc-accept-encoding", "gzip, identity") &&
        (!grpc_client_accepts_gzip(req) || grpc_add_header(res, "grpc-encoding", "gzip"));
    if (!metadata_ok) {
        grpc_set_internal_error(res, "failed to build gRPC metadata");
        if (owned) {
            for (size_t i = 0; i < count; i++) cwist_free(owned[i]);
        }
        cwist_free(messages);
        return;
    }
    if (res->body) cwist_sstring_assign(res->body, "");

    cwist_grpc_stream stream = {
        .req = req,
        .res = res,
        .messages = messages,
        .message_count = count,
        .status = CWIST_GRPC_OK,
        .status_message = NULL,
        .closed = 0,
        .session = NULL,
        .cancelled = 0,
        .deadline_ms = deadline_ms,
    };
    route->stream_handler(&stream, route->user_ctx);
    cwist_grpc_stream_close(&stream, stream.status, stream.status_message);
    if (owned) {
        for (size_t i = 0; i < count; i++) cwist_free(owned[i]);
    }
    cwist_free(messages);
}

/** @brief Buffered streaming dispatch; pins the route for the duration of the call. */
static void grpc_dispatch_stream(cwist_http_request *req, cwist_http_response *res) {
    if (!req || !res || !req->app || !req->path || !req->path->data) return;
    grpc_route_view view;
    cwist_grpc_route *route = grpc_route_acquire(req->app, req->path->data, &view);
    if (!route) {
        cwist_grpc_set_error(res, CWIST_GRPC_UNIMPLEMENTED, "gRPC stream method not registered");
        return;
    }
    grpc_dispatch_stream_route(req, res, &view);
    grpc_route_release(route);
}

/** @brief Decode a single gRPC length-prefixed message frame.
 *
 * @param frame Frame bytes: 1-byte compression flag + 4-byte big-endian
 *        length + payload.
 * @param frame_len Total frame length; must be exactly 5 + payload length.
 * @param out Receives compression flag and a pointer/length into @p frame
 *        (borrowed; not copied).
 * @retval 0 Success.
 * @retval -1 NULL input, frame shorter than 5 bytes, or length mismatch. */
int cwist_grpc_decode_message(const void *frame, size_t frame_len, cwist_grpc_message *out) {
    if (!frame || !out || frame_len < 5) return -1;
    const uint8_t *p = (const uint8_t *)frame;
    uint32_t len =
        ((uint32_t)p[1] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 8) | (uint32_t)p[4];
    if ((size_t)len > frame_len - 5) return -1;
    if ((size_t)len != frame_len - 5) return -1;

    if (p[0] > 1) return -1;
    out->compressed = p[0];
    out->data = p + 5;
    out->len = (size_t)len;
    return 0;
}

/** @brief Decode the next message in a concatenated gRPC frame buffer.
 *
 * Advances *@p offset past the decoded message so it can be called again to
 * iterate.
 *
 * @param frames Buffer holding concatenated length-prefixed messages.
 * @param frames_len Total buffer length.
 * @param offset In/out cursor into @p frames; on entry the message start, on
 *        exit one past the decoded message.
 * @param out Receives the compression flag and a borrowed pointer/length
 *        into @p frames.
 * @retval 0 Success.
 * @retval -1 NULL input, offset out of range, or truncated frame. */
int cwist_grpc_decode_next_message(const void *frames, size_t frames_len, size_t *offset,
                                   cwist_grpc_message *out) {
    if (!frames || !offset || !out || *offset > frames_len) return -1;
    size_t pos = *offset;
    if (frames_len - pos < 5) return -1;

    const uint8_t *p = (const uint8_t *)frames + pos;
    uint32_t len =
        ((uint32_t)p[1] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 8) | (uint32_t)p[4];
    if ((size_t)len > frames_len - pos - 5) return -1;

    if (p[0] > 1) return -1;
    out->compressed = p[0];
    out->data = p + 5;
    out->len = (size_t)len;
    *offset = pos + 5 + (size_t)len;
    return 0;
}

/** @brief Wrap a payload in a gRPC length-prefixed message frame.
 *
 * @param payload Message bytes; may be NULL when @p payload_len is 0.
 * @param payload_len Payload length; must fit in a 32-bit field.
 * @param compressed Non-zero to set the compression flag in the frame header.
 * @param out Receives a newly allocated frame.
 * @param out_len Receives the frame length (5 + payload length).
 * @retval 0 Success; caller owns *@p out and must free it with cwist_free().
 * @retval -1 NULL output pointers, NULL payload with nonzero length, payload
 *         too large, or allocation failure. */
int cwist_grpc_encode_message(const void *payload, size_t payload_len, uint8_t compressed,
                              uint8_t **out, size_t *out_len) {
    if (!out || !out_len || (payload_len > 0 && !payload)) return -1;
    if (payload_len > UINT32_MAX) return -1;

    uint8_t *buf = (uint8_t *)cwist_alloc(payload_len + 5);
    if (!buf) return -1;
    buf[0] = compressed ? 1 : 0;
    buf[1] = (uint8_t)((payload_len >> 24) & 0xff);
    buf[2] = (uint8_t)((payload_len >> 16) & 0xff);
    buf[3] = (uint8_t)((payload_len >> 8) & 0xff);
    buf[4] = (uint8_t)(payload_len & 0xff);
    if (payload_len > 0) memcpy(buf + 5, payload, payload_len);

    *out = buf;
    *out_len = payload_len + 5;
    return 0;
}

/** @brief Initialize an incremental gRPC message decoder.
 *
 * @param decoder Decoder state to zero and configure.
 * @param max_message_size Maximum accepted payload in bytes; 0 selects the
 *        default of 16 MiB. */
void cwist_grpc_decoder_init(cwist_grpc_decoder *decoder, size_t max_message_size) {
    if (!decoder) return;
    memset(decoder, 0, sizeof(*decoder));
    decoder->max_message_size = max_message_size ? max_message_size : (16u * 1024u * 1024u);
}

/** @brief Release all resources held by a decoder and reset it to zero.
 *
 * Safe to call on a decoder that was only ever initialized or already
 * destroyed.  Afterwards the decoder must not be used without re-init.
 *
 * @param decoder Decoder to destroy; may be NULL. */
void cwist_grpc_decoder_destroy(cwist_grpc_decoder *decoder) {
    if (!decoder) return;
    cwist_free(decoder->payload);
    memset(decoder, 0, sizeof(*decoder));
}

/** @brief Feed bytes into an incremental gRPC message decoder.
 *
 * Buffers partial frames internally and invokes @p callback with each fully
 * decoded message.  The message payload pointer passed to the callback is
 * owned by the decoder and is only valid for the duration of the call.
 *
 * @param decoder Decoder state.
 * @param data Incoming bytes; may be NULL only when @p len is 0.
 * @param len Number of incoming bytes.
 * @param callback Invoked per completed message; a nonzero return aborts.
 * @param ctx Opaque pointer passed through to @p callback.
 * @retval 0 All input consumed.
 * @retval -1 Invalid argument, frame too large or malformed, allocation
 *         failure, or the callback returned nonzero (decoder state is then
 *         unusable). */
typedef enum grpc_decode_err {
    GRPC_DECODE_OK = 0,
    GRPC_DECODE_INVALID_ARG = 1,
    GRPC_DECODE_BAD_COMPRESSED = 2,
    GRPC_DECODE_TOO_LARGE = 3,
    GRPC_DECODE_OOM = 4,
    GRPC_DECODE_CALLBACK_FAIL = 5,
} grpc_decode_err_t;

static int grpc_decoder_feed_ex(cwist_grpc_decoder *decoder, const void *data, size_t len,
                                cwist_grpc_message_callback callback, void *ctx,
                                grpc_decode_err_t *out_err) {
    if (out_err) *out_err = GRPC_DECODE_OK;
    if (!decoder || (!data && len) || !callback) {
        if (out_err) *out_err = GRPC_DECODE_INVALID_ARG;
        return -1;
    }
    const uint8_t *input = data;
    while (len) {
        if (decoder->header_len < sizeof(decoder->header)) {
            size_t take = sizeof(decoder->header) - decoder->header_len;
            if (take > len) take = len;
            memcpy(decoder->header + decoder->header_len, input, take);
            decoder->header_len += take;
            input += take;
            len -= take;
            if (decoder->header_len < sizeof(decoder->header)) continue;
            decoder->compressed = decoder->header[0];
            decoder->payload_len = ((size_t)decoder->header[1] << 24) |
                                   ((size_t)decoder->header[2] << 16) |
                                   ((size_t)decoder->header[3] << 8) | (size_t)decoder->header[4];
            if (decoder->compressed > 1 || decoder->payload_len > decoder->max_message_size) {
                if (out_err) {
                    *out_err = decoder->compressed > 1 ? GRPC_DECODE_BAD_COMPRESSED
                                                       : GRPC_DECODE_TOO_LARGE;
                }
                decoder->header_len = 0;
                decoder->payload_len = 0;
                decoder->payload_used = 0;
                decoder->compressed = 0;
                return -1;
            }
            if (decoder->payload_len) {
                decoder->payload = cwist_alloc(decoder->payload_len);
                if (!decoder->payload) {
                    if (out_err) *out_err = GRPC_DECODE_OOM;
                    decoder->header_len = 0;
                    decoder->payload_len = 0;
                    decoder->payload_used = 0;
                    decoder->compressed = 0;
                    return -1;
                }
                /* Disown so cross-thread teardown in grpc_session_release()
                 * cannot double-free under full-GC (#1858). */
                cwist_gc_scope_disown(decoder->payload);
            }
        }
        size_t take = decoder->payload_len - decoder->payload_used;
        if (take > len) take = len;
        if (take && !decoder->payload) {
            if (out_err) *out_err = GRPC_DECODE_INVALID_ARG;
            decoder->header_len = 0;
            decoder->payload_len = 0;
            decoder->payload_used = 0;
            decoder->compressed = 0;
            return -1;
        }
        if (take) memcpy(decoder->payload + decoder->payload_used, input, take);
        decoder->payload_used += take;
        input += take;
        len -= take;
        if (decoder->payload_used != decoder->payload_len) continue;
        cwist_grpc_message message = {decoder->compressed, decoder->payload, decoder->payload_len};
        int cb_rc = callback(ctx, &message);
        cwist_free(decoder->payload);
        decoder->payload = NULL;
        decoder->payload_len = decoder->payload_used = decoder->header_len = 0;
        decoder->compressed = 0;
        if (cb_rc != 0) {
            if (out_err) *out_err = GRPC_DECODE_CALLBACK_FAIL;
            return -1;
        }
    }
    return 0;
}

int cwist_grpc_decoder_feed(cwist_grpc_decoder *decoder, const void *data, size_t len,
                            cwist_grpc_message_callback callback, void *ctx) {
    return grpc_decoder_feed_ex(decoder, data, len, callback, ctx, NULL);
}

static void grpc_set_internal_error(cwist_http_response *res, const char *message) {
    res->status_code = CWIST_HTTP_INTERNAL_ERROR;
    cwist_error_t body_err = cwist_sstring_assign(res->body, "");
    cwist_error_dispose(&body_err);
    cwist_http_header_remove(&res->headers, "grpc-status");
    grpc_add_header(res, "grpc-status", "13");
    grpc_add_header(res, "grpc-message", message);
}

/** @brief Build a complete buffered unary gRPC response.
 *
 * Sets the HTTP 200 status, gRPC content-type headers, grpc-status/grpc-message
 * headers, and a single length-prefixed message frame from @p payload.
 *
 * @param res Response object to fill; may be NULL (no-op).
 * @param status gRPC status code for the grpc-status header.
 * @param message Optional status message for the grpc-message header.
 * @param payload Message payload bytes; may be NULL for an empty message.
 * @param payload_len Payload length in bytes. */
void cwist_grpc_set_response(cwist_http_response *res, cwist_grpc_status_t status,
                             const char *message, const void *payload, size_t payload_len) {
    if (!res) return;

    res->status_code = CWIST_HTTP_OK;
    char status_buf[16];
    snprintf(status_buf, sizeof(status_buf), "%d", (int)status);
    if (!grpc_add_header(res, "content-type", "application/grpc") ||
        !grpc_add_header(res, "grpc-accept-encoding", "gzip, identity") ||
        !grpc_add_header(res, "grpc-status", status_buf)) {
        grpc_set_internal_error(res, "failed to build gRPC metadata");
        return;
    }
    if (message) {
        char *encoded = cwist_grpc_status_message_encode(message);
        if (!encoded) {
            grpc_set_internal_error(res, "failed to encode status message");
            return;
        }
        bool added = grpc_add_header(res, "grpc-message", encoded);
        cwist_free(encoded);
        if (!added) {
            grpc_set_internal_error(res, "failed to build gRPC metadata");
            return;
        }
    }

    uint8_t *frame = NULL;
    size_t frame_len = 0;
    if (cwist_grpc_encode_message(payload, payload_len, 0, &frame, &frame_len) != 0) {
        grpc_set_internal_error(res, "failed to encode gRPC response");
        return;
    }
    cwist_error_t body_err = cwist_sstring_assign_len(res->body, (char *)frame, frame_len);
    cwist_free(frame);
    if (!cwist_error_is_ok(&body_err)) {
        cwist_error_dispose(&body_err);
        grpc_set_internal_error(res, "failed to store gRPC response");
        return;
    }
    cwist_error_dispose(&body_err);
}

/** @brief Build a buffered gRPC error response with an empty message.
 *
 * Convenience wrapper over cwist_grpc_set_response() with no payload.
 *
 * @param res Response object to fill.
 * @param status gRPC status code.
 * @param message Status message for the grpc-message header; may be NULL. */
void cwist_grpc_set_error(cwist_http_response *res, cwist_grpc_status_t status,
                          const char *message) {
    cwist_grpc_set_response(res, status, message, NULL, 0);
}

/** @brief Send one message on an open gRPC stream.
 *
 * Frames the payload (gzip-compressing it when the peer negotiated gzip and
 * deflation succeeds) and delivers it either to the transport-backed
 * write_frame hook or by appending to the buffered response body.  On any
 * failure the stream status and status message are set to describe the error.
 *
 * @param stream Open stream to send on; may be NULL.
 * @param payload Message bytes; may be NULL when @p payload_len is 0.
 * @param payload_len Message length in bytes.
 * @retval 0 Message accepted by the transport/buffer.
 * @retval -1 Encoding or write failure; stream->status is updated. */
int cwist_grpc_stream_send(cwist_grpc_stream *stream, const void *payload, size_t payload_len) {
    if (!stream) return -1;
    int use_gzip = 0;
    if (stream->session) {
        use_gzip = (((cwist_grpc_session *)stream->session)->resp_encoding == 1);
    } else if (stream->req) {
        use_gzip = grpc_client_accepts_gzip(stream->req);
    }

    uint8_t *frame = NULL;
    size_t frame_len = 0;
    if (use_gzip && payload_len > 0) {
        uint8_t *cbuf = NULL;
        size_t clen = 0;
        if (grpc_gzip_deflate(payload, payload_len, &cbuf, &clen) == 0) {
            int enc_rc = cwist_grpc_encode_message(cbuf, clen, 1, &frame, &frame_len);
            cwist_free(cbuf);
            if (enc_rc != 0) {
                stream->status = CWIST_GRPC_INTERNAL;
                stream->status_message = "failed to encode gRPC stream message";
                return -1;
            }
        } else {
            if (cwist_grpc_encode_message(payload, payload_len, 0, &frame, &frame_len) != 0) {
                stream->status = CWIST_GRPC_INTERNAL;
                stream->status_message = "failed to encode gRPC stream message";
                return -1;
            }
        }
    } else {
        if (cwist_grpc_encode_message(payload, payload_len, 0, &frame, &frame_len) != 0) {
            stream->status = CWIST_GRPC_INTERNAL;
            stream->status_message = "failed to encode gRPC stream message";
            return -1;
        }
    }
    if (stream->session) {
        /* Transport-backed stream: emit a DATA frame immediately. */
        if (!stream->write_frame ||
            stream->write_frame(stream->write_frame_ctx, frame, frame_len, 0) != 0) {
            cwist_free(frame);
            stream->status = CWIST_GRPC_UNAVAILABLE;
            stream->status_message = "failed to write gRPC DATA frame";
            return -1;
        }
        cwist_free(frame);
        return 0;
    }
    if (!stream->res || !stream->res->body) {
        cwist_free(frame);
        return -1;
    }
    if (stream->write_frame &&
        stream->write_frame(stream->write_frame_ctx, frame, frame_len, 0) != 0) {
        cwist_free(frame);
        stream->status = CWIST_GRPC_UNAVAILABLE;
        stream->status_message = "failed to write gRPC DATA frame";
        return -1;
    }
    cwist_error_t err = cwist_sstring_append_len(stream->res->body, (char *)frame, frame_len);
    cwist_free(frame);
    bool appended = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    if (!appended) {
        stream->status = CWIST_GRPC_INTERNAL;
        stream->status_message = "failed to append gRPC stream message";
        return -1;
    }
    return 0;
}

/** @brief Install a custom frame writer on a stream.
 *
 * Overrides where cwist_grpc_stream_send() delivers frames (and, for the
 * buffered path, cwist_grpc_stream_close() trailers are still used).  May be
 * NULL to clear the hook.
 *
 * @param stream Stream to configure; may be NULL (no-op).
 * @param write_frame Callback invoked with each framed message; may be NULL.
 * @param ctx Opaque pointer passed as the first callback argument. */
void cwist_grpc_stream_set_writer(cwist_grpc_stream *stream,
                                  int (*write_frame)(void *, const uint8_t *, size_t, int),
                                  void *ctx) {
    if (!stream) return;
    stream->write_frame = write_frame;
    stream->write_frame_ctx = ctx;
}

/** @brief Close a gRPC stream with a final status.
 *
 * Idempotent: a second call is a no-op.  Emits grpc-status/grpc-message
 * trailers through the transport session when present, otherwise adds them
 * as response headers on the buffered path.
 *
 * @param stream Stream to close; may be NULL (no-op).
 * @param status Final gRPC status.
 * @param message Final status message; may be NULL. */
void cwist_grpc_stream_close(cwist_grpc_stream *stream, cwist_grpc_status_t status,
                             const char *message) {
    if (!stream) return;
    if (stream->closed) return;
    stream->status = status;
    stream->status_message = message;
    stream->closed = 1;

    if (stream->session) {
        grpc_session_send_trailers(stream->session, status, message);
        return;
    }
    if (!stream->res) return;

    char status_buf[16];
    snprintf(status_buf, sizeof(status_buf), "%d", (int)status);
    cwist_http_header_add(&stream->res->headers, "grpc-status", status_buf);
    if (message) {
        char *encoded = cwist_grpc_status_message_encode(message);
        if (encoded) {
            cwist_http_header_add(&stream->res->headers, "grpc-message", encoded);
            cwist_free(encoded);
        }
    }
}

/** @brief Advertise a server-side retry pushback hint to the client.
 *
 * Records the hint on the stream; on the buffered path it is also emitted as
 * the grpc-retry-pushback-ms header for the HTTP/2 layer to move into the
 * trailers.
 *
 * @param stream Stream to annotate; may be NULL (no-op).
 * @param ms Retry delay hint in milliseconds. */
void cwist_grpc_stream_set_retry_pushback(cwist_grpc_stream *stream, int32_t ms) {
    if (!stream) return;
    cwist_grpc_session *session = stream->session;
    /* The transport reads these when it sends the trailers itself. */
    if (session) pthread_mutex_lock(&session->wmu);
    stream->retry_pushback_ms = ms;
    stream->retry_pushback_set = 1;
    if (session) pthread_mutex_unlock(&session->wmu);
    if (!session && stream->res) {
        /* Buffered path: the HTTP/2 layer moves this header into the
         * trailers (Trailers-Only on error). */
        char buf[20];
        snprintf(buf, sizeof(buf), "%d", (int)ms);
        cwist_http_header_add(&stream->res->headers, "grpc-retry-pushback-ms", buf);
    }
}

/** @brief Look up the ServingStatus for a service in the health registry.
 *
 * Caller must hold reg->mu.  Empty/NULL service names the whole server.
 *
 * @retval 1 SERVING.
 * @retval 2 NOT_SERVING.
 * @retval 3 SERVICE_UNKNOWN (only when a concrete service name is given and
 *         no status was ever recorded for it). */
static int grpc_health_status_locked(const cwist_grpc_health_registry *reg, const char *service) {
    for (const cwist_grpc_health_state *it = reg->states; it; it = it->next)
        if (it->service && strcmp(it->service, service ? service : "") == 0)
            return it->serving ? 1 : 2;
    return service && *service ? 3 : 1; /* SERVICE_UNKNOWN, or overall SERVING */
}

/** @brief Extract the HealthCheckRequest service field as an owned string.
 *
 * Parses the full protobuf message so malformed payloads are rejected rather
 * than treated as an empty service name.
 *
 * @param message Decoded HealthCheckRequest protobuf message.
 * @param out_service Set to a newly allocated NUL-terminated copy of field 1,
 *        or NULL when field 1 is absent. Caller frees with cwist_free().
 * @retval 0 Valid request decoded.
 * @retval -1 Malformed protobuf payload.
 * @retval -2 Allocation failure. */
static int grpc_health_service_copy(const cwist_grpc_message *message, char **out_service) {
    *out_service = NULL;
    cwist_pb_reader reader;
    cwist_pb_reader_init(&reader, message->data, message->len);
    cwist_pb_field field;
    const uint8_t *svc_bytes = NULL;
    size_t svc_len = 0;
    int has_svc = 0;
    int rc;
    while ((rc = cwist_pb_read_field(&reader, &field)) > 0) {
        if (field.number == 1) {
            if (field.wire_type != CWIST_PB_LEN) return -1;
            if (field.len > 0 && memchr(field.bytes, '\0', field.len) != NULL) return -1;
            svc_bytes = field.bytes;
            svc_len = field.len;
            has_svc = 1;
        }
    }
    if (rc < 0) return -1;
    if (!has_svc) return 0;
    char *owned = cwist_alloc(svc_len + 1);
    if (!owned) return -2;
    if (svc_len) memcpy(owned, svc_bytes, svc_len);
    owned[svc_len] = '\0';
    *out_service = owned;
    return 0;
}

/** @brief Resolve and encode a HealthCheckResponse for a Check request.
 *
 * A service name with no recorded status fails the call with NOT_FOUND, as
 * grpc.health.v1 specifies for Check.
 *
 * @param res Response to fill.
 * @param reg Shared health registry.
 * @param message Decoded HealthCheckRequest; the service field selects the
 *        entry to report on. */
static void grpc_health_reply(cwist_http_response *res, cwist_grpc_health_registry *reg,
                              const cwist_grpc_message *message) {
    char *service = NULL;
    int copy_rc = grpc_health_service_copy(message, &service);
    if (copy_rc == -1) {
        cwist_grpc_set_error(res, CWIST_GRPC_INVALID_ARGUMENT, "malformed health check request");
        return;
    }
    if (copy_rc != 0) {
        cwist_grpc_set_error(res, CWIST_GRPC_INTERNAL, "health request allocation failed");
        return;
    }
    pthread_mutex_lock(&reg->mu);
    int status = grpc_health_status_locked(reg, service);
    pthread_mutex_unlock(&reg->mu);
    if (status == 3) {
        /* grpc.health.v1: Check fails with NOT_FOUND for an unknown service.
         * SERVICE_UNKNOWN is a Watch-only status. */
        cwist_grpc_set_error(res, CWIST_GRPC_NOT_FOUND, "unknown service");
        cwist_free(service);
        return;
    }
    cwist_pb_writer writer;
    cwist_pb_writer_init(&writer);
    if (cwist_pb_write_uint64_field(&writer, 1, (uint64_t)status) != 0)
        cwist_grpc_set_error(res, CWIST_GRPC_INTERNAL, "health encoding failed");
    else
        cwist_grpc_set_response(res, CWIST_GRPC_OK, NULL, writer.data, writer.len);
    cwist_pb_writer_free(&writer);
    cwist_free(service);
}

/** @brief Unary handler for grpc.health.v1 Health/Check.
 *
 * Thin adapter over grpc_health_reply(); @p ctx is the shared health registry.
 *
 * @param req Unused.
 * @param res Response to fill.
 * @param message Decoded HealthCheckRequest.
 * @param ctx cwist_grpc_health_registry route user context. */
static void grpc_health_check(cwist_http_request *req, cwist_http_response *res,
                              const cwist_grpc_message *message, void *ctx) {
    (void)req;
    grpc_health_reply(res, ctx, message);
}

/** @brief Encode and send the current health status as a stream message.
 *
 * Resolves the status under the registry lock, writes a HealthCheckResponse,
 * and sends it on @p stream.  On failure the stream status is set to INTERNAL
 * with a "health encoding failed" message.
 *
 * @retval 0 Status message sent.
 * @retval -1 Encoding or send failure; stream->status updated. */
static int grpc_health_send_status(cwist_grpc_stream *stream, cwist_grpc_health_registry *reg,
                                   const char *service) {
    pthread_mutex_lock(&reg->mu);
    int status = grpc_health_status_locked(reg, service);
    pthread_mutex_unlock(&reg->mu);
    cwist_pb_writer writer;
    cwist_pb_writer_init(&writer);
    int rc = cwist_pb_write_uint64_field(&writer, 1, (uint64_t)status);
    if (rc == 0) rc = cwist_grpc_stream_send(stream, writer.data, writer.len);
    cwist_pb_writer_free(&writer);
    if (rc != 0 && stream->status == CWIST_GRPC_OK) {
        stream->status = CWIST_GRPC_INTERNAL;
        stream->status_message = "health encoding failed";
    }
    return rc;
}

/** @brief Streaming handler for grpc.health.v1 Health/Watch.
 *
 * Sends the current status immediately, then on the transport path waits for
 * registry generation changes and re-sends the status on each change, until
 * the stream is cancelled or its deadline expires.  The buffered path
 * delivers a single snapshot.
 *
 * @param stream Open Watch stream; @p ctx is the shared health registry. */
static void grpc_health_watch(cwist_grpc_stream *stream, void *ctx) {
    cwist_grpc_health_registry *reg = ctx;
    char *service = NULL;
    int copy_rc = 0;
    if (stream->session) {
        /* Transport path: the HealthCheckRequest arrives as the first
         * (and only) message; the client then half-closes. */
        cwist_grpc_message msg;
        int rc = cwist_grpc_stream_recv(stream, &msg);
        if (rc < 0) return; /* cancelled before the request arrived */
        if (rc == 0) {
            stream->status = CWIST_GRPC_INVALID_ARGUMENT;
            stream->status_message = "missing health check request";
            return;
        }
        copy_rc = grpc_health_service_copy(&msg, &service);
    } else {
        cwist_grpc_message empty = {0, NULL, 0};
        const cwist_grpc_message *message = stream->message_count ? &stream->messages[0] : &empty;
        copy_rc = grpc_health_service_copy(message, &service);
    }
    if (copy_rc == -1) {
        stream->status = CWIST_GRPC_INVALID_ARGUMENT;
        stream->status_message = "malformed health check request";
        goto out;
    }
    if (copy_rc != 0) {
        stream->status = CWIST_GRPC_INTERNAL;
        stream->status_message = "health request allocation failed";
        goto out;
    }

    /* Send the current status immediately, as the protocol requires. */
    if (grpc_health_send_status(stream, reg, service) != 0) goto out;
    if (!stream->session) goto out; /* buffered dispatch: single snapshot */

    atomic_fetch_add(&reg->watchers, 1);
    for (;;) {
        int changed = 0;
        pthread_mutex_lock(&reg->mu);
        uint64_t gen = reg->generation;
        while (reg->generation == gen && !reg->shutdown && !cwist_grpc_stream_cancelled(stream) &&
               cwist_grpc_stream_deadline_remaining_ms(stream) > 0) {
            /* Poll cancellation/deadline on a short tick; status changes
             * wake us immediately through the registry condvar. */
            struct timespec ts;
            clock_gettime(cwist_cond_clockid(), &ts);
            ts.tv_nsec += 100000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&reg->cond, &reg->mu, &ts);
        }
        changed = reg->generation != gen;
        int shutdown = reg->shutdown;
        pthread_mutex_unlock(&reg->mu);
        if (shutdown) {
            stream->status = CWIST_GRPC_UNAVAILABLE;
            stream->status_message = "health service unregistered";
            break;
        }
        if (!changed) break; /* cancelled or deadline expired */
        if (grpc_health_send_status(stream, reg, service) != 0) break;
    }
    atomic_fetch_sub(&reg->watchers, 1);
out:
    cwist_free(service);
}

/** @brief Register the built-in grpc.health.v1.Health service on an app.
 *
 * Installs the Check (unary) and Watch (streaming) routes backed by a single
 * newly allocated health registry.  On failure the registry is freed and no
 * routes remain half-installed.
 *
 * @param app Application to register on; may be NULL.
 * @retval 0 Both routes registered.
 * @retval -1 NULL app, allocation failure, or route registration failure. */
int cwist_app_grpc_health(cwist_app *app) {
    if (!app) return -1;
    static const char check_path_lit[] = "/grpc.health.v1.Health/Check";
    static const char watch_path_lit[] = "/grpc.health.v1.Health/Watch";

    cwist_grpc_health_registry *reg = cwist_alloc(sizeof(*reg));
    cwist_grpc_route *check_route = (cwist_grpc_route *)cwist_alloc(sizeof(*check_route));
    cwist_grpc_route *watch_route = (cwist_grpc_route *)cwist_alloc(sizeof(*watch_route));
    char *check_path = cwist_strdup(check_path_lit);
    char *watch_path = cwist_strdup(watch_path_lit);
    if (!reg || !check_route || !watch_route || !check_path || !watch_path) {
        cwist_free(reg);
        cwist_free(check_route);
        cwist_free(watch_route);
        cwist_free(check_path);
        cwist_free(watch_path);
        return -1;
    }
    cwist_gc_scope_disown(reg);
    memset(reg, 0, sizeof(*reg));
    pthread_mutex_init(&reg->mu, NULL);
    cwist_cond_init_clock(&reg->cond);
    atomic_store(&reg->watchers, 0);
    atomic_store(&reg->refs, 1); /* dropped below; each route adds its own */

    memset(check_route, 0, sizeof(*check_route));
    check_route->path = check_path;
    check_route->streaming = 0;
    check_route->builtin = 1;
    check_route->handler = grpc_health_check;
    check_route->user_ctx = reg;
    atomic_store(&check_route->refs, 1);

    memset(watch_route, 0, sizeof(*watch_route));
    watch_route->path = watch_path;
    watch_route->streaming = 1;
    watch_route->builtin = 2;
    watch_route->stream_handler = grpc_health_watch;
    watch_route->user_ctx = reg;
    atomic_store(&watch_route->refs, 1);

    int rc = -1;
    pthread_rwlock_wrlock(&grpc_routes_lock);
    if (!grpc_find_route(app, check_path_lit) && !grpc_find_route(app, watch_path_lit)) {
        if (cwist_app_post_checked(app, check_path, grpc_dispatch_unary) &&
            cwist_app_post_checked(app, watch_path, grpc_dispatch_stream)) {
            atomic_fetch_add(&reg->refs, 2);
            cwist_gc_scope_disown(check_route);
            cwist_gc_scope_disown(check_path);
            cwist_gc_scope_disown(watch_route);
            cwist_gc_scope_disown(watch_path);
            check_route->next = (cwist_grpc_route *)app->grpc_routes;
            watch_route->next = check_route;
            app->grpc_routes = watch_route;
            check_route = NULL;
            watch_route = NULL;
            check_path = NULL;
            watch_path = NULL;
            rc = 0;
        }
    }
    pthread_rwlock_unlock(&grpc_routes_lock);

    cwist_free(check_route);
    cwist_free(watch_route);
    cwist_free(check_path);
    cwist_free(watch_path);
    grpc_health_registry_unref(reg);
    return rc;
}

/** @brief Set or update the serving status of a named service.
 *
 * Records the status in the health registry and wakes all active Watch
 * streams.  Thread-safe; takes the registry lock internally.
 *
 * @param app App whose health service was registered with
 *        cwist_app_grpc_health().
 * @param service Service name to update.
 * @param serving Non-zero for SERVING, zero for NOT_SERVING.
 * @retval 0 Status recorded.
 * @retval -1 No health service registered, NULL arguments, or allocation
 *         failure. */
static int grpc_health_registry_set_status(cwist_grpc_health_registry *reg, const char *service,
                                           int serving);

int cwist_app_grpc_health_set_status(cwist_app *app, const char *service, int serving) {
    if (!app || !service) return -1;
    grpc_route_view view;
    cwist_grpc_route *route = grpc_route_acquire(app, "/grpc.health.v1.Health/Check", &view);
    if (!route) return -1;
    int rc =
        view.builtin == 1 ? grpc_health_registry_set_status(view.user_ctx, service, serving) : -1;
    grpc_route_release(route);
    return rc;
}

static int grpc_health_registry_set_status(cwist_grpc_health_registry *reg, const char *service,
                                           int serving) {
    pthread_mutex_lock(&reg->mu);
    for (cwist_grpc_health_state *it = reg->states; it; it = it->next)
        if (it->service && strcmp(it->service, service) == 0) {
            it->serving = !!serving;
            reg->generation++;
            pthread_cond_broadcast(&reg->cond);
            pthread_mutex_unlock(&reg->mu);
            return 0;
        }
    cwist_grpc_health_state *item = cwist_alloc(sizeof(*item));
    if (!item) {
        pthread_mutex_unlock(&reg->mu);
        return -1;
    }
    item->service = cwist_alloc(strlen(service) + 1);
    if (!item->service) {
        pthread_mutex_unlock(&reg->mu);
        cwist_free(item);
        return -1;
    }
    cwist_gc_scope_disown(item);
    cwist_gc_scope_disown(item->service);
    strcpy(item->service, service);
    item->serving = !!serving;
    item->next = reg->states;
    reg->states = item;
    reg->generation++;
    pthread_cond_broadcast(&reg->cond);
    pthread_mutex_unlock(&reg->mu);
    return 0;
}

/** @brief Count currently active Health/Watch streams.
 *
 * @param app App whose health service was registered.
 * @return Number of active watchers (atomic snapshot).
 * @retval -1 No health Watch route registered on @p app. */
int cwist_app_grpc_health_watchers(cwist_app *app) {
    if (!app) return -1;
    grpc_route_view view;
    cwist_grpc_route *route = grpc_route_acquire(app, "/grpc.health.v1.Health/Watch", &view);
    if (!route) return -1;
    int watchers = -1;
    if (view.builtin == 2) {
        cwist_grpc_health_registry *reg = view.user_ctx;
        watchers = atomic_load(&reg->watchers);
    }
    grpc_route_release(route);
    return watchers;
}

/** @brief Append one service entry to a ServerReflectionResponse writer.
 *
 * Builds the nested ServiceResponse/ServiceResponse.name structure (field 6)
 * for @p service.
 *
 * @retval 0 Entry appended.
 * @retval -1 Protobuf writer failure. */
static int grpc_reflection_append_service(cwist_pb_writer *response, const char *service) {
    cwist_pb_writer item, list;
    cwist_pb_writer_init(&item);
    cwist_pb_writer_init(&list);
    int rc = cwist_pb_write_string_field(&item, 1, service) ||
             cwist_pb_write_bytes_field(&list, 1, item.data, item.len) ||
             cwist_pb_write_bytes_field(response, 6, list.data, list.len);
    cwist_pb_writer_free(&item);
    cwist_pb_writer_free(&list);
    return rc ? -1 : 0;
}

/** @brief Streaming handler for ServerReflectionInfo (list_services).
 *
 * Walks the app's registered gRPC routes, derives each service name from its
 * "/service/method" path, and streams a single ServerReflectionResponse
 * listing them.  On allocation/encoding failure the stream status is set
 * accordingly and nothing further is sent.
 *
 * @param stream Open reflection stream.
 * @param ctx Unused. */
static void grpc_reflection_info(cwist_grpc_stream *stream, void *ctx) {
    (void)ctx;
    cwist_pb_writer response;
    cwist_pb_writer_init(&response);
    pthread_rwlock_rdlock(&grpc_routes_lock);
    cwist_grpc_route *route = (cwist_grpc_route *)stream->req->app->grpc_routes;
    for (; route; route = route->next) {
        if (!route->path || route->path[0] != '/') continue;
        const char *slash = strrchr(route->path + 1, '/');
        if (!slash) continue;
        size_t len = (size_t)(slash - route->path - 1);
        cwist_scratch_t service_s CWIST_SCRATCH_DEFER = {0};
        char *service = cwist_scratch_alloc(&service_s, len + 1);
        if (!service) {
            stream->status = CWIST_GRPC_RESOURCE_EXHAUSTED;
            break;
        }
        memcpy(service, route->path + 1, len);
        service[len] = '\0';
        if (grpc_reflection_append_service(&response, service) != 0)
            stream->status = CWIST_GRPC_INTERNAL;
        if (stream->status != CWIST_GRPC_OK) break;
    }
    pthread_rwlock_unlock(&grpc_routes_lock);
    if (stream->status == CWIST_GRPC_OK)
        cwist_grpc_stream_send(stream, response.data, response.len);
    cwist_pb_writer_free(&response);
}

/** @brief Register the built-in gRPC server reflection service on an app.
 *
 * Installs the streaming ServerReflectionInfo route.
 *
 * @param app Application to register on.
 * @retval 0 Route registered.
 * @retval -1 Route registration failed. */
int cwist_app_grpc_reflection(cwist_app *app) {
    return grpc_register_route(app, "grpc.reflection.v1alpha.ServerReflection",
                               "ServerReflectionInfo", 1, NULL, grpc_reflection_info, NULL, 3);
}

/** @brief Register a gRPC route and its HTTP POST dispatch handler.
 *
 * Builds the "/service/method" path, replaces an existing route with the same
 * path in place, or prepends a new route and posts it to the app's route
 * table.  Route memory is owned by the app and released by
 * cwist_grpc_routes_destroy().
 *
 * @param app Application to register on.
 * @param service gRPC service name, e.g. "grpc.health.v1.Health".
 * @param method gRPC method name.
 * @param streaming Non-zero for a streaming (client-streaming) handler.
 * @param unary_handler Handler for unary routes; NULL for streaming routes.
 * @param stream_handler Handler for streaming routes; NULL for unary routes.
 * @param user_ctx Opaque pointer passed to the handler.
 * @param builtin 0 for application methods; 1/2 health Check/Watch (user_ctx
 *        is the shared registry, which the route then references); 3
 *        reflection.
 * @param release Optional hook for @p user_ctx of an application method:
 *        runs when the method is unregistered or replaced, when the app's
 *        routes are destroyed, or before returning when this call fails.
 * @retval 0 Route registered or replaced.
 * @retval -1 NULL/empty arguments, allocation failure, or an attempt to
 *         replace a route of a different kind (e.g. a built-in). */
static int grpc_register_route_internal(cwist_app *app, const char *service, const char *method,
                                        int streaming, cwist_grpc_unary_handler_func unary_handler,
                                        cwist_grpc_stream_handler_func stream_handler,
                                        void *user_ctx, int builtin,
                                        cwist_grpc_release_func release, cwist_grpc_route *owner) {
    /* The context this call hands over is released on failure, unless the
     * registered method already owns that same context (see below). */
    int release_new = release != NULL;
    cwist_grpc_route *replaced = NULL;
    char *path = NULL;
    int rc = -1;
    if (!app || !service || !method) goto done;
    if ((!streaming && !unary_handler) || (streaming && !stream_handler)) goto done;
    size_t service_len = strlen(service);
    size_t method_len = strlen(method);
    if (service_len == 0 || method_len == 0) goto done;

    size_t path_len = service_len + method_len + 3;
    path = (char *)cwist_alloc(path_len);
    if (!path) goto done;
    snprintf(path, path_len, "/%s/%s", service, method);

    cwist_handler_func dispatch = streaming ? grpc_dispatch_stream : grpc_dispatch_unary;
    pthread_rwlock_wrlock(&grpc_routes_lock);
    cwist_grpc_route *existing = grpc_find_route(app, path);
    int same_ctx = existing && !existing->builtin && user_ctx && existing->user_ctx == user_ctx;
    if (existing && existing->release && same_ctx) release_new = 0;
    /* A built-in owns its context; it must be unregistered, not overwritten. */
    if (existing && existing->builtin != builtin) goto out;
    if (existing && existing->owner == owner &&
        ((!existing->release && !existing->owner) || same_ctx)) {
        if (!cwist_app_post_checked(app, path, dispatch)) goto out;
        /* Nothing to release, or the same context again: rewrite in place.
         * Calls in flight pin this route, so a release hook set here still
         * waits for them. */
        existing->streaming = streaming;
        existing->handler = unary_handler;
        existing->stream_handler = stream_handler;
        existing->user_ctx = user_ctx;
        if (release) existing->release = release;
        rc = 0;
        goto out;
    }

    cwist_grpc_route *route = (cwist_grpc_route *)cwist_alloc(sizeof(*route));
    if (!route) goto out;
    memset(route, 0, sizeof(*route));
    route->path = path;
    route->streaming = streaming;
    route->builtin = builtin;
    route->handler = unary_handler;
    route->stream_handler = stream_handler;
    route->user_ctx = user_ctx;
    route->release = release;
    route->owner = owner;
    atomic_store(&route->refs, 1);
    if (!cwist_app_post_checked(app, path, dispatch)) {
        cwist_free(route);
        goto out;
    }
    if (builtin == 1 || builtin == 2) {
        cwist_grpc_health_registry *reg = user_ctx;
        atomic_fetch_add(&reg->refs, 1);
    }
    if (owner) atomic_fetch_add(&owner->refs, 1);
    /* The method owned a different context: the old route leaves the table
     * and its release hook runs once the calls that pinned it are done. */
    if (existing) replaced = grpc_unlink_route_locked(app, path);
    cwist_gc_scope_disown(route);
    cwist_gc_scope_disown(path);
    route->next = (cwist_grpc_route *)app->grpc_routes;
    app->grpc_routes = route;
    path = NULL; /* owned by the route */
    rc = 0;
out:
    pthread_rwlock_unlock(&grpc_routes_lock);
done:
    cwist_free(path);
    grpc_route_release(replaced);
    if (rc != 0 && release_new) release(user_ctx);
    return rc;
}

static int grpc_register_route_ex(cwist_app *app, const char *service, const char *method,
                                  int streaming, cwist_grpc_unary_handler_func unary_handler,
                                  cwist_grpc_stream_handler_func stream_handler, void *user_ctx,
                                  int builtin, cwist_grpc_release_func release) {
    return grpc_register_route_internal(app, service, method, streaming, unary_handler,
                                        stream_handler, user_ctx, builtin, release, NULL);
}

static int grpc_register_route(cwist_app *app, const char *service, const char *method,
                               int streaming, cwist_grpc_unary_handler_func unary_handler,
                               cwist_grpc_stream_handler_func stream_handler, void *user_ctx,
                               int builtin) {
    return grpc_register_route_ex(app, service, method, streaming, unary_handler, stream_handler,
                                  user_ctx, builtin, NULL);
}

/** @brief Register a unary gRPC method on an app.
 *
 * @param app Application to register on.
 * @param service gRPC service name.
 * @param method Method name.
 * @param handler Unary handler invoked per request.
 * @param user_ctx Opaque pointer passed to @p handler.
 * @retval 0 Registered.
 * @retval -1 See grpc_register_route(). */
int cwist_app_grpc_unary(cwist_app *app, const char *service, const char *method,
                         cwist_grpc_unary_handler_func handler, void *user_ctx) {
    return grpc_register_route(app, service, method, 0, handler, NULL, user_ctx, 0);
}

int cwist_app_grpc_unary_ex(cwist_app *app, const char *service, const char *method,
                            cwist_grpc_unary_handler_func handler, void *user_ctx,
                            cwist_grpc_release_func release) {
    return grpc_register_route_ex(app, service, method, 0, handler, NULL, user_ctx, 0, release);
}

/** @brief Register a client-streaming gRPC method on an app.
 *
 * @param app Application to register on.
 * @param service gRPC service name.
 * @param method Method name.
 * @param handler Streaming handler invoked once per call with the stream.
 * @param user_ctx Opaque pointer passed to @p handler.
 * @retval 0 Registered.
 * @retval -1 See grpc_register_route(). */
int cwist_app_grpc_stream(cwist_app *app, const char *service, const char *method,
                          cwist_grpc_stream_handler_func handler, void *user_ctx) {
    return grpc_register_route(app, service, method, 1, NULL, handler, user_ctx, 0);
}

int cwist_app_grpc_stream_ex(cwist_app *app, const char *service, const char *method,
                             cwist_grpc_stream_handler_func handler, void *user_ctx,
                             cwist_grpc_release_func release) {
    return grpc_register_route_ex(app, service, method, 1, NULL, handler, user_ctx, 0, release);
}

/** @brief Free all gRPC routes and per-route resources on an app.
 *
 * Also tears down the health registry owned by the built-in health Check
 * route (states, mutex, condvar).  Leaves app->grpc_routes NULL.
 *
 * @param app App to clean up; may be NULL (no-op). */
void cwist_grpc_routes_destroy(cwist_app *app) {
    if (!app) return;
    pthread_rwlock_wrlock(&grpc_routes_lock);
    cwist_grpc_route *route = (cwist_grpc_route *)app->grpc_routes;
    app->grpc_routes = NULL;
    pthread_rwlock_unlock(&grpc_routes_lock);
    for (cwist_grpc_route *r = route; r; r = r->next) {
        if (r->builtin == 1 || r->builtin == 2) {
            cwist_grpc_health_registry *reg = r->user_ctx;
            pthread_mutex_lock(&reg->mu);
            reg->shutdown = 1;
            pthread_cond_broadcast(&reg->cond);
            pthread_mutex_unlock(&reg->mu);
        }
    }
    while (route) {
        cwist_grpc_route *next = route->next;
        grpc_route_release(route);
        route = next;
    }
}

int cwist_app_grpc_unregister(cwist_app *app, const char *service, const char *method,
                              cwist_grpc_release_func release) {
    if (!app || !service || !method || !service[0] || !method[0]) return -1;
    size_t path_len = strlen(service) + strlen(method) + 3;
    char *path CWIST_DEFER_FREE = (char *)cwist_alloc(path_len);
    if (!path) return -1;
    snprintf(path, path_len, "/%s/%s", service, method);

    pthread_rwlock_wrlock(&grpc_routes_lock);
    cwist_grpc_route *route = grpc_unlink_route_locked(app, path);
    cwist_grpc_route *sibling = NULL;
    if (route && (route->builtin == 1 || route->builtin == 2)) {
        /* Check and Watch share one registry: the health service goes as a unit. */
        sibling =
            grpc_unlink_route_locked(app, route->builtin == 1 ? "/grpc.health.v1.Health/Watch"
                                                              : "/grpc.health.v1.Health/Check");
        cwist_grpc_health_registry *reg = route->user_ctx;
        pthread_mutex_lock(&reg->mu);
        reg->shutdown = 1;
        pthread_cond_broadcast(&reg->cond);
        pthread_mutex_unlock(&reg->mu);
    } else if (route && !route->builtin && release) {
        /* Replaces a hook given at registration: exactly one of them runs. */
        route->release = release;
    }
    pthread_rwlock_unlock(&grpc_routes_lock);
    if (!route) return -1;
    grpc_route_release(sibling);
    grpc_route_release(route);
    return 0;
}

/** @brief Copy all gRPC routes (and built-in service state) to another app.
 *
 * Re-registers every route from @p src on @p dst.  The built-in health
 * service is re-created on @p dst with its recorded statuses, and the
 * reflection service is re-registered.  Routes already present on @p dst
 * with the same path are replaced by grpc_register_route().
 *
 * @retval 0 All routes cloned.
 * @retval -1 NULL argument, allocation failure, malformed route path, or a
 *         registration failure part-way through (dst may hold partial state). */
typedef struct grpc_health_snap {
    char *service;
    int serving;
} grpc_health_snap;

typedef struct grpc_route_snap {
    int builtin;
    int streaming;
    char *path;
    cwist_grpc_unary_handler_func handler;
    cwist_grpc_stream_handler_func stream_handler;
    void *user_ctx;
    cwist_grpc_route *owner;
    grpc_health_snap *health_states;
    size_t health_count;
} grpc_route_snap;

static void grpc_route_snaps_free(grpc_route_snap *snaps, size_t count) {
    if (!snaps) return;
    for (size_t i = 0; i < count; i++) {
        cwist_free(snaps[i].path);
        if (snaps[i].owner) grpc_route_release(snaps[i].owner);
        if (snaps[i].health_states) {
            for (size_t j = 0; j < snaps[i].health_count; j++) {
                cwist_free(snaps[i].health_states[j].service);
            }
            cwist_free(snaps[i].health_states);
        }
    }
    cwist_free(snaps);
}

int cwist_grpc_routes_clone(cwist_app *dst, const cwist_app *src) {
    if (!dst || !src) return -1;

    /* Snapshot src routes and health states under grpc_routes_lock and each
     * reg->mu, then release all locks before registering onto dst (registration
     * takes grpc_routes_lock exclusively). */
    grpc_route_snap *snaps = NULL;
    size_t count = 0;
    int snap_ok = 1;

    pthread_rwlock_rdlock(&grpc_routes_lock);
    for (const cwist_grpc_route *r = (const cwist_grpc_route *)src->grpc_routes; r; r = r->next)
        count++;
    if (count > 0) {
        snaps = (grpc_route_snap *)cwist_alloc(count * sizeof(*snaps));
        if (!snaps) {
            snap_ok = 0;
        } else {
            memset(snaps, 0, count * sizeof(*snaps));
            size_t idx = 0;
            for (const cwist_grpc_route *r = (const cwist_grpc_route *)src->grpc_routes;
                 r && snap_ok; r = r->next, idx++) {
                snaps[idx].builtin = r->builtin;
                snaps[idx].streaming = r->streaming;
                snaps[idx].handler = r->handler;
                snaps[idx].stream_handler = r->stream_handler;
                snaps[idx].user_ctx = r->user_ctx;
                if (r->builtin == 1) {
                    cwist_grpc_health_registry *reg = (cwist_grpc_health_registry *)r->user_ctx;
                    pthread_mutex_lock(&reg->mu);
                    size_t hcount = 0;
                    for (const cwist_grpc_health_state *it = reg->states; it; it = it->next) {
                        if (it->service) hcount++;
                    }
                    if (hcount > 0) {
                        snaps[idx].health_states =
                            (grpc_health_snap *)cwist_alloc(hcount * sizeof(grpc_health_snap));
                        if (!snaps[idx].health_states) {
                            snap_ok = 0;
                        } else {
                            memset(snaps[idx].health_states, 0, hcount * sizeof(grpc_health_snap));
                            size_t hi = 0;
                            for (const cwist_grpc_health_state *it = reg->states; it && snap_ok;
                                 it = it->next) {
                                if (!it->service) continue;
                                snaps[idx].health_states[hi].service = cwist_strdup(it->service);
                                if (!snaps[idx].health_states[hi].service) {
                                    snap_ok = 0;
                                } else {
                                    snaps[idx].health_states[hi].serving = it->serving;
                                    hi++;
                                }
                            }
                            snaps[idx].health_count = hi;
                        }
                    }
                    pthread_mutex_unlock(&reg->mu);
                } else if (r->builtin == 0) {
                    if (!r->path) {
                        snap_ok = 0;
                    } else {
                        snaps[idx].path = cwist_strdup(r->path);
                        if (!snaps[idx].path) {
                            snap_ok = 0;
                        } else {
                            cwist_grpc_route *owner = r->owner ? r->owner : (cwist_grpc_route *)r;
                            atomic_fetch_add(&owner->refs, 1);
                            snaps[idx].owner = owner;
                        }
                    }
                }
            }
        }
    }
    pthread_rwlock_unlock(&grpc_routes_lock);

    if (!snap_ok) {
        grpc_route_snaps_free(snaps, count);
        return -1;
    }

    int ret = 0;
    for (size_t i = 0; i < count; i++) {
        const grpc_route_snap *s = &snaps[i];
        if (s->builtin == 1) {
            if (cwist_app_grpc_health(dst) != 0) {
                ret = -1;
                break;
            }
            for (size_t j = 0; j < s->health_count; j++) {
                if (cwist_app_grpc_health_set_status(dst, s->health_states[j].service,
                                                     s->health_states[j].serving) != 0) {
                    ret = -1;
                    break;
                }
            }
            if (ret != 0) break;
            continue;
        }
        if (s->builtin == 2) continue;
        if (s->builtin == 3) {
            if (cwist_app_grpc_reflection(dst) != 0) {
                ret = -1;
                break;
            }
            continue;
        }
        const char *path = s->path;
        if (!path || path[0] != '/') {
            ret = -1;
            break;
        }
        const char *method_sep = strrchr(path + 1, '/');
        if (!method_sep || method_sep == path + 1 || method_sep[1] == '\0') {
            ret = -1;
            break;
        }

        size_t service_len = (size_t)(method_sep - (path + 1));
        char *service = (char *)cwist_alloc(service_len + 1);
        if (!service) {
            ret = -1;
            break;
        }
        memcpy(service, path + 1, service_len);
        service[service_len] = '\0';

        int rc = grpc_register_route_internal(dst, service, method_sep + 1, s->streaming,
                                              s->streaming ? NULL : s->handler,
                                              s->streaming ? s->stream_handler : NULL, s->user_ctx,
                                              0, NULL, s->owner);
        cwist_free(service);
        if (rc != 0) {
            ret = -1;
            break;
        }
    }

    grpc_route_snaps_free(snaps, count);
    return ret;
}

/* ------------------------------------------------------------------ */
/* Incremental HTTP/2 streaming session engine                         */
/* ------------------------------------------------------------------ */

typedef struct cwist_grpc_h2_conn_ctx {
    cwist_app *app;
    pthread_mutex_t mu;             /* sessions list + refs */
    int refs;                       /* connection + one per session */
    cwist_grpc_session *sessions;
} cwist_grpc_h2_conn_ctx;

/** @brief Drop one reference on a connection context, freeing it at zero.
 *
 * Thread-safe; destroys the mutex and frees the context on the last release.
 *
 * @param ctx Context to release; must be non-NULL. */
static void grpc_conn_ctx_release(cwist_grpc_h2_conn_ctx *ctx) {
    int last;
    pthread_mutex_lock(&ctx->mu);
    last = (--ctx->refs == 0);
    pthread_mutex_unlock(&ctx->mu);
    if (last) {
        pthread_mutex_destroy(&ctx->mu);
        cwist_free(ctx);
    }
}

/** @brief Drop one reference on a streaming session, freeing it at zero.
 *
 * Removes the session from its connection's session list, releases the
 * connection context, and frees the decoder, queued messages, receive buffer,
 * embedded request, and locks.  Thread-safe via the session's atomic refcount.
 *
 * @param session Session to release; must be non-NULL. */
static void grpc_session_release(cwist_grpc_session *session) {
    if (atomic_fetch_sub(&session->refs, 1) != 1) return;
    cwist_grpc_h2_conn_ctx *ctx = session->conn_ctx;
    pthread_mutex_lock(&ctx->mu);
    cwist_grpc_session **pp = &ctx->sessions;
    while (*pp && *pp != session) pp = &(*pp)->next;
    if (*pp) *pp = session->next;
    pthread_mutex_unlock(&ctx->mu);
    grpc_conn_ctx_release(ctx);

    cwist_grpc_decoder_destroy(&session->decoder);
    while (session->qhead) {
        grpc_qnode *next = session->qhead->next;
        cwist_free(session->qhead->data);
        cwist_free(session->qhead);
        session->qhead = next;
    }
    cwist_free(session->recv_buf);
    if (session->stream.req) cwist_http_request_destroy(session->stream.req);
    pthread_mutex_destroy(&session->mu);
    pthread_cond_destroy(&session->cond);
    pthread_mutex_destroy(&session->wmu);
    cwist_free(session);
}

/* Inbound queue bounds for a streaming call (#1503). HTTP/2 flow control
 * gives no back-pressure here (the window is refunded as DATA arrives), so
 * a client could otherwise queue messages, gzip-inflated ones included,
 * faster than the handler reads them until the server runs out of memory.
 * One message is always accepted into an empty queue (its size is bounded
 * by the decoder and inflate limits); past that the decoded bytes waiting
 * are capped by CWIST_GRPC_STREAM_QUEUE_BYTES (default 16 MiB) and the
 * message count by GRPC_SESSION_QUEUE_MAX_MSGS, and the call fails with
 * RESOURCE_EXHAUSTED. */
#define GRPC_SESSION_QUEUE_BYTES_DEFAULT ((size_t)16u * 1024u * 1024u)

static size_t grpc_session_queue_limit(void) {
    static _Atomic long long cached = -1;
    long long v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        v = (long long)GRPC_SESSION_QUEUE_BYTES_DEFAULT;
        const char *env = getenv("CWIST_GRPC_STREAM_QUEUE_BYTES");
        if (env && *env) {
            char *end = NULL;
            long long parsed = strtoll(env, &end, 10);
            if (end != env && *end == '\0' && parsed > 0) v = parsed;
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (size_t)v;
}

/** @brief Queue a decoded inbound message for the handler thread.
 *
 * Takes session->mu.  When the session is already cancelled or at EOF, the
 * queue is over its bounds, or the call takes no more messages, the data is
 * freed instead of queued (the last two record push_status for on_data).
 *
 * @param session Session whose inbound queue receives the message.
 * @param data Owned message buffer (freed here on failure).
 * @param len Message length in bytes.
 * @retval 0 Queued; the session now owns @p data.
 * @retval -1 Refused; @p data was freed. */
static int grpc_session_push(cwist_grpc_session *session, uint8_t *data, size_t len) {
    grpc_qnode *node = (grpc_qnode *)cwist_alloc(sizeof(*node));
    if (!node) {
        cwist_free(data);
        return -1;
    }
    node->data = data;
    node->len = len;
    node->next = NULL;
    size_t limit = grpc_session_queue_limit();
    pthread_mutex_lock(&session->mu);
    int refused = session->cancelled || session->eof;
    if (!refused && session->max_messages && session->received_count >= session->max_messages) {
        session->push_status = CWIST_GRPC_INVALID_ARGUMENT;
        session->push_message = "unexpected extra request message";
        refused = 1;
    }
    if (!refused && session->queued_count > 0 &&
        (session->queued_count >= GRPC_SESSION_QUEUE_MAX_MSGS ||
         len > limit - (session->queued_bytes < limit ? session->queued_bytes : limit))) {
        session->push_status = CWIST_GRPC_RESOURCE_EXHAUSTED;
        session->push_message = "too many unread request messages";
        refused = 1;
    }
    if (refused) {
        pthread_mutex_unlock(&session->mu);
        cwist_free(data);
        cwist_free(node);
        return -1;
    }
    cwist_gc_scope_disown(node);
    cwist_gc_scope_disown(data);
    if (session->qtail)
        session->qtail->next = node;
    else
        session->qhead = node;
    session->qtail = node;
    session->queued_bytes += len;
    session->queued_count++;
    session->received_count++;
    pthread_cond_signal(&session->cond);
    pthread_mutex_unlock(&session->mu);
    return 0;
}

/** @brief Decoder callback: take ownership of a decoded message and queue it.
 *
 * Inflates compressed messages when the session negotiated gzip, bounded by
 * what the queue can still take so a gzip bomb is not expanded just to be
 * refused.  The queued buffer is always freshly allocated and owned by the
 * session queue.
 *
 * @param ctx cwist_grpc_session.
 * @param message Decoded message (payload borrowed from the decoder).
 * @retval 0 Message queued.
 * @retval -1 Unsupported encoding, corrupt payload, allocation failure, a
 *         full queue, or the session ended; the caller (decoder feed) then
 *         fails the call. */
static int grpc_session_decoded(void *ctx, const cwist_grpc_message *message) {
    cwist_grpc_session *session = ctx;
    uint8_t *copy;
    size_t len;
    if (message->compressed) {
        if (session->encoding != 1) {
            pthread_mutex_lock(&session->mu);
            session->push_status = CWIST_GRPC_UNIMPLEMENTED;
            session->push_message = "compressed gRPC message without grpc-encoding: gzip";
            pthread_mutex_unlock(&session->mu);
            return -1;
        }
        size_t max_out = (size_t)CWIST_HTTP_MAX_BODY_SIZE;
        size_t limit = grpc_session_queue_limit();
        pthread_mutex_lock(&session->mu);
        if (session->queued_count > 0)
            max_out = session->queued_bytes < limit ? limit - session->queued_bytes : 0;
        pthread_mutex_unlock(&session->mu);
        int rc = grpc_gzip_inflate_max(message->data, message->len, max_out, &copy, &len);
        if (rc == -2) {
            pthread_mutex_lock(&session->mu);
            session->push_status = CWIST_GRPC_RESOURCE_EXHAUSTED;
            session->push_message = "decompressed request message too large";
            pthread_mutex_unlock(&session->mu);
        }
        if (rc != 0) return -1;
    } else {
        copy = (uint8_t *)cwist_alloc(message->len ? message->len : 1);
        if (!copy) return -1;
        if (message->len) memcpy(copy, message->data, message->len);
        len = message->len;
    }
    if (grpc_session_push(session, copy, len) != 0) return -1;
    return 0;
}

/** @brief Fail the call: cancel the handler and emit error trailers.
 *
 * Marks the session and its public stream cancelled, wakes any blocked
 * receiver, and sends trailers carrying @p status/@p message.  Safe to call
 * from the transport thread; takes session->mu and session->wmu.
 *
 * @param session Session to fail.
 * @param status gRPC status for the trailers and stream state.
 * @param message Status message; may be NULL. */
static int grpc_session_send_trailers_impl(cwist_grpc_session *session, cwist_grpc_status_t status,
                                           const char *message, int nonblocking);

static void grpc_session_fail(cwist_grpc_session *session, cwist_grpc_status_t status,
                              const char *message) {
    pthread_mutex_lock(&session->mu);
    grpc_session_cancel_locked(session, status, message);
    pthread_mutex_unlock(&session->mu);
    if (session->h2s) cwist_http2_stream_abort_send(session->h2s);
    if (grpc_session_send_trailers_impl(session, status, message, 1) != 0)
        atomic_store_explicit(&session->trailers_pending, 1, memory_order_release);
}

/** @brief Send the delayed Response-Headers if they have not gone out yet.
 *
 * Emits the content-type/grpc-accept-encoding (and grpc-encoding when the
 * response is gzipped) HEADERS block with the 200 status.
 *
 * Caller holds session->wmu.
 *
 * @retval 0 Headers were already sent, or went out now.
 * @retval -1 Transport detached (session->h2s NULL) or the write failed. */
static int grpc_session_send_headers_locked(cwist_grpc_session *session) {
    if (session->headers_sent) return 0;
    if (!session->h2s) return -1;
    cwist_http2_header hdrs[3];
    size_t count = 0;
    hdrs[count++] = (cwist_http2_header){"content-type", "application/grpc"};
    hdrs[count++] = (cwist_http2_header){"grpc-accept-encoding", "gzip, identity"};
    if (session->resp_encoding == 1) hdrs[count++] = (cwist_http2_header){"grpc-encoding", "gzip"};
    if (cwist_http2_stream_send_headers(session->h2s, 200, hdrs, count, 0) != 0) return -1;
    session->headers_sent = 1;
    return 0;
}

/** @brief Emit the terminal trailers (or a Trailers-Only HEADERS block).
 *
 * Idempotent per session.  When the response headers never went out and the
 * status is not OK, the whole response collapses into a single Trailers-Only
 * HEADERS frame (gRFC A6) so conforming clients may retry.  Otherwise the
 * delayed Response-Headers are flushed first, followed by a trailers block
 * with grpc-status/grpc-message (and grpc-retry-pushback-ms when set).
 *
 * @param session Session to terminate.
 * @param status Final gRPC status.
 * @param message Final status message; may be NULL. */
static int grpc_session_send_trailers_impl(cwist_grpc_session *session, cwist_grpc_status_t status,
                                           const char *message, int nonblocking) {
    /* The transport (deadline, bad frame) and the handler (close) may both
     * end the call; only the first trailers go out. Once the transport has
     * recorded a failure, both send that status, so the outcome does not
     * depend on which thread gets there first. */
    pthread_mutex_lock(&session->mu);
    if (session->fail_set) {
        status = session->fail_status;
        message = session->fail_message;
    }
    pthread_mutex_unlock(&session->mu);
    char status_buf[16];
    snprintf(status_buf, sizeof(status_buf), "%d", (int)status);
    char *encoded_message = message ? cwist_grpc_status_message_encode(message) : NULL;
    if (nonblocking) {
        if (pthread_mutex_trylock(&session->wmu) != 0) {
            cwist_free(encoded_message);
            return 1;
        }
    } else {
        pthread_mutex_lock(&session->wmu);
    }
    /* Written by the handler under wmu (cwist_grpc_stream_set_retry_pushback). */
    char pushback_buf[20];
    int pushback_set = session->stream.retry_pushback_set;
    if (pushback_set)
        snprintf(pushback_buf, sizeof(pushback_buf), "%d", (int)session->stream.retry_pushback_ms);
    if (session->h2s && !__atomic_load_n(&session->trailers_sent, __ATOMIC_ACQUIRE)) {
        if (!session->headers_sent && status != CWIST_GRPC_OK) {
            /* Trailers-Only (PROTOCOL-HTTP2, gRFC A6): the whole response is
             * one HEADERS frame with END_STREAM.  Response-Headers never went
             * out, so the RPC stays retryable for conforming clients. */
            cwist_http2_header hdrs[6];
            size_t count = 0;
            hdrs[count++] = (cwist_http2_header){"content-type", "application/grpc"};
            hdrs[count++] = (cwist_http2_header){"grpc-accept-encoding", "gzip, identity"};
            hdrs[count++] = (cwist_http2_header){"grpc-status", status_buf};
            if (encoded_message)
                hdrs[count++] = (cwist_http2_header){"grpc-message", encoded_message};
            if (pushback_set)
                hdrs[count++] = (cwist_http2_header){"grpc-retry-pushback-ms", pushback_buf};
            if (cwist_http2_stream_send_headers(session->h2s, 200, hdrs, count, 1) == 0)
                session->headers_sent = 1;
            __atomic_store_n(&session->trailers_sent, 1, __ATOMIC_RELEASE);
        } else if (grpc_session_send_headers_locked(session) == 0) {
            cwist_http2_header pairs[3];
            size_t count = 0;
            pairs[count].name = "grpc-status";
            pairs[count].value = status_buf;
            count++;
            if (encoded_message) {
                pairs[count].name = "grpc-message";
                pairs[count].value = encoded_message;
                count++;
            }
            if (pushback_set) {
                pairs[count].name = "grpc-retry-pushback-ms";
                pairs[count].value = pushback_buf;
                count++;
            }
            (void)cwist_http2_stream_send_trailers(session->h2s, pairs, count);
            __atomic_store_n(&session->trailers_sent, 1, __ATOMIC_RELEASE);
        } else {
            /* transport broken; do not retry */
            __atomic_store_n(&session->trailers_sent, 1, __ATOMIC_RELEASE);
        }
    }
    atomic_store_explicit(&session->trailers_pending, 0, memory_order_release);
    pthread_mutex_unlock(&session->wmu);
    cwist_free(encoded_message);
    return 0;
}

static void grpc_session_send_trailers(cwist_grpc_session *session, cwist_grpc_status_t status,
                                       const char *message) {
    (void)grpc_session_send_trailers_impl(session, status, message, 0);
}

/** @brief write_frame hook: emit a framed message as an HTTP/2 DATA frame.
 *
 * Flushes the delayed Response-Headers first, then sends @p frame.  @p
 * end_stream is ignored; stream termination happens via the trailers path.
 *
 * @param ctx cwist_grpc_session.
 * @param frame Framed gRPC message bytes.
 * @param frame_len Frame length in bytes.
 * @param end_stream Unused.
 * @retval 0 DATA frame sent.
 * @retval -1 Transport detached or trailers already sent. */
static int grpc_session_write_frame(void *ctx, const uint8_t *frame, size_t frame_len,
                                    int end_stream) {
    (void)end_stream;
    cwist_grpc_session *session = ctx;
    pthread_mutex_lock(&session->wmu);
    int rc = -1;
    if (session->h2s && !__atomic_load_n(&session->trailers_sent, __ATOMIC_ACQUIRE) &&
        grpc_session_send_headers_locked(session) == 0)
        rc = cwist_http2_stream_send_data(session->h2s, frame, frame_len);
    pthread_mutex_unlock(&session->wmu);
    return rc;
}

/* Global cap on concurrent live streaming handler threads (#2094).
 * Overridable via CWIST_GRPC_MAX_LIVE_STREAMS. */
#define GRPC_MAX_LIVE_STREAMS_DEFAULT 256u
#define GRPC_LIVE_STREAM_STACK_SIZE   ((size_t)512u * 1024u)

static _Atomic size_t grpc_active_live_streams = 0;

static size_t grpc_max_live_streams(void) {
    static _Atomic long long cached = -1;
    long long v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        v = (long long)GRPC_MAX_LIVE_STREAMS_DEFAULT;
        const char *env = getenv("CWIST_GRPC_MAX_LIVE_STREAMS");
        if (env && *env) {
            char *end = NULL;
            errno = 0;
            long long parsed = strtoll(env, &end, 10);
            if (errno == 0 && end != env && *end == '\0' && parsed > 0) v = parsed;
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (size_t)v;
}

static int grpc_live_stream_slot_acquire(void) {
    size_t max = grpc_max_live_streams();
    size_t cur = atomic_load_explicit(&grpc_active_live_streams, memory_order_relaxed);
    while (cur < max) {
        if (atomic_compare_exchange_weak_explicit(&grpc_active_live_streams, &cur, cur + 1,
                                                  memory_order_acq_rel, memory_order_relaxed)) {
            return 1;
        }
    }
    return 0;
}

static void grpc_live_stream_slot_release(void) {
    atomic_fetch_sub_explicit(&grpc_active_live_streams, 1, memory_order_release);
}

/** @brief Handler thread main: run the streaming handler, then finalize.
 *
 * Invokes the route's stream handler; if the handler returned without closing
 * the stream, closes it with the stream's current status.  Releases the
 * session reference and active live-stream slot on exit.
 *
 * @param arg cwist_grpc_session.
 * @return Always NULL. */
static void *grpc_session_thread(void *arg) {
    cwist_grpc_session *session = arg;
    session->handler(&session->stream, session->user_ctx);
    pthread_mutex_lock(&session->mu);
    if (session->cancelled) grpc_stream_adopt_fail_locked(session);
    pthread_mutex_unlock(&session->mu);
    if (!session->stream.closed) {
        cwist_grpc_stream_close(&session->stream, session->stream.status,
                                session->stream.status_message);
    }
    grpc_route_release(session->route);
    grpc_session_release(session);
    grpc_live_stream_slot_release();
    return NULL;
}

static int grpc_spawn_session_thread(cwist_grpc_session *session) {
    size_t stack_size = GRPC_LIVE_STREAM_STACK_SIZE;
#ifdef PTHREAD_STACK_MIN
    if (stack_size < (size_t)PTHREAD_STACK_MIN) stack_size = (size_t)PTHREAD_STACK_MIN;
#endif
    pthread_t tid;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        int rc = pthread_create(&tid, NULL, grpc_session_thread, session);
        if (rc == 0) pthread_detach(tid);
        return rc;
    }
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int attr_has_stack = (pthread_attr_setstacksize(&attr, stack_size) == 0);
    int rc = pthread_create(&tid, &attr, grpc_session_thread, session);
    if (rc == EINVAL && attr_has_stack) {
        /* Some glibc builds reject stack sizes below static TLS footprint. */
        pthread_attr_destroy(&attr);
        if (pthread_attr_init(&attr) == 0) {
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            rc = pthread_create(&tid, &attr, grpc_session_thread, session);
            pthread_attr_destroy(&attr);
            return rc;
        }
        rc = pthread_create(&tid, NULL, grpc_session_thread, session);
        if (rc == 0) pthread_detach(tid);
        return rc;
    }
    pthread_attr_destroy(&attr);
    return rc;
}

/** @brief Receive the next inbound message on a stream.
 *
 * Buffered path: pops the next pre-decoded message, enforcing the deadline
 * first.  Transport path: blocks on the session queue until a message
 * arrives, the call is cancelled, EOF is reached, or the deadline expires.
 *
 * @param stream Stream to read from; may be NULL.
 * @param out Receives the message (borrowed pointer valid until the next
 *        recv on this stream).
 * @retval 1 A message was delivered.
 * @retval 0 End of stream (no more messages).
 * @retval -1 NULL argument, cancellation, or deadline exceeded (stream
 *         status set to DEADLINE_EXCEEDED in the latter case). */
int cwist_grpc_stream_recv(cwist_grpc_stream *stream, cwist_grpc_message *out) {
    if (!stream || !out) return -1;

    if (!stream->session) {
        /* Buffered path: pop the pre-decoded message array. */
        if (stream->deadline_ms && grpc_now_ms() >= stream->deadline_ms) {
            __atomic_store_n(&stream->cancelled, 1, __ATOMIC_RELEASE);
            return -1;
        }
        if (stream->recv_pos >= stream->message_count) return 0;
        *out = stream->messages[stream->recv_pos++];
        return 1;
    }

    cwist_grpc_session *session = stream->session;
    pthread_mutex_lock(&session->mu);
    for (;;) {
        if (session->qhead) {
            grpc_qnode *node = session->qhead;
            session->qhead = node->next;
            if (!session->qhead) session->qtail = NULL;
            session->queued_bytes -= node->len;
            session->queued_count--;
            pthread_mutex_unlock(&session->mu);
            cwist_free(session->recv_buf);
            session->recv_buf = node->data;
            out->compressed = 0;
            out->data = node->data;
            out->len = node->len;
            cwist_free(node);
            return 1;
        }
        if (session->cancelled) {
            grpc_stream_adopt_fail_locked(session);
            pthread_mutex_unlock(&session->mu);
            return -1;
        }
        if (session->eof) {
            pthread_mutex_unlock(&session->mu);
            return 0;
        }
        if (stream->deadline_ms) {
            uint64_t now = grpc_now_ms();
            if (now >= stream->deadline_ms) {
                /* Report the real outcome so a handler that simply closes
                 * with stream->status still emits DEADLINE_EXCEEDED. */
                grpc_session_cancel_locked(session, CWIST_GRPC_DEADLINE_EXCEEDED,
                                           "deadline exceeded");
                grpc_stream_adopt_fail_locked(session);
                pthread_mutex_unlock(&session->mu);
                return -1;
            }
            uint64_t left = stream->deadline_ms - now;
            struct timespec ts;
            struct timespec rt;
            clock_gettime(cwist_cond_clockid(), &rt);
            ts.tv_sec = rt.tv_sec + (time_t)(left / 1000);
            ts.tv_nsec = rt.tv_nsec + (long)((left % 1000) * 1000000);
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&session->cond, &session->mu, &ts);
        } else {
            pthread_cond_wait(&session->cond, &session->mu);
        }
    }
}

/** @brief Check whether a stream has been cancelled.
 *
 * Reads the session state under the session lock when backed by a transport.
 *
 * @param stream Stream to check; may be NULL (treated as not cancelled).
 * @retval 1 Cancelled.
 * @retval 0 Still active. */
int cwist_grpc_stream_cancelled(cwist_grpc_stream *stream) {
    if (!stream) return 0;
    /* Public field, also set by the poll/deadline path without the
     * handler's lock: always accessed atomically (#351). */
    if (stream->session) {
        cwist_grpc_session *session = stream->session;
        pthread_mutex_lock(&session->mu);
        int cancelled = session->cancelled;
        if (cancelled) grpc_stream_adopt_fail_locked(session);
        pthread_mutex_unlock(&session->mu);
        return cancelled;
    }
    return __atomic_load_n(&stream->cancelled, __ATOMIC_ACQUIRE) ? 1 : 0;
}

/** @brief Milliseconds remaining until the stream deadline.
 *
 * @param stream Stream to inspect; may be NULL (treated as no deadline).
 * @return Milliseconds left, 0 when the deadline has passed, or UINT64_MAX
 *         when no deadline was set. */
uint64_t cwist_grpc_stream_deadline_remaining_ms(cwist_grpc_stream *stream) {
    if (!stream || !stream->deadline_ms) return UINT64_MAX;
    uint64_t now = grpc_now_ms();
    return now >= stream->deadline_ms ? 0 : stream->deadline_ms - now;
}

/* --- HTTP/2 stream hooks --- */

/** @brief on_conn_open hook: allocate the per-connection gRPC context.
 *
 * @param user_ctx cwist_app served by this connection.
 * @return Newly allocated context with a single reference, or NULL on
 *         allocation failure (connection then proceeds without gRPC streams). */
static void *grpc_h2_on_conn_open(void *user_ctx) {
    cwist_grpc_h2_conn_ctx *ctx = (cwist_grpc_h2_conn_ctx *)cwist_alloc(sizeof(*ctx));
    if (!ctx) return NULL;
    cwist_gc_scope_disown(ctx);
    ctx->app = (cwist_app *)user_ctx;
    ctx->refs = 1;
    ctx->sessions = NULL;
    pthread_mutex_init(&ctx->mu, NULL);
    return ctx;
}

/** @brief on_conn_close hook: drop the connection's context reference.
 *
 * @param conn_ctx Context returned by grpc_h2_on_conn_open; may be NULL. */
static void grpc_h2_on_conn_close(void *conn_ctx) {
    if (conn_ctx) grpc_conn_ctx_release(conn_ctx);
}

/** @brief on_headers hook: start a streaming session for a gRPC call.
 *
 * Only applies to POST requests for registered streaming routes with a live
 * health-Watch-style builtin filter (builtin routes other than health Watch,
 * e.g. unary Check and reflection, stay on the buffered dispatch path).
 * Requests on apps with registered middlewares stay on the buffered dispatch
 * path so auth/rate-limit/WAF/CORS/audit middleware runs.  Validates the
 * content type and grpc-encoding, enforces the global active live-stream cap,
 * then allocates a session, wires the public stream (write hook, deadline from
 * grpc-timeout, response encoding), links it into the connection context, and
 * spawns the detached handler thread with a bounded stack size.
 *
 * @param conn_ctx cwist_grpc_h2_conn_ctx.
 * @param req Fully received request headers.
 * @param stream HTTP/2 stream to attach to.
 * @return Session pointer used later as stream context, or NULL to leave the
 *         request to buffered dispatch or reject it. */
static void *grpc_h2_on_headers(void *conn_ctx, cwist_http_request *req, cwist_h2_stream *stream) {
    cwist_grpc_h2_conn_ctx *ctx = conn_ctx;
    if (!ctx || !ctx->app || !req || !req->path || !req->path->data) return NULL;
    if (req->method != CWIST_HTTP_POST) return NULL;
    /* Do not bypass registered middlewares on live HTTP/2 gRPC streams (#2077). */
    if (ctx->app->middlewares != NULL) return NULL;

    grpc_route_view view;
    cwist_grpc_route *route = grpc_route_acquire(ctx->app, req->path->data, &view);
    /* Unary-only builtins (health Check) and reflection stay on the buffered
     * dispatch path; the health Watch builtin streams live. */
    if (!route) return NULL;
    if (!view.stream_handler || (view.builtin && view.builtin != 2)) goto not_live;

    const char *ct = grpc_header_get(req, "content-type");
    if (!grpc_content_type_is_grpc(ct)) goto not_live;

    int encoding = grpc_request_encoding(req);
    if (encoding < 0) goto not_live; /* buffered dispatch replies UNIMPLEMENTED */

    if (!grpc_live_stream_slot_acquire()) goto not_live;

    cwist_grpc_session *session = (cwist_grpc_session *)cwist_alloc(sizeof(*session));
    if (!session) {
        grpc_live_stream_slot_release();
        goto not_live;
    }
    memset(session, 0, sizeof(*session));
    pthread_mutex_init(&session->mu, NULL);
    cwist_cond_init_clock(&session->cond);
    pthread_mutex_init(&session->wmu, NULL);
    session->h2s = stream;
    session->conn_ctx = ctx;
    session->encoding = encoding;
    session->push_status = CWIST_GRPC_OK;
    /* grpc.health.v1 Watch is server-streaming: one request, then the
     * handler only writes. Further client messages would sit in the queue
     * for the life of the watch, so they fail the call instead (#1503). */
    session->max_messages = view.builtin == 2 ? 1 : 0;
    cwist_grpc_decoder_init(&session->decoder, 0);
    atomic_store(&session->refs, 2); /* transport + handler thread */

    session->stream.req = req;
    session->stream.res = NULL;
    session->stream.messages = NULL;
    session->stream.message_count = 0;
    session->stream.status = CWIST_GRPC_OK;
    session->stream.status_message = NULL;
    session->stream.closed = 0;
    session->stream.write_frame = grpc_session_write_frame;
    session->stream.write_frame_ctx = session;
    session->stream.session = session;
    __atomic_store_n(&session->stream.cancelled, 0, __ATOMIC_RELEASE);
    session->stream.recv_pos = 0;
    const char *timeout = grpc_header_get(req, "grpc-timeout");
    if (timeout) {
        uint64_t timeout_ms = 0;
        if (cwist_grpc_parse_timeout(timeout, &timeout_ms) == 0)
            session->stream.deadline_ms = grpc_deadline_after(timeout_ms);
    }
    session->handler = view.stream_handler;
    session->user_ctx = view.user_ctx;
    session->route = route; /* released by the handler thread */
    session->resp_encoding = grpc_client_accepts_gzip(req) ? 1 : 0;

    /* Response-Headers are deliberately not sent yet (gRFC A6): they go out
     * with the first DATA frame, or the call ends in Trailers-Only form so
     * conforming clients may retry the RPC. */

    cwist_gc_scope_disown(session);
    pthread_mutex_lock(&ctx->mu);
    ctx->refs++;
    session->next = ctx->sessions;
    ctx->sessions = session;
    pthread_mutex_unlock(&ctx->mu);

    if (grpc_spawn_session_thread(session) != 0) {
        grpc_live_stream_slot_release();
        pthread_mutex_lock(&ctx->mu);
        ctx->refs--;
        cwist_grpc_session **pp = &ctx->sessions;
        while (*pp && *pp != session) pp = &(*pp)->next;
        if (*pp) *pp = session->next;
        pthread_mutex_unlock(&ctx->mu);
        pthread_mutex_destroy(&session->mu);
        pthread_cond_destroy(&session->cond);
        pthread_mutex_destroy(&session->wmu);
        cwist_grpc_decoder_destroy(&session->decoder);
        cwist_free(session);
        goto not_live;
    }
    return session;

not_live:
    grpc_route_release(route);
    return NULL;
}

/** @brief on_data hook: feed DATA frames into the session's decoder.
 *
 * Decoded messages are queued for the handler thread.  A decode failure
 * fails the call with UNIMPLEMENTED (compressed message without
 * grpc-encoding: gzip) or INVALID_ARGUMENT (malformed frame) and error
 * trailers.  On end_stream the session is marked EOF, waking blocked
 * receivers.
 *
 * @param conn_ctx Unused.
 * @param stream_ctx Session from grpc_h2_on_headers.
 * @param data DATA frame payload; may be NULL when @p len is 0.
 * @param len Payload length.
 * @param end_stream Non-zero when the client half-closed.
 * @retval 0 Data accepted (or the session already failed; trailers carry it).
 * @retval 1 @p stream_ctx is NULL. */
static int grpc_h2_on_data(void *conn_ctx, void *stream_ctx, const unsigned char *data, size_t len,
                           int end_stream) {
    (void)conn_ctx;
    cwist_grpc_session *session = stream_ctx;
    if (!session) return 1;

    pthread_mutex_lock(&session->mu);
    int decode_failed = session->decode_failed;
    pthread_mutex_unlock(&session->mu);
    if (decode_failed) return 0;

    if (data && len > 0) {
        grpc_decode_err_t derr = GRPC_DECODE_OK;
        if (grpc_decoder_feed_ex(&session->decoder, data, len, grpc_session_decoded, session,
                                 &derr) != 0) {
            pthread_mutex_lock(&session->mu);
            session->decode_failed = 1;
            cwist_grpc_status_t push_status = session->push_status;
            const char *push_message = session->push_message;
            pthread_mutex_unlock(&session->mu);
            if (push_status != CWIST_GRPC_OK) {
                /* Queue bound, message-count, or encoding violation (#1503, #1863). */
                grpc_session_fail(session, push_status, push_message);
            } else if (derr == GRPC_DECODE_TOO_LARGE || derr == GRPC_DECODE_OOM) {
                grpc_session_fail(session, CWIST_GRPC_RESOURCE_EXHAUSTED,
                                  derr == GRPC_DECODE_TOO_LARGE
                                      ? "gRPC message exceeds maximum size"
                                      : "failed to allocate gRPC message buffer");
            } else {
                grpc_session_fail(session, CWIST_GRPC_INVALID_ARGUMENT,
                                  "malformed gRPC message frame");
            }
            return 0; /* trailers carry the error; the poll sweep reaps us */
        }
    }
    if (end_stream) {
        pthread_mutex_lock(&session->mu);
        int truncated = (session->decoder.header_len != 0 || session->decoder.payload_len != 0);
        if (truncated) {
            session->decode_failed = 1;
        } else {
            session->eof = 1;
            pthread_cond_broadcast(&session->cond);
        }
        pthread_mutex_unlock(&session->mu);
        if (truncated) {
            grpc_session_fail(session, CWIST_GRPC_INVALID_ARGUMENT,
                              "truncated gRPC message frame");
        }
    }
    return 0;
}

/** @brief on_cancel hook: mark the session cancelled and wake the handler.
 *
 * No trailers are sent here; the poll sweep and handler observe the
 * cancellation and terminate the call.
 *
 * @param conn_ctx Unused.
 * @param stream_ctx Session to cancel; may be NULL. */
static void grpc_h2_on_cancel(void *conn_ctx, void *stream_ctx) {
    (void)conn_ctx;
    cwist_grpc_session *session = stream_ctx;
    if (!session) return;
    pthread_mutex_lock(&session->mu);
    session->cancelled = 1;
    __atomic_store_n(&session->stream.cancelled, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&session->cond);
    pthread_mutex_unlock(&session->mu);
}

/** @brief on_poll hook: enforce deadlines and report stream liveness.
 *
 * When the grpc-timeout deadline has passed and trailers have not been sent,
 * cancels the session and emits DEADLINE_EXCEEDED trailers.
 *
 * @param conn_ctx Unused.
 * @param stream_ctx Session to poll; NULL counts as finished.
 * @retval 0 Session still active.
 * @retval 1 Terminal trailers were sent (or no session); the transport may
 *         reap the stream. */
static int grpc_h2_on_poll(void *conn_ctx, void *stream_ctx) {
    (void)conn_ctx;
    cwist_grpc_session *session = stream_ctx;
    if (!session) return 1;

    /* Deadline enforcement: cancel the handler and emit DEADLINE_EXCEEDED
     * trailers so the client learns the outcome. */
    int pending = atomic_load_explicit(&session->trailers_pending, memory_order_acquire);
    int deadline_expired = session->stream.deadline_ms &&
                           !__atomic_load_n(&session->trailers_sent, __ATOMIC_ACQUIRE) &&
                           grpc_now_ms() >= session->stream.deadline_ms;
    if ((deadline_expired || pending) &&
        !__atomic_load_n(&session->trailers_sent, __ATOMIC_ACQUIRE)) {
        if (deadline_expired) {
            pthread_mutex_lock(&session->mu);
            grpc_session_cancel_locked(session, CWIST_GRPC_DEADLINE_EXCEEDED, "deadline exceeded");
            pthread_mutex_unlock(&session->mu);
        }
        if (session->h2s) cwist_http2_stream_abort_send(session->h2s);
        if (grpc_session_send_trailers_impl(session, CWIST_GRPC_DEADLINE_EXCEEDED,
                                            "deadline exceeded", 1) != 0) {
            atomic_store_explicit(&session->trailers_pending, 1, memory_order_release);
        }
    }
    return __atomic_load_n(&session->trailers_sent, __ATOMIC_ACQUIRE);
}

/** @brief next_deadline_ms hook: earliest active session deadline.
 *
 * Lets the HTTP/2 poll loop sleep until the next deadline instead of
 * polling continuously.
 * A cancelled session no longer has a stream to expire. Reporting its past
 * deadline would keep the loop spinning until the handler returns.
 *
 * @param conn_ctx cwist_grpc_h2_conn_ctx.
 * @return Nearest session deadline in monotonic milliseconds, or 0 when no
 *         session has a pending deadline. */
static uint64_t grpc_h2_next_deadline_ms(void *conn_ctx) {
    cwist_grpc_h2_conn_ctx *ctx = conn_ctx;
    if (!ctx) return 0;
    uint64_t nearest = 0;
    pthread_mutex_lock(&ctx->mu);
    for (cwist_grpc_session *s = ctx->sessions; s; s = s->next) {
        if (__atomic_load_n(&s->trailers_sent, __ATOMIC_ACQUIRE)) continue;
        if (atomic_load_explicit(&s->trailers_pending, memory_order_acquire)) {
            uint64_t retry_at = grpc_now_ms() + 1;
            if (!nearest || retry_at < nearest) nearest = retry_at;
            continue;
        }
        if (__atomic_load_n(&s->stream.cancelled, __ATOMIC_ACQUIRE) || !s->stream.deadline_ms)
            continue;
        if (!nearest || s->stream.deadline_ms < nearest) nearest = s->stream.deadline_ms;
    }
    pthread_mutex_unlock(&ctx->mu);
    return nearest;
}

/** @brief on_close hook: detach the session from its transport.
 *
 * Clears session->h2s so handler-thread writes fail fast, cancels the
 * session and wakes blocked receivers, and releases the transport's session
 * reference (the handler thread holds the other one).
 *
 * @param conn_ctx Unused.
 * @param stream_ctx Session being closed; may be NULL. */
static void grpc_h2_on_close(void *conn_ctx, void *stream_ctx) {
    (void)conn_ctx;
    cwist_grpc_session *session = stream_ctx;
    if (!session) return;
    /* Transport is gone: detach so handler-thread sends fail fast. */
    pthread_mutex_lock(&session->wmu);
    session->h2s = NULL;
    pthread_mutex_unlock(&session->wmu);
    pthread_mutex_lock(&session->mu);
    session->cancelled = 1;
    __atomic_store_n(&session->stream.cancelled, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&session->cond);
    pthread_mutex_unlock(&session->mu);
    grpc_session_release(session);
}

static const cwist_http2_stream_hooks grpc_h2_hooks = {
    .on_conn_open = grpc_h2_on_conn_open,
    .on_conn_close = grpc_h2_on_conn_close,
    .on_headers = grpc_h2_on_headers,
    .on_data = grpc_h2_on_data,
    .on_cancel = grpc_h2_on_cancel,
    .on_poll = grpc_h2_on_poll,
    .next_deadline_ms = grpc_h2_next_deadline_ms,
    .on_close = grpc_h2_on_close,
};

/** @brief Access the gRPC HTTP/2 stream hooks table.
 *
 * @return Static hooks structure wiring the incremental gRPC streaming
 *         engine into the HTTP/2 transport. */
const cwist_http2_stream_hooks *cwist_grpc_http2_hooks(void) {
    return &grpc_h2_hooks;
}
