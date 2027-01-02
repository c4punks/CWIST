/**
 * @file http2.c
 * @brief Implementation of HTTP/2 protocol handler for CWIST.
 * @author Lee Yunjin
 * @date 2026-04-27
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <unistd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <poll.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <ctype.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <errno.h>
#include <time.h>

#include <cwist/net/http/http2.h>
#include <cwist/net/http/http2_flow_control.h>
#include <cwist/net/http/async.h>
#include "http_header_internal.h"
#include "async_internal.h"
#include "async_gc.h"
#include "tls_info.h"
#include "cond_clock.h"
#include "h2_wire.h"
#include "path_decode.h"
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/log.h>
#include <cwist/sys/metrics/metrics.h>
#include <cwist/core/seq/seq.h>
#include <cwist/sys/err/cwist_err.h>
#include <cwist/sys/app/shutdown.h>
#include "../../sys/app/shutdown_internal.h"

#ifdef __linux__
#include <sys/eventfd.h>
#endif

#include <openssl/ssl.h>
#include <openssl/err.h>

/* --- Internal Macros --- */
#define CWIST_HTTP2_FRAME_HEADER_SIZE 9
#define CWIST_HTTP2_CONNECTION_PREFACE "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
#define CWIST_HTTP2_CONNECTION_PREFACE_LEN 24
#define CWIST_HTTP2_MAX_FRAME_SIZE 16384
#define CWIST_HTTP2_MAX_CONCURRENT_STREAMS 100
/* HPACK dynamic table capacity advertised via SETTINGS_HEADER_TABLE_SIZE
 * (RFC 7541 section 4.2 default). */
#define CWIST_HTTP2_HEADER_TABLE_SIZE 4096

#define CWIST_HTTP2_FLAG_END_STREAM 0x01
#define CWIST_HTTP2_FLAG_END_HEADERS 0x04
#define CWIST_HTTP2_FLAG_PADDED 0x08
#define CWIST_HTTP2_FLAG_PRIORITY 0x20
#define CWIST_HTTP2_FLAG_ACK 0x01

#define CWIST_HTTP2_FRAME_DATA 0x00
#define CWIST_HTTP2_FRAME_HEADERS 0x01
#define CWIST_HTTP2_FRAME_PRIORITY 0x02
#define CWIST_HTTP2_FRAME_RST_STREAM 0x03
#define CWIST_HTTP2_FRAME_SETTINGS 0x04
#define CWIST_HTTP2_FRAME_PING 0x06
#define CWIST_HTTP2_FRAME_GOAWAY 0x07
#define CWIST_HTTP2_FRAME_WINDOW_UPDATE 0x08
#define CWIST_HTTP2_FRAME_CONTINUATION 0x09
#define CWIST_HTTP2_FRAME_PUSH_PROMISE 0x05

/* RFC 8441 Section 3: SETTINGS_ENABLE_CONNECT_PROTOCOL */
#define CWIST_HTTP2_SETTINGS_ENABLE_CONNECT_PROTOCOL 0x08
/* Cap per-stream buffered SSE bytes waiting for peer flow-control credit. */
#define CWIST_HTTP2_SSE_MAX_BUF ((size_t)4 * 1024 * 1024)

/* CWIST sequenced DATA extension: each DATA frame carries one seq chunk.
 * Disabled by default so that standard HTTP/2 clients receive plain DATA
 * payloads.  Applications that want the CWIST-specific sequenced stream can
 * enable it per-connection via cwist_https_connection.http2_sequenced_data. */
#define CWIST_HTTP2_USE_SEQUENCED_DATA 0
#define CWIST_HTTP2_SEQ_CHUNK_PAYLOAD(max_frame) \
    ((uint16_t)((max_frame) > CWIST_SEQ_HEADER_SIZE ? (max_frame) - CWIST_SEQ_HEADER_SIZE : 0))

#define H2_ERR_NO_ERROR 0x0
#define H2_ERR_PROTOCOL_ERROR 0x1
#define H2_ERR_INTERNAL_ERROR 0x2
#define H2_ERR_FLOW_CONTROL_ERROR 0x3
#define H2_ERR_SETTINGS_TIMEOUT 0x4
#define H2_ERR_STREAM_CLOSED 0x5
#define H2_ERR_FRAME_SIZE_ERROR 0x6
#define H2_ERR_REFUSED_STREAM 0x7
#define H2_ERR_CANCEL 0x8
#define H2_ERR_COMPRESSION_ERROR 0x9
#define H2_ERR_CONNECT_ERROR 0xa
#define H2_ERR_ENHANCE_YOUR_CALM 0xb

/* Rapid Reset (CVE-2023-44487), CONTINUATION Flood (CVE-2024-27983), and DoS mitigation limits */
#define CWIST_HTTP2_DEFAULT_RST_BURST 100
#define CWIST_HTTP2_DEFAULT_RST_RATE 100 /* resets per second refill */
#define CWIST_HTTP2_DEFAULT_PING_BURST 100
#define CWIST_HTTP2_DEFAULT_PING_RATE 50  /* pings per second refill */
/* PINGs we send for RTT samples: a burst to calibrate a new connection, then
 * one per interval. A PING per round trip is thousands per second on a fast
 * network, and each answer runs the frame loop on a pool thread. */
#define H2_RTT_PING_BURST 16u
#define H2_RTT_PING_INTERVAL_MS 100u
/* Bytes that move the deadline of a frame that is still arriving. A slow
 * transfer goes on, but single bytes cannot keep a frame open: the largest one
 * is complete or its connection closed after 17 idle timeouts. */
#define H2_RX_MIN_PROGRESS 1024u
/* How long a thread waits for the next bytes of a request that is arriving
 * before it parks the session. Each wait needs H2_RX_MIN_PROGRESS new bytes. */
#define H2_RX_LINGER_MS 2u
/* A session that comes back for new input may have waited for a thread past a
 * deadline that its client met. It reads that input first, for at most this
 * long from the start of the first such turn: handing the thread on does not
 * start the time again. */
#define H2_RESUME_GRACE_MS 1000u
/* Control and no-progress frames (CVE-2019-9515, CVE-2019-9518): SETTINGS,
 * WINDOW_UPDATE, PRIORITY and empty DATA without END_STREAM share one
 * bucket. */
#define CWIST_HTTP2_DEFAULT_CTRL_BURST 1000
#define CWIST_HTTP2_DEFAULT_CTRL_RATE 1000 /* frames per second refill */
/* A client legitimately answers DATA with WINDOW_UPDATE, so DATA we send
 * earns credit that only WINDOW_UPDATE spends: two per frame (stream and
 * connection) plus one per this many bytes, as clients also return credit
 * piecewise while the application reads (#1627). */
#define CWIST_HTTP2_BYTES_PER_WINDOW_UPDATE 1024u
/* Stream receive window we advertise: the protocol default, so it also holds
 * for DATA sent before our SETTINGS arrives. A request body gets more credit
 * only once the body budget has room for it (#1629). */
#define CWIST_HTTP2_INITIAL_STREAM_CREDIT 65535u
/* Credit kept open for a body of unknown length; it grows with the bytes
 * received, so an idle upload does not hold a whole body's share. */
#define CWIST_HTTP2_UPLOAD_STEP ((int64_t)1024 * 1024)
/* Smallest partial grant worth a WINDOW_UPDATE while the budget is short. */
#define CWIST_HTTP2_UPLOAD_MIN_GRANT ((int64_t)64 * 1024)
/* Body bytes one response may write before the connection loop looks at
 * incoming frames and at the other responses again (#1628). */
#define CWIST_HTTP2_SEND_QUANTUM ((size_t)256 * 1024)
#define CWIST_HTTP2_MAX_HEADER_BLOCK_SIZE 65536
#define CWIST_HTTP2_MAX_CONTINUATIONS 32
#define CWIST_HTTP2_MAX_HEADERS_PER_REQUEST 256
/* Decoded bytes (name + value + 32 per field, RFC 7541 section 4.1) one
 * header block may expand to before the connection is closed. Dynamic
 * table references make a block expand far past its wire size; four times
 * the SETTINGS_MAX_HEADER_LIST_SIZE we advertise leaves room for a peer that
 * ignores the advisory limit while bounding the work per block (#1526). */
#define CWIST_HTTP2_MAX_DECODED_HEADER_BYTES (4u * CWIST_HTTP2_MAX_HEADER_BLOCK_SIZE)

/**
 * @brief Monotonic clock in milliseconds, for the connection idle deadline.
 * @return Current CLOCK_MONOTONIC time in milliseconds.
 */
static inline uint64_t h2_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t h2_now_ms(void) {
    return h2_now_ns() / 1000000;
}

/**
 * @brief Monotonic clock in microseconds, for flow-control RTT samples/pacing.
 * @return Current CLOCK_MONOTONIC time in microseconds.
 */
static uint64_t h2_now_us(void) {
    return h2_now_ns() / 1000;
}

/**
 * @brief Parse an integer env knob.
 * @param env The getenv() result (NULL when unset).
 * @param fallback Value for an unset, empty, malformed or too small value.
 * @param min Smallest accepted value.
 */
static inline long h2_env_long(const char *env, long fallback, long min) {
    if (!env || !*env) return fallback;
    char *end = NULL;
    long v = strtol(env, &end, 10);
    return (end != env && *end == '\0' && v >= min) ? v : fallback;
}

/**
 * @brief Idle deadline for a connection with no complete frame arriving.
 * Defaults to CWIST_HTTP2_IDLE_TIMEOUT_MS, overridable via the env var of the
 * same name (read once at first use).
 * @return Idle timeout in milliseconds.
 */
/**
 * @brief Longest stretch, in microseconds, a busy connection keeps its thread
 * before stepping aside. Past it, at the next point where no stream needs
 * the connection thread (none open, or every open one waiting for its route
 * handler or an SSE event), a session served by the HTTPS pool (TLS or h2c)
 * is re-queued behind connections waiting for a pool thread; a connection
 * served on a thread of its own yields the CPU. CWIST_HTTP2_YIELD_US overrides
 * the default; 0 disables both.
 */
#define CWIST_HTTP2_YIELD_US_DEFAULT 250
/* How long, in milliseconds, a session with open streams waits on a pool
 * thread before it looks for such connections again. Nothing else has to end
 * that wait while a route handler runs, or while SSE streams are quiet and the
 * session could not park. The wait doubles up to the maximum as long as the
 * session keeps the thread. */
#define H2_YIELD_CHECK_MS 10
#define H2_YIELD_CHECK_MAX_MS 80
/* These knobs are read once and cached. Several HTTPS pool threads may
 * read a cache at the same time, so it is atomic; every thread computes the
 * same value, so a relaxed race to fill it is harmless. */
static long h2_yield_us(void) {
    static _Atomic long yield_us = -1;
    long v = atomic_load_explicit(&yield_us, memory_order_relaxed);
    if (v < 0) {
        v = h2_env_long(getenv("CWIST_HTTP2_YIELD_US"), CWIST_HTTP2_YIELD_US_DEFAULT, 0);
        atomic_store_explicit(&yield_us, v, memory_order_relaxed);
    }
    return v;
}

static int h2_idle_timeout_ms(void) {
    static _Atomic int timeout_ms = 0;
    int v = atomic_load_explicit(&timeout_ms, memory_order_relaxed);
    if (v == 0) {
        v = (int)h2_env_long(getenv("CWIST_HTTP2_IDLE_TIMEOUT_MS"), CWIST_HTTP2_IDLE_TIMEOUT_MS, 1);
        atomic_store_explicit(&timeout_ms, v, memory_order_relaxed);
    }
    return v;
}

/**
 * @brief Progress deadline for a request stream waiting on client input.
 * A stream whose request body (or a header block in CONTINUATION frames)
 * makes no progress for this long is reset; the HTTP/2 counterpart of the
 * HTTP/1 body idle timeout. CWIST_HTTP2_STREAM_TIMEOUT_MS overrides the
 * default CWIST_HTTP_BODY_IDLE_TIMEOUT_MS.
 */
static uint64_t h2_stream_timeout_ms(void) {
    static _Atomic long timeout_ms = 0;
    long v = atomic_load_explicit(&timeout_ms, memory_order_relaxed);
    if (v == 0) {
        v = h2_env_long(getenv("CWIST_HTTP2_STREAM_TIMEOUT_MS"), CWIST_HTTP_BODY_IDLE_TIMEOUT_MS,
                        1);
        atomic_store_explicit(&timeout_ms, v, memory_order_relaxed);
    }
    return (uint64_t)v;
}

/**
 * @brief Grace window between sending GOAWAY on idle timeout and closing the
 * connection.
 * A client that raced a request onto the connection just as it went idle needs
 * time to see the GOAWAY and retry; closing the socket the instant GOAWAY
 * leaves makes strict clients (Firefox) surface a protocol error where
 * lenient ones silently retry.  Overridable via CWIST_HTTP2_GOAWAY_GRACE_MS.
 */
#define CWIST_HTTP2_GOAWAY_GRACE_MS_DEFAULT 2000
static int h2_goaway_grace_ms(void) {
    static _Atomic int grace_ms = -1;
    int v = atomic_load_explicit(&grace_ms, memory_order_relaxed);
    if (v < 0) {
        v = (int)h2_env_long(getenv("CWIST_HTTP2_GOAWAY_GRACE_MS"),
                             CWIST_HTTP2_GOAWAY_GRACE_MS_DEFAULT, 0);
        atomic_store_explicit(&grace_ms, v, memory_order_relaxed);
    }
    return v;
}

/**
 * @brief Maximum burst of RST_STREAM frames accepted per refill window.
 * Defaults to CWIST_HTTP2_DEFAULT_RST_BURST, overridable via
 * CWIST_HTTP2_MAX_RST_BURST (read once at first use).
 * @return RST burst budget.
 */
static uint32_t h2_max_rst_burst(void) {
    static _Atomic uint32_t val = 0;
    uint32_t v = atomic_load_explicit(&val, memory_order_relaxed);
    if (v == 0) {
        v = (uint32_t)h2_env_long(getenv("CWIST_HTTP2_MAX_RST_BURST"),
                                  CWIST_HTTP2_DEFAULT_RST_BURST, 1);
        atomic_store_explicit(&val, v, memory_order_relaxed);
    }
    return v;
}

/**
 * @brief RST_STREAM refill rate in credits per second.
 * Defaults to CWIST_HTTP2_DEFAULT_RST_RATE, overridable via
 * CWIST_HTTP2_MAX_RST_RATE (read once at first use).
 * @return RST refill rate per second.
 */
static uint32_t h2_max_rst_rate(void) {
    static _Atomic uint32_t val = 0;
    uint32_t v = atomic_load_explicit(&val, memory_order_relaxed);
    if (v == 0) {
        v = (uint32_t)h2_env_long(getenv("CWIST_HTTP2_MAX_RST_RATE"), CWIST_HTTP2_DEFAULT_RST_RATE,
                                  1);
        atomic_store_explicit(&val, v, memory_order_relaxed);
    }
    return v;
}

/**
 * @brief Burst of control / no-progress frames a connection may send.
 * Defaults to CWIST_HTTP2_DEFAULT_CTRL_BURST, overridable via
 * CWIST_HTTP2_MAX_CTRL_BURST (read once at first use).
 */
static uint32_t h2_max_ctrl_burst(void) {
    static _Atomic uint32_t val = 0;
    uint32_t v = atomic_load_explicit(&val, memory_order_relaxed);
    if (v == 0) {
        v = (uint32_t)h2_env_long(getenv("CWIST_HTTP2_MAX_CTRL_BURST"),
                                  CWIST_HTTP2_DEFAULT_CTRL_BURST, 1);
        atomic_store_explicit(&val, v, memory_order_relaxed);
    }
    return v;
}

/**
 * @brief Refill rate, per second, of the control-frame budget.
 * Defaults to CWIST_HTTP2_DEFAULT_CTRL_RATE, overridable via
 * CWIST_HTTP2_MAX_CTRL_RATE (read once at first use).
 */
static uint32_t h2_max_ctrl_rate(void) {
    static _Atomic uint32_t val = 0;
    uint32_t v = atomic_load_explicit(&val, memory_order_relaxed);
    if (v == 0) {
        v = (uint32_t)h2_env_long(getenv("CWIST_HTTP2_MAX_CTRL_RATE"),
                                  CWIST_HTTP2_DEFAULT_CTRL_RATE, 1);
        atomic_store_explicit(&val, v, memory_order_relaxed);
    }
    return v;
}

/**
 * @brief Request-body bytes one connection may hold buffered at once.
 * Without a budget 100 streams could hold CWIST_HTTP_MAX_BODY_SIZE each
 * (#1575). h2_upload_credit() returns stream credit only for bytes that fit,
 * so a body waits for its turn (#1629). DATA that still pushes the
 * connection past the budget resets its stream with REFUSED_STREAM. Defaults
 * to the HTTP/3 per-connection budget; CWIST_HTTP2_CONN_BODY_BUDGET
 * overrides it (bytes, read once).
 */
#define CWIST_HTTP2_CONN_BODY_BUDGET_DEFAULT ((long)32 * 1024 * 1024)
static size_t h2_conn_body_budget(void) {
    static _Atomic long budget = 0;
    long v = atomic_load_explicit(&budget, memory_order_relaxed);
    if (v == 0) {
        v = h2_env_long(getenv("CWIST_HTTP2_CONN_BODY_BUDGET"),
                        CWIST_HTTP2_CONN_BODY_BUDGET_DEFAULT, 1);
        atomic_store_explicit(&budget, v, memory_order_relaxed);
    }
    return (size_t)v;
}

/**
 * @brief Route handlers one connection may have running (or waiting for a
 * handler thread) at once (#1583).
 * Handlers run on the shared handler pool, never on the connection thread.
 * Without a per-connection bound one client could occupy the whole pool with
 * the up to CWIST_HTTP2_MAX_CONCURRENT_STREAMS streams it may open; further
 * completed requests of the connection wait on it, in order, until one of
 * its handlers returns. CWIST_HTTP2_CONN_HANDLERS overrides the default.
 */
#define CWIST_HTTP2_CONN_HANDLERS_DEFAULT 16
static uint32_t h2_conn_handlers(void) {
    static _Atomic uint32_t val = 0;
    uint32_t v = atomic_load_explicit(&val, memory_order_relaxed);
    if (v == 0) {
        long n =
            h2_env_long(getenv("CWIST_HTTP2_CONN_HANDLERS"), CWIST_HTTP2_CONN_HANDLERS_DEFAULT, 1);
        if (n > CWIST_HTTP2_MAX_CONCURRENT_STREAMS) n = CWIST_HTTP2_MAX_CONCURRENT_STREAMS;
        v = (uint32_t)n;
        atomic_store_explicit(&val, v, memory_order_relaxed);
    }
    return v;
}

/**
 * @brief Upper bound for the HTTP/2 handler pool of a process (#1583).
 * The pool starts a thread when queued handler calls outnumber idle threads,
 * up to this many; CWIST_HTTP2_HANDLER_THREADS overrides the default.
 */
#define CWIST_HTTP2_HANDLER_THREADS_DEFAULT 256
#define CWIST_HTTP2_HANDLER_THREADS_CAP 2048
static size_t h2_handler_threads_max(void) {
    static _Atomic long val = 0;
    long v = atomic_load_explicit(&val, memory_order_relaxed);
    if (v == 0) {
        v = h2_env_long(getenv("CWIST_HTTP2_HANDLER_THREADS"), CWIST_HTTP2_HANDLER_THREADS_DEFAULT,
                        1);
        if (v > CWIST_HTTP2_HANDLER_THREADS_CAP) v = CWIST_HTTP2_HANDLER_THREADS_CAP;
        atomic_store_explicit(&val, v, memory_order_relaxed);
    }
    return (size_t)v;
}

/* --- Stream & Connection State --- */

typedef struct h2_conn h2_conn;
typedef struct h2_async_node h2_async_node;

/* Refcounted live SSE handle bridging cwist_sse_stream_t to an HTTP/2 stream.
 * All frame writes run on the HTTP/2 connection thread via the async queue;
 * `dead` is flipped when the stream or connection goes away so senders stop. */
struct cwist_h2_sse_handle {
    _Atomic int refs;
    _Atomic int dead;
    cwist_h2_async_queue *q;
    uint32_t stream_id;
    bool head_only;
    size_t pending_bytes; /* queued H2_SSE_OP_DATA bytes; guarded by q->mu */
};

typedef enum {
    H2_SSE_OP_NONE = 0,
    H2_SSE_OP_OPEN = 1,
    H2_SSE_OP_DATA = 2,
    H2_SSE_OP_CLOSE = 3,
} h2_sse_op_t;

static struct cwist_h2_sse_handle *cwist_h2_sse_handle_acquire(struct cwist_h2_sse_handle *h) {
    if (h) atomic_fetch_add_explicit(&h->refs, 1, memory_order_relaxed);
    return h;
}

static void cwist_h2_sse_handle_release(struct cwist_h2_sse_handle *h) {
    if (!h) return;
    if (atomic_fetch_sub_explicit(&h->refs, 1, memory_order_acq_rel) != 1) return;
    if (h->q) cwist_h2_async_queue_release(h->q);
    cwist_free(h);
}

typedef struct cwist_h2_stream {
    uint32_t stream_id;
    cwist_http_request *req;
    /* Adaptive flow control (send: peer-advertised credit; receive: our
     * advertised credit).  Replaces the old hand-rolled window ints. */
    cwist_http2_stream_flow_control fc;
    bool send_aborted;       /* RST_STREAM received while sending */
    int fc_waiters;          /* handler threads parked in h2_fc_wait_credit */
    bool fc_detached;        /* stream removed / connection tearing down */
    uint8_t recv_xor;      /* running XOR of received DATA payload bytes */
    uint8_t send_xor;      /* running XOR of sent DATA payload bytes */
    cwist_seq_assembler_t *body_assembler; /* reorders sequenced DATA chunks */
    h2_conn *hc;           /* owning connection (for hook-driven sends) */
    void *hook_ctx;        /* non-NULL when a stream hook owns this stream */
    bool hook_offered;     /* on_headers already consulted for this stream */
    cwist_http_response *response;
    h2_async_node *async_response;
    bool has_content_length;
    bool expectation_failed;
    bool rejected; /* Rejected before END_STREAM (e.g. paused 417). */
    /* Announced body size.  Kept on the stream because a hook that takes
     * the stream also takes the request object (s->req becomes NULL). */
    size_t content_length;
    size_t received_content;
    size_t response_sent;
    uint32_t response_chunk_index;
    uint32_t response_total_chunks;
    uint16_t response_chunk_payload;
    bool response_headers_sent;
    bool is_head_request;
    /* Pending response goes out as plain DATA even on a sequenced-data
     * connection (server push). */
    bool standard_data;
    bool remote_closed; /* END_STREAM received: half-closed (remote) */
    /* The request went to a route handler (h2_dispatch): the handler thread
     * owns it (req is NULL) and the response arrives on the async queue. */
    bool dispatched;
    /* Monotonic ms by which a request stream still waiting on client input
     * must see body progress (h2_stream_timeout_ms); 0 for other streams. */
    uint64_t input_deadline_ms;
    /* Request-body bytes this stream charged to hc->body_buffered. */
    size_t body_charged;
    /* Hook-taken or sequenced stream: the full receive window was granted. */
    bool window_raised;
    /* Live SSE stream state (owned by the connection thread). */
    struct cwist_h2_sse_handle *sse_handle;
    char *sse_buf;
    size_t sse_buf_len;
    size_t sse_buf_cap;
    size_t sse_buf_sent;
    bool sse_eof;
    struct cwist_h2_stream *next;
    struct cwist_h2_stream *hash_next;
} h2_stream;

/* HPACK dynamic table entry (RFC 7541 section 4), one allocation holding
 * both NUL-terminated strings. Lengths are stored so a reference costs O(1)
 * instead of a strlen() over a value of up to 4 KiB (#1526). */
typedef struct h2_hpack_entry {
    const char *name;
    const char *value;
    size_t name_len;
    size_t value_len;
    size_t size; /* name_len + value_len + 32 (RFC 7541 section 4.1) */
    char data[];
} h2_hpack_entry;

/* Every entry costs at least 32 bytes and the table never exceeds the
 * CWIST_HTTP2_HEADER_TABLE_SIZE we advertise, so a fixed ring holds it. */
#define H2_HPACK_MAX_ENTRIES (CWIST_HTTP2_HEADER_TABLE_SIZE / 32)

/* --- Async defer completion queue ---
 *
 * Responses of route handlers (h2_job) and of deferred exchanges: the
 * thread that finishes one only enqueues the (stream_id, req, res) node and
 * pokes the wake fd; the connection thread drains the queue and does HPACK
 * encoding + frame writes itself, preserving single-threaded HPACK dynamic
 * table and flow-control integrity. Push requests of running handlers take
 * the same path. refs: one held by the connection, one per in-flight
 * cwist_async handle (acquired in cwist_async_defer), one per handler job. */
/* A server push requested by a route handler (cwist_http2_push_resource).
 * It lives on the handler's stack: the handler waits under the queue mutex
 * until the connection thread has run it and set done. */
typedef struct h2_push_cmd {
    const char *authority;
    const char *path;
    const char *content_type;
    const unsigned char *data;
    size_t data_len;
    int result;
    bool done;
} h2_push_cmd;

struct h2_async_node {
    uint32_t stream_id;
    cwist_http_request *req;
    cwist_http_response *send; /* response to transmit (final_res); NULL with
                                * no push: reset the stream (handler failed) */
    cwist_http_response *res;  /* handler's response (request arena) */
    bool send_owned;           /* send came from respond_with */
    h2_push_cmd *push;         /* non-NULL: a push request, not a response */
    h2_sse_op_t sse_op;        /* non-zero: live SSE command for stream_id */
    struct cwist_h2_sse_handle *sse_handle;
    char *sse_data;
    size_t sse_len;
    bool sse_head_only;
    struct h2_async_node *next;
};

/* A completed request on its way to a route handler (#1583). The handler
 * runs on the shared handler pool; only the connection thread writes frames
 * and changes the stream table, so the handler hands its response back
 * through the connection's async queue. A job holds a reference on that
 * queue, and the connection waits for its jobs before it is torn down, so
 * req->https_conn and req->client_fd stay valid while the handler runs. */
typedef struct h2_job {
    struct h2_job *next;
    cwist_h2_async_queue *q;
    cwist_http2_request_handler_func handler;
    void *user_ctx;
    cwist_http_request *req;
    uint32_t stream_id;
    bool has_tls;      /* tls: negotiated parameters, read on the connection */
    cwist_tls_info tls; /* thread, for cwist_http_request_tls_info() */
} h2_job;

struct cwist_h2_async_queue {
    int wake_rd;            /* read side: eventfd (Linux) or pipe */
    int wake_wr;            /* write side (same as wake_rd for eventfd) */
    pthread_mutex_t mu;
    /* Broadcast when a push request completes and when jobs_active drops
     * to zero. */
    pthread_cond_t cond;
    h2_async_node *head;
    h2_async_node *tail;
    _Atomic bool has_items; /* head != NULL; lets the loop skip the lock */
    bool closed;            /* connection tore down: enqueue discards */
    _Atomic int refs;
    /* Handler jobs of this connection, guarded by mu: jobs_active are
     * running or queued on the handler pool (at most h2_conn_handlers());
     * the rest wait in the backlog, in arrival order. */
    uint32_t jobs_active;
    h2_job *backlog;
    h2_job *backlog_tail;
};

/**
 * @brief Destroy a deferred-response queue node and everything it owns.
 * Frees the send response (when separately owned), the handler response, and
 * the request, then the node itself.  Thread-safe: only called when no other
 * party holds the node.
 * @param n Node to discard; must not be on a queue.
 */
static void h2_async_node_discard(h2_async_node *n) {
    if (n->sse_data) cwist_free(n->sse_data);
    if (n->sse_handle) {
        if (n->sse_op == H2_SSE_OP_OPEN)
            atomic_store_explicit(&n->sse_handle->dead, 1, memory_order_release);
        cwist_h2_sse_handle_release(n->sse_handle);
    }
    if (n->send_owned && n->send && n->send != n->res) cwist_http_response_destroy(n->send);
    if (n->res) cwist_http_response_destroy(n->res);
    if (n->req) cwist_http_request_destroy(n->req);
    cwist_free(n);
}

/**
 * @brief Create the deferred-response completion queue.
 * Allocates the queue and its wake descriptor (eventfd on Linux, a pipe
 * elsewhere), both non-blocking.  The queue is born with one reference held
 * by the connection.
 * @return Newly allocated queue, or NULL on allocation or descriptor failure.
 */
static cwist_h2_async_queue *cwist_h2_async_queue_create(void) {
    cwist_h2_async_queue *q = (cwist_h2_async_queue *)cwist_alloc(sizeof(*q));
    if (!q) return NULL;
    memset(q, 0, sizeof(*q));
    q->wake_rd = -1;
    q->wake_wr = -1;
    if (pthread_mutex_init(&q->mu, NULL) != 0) {
        cwist_free(q);
        return NULL;
    }
    if (pthread_cond_init(&q->cond, NULL) != 0) {
        pthread_mutex_destroy(&q->mu);
        cwist_free(q);
        return NULL;
    }
    atomic_init(&q->refs, 1);
    atomic_init(&q->has_items, false);
#ifdef __linux__
    q->wake_rd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    q->wake_wr = q->wake_rd;
#else
    int pfds[2];
    if (pipe(pfds) == 0) {
        for (int i = 0; i < 2; i++) {
            int fl = fcntl(pfds[i], F_GETFL, 0);
            if (fl >= 0) (void)fcntl(pfds[i], F_SETFL, fl | O_NONBLOCK);
            int fd_fl = fcntl(pfds[i], F_GETFD, 0);
            if (fd_fl >= 0) (void)fcntl(pfds[i], F_SETFD, fd_fl | FD_CLOEXEC);
        }
        q->wake_rd = pfds[0];
        q->wake_wr = pfds[1];
    }
#endif
    if (q->wake_rd < 0) {
        /* Responses reach the connection only through this queue, so a
         * queue the connection cannot wait on is no queue. */
        pthread_cond_destroy(&q->cond);
        pthread_mutex_destroy(&q->mu);
        cwist_free(q);
        return NULL;
    }
    /* Explicit queue refs can outlive the connection thread's TLS GC. */
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(q);
    return q;
}

/**
 * @brief Take an additional reference on the queue (for an in-flight
 * cwist_async handle).
 * @param q Queue to retain; NULL is tolerated.
 * @return @p q.
 */
cwist_h2_async_queue *cwist_h2_async_queue_acquire(cwist_h2_async_queue *q) {
    if (q) atomic_fetch_add_explicit(&q->refs, 1, memory_order_relaxed);
    return q;
}

/**
 * @brief Drop a reference on the queue.
 * On the last reference: closes the wake descriptors, destroys the mutex, and
 * frees the queue.  Callers must not enqueue after close().
 * @param q Queue to release; NULL is tolerated.
 */
void cwist_h2_async_queue_release(cwist_h2_async_queue *q) {
    if (!q) return;
    if (atomic_fetch_sub_explicit(&q->refs, 1, memory_order_acq_rel) != 1) return;
    if (q->wake_rd >= 0) close(q->wake_rd);
    if (q->wake_wr >= 0 && q->wake_wr != q->wake_rd) close(q->wake_wr);
    pthread_cond_destroy(&q->cond);
    pthread_mutex_destroy(&q->mu);
    cwist_free(q);
}

/* Publish @p n on the queue and wake the connection thread. Caller holds
 * q->mu and checked q->closed. */
static void h2_async_queue_push_locked(cwist_h2_async_queue *q, h2_async_node *n) {
    n->next = NULL;
    if (q->tail)
        q->tail->next = n;
    else
        q->head = n;
    q->tail = n;
    atomic_store_explicit(&q->has_items, true, memory_order_release);
    /* Wake while holding mu: after close()+release the fds may be recycled,
     * and closed is flipped under the same mutex before fds are closed. */
    if (q->wake_wr >= 0) {
        uint64_t one = 1;
        ssize_t w = write(q->wake_wr, &one, sizeof(one));
        (void)w; /* EAGAIN: counter already non-zero, fd stays readable */
    }
}

/* Answer a push request with @p result and wake its handler. Caller holds
 * q->mu; @p n lives on the handler's stack and must not be touched after. */
static void h2_push_complete_locked(cwist_h2_async_queue *q, h2_async_node *n, int result) {
    n->push->result = result;
    n->push->done = true;
    pthread_cond_broadcast(&q->cond);
}

/* Drop a detached list of queue nodes: responses are discarded, push
 * requests are answered with failure. */
static void h2_async_nodes_drop(cwist_h2_async_queue *q, h2_async_node *list) {
    h2_async_node *responses = NULL;
    pthread_mutex_lock(&q->mu);
    while (list) {
        h2_async_node *next = list->next;
        if (list->sse_op == H2_SSE_OP_DATA && list->sse_handle && list->sse_len > 0) {
            list->sse_handle->pending_bytes -= list->sse_len;
        }
        if (list->push) {
            h2_push_complete_locked(q, list, -1);
        } else {
            list->next = responses;
            responses = list;
        }
        list = next;
    }
    pthread_mutex_unlock(&q->mu);
    while (responses) {
        h2_async_node *next = responses->next;
        h2_async_node_discard(responses);
        responses = next;
    }
}

/* Worker-thread entry point: enqueue the finished exchange and wake the
 * connection thread.  After connection teardown (closed) the node is
 * discarded without sending. */
int cwist_h2_async_queue_enqueue(cwist_h2_async_queue *q, uint32_t stream_id,
                                 cwist_http_request *req, cwist_http_response *send,
                                 cwist_http_response *res, bool send_owned) {
    if (!q) return -1;
    h2_async_node *n = (h2_async_node *)cwist_alloc(sizeof(*n));
    if (!n) {
        /* Enqueue consumes the exchange even when staging fails. Its
         * producer already relinquished ownership before calling us. */
        if (send_owned && send && send != res) cwist_http_response_destroy(send);
        cwist_http_response_destroy(res);
        cwist_http_request_destroy(req);
        return -1;
    }
    n->stream_id = stream_id;
    n->req = req;
    n->send = send;
    n->res = res;
    n->send_owned = send_owned;
    n->push = NULL;
    n->next = NULL;
    pthread_mutex_lock(&q->mu);
    if (q->closed) {
        pthread_mutex_unlock(&q->mu);
        h2_async_node_discard(n);
        return -1;
    }
    /* The connection may drain immediately after the mutex is released;
     * producer TLS sweeping must no longer own this published node. */
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(n);
    h2_async_queue_push_locked(q, n);
    pthread_mutex_unlock(&q->mu);
    return 0;
}

/**
 * @brief Wake descriptor to poll from the connection's event loop.
 * @param q Queue to query.
 * @return Read side of the wake fd, or -1 when @p q is NULL or has none.
 */
static int cwist_h2_async_queue_fd(const cwist_h2_async_queue *q) {
    return q ? q->wake_rd : -1;
}

static void h2_job_discard(h2_job *j);
static void h2w_withdraw(cwist_h2_async_queue *q);

/* Stop accepting completions, discard everything still queued (the worker
 * already gave up ownership of req/res), fail pending push requests and drop
 * handler jobs that have not started, in the backlog and on the handler pool.
 * Handlers still running learn it on their next SSE send or push. */
static void h2_async_queue_stop(cwist_h2_async_queue *q) {
    pthread_mutex_lock(&q->mu);
    q->closed = true;
    h2_async_node *list = q->head;
    q->head = q->tail = NULL;
    atomic_store_explicit(&q->has_items, false, memory_order_relaxed);
    h2_job *backlog = q->backlog;
    q->backlog = q->backlog_tail = NULL;
    bool active = q->jobs_active > 0;
    pthread_mutex_unlock(&q->mu);
    h2_async_nodes_drop(q, list);
    while (backlog) {
        h2_job *next = backlog->next;
        h2_job_discard(backlog);
        backlog = next;
    }
    if (active) h2w_withdraw(q);
}

/* Whether the connection of @p q stopped it. */
static bool h2_async_queue_closed(cwist_h2_async_queue *q) {
    pthread_mutex_lock(&q->mu);
    bool closed = q->closed;
    pthread_mutex_unlock(&q->mu);
    return closed;
}

/* Connection teardown: stop the queue and wait for the handlers that are
 * running. A handler may still use req->https_conn and req->client_fd, so the
 * connection must outlive it (#1583). */
static void cwist_h2_async_queue_close(cwist_h2_async_queue *q) {
    h2_async_queue_stop(q);
    pthread_mutex_lock(&q->mu);
    while (q->jobs_active > 0) pthread_cond_wait(&q->cond, &q->mu);
    pthread_mutex_unlock(&q->mu);
}

/* --- Route handler pool (#1583) ---
 *
 * The frame loop never runs a route handler itself: a slow handler would
 * hold back every other stream, PING ACK and WINDOW_UPDATE of the
 * connection. A completed request becomes an h2_job that one of these
 * threads runs. The handler thread touches only the request it owns; it
 * hands the response, and any server push it asks for, back to the
 * connection thread through the connection's async queue, so HPACK, flow
 * control, frame writes and the stream table stay with the connection
 * thread. The pool starts threads on demand up to h2_handler_threads_max()
 * and keeps them for the life of the process, as the HTTPS pool keeps the
 * threads that ran handlers before. */

/* The queue whose job this thread is running a handler for, so
 * cwist_http2_push_resource() can tell a handler of that connection from
 * any other caller. */
static __thread cwist_h2_async_queue *t_h2_job_q;

static struct {
    pthread_mutex_t mu;
    pthread_cond_t cond;
    h2_job *head;
    h2_job *tail;
    size_t queued;
    size_t idle;
    size_t nthreads;
} g_h2w = {.mu = PTHREAD_MUTEX_INITIALIZER, .cond = PTHREAD_COND_INITIALIZER};
static pthread_once_t g_h2w_once = PTHREAD_ONCE_INIT;

static void h2w_atfork_prepare(void) {
    pthread_mutex_lock(&g_h2w.mu);
}

static void h2w_atfork_parent(void) {
    pthread_mutex_unlock(&g_h2w.mu);
}

/* A forked child has none of the parent's pool threads, and queued jobs
 * belong to the parent's connections: start from an empty pool. */
static void h2w_atfork_child(void) {
    g_h2w.head = g_h2w.tail = NULL;
    g_h2w.queued = g_h2w.idle = g_h2w.nthreads = 0;
    pthread_mutex_init(&g_h2w.mu, NULL);
    pthread_cond_init(&g_h2w.cond, NULL);
}

static void h2w_init_once(void) {
    pthread_atfork(h2w_atfork_prepare, h2w_atfork_parent, h2w_atfork_child);
}

/**
 * @brief Free a handler job that will not run, with its request.
 * The request was disowned when the job was made, so any thread may free it.
 */
static void h2_job_discard(h2_job *j) {
    cwist_http_request_destroy(j->req);
    cwist_h2_async_queue_release(j->q);
    cwist_free(j);
}

/**
 * @brief Run the route handler of @p j and hand its response to the
 * connection thread.
 * A deferred response (cwist_async_defer) reaches the same queue when its
 * producer completes it; dispatch is acknowledged here, on the thread the
 * handler ran on, as the deferral handoff requires. Everything handed over
 * is disowned first so a full-GC sweep of this thread cannot free it.
 */
static void h2_job_run(h2_job *j) {
    cwist_h2_async_queue *q = j->q;
    cwist_http_request *req = j->req;
    j->req = NULL;
    cwist_http_response *res = cwist_http_response_create_in_arena(req->arena);
    if (!res) {
        /* No response object: the connection thread resets the stream. */
        cwist_h2_async_queue_enqueue(q, j->stream_id, req, NULL, NULL, false);
        return;
    }
    cwist_h2_async_queue *prev_q = t_h2_job_q;
    t_h2_job_q = q;
    if (j->has_tls) cwist_tls_info_h2_set(req, j->tls.version, j->tls.group);
    j->handler(j->user_ctx, req, res);
    if (j->has_tls) cwist_tls_info_h2_clear();
    t_h2_job_q = prev_q;
    if (req->upgraded) {
        /* Live SSE (or another stream-level handoff) took ownership of the
         * HTTP/2 stream response; discard the unused req/res objects unless
         * a deferred async handle now owns them. */
        cwist_async *deferred = cwist_async_dispatch_take(res);
        if (deferred) {
            cwist_async_dispatch_ack(deferred);
            return;
        }
        cwist_http_response_destroy(res);
        cwist_http_request_destroy(req);
        return;
    }
    cwist_async *deferred = cwist_async_dispatch_take(res);
    if (deferred) {
        /* req/res now belong to the cwist_async handle. */
        cwist_async_dispatch_ack(deferred);
        return;
    }
    cwist_http_async_disown_request(req);
    cwist_http_async_disown_response(res);
    cwist_h2_async_queue_enqueue(q, j->stream_id, req, res, res, false);
}

/**
 * @brief Retire a finished job and pick the next one of its connection.
 * @return The connection's oldest backlog job, which takes over the
 *         finished job's slot, or NULL.
 */
static h2_job *h2_job_finish(h2_job *j) {
    cwist_h2_async_queue *q = j->q;
    h2_job *next = NULL;
    pthread_mutex_lock(&q->mu);
    if (q->backlog) {
        next = q->backlog;
        q->backlog = next->next;
        if (!q->backlog) q->backlog_tail = NULL;
        next->next = NULL;
    } else if (--q->jobs_active == 0) {
        /* Teardown waits for this. */
        pthread_cond_broadcast(&q->cond);
    }
    pthread_mutex_unlock(&q->mu);
    cwist_free(j);
    cwist_h2_async_queue_release(q);
    return next;
}

/* Retire a job without running its handler; returns what h2_job_finish()
 * returns. */
static h2_job *h2_job_drop(h2_job *j) {
    cwist_http_request_destroy(j->req);
    j->req = NULL;
    return h2_job_finish(j);
}

static void h2w_enqueue_locked(h2_job *j) {
    j->next = NULL;
    if (g_h2w.tail)
        g_h2w.tail->next = j;
    else
        g_h2w.head = j;
    g_h2w.tail = j;
    g_h2w.queued++;
}

/**
 * @brief Drop the jobs of a stopped connection that no handler thread took.
 * Its teardown waits for its jobs. One that is only queued can sit behind the
 * handlers of other connections, such as SSE handlers that run until their own
 * connection closes. During a shutdown the thread that would close that
 * connection can be the one that waits here.
 * @param q Queue of the connection; closed, so it gets no new jobs.
 */
static void h2w_withdraw(cwist_h2_async_queue *q) {
    h2_job *mine = NULL;
    pthread_mutex_lock(&g_h2w.mu);
    h2_job **pp = &g_h2w.head;
    g_h2w.tail = NULL;
    while (*pp) {
        h2_job *j = *pp;
        if (j->q == q) {
            *pp = j->next;
            g_h2w.queued--;
            j->next = mine;
            mine = j;
        } else {
            g_h2w.tail = j;
            pp = &j->next;
        }
    }
    pthread_mutex_unlock(&g_h2w.mu);
    while (mine) {
        h2_job *next = mine->next;
        (void)h2_job_drop(mine); /* the backlog is empty: no job follows */
        mine = next;
    }
}

static void *h2w_main(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_h2w.mu);
    for (;;) {
        while (!g_h2w.head) {
            g_h2w.idle++;
            pthread_cond_wait(&g_h2w.cond, &g_h2w.mu);
            g_h2w.idle--;
        }
        h2_job *j = g_h2w.head;
        g_h2w.head = j->next;
        if (!g_h2w.head) g_h2w.tail = NULL;
        g_h2w.queued--;
        pthread_mutex_unlock(&g_h2w.mu);

        /* The connection may have stopped after this job left the queue. */
        h2_job *next = NULL;
        if (h2_async_queue_closed(j->q)) {
            next = h2_job_drop(j);
        } else {
            h2_job_run(j);
            next = h2_job_finish(j);
        }

        pthread_mutex_lock(&g_h2w.mu);
        /* The connection's next job goes behind the jobs of other
         * connections already waiting, so one busy connection cannot keep
         * this thread to itself. The check runs under g_h2w.mu: a connection
         * that stops after it still finds the job in h2w_withdraw(). */
        if (next && h2_async_queue_closed(next->q)) {
            pthread_mutex_unlock(&g_h2w.mu);
            (void)h2_job_drop(next);
            pthread_mutex_lock(&g_h2w.mu);
        } else if (next) {
            h2w_enqueue_locked(next);
        }
    }
    return NULL;
}

/**
 * @brief Queue @p j on the handler pool, starting a thread when queued jobs
 * outnumber idle threads.
 * @return false when the pool has no thread and none could be started; the
 *         caller then still owns @p j.
 */
static bool h2w_submit(h2_job *j) {
    pthread_once(&g_h2w_once, h2w_init_once);
    pthread_mutex_lock(&g_h2w.mu);
    h2w_enqueue_locked(j);
    if (g_h2w.queued > g_h2w.idle && g_h2w.nthreads < h2_handler_threads_max()) {
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) == 0) {
            pthread_t tid;
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&tid, &attr, h2w_main, NULL) == 0) g_h2w.nthreads++;
            pthread_attr_destroy(&attr);
        }
    }
    if (g_h2w.nthreads == 0) {
        /* No thread ever started, so nothing else is queued either. */
        g_h2w.head = g_h2w.tail = NULL;
        g_h2w.queued = 0;
        pthread_mutex_unlock(&g_h2w.mu);
        return false;
    }
    pthread_cond_signal(&g_h2w.cond);
    pthread_mutex_unlock(&g_h2w.mu);
    return true;
}

/* Power-of-two chained hash bucket count for O(1) stream lookup by ID. */
#define H2_STREAM_BUCKETS 128u

static inline size_t h2_stream_bucket_index(uint32_t stream_id) {
    return (size_t)((stream_id >> 1) & (H2_STREAM_BUCKETS - 1u));
}

typedef struct h2_conn {
    cwist_https_connection *conn;
    h2_stream *streams;
    h2_stream *stream_buckets[H2_STREAM_BUCKETS];
    uint32_t peer_max_frame_size;
    uint32_t peer_initial_window_size;
    uint32_t peer_max_concurrent_streams;
    bool peer_max_concurrent_streams_set;
    /* Peer SETTINGS_MAX_HEADER_LIST_SIZE (RFC 9113 section 6.5.2); UINT64_MAX
     * means unlimited (the protocol default until the peer advertises 0x6). */
    _Atomic uint64_t peer_max_header_list_size;
    bool peer_enable_push;
    /* RFC 8441 Extended CONNECT: server advertisement and peer setting. */
    bool enable_connect_protocol;
    bool peer_enable_connect_protocol;
    /* The peer's SETTINGS arrived (the first frame must be SETTINGS, RFC 9113
     * section 3.4). */
    bool peer_settings_seen;
    /* The peer lowered SETTINGS_HEADER_TABLE_SIZE below the 4096 the encoder
     * starts with. The encoder never inserts into the dynamic table, so it
     * then opens every header block with a size update to 0 (RFC 7541
     * sections 4.2 and 6.3): always within the limit, and in every block so
     * the update cannot land behind a block another thread sent first. */
    _Atomic bool hpack_size_update;
    _Atomic uint32_t next_server_stream_id;
    /* Connection-level adaptive flow control: tracks both our advertised
     * receive credit and the peer-advertised send credit, auto-tunes the
     * receive target from PING-measured RTT, and paces sends once RTT is
     * known. */
    cwist_http2_flow_control fc;
    bool pacing_waiting;
    /* A response stopped at CWIST_HTTP2_SEND_QUANTUM with credit left. */
    bool send_more;
    /* Largest connection send window seen: what the peer lets us have in
     * flight, whatever part of it is in use now. */
    uint32_t peak_send_window;
    uint64_t ping_sent_us;
    unsigned char ping_payload[8];
    bool ping_outstanding;
    /* Sampling goes on: the last PING was answered while streams were open. */
    bool rtt_sampling;
    uint32_t rtt_pings; /* credits for our own PINGs (h2_sample_rtt) */
    uint64_t rtt_refill_ms;
    /* Userspace frame batching: outgoing frames accumulate here and flush on
     * size threshold or before any blocking wait, cutting per-frame write /
     * SSL_write syscalls for both h2c and TLS. */
    unsigned char *out_buf;
    size_t out_len;
    size_t out_cap;
    unsigned char *cont_buf;
    size_t cont_len;
    size_t cont_cap;
    uint32_t cont_stream_id;
    bool expecting_continuation;
    bool cont_end_stream;
    bool cont_is_new;
    bool sequenced_data;   /* CWIST extension: DATA frames carry seq chunks */
    uint32_t last_processed_stream_id;
    /* We sent GOAWAY; goaway_last_id is the last stream id it announced.
     * Streams the peer opens above it are refused (RFC 9113 section 6.8),
     * and the idle deadline no longer applies: the GOAWAY grace window
     * decides when the connection closes. */
    bool goaway_sent;
    uint32_t goaway_last_id;
    /* The peer sent GOAWAY(NO_ERROR): it opens no new streams, but still
     * expects answers on the ones it opened (RFC 9113 section 6.8). The
     * connection closes once those are done. */
    bool peer_goaway;
    /* Monotonic ms of the last frame that made progress. PING, SETTINGS,
     * PRIORITY, unknown frames, empty DATA, and WINDOW_UPDATE with no stream
     * open do not count, so they cannot hold an idle connection open. */
    _Atomic uint64_t last_activity;
    /* Deadline for a header block that continues in CONTINUATION frames. */
    uint64_t cont_deadline_ms;
    /* How long input still goes before a deadline of a request that passed
     * (H2_RESUME_GRACE_MS); 0 while none did. */
    uint64_t overdue_until_ms;
    /* Input that arrived only in part: the client preface, a frame header or a
     * frame payload. It stays here until the rest arrives, so the session can
     * leave its thread in the middle of a frame (h2_rx_fill). */
    unsigned char rx_head[CWIST_HTTP2_CONNECTION_PREFACE_LEN];
    size_t rx_head_len;
    unsigned char *rx_payload;
    size_t rx_payload_len;
    /* Deadline for the rest of that input; 0 while none is pending. */
    uint64_t rx_deadline_ms;
    size_t rx_progress; /* bytes since the deadline last moved */
    /* Bytes since the thread last waited for more of a request (h2_rx_linger). */
    size_t rx_burst;
    bool rx_body; /* body bytes arrived since the loop last looked */
    bool preface_done;
    bool preface_stopping; /* shutdown began before the preface was complete */
    /* HPACK decoder dynamic table state (RFC 7541 section 4): a ring of
     * hpack_count entries, hpack_ring[hpack_newest] the most recent
     * (dynamic index 62), so any index resolves in O(1). */
    h2_hpack_entry *hpack_ring[H2_HPACK_MAX_ENTRIES];
    uint32_t hpack_newest;
    uint32_t hpack_count;
    h2_stream *stream_pool;
    size_t stream_pool_count;
    uint32_t hpack_size;
    uint32_t hpack_capacity;
    /* Number of currently open streams by initiator (RFC 9113 section 5.1.2):
     * client-initiated (odd) streams are enforced against
     * CWIST_HTTP2_MAX_CONCURRENT_STREAMS; server-initiated (even) push streams
     * are tracked separately against peer_max_concurrent_streams. */
    uint32_t active_client_streams;
    uint32_t active_server_streams;
    /* Request-body bytes buffered by this connection's streams, bounded by
     * h2_conn_body_budget() (#1575). Released when a stream is removed. */
    size_t body_buffered;
    /* An upload may need more stream credit / waits for budget (#1629). */
    bool upload_check;
    bool upload_waiting;
    /* Recently reset-by-us stream IDs. RFC 9113 section 5.1: frames that
     * arrive on a stream after we sent RST_STREAM are ignored, while frames
     * on a stream the peer closed are a STREAM_CLOSED error. */
    uint32_t local_reset_ids[32];
    uint32_t local_reset_pos;
    /* True when a header block was refused (stream limit) but its
     * CONTINUATION frames must still be consumed and discarded. */
    bool cont_discard;
    uint32_t cont_frame_count;
    /* Token bucket budget for Rapid Reset (CVE-2023-44487) and control frames */
    uint32_t rst_budget;
    uint64_t rst_last_refill_ms;
    uint32_t ping_budget;
    uint64_t ping_last_refill_ms;
    /* Control / no-progress frame bucket (#1536). */
    uint32_t ctrl_budget;
    uint64_t ctrl_last_refill_ms;
    /* WINDOW_UPDATE credit earned by the DATA we sent (#1627): bumped by
     * every sender (handler threads too), spent by the dispatcher. */
    _Atomic uint64_t wu_credit_earned;
    uint64_t wu_credit_spent;
    /* Token bucket for *outbound* server-initiated RST_STREAM ("Made You Reset"
     * mitigation, issue #97).  Mirrors the inbound rst_budget so an attacker
     * who holds 100 concurrent streams open and floods HEADERS can't drive
     * unbounded RST_STREAM writes from the server. */
    uint32_t out_rst_budget;
    uint64_t out_rst_last_refill_ms;
    /* Optional stream hooks (gRPC incremental delivery).  hook_ctx is the
     * per-connection context from hooks->on_conn_open (or user_ctx). */
    const cwist_http2_stream_hooks *hooks;
    void *hook_ctx;
    /* Serializes the outbound batch buffer between the dispatcher loop and
     * hook-taken stream handler threads that emit frames directly. */
    pthread_mutex_t out_mu;
    bool out_mu_init;
    /* An SSL object may be used by one thread at a time (BoringSSL ssl.h).
     * The dispatcher reads while hook-taken handler threads flush frames,
     * so every SSL call on the connection, together with the SSL_get_error
     * that classifies its result, runs under ssl_mu. TLS sockets are
     * non-blocking here, so the lock is never held across a wait. */
    pthread_mutex_t ssl_mu;
    bool ssl_mu_init;
    /* Send-credit rendezvous for hook-taken handler threads: the dispatcher
     * owns socket reads, so a handler thread that runs out of send window
     * parks on fc_cond and is woken when the dispatcher applies WINDOW_UPDATE
     * credit or when the stream/connection goes away. */
    pthread_mutex_t fc_mu;
    pthread_cond_t fc_cond;
    bool fc_mu_init;
    /* Completed deferred responses, fed by async worker threads and drained
     * by this connection thread (see cwist_h2_async_queue). */
    cwist_h2_async_queue *async_q;
} h2_conn;

/**
 * @brief Initialize a connection state struct to RFC defaults.
 * Zeros the struct, seeds peer defaults (frame size, initial window), sets up
 * flow control, DoS-mitigation budgets, and the out_mu/fc_mu mutexes (fc_cond
 * is torn down again if its init fails).  No resources are freed here; pair
 * with h2_conn_destroy().
 * @param hc Connection state to initialize.
 * @param conn Owning HTTPS connection; may be NULL for test scaffolding.
 */
static void h2_conn_init(h2_conn *hc, cwist_https_connection *conn) {
    memset(hc, 0, sizeof(*hc));
    hc->conn = conn;
    hc->peer_max_frame_size = CWIST_HTTP2_MAX_FRAME_SIZE;
    hc->peer_initial_window_size = 65535;
    atomic_init(&hc->peer_max_header_list_size, UINT64_MAX);
    hc->peer_enable_push = true;
    {
        /* Off unless the application handles :protocol itself: cwist_app_ws()
         * routes do not work over HTTP/2, and a browser that sees the setting
         * may open wss:// there instead of over HTTP/1.1. */
        const char *ext_connect_env = getenv("CWIST_HTTP2_ENABLE_CONNECT_PROTOCOL");
        hc->enable_connect_protocol = ext_connect_env && strcmp(ext_connect_env, "1") == 0;
    }
    hc->peer_enable_connect_protocol = false;
    hc->next_server_stream_id = 2;
    /* Start at the RFC-default 65535 on the send side; the startup code
     * bumps our receive credit to 16 MiB on the wire and mirrors that into
     * fc.receive_window. */
    cwist_http2_flow_control_init(&hc->fc, 0, CWIST_HTTP2_MAX_RECEIVE_WINDOW);
    hc->fc.send_window = 65535;
    hc->peak_send_window = 65535;
    hc->cont_end_stream = false;
    atomic_store_explicit(&hc->last_activity, h2_now_ms(), memory_order_relaxed);
    hc->rst_budget = h2_max_rst_burst();
    hc->rst_last_refill_ms = hc->last_activity;
    hc->ping_budget = CWIST_HTTP2_DEFAULT_PING_BURST;
    hc->ping_last_refill_ms = hc->last_activity;
    hc->rtt_pings = H2_RTT_PING_BURST;
    hc->rtt_refill_ms = hc->last_activity;
    hc->ctrl_budget = h2_max_ctrl_burst();
    hc->ctrl_last_refill_ms = hc->last_activity;
    hc->out_rst_budget = h2_max_rst_burst();
    hc->out_rst_last_refill_ms = hc->last_activity;
    hc->cont_frame_count = 0;
    /* The extension carries application bodies and must not be enabled over
     * h2c: its ordering metadata is not an integrity mechanism.  HTTPS/TLS
     * supplies authenticated transport protection against on-path mutation. */
    hc->sequenced_data = conn && conn->ssl && conn->http2_sequenced_data;
    hc->hpack_capacity = CWIST_HTTP2_HEADER_TABLE_SIZE;
    hc->out_mu_init = (pthread_mutex_init(&hc->out_mu, NULL) == 0);
    hc->ssl_mu_init = (pthread_mutex_init(&hc->ssl_mu, NULL) == 0);
    hc->fc_mu_init = (pthread_mutex_init(&hc->fc_mu, NULL) == 0);
    if (hc->fc_mu_init && cwist_cond_init_clock(&hc->fc_cond) != 0) {
        pthread_mutex_destroy(&hc->fc_mu);
        hc->fc_mu_init = false;
    }
}

/**
 * @brief Wake handler threads parked waiting for send-window credit.
 * Call after any update that may have restored credit (WINDOW_UPDATE applied,
 * SETTINGS initial-window delta, stream abort/detach).
 * @param hc Connection whose fc_cond is broadcast.
 */
static void h2_fc_credit_signal(h2_conn *hc) {
    if (!hc->fc_mu_init) return;
    pthread_mutex_lock(&hc->fc_mu);
    pthread_cond_broadcast(&hc->fc_cond);
    pthread_mutex_unlock(&hc->fc_mu);
}

/**
 * @brief Detach a stream from send-credit waiters and block until none
 * remain.
 * Marks the stream detached (parked threads then exit instead of touching
 * it) and waits until all fc_waiters have left, so the stream can be freed
 * without a parked handler thread waking up on a dangling pointer.  Must be
 * called before the stream is freed.
 * @param hc Connection owning fc_mu/fc_cond.
 * @param s Stream to quiesce.
 */
static void h2_stream_drain_waiters(h2_conn *hc, h2_stream *s) {
    if (!hc->fc_mu_init) return;
    pthread_mutex_lock(&hc->fc_mu);
    s->fc_detached = true;
    pthread_cond_broadcast(&hc->fc_cond);
    while (s->fc_waiters > 0) pthread_cond_wait(&hc->fc_cond, &hc->fc_mu);
    pthread_mutex_unlock(&hc->fc_mu);
}

/**
 * @brief Tear down a connection state struct and everything it owns.
 * Drains send-credit waiters and fires on_close hooks per stream before
 * freeing requests, sequenced-body assemblers, the HPACK dynamic table, the
 * deferred-frame list, buffers, mutexes, and the async completion queue
 * (pending completions are discarded).  Safe only when no handler threads
 * can still be using the streams.
 * @param hc Connection state to destroy; not freed itself.
 */
static void h2_stream_cleanup_sse(h2_stream *s) {
    if (s->sse_handle) {
        atomic_store_explicit(&s->sse_handle->dead, 1, memory_order_release);
        cwist_h2_sse_handle_release(s->sse_handle);
        s->sse_handle = NULL;
    }
    cwist_free(s->sse_buf);
    s->sse_buf = NULL;
    s->sse_buf_len = 0;
    s->sse_buf_cap = 0;
    s->sse_buf_sent = 0;
    s->sse_eof = false;
}

static void h2_conn_destroy(h2_conn *hc) {
    /* First: drop queued completions and handler jobs, and wait for the
     * handlers still running. They may use hc->conn through their request,
     * and the caller closes it once this returns. */
    if (hc->async_q) cwist_h2_async_queue_close(hc->async_q);
    h2_stream *s = hc->streams;
    while (s) {
        h2_stream *next = s->next;
        /* Drain before on_close: a handler thread parked in a send holds its
         * session write mutex, which on_close needs to detach. */
        h2_stream_drain_waiters(hc, s);
        h2_stream_cleanup_sse(s);
        if (s->hook_ctx && hc->hooks && hc->hooks->on_close)
            hc->hooks->on_close(hc->hook_ctx, s->hook_ctx);
        if (s->async_response)
            h2_async_node_discard(s->async_response);
        else if (s->response)
            cwist_http_response_destroy(s->response);
        if (s->req) cwist_http_request_destroy(s->req);
        cwist_seq_assembler_destroy(s->body_assembler);
        cwist_free(s);
        s = next;
    }
    hc->streams = NULL;
    memset(hc->stream_buckets, 0, sizeof(hc->stream_buckets));
    if (hc->hooks && hc->hooks->on_conn_close) hc->hooks->on_conn_close(hc->hook_ctx);
    cwist_free(hc->cont_buf);
    cwist_free(hc->rx_payload);
    cwist_free(hc->out_buf);
    while (hc->stream_pool) {
        h2_stream *s = hc->stream_pool;
        hc->stream_pool = s->next;
        cwist_free(s);
    }
    hc->stream_pool_count = 0;
    for (uint32_t i = 0; i < hc->hpack_count; i++)
        cwist_free(
            hc->hpack_ring[(hc->hpack_newest + H2_HPACK_MAX_ENTRIES - i) % H2_HPACK_MAX_ENTRIES]);
    hc->hpack_count = 0;
    hc->hpack_size = 0;
    if (hc->out_mu_init) pthread_mutex_destroy(&hc->out_mu);
    if (hc->ssl_mu_init) pthread_mutex_destroy(&hc->ssl_mu);
    if (hc->fc_mu_init) {
        pthread_cond_destroy(&hc->fc_cond);
        pthread_mutex_destroy(&hc->fc_mu);
    }
    if (hc->async_q) {
        /* Closed above: completions arriving later hit queue->closed and
         * discard themselves. The handle-held references keep the queue
         * alive until the last worker releases. */
        cwist_h2_async_queue_release(hc->async_q);
        hc->async_q = NULL;
    }
}

/**
 * @brief Consume one inbound RST_STREAM credit (CVE-2023-44487 mitigation).
 * Refills the budget from h2_max_rst_rate() based on elapsed time, capped at
 * h2_max_rst_burst().
 * @param hc Connection whose budget is spent.
 * @retval true Credit available and consumed.
 * @retval false Budget depleted; caller must answer with GOAWAY.
 */
static bool h2_conn_consume_rst_budget(h2_conn *hc) {
    uint64_t now = h2_now_ms();
    uint64_t elapsed = (now > hc->rst_last_refill_ms) ? (now - hc->rst_last_refill_ms) : 0;
    if (elapsed >= 1000) {
        hc->rst_budget = h2_max_rst_burst();
        hc->rst_last_refill_ms = now;
    } else if (elapsed > 0) {
        uint32_t add = (uint32_t)((elapsed * h2_max_rst_rate()) / 1000);
        if (add > 0) {
            hc->rst_budget += add;
            if (hc->rst_budget > h2_max_rst_burst()) {
                hc->rst_budget = h2_max_rst_burst();
            }
            hc->rst_last_refill_ms = now;
        }
    }

    if (hc->rst_budget == 0) {
        return false;
    }
    hc->rst_budget--;
    return true;
}

/**
 * @brief Consume one outbound RST_STREAM credit (issue #97: "Made You
 * Reset").
 * @param hc Connection whose outbound budget is spent.
 * @retval false Budget depleted — caller must send GOAWAY.
 * @retval true Credit available and consumed.
 */
static bool h2_conn_consume_out_rst_budget(h2_conn *hc) {
    uint64_t now = h2_now_ms();
    uint64_t elapsed = (now > hc->out_rst_last_refill_ms) ? (now - hc->out_rst_last_refill_ms) : 0;
    if (elapsed >= 1000) {
        hc->out_rst_budget = h2_max_rst_burst();
        hc->out_rst_last_refill_ms = now;
    } else if (elapsed > 0) {
        uint32_t add = (uint32_t)((elapsed * h2_max_rst_rate()) / 1000);
        if (add > 0) {
            hc->out_rst_budget += add;
            if (hc->out_rst_budget > h2_max_rst_burst()) hc->out_rst_budget = h2_max_rst_burst();
            hc->out_rst_last_refill_ms = now;
        }
    }
    if (hc->out_rst_budget == 0) return false;
    hc->out_rst_budget--;
    return true;
}

/**
 * @brief Consume one inbound PING credit (ping-flood mitigation).
 * Refills CWIST_HTTP2_DEFAULT_PING_BURST at CWIST_HTTP2_DEFAULT_PING_RATE
 * credits per second based on elapsed time.
 * @param hc Connection whose ping budget is spent.
 * @retval true Credit available and consumed.
 * @retval false Budget depleted; caller should throttle/close.
 */
static bool h2_conn_consume_ping_budget(h2_conn *hc) {
    uint64_t now = h2_now_ms();
    uint64_t elapsed = (now > hc->ping_last_refill_ms) ? (now - hc->ping_last_refill_ms) : 0;
    if (elapsed >= 1000) {
        hc->ping_budget = CWIST_HTTP2_DEFAULT_PING_BURST;
        hc->ping_last_refill_ms = now;
    } else if (elapsed > 0) {
        uint32_t add = (uint32_t)((elapsed * CWIST_HTTP2_DEFAULT_PING_RATE) / 1000);
        if (add > 0) {
            hc->ping_budget += add;
            if (hc->ping_budget > CWIST_HTTP2_DEFAULT_PING_BURST) {
                hc->ping_budget = CWIST_HTTP2_DEFAULT_PING_BURST;
            }
            hc->ping_last_refill_ms = now;
        }
    }

    if (hc->ping_budget == 0) {
        return false;
    }
    hc->ping_budget--;
    return true;
}

/**
 * @brief Consume one control / no-progress frame credit (#1536).
 * Refills at h2_max_ctrl_rate() per second, capped at h2_max_ctrl_burst().
 * @param hc Connection whose budget is spent.
 * @retval true Credit available and consumed.
 * @retval false Budget depleted; the caller answers GOAWAY(ENHANCE_YOUR_CALM).
 */
static bool h2_conn_consume_ctrl_budget(h2_conn *hc) {
    uint32_t burst = h2_max_ctrl_burst();
    uint64_t now = h2_now_ms();
    uint64_t elapsed = (now > hc->ctrl_last_refill_ms) ? (now - hc->ctrl_last_refill_ms) : 0;
    uint64_t add = 0;
    if (elapsed >= 1000) {
        add = burst;
        hc->ctrl_last_refill_ms = now;
    } else if (elapsed > 0) {
        add = (elapsed * h2_max_ctrl_rate()) / 1000;
        if (add > 0) hc->ctrl_last_refill_ms = now;
    }
    uint64_t budget = (uint64_t)hc->ctrl_budget + add;
    hc->ctrl_budget = budget > burst ? burst : (uint32_t)budget;
    if (hc->ctrl_budget == 0) return false;
    hc->ctrl_budget--;
    return true;
}

/**
 * @brief Consume one credit for a received WINDOW_UPDATE (#1627).
 * Credit earned by the DATA we sent is spent first. It has no cap: a client
 * may return a whole window at once, and the total stays proportional to the
 * bytes it was sent. Past that, WINDOW_UPDATE draws on the control-frame
 * budget like any other control frame.
 * @param hc Connection whose budget is spent.
 * @retval true Credit available and consumed.
 * @retval false Budget depleted; the caller answers GOAWAY(ENHANCE_YOUR_CALM).
 */
static bool h2_conn_consume_window_update_budget(h2_conn *hc) {
    if (atomic_load_explicit(&hc->wu_credit_earned, memory_order_relaxed) > hc->wu_credit_spent) {
        hc->wu_credit_spent++;
        return true;
    }
    return h2_conn_consume_ctrl_budget(hc);
}

/**
 * @brief Look up a live stream by ID.
 * @param hc Connection to search.
 * @param stream_id Stream identifier to find.
 * @return Matching stream, or NULL when no such stream is open.
 */
static h2_stream *h2_stream_find(h2_conn *hc, uint32_t stream_id) {
    h2_stream *s = hc->stream_buckets[h2_stream_bucket_index(stream_id)];
    while (s) {
        if (s->stream_id == stream_id) return s;
        s = s->hash_next;
    }
    return NULL;
}

/**
 * @brief Allocate and register a new stream on the connection.
 * Receive credit is seeded to the INITIAL_WINDOW_SIZE we advertise;
 * send credit starts at the peer's initial window.  Pushes the stream onto
 * the connection's list and bumps active_streams.
 * @param hc Connection to attach the stream to.
 * @param stream_id Identifier for the new stream.
 * @return New stream, or NULL on allocation failure (active_streams
 *         unchanged).
 */
static h2_stream *h2_stream_create(h2_conn *hc, uint32_t stream_id) {
    h2_stream *s = hc->stream_pool;
    if (s) {
        hc->stream_pool = s->next;
        hc->stream_pool_count--;
    } else {
        s = (h2_stream *)cwist_alloc(sizeof(*s));
    }
    if (!s) return NULL;
    memset(s, 0, sizeof(*s));
    s->stream_id = stream_id;
    s->hc = hc;
    /* Receive credit matches the INITIAL_WINDOW_SIZE we advertise in
     * SETTINGS; send credit starts at the peer's initial window. */
    cwist_http2_stream_flow_control_init(&s->fc, stream_id, CWIST_HTTP2_MAX_RECEIVE_WINDOW,
                                         CWIST_HTTP2_MAX_RECEIVE_WINDOW);
    s->fc.receive_window = CWIST_HTTP2_INITIAL_STREAM_CREDIT;
    s->fc.send_window = hc->peer_initial_window_size;
    s->next = hc->streams;
    hc->streams = s;
    size_t b = h2_stream_bucket_index(stream_id);
    s->hash_next = hc->stream_buckets[b];
    hc->stream_buckets[b] = s;
    if (stream_id & 1u)
        hc->active_client_streams++;
    else
        hc->active_server_streams++;
    return s;
}

static void h2_stream_response_discard(h2_stream *s) {
    if (s->async_response)
        h2_async_node_discard(s->async_response);
    else if (s->response)
        cwist_http_response_destroy(s->response);
    s->response = NULL;
    s->async_response = NULL;
}

/**
 * @brief Remove and free a stream from the connection's table.
 * Drains send-credit waiters first, fires the on_close hook when the stream
 * was hook-taken, then destroys any pending response, the request, and the
 * body assembler. No-op when the ID is not present.
 * @param hc Connection owning the stream table.
 * @param stream_id Identifier of the stream to retire.
 */
/* Drop the handler job of @p stream_id if it is still in the connection's
 * backlog: the stream is gone, so its handler need not run. A job already
 * running finishes; its response is discarded by h2_async_drain. */
static void h2_job_cancel(cwist_h2_async_queue *q, uint32_t stream_id) {
    h2_job *found = NULL;
    pthread_mutex_lock(&q->mu);
    h2_job *prev = NULL;
    for (h2_job *j = q->backlog; j; prev = j, j = j->next) {
        if (j->stream_id != stream_id) continue;
        if (prev)
            prev->next = j->next;
        else
            q->backlog = j->next;
        if (q->backlog_tail == j) q->backlog_tail = prev;
        found = j;
        break;
    }
    pthread_mutex_unlock(&q->mu);
    if (found) h2_job_discard(found);
}

static void h2_stream_remove(h2_conn *hc, uint32_t stream_id) {
    size_t b = h2_stream_bucket_index(stream_id);
    h2_stream **bp = &hc->stream_buckets[b];
    h2_stream *s = NULL;
    while (*bp) {
        if ((*bp)->stream_id == stream_id) {
            s = *bp;
            *bp = s->hash_next;
            s->hash_next = NULL;
            break;
        }
        bp = &(*bp)->hash_next;
    }
    if (!s) return;

    h2_stream **pp = &hc->streams;
    while (*pp) {
        if (*pp == s) {
            *pp = s->next;
            break;
        }
        pp = &(*pp)->next;
    }

    if (s->dispatched && hc->async_q) h2_job_cancel(hc->async_q, stream_id);
    if (stream_id & 1u) {
        if (hc->active_client_streams > 0) hc->active_client_streams--;
    } else {
        if (hc->active_server_streams > 0) hc->active_server_streams--;
    }
    hc->body_buffered -= s->body_charged;
    s->body_charged = 0;
    h2_stream_drain_waiters(hc, s);
    h2_stream_cleanup_sse(s);
    if (s->hook_ctx && hc->hooks && hc->hooks->on_close)
        hc->hooks->on_close(hc->hook_ctx, s->hook_ctx);
    h2_stream_response_discard(s);
    if (s->req) cwist_http_request_destroy(s->req);
    cwist_seq_assembler_destroy(s->body_assembler);
    if (hc->stream_pool_count < 16) {
        s->next = hc->stream_pool;
        hc->stream_pool = s;
        hc->stream_pool_count++;
    } else {
        cwist_free(s);
    }
}

/* --- Static Header Table --- */

static const cwist_http2_static_header cwist_http2_static_table[] = {
    {NULL, NULL},
    {":authority", ""},
    {":method", "GET"},
    {":method", "POST"},
    {":path", "/"},
    {":path", "/index.html"},
    {":scheme", "http"},
    {":scheme", "https"},
    {":status", "200"},
    {":status", "204"},
    {":status", "206"},
    {":status", "304"},
    {":status", "400"},
    {":status", "404"},
    {":status", "500"},
    {"accept-charset", ""},
    {"accept-encoding", "gzip, deflate"},
    {"accept-language", ""},
    {"accept-ranges", ""},
    {"accept", ""},
    {"access-control-allow-origin", ""},
    {"age", ""},
    {"allow", ""},
    {"authorization", ""},
    {"cache-control", ""},
    {"content-disposition", ""},
    {"content-encoding", ""},
    {"content-language", ""},
    {"content-length", ""},
    {"content-location", ""},
    {"content-range", ""},
    {"content-type", ""},
    {"cookie", ""},
    {"date", ""},
    {"etag", ""},
    {"expect", ""},
    {"expires", ""},
    {"from", ""},
    {"host", ""},
    {"if-match", ""},
    {"if-modified-since", ""},
    {"if-none-match", ""},
    {"if-range", ""},
    {"if-unmodified-since", ""},
    {"last-modified", ""},
    {"link", ""},
    {"location", ""},
    {"max-forwards", ""},
    {"proxy-authenticate", ""},
    {"proxy-authorization", ""},
    {"range", ""},
    {"referer", ""},
    {"refresh", ""},
    {"retry-after", ""},
    {"server", ""},
    {"set-cookie", ""},
    {"strict-transport-security", ""},
    {"transfer-encoding", ""},
    {"user-agent", ""},
    {"vary", ""},
    {"via", ""},
    {"www-authenticate", ""},
};

/* --- I/O Helpers --- */

static int h2_read(cwist_https_connection *conn, void *buf, int len) {
    if (conn->ssl) return SSL_read(conn->ssl, buf, len);
    /* Cleartext connections may carry bytes the accept-path sniffer already
     * consumed (e.g. the h2c preface and the frames pipelined with it);
     * drain that prebuffer before touching the socket. */
    if (conn->read_buf && conn->buf_len > 0) {
        size_t n = conn->buf_len < (size_t)len ? conn->buf_len : (size_t)len;
        memcpy(buf, conn->read_buf, n);
        memmove(conn->read_buf, conn->read_buf + n, conn->buf_len - n);
        conn->buf_len -= n;
        return (int)n;
    }
    /* A connection outside the pool can have a blocking socket. The waits are
     * in poll(), with a deadline, and never in here. */
    return (int)recv(conn->fd, buf, (size_t)len, MSG_DONTWAIT);
}

/* Match h2_read: TLS owns its plaintext buffer; h2c uses sniffed bytes. */
static bool h2_has_buffered_input(const cwist_https_connection *conn) {
    if (conn->ssl) return SSL_pending(conn->ssl) > 0;
    return conn->read_buf && conn->buf_len > 0;
}

/**
 * @brief Write bytes to the underlying transport.
 * @param conn Connection; TLS via SSL_write when ssl is set, else write(2).
 * @param buf Bytes to send.
 * @param len Number of bytes to send.
 * @return Bytes written, or the SSL_write/write result (negative on error).
 */
static int h2_write(cwist_https_connection *conn, const void *buf, int len) {
    if (conn->ssl) return SSL_write(conn->ssl, buf, len);
    return write(conn->fd, buf, len);
}

static pthread_mutex_t *h2_ssl_mu(h2_conn *hc) {
    return hc && hc->conn && hc->conn->ssl && hc->ssl_mu_init ? &hc->ssl_mu : NULL;
}

/* h2_read plus, for TLS, the SSL_get_error of a failed read, both under
 * ssl_mu: a concurrent SSL_write resets the state SSL_get_error reads, and
 * turned a plain WANT_READ into SSL_ERROR_SYSCALL, dropping the connection. */
static int h2_read_locked(h2_conn *hc, void *buf, int len, int *ssl_err) {
    pthread_mutex_t *mu = h2_ssl_mu(hc);
    if (mu) pthread_mutex_lock(mu);
    int n = h2_read(hc->conn, buf, len);
    *ssl_err = (n < 0 && hc->conn->ssl) ? SSL_get_error(hc->conn->ssl, n) : 0;
    if (mu) pthread_mutex_unlock(mu);
    return n;
}

/* h2_write counterpart of h2_read_locked; @p mu may be NULL. */
static int h2_write_locked(pthread_mutex_t *mu, cwist_https_connection *conn, const void *buf,
                           int len, int *ssl_err) {
    if (mu) pthread_mutex_lock(mu);
    int n = h2_write(conn, buf, len);
    *ssl_err = (n < 0 && conn->ssl) ? SSL_get_error(conn->ssl, n) : 0;
    if (mu) pthread_mutex_unlock(mu);
    return n;
}

static bool h2_has_buffered_input_locked(h2_conn *hc) {
    pthread_mutex_t *mu = h2_ssl_mu(hc);
    if (mu) pthread_mutex_lock(mu);
    bool pending = h2_has_buffered_input(hc->conn);
    if (mu) pthread_mutex_unlock(mu);
    return pending;
}

/* Lightweight XOR checksum over a byte buffer. */
static uint8_t h2_xor_bytes(const unsigned char *buf, size_t len) {
    uint8_t x = 0;
    for (size_t i = 0; i < len; i++) x ^= buf[i];
    return x;
}

/* Poll the socket for the direction OpenSSL is waiting on, or for plain
 * socket writability. Returns 0 when the wait completes, -1 on error. */
static int h2_wait_socket(cwist_https_connection *conn, int ssl_error, int timeout_ms) {
    struct pollfd pfd = {.fd = conn->fd, .events = 0};
    if (conn->ssl) {
        if (ssl_error == SSL_ERROR_WANT_READ) {
            pfd.events = POLLIN;
        } else if (ssl_error == SSL_ERROR_WANT_WRITE) {
            pfd.events = POLLOUT;
        } else {
            return -1;
        }
    } else {
        pfd.events = POLLOUT;
    }
    int ret = poll(&pfd, 1, timeout_ms);
    if (ret < 0 && errno != EINTR) return -1;
    if (ret > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
    return 0;
}

/* Poll until frame bytes can be read, an async defer completion lands on the
 * connection queue, or the connection idle deadline expires.  Skips the poll
 * when decrypted bytes are already buffered.
 * @p deadline_ms optionally bounds the wait to an absolute monotonic
 * timestamp (used for the post-GOAWAY grace window); 0 disables it.
 * With hc->send_more set it only checks for input and never blocks.
 * Returns 0 when readable, 1 when the async queue woke the wait or a
 * response has more to send, -1 on idle
 * timeout, deadline expiry, or socket error. */
static int h2_out_flush(h2_conn *hc);

static int h2_wait_readable(h2_conn *hc, uint64_t deadline_ms) {
    /* Never block with unflushed frames in the batch buffer. */
    if (h2_out_flush(hc) != 0) return -1;
    int afd = cwist_h2_async_queue_fd(hc->async_q);
    while (!h2_has_buffered_input_locked(hc)) {
        uint64_t idle_ms = (uint64_t)h2_idle_timeout_ms();
        uint64_t now = h2_now_ms();
        uint64_t idle_left = UINT64_MAX;
        /* After our GOAWAY only the grace deadline counts: the idle budget
         * that triggered an idle GOAWAY is spent by definition, and checking
         * it here closed the connection at once instead of serving the
         * grace window (#1530). A frame that is still arriving has its own
         * deadline, which the caller passes. */
        if (!hc->goaway_sent && !hc->rx_deadline_ms) {
            if (now - hc->last_activity >= idle_ms) return -1;
            idle_left = idle_ms - (now - hc->last_activity);
        }
        if (deadline_ms) {
            if (now >= deadline_ms) return -1;
            uint64_t deadline_left = deadline_ms - now;
            if (deadline_left < idle_left) idle_left = deadline_left;
        }
        int wait_ms = CWIST_HTTP_TIMEOUT_MS;
        if (idle_left < (uint64_t)wait_ms) wait_ms = (int)idle_left;
        if (hc->send_more) wait_ms = 0;
        struct pollfd pfd[3];
        nfds_t nfd = 1;
        pfd[0].fd = hc->conn->fd;
        pfd[0].events = POLLIN;
        pfd[0].revents = 0;
        if (afd >= 0) {
            pfd[1].fd = afd;
            pfd[1].events = POLLIN;
            pfd[1].revents = 0;
            nfd = 2;
        }
        /* Until this session announced GOAWAY, a shutdown request wakes the
         * wait so the loop sends GOAWAY at once instead of at the next
         * timeout (#1531). The descriptor stays readable, so it is dropped
         * from the set once the GOAWAY is out. */
        int sfd = hc->goaway_sent || hc->preface_stopping ? -1 : cwist_shutdown_wake_fd();
        nfds_t sidx = 0;
        if (sfd >= 0) {
            sidx = nfd;
            pfd[nfd].fd = sfd;
            pfd[nfd].events = POLLIN;
            pfd[nfd].revents = 0;
            nfd++;
        }
        int pret = poll(pfd, nfd, wait_ms);
        if (pret < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pret > 0) {
            if (sidx && (pfd[sidx].revents & POLLIN)) return 1;
            if (afd >= 0 && (pfd[1].revents & POLLIN)) return 1;
            if (pfd[0].revents & POLLIN) {
                if (afd >= 0 && hc->async_q) {
                    /* If async queue has pending completions, drain them first */
                    pthread_mutex_lock(&hc->async_q->mu);
                    bool has_items = (hc->async_q->head != NULL);
                    pthread_mutex_unlock(&hc->async_q->mu);
                    if (has_items) return 1;
                }
                return 0;
            }
            return 0; /* error/hup on the socket: let the read path report it */
        }
        if (hc->send_more) return 1;
    }
    return 0;
}

/* Note @p n new bytes of a frame (or of the preface) and move its deadline. */
static void h2_rx_note(h2_conn *hc, size_t n) {
    hc->rx_burst += n;
    hc->rx_progress += n;
    if (hc->rx_deadline_ms && hc->rx_progress < H2_RX_MIN_PROGRESS) return;
    hc->rx_deadline_ms = h2_now_ms() + (uint64_t)h2_idle_timeout_ms();
    hc->rx_progress = 0;
}

/* The pending frame is complete; its payload has moved to the caller. */
static void h2_rx_done(h2_conn *hc) {
    hc->rx_head_len = 0;
    hc->rx_payload = NULL;
    hc->rx_payload_len = 0;
    hc->rx_deadline_ms = 0;
    hc->rx_progress = 0;
}

/* Whether a read makes progress now: input is buffered or on the socket, or
 * the peer closed the connection. */
static bool h2_input_ready(h2_conn *hc) {
    if (h2_has_buffered_input_locked(hc)) return true;
    struct pollfd pfd = {.fd = hc->conn->fd, .events = POLLIN};
    return poll(&pfd, 1, 0) > 0;
}

/**
 * @brief Read what has arrived of a @p len byte item, without waiting for the
 * rest: the caller returns to the frame loop, which can park the session.
 * @param got Bytes of @p buf already read; updated.
 * @return 1 when the item is complete, 0 when more has to arrive, -1 on EOF or
 *         a socket error.
 */
static int h2_rx_fill(h2_conn *hc, unsigned char *buf, size_t len, size_t *got) {
    uint64_t write_until = 0;
    while (*got < len) {
        size_t want = len - *got;
        int ssl_err = 0;
        int n = h2_read_locked(hc, buf + *got, (int)want, &ssl_err);
        if (n > 0) {
            *got += (size_t)n;
            h2_rx_note(hc, (size_t)n);
            continue;
        }
        if (n == 0) return -1;
        if (!hc->conn->ssl) {
            if (errno == EINTR) continue;
            return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -1;
        }
        if (ssl_err == SSL_ERROR_WANT_READ) return 0;
        if (ssl_err != SSL_ERROR_WANT_WRITE) return -1;
        /* TLS has to write before it can read on, and the bytes it holds do
         * not show in poll(). Wait for the socket here as h2_write_all() does. */
        uint64_t now = h2_now_ms();
        if (!write_until) write_until = now + (uint64_t)h2_idle_timeout_ms();
        if (now >= write_until || h2_wait_socket(hc->conn, ssl_err, 100) != 0) return -1;
    }
    return 1;
}

static int h2_write_all(cwist_https_connection *conn, pthread_mutex_t *ssl_mu, const void *buf,
                        size_t len, size_t *written) {
    const unsigned char *p = (const unsigned char *)buf;
    if (written) *written = 0;
    int retries = 0;
    /* 100ms polls; keep the total wait under the connection idle deadline. */
    int max_retries = h2_idle_timeout_ms() / 100;
    if (max_retries > 1000) max_retries = 1000;
    if (max_retries < 1) max_retries = 1;
    while (len > 0) {
        int err = 0;
        int n = h2_write_locked(ssl_mu, conn, p, (int)len, &err);
        if (n <= 0) {
            if (n < 0) {
                if (conn->ssl) {
                    if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ) {
                        if (++retries > max_retries) return -1; /* ~overall timeout guard */
                        if (h2_wait_socket(conn, err, 100) != 0) return -1;
                        continue;
                    }
                } else {
                    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                        if (++retries > max_retries) return -1;
                        if (h2_wait_socket(conn, 0, 100) != 0) return -1;
                        continue;
                    }
                }
            }
            return -1;
        }
        retries = 0;
        p += n;
        len -= (size_t)n;
        if (written) *written += (size_t)n;
    }
    return 0;
}

static void h2_make_frame_header(unsigned char out[CWIST_HTTP2_FRAME_HEADER_SIZE], uint32_t len,
                                 uint8_t type, uint8_t flags, uint32_t stream_id) {
    h2_put_u24(out, len);
    out[3] = type;
    out[4] = flags;
    h2_put_u31(out + 5, stream_id);
}

/* --- Userspace frame batching ---
 * Frames accumulate in hc->out_buf and flush when the batch reaches the
 * threshold (CWIST_H2_BATCH_BYTES, default 64 KiB) or before any blocking
 * wait.  One write/SSL_write per batch instead of two per frame. */
#define CWIST_H2_BATCH_DEFAULT_BYTES (64 * 1024)

static size_t h2_batch_threshold(void) {
    static _Atomic size_t threshold = 0;
    size_t v = atomic_load_explicit(&threshold, memory_order_relaxed);
    if (v == 0) {
        v = (size_t)h2_env_long(getenv("CWIST_H2_BATCH_BYTES"), CWIST_H2_BATCH_DEFAULT_BYTES, 4096);
        atomic_store_explicit(&threshold, v, memory_order_relaxed);
    }
    return v;
}

/* Raw variants: caller must hold out_mu (or be single-threaded setup). */
static int h2_out_flush_raw(h2_conn *hc) {
    if (hc->out_len == 0) return 0;
    size_t written = 0;
    if (h2_write_all(hc->conn, h2_ssl_mu(hc), hc->out_buf, hc->out_len, &written) != 0) {
        if (written > hc->out_len) written = hc->out_len;
        hc->out_len -= written;
        if (written > 0) memmove(hc->out_buf, hc->out_buf + written, hc->out_len);
        return -1;
    }
    hc->out_len = 0;
    return 0;
}

static int h2_out_append_noflush_raw(h2_conn *hc, const void *buf, size_t len) {
    if (len == 0) return 0;
    if (len > SIZE_MAX - hc->out_len) return -1;
    size_t need = hc->out_len + len;
    if (need > hc->out_cap) {
        size_t cap = hc->out_cap ? hc->out_cap : 16384;
        while (cap < need) {
            if (cap > SIZE_MAX / 2) {
                cap = need;
                break;
            }
            cap *= 2;
        }
        unsigned char *nb = (unsigned char *)cwist_realloc(hc->out_buf, cap);
        if (!nb) return -1;
        hc->out_buf = nb;
        hc->out_cap = cap;
    }
    memcpy(hc->out_buf + hc->out_len, buf, len);
    hc->out_len += len;
    return 0;
}

static int h2_out_append_raw(h2_conn *hc, const void *buf, size_t len) {
    if (h2_out_append_noflush_raw(hc, buf, len) != 0) return -1;
    if (hc->out_len >= h2_batch_threshold()) return h2_out_flush_raw(hc);
    return 0;
}

/* The batch buffer is shared with hook-taken stream handler threads that
 * emit frames directly, so every mutation is serialized on out_mu. */
static int h2_out_flush(h2_conn *hc) {
    if (!hc->out_mu_init) return h2_out_flush_raw(hc);
    pthread_mutex_lock(&hc->out_mu);
    int rc = h2_out_flush_raw(hc);
    pthread_mutex_unlock(&hc->out_mu);
    return rc;
}

static int h2_out_append(h2_conn *hc, const void *buf, size_t len) {
    if (!hc->out_mu_init) return h2_out_append_raw(hc, buf, len);
    pthread_mutex_lock(&hc->out_mu);
    int rc = h2_out_append_raw(hc, buf, len);
    pthread_mutex_unlock(&hc->out_mu);
    return rc;
}

/* Batched frame write: appends to the connection batch buffer. */
/* Dynamic table size update to 0 (RFC 7541 section 6.3). */
static const unsigned char h2_hpack_size_update_zero = 0x20;

static bool h2_headers_need_size_update(const h2_conn *hc, uint8_t type) {
    return type == CWIST_HTTP2_FRAME_HEADERS && hc &&
           atomic_load_explicit(&hc->hpack_size_update, memory_order_acquire);
}

static void h2_out_lock(h2_conn *hc);
static void h2_out_unlock(h2_conn *hc);

static int h2_write_frame(h2_conn *hc, uint8_t type, uint8_t flags, uint32_t stream_id,
                          const unsigned char *payload, uint32_t len) {
    unsigned char frame[CWIST_HTTP2_FRAME_HEADER_SIZE];
    h2_out_lock(hc);
    bool prefix = h2_headers_need_size_update(hc, type);
    h2_make_frame_header(frame, len + (prefix ? 1u : 0u), type, flags, stream_id);
    int rc = h2_out_append_noflush_raw(hc, frame, sizeof(frame));
    if (rc == 0 && prefix) rc = h2_out_append_noflush_raw(hc, &h2_hpack_size_update_zero, 1);
    if (rc == 0 && len > 0 && payload) rc = h2_out_append_noflush_raw(hc, payload, len);
    if (rc == 0 && hc->out_len >= h2_batch_threshold()) rc = h2_out_flush_raw(hc);
    h2_out_unlock(hc);
    return rc;
}

/* Immediate frame write for paths without a connection context (push). */
static int h2_write_frame_now(cwist_https_connection *conn, uint8_t type, uint8_t flags,
                              uint32_t stream_id, const unsigned char *payload, uint32_t len) {
    unsigned char frame[CWIST_HTTP2_FRAME_HEADER_SIZE];
    h2_make_frame_header(frame, len, type, flags, stream_id);
    if (h2_write_all(conn, NULL, frame, sizeof(frame), NULL) != 0) return -1;
    if (len > 0 && payload) return h2_write_all(conn, NULL, payload, len, NULL);
    return 0;
}

/* --- GOAWAY & WINDOW_UPDATE Helpers --- */

static int h2_send_goaway(h2_conn *hc, uint32_t last_stream_id, uint32_t error_code) {
    if (!hc->goaway_sent) {
        hc->goaway_sent = true;
        hc->goaway_last_id = last_stream_id;
    }
    unsigned char payload[8];
    h2_put_u31(payload, last_stream_id);
    h2_put_u32(payload + 4, error_code);
    return h2_write_frame(hc, CWIST_HTTP2_FRAME_GOAWAY, 0, 0, payload, 8);
}

static void h2_drain_peer_goaway(cwist_https_connection *conn) {
    if (!conn || conn->fd < 0) return;
    shutdown(conn->fd, SHUT_WR);
    struct timeval timeout = {.tv_usec = 250000};
    setsockopt(conn->fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    unsigned char buf[2048];
    for (int i = 0; i < 64; i++) {
        ssize_t n = recv(conn->fd, buf, sizeof(buf), 0);
        if (n == 0) break;
        if (n < 0 && errno != EINTR) break;
    }
}

/* Remember a stream we reset so late frames from the peer are ignored. */
static void h2_note_local_reset(h2_conn *hc, uint32_t stream_id) {
    size_t n = sizeof(hc->local_reset_ids) / sizeof(hc->local_reset_ids[0]);
    hc->local_reset_ids[hc->local_reset_pos % n] = stream_id;
    hc->local_reset_pos++;
}

static bool h2_was_locally_reset(const h2_conn *hc, uint32_t stream_id) {
    size_t n = sizeof(hc->local_reset_ids) / sizeof(hc->local_reset_ids[0]);
    for (size_t i = 0; i < n; i++)
        if (stream_id != 0 && hc->local_reset_ids[i] == stream_id) return true;
    return false;
}

/* Unbudgeted RST_STREAM for paths that reset a stream we already accepted. */
static int h2_write_rst_raw(h2_conn *hc, uint32_t stream_id, uint32_t error_code) {
    unsigned char payload[4];
    h2_put_u32(payload, error_code);
    h2_note_local_reset(hc, stream_id);
    return h2_write_frame(hc, CWIST_HTTP2_FRAME_RST_STREAM, 0, stream_id, payload, 4);
}

/* Send RST_STREAM for stream_id with error_code.
 * Returns  0 on success,
 *         -1 on write error,
 *         -2 when the outbound RST budget is depleted (GOAWAY/ENHANCE_YOUR_CALM
 *            already sent; caller must close the connection).
 * The -2 path implements the "Made You Reset" mitigation (issue #97): once
 * the server has sent as many RST_STREAMs in a rolling window as it accepts
 * from the client (h2_max_rst_burst/h2_max_rst_rate), it switches to GOAWAY
 * so a client flooding new streams past the concurrency cap can't drive
 * unbounded frame writes from the server. */
static int h2_send_rst_stream(h2_conn *hc, uint32_t stream_id, uint32_t error_code) {
    if (!h2_conn_consume_out_rst_budget(hc)) {
        CWIST_LOG_WARN("[h2] outbound RST_STREAM budget exhausted on stream %u "
                       "(Made You Reset / issue #97 mitigation triggered)",
                       stream_id);
        h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_ENHANCE_YOUR_CALM);
        return -2;
    }
    return h2_write_rst_raw(hc, stream_id, error_code);
}

static int h2_send_window_update(h2_conn *hc, uint32_t stream_id, int32_t increment) {
    unsigned char payload[4];
    h2_put_u31(payload, (uint32_t)increment);
    return h2_write_frame(hc, CWIST_HTTP2_FRAME_WINDOW_UPDATE, 0, stream_id, payload, 4);
}

/* A request stream still waiting on client input (header block complete,
 * no END_STREAM yet). Hook-taken streams are excluded: the hook owns their
 * lifetime and deadline (gRPC streaming calls may legitimately idle). */
static bool h2_stream_awaits_input(const h2_stream *s) {
    return s->input_deadline_ms && !s->remote_closed && !s->hook_ctx && !s->sse_handle && s->req &&
           !s->response && !s->async_response;
}

/* Most body bytes a stream may send. A body of unknown length gets one byte
 * past the limit, so an oversized one is refused instead of left waiting. */
static int64_t h2_upload_max(const h2_stream *s) {
    return s->has_content_length ? (int64_t)s->content_length
                                 : (int64_t)CWIST_HTTP_MAX_BODY_SIZE + 1;
}

/* Receive window an upload should have open now. */
static int64_t h2_upload_want(const h2_stream *s) {
    int64_t got = (int64_t)s->body_charged;
    int64_t want = h2_upload_max(s) - got;
    if (!s->has_content_length) {
        int64_t step = got > CWIST_HTTP2_UPLOAD_STEP ? got : CWIST_HTTP2_UPLOAD_STEP;
        if (want > step) want = step;
    }
    return want;
}

/* Whether enough of that window is missing to be worth a WINDOW_UPDATE. */
static bool h2_upload_wants_credit(const h2_stream *s) {
    int64_t want = h2_upload_want(s);
    int64_t missing = want - (int64_t)s->fc.receive_window;
    return missing > 0 && missing * 4 >= want;
}

/**
 * @brief Return stream credit to buffered uploads while the body budget has
 * room for it (#1629).
 * Handlers run only on complete bodies, so credit handed out evenly could
 * leave several half-received bodies waiting for each other. Room for one
 * full body is therefore kept for the oldest upload that still needs credit,
 * so it always finishes and its share returns. The initial window of every
 * stream the client may still open is set aside as well. A budget too small for that layout gives
 * the oldest upload all the credit it asks for, and REFUSED_STREAM enforces the budget. Not used
 * for hook-taken streams and sequenced connections.
 * @param hc Connection to serve, called on its own thread.
 * @return 0 on success, -1 on a write error, -2 when the outbound RST budget is exhausted.
 */
static int h2_upload_credit(h2_conn *hc) {
    hc->upload_check = false;
    hc->upload_waiting = false;
    if (hc->sequenced_data) return 0;

    const int64_t budget = (int64_t)h2_conn_body_budget();
    const int64_t full_body = (int64_t)CWIST_HTTP_MAX_BODY_SIZE + 1;
    const int64_t limit = budget < full_body - 1 ? budget : full_body - 1;
    h2_stream *uploads[CWIST_HTTP2_MAX_CONCURRENT_STREAMS];
    size_t count = 0;
    int64_t held = 0;

    for (h2_stream *s = hc->streams, *next; s; s = next) {
        next = s->next;
        if (!h2_stream_awaits_input(s)) {
            held += (int64_t)s->body_charged;
            continue;
        }
        if (s->has_content_length && (int64_t)s->content_length > limit) {
            /* It can never fit: refuse it before the client sends it. */
            uint32_t id = s->stream_id;
            CWIST_LOG_WARN("[h2] content-length of stream %u is over the request body limit", id);
            int rc = h2_send_rst_stream(hc, id, H2_ERR_REFUSED_STREAM);
            h2_stream_remove(hc, id);
            if (rc != 0) return rc;
            continue;
        }
        int64_t share = (int64_t)s->body_charged + (int64_t)s->fc.receive_window;
        held += share < h2_upload_max(s) ? share : h2_upload_max(s);
        if (count < CWIST_HTTP2_MAX_CONCURRENT_STREAMS) uploads[count++] = s;
    }

    int64_t unopened = hc->active_client_streams < CWIST_HTTP2_MAX_CONCURRENT_STREAMS
                           ? CWIST_HTTP2_MAX_CONCURRENT_STREAMS - (int64_t)hc->active_client_streams
                           : 0;
    const bool small_budget = budget < full_body + (int64_t)CWIST_HTTP2_MAX_CONCURRENT_STREAMS *
                                                       CWIST_HTTP2_INITIAL_STREAM_CREDIT;
    uint64_t deadline = h2_now_ms() + h2_stream_timeout_ms();
    bool oldest = true;
    /* The stream list is newest first. */
    while (count > 0) {
        h2_stream *s = uploads[--count];
        if (h2_upload_max(s) - (int64_t)s->body_charged <= (int64_t)s->fc.receive_window)
            continue; /* every byte it may send is already granted */
        bool first = oldest;
        oldest = false;
        if (!h2_upload_wants_credit(s)) continue;

        int64_t missing = h2_upload_want(s) - (int64_t)s->fc.receive_window;
        int64_t room = budget - held - unopened * CWIST_HTTP2_INITIAL_STREAM_CREDIT;
        if (!first)
            room -= full_body;
        else if (small_budget)
            room = missing;
        int64_t grant = missing < room ? missing : room;
        if (grant > 0 && (grant == missing || first || grant >= CWIST_HTTP2_UPLOAD_MIN_GRANT)) {
            if (h2_send_window_update(hc, s->stream_id, (int32_t)grant) != 0) return -1;
            s->fc.receive_window += (uint32_t)grant;
            held += grant;
        }
        if (grant < missing) {
            /* Held back by us, not stalled by the client. */
            hc->upload_waiting = true;
            s->input_deadline_ms = deadline;
        }
    }
    return 0;
}

/* Adaptive receive-window refill driven by the flow-control module: emits a
 * WINDOW_UPDATE only once at least half of the (RTT-scaled) target window
 * has been consumed, instead of the old fixed 32 KiB threshold. Streams
 * buffered for a handler get their credit from h2_upload_credit() instead;
 * the others are raised to the full window once they use the initial one. */
static int h2_auto_window_update(h2_conn *hc, h2_stream *s) {
    unsigned char frame_buf[13];
    size_t written = 0;
    uint64_t now = h2_now_us();

    int r = cwist_http2_flow_control_maybe_window_update(&hc->fc, frame_buf, sizeof(frame_buf),
                                                         &written, now, false);
    if (r < 0) return -1;
    if (r > 0 && h2_out_append(hc, frame_buf, written) != 0) return -1;

    if (s && !s->hook_ctx && !hc->sequenced_data) {
        if (!s->remote_closed && h2_upload_wants_credit(s)) hc->upload_check = true;
    } else if (s && !s->window_raised) {
        if (s->remote_closed || s->fc.receive_window > CWIST_HTTP2_INITIAL_STREAM_CREDIT / 2)
            return 0;
        uint32_t increment = CWIST_HTTP2_MAX_RECEIVE_WINDOW - s->fc.receive_window;
        if (h2_send_window_update(hc, s->stream_id, (int32_t)increment) != 0) return -1;
        s->fc.receive_window = CWIST_HTTP2_MAX_RECEIVE_WINDOW;
        s->fc.pending_update = 0;
        s->window_raised = true;
    } else if (s) {
        written = 0;
        r = cwist_http2_stream_flow_control_maybe_window_update(
            &hc->fc, &s->fc, frame_buf, sizeof(frame_buf), &written, now, false);
        if (r < 0) return -1;
        if (r > 0 && h2_out_append(hc, frame_buf, written) != 0) return -1;
    }
    return 0;
}

static void h2_fc_lock(h2_conn *hc) {
    if (hc->fc_mu_init) pthread_mutex_lock(&hc->fc_mu);
}

static void h2_fc_unlock(h2_conn *hc) {
    if (hc->fc_mu_init) pthread_mutex_unlock(&hc->fc_mu);
}

/* Pace at twice what the peer's connection window allows per round trip, so
 * pacing smooths bursts and the windows limit the throughput (#1628). Call
 * with fc_mu held after an RTT sample or when the window reached a new
 * peak. */
static void h2_pacing_retune(h2_conn *hc) {
    if (!hc->fc.rtt_initialized) return;
    uint64_t window =
        hc->peak_send_window > hc->fc.target_window ? hc->peak_send_window : hc->fc.target_window;
    uint64_t rate = 2 * window * 1000000U / (hc->fc.srtt_us ? hc->fc.srtt_us : 1U);
    if (rate > hc->fc.pacing_rate_bytes_per_sec) hc->fc.pacing_rate_bytes_per_sec = rate;
}

/* How many bytes may be sent right now: peer window credit, throttled by
 * RTT pacing once the first PING sample has calibrated it. */
static uint32_t h2_send_allowance_raw(h2_conn *hc, h2_stream *s, uint32_t requested) {
    if (s && s->fc.send_window <= 0) return 0;
    uint32_t allowed = requested;
    if (allowed > hc->fc.send_window) allowed = hc->fc.send_window;
    if (s && (int64_t)allowed > s->fc.send_window) allowed = (uint32_t)s->fc.send_window;
    if (s && hc->fc.rtt_initialized && allowed > 0) {
        size_t paced =
            cwist_http2_flow_control_pacing_allowance(&hc->fc, &s->fc, allowed, h2_now_us());
        if (paced < allowed) allowed = (uint32_t)paced;
    }
    return allowed;
}

static uint32_t h2_send_allowance(h2_conn *hc, h2_stream *s, uint32_t requested) {
    h2_fc_lock(hc);
    uint32_t allowed = h2_send_allowance_raw(hc, s, requested);
    h2_fc_unlock(hc);
    return allowed;
}

static void h2_commit_send_raw(h2_conn *hc, h2_stream *s, uint32_t bytes) {
    atomic_fetch_add_explicit(&hc->wu_credit_earned,
                              2 + bytes / CWIST_HTTP2_BYTES_PER_WINDOW_UPDATE,
                              memory_order_relaxed);
    if (s && hc->fc.rtt_initialized) {
        /* Allowance was already vetted by h2_send_allowance, so this always
         * succeeds and debits windows + pacing tokens together. */
        cwist_http2_flow_control_reserve_send(&hc->fc, &s->fc, bytes, h2_now_us());
        return;
    }
    hc->fc.send_window -= bytes;
    if (s) s->fc.send_window -= bytes;
}

static uint32_t h2_connection_send_window(h2_conn *hc) {
    h2_fc_lock(hc);
    uint32_t window = hc->fc.send_window;
    h2_fc_unlock(hc);
    return window;
}

static int64_t h2_stream_send_window(h2_conn *hc, h2_stream *s) {
    h2_fc_lock(hc);
    int64_t window = s->fc.send_window;
    h2_fc_unlock(hc);
    return window;
}

/* Park a hook-taken handler thread until send credit may be available again,
 * the stream is aborted/detached, or no frame has arrived for a full idle
 * deadline.  The dispatcher thread owns socket reads and applies WINDOW_UPDATE
 * credit, then signals fc_cond; the caller must NOT hold out_mu (the
 * dispatcher may need it to flush its own frames while we wait).
 * Returns 0 when credit may be available, -1 on abort, teardown, or stall
 * timeout. */
static int h2_fc_wait_credit(h2_conn *hc, h2_stream *s) {
    if (!hc->fc_mu_init) return -1;
    pthread_mutex_lock(&hc->fc_mu);
    s->fc_waiters++;
    int rc = -1;
    for (;;) {
        if (s->send_aborted || s->fc_detached) break;
        if (h2_send_allowance_raw(hc, s, 1) > 0) {
            rc = 0;
            break;
        }
        if (h2_now_ms() - hc->last_activity >= (uint64_t)h2_idle_timeout_ms()) break;
        struct timespec ts;
        clock_gettime(cwist_cond_clockid(), &ts);
        /* With window left only pacing holds us back, and its tokens refill
         * without a signal; otherwise a WINDOW_UPDATE wakes the wait. */
        bool paced = hc->fc.send_window > 0 && s->fc.send_window > 0;
        ts.tv_nsec += paced ? 2000000L : 100000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&hc->fc_cond, &hc->fc_mu, &ts);
    }
    s->fc_waiters--;
    /* Wake h2_stream_drain_waiters if it is waiting for us to leave. */
    pthread_cond_broadcast(&hc->fc_cond);
    pthread_mutex_unlock(&hc->fc_mu);
    return rc;
}

/* Send a PING carrying a monotonic timestamp; the matching ACK yields an
 * RTT sample that feeds the adaptive window/pacing tuning. */
static int h2_send_ping(h2_conn *hc) {
    uint64_t now = h2_now_us();
    unsigned char p[8];
    for (int i = 0; i < 8; i++) p[i] = (unsigned char)(now >> (56 - 8 * i));
    if (h2_write_frame(hc, CWIST_HTTP2_FRAME_PING, 0, 0, p, 8) != 0) return -1;
    memcpy(hc->ping_payload, p, 8);
    hc->ping_sent_us = now;
    hc->ping_outstanding = true;
    return 0;
}

/* Ask for the next RTT sample unless one is under way or the PING credits are
 * used up. The frame loop calls it again on its next turn. */
static void h2_sample_rtt(h2_conn *hc) {
    if (hc->ping_outstanding) return;
    uint64_t now = h2_now_ms();
    uint64_t earned = (now - hc->rtt_refill_ms) / H2_RTT_PING_INTERVAL_MS;
    if (earned >= H2_RTT_PING_BURST - hc->rtt_pings) {
        hc->rtt_pings = H2_RTT_PING_BURST;
        hc->rtt_refill_ms = now;
    } else {
        hc->rtt_pings += (uint32_t)earned;
        hc->rtt_refill_ms += earned * H2_RTT_PING_INTERVAL_MS;
    }
    if (hc->rtt_pings == 0) return;
    hc->rtt_pings--;
    hc->rtt_sampling = false;
    h2_send_ping(hc);
}

/* --- HPACK Integer Decoder --- */

int h2_decode_integer(const unsigned char *buf, size_t len, size_t *pos, uint8_t prefix_bits,
                      uint32_t *value) {
    if (*pos >= len || prefix_bits == 0 || prefix_bits > 8) return -1;
    uint8_t mask = (uint8_t)((1u << prefix_bits) - 1u);
    uint32_t n = buf[*pos] & mask;
    (*pos)++;
    if (n < mask) {
        *value = n;
        return 0;
    }

    uint32_t m = 0;
    while (*pos < len) {
        uint8_t b = buf[(*pos)++];
        if (m > 28) return -1;
        uint64_t add = (uint64_t)(b & 0x7f) << m;
        if (add > UINT32_MAX - n) return -1;
        n += (uint32_t)add;
        if ((b & 0x80) == 0) {
            *value = n;
            return 0;
        }
        m += 7;
    }
    return -1;
}

/* --- Huffman Decoder (RFC 7541 Appendix B) --- */

typedef struct h2_huffman_node {
    struct h2_huffman_node *child[2];
    int symbol;
    bool is_terminal;
} h2_huffman_node;

typedef struct {
    int16_t symbol;
    uint8_t bits;
} h2_huffman_lut_entry;

static h2_huffman_lut_entry h2_huffman_root_lut[256];

static h2_huffman_node h2_huffman_pool[4096];
static size_t h2_huffman_pool_used = 0;
static h2_huffman_node *h2_huffman_root = NULL;
/* The pool is shared mutable state; build the trie exactly once instead of
 * letting concurrent first connections race through lazy init (a lost race
 * could hand a half-built trie to a decoder or exhaust the pool twice). */
static pthread_once_t h2_huffman_once = PTHREAD_ONCE_INIT;

/**
 * @brief Allocate a node from the static Huffman node pool.
 * @return Pooled node with children cleared, or NULL when the pool is
 *         exhausted.
 */
static h2_huffman_node *h2_huffman_alloc_node(void) {
    if (h2_huffman_pool_used >= sizeof(h2_huffman_pool) / sizeof(h2_huffman_pool[0])) return NULL;
    h2_huffman_node *node = &h2_huffman_pool[h2_huffman_pool_used++];
    node->child[0] = node->child[1] = NULL;
    node->symbol = -1;
    node->is_terminal = false;
    return node;
}

/**
 * @brief Build the HPACK Huffman decode tree (RFC 7541 Appendix B).
 * Runs once via pthread_once.  Inserts all 257 codes into a pool-backed
 * binary trie and precomputes the 8-bit root lookup table; on pool
 * exhaustion the tree is left unset so decoding fails cleanly.
 */
static void h2_huffman_init(void) {
    static const struct {
        uint32_t code;
        uint8_t bits;
    } table[257] = {
        {0x00001ff8, 13}, {0x007fffd8, 23}, {0x0fffffe2, 28}, {0x0fffffe3, 28}, {0x0fffffe4, 28},
        {0x0fffffe5, 28}, {0x0fffffe6, 28}, {0x0fffffe7, 28}, {0x0fffffe8, 28}, {0x00ffffea, 24},
        {0x3ffffffc, 30}, {0x0fffffe9, 28}, {0x0fffffea, 28}, {0x3ffffffd, 30}, {0x0fffffeb, 28},
        {0x0fffffec, 28}, {0x0fffffed, 28}, {0x0fffffee, 28}, {0x0fffffef, 28}, {0x0ffffff0, 28},
        {0x0ffffff1, 28}, {0x0ffffff2, 28}, {0x3ffffffe, 30}, {0x0ffffff3, 28}, {0x0ffffff4, 28},
        {0x0ffffff5, 28}, {0x0ffffff6, 28}, {0x0ffffff7, 28}, {0x0ffffff8, 28}, {0x0ffffff9, 28},
        {0x0ffffffa, 28}, {0x0ffffffb, 28}, {0x00000014, 6},  {0x000003f8, 10}, {0x000003f9, 10},
        {0x00000ffa, 12}, {0x00001ff9, 13}, {0x00000015, 6},  {0x000000f8, 8},  {0x000007fa, 11},
        {0x000003fa, 10}, {0x000003fb, 10}, {0x000000f9, 8},  {0x000007fb, 11}, {0x000000fa, 8},
        {0x00000016, 6},  {0x00000017, 6},  {0x00000018, 6},  {0x00000000, 5},  {0x00000001, 5},
        {0x00000002, 5},  {0x00000019, 6},  {0x0000001a, 6},  {0x0000001b, 6},  {0x0000001c, 6},
        {0x0000001d, 6},  {0x0000001e, 6},  {0x0000001f, 6},  {0x0000005c, 7},  {0x000000fb, 8},
        {0x00007ffc, 15}, {0x00000020, 6},  {0x00000ffb, 12}, {0x000003fc, 10}, {0x00001ffa, 13},
        {0x00000021, 6},  {0x0000005d, 7},  {0x0000005e, 7},  {0x0000005f, 7},  {0x00000060, 7},
        {0x00000061, 7},  {0x00000062, 7},  {0x00000063, 7},  {0x00000064, 7},  {0x00000065, 7},
        {0x00000066, 7},  {0x00000067, 7},  {0x00000068, 7},  {0x00000069, 7},  {0x0000006a, 7},
        {0x0000006b, 7},  {0x0000006c, 7},  {0x0000006d, 7},  {0x0000006e, 7},  {0x0000006f, 7},
        {0x00000070, 7},  {0x00000071, 7},  {0x00000072, 7},  {0x000000fc, 8},  {0x00000073, 7},
        {0x000000fd, 8},  {0x00001ffb, 13}, {0x0007fff0, 19}, {0x00001ffc, 13}, {0x00003ffc, 14},
        {0x00000022, 6},  {0x00007ffd, 15}, {0x00000003, 5},  {0x00000023, 6},  {0x00000004, 5},
        {0x00000024, 6},  {0x00000005, 5},  {0x00000025, 6},  {0x00000026, 6},  {0x00000027, 6},
        {0x00000006, 5},  {0x00000074, 7},  {0x00000075, 7},  {0x00000028, 6},  {0x00000029, 6},
        {0x0000002a, 6},  {0x00000007, 5},  {0x0000002b, 6},  {0x00000076, 7},  {0x0000002c, 6},
        {0x00000008, 5},  {0x00000009, 5},  {0x0000002d, 6},  {0x00000077, 7},  {0x00000078, 7},
        {0x00000079, 7},  {0x0000007a, 7},  {0x0000007b, 7},  {0x00007ffe, 15}, {0x000007fc, 11},
        {0x00003ffd, 14}, {0x00001ffd, 13}, {0x0ffffffc, 28}, {0x000fffe6, 20}, {0x003fffd2, 22},
        {0x000fffe7, 20}, {0x000fffe8, 20}, {0x003fffd3, 22}, {0x003fffd4, 22}, {0x003fffd5, 22},
        {0x007fffd9, 23}, {0x003fffd6, 22}, {0x007fffda, 23}, {0x007fffdb, 23}, {0x007fffdc, 23},
        {0x007fffdd, 23}, {0x007fffde, 23}, {0x00ffffeb, 24}, {0x007fffdf, 23}, {0x00ffffec, 24},
        {0x00ffffed, 24}, {0x003fffd7, 22}, {0x007fffe0, 23}, {0x00ffffee, 24}, {0x007fffe1, 23},
        {0x007fffe2, 23}, {0x007fffe3, 23}, {0x007fffe4, 23}, {0x001fffdc, 21}, {0x003fffd8, 22},
        {0x007fffe5, 23}, {0x003fffd9, 22}, {0x007fffe6, 23}, {0x007fffe7, 23}, {0x00ffffef, 24},
        {0x003fffda, 22}, {0x001fffdd, 21}, {0x000fffe9, 20}, {0x003fffdb, 22}, {0x003fffdc, 22},
        {0x007fffe8, 23}, {0x007fffe9, 23}, {0x001fffde, 21}, {0x007fffea, 23}, {0x003fffdd, 22},
        {0x003fffde, 22}, {0x00fffff0, 24}, {0x001fffdf, 21}, {0x003fffdf, 22}, {0x007fffeb, 23},
        {0x007fffec, 23}, {0x001fffe0, 21}, {0x001fffe1, 21}, {0x003fffe0, 22}, {0x001fffe2, 21},
        {0x007fffed, 23}, {0x003fffe1, 22}, {0x007fffee, 23}, {0x007fffef, 23}, {0x000fffea, 20},
        {0x003fffe2, 22}, {0x003fffe3, 22}, {0x003fffe4, 22}, {0x007ffff0, 23}, {0x003fffe5, 22},
        {0x003fffe6, 22}, {0x007ffff1, 23}, {0x03ffffe0, 26}, {0x03ffffe1, 26}, {0x000fffeb, 20},
        {0x0007fff1, 19}, {0x003fffe7, 22}, {0x007ffff2, 23}, {0x003fffe8, 22}, {0x01ffffec, 25},
        {0x03ffffe2, 26}, {0x03ffffe3, 26}, {0x03ffffe4, 26}, {0x07ffffde, 27}, {0x07ffffdf, 27},
        {0x03ffffe5, 26}, {0x00fffff1, 24}, {0x01ffffed, 25}, {0x0007fff2, 19}, {0x001fffe3, 21},
        {0x03ffffe6, 26}, {0x07ffffe0, 27}, {0x07ffffe1, 27}, {0x03ffffe7, 26}, {0x07ffffe2, 27},
        {0x00fffff2, 24}, {0x001fffe4, 21}, {0x001fffe5, 21}, {0x03ffffe8, 26}, {0x03ffffe9, 26},
        {0x0ffffffd, 28}, {0x07ffffe3, 27}, {0x07ffffe4, 27}, {0x07ffffe5, 27}, {0x000fffec, 20},
        {0x00fffff3, 24}, {0x000fffed, 20}, {0x001fffe6, 21}, {0x003fffe9, 22}, {0x001fffe7, 21},
        {0x001fffe8, 21}, {0x007ffff3, 23}, {0x003fffea, 22}, {0x003fffeb, 22}, {0x01ffffee, 25},
        {0x01ffffef, 25}, {0x00fffff4, 24}, {0x00fffff5, 24}, {0x03ffffea, 26}, {0x007ffff4, 23},
        {0x03ffffeb, 26}, {0x07ffffe6, 27}, {0x03ffffec, 26}, {0x03ffffed, 26}, {0x07ffffe7, 27},
        {0x07ffffe8, 27}, {0x07ffffe9, 27}, {0x07ffffea, 27}, {0x07ffffeb, 27}, {0x0ffffffe, 28},
        {0x07ffffec, 27}, {0x07ffffed, 27}, {0x07ffffee, 27}, {0x07ffffef, 27}, {0x07fffff0, 27},
        {0x03ffffee, 26}, {0x3fffffff, 30},
    };

    h2_huffman_node *root = h2_huffman_alloc_node();
    if (!root) return;
    for (int sym = 0; sym <= 256; ++sym) {
        uint32_t code = table[sym].code;
        uint8_t bits = table[sym].bits;
        h2_huffman_node *node = root;
        for (int i = bits - 1; i >= 0; --i) {
            int bit = (int)((code >> i) & 1);
            if (!node->child[bit]) node->child[bit] = h2_huffman_alloc_node();
            if (!node->child[bit]) return; /* pool exhausted: leave root unset */
            node = node->child[bit];
        }
        node->symbol = sym;
        node->is_terminal = true;
    }
    h2_huffman_root = root;

    /* Precompute the 8-bit lookup table for root node transitions. */
    for (int i = 0; i < 256; ++i) {
        h2_huffman_node *n = h2_huffman_root;
        int16_t decoded_sym = -1;
        uint8_t consumed_bits = 0;
        for (int b = 7; b >= 0; --b) {
            int bit = (i >> b) & 1;
            n = n->child[bit];
            if (!n) {
                break;
            }
            if (n->is_terminal) {
                decoded_sym = (int16_t)n->symbol;
                consumed_bits = (uint8_t)(8 - b);
                break;
            }
        }
        h2_huffman_root_lut[i].symbol = decoded_sym;
        h2_huffman_root_lut[i].bits = consumed_bits;
    }
}

/**
 * @brief Decode an HPACK Huffman-coded string (RFC 7541 Appendix B).
 * Lazily initializes the decode tree on first call.
 * @param src Encoded bytes.
 * @param src_len Number of encoded bytes.
 * @param out_len Out: decoded length in bytes.
 * @return Newly allocated NUL-terminated decoded string (caller frees), or
 *         NULL on initialization, allocation, or coding errors.
 */
char *h2_huffman_decode(const unsigned char *src, size_t src_len, size_t *out_len) {
    pthread_once(&h2_huffman_once, h2_huffman_init);
    if (!h2_huffman_root) return NULL;
    size_t cap = src_len * 2 + 1;
    if (cap < 16) cap = 16;
    char *out = (char *)cwist_alloc(cap);
    if (!out) return NULL;
    size_t out_pos = 0;

    uint32_t bit_buf = 0;
    int bit_cnt = 0;
    size_t src_idx = 0;
    h2_huffman_node *node = h2_huffman_root;
    /* Bits consumed since the last symbol, and whether all were 1s: the
     * final padding must be a 1-bit EOS prefix shorter than 8 bits
     * (RFC 7541 section 5.2). */
    unsigned pad_bits = 0;
    bool pad_ones = true;

    while (src_idx < src_len || bit_cnt > 0) {
        /* Keep the bit buffer filled with up to 24 bits. */
        while (bit_cnt <= 24 && src_idx < src_len) {
            bit_buf = (bit_buf << 8) | src[src_idx++];
            bit_cnt += 8;
        }

        /* Speed-up: If we are at the root, try decoding 8 bits using the LUT. */
        if (node == h2_huffman_root && bit_cnt >= 8) {
            uint8_t index = (uint8_t)(bit_buf >> (bit_cnt - 8));
            h2_huffman_lut_entry entry = h2_huffman_root_lut[index];
            if (entry.symbol != -1) {
                if (entry.symbol == 256) {
                    cwist_free(out);
                    return NULL;
                }
                if (out_pos + 1 >= cap) {
                    cap *= 2;
                    char *tmp = (char *)cwist_realloc(out, cap);
                    if (!tmp) {
                        cwist_free(out);
                        return NULL;
                    }
                    out = tmp;
                }
                out[out_pos++] = (char)entry.symbol;
                bit_cnt -= entry.bits;
                pad_bits = 0;
                pad_ones = true;
                continue;
            }
        }

        /* Fallback: bit-by-bit traversal. */
        if (bit_cnt > 0) {
            int bit = (bit_buf >> (bit_cnt - 1)) & 1;
            bit_cnt--;
            pad_bits++;
            if (!bit) pad_ones = false;
            node = node->child[bit];
            if (!node) {
                cwist_free(out);
                return NULL;
            }
            if (node->is_terminal) {
                if (node->symbol == 256) {
                    cwist_free(out);
                    return NULL;
                }
                if (out_pos + 1 >= cap) {
                    cap *= 2;
                    char *tmp = (char *)cwist_realloc(out, cap);
                    if (!tmp) {
                        cwist_free(out);
                        return NULL;
                    }
                    out = tmp;
                }
                out[out_pos++] = (char)node->symbol;
                node = h2_huffman_root;
                pad_bits = 0;
                pad_ones = true;
            }
        } else {
            break;
        }
    }

    if (node != h2_huffman_root && (pad_bits > 7 || !pad_ones)) {
        cwist_free(out);
        return NULL;
    }

    out[out_pos] = '\0';
    if (out_len) *out_len = out_pos;
    return out;
}

/**
 * @brief Decode one HPACK string literal (with optional Huffman coding).
 * Reads the length prefix (7-bit prefix integer with the Huffman flag) and
 * advances @p pos past the encoded bytes.
 * @param buf Buffer holding the encoded header block.
 * @param len Total length of @p buf.
 * @param pos In/out: offset of the string; advanced past it on success.
 * @return Newly allocated string (caller frees), or NULL on malformed input.
 */
static char *h2_decode_string_counted(const unsigned char *buf, size_t len, size_t *pos,
                                      size_t *out_len) {
    if (*pos >= len) return NULL;
    bool huffman = (buf[*pos] & 0x80) != 0;
    uint32_t str_len = 0;
    if (h2_decode_integer(buf, len, pos, 7, &str_len) != 0) return NULL;
    if (str_len > len - *pos) return NULL;

    if (huffman) {
        char *out = h2_huffman_decode(buf + *pos, str_len, out_len);
        *pos += str_len;
        return out;
    }

    char *out = (char *)cwist_alloc((size_t)str_len + 1);
    if (!out) return NULL;
    memcpy(out, buf + *pos, str_len);
    out[str_len] = '\0';
    *pos += str_len;
    if (out_len) *out_len = str_len;
    return out;
}

char *h2_decode_string(const unsigned char *buf, size_t len, size_t *pos) {
    return h2_decode_string_counted(buf, len, pos, NULL);
}

/**
 * @brief Resolve an RFC 7541 static table entry by 1-based index.
 * @param index Static table index (1..61).
 * @return Pointer to the static entry, or NULL for index 0 or out of range.
 */
const cwist_http2_static_header *h2_static_header(uint32_t index) {
    size_t count = sizeof(cwist_http2_static_table) / sizeof(cwist_http2_static_table[0]);
    if (index == 0 || index >= count) return NULL;
    return &cwist_http2_static_table[index];
}

/* --- HPACK Dynamic Table (RFC 7541 section 4) --- */

/* Evict the oldest entries until the table fits within limit. */
static void h2_hpack_evict_to(h2_conn *hc, uint32_t limit) {
    while (hc->hpack_size > limit && hc->hpack_count > 0) {
        uint32_t oldest = (hc->hpack_newest + H2_HPACK_MAX_ENTRIES - (hc->hpack_count - 1)) %
                          H2_HPACK_MAX_ENTRIES;
        h2_hpack_entry *old = hc->hpack_ring[oldest];
        hc->hpack_ring[oldest] = NULL;
        hc->hpack_count--;
        hc->hpack_size -= (uint32_t)old->size;
        cwist_free(old);
    }
}

/* Resolve a full HPACK index: 1..61 static, 62.. dynamic (62 = newest). */
static const h2_hpack_entry *h2_hpack_dynamic_get(const h2_conn *hc, uint32_t index) {
    size_t static_count = sizeof(cwist_http2_static_table) / sizeof(cwist_http2_static_table[0]);
    if (index < static_count) return NULL;
    uint32_t pos = index - (uint32_t)static_count; /* 0 = newest */
    if (pos >= hc->hpack_count) return NULL;
    return hc->hpack_ring[(hc->hpack_newest + H2_HPACK_MAX_ENTRIES - pos) % H2_HPACK_MAX_ENTRIES];
}

/* Insert a name/value pair at the head of the dynamic table, evicting as
 * needed.  An entry larger than the capacity empties the table and is not
 * added (RFC 7541 section 4.4). */
static int h2_hpack_insert(h2_conn *hc, const char *name, size_t name_len, const char *value,
                           size_t value_len) {
    size_t entry_size = name_len + value_len + 32;
    if (entry_size > hc->hpack_capacity) {
        h2_hpack_evict_to(hc, 0);
        return 0;
    }
    h2_hpack_entry *e = (h2_hpack_entry *)cwist_alloc(sizeof(*e) + name_len + value_len + 2);
    if (!e) return -1;
    memcpy(e->data, name, name_len);
    e->data[name_len] = '\0';
    memcpy(e->data + name_len + 1, value, value_len);
    e->data[name_len + 1 + value_len] = '\0';
    e->name = e->data;
    e->value = e->data + name_len + 1;
    e->name_len = name_len;
    e->value_len = value_len;
    e->size = entry_size;
    h2_hpack_evict_to(hc, hc->hpack_capacity - (uint32_t)entry_size);
    /* capacity <= 4096 and entries >= 32 bytes: after the eviction above
     * there is always a free slot. */
    hc->hpack_newest = (hc->hpack_newest + 1) % H2_HPACK_MAX_ENTRIES;
    hc->hpack_ring[hc->hpack_newest] = e;
    hc->hpack_count++;
    hc->hpack_size += (uint32_t)entry_size;
    return 0;
}

/* Apply a dynamic table size update from the peer's encoder, bounded by the
 * capacity we advertised in SETTINGS_HEADER_TABLE_SIZE. */
static int h2_hpack_set_capacity(h2_conn *hc, uint32_t new_size) {
    if (new_size > CWIST_HTTP2_HEADER_TABLE_SIZE) return -1;
    hc->hpack_capacity = new_size;
    h2_hpack_evict_to(hc, new_size);
    return 0;
}

/**
 * @brief Split a request target into path and query components.
 * Splits at the first '?'; when a query is present the query map is reset and
 * reparsed from it.  Without a query the whole target becomes the path.
 * @param req Request whose path/query/query_params are updated.
 * @param path Raw :path pseudo-header value; must not be NULL.
 * @return 0 on success, -1 on allocation failure or malformed query.
 */
static int h2_parse_path(cwist_http_request *req, const char *path) {
    const char *q = strchr(path, '?');
    if (q) {
        cwist_error_t err = cwist_sstring_assign_len(req->path, (char *)path, (size_t)(q - path));
        if (!cwist_error_is_ok(&err)) {
            cwist_error_dispose(&err);
            return -1;
        }
        cwist_error_dispose(&err);
        err = cwist_sstring_assign(req->query, (char *)(q + 1));
        if (!cwist_error_is_ok(&err)) {
            cwist_error_dispose(&err);
            return -1;
        }
        cwist_error_dispose(&err);
        if (req->query_params) {
            cwist_query_map_clear(req->query_params);
        } else {
            req->query_params = cwist_query_map_create_in_arena(req->arena);
        }
        if (!req->query_params) return -1;
        if (req->query->size > 0 &&
            cwist_query_map_parse_checked(req->query_params, req->query->data) != 0) {
            return -1;
        }
    } else {
        cwist_error_t err = cwist_sstring_assign(req->path, (char *)path);
        if (!cwist_error_is_ok(&err)) {
            cwist_error_dispose(&err);
            return -1;
        }
        cwist_error_dispose(&err);
    }
    return 0;
}

typedef struct h2_header_state {
    bool seen_method;
    bool seen_path;
    bool seen_scheme;
    bool seen_authority;
    bool seen_protocol;
    bool seen_regular;
    bool seen_host;
    bool invalid_path;
    bool is_connect;
    bool is_request;
    bool enable_connect_protocol;
    /* Default port of the request's :scheme (443 https, 80 http, 0 other),
     * for comparing Host with :authority. */
    uint16_t default_port;
    uint32_t header_count;
    size_t header_list_size;
} h2_header_state;

/* Split an authority (host [":" port]) into its host and port parts. An
 * IP-literal keeps its brackets; a colon inside them is not a port. */
static void h2_authority_split(const char *a, size_t len, size_t *host_len, const char **port,
                               size_t *port_len) {
    size_t start = 0;
    if (len > 0 && a[0] == '[') {
        const char *close = memchr(a, ']', len);
        start = close ? (size_t)(close - a) + 1 : len;
    }
    const char *colon = start < len ? memchr(a + start, ':', len - start) : NULL;
    *host_len = colon ? (size_t)(colon - a) : len;
    *port = colon ? colon + 1 : NULL;
    *port_len = colon ? len - *host_len - 1 : 0;
}

/* Whether a port string names @p default_port; an empty port (RFC 3986
 * section 3.2.3) is the scheme's default too. */
static bool h2_port_is_default(const char *port, size_t len, uint16_t default_port) {
    if (len == 0) return true;
    if (default_port == 0) return false;
    char buf[8];
    int n = snprintf(buf, sizeof(buf), "%u", (unsigned)default_port);
    return n > 0 && (size_t)n == len && memcmp(buf, port, len) == 0;
}

/* Compare a Host field value with :authority after RFC 3986 section 6.2
 * normalization (RFC 9113 section 8.3.1): host names case-insensitively, and
 * an omitted port equal to the scheme's default (#1588). */
static bool h2_authority_matches(const char *a, size_t a_len, const char *b, size_t b_len,
                                 uint16_t default_port) {
    size_t ah, bh, ap_len, bp_len;
    const char *ap, *bp;
    h2_authority_split(a, a_len, &ah, &ap, &ap_len);
    h2_authority_split(b, b_len, &bh, &bp, &bp_len);
    if (ah != bh || strncasecmp(a, b, ah) != 0) return false;
    if (ap_len == bp_len && (ap_len == 0 || memcmp(ap, bp, ap_len) == 0)) return true;
    return h2_port_is_default(ap, ap_len, default_port) &&
           h2_port_is_default(bp, bp_len, default_port);
}

static bool h2_field_name_is_valid(const char *name, size_t len) {
    if (len == 0) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c <= 0x20 || c >= 0x7f || (c >= 'A' && c <= 'Z') ||
            (c == ':' && (i == 0 ? name[0] != ':' : true)))
            return false;
    }
    return name[0] != ':' || len > 1;
}

static bool h2_field_value_is_valid(const char *value, size_t len) {
    if (len > 0 &&
        (value[0] == ' ' || value[0] == '\t' || value[len - 1] == ' ' || value[len - 1] == '\t'))
        return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)value[i];
        if ((c < 0x20 && c != '\t') || c == 0x7f) return false;
    }
    return true;
}

static int h2_parse_content_length(const char *value, size_t len, size_t *out) {
    if (len == 0) return -1;
    size_t parsed = 0;
    for (size_t i = 0; i < len; i++) {
        if (value[i] < '0' || value[i] > '9' || parsed > (SIZE_MAX - 9) / 10) return -1;
        parsed = parsed * 10 + (size_t)(value[i] - '0');
    }
    *out = parsed;
    return 0;
}

static bool h2_trailer_is_prohibited(const char *name) {
    static const char *const fields[] = {
        "host",          "authorization",   "proxy-authorization", "cookie",
        "set-cookie",    "content-length",  "content-type",        "content-encoding",
        "cache-control", "expect",          "max-forwards",        "te",
        "forwarded",     "x-forwarded-for",
    };
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        if (strcmp(name, fields[i]) == 0) return true;
    }
    return false;
}

static int h2_apply_header(h2_stream *s, const char *name, size_t name_len, const char *value,
                           size_t value_len, h2_header_state *st) {
    if (!s || !s->req || !name || !value || !st) return -1;
    /* The cheap list-size and count limits come before the per-byte field
     * validation, so an oversized field is rejected without a scan. */
    uint64_t field_size = (uint64_t)name_len + (uint64_t)value_len + 32;
    if (field_size > CWIST_HTTP2_MAX_HEADER_BLOCK_SIZE ||
        st->header_list_size > CWIST_HTTP2_MAX_HEADER_BLOCK_SIZE - field_size)
        return -1;
    st->header_list_size += (size_t)field_size;
    cwist_http_request *req = s->req;
    st->header_count++;
    if (st->header_count > CWIST_HTTP2_MAX_HEADERS_PER_REQUEST) {
        CWIST_LOG_WARN("[h2] request exceeds maximum header count %u",
                       (unsigned)CWIST_HTTP2_MAX_HEADERS_PER_REQUEST);
        return -1;
    }
    if (!h2_field_name_is_valid(name, name_len) || !h2_field_value_is_valid(value, value_len))
        return -1;

    if (name[0] == ':') {
        if (st->seen_regular) return -1;
        bool *flag = NULL;
        if (strcmp(name, ":method") == 0)
            flag = &st->seen_method;
        else if (strcmp(name, ":path") == 0)
            flag = &st->seen_path;
        else if (strcmp(name, ":scheme") == 0)
            flag = &st->seen_scheme;
        else if (strcmp(name, ":authority") == 0)
            flag = &st->seen_authority;
        else if (strcmp(name, ":protocol") == 0) {
            if (!st->enable_connect_protocol) return -1;
            flag = &st->seen_protocol;
        } else
            return -1;
        if (*flag) return -1;
        *flag = true;
        if (strcmp(name, ":method") == 0) {
            st->is_connect = value_len == 7 && memcmp(value, "CONNECT", 7) == 0;
            req->method = cwist_http_string_to_method(value);
            s->is_head_request = (req->method == CWIST_HTTP_HEAD);
        } else if (strcmp(name, ":scheme") == 0) {
            if (value_len == 5 && strncasecmp(value, "https", 5) == 0)
                st->default_port = 443;
            else if (value_len == 4 && strncasecmp(value, "http", 4) == 0)
                st->default_port = 80;
        } else if (strcmp(name, ":path") == 0) {
            if (!cwist_http_origin_target_is_valid(value, value_len)) st->invalid_path = true;
            if (h2_parse_path(req, value) != 0) return -1;
        } else if (strcmp(name, ":authority") == 0) {
            if (!cwist_http_host_is_valid(value, value_len)) return -1;
            cwist_error_t herr = cwist_http_header_add(&req->headers, "host", value);
            if (!cwist_error_is_ok(&herr)) {
                cwist_error_dispose(&herr);
                return -1;
            }
        } else if (strcmp(name, ":protocol") == 0) {
            if (value_len == 0) return -1;
            for (size_t i = 0; i < value_len; i++) {
                unsigned char c = (unsigned char)value[i];
                if (c <= 0x20 || c >= 0x7f) return -1;
            }
            cwist_error_t herr = cwist_http_header_add_pseudo(&req->headers, ":protocol", value);
            if (!cwist_error_is_ok(&herr)) {
                cwist_error_dispose(&herr);
                return -1;
            }
        }
        return 0;
    }

    st->seen_regular = true;
    /* Connection-specific fields make the message malformed in any field
     * section, trailers included (RFC 9113 section 8.2.2). */
    if (strcmp(name, "connection") == 0 || strcmp(name, "keep-alive") == 0 ||
        strcmp(name, "proxy-connection") == 0 || strcmp(name, "transfer-encoding") == 0 ||
        strcmp(name, "upgrade") == 0)
        return -1;
    if (strcmp(name, "te") == 0 && (value_len != 8 || memcmp(value, "trailers", 8) != 0)) return -1;
    /* A field that is not allowed in trailers is not acted on: it is dropped
     * (RFC 9110 section 6.5.1). It does not make the message malformed, so
     * the stream is not reset (#1588). */
    if (!st->is_request && h2_trailer_is_prohibited(name)) return 0;
    if (st->is_request && strcmp(name, "expect") == 0 &&
        (value_len != 12 || strncasecmp(value, "100-continue", 12) != 0)) {
        s->expectation_failed = true;
        return 0;
    }
    if (strcmp(name, "host") == 0) {
        if (st->seen_host) return -1;
        if (!cwist_http_host_is_valid(value, value_len)) return -1;
        if (st->seen_authority) {
            const char *authority = cwist_http_header_get(req->headers, "host");
            if (!authority || !h2_authority_matches(authority, strlen(authority), value, value_len,
                                                    st->default_port))
                return -1;
            st->seen_host = true;
            return 0;
        }
        st->seen_host = true;
    }
    if (st->is_request && strcmp(name, "content-length") == 0) {
        size_t content_length;
        if (h2_parse_content_length(value, value_len, &content_length) != 0 ||
            (s->has_content_length && s->content_length != content_length))
            return -1;
        s->has_content_length = true;
        s->content_length = content_length;
        req->content_length = content_length;
    }
    cwist_error_t herr =
        st->is_request && strcmp(name, "cookie") == 0
            ? cwist_http_header_add_cookie_field(&req->headers, value)
            : cwist_http_header_add(st->is_request ? &req->headers : &req->trailers, name, value);
    if (!cwist_error_is_ok(&herr)) {
        cwist_error_dispose(&herr);
        return -1;
    }
    return 0;
}

/* RFC 9110 section 9.3.6 / RFC 9113 section 8.5: CONNECT :authority must be
 * authority-form (host:port) with a port in 1..65535. */
static bool h2_connect_authority_has_port(const char *authority) {
    if (!authority || !authority[0]) return false;
    const char *colon = NULL;
    if (authority[0] == '[') {
        const char *close = strchr(authority, ']');
        if (!close || close[1] != ':') return false;
        colon = close + 1;
    } else {
        colon = strchr(authority, ':');
        if (!colon || colon == authority || strchr(colon + 1, ':')) return false;
    }
    const char *p = colon + 1;
    if (!*p) return false;
    unsigned long port = 0;
    for (; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        port = port * 10u + (unsigned long)(*p - '0');
        if (port > 65535u) return false;
    }
    return port >= 1u;
}

/* Decode result codes: OK, stream-level error (RST_STREAM/PROTOCOL_ERROR),
 * or compression error (connection-level, GOAWAY). */
#define H2_DECODE_OK 0
#define H2_DECODE_STREAM_ERROR 1
#define H2_DECODE_COMPRESSION_ERROR 2
/* The block expanded past CWIST_HTTP2_MAX_DECODED_HEADER_BYTES: connection
 * error ENHANCE_YOUR_CALM. */
#define H2_DECODE_TOO_LARGE 3

/* Header-path return code for an HPACK decoding failure: a connection error
 * of type COMPRESSION_ERROR (RFC 9113 section 4.3), not PROTOCOL_ERROR. */
#define H2_RC_COMPRESSION_ERROR (-3)

/* Account one decoded field against the per-block expansion budget. */
static bool h2_decoded_budget_ok(size_t *decoded, size_t name_len, size_t value_len) {
    size_t field = name_len + value_len + 32;
    if (field > CWIST_HTTP2_MAX_DECODED_HEADER_BYTES ||
        *decoded > CWIST_HTTP2_MAX_DECODED_HEADER_BYTES - field)
        return false;
    *decoded += field;
    return true;
}

/* Decode a header block. @p s may be NULL: the block of a refused or reset
 * stream is then decoded only to keep the HPACK table in sync. Once a field
 * fails (or with no stream) later fields only update the table: they are
 * not validated or copied, so a stream already lost costs no more than the
 * bytes on the wire (#1526). */
static int h2_decode_header_block(h2_conn *hc, h2_stream *s, const unsigned char *payload,
                                  size_t len, bool is_request) {
    size_t pos = 0;
    h2_header_state st;
    memset(&st, 0, sizeof(st));
    st.seen_regular = !is_request;
    st.is_request = is_request;
    st.enable_connect_protocol = hc->enable_connect_protocol;
    bool stream_error = false;
    bool field_seen = false; /* RFC 7541 section 4.2: size updates come first */
    size_t decoded = 0;

    while (pos < len) {
        uint8_t b = payload[pos];
        if ((b & 0xE0) != 0x20) field_seen = true;
        uint32_t name_index = 0;
        char *name = NULL;
        char *value = NULL;
        size_t name_len = 0;
        size_t value_len = 0;
        bool apply = s && !stream_error;

        if (b & 0x80) {
            uint32_t index = 0;
            if (h2_decode_integer(payload, len, &pos, 7, &index) != 0)
                return H2_DECODE_COMPRESSION_ERROR;
            const cwist_http2_static_header *entry = h2_static_header(index);
            const char *iname, *ivalue;
            if (entry && entry->name) {
                iname = entry->name;
                ivalue = entry->value;
                name_len = strlen(iname);
                value_len = strlen(ivalue);
            } else {
                const h2_hpack_entry *dyn = h2_hpack_dynamic_get(hc, index);
                if (!dyn) return H2_DECODE_COMPRESSION_ERROR;
                iname = dyn->name;
                ivalue = dyn->value;
                name_len = dyn->name_len;
                value_len = dyn->value_len;
            }
            if (!h2_decoded_budget_ok(&decoded, name_len, value_len)) return H2_DECODE_TOO_LARGE;
            if (apply && h2_apply_header(s, iname, name_len, ivalue, value_len, &st) != 0)
                stream_error = true;
            continue;
        }

        if ((b & 0xE0) == 0x20) {
            if (field_seen) return H2_DECODE_COMPRESSION_ERROR;
            uint32_t new_size = 0;
            if (h2_decode_integer(payload, len, &pos, 5, &new_size) != 0)
                return H2_DECODE_COMPRESSION_ERROR;
            if (h2_hpack_set_capacity(hc, new_size) != 0) return H2_DECODE_COMPRESSION_ERROR;
            continue;
        }

        bool incremental_indexing = false;
        if ((b & 0x40) == 0x40) {
            incremental_indexing = true;
            if (h2_decode_integer(payload, len, &pos, 6, &name_index) != 0)
                return H2_DECODE_COMPRESSION_ERROR;
        } else if ((b & 0xf0) == 0x00) {
            if (h2_decode_integer(payload, len, &pos, 4, &name_index) != 0)
                return H2_DECODE_COMPRESSION_ERROR;
        } else if ((b & 0xf0) == 0x10) {
            if (h2_decode_integer(payload, len, &pos, 4, &name_index) != 0)
                return H2_DECODE_COMPRESSION_ERROR;
        } else {
            return H2_DECODE_COMPRESSION_ERROR;
        }

        if (name_index > 0) {
            const cwist_http2_static_header *entry = h2_static_header(name_index);
            const char *src = NULL;
            if (entry && entry->name) {
                src = entry->name;
                name_len = strlen(src);
            } else {
                const h2_hpack_entry *dyn = h2_hpack_dynamic_get(hc, name_index);
                if (dyn) {
                    src = dyn->name;
                    name_len = dyn->name_len;
                }
            }
            if (!src) return H2_DECODE_COMPRESSION_ERROR;
            name = (char *)cwist_alloc(name_len + 1);
            if (!name) return H2_DECODE_COMPRESSION_ERROR;
            memcpy(name, src, name_len + 1);
        } else {
            name = h2_decode_string_counted(payload, len, &pos, &name_len);
        }
        value = h2_decode_string_counted(payload, len, &pos, &value_len);
        if (!name || !value) {
            cwist_free(name);
            cwist_free(value);
            return H2_DECODE_COMPRESSION_ERROR;
        }
        if (!h2_decoded_budget_ok(&decoded, name_len, value_len)) {
            cwist_free(name);
            cwist_free(value);
            return H2_DECODE_TOO_LARGE;
        }
        int rc = apply ? h2_apply_header(s, name, name_len, value, value_len, &st) : 0;
        if (incremental_indexing) {
            if (strlen(name) != name_len || strlen(value) != value_len) {
                cwist_free(name);
                cwist_free(value);
                return H2_DECODE_COMPRESSION_ERROR;
            }
            if (h2_hpack_insert(hc, name, name_len, value, value_len) != 0) rc = -2;
        }
        cwist_free(name);
        cwist_free(value);
        if (rc == -2) return H2_DECODE_COMPRESSION_ERROR;
        if (rc != 0) stream_error = true;
    }

    if (!s) return H2_DECODE_OK;
    if (stream_error) return H2_DECODE_STREAM_ERROR;
    if (is_request) {
        bool control_valid;
        if (st.is_connect) {
            const char *authority = cwist_http_header_get(s->req->headers, "host");
            if (st.seen_protocol) {
                /* RFC 8441 Section 4: Extended CONNECT requires :method=CONNECT,
                 * :protocol, :scheme, :path, and :authority (normal URI
                 * authority; port is optional). */
                control_valid = st.enable_connect_protocol && st.seen_method && st.seen_scheme &&
                                st.seen_path && st.seen_authority && authority != NULL;
            } else {
                /* RFC 9113 Section 8.5: Plain CONNECT requires :method=CONNECT
                 * and authority-form :authority (host:port); :scheme and :path
                 * MUST be omitted. */
                control_valid = st.seen_method && st.seen_authority && authority &&
                                h2_connect_authority_has_port(authority) && !st.seen_scheme &&
                                !st.seen_path;
            }
        } else {
            /* :protocol is only valid on CONNECT requests (RFC 8441 Section 4). */
            control_valid = !st.seen_protocol && st.seen_method && st.seen_scheme && st.seen_path &&
                            (st.seen_authority || st.seen_host);
        }
        bool bad_asterisk = st.seen_path && s->req->path->size == 1 &&
                            s->req->path->data[0] == '*' && s->req->method != CWIST_HTTP_OPTIONS;
        if (!control_valid || st.invalid_path || bad_asterisk ||
            (st.seen_path && s->req->path->size == 0))
            return H2_DECODE_STREAM_ERROR;
    }
    return H2_DECODE_OK;
}

/* --- HPACK Response Encoder --- */

/**
 * @brief Encode an integer with an N-bit prefix (RFC 7541 section 5.1).
 * Preserves the high bits of dst[0] outside the prefix mask.
 * @param dst Destination buffer; dst[0] must already hold any flag bits.
 * @param dst_cap Capacity of @p dst in bytes.
 * @param value Integer to encode.
 * @param prefix_bits Number of prefix bits (1..8).
 * @return Bytes written, or 0 when @p dst_cap is too small.
 */
size_t h2_encode_integer(unsigned char *dst, size_t dst_cap, uint32_t value, uint8_t prefix_bits) {
    if (dst_cap == 0) return 0; /* dst[0] itself is outside the buffer */
    uint8_t mask = (uint8_t)((1u << prefix_bits) - 1u);
    unsigned char first = dst[0] & ~mask;
    if (value < mask) {
        dst[0] = first | (uint8_t)value;
        return 1;
    }
    dst[0] = first | mask;
    value -= mask;
    size_t i = 1;
    while (value >= 128) {
        if (i >= dst_cap) return 0;
        dst[i++] = (unsigned char)((value & 0x7F) | 0x80);
        value >>= 7;
    }
    if (i >= dst_cap) return 0;
    dst[i++] = (unsigned char)value;
    return i;
}

/**
 * @brief Encode a literal string without Huffman coding (RFC 7541 section
 * 5.2).
 * @param dst Destination buffer.
 * @param dst_cap Capacity of @p dst in bytes.
 * @param str NUL-terminated string to encode.
 * @return Bytes written, or 0 when @p dst_cap is too small.
 */
size_t h2_encode_string(unsigned char *dst, size_t dst_cap, const char *str) {
    size_t len = strlen(str);
    if (dst_cap == 0) return 0;
    dst[0] = 0x00;
    size_t n = h2_encode_integer(dst, dst_cap, (uint32_t)len, 7);
    if (n == 0 || n + len > dst_cap) return 0;
    memcpy(dst + n, str, len);
    return n + len;
}

/**
 * @brief Encode a lowercased literal string without Huffman coding (RFC 7541
 * section 5.2) directly into the output buffer without fixed-size truncation.
 * @param dst Destination buffer.
 * @param dst_cap Capacity of @p dst in bytes.
 * @param str NUL-terminated string to lowercase and encode.
 * @return Bytes written, or 0 when @p dst_cap is too small.
 */
static size_t h2_encode_string_lower(unsigned char *dst, size_t dst_cap, const char *str) {
    size_t len = strlen(str);
    if (dst_cap == 0 || len >= dst_cap) return 0;
    dst[0] = 0x00;
    size_t n = h2_encode_integer(dst, dst_cap, (uint32_t)len, 7);
    if (n == 0 || len > dst_cap - n) return 0;
    for (size_t i = 0; i < len; ++i) {
        dst[n + i] = (unsigned char)tolower((unsigned char)str[i]);
    }
    return n + len;
}

/**
 * @brief Find a static table entry by header name (case-insensitive).
 * @param name Header name to look up.
 * @return Static table index of the first name match, or 0 when absent.
 */
static int h2_static_table_find_name(const char *name) {
    size_t count = sizeof(cwist_http2_static_table) / sizeof(cwist_http2_static_table[0]);
    for (size_t i = 1; i < count; ++i) {
        if (cwist_http2_static_table[i].name &&
            strcasecmp(cwist_http2_static_table[i].name, name) == 0)
            return (int)i;
    }
    return 0;
}

/**
 * @brief Encode one HPACK literal header field without indexing.
 * @param dst Destination buffer.
 * @param dst_cap Capacity of @p dst in bytes.
 * @param name Header field name (lowercased when encoded literally).
 * @param value Header field value.
 * @return Bytes written, or 0 when @p dst_cap is too small.
 */
static size_t h2_encode_literal_header(unsigned char *dst, size_t dst_cap, const char *name,
                                       const char *value) {
    int name_idx = h2_static_table_find_name(name);
    if (dst_cap == 0) return 0;
    size_t pos = 0;
    dst[pos] = 0x00;
    size_t n = h2_encode_integer(dst + pos, dst_cap - pos, (uint32_t)name_idx, 4);
    if (n == 0) return 0;
    pos += n;
    if (name_idx == 0) {
        n = h2_encode_string_lower(dst + pos, dst_cap - pos, name);
        if (n == 0) return 0;
        pos += n;
    }
    n = h2_encode_string(dst + pos, dst_cap - pos, value);
    if (n == 0) return 0;
    return pos + n;
}

/**
 * @brief Whether a status code forbids a response body (RFC 9113 section
 * 8.1.1).
 * 1xx/204/205/304 responses carry no content; content-length is forbidden on
 * 1xx/204 (and meaningless on 304 here).
 * @param status_code HTTP status code.
 * @retval true No body is permitted.
 * @retval false A body may be sent.
 */
static bool h2_status_forbids_body(int status_code) {
    return (status_code >= 100 && status_code < 200) || status_code == 204 || status_code == 205 ||
           status_code == 304;
}

/**
 * @brief HPACK-encode the response header block into a caller buffer.
 * Emits :status (indexed form for common codes), content-length (skipped in
 * gRPC mode or for bodyless statuses), and the remaining headers.
 * @param res Response whose headers are encoded.
 * @param dst Destination buffer.
 * @param dst_cap Capacity of @p dst in bytes.
 * @param grpc_mode Skip content-length (gRPC framing supplies it).
 * @param head The response answers a HEAD request.
 * @return Bytes written, or 0 when @p dst_cap is too small.
 */
/* RFC 9110 section 5.6.2 token character (tchar) lookup table. */
static const uint8_t h2_tchar_lut[256] = {
    /* 0x00-0x1f */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    /* 0x20-0x2f */ 0, 1, 0, 1, 1, 1, 1, 1, 0, 0, 1, 1, 0, 1, 1, 0,
    /* 0x30-0x3f */ 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0,
    /* 0x40-0x4f */ 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    /* 0x50-0x5f */ 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 1, 1,
    /* 0x60-0x6f */ 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    /* 0x70-0x7f */ 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 0, 1, 0,
};

static bool h2_response_header_name_is_valid(const char *name, size_t len) {
    if (!name || len == 0) return false;
    for (size_t i = 0; i < len; i++) {
        if (!h2_tchar_lut[(unsigned char)name[i]]) return false;
    }
    return true;
}

/* Format unsigned 64-bit integer as base-10 ASCII into dst (capacity >= 21).
 * Returns length excluding the trailing NUL byte. */
static size_t h2_fmt_u64(uint64_t val, char *dst) {
    static const char digits[200] =
        "0001020304050607080910111213141516171819"
        "2021222324252627282930313233343536373839"
        "4041424344454647484950515253545556575859"
        "6061626364656667686970717273747576777879"
        "8081828384858687888990919293949596979899";
    char tmp[24];
    char *p = tmp + sizeof(tmp);
    *--p = '\0';
    while (val >= 100u) {
        uint64_t idx = (val % 100u) * 2u;
        val /= 100u;
        p -= 2;
        memcpy(p, digits + idx, 2);
    }
    if (val >= 10u) {
        uint64_t idx = val * 2u;
        p -= 2;
        memcpy(p, digits + idx, 2);
    } else {
        *--p = (char)('0' + val);
    }
    size_t len = (size_t)((tmp + sizeof(tmp) - 1) - p);
    memcpy(dst, p, len + 1);
    return len;
}

static size_t h2_fmt_int(int val, char *dst) {
    if (val < 0) {
        *dst++ = '-';
        return 1u + h2_fmt_u64((uint64_t)(-(int64_t)val), dst);
    }
    return h2_fmt_u64((uint64_t)val, dst);
}

static bool h2_response_header_value_is_valid(const char *value, size_t len) {
    if (!value) return len == 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)value[i];
        if ((c < 0x20 && c != '\t') || c == 0x7f) return false;
    }
    return true;
}

/* Materialize a cwist_http_response_stream_*() buffer (HTTP/1.1 chunked or
 * HTTP/1.0 raw bytes stored in res->stream_buf) into res->body so HTTP/2 can
 * announce the exact unchunked content-length and send DATA frames (#1867). */
static bool h2_materialize_stream_body(cwist_http_response *res) {
    if (!res || !res->stream_mode) return true;
    if (!res->body) return false;
    if (!res->stream_buf || !res->stream_buf->data || res->stream_buf->size == 0) {
        res->stream_mode = false;
        res->stream_ended = true;
        return true;
    }

    const char *src = res->stream_buf->data;
    size_t len = res->stream_buf->size;
    bool http10 = res->version && res->version->data && res->version->size == 8 &&
                  memcmp(res->version->data, "HTTP/1.0", 8) == 0;

    res->body->size = 0;
    if (res->body->data) res->body->data[0] = '\0';

    if (http10) {
        cwist_error_t err = cwist_sstring_assign_len(res->body, src, len);
        bool ok = cwist_error_is_ok(&err);
        cwist_error_dispose(&err);
        if (!ok) return false;
    } else {
        size_t pos = 0;
        while (pos < len) {
            const char *crlf = (const char *)memmem(src + pos, len - pos, "\r\n", 2);
            if (!crlf) return false;
            size_t line_len = (size_t)(crlf - (src + pos));
            size_t chunk_size = 0;
            size_t i = 0;
            while (i < line_len && src[pos + i] != ';' && src[pos + i] != ' ' &&
                   src[pos + i] != '\t') {
                unsigned char c = (unsigned char)src[pos + i];
                unsigned int digit;
                if (c >= '0' && c <= '9')
                    digit = c - '0';
                else if (c >= 'a' && c <= 'f')
                    digit = c - 'a' + 10;
                else if (c >= 'A' && c <= 'F')
                    digit = c - 'A' + 10;
                else
                    return false;
                if (chunk_size > (SIZE_MAX - digit) / 16) return false;
                chunk_size = chunk_size * 16 + digit;
                i++;
            }
            if (i == 0) return false;
            pos = (size_t)(crlf - src) + 2;
            if (chunk_size == 0) break;
            if (chunk_size > len - pos || len - pos - chunk_size < 2) return false;
            cwist_error_t err = cwist_sstring_append_len(res->body, src + pos, chunk_size);
            bool ok = cwist_error_is_ok(&err);
            cwist_error_dispose(&err);
            if (!ok) return false;
            pos += chunk_size;
            if (src[pos] != '\r' || src[pos + 1] != '\n') return false;
            pos += 2;
        }
    }

    res->stream_buf->size = 0;
    if (res->stream_buf->data) res->stream_buf->data[0] = '\0';
    res->stream_mode = false;
    res->stream_ended = true;
    return true;
}

static uint64_t h2_header_list_add(uint64_t total, size_t name_len, size_t value_len) {
    uint64_t n = (uint64_t)name_len;
    uint64_t v = (uint64_t)value_len;
    if (n > UINT64_MAX - 32u || v > UINT64_MAX - 32u - n) return UINT64_MAX;
    uint64_t entry = n + v + 32u;
    if (entry > UINT64_MAX - total) return UINT64_MAX;
    return total + entry;
}

static uint64_t h2_header_pairs_list_size(const cwist_http2_header *pairs, size_t count) {
    uint64_t total = 0;
    for (size_t i = 0; i < count; i++) {
        if (!pairs[i].name || !pairs[i].value) continue;
        total = h2_header_list_add(total, strlen(pairs[i].name), strlen(pairs[i].value));
    }
    return total;
}

/* Header list size of a response header section: :status plus @p headers. */
static uint64_t h2_status_headers_list_size(int status, const cwist_http2_header *headers,
                                            size_t count) {
    char status_str[16];
    snprintf(status_str, sizeof(status_str), "%d", status);
    uint64_t list_size = h2_header_list_add(0, 7, strlen(status_str));
    uint64_t pairs_size = h2_header_pairs_list_size(headers, count);
    return (pairs_size > UINT64_MAX - list_size) ? UINT64_MAX : list_size + pairs_size;
}

static bool h2_exceeds_peer_header_list_size(const h2_conn *hc, uint64_t list_size) {
    if (!hc) return false;
    uint64_t limit = atomic_load_explicit(&hc->peer_max_header_list_size, memory_order_acquire);
    return list_size > limit;
}

static size_t h2_encode_response_headers(cwist_http_response *res, unsigned char *dst,
                                         size_t dst_cap, bool grpc_mode, bool head,
                                         uint64_t *out_list_size) {
    if (!h2_materialize_stream_body(res)) return 0;
    size_t pos = 0;
    uint64_t list_size = 0;
    const bool bodyless = h2_status_forbids_body(res->status_code);

    switch (res->status_code) {
        case 200:
            if (pos >= dst_cap) return 0;
            dst[pos++] = 0x88;
            list_size = h2_header_list_add(list_size, 7, 3);
            break;
        case 204:
            if (pos >= dst_cap) return 0;
            dst[pos++] = 0x89;
            list_size = h2_header_list_add(list_size, 7, 3);
            break;
        case 206:
            if (pos >= dst_cap) return 0;
            dst[pos++] = 0x8a;
            list_size = h2_header_list_add(list_size, 7, 3);
            break;
        case 304:
            if (pos >= dst_cap) return 0;
            dst[pos++] = 0x8b;
            list_size = h2_header_list_add(list_size, 7, 3);
            break;
        case 400:
            if (pos >= dst_cap) return 0;
            dst[pos++] = 0x8c;
            list_size = h2_header_list_add(list_size, 7, 3);
            break;
        case 404:
            if (pos >= dst_cap) return 0;
            dst[pos++] = 0x8d;
            list_size = h2_header_list_add(list_size, 7, 3);
            break;
        case 500:
            if (pos >= dst_cap) return 0;
            dst[pos++] = 0x8e;
            list_size = h2_header_list_add(list_size, 7, 3);
            break;
        default: {
            char status_str[16];
            size_t status_len = h2_fmt_int(res->status_code, status_str);
            if (pos + 1 > dst_cap) return 0;
            dst[pos] = 0x00;
            size_t n = h2_encode_integer(dst + pos, dst_cap - pos, 0, 4);
            if (n == 0) return 0;
            pos += n;
            n = h2_encode_string(dst + pos, dst_cap - pos, ":status");
            if (n == 0) return 0;
            pos += n;
            n = h2_encode_string(dst + pos, dst_cap - pos, status_str);
            if (n == 0) return 0;
            pos += n;
            list_size = h2_header_list_add(list_size, 7, status_len);
            break;
        }
    }

    size_t body_len = 0;
    if (res->use_file_stream)
        body_len = res->file_stream_len;
    else if (res->is_ptr_body)
        body_len = res->ptr_body_len;
    else if (res->body)
        body_len = res->body->size;

    /* A HEAD response (and a 304) carries no content but describes the
     * representation a GET would return (RFC 9110 sections 9.3.2 and
     * 15.4.5): when the body is empty, the length the application or an
     * upstream set is the one to send, as HTTP/1.1 does, not 0. */
    bool have_app_length = false;
    size_t app_length = 0;
    if (!grpc_mode && body_len == 0 && (head || res->status_code == 304)) {
        for (cwist_http_header_node *n = res->headers; n; n = n->next) {
            if (!n->key || !n->key->data || !n->value || !n->value->data ||
                strcasecmp(n->key->data, "content-length") != 0)
                continue;
            if (h2_parse_content_length(n->value->data, n->value->size, &app_length) == 0)
                have_app_length = true;
            break;
        }
    }

    if (!grpc_mode && (!bodyless || (res->status_code == 304 && have_app_length))) {
        char cl_str[32];
        size_t cl_len = h2_fmt_u64((uint64_t)(have_app_length ? app_length : body_len), cl_str);
        int name_idx = 28; /* RFC 7541 static table: content-length */
        if (name_idx > 0) {
            if (pos + 1 > dst_cap) return 0;
            dst[pos] = 0x00;
            size_t n = h2_encode_integer(dst + pos, dst_cap - pos, (uint32_t)name_idx, 4);
            if (n == 0) return 0;
            pos += n;
        } else {
            if (pos + 1 > dst_cap) return 0;
            dst[pos] = 0x00;
            size_t n = h2_encode_integer(dst + pos, dst_cap - pos, 0, 4);
            if (n == 0) return 0;
            pos += n;
            n = h2_encode_string(dst + pos, dst_cap - pos, "content-length");
            if (n == 0) return 0;
            pos += n;
        }
        size_t n = h2_encode_string(dst + pos, dst_cap - pos, cl_str);
        if (n == 0) return 0;
        pos += n;
        list_size = h2_header_list_add(list_size, 14, cl_len);
    }

    bool have_date = false;
    for (cwist_http_header_node *n = res->headers; n; n = n->next) {
        if (n->key && n->key->data && strcasecmp(n->key->data, "date") == 0) {
            have_date = true;
            break;
        }
    }
    char date_str[36];
    if (!have_date && cwist_get_cached_date_header(date_str)) {
        int name_idx = 33; /* RFC 7541 static table: date */
        if (pos + 1 > dst_cap) return 0;
        dst[pos] = 0x00;
        size_t n = h2_encode_integer(dst + pos, dst_cap - pos, (uint32_t)name_idx, 4);
        if (n == 0) return 0;
        pos += n;
        n = h2_encode_string(dst + pos, dst_cap - pos, date_str);
        if (n == 0) return 0;
        pos += n;
        list_size = h2_header_list_add(list_size, 4, strlen(date_str));
    }

    cwist_http_header_node *curr = res->headers;
    while (curr) {
        if (!curr->key || !curr->key->data || !curr->value || !curr->value->data) {
            curr = curr->next;
            continue;
        }
        /* RFC 9113: skip content-length (already encoded from body_len) */
        if (strcasecmp(curr->key->data, "content-length") == 0) {
            curr = curr->next;
            continue;
        }
        /* RFC 9113 section 8.2.2: connection-specific fields are malformed in
         * HTTP/2; te is only allowed with the value "trailers". */
        if (strcasecmp(curr->key->data, "connection") == 0 ||
            strcasecmp(curr->key->data, "keep-alive") == 0 ||
            strcasecmp(curr->key->data, "proxy-connection") == 0 ||
            strcasecmp(curr->key->data, "transfer-encoding") == 0 ||
            strcasecmp(curr->key->data, "upgrade") == 0 ||
            (strcasecmp(curr->key->data, "te") == 0 &&
             strcasecmp(curr->value->data, "trailers") != 0)) {
            curr = curr->next;
            continue;
        }
        if (bodyless && strcasecmp(curr->key->data, "content-length") == 0) {
            curr = curr->next;
            continue;
        }
        /* gRPC status travels in the trailer HEADERS frame, not here. */
        if (grpc_mode && (strcasecmp(curr->key->data, "grpc-status") == 0 ||
                          strcasecmp(curr->key->data, "grpc-message") == 0 ||
                          strcasecmp(curr->key->data, "grpc-retry-pushback-ms") == 0)) {
            curr = curr->next;
            continue;
        }
        /* Invalid field names (empty, ':', whitespace, CTLs, non-tchar) or
         * control bytes/embedded NUL in values make the response malformed;
         * drop the offending field instead of poisoning the whole response (#1867). */
        if (!h2_response_header_name_is_valid(curr->key->data, curr->key->size) ||
            strlen(curr->key->data) != curr->key->size ||
            !h2_response_header_value_is_valid(curr->value->data, curr->value->size) ||
            strlen(curr->value->data) != curr->value->size) {
            curr = curr->next;
            continue;
        }

        size_t n =
            h2_encode_literal_header(dst + pos, dst_cap - pos, curr->key->data, curr->value->data);
        if (n == 0) return 0;
        pos += n;
        list_size = h2_header_list_add(list_size, curr->key->size, curr->value->size);

        curr = curr->next;
    }

    if (out_list_size) *out_list_size = list_size;
    return pos;
}

/* --- Response Senders --- */

static int h2_stream_write_frame_prefixed_locked(h2_conn *hc, uint8_t type, uint8_t flags,
                                                 uint32_t stream_id, const unsigned char *payload,
                                                 uint32_t len, bool prefix);

static int h2_stream_write_frame_locked(h2_conn *hc, uint8_t type, uint8_t flags,
                                        uint32_t stream_id, const unsigned char *payload,
                                        uint32_t len);

/* Send an encoded header block as HEADERS, splitting into CONTINUATION
 * frames when it exceeds the peer's advertised max frame size.  base_flags
 * (e.g. END_STREAM) applies to the HEADERS frame only.  Caller holds out_mu
 * when hc != NULL so HEADERS and CONTINUATION frames remain contiguous. */
static int h2_send_header_block_locked(h2_conn *hc, cwist_https_connection *conn,
                                       uint32_t stream_id, const unsigned char *block,
                                       size_t block_len, uint32_t max_frame, uint8_t base_flags) {
    if (max_frame == 0) max_frame = CWIST_HTTP2_MAX_FRAME_SIZE;
    size_t sent = 0;
    uint8_t type = CWIST_HTTP2_FRAME_HEADERS;
    uint8_t flags = base_flags;
    while (true) {
        size_t chunk = block_len - sent;
        /* Read hpack_size_update once under out_mu and pass prefix through so
         * a concurrent SETTINGS frame cannot grow the frame past max_frame. */
        bool prefix = h2_headers_need_size_update(hc, type);
        size_t cap = max_frame - (prefix ? 1u : 0u);
        if (cap == 0) return -1;
        if (chunk > cap) chunk = cap;
        uint8_t frame_flags = flags;
        if (sent + chunk == block_len) frame_flags |= CWIST_HTTP2_FLAG_END_HEADERS;
        int rc = hc ? h2_stream_write_frame_prefixed_locked(hc, type, frame_flags, stream_id,
                                                            block + sent, (uint32_t)chunk, prefix)
                    : h2_write_frame_now(conn, type, frame_flags, stream_id, block + sent,
                                         (uint32_t)chunk);
        if (rc != 0) return -1;
        sent += chunk;
        if (sent == block_len) return 0;
        type = CWIST_HTTP2_FRAME_CONTINUATION;
        flags = 0; /* END_STREAM is illegal on CONTINUATION */
    }
}

static int h2_send_header_block(h2_conn *hc, cwist_https_connection *conn, uint32_t stream_id,
                                const unsigned char *block, size_t block_len, uint32_t max_frame,
                                uint8_t base_flags) {
    if (!hc) {
        return h2_send_header_block_locked(NULL, conn, stream_id, block, block_len, max_frame,
                                           base_flags);
    }
    h2_out_lock(hc);
    int rc =
        h2_send_header_block_locked(hc, conn, stream_id, block, block_len, max_frame, base_flags);
    h2_out_unlock(hc);
    return rc;
}

/* Encode response headers into stack_buf if provided and large enough,
 * falling back to a heap buffer that doubles until the block fits (up to
 * 1 MiB).  The old fixed 8 KiB stack buffer made any response with a large
 * header set (big cookies, JWTs) abort the whole connection, which browsers
 * surface as ERR_INVALID_RESPONSE. */
static unsigned char *h2_encode_response_block_buf(cwist_http_response *res,
                                                   unsigned char *stack_buf, size_t stack_cap,
                                                   size_t *out_len, uint64_t *out_list_size,
                                                   bool grpc_mode, bool head) {
    if (stack_buf && stack_cap > 0) {
        uint64_t list_size = 0;
        size_t n =
            h2_encode_response_headers(res, stack_buf, stack_cap, grpc_mode, head, &list_size);
        if (n > 0) {
            *out_len = n;
            if (out_list_size) *out_list_size = list_size;
            return stack_buf;
        }
        if (res->stream_mode) return NULL;
    }
    size_t cap = 16384;
    unsigned char *buf = NULL;
    while (cap <= (1u << 20)) {
        unsigned char *nb = (unsigned char *)cwist_realloc(buf, cap);
        if (!nb) {
            cwist_free(buf);
            return NULL;
        }
        buf = nb;
        uint64_t list_size = 0;
        size_t n = h2_encode_response_headers(res, buf, cap, grpc_mode, head, &list_size);
        if (n > 0) {
            *out_len = n;
            if (out_list_size) *out_list_size = list_size;
            return buf;
        }
        if (res->stream_mode) break;
        cap *= 2;
    }
    cwist_free(buf);
    return NULL;
}

static unsigned char *h2_encode_response_block(cwist_http_response *res, size_t *out_len,
                                               uint64_t *out_list_size, bool grpc_mode, bool head) {
    return h2_encode_response_block_buf(res, NULL, 0, out_len, out_list_size, grpc_mode, head);
}

/* Encode literal (never-indexed, non-huffman) header pairs; used for
 * trailer blocks and hook-driven response headers. */
static size_t h2_encode_header_pairs(unsigned char *dst, size_t dst_cap,
                                     const cwist_http2_header *pairs, size_t count) {
    size_t pos = 0;
    for (size_t i = 0; i < count; i++) {
        if (!pairs[i].name || !pairs[i].value) continue;
        size_t n =
            h2_encode_literal_header(dst + pos, dst_cap - pos, pairs[i].name, pairs[i].value);
        if (n == 0) return 0;
        pos += n;
    }
    return pos;
}

/**
 * @brief Compute a sequenced chunk payload size that fits the current window.
 */
static uint16_t h2_seq_chunk_payload(h2_conn *hc, h2_stream *s, uint32_t max_frame_size) {
    uint16_t max_payload = CWIST_HTTP2_SEQ_CHUNK_PAYLOAD(max_frame_size);
    uint32_t eff_window = h2_send_allowance(hc, s, max_payload + CWIST_SEQ_HEADER_SIZE);
    if (eff_window <= CWIST_SEQ_HEADER_SIZE) return 0;
    uint32_t allowed_payload = eff_window - CWIST_SEQ_HEADER_SIZE;
    return (allowed_payload < (uint32_t)max_payload) ? (uint16_t)allowed_payload : max_payload;
}

/**
 * @brief Send a file body as sequenced DATA frames that resume when credit arrives.
 */
static int h2_send_seq_file_body(h2_conn *hc, h2_stream *s, uint32_t stream_id, int fd,
                                 off_t offset, size_t body_len, uint32_t max_frame_size) {
    if (body_len == 0) return -1;
    if (s->response_chunk_payload == 0) {
        uint16_t chunk_payload = h2_seq_chunk_payload(hc, s, max_frame_size);
        while (chunk_payload == 0) {
            if (h2_connection_send_window(hc) <= CWIST_SEQ_HEADER_SIZE ||
                h2_stream_send_window(hc, s) <= CWIST_SEQ_HEADER_SIZE) {
                if (h2_out_flush(hc) != 0) return -1;
                return 1;
            }
            hc->pacing_waiting = true;
            return 1;
        }
        size_t total_chunks = (body_len - 1) / chunk_payload + 1;
        if (total_chunks > UINT16_MAX) {
            CWIST_LOG_WARN("[h2] sequenced file body needs %zu chunks (max %u); rejecting",
                           total_chunks, (unsigned)UINT16_MAX);
            return -1;
        }
        s->response_chunk_payload = chunk_payload;
        s->response_total_chunks = (uint32_t)total_chunks;
    }

    uint16_t chunk_payload = s->response_chunk_payload;
    const size_t turn_start = s->response_sent;
    while (s->response_chunk_index < s->response_total_chunks && s->response_sent < body_len) {
        if (s->response_sent - turn_start >= CWIST_HTTP2_SEND_QUANTUM) {
            hc->send_more = true;
            return 1;
        }
        if (h2_connection_send_window(hc) == 0 || h2_stream_send_window(hc, s) <= 0) {
            if (h2_out_flush(hc) != 0) return -1;
            return 1;
        }
        size_t remaining = body_len - s->response_sent;
        size_t plen = remaining > chunk_payload ? chunk_payload : remaining;
        size_t chunk_len = CWIST_SEQ_HEADER_SIZE + plen;

        cwist_scratch_t chunk_s CWIST_SCRATCH_DEFER = {0};
        unsigned char *chunk = (unsigned char *)cwist_scratch_alloc(&chunk_s, chunk_len);
        if (!chunk) return -1;
        size_t got = 0;
        while (got < plen) {
            ssize_t r;
            do {
                r = pread(fd, chunk + CWIST_SEQ_HEADER_SIZE + got, plen - got,
                          offset + (off_t)(s->response_sent + got));
            } while (r < 0 && errno == EINTR);
            if (r <= 0) return -1;
            got += (size_t)r;
        }
        uint32_t index = s->response_chunk_index + 1;
        cwist_seq_chunk_build_header(chunk, index, (uint16_t)s->response_total_chunks,
                                     (uint16_t)plen, chunk_payload);
        uint8_t flags = (index == s->response_total_chunks) ? CWIST_HTTP2_FLAG_END_STREAM : 0;

        h2_out_lock(hc);
        h2_fc_lock(hc);
        if (h2_send_allowance_raw(hc, s, (uint32_t)chunk_len) < chunk_len) {
            bool exhausted = (hc->fc.send_window < (uint32_t)chunk_len ||
                              s->fc.send_window < (int64_t)chunk_len);
            h2_fc_unlock(hc);
            if (h2_out_flush_raw(hc) != 0) {
                h2_out_unlock(hc);
                return -1;
            }
            h2_out_unlock(hc);
            if (!exhausted) hc->pacing_waiting = true;
            return 1;
        }
        s->send_xor ^= h2_xor_bytes(chunk, chunk_len);
        h2_commit_send_raw(hc, s, (uint32_t)chunk_len);
        h2_fc_unlock(hc);
        if (h2_stream_write_frame_locked(hc, CWIST_HTTP2_FRAME_DATA, flags, stream_id, chunk,
                                         (uint32_t)chunk_len) != 0) {
            h2_out_unlock(hc);
            return -1;
        }
        h2_out_unlock(hc);
        s->response_sent += plen;
        s->response_chunk_index = index;
    }
    return h2_out_flush(hc);
}

/**
 * @brief Send a memory body as sequenced DATA frames that resume when credit arrives.
 */
static int h2_send_seq_memory_body(h2_conn *hc, h2_stream *s, uint32_t stream_id,
                                   const uint8_t *body_data, size_t body_len,
                                   uint32_t max_frame_size) {
    if (s->response_chunk_payload == 0) {
        uint16_t chunk_payload = h2_seq_chunk_payload(hc, s, max_frame_size);
        while (chunk_payload == 0) {
            if (h2_connection_send_window(hc) <= CWIST_SEQ_HEADER_SIZE ||
                h2_stream_send_window(hc, s) <= CWIST_SEQ_HEADER_SIZE) {
                if (h2_out_flush(hc) != 0) return -1;
                return 1;
            }
            hc->pacing_waiting = true;
            return 1;
        }
        if (body_len == 0) return -1;
        size_t total_chunks = (body_len - 1) / chunk_payload + 1;
        if (total_chunks > UINT16_MAX) {
            CWIST_LOG_WARN("[h2] sequenced memory body needs %zu chunks (max %u); rejecting",
                           total_chunks, (unsigned)UINT16_MAX);
            return -1;
        }
        s->response_chunk_payload = chunk_payload;
        s->response_total_chunks = (uint32_t)total_chunks;
    }

    cwist_seq_message_t msg;
    if (!cwist_seq_split(body_data, body_len, s->response_chunk_payload, &msg)) return -1;

    /* Splitting copies the whole body, so a resumed turn is kept long. */
    const size_t turn_start = s->response_sent;
    const size_t turn_len =
        CWIST_HTTP2_SEND_QUANTUM > body_len / 8 ? CWIST_HTTP2_SEND_QUANTUM : body_len / 8;
    for (size_t i = s->response_chunk_index; i < msg.count; i = s->response_chunk_index) {
        if (s->response_sent - turn_start >= turn_len) {
            hc->send_more = true;
            cwist_seq_message_free(&msg);
            return 1;
        }
        if (h2_connection_send_window(hc) == 0 || h2_stream_send_window(hc, s) <= 0) {
            if (h2_out_flush(hc) != 0) goto fail;
            cwist_seq_message_free(&msg);
            return 1;
        }
        size_t chunk_len = msg.chunk_lens[i];
        uint8_t flags = (i + 1 == msg.count) ? CWIST_HTTP2_FLAG_END_STREAM : 0;
        h2_out_lock(hc);
        h2_fc_lock(hc);
        if (h2_send_allowance_raw(hc, s, (uint32_t)chunk_len) < chunk_len) {
            bool exhausted = (hc->fc.send_window < (uint32_t)chunk_len ||
                              s->fc.send_window < (int64_t)chunk_len);
            h2_fc_unlock(hc);
            if (h2_out_flush_raw(hc) != 0) {
                h2_out_unlock(hc);
                goto fail;
            }
            h2_out_unlock(hc);
            cwist_seq_message_free(&msg);
            if (!exhausted) hc->pacing_waiting = true;
            return 1;
        }
        s->send_xor ^= h2_xor_bytes(msg.chunks[i], chunk_len);
        h2_commit_send_raw(hc, s, (uint32_t)chunk_len);
        h2_fc_unlock(hc);
        if (h2_stream_write_frame_locked(hc, CWIST_HTTP2_FRAME_DATA, flags, stream_id,
                                         msg.chunks[i], (uint32_t)chunk_len) != 0) {
            h2_out_unlock(hc);
            goto fail;
        }
        h2_out_unlock(hc);
        s->response_sent += chunk_len - CWIST_SEQ_HEADER_SIZE;
        s->response_chunk_index++;
    }

    cwist_seq_message_free(&msg);
    return h2_out_flush(hc);

fail:
    cwist_seq_message_free(&msg);
    return -1;
}

/* --- Hook-driven stream senders (public API) ---
 *
 * Called from hook-taken stream handler threads; frames are appended under
 * out_mu (so a whole frame never interleaves with dispatcher writes) and
 * flushed immediately for low-latency streaming. */

/**
 * @brief Take the outbound batch buffer mutex.
 * Serializes frame writes between the dispatcher loop and hook-taken handler
 * threads.  No-op when the mutex was never initialized.
 */
static void h2_out_lock(h2_conn *hc) {
    if (hc->out_mu_init) pthread_mutex_lock(&hc->out_mu);
}

/**
 * @brief Release the outbound batch buffer mutex.  No-op when the mutex was
 * never initialized.
 */
static void h2_out_unlock(h2_conn *hc) {
    if (hc->out_mu_init) pthread_mutex_unlock(&hc->out_mu);
}

/* Caller holds out_mu. */
static int h2_stream_write_frame_prefixed_locked(h2_conn *hc, uint8_t type, uint8_t flags,
                                                 uint32_t stream_id, const unsigned char *payload,
                                                 uint32_t len, bool prefix) {
    unsigned char frame[CWIST_HTTP2_FRAME_HEADER_SIZE];
    h2_make_frame_header(frame, len + (prefix ? 1u : 0u), type, flags, stream_id);
    if (h2_out_append_noflush_raw(hc, frame, sizeof(frame)) != 0) return -1;
    if (prefix && h2_out_append_noflush_raw(hc, &h2_hpack_size_update_zero, 1) != 0) return -1;
    if (len > 0 && payload) {
        if (h2_out_append_noflush_raw(hc, payload, len) != 0) return -1;
    }
    if (hc->out_len >= h2_batch_threshold()) return h2_out_flush_raw(hc);
    return 0;
}

static int h2_stream_write_frame_locked(h2_conn *hc, uint8_t type, uint8_t flags,
                                        uint32_t stream_id, const unsigned char *payload,
                                        uint32_t len) {
    return h2_stream_write_frame_prefixed_locked(hc, type, flags, stream_id, payload, len, false);
}

/* Caller holds out_mu.  Encode :status plus literal header pairs into a
 * heap block (doubling until it fits, capped at 1 MiB). */
static unsigned char *h2_encode_stream_block_locked(int status, const cwist_http2_header *pairs,
                                                    size_t count, size_t *out_len) {
    size_t cap = 1024;
    unsigned char *buf = NULL;
    while (cap <= (1u << 20)) {
        unsigned char *nb = (unsigned char *)cwist_realloc(buf, cap);
        if (!nb) {
            cwist_free(buf);
            return NULL;
        }
        buf = nb;
        size_t pos = 0;
        if (status == 200) {
            buf[pos++] = 0x88;
        } else {
            char status_str[16];
            snprintf(status_str, sizeof(status_str), "%d", status);
            buf[pos] = 0x00;
            size_t n = h2_encode_integer(buf + pos, cap - pos, 0, 4);
            if (n == 0) goto grow;
            pos += n;
            n = h2_encode_string(buf + pos, cap - pos, ":status");
            if (n == 0) goto grow;
            pos += n;
            n = h2_encode_string(buf + pos, cap - pos, status_str);
            if (n == 0) goto grow;
            pos += n;
        }
        {
            size_t n = h2_encode_header_pairs(buf + pos, cap - pos, pairs, count);
            if (n == 0 && count > 0) goto grow;
            pos += n;
        }
        *out_len = pos;
        return buf;
    grow:
        cap *= 2;
    }
    cwist_free(buf);
    return NULL;
}

int cwist_http2_stream_send_headers(cwist_h2_stream *stream, int status,
                                    const cwist_http2_header *headers, size_t header_count,
                                    int end_stream) {
    if (!stream || !stream->hc) return -1;
    h2_conn *hc = stream->hc;
    uint64_t list_size = h2_status_headers_list_size(status, headers, header_count);
    if (h2_exceeds_peer_header_list_size(hc, list_size)) {
        CWIST_LOG_WARN("[HTTP/2] stream %u headers (%llu bytes) exceed peer "
                       "SETTINGS_MAX_HEADER_LIST_SIZE",
                       stream->stream_id, (unsigned long long)list_size);
        return -1;
    }
    h2_out_lock(hc);
    size_t block_len = 0;
    unsigned char *block = h2_encode_stream_block_locked(status, headers, header_count, &block_len);
    if (!block) {
        h2_out_unlock(hc);
        return -1;
    }
    uint8_t flags = end_stream ? CWIST_HTTP2_FLAG_END_STREAM : 0;
    int rc = h2_send_header_block_locked(hc, hc->conn, stream->stream_id, block, block_len,
                                         hc->peer_max_frame_size, flags);
    cwist_free(block);
    if (rc == 0) rc = h2_out_flush_raw(hc);
    h2_out_unlock(hc);
    return rc;
}

/**
 * @brief Send DATA on a hook-taken stream, honoring flow-control credit.
 * Splits @p data into peer_max_frame_size chunks.  When the send window is
 * exhausted the batch buffer is flushed and the calling handler thread parks
 * on the connection's fc_cond until the dispatcher applies WINDOW_UPDATE
 * credit or the stream goes away; credit is re-checked under out_mu before
 * each frame is written.
 * @param stream Stream to send on; must belong to a live connection.
 * @param data Payload bytes.
 * @param len Payload length.
 * @return 0 when the whole payload was queued/written, -1 on send failure or
 *         stream/connection teardown.
 */
/* Wake any handler thread blocked in h2_fc_wait_credit() on this stream and
 * prevent further DATA frames from being emitted (used by gRPC deadline/fail
 * paths on the dispatcher thread to break session->wmu deadlocks). */
void cwist_http2_stream_abort_send(cwist_h2_stream *stream) {
    if (!stream || !stream->hc) return;
    h2_conn *hc = stream->hc;
    if (!hc->fc_mu_init) return;
    pthread_mutex_lock(&hc->fc_mu);
    stream->send_aborted = true;
    pthread_cond_broadcast(&hc->fc_cond);
    pthread_mutex_unlock(&hc->fc_mu);
}

int cwist_http2_stream_send_data(cwist_h2_stream *stream, const unsigned char *data, size_t len) {
    if (!stream || !stream->hc) return -1;
    h2_conn *hc = stream->hc;
    uint32_t max_frame = hc->peer_max_frame_size;
    if (max_frame == 0) max_frame = CWIST_HTTP2_MAX_FRAME_SIZE;

    size_t sent = 0;
    int rc = 0;
    while (sent < len) {
        uint32_t chunk = (uint32_t)((len - sent) > max_frame ? max_frame : (len - sent));
        if (h2_send_allowance(hc, stream, chunk) == 0) {
            /* No peer credit: the handler thread must not read the socket
             * (the dispatcher owns reads), so flush whatever is batched and
             * wait for the dispatcher to apply WINDOW_UPDATE credit. */
            if (h2_out_flush(hc) != 0) {
                rc = -1;
                break;
            }
            if (h2_fc_wait_credit(hc, stream) != 0) {
                rc = -1;
                break;
            }
        }
        h2_out_lock(hc);
        h2_fc_lock(hc);
        if (stream->send_aborted || stream->fc_detached) {
            h2_fc_unlock(hc);
            h2_out_unlock(hc);
            rc = -1;
            break;
        }
        /* Recheck under out_mu: another handler thread may have consumed the
         * credit between our wait and the lock. */
        uint32_t allowed = h2_send_allowance_raw(hc, stream, chunk);
        if (allowed == 0) {
            h2_fc_unlock(hc);
            h2_out_unlock(hc);
            continue;
        }
        h2_commit_send_raw(hc, stream, allowed);
        h2_fc_unlock(hc);
        if (h2_stream_write_frame_locked(hc, CWIST_HTTP2_FRAME_DATA, 0, stream->stream_id,
                                         data + sent, allowed) != 0) {
            h2_out_unlock(hc);
            rc = -1;
            break;
        }
        sent += allowed;
        if (sent >= len) rc = h2_out_flush_raw(hc);
        h2_out_unlock(hc);
        if (rc != 0) break;
    }
    return rc;
}

int cwist_http2_stream_send_trailers(cwist_h2_stream *stream, const cwist_http2_header *trailers,
                                     size_t trailer_count) {
    if (!stream || !stream->hc) return -1;
    h2_conn *hc = stream->hc;
    uint64_t list_size = h2_header_pairs_list_size(trailers, trailer_count);
    if (h2_exceeds_peer_header_list_size(hc, list_size)) {
        CWIST_LOG_WARN("[HTTP/2] stream %u trailers (%llu bytes) exceed peer "
                       "SETTINGS_MAX_HEADER_LIST_SIZE",
                       stream->stream_id, (unsigned long long)list_size);
        return -1;
    }
    unsigned char stack_block[1024];
    size_t block_len =
        h2_encode_header_pairs(stack_block, sizeof(stack_block), trailers, trailer_count);
    unsigned char *block = stack_block;
    if (block_len == 0 && trailer_count > 0) {
        /* Oversized trailer set: grow on the heap. */
        size_t cap = 4096;
        block = NULL;
        while (cap <= (1u << 20)) {
            unsigned char *nb = (unsigned char *)cwist_realloc(block, cap);
            if (!nb) {
                cwist_free(block);
                return -1;
            }
            block = nb;
            block_len = h2_encode_header_pairs(block, cap, trailers, trailer_count);
            if (block_len > 0) break;
            cap *= 2;
        }
        if (block_len == 0) {
            cwist_free(block);
            return -1;
        }
    }
    h2_out_lock(hc);
    int rc = h2_send_header_block_locked(hc, hc->conn, stream->stream_id, block, block_len,
                                         hc->peer_max_frame_size, CWIST_HTTP2_FLAG_END_STREAM);
    if (rc == 0) rc = h2_out_flush_raw(hc);
    h2_out_unlock(hc);
    if (block != stack_block) cwist_free(block);
    return rc;
}

/* Offer a newly completed request header block to the stream hooks.  On
 * takeover the hook assumes ownership of the request object. */
static void h2_hook_offer(h2_conn *hc, h2_stream *s) {
    if (!s || s->hook_offered || !hc->hooks || !hc->hooks->on_headers || !s->req) return;
    s->hook_offered = true;
    void *hctx = hc->hooks->on_headers(hc->hook_ctx, s->req, s);
    if (hctx) {
        s->hook_ctx = hctx;
        s->req = NULL; /* ownership moved to the hook session */
    }
}

/**
 * @brief Whether a response is a gRPC response.
 * @param res Response to inspect.
 * @retval true Its content-type starts with "application/grpc".
 * @retval false Otherwise, or when no content-type is present.
 */
static bool h2_response_is_grpc(cwist_http_response *res) {
    const char *ct = cwist_http_header_get(res->headers, "content-type");
    if (!ct) ct = cwist_http_header_get(res->headers, "Content-Type");
    return ct && strncmp(ct, "application/grpc", 16) == 0;
}

/**
 * @brief Case-insensitive lookup of a response header value.
 * @param res Response whose header list is searched.
 * @param name Header name to find.
 * @return Pointer to the header value, or NULL when absent.
 */
static const char *h2_grpc_header_value(cwist_http_response *res, const char *name) {
    for (cwist_http_header_node *h = res->headers; h; h = h->next) {
        if (h->key && h->key->data && h->value && h->value->data &&
            strcasecmp(h->key->data, name) == 0)
            return h->value->data;
    }
    return NULL;
}

/* Emit the gRPC trailer block (grpc-status/grpc-message, last write wins,
 * plus optional grpc-retry-pushback-ms) as a dedicated HEADERS frame with
 * END_STREAM. */
static int h2_send_grpc_trailers(h2_conn *hc, uint32_t stream_id, cwist_http_response *res,
                                 uint32_t max_frame) {
    const char *status = h2_grpc_header_value(res, "grpc-status");
    const char *message = h2_grpc_header_value(res, "grpc-message");
    const char *pushback = h2_grpc_header_value(res, "grpc-retry-pushback-ms");
    cwist_http2_header pairs[3];
    size_t count = 0;
    pairs[count].name = "grpc-status";
    pairs[count].value = status ? status : "0";
    count++;
    if (message) {
        pairs[count].name = "grpc-message";
        pairs[count].value = message;
        count++;
    }
    if (pushback) {
        pairs[count].name = "grpc-retry-pushback-ms";
        pairs[count].value = pushback;
        count++;
    }
    uint64_t list_size = h2_header_pairs_list_size(pairs, count);
    if (h2_exceeds_peer_header_list_size(hc, list_size)) {
        CWIST_LOG_WARN("[HTTP/2] stream %u gRPC trailers (%llu bytes) exceed peer "
                       "SETTINGS_MAX_HEADER_LIST_SIZE; resetting stream",
                       stream_id, (unsigned long long)list_size);
        return h2_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR);
    }
    unsigned char stack_block[1024];
    size_t block_len = h2_encode_header_pairs(stack_block, sizeof(stack_block), pairs, count);
    unsigned char *block = stack_block;
    if (block_len == 0) {
        size_t cap = 4096;
        block = NULL;
        while (cap <= (1u << 20)) {
            unsigned char *nb = (unsigned char *)cwist_realloc(block, cap);
            if (!nb) {
                cwist_free(block);
                return -1;
            }
            block = nb;
            block_len = h2_encode_header_pairs(block, cap, pairs, count);
            if (block_len > 0) break;
            cap *= 2;
        }
        if (block_len == 0) {
            cwist_free(block);
            return -1;
        }
    }
    int rc = h2_send_header_block(hc, hc->conn, stream_id, block, block_len, max_frame,
                                  CWIST_HTTP2_FLAG_END_STREAM);
    if (block != stack_block) cwist_free(block);
    return rc;
}

/* gRPC error responses go out Trailers-Only (PROTOCOL-HTTP2, gRFC A6): one
 * HEADERS frame carrying :status 200, content-type, grpc-accept-encoding and
 * the grpc-status/message/pushback fields with END_STREAM, no DATA.  Keeping
 * Response-Headers unsent is what lets conforming clients retry the RPC. */
static int h2_send_grpc_trailers_only(h2_conn *hc, uint32_t stream_id, cwist_http_response *res,
                                      uint32_t max_frame) {
    size_t base_len = 0;
    uint64_t base_list_size = 0;
    unsigned char *block = h2_encode_response_block(res, &base_len, &base_list_size, true, false);
    if (!block) return -1;
    const char *status = h2_grpc_header_value(res, "grpc-status");
    const char *message = h2_grpc_header_value(res, "grpc-message");
    const char *pushback = h2_grpc_header_value(res, "grpc-retry-pushback-ms");
    cwist_http2_header pairs[3];
    size_t count = 0;
    pairs[count].name = "grpc-status";
    pairs[count].value = status ? status : "13";
    count++;
    if (message) {
        pairs[count].name = "grpc-message";
        pairs[count].value = message;
        count++;
    }
    if (pushback) {
        pairs[count].name = "grpc-retry-pushback-ms";
        pairs[count].value = pushback;
        count++;
    }
    uint64_t pairs_size = h2_header_pairs_list_size(pairs, count);
    uint64_t total_list_size =
        (pairs_size > UINT64_MAX - base_list_size) ? UINT64_MAX : base_list_size + pairs_size;
    if (h2_exceeds_peer_header_list_size(hc, total_list_size)) {
        cwist_free(block);
        CWIST_LOG_WARN("[HTTP/2] stream %u gRPC trailers-only (%llu bytes) exceed peer "
                       "SETTINGS_MAX_HEADER_LIST_SIZE; resetting stream",
                       stream_id, (unsigned long long)total_list_size);
        return h2_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR);
    }
    size_t cap = 4096;
    size_t tail_len = 0;
    unsigned char *tail = NULL;
    while (cap <= (1u << 20)) {
        unsigned char *nb = (unsigned char *)cwist_realloc(tail, cap);
        if (!nb) {
            cwist_free(tail);
            cwist_free(block);
            return -1;
        }
        tail = nb;
        tail_len = h2_encode_header_pairs(tail, cap, pairs, count);
        if (tail_len > 0) break;
        cap *= 2;
    }
    if (tail_len == 0 || tail_len > SIZE_MAX - base_len) {
        cwist_free(tail);
        cwist_free(block);
        return -1;
    }
    size_t total_len = base_len + tail_len;
    unsigned char *nb = (unsigned char *)cwist_realloc(block, total_len);
    if (!nb) {
        cwist_free(tail);
        cwist_free(block);
        return -1;
    }
    block = nb;
    memcpy(block + base_len, tail, tail_len);
    cwist_free(tail);
    int rc = h2_send_header_block(hc, hc->conn, stream_id, block, total_len, max_frame,
                                  CWIST_HTTP2_FLAG_END_STREAM);
    cwist_free(block);
    return rc;
}

static int h2_send_response_hc(h2_conn *hc, uint32_t stream_id, cwist_http_response *res,
                               bool standard_data) {
    h2_stream *s = h2_stream_find(hc, stream_id);
    if (!s) return -1;

    if (res->status_code < 200 || res->status_code > 999) {
        CWIST_LOG_WARN("[HTTP/2] invalid status %d; coercing to 500", res->status_code);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
    }

    /* gRPC responses carry grpc-status in a trailer HEADERS frame, so the
     * main header block and the DATA frames never set END_STREAM. */
    bool grpc_mode = h2_response_is_grpc(res);

    if (!grpc_mode && res->stream_mode && !h2_materialize_stream_body(res)) return -1;

    size_t body_len = 0;
    const unsigned char *body_data = NULL;
    if (grpc_mode) {
        if (res->body) {
            body_len = res->body->size;
            body_data = (const unsigned char *)res->body->data;
        }
    } else if (res->use_file_stream) {
        body_len = res->file_stream_len;
    } else if (res->is_ptr_body) {
        body_len = res->ptr_body_len;
        body_data = (const unsigned char *)res->ptr_body;
    } else if (res->body) {
        body_len = res->body->size;
        body_data = (const unsigned char *)res->body->data;
    }

    bool head = s->is_head_request || (s->req && s->req->method == CWIST_HTTP_HEAD);
    bool no_content = h2_status_forbids_body(res->status_code) || head;
    uint32_t max_frame = hc->peer_max_frame_size;
    if (max_frame == 0) max_frame = CWIST_HTTP2_MAX_FRAME_SIZE;

    if (!s->response_headers_sent) {
        if (grpc_mode) {
            const char *gs = h2_grpc_header_value(res, "grpc-status");
            if (gs && strcmp(gs, "0") != 0)
                return h2_send_grpc_trailers_only(hc, stream_id, res, max_frame);
        }

        uint8_t header_flags = 0;
        if (body_len == 0 || no_content) {
            body_len = 0;
            if (!grpc_mode) header_flags |= CWIST_HTTP2_FLAG_END_STREAM;
        }
        unsigned char stack_block[4096];
        size_t block_len = 0;
        uint64_t list_size = 0;
        unsigned char *block = h2_encode_response_block_buf(
            res, stack_block, sizeof(stack_block), &block_len, &list_size, grpc_mode, head);
        if (!block) return -1;
        if (h2_exceeds_peer_header_list_size(hc, list_size)) {
            if (block != stack_block) cwist_free(block);
            CWIST_LOG_WARN("[HTTP/2] stream %u response headers (%llu bytes) exceed peer "
                           "SETTINGS_MAX_HEADER_LIST_SIZE; resetting stream",
                           stream_id, (unsigned long long)list_size);
            return h2_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR);
        }
        int rc = h2_send_header_block(hc, hc->conn, stream_id, block, block_len, max_frame,
                                      header_flags);
        if (block != stack_block) cwist_free(block);
        if (rc != 0) return -1;
        s->response_headers_sent = true;
    }

    if (body_len == 0 || no_content) {
        if (grpc_mode) return h2_send_grpc_trailers(hc, stream_id, res, max_frame);
        return 0;
    }

    if (grpc_mode) {
        size_t sent = s->response_sent;
        const size_t turn_start = sent;
        while (sent < body_len) {
            if (sent - turn_start >= CWIST_HTTP2_SEND_QUANTUM) {
                hc->send_more = true;
                return 1;
            }
            if (h2_connection_send_window(hc) == 0 || h2_stream_send_window(hc, s) <= 0) {
                if (h2_out_flush(hc) != 0) return -1;
                return 1;
            }
            size_t remaining = body_len - sent;
            uint32_t chunk = (uint32_t)(remaining > max_frame ? max_frame : remaining);
            h2_out_lock(hc);
            h2_fc_lock(hc);
            uint32_t allowed = h2_send_allowance_raw(hc, s, chunk);
            if (allowed == 0) {
                bool exhausted = (hc->fc.send_window == 0 || s->fc.send_window <= 0);
                h2_fc_unlock(hc);
                if (h2_out_flush_raw(hc) != 0) {
                    h2_out_unlock(hc);
                    return -1;
                }
                h2_out_unlock(hc);
                if (!exhausted) hc->pacing_waiting = true;
                return 1;
            }
            s->send_xor ^= h2_xor_bytes(body_data + sent, allowed);
            h2_commit_send_raw(hc, s, allowed);
            h2_fc_unlock(hc);
            if (h2_stream_write_frame_locked(hc, CWIST_HTTP2_FRAME_DATA, 0, stream_id,
                                             body_data + sent, allowed) != 0) {
                h2_out_unlock(hc);
                return -1;
            }
            h2_out_unlock(hc);
            sent += allowed;
            s->response_sent = sent;
            if (allowed < chunk && h2_connection_send_window(hc) > 0 &&
                h2_stream_send_window(hc, s) > 0) {
                if (h2_out_flush(hc) != 0) return -1;
                hc->pacing_waiting = true;
                return 1;
            }
        }
        return h2_send_grpc_trailers(hc, stream_id, res, max_frame);
    }

    if (hc->sequenced_data && !standard_data) {
        if (res->use_file_stream && res->file_stream_fd >= 0)
            return h2_send_seq_file_body(hc, s, stream_id, res->file_stream_fd,
                                         res->file_stream_offset, body_len, max_frame);
        return h2_send_seq_memory_body(hc, s, stream_id, body_data, body_len, max_frame);
    }

    size_t sent = s->response_sent;
    const size_t turn_start = sent;
    while (sent < body_len) {
        if (sent - turn_start >= CWIST_HTTP2_SEND_QUANTUM) {
            hc->send_more = true;
            return 1;
        }
        if (h2_connection_send_window(hc) == 0 || h2_stream_send_window(hc, s) <= 0) {
            if (h2_out_flush(hc) != 0) return -1;
            return 1;
        }
        size_t remaining = body_len - sent;
        uint32_t chunk = (uint32_t)(remaining > max_frame ? max_frame : remaining);
        h2_out_lock(hc);
        h2_fc_lock(hc);
        uint32_t allowed = h2_send_allowance_raw(hc, s, chunk);
        if (allowed == 0) {
            bool exhausted = (hc->fc.send_window == 0 || s->fc.send_window <= 0);
            h2_fc_unlock(hc);
            if (h2_out_flush_raw(hc) != 0) {
                h2_out_unlock(hc);
                return -1;
            }
            h2_out_unlock(hc);
            if (!exhausted) hc->pacing_waiting = true;
            return 1;
        }

        const unsigned char *data = body_data ? body_data + sent : NULL;
        cwist_scratch_t file_buf_s CWIST_SCRATCH_DEFER = {0};
        if (res->use_file_stream && res->file_stream_fd >= 0) {
            data = (const unsigned char *)cwist_scratch_alloc(&file_buf_s, allowed);
            if (!data) {
                h2_fc_unlock(hc);
                h2_out_unlock(hc);
                return -1;
            }
            ssize_t r;
            do {
                r = pread(res->file_stream_fd, (void *)data, allowed,
                          res->file_stream_offset + (off_t)sent);
            } while (r < 0 && errno == EINTR);
            if (r <= 0) {
                h2_fc_unlock(hc);
                h2_out_unlock(hc);
                return -1;
            }
            allowed = (uint32_t)r;
        }
        uint8_t flags = (sent + allowed == body_len) ? CWIST_HTTP2_FLAG_END_STREAM : 0;
        s->send_xor ^= h2_xor_bytes(data, allowed);
        h2_commit_send_raw(hc, s, allowed);
        h2_fc_unlock(hc);
        if (h2_stream_write_frame_locked(hc, CWIST_HTTP2_FRAME_DATA, flags, stream_id, data,
                                         allowed) != 0) {
            h2_out_unlock(hc);
            return -1;
        }
        h2_out_unlock(hc);
        sent += allowed;
        s->response_sent = sent;
        if (allowed < chunk && h2_connection_send_window(hc) > 0 &&
            h2_stream_send_window(hc, s) > 0) {
            if (h2_out_flush(hc) != 0) return -1;
            hc->pacing_waiting = true;
            return 1;
        }
    }
    return h2_out_flush(hc);
}

static int h2_reject_expectation(h2_conn *hc, h2_stream *s) {
    cwist_http_response *res = cwist_http_response_create();
    if (!res) return -1;
    res->status_code = CWIST_HTTP_EXPECTATION_FAILED;
    cwist_http_response_set_body_ptr(res, "417 Expectation Failed",
                                     sizeof("417 Expectation Failed") - 1);
    int rc = h2_send_response_hc(hc, s->stream_id, res, false);
    if (rc == 1) {
        s->response = res;
        s->rejected = true;
        s->input_deadline_ms = 0;
        if (s->req) {
            cwist_http_request_destroy(s->req);
            s->req = NULL;
        }
        return 1;
    }
    cwist_http_response_destroy(res);
    h2_stream_remove(hc, s->stream_id);
    return rc < 0 ? -1 : 1;
}

/* --- CONTINUATION & Header Assembly --- */

/* Whether a new peer stream must be refused with REFUSED_STREAM (its header
 * block is still decoded for HPACK): the concurrent stream limit is reached
 * (RFC 9113 section 5.1.2), or we already sent GOAWAY announcing a lower
 * last stream id (section 6.8; the peer retries it elsewhere). */
static bool h2_refuse_new_stream(h2_conn *hc, uint32_t stream_id) {
    if (hc->goaway_sent && stream_id > hc->goaway_last_id) return true;
    if (hc->peer_goaway) return true; /* the peer said it opens no more */
    if (hc->active_client_streams >= CWIST_HTTP2_MAX_CONCURRENT_STREAMS) {
        CWIST_LOG_WARN("[h2] refusing stream %u: concurrent stream limit %u reached", stream_id,
                       (unsigned)CWIST_HTTP2_MAX_CONCURRENT_STREAMS);
        return true;
    }
    return false;
}

/* Create a stream for an incoming request header block, enforcing
 * CWIST_HTTP2_MAX_CONCURRENT_STREAMS (RFC 7540 section 5.1.2).
 * Returns the stream, or NULL with *refused set when the peer exceeded the
 * limit (RST_STREAM/REFUSED_STREAM already queued).
 * *goaway_sent is set when the outbound RST budget was exhausted and GOAWAY
 * was sent instead; the caller must close the connection. */
static h2_stream *h2_request_stream_create(h2_conn *hc, uint32_t stream_id, bool *refused,
                                           bool *goaway_sent) {
    *refused = false;
    *goaway_sent = false;
    if (h2_refuse_new_stream(hc, stream_id)) {
        int rst_rc = h2_send_rst_stream(hc, stream_id, H2_ERR_REFUSED_STREAM);
        if (rst_rc == -2) {
            *goaway_sent = true;
            return NULL;
        }
        *refused = true;
        return NULL;
    }
    h2_stream *s = h2_stream_create(hc, stream_id);
    if (!s) return NULL;
    s->req = cwist_http_request_create();
    if (!s->req) {
        h2_stream_remove(hc, stream_id);
        return NULL;
    }
    cwist_sstring_assign(s->req->version, "HTTP/2");
    s->req->stream_id = stream_id;
    s->req->private_data = hc->conn;
    s->req->https_conn = hc->conn;
    s->req->client_fd = hc->conn ? hc->conn->fd : -1;
    s->req->h2_queue = hc->async_q; /* async defer completions route here */
    s->input_deadline_ms = h2_now_ms() + h2_stream_timeout_ms();
    hc->upload_check = true;
    return s;
}

static int h2_decode_refused_headers(h2_conn *hc, const unsigned char *block, size_t block_len);

/**
 * @brief Decode a completed header block into the stream's request,
 * translating decode failures into RST_STREAM.
 * @param hc Connection the stream belongs to.
 * @param s Stream whose request receives the decoded headers.
 * @param block HPACK header block bytes.
 * @param block_len Length of @p block.
 * @param is_request Whether this is a new request (pseudo-header validation).
 * @retval 0 Success.
 * @retval 1 Stream-level error answered with RST_STREAM (stream removed).
 * @retval -1 Connection error (outbound RST budget exhausted, GOAWAY
 *         already sent).
 * @retval -2 The block expanded past CWIST_HTTP2_MAX_DECODED_HEADER_BYTES;
 *         caller sends GOAWAY(ENHANCE_YOUR_CALM).
 * @retval H2_RC_COMPRESSION_ERROR HPACK decoding failed.
 */
static int h2_decode_stream_headers(h2_conn *hc, h2_stream *s, const unsigned char *block,
                                    size_t block_len, bool is_request) {
    /* A stream hook that took the stream also took its request, so trailers
     * (RFC 9113 section 8.1) on it are decoded into a scratch request: the
     * fields are validated and the HPACK table stays in sync, then they are
     * dropped, as the hook API has no trailer callback (#1535). The same
     * holds for a stream whose request went to its handler: the block is
     * kept only to keep the table in sync, and the caller then resets the
     * stream (h2_check_followup_headers). */
    if (!is_request && s->remote_closed) {
        /* HEADERS on a half-closed (remote) stream, such as one whose
         * handler is still running, is a STREAM_CLOSED stream error
         * whatever the block holds (RFC 9113 section 5.1): only keep the
         * HPACK table in sync, h2_check_followup_headers resets it. */
        return h2_decode_refused_headers(hc, block, block_len);
    }
    cwist_http_request *scratch = NULL;
    if (!is_request && !s->req) {
        scratch = cwist_http_request_create();
        if (!scratch) return -1;
        s->req = scratch;
    }
    int rc = h2_decode_header_block(hc, s, block, block_len, is_request);
    if (scratch) {
        s->req = NULL;
        cwist_http_request_destroy(scratch);
    }
    if (rc == H2_DECODE_COMPRESSION_ERROR) return H2_RC_COMPRESSION_ERROR;
    if (rc == H2_DECODE_TOO_LARGE) {
        CWIST_LOG_WARN("[h2] header block expands past %u decoded bytes",
                       (unsigned)CWIST_HTTP2_MAX_DECODED_HEADER_BYTES);
        return -2;
    }
    if (rc == H2_DECODE_STREAM_ERROR) {
        if (s->hook_ctx && hc->hooks && hc->hooks->on_cancel)
            hc->hooks->on_cancel(hc->hook_ctx, s->hook_ctx);
        int rst_rc = h2_send_rst_stream(hc, s->stream_id, H2_ERR_PROTOCOL_ERROR);
        h2_stream_remove(hc, s->stream_id);
        /* rst_rc == -2: outbound budget exhausted, GOAWAY already sent. */
        return (rst_rc == -2) ? -1 : 1;
    }
    return 0;
}

static bool h2_content_length_matches(const h2_stream *s) {
    return !s->has_content_length || s->content_length == s->received_content;
}

static int h2_reject_content_length(h2_conn *hc, h2_stream *s) {
    int rc = h2_send_rst_stream(hc, s->stream_id, H2_ERR_PROTOCOL_ERROR);
    if (rc == 0 && h2_auto_window_update(hc, NULL) != 0) rc = -1;
    h2_stream_remove(hc, s->stream_id);
    return rc == 0 ? 1 : rc;
}

/**
 * @brief Validate a header block that arrived on an already open stream.
 * Called after the block was decoded, so the HPACK state stays in sync.
 * RFC 9113 section 5.1: HEADERS on a half-closed (remote) stream is a
 * STREAM_CLOSED stream error. Section 8.1: a second header block on a request
 * is a trailer section and must carry END_STREAM.
 * @retval 0 Valid trailers.
 * @retval 1 Stream reset; framing continues.
 * @retval -2 Outbound RST budget exhausted; GOAWAY already sent.
 */
static int h2_check_followup_headers(h2_conn *hc, h2_stream *s, bool end_stream) {
    uint32_t err = 0;
    if (s->remote_closed)
        err = H2_ERR_STREAM_CLOSED;
    else if (!end_stream)
        err = H2_ERR_PROTOCOL_ERROR;
    if (!err) return 0;
    uint32_t id = s->stream_id;
    if (s->hook_ctx && hc->hooks && hc->hooks->on_cancel)
        hc->hooks->on_cancel(hc->hook_ctx, s->hook_ctx);
    int rst_rc = h2_send_rst_stream(hc, id, err);
    h2_stream_remove(hc, id);
    return rst_rc == -2 ? -2 : 1;
}

/* Decode the block of a refused or reset stream only to keep the HPACK table
 * in sync; its fields are not validated or kept. Returns 0, -2 when the
 * block expanded past the decode budget, or H2_RC_COMPRESSION_ERROR. */
static int h2_decode_refused_headers(h2_conn *hc, const unsigned char *block, size_t block_len) {
    if (!block || block_len == 0) return 0;
    int rc = h2_decode_header_block(hc, NULL, block, block_len, true);
    if (rc == H2_DECODE_COMPRESSION_ERROR) return H2_RC_COMPRESSION_ERROR;
    if (rc == H2_DECODE_TOO_LARGE) return -2;
    return 0;
}

/* Start buffering a header block that continues in CONTINUATION frames and
 * store its first fragment.  The buffer is kept for the next block; it is
 * replaced only when it is too small. */
static int h2_cont_begin(h2_conn *hc, const unsigned char *fragment, size_t len) {
    size_t need = len < 1024 ? 1024 : len * 2;
    if (!hc->cont_buf || hc->cont_cap < need) {
        unsigned char *buf = (unsigned char *)cwist_alloc(need);
        if (!buf) return -1;
        cwist_free(hc->cont_buf);
        hc->cont_buf = buf;
        hc->cont_cap = need;
    }
    if (fragment && len > 0) memcpy(hc->cont_buf, fragment, len);
    hc->cont_len = len;
    return 0;
}

/**
 * @brief Handle a HEADERS frame opening (or continuing) a header block.
 * With END_HEADERS the block is decoded immediately; otherwise buffering for
 * CONTINUATION frames begins, subject to the max block size and concurrent
 * stream limits (refused streams still consume their CONTINUATION sequence
 * so framing stays in sync).
 * @param hc Connection receiving the frame.
 * @param stream_id Stream the header block targets.
 * @param payload Frame payload (fragment of the header block).
 * @param len Length of @p payload.
 * @param end_headers Whether this fragment completes the block.
 * @param end_stream Whether END_STREAM is set (deferred to block completion).
 * @retval 0 Block buffered or decoded successfully.
 * @retval 1 Stream refused (RST_STREAM sent) but framing continues.
 * @retval -1 Protocol/alloc error; caller must send GOAWAY.
 * @retval -2 Unrecoverable limit hit or outbound RST budget exhausted;
 *         GOAWAY already sent.
 * @retval H2_RC_COMPRESSION_ERROR HPACK decoding failed; caller sends
 *         GOAWAY(COMPRESSION_ERROR).
 */
static int h2_begin_headers(h2_conn *hc, uint32_t stream_id, const unsigned char *payload,
                            size_t len, bool end_headers, bool end_stream) {
    if (hc->expecting_continuation) {
        return -1; /* PROTOCOL_ERROR: HEADERS while expecting CONTINUATION */
    }

    size_t block_offset = 0;
    size_t block_len = len;

    h2_stream *existing = h2_stream_find(hc, stream_id);
    bool is_new = (existing == NULL);
    if (is_new && stream_id <= hc->last_processed_stream_id) {
        if (!h2_was_locally_reset(hc, stream_id)) return -1;
        if (end_headers) {
            int rc =
                h2_decode_refused_headers(hc, block_len ? payload + block_offset : NULL, block_len);
            return rc < 0 ? rc : 1;
        }
        if (block_len > CWIST_HTTP2_MAX_HEADER_BLOCK_SIZE) return -2;
        if (h2_cont_begin(hc, block_len ? payload + block_offset : NULL, block_len) != 0) return -1;
        hc->expecting_continuation = true;
        hc->cont_stream_id = stream_id;
        hc->cont_end_stream = end_stream;
        hc->cont_is_new = false;
        hc->cont_discard = true;
        hc->cont_frame_count = 0;
        return 1;
    }

    if (end_headers) {
        h2_stream *s = existing;
        if (!s) {
            bool refused = false, goaway_sent = false;
            s = h2_request_stream_create(hc, stream_id, &refused, &goaway_sent);
            if (!s) {
                if (goaway_sent) return -2;
                if (refused) {
                    int rc = h2_decode_refused_headers(
                        hc, block_len ? payload + block_offset : NULL, block_len);
                    return rc < 0 ? rc : 1;
                }
                return -1;
            }
        }
        if (payload && block_len > 0) {
            int rc = h2_decode_stream_headers(hc, s, payload + block_offset, block_len, is_new);
            if (rc != 0) return rc;
            if (is_new) {
                if (s->expectation_failed) {
                    if (end_stream) s->remote_closed = true;
                    return h2_reject_expectation(hc, s);
                }
                return 0;
            }
            return h2_check_followup_headers(hc, s, end_stream);
        }
        /* An empty request header block still owes :method and :path. */
        if (is_new) {
            int rst_rc = h2_send_rst_stream(hc, stream_id, H2_ERR_PROTOCOL_ERROR);
            h2_stream_remove(hc, stream_id);
            return (rst_rc == -2) ? -2 : 1;
        }
        return h2_check_followup_headers(hc, s, end_stream);
    }

    if (block_len > CWIST_HTTP2_MAX_HEADER_BLOCK_SIZE) {
        CWIST_LOG_WARN("[h2] HEADERS block length %zu exceeds maximum %u", block_len,
                       (unsigned)CWIST_HTTP2_MAX_HEADER_BLOCK_SIZE);
        return -2;
    }

    /* Follow-up HEADERS on a half-closed (remote) stream is always
     * STREAM_CLOSED (RFC 9113 section 5.1); reset immediately and keep
     * consuming CONTINUATION frames in discard mode for HPACK sync so the
     * closed stream can never be resurrected when CONTINUATION finishes. */
    if (!is_new && existing->remote_closed) {
        if (existing->hook_ctx && hc->hooks && hc->hooks->on_cancel)
            hc->hooks->on_cancel(hc->hook_ctx, existing->hook_ctx);
        int rst_rc = h2_send_rst_stream(hc, stream_id, H2_ERR_STREAM_CLOSED);
        h2_stream_remove(hc, stream_id);
        if (rst_rc == -2) return -2;
        if (rst_rc < 0) return -1;
        if (h2_cont_begin(hc, block_len ? payload + block_offset : NULL, block_len) != 0) return -1;
        hc->expecting_continuation = true;
        hc->cont_stream_id = stream_id;
        hc->cont_end_stream = end_stream;
        hc->cont_is_new = false;
        hc->cont_discard = true;
        hc->cont_frame_count = 0;
        return 1;
    }

    /* Refused streams must still have their CONTINUATION sequence consumed
     * and decoded so HPACK dynamic state stays in sync. */
    if (is_new && h2_refuse_new_stream(hc, stream_id)) {
        int rst_rc = h2_send_rst_stream(hc, stream_id, H2_ERR_REFUSED_STREAM);
        if (rst_rc == -2) return -2; /* outbound budget gone, GOAWAY already sent */
        if (rst_rc < 0) return -1;
        /* The block is decoded as a whole at END_HEADERS, so this fragment
         * is kept too: its table insertions count like any other. */
        if (h2_cont_begin(hc, block_len ? payload + block_offset : NULL, block_len) != 0) return -1;
        hc->expecting_continuation = true;
        hc->cont_stream_id = stream_id;
        hc->cont_end_stream = end_stream;
        hc->cont_is_new = false;
        hc->cont_discard = true;
        hc->cont_frame_count = 0;
        return 1;
    }

    /* Need continuation */
    hc->expecting_continuation = true;
    hc->cont_stream_id = stream_id;
    hc->cont_end_stream = end_stream;
    hc->cont_is_new = is_new;
    hc->cont_discard = false;
    hc->cont_frame_count = 0;
    if (h2_cont_begin(hc, block_len ? payload + block_offset : NULL, block_len) != 0) {
        hc->expecting_continuation = false;
        hc->cont_is_new = false;
        return -1;
    }
    return 0;
}

/**
 * @brief Append one CONTINUATION fragment to the pending header block.
 * Enforces the continuation-count (CVE-2024-27983) and total block-size
 * limits; buffers grow by doubling.  Fragments of a refused stream are
 * consumed but discarded.  On END_HEADERS the completed block is decoded
 * into a request stream.
 * @param hc Connection receiving the frame.
 * @param stream_id Stream the continuation belongs to.
 * @param payload Fragment bytes.
 * @param len Length of @p payload.
 * @param end_headers Whether this fragment completes the block.
 * @retval 0 Fragment buffered (or discarded) successfully.
 * @retval 1 Stream refused; framing continues.
 * @retval -1 Protocol error or allocation failure; caller sends GOAWAY.
 * @retval -2 Continuation/block limit exceeded; caller tears down the
 *         connection.
 * @retval H2_RC_COMPRESSION_ERROR HPACK decoding failed.
 */
static int h2_handle_continuation(h2_conn *hc, uint32_t stream_id, const unsigned char *payload,
                                  size_t len, bool end_headers) {
    if (!hc->expecting_continuation || hc->cont_stream_id != stream_id) {
        return -1; /* PROTOCOL_ERROR */
    }

    hc->cont_frame_count++;
    if (hc->cont_frame_count > CWIST_HTTP2_MAX_CONTINUATIONS) {
        CWIST_LOG_WARN("[h2] excessive CONTINUATION frames (%u) received (CVE-2024-27983)",
                       hc->cont_frame_count);
        return -2;
    }

    if (hc->cont_len + len > CWIST_HTTP2_MAX_HEADER_BLOCK_SIZE) {
        CWIST_LOG_WARN("[h2] CONTINUATION accumulated header block size %zu exceeds maximum %u",
                       hc->cont_len + len, (unsigned)CWIST_HTTP2_MAX_HEADER_BLOCK_SIZE);
        return -2;
    }

    if (len > 0) {
        if (hc->cont_len + len > hc->cont_cap) {
            size_t new_cap = hc->cont_cap ? hc->cont_cap * 2 : 1024;
            while (new_cap < hc->cont_len + len) new_cap *= 2;
            unsigned char *tmp = (unsigned char *)cwist_realloc(hc->cont_buf, new_cap);
            if (!tmp) return -1;
            hc->cont_buf = tmp;
            hc->cont_cap = new_cap;
        }
        memcpy(hc->cont_buf + hc->cont_len, payload, len);
        hc->cont_len += len;
    }

    if (end_headers) {
        if (hc->cont_discard) {
            int rc = h2_decode_refused_headers(hc, hc->cont_buf, hc->cont_len);
            hc->expecting_continuation = false;
            hc->cont_discard = false;
            hc->cont_is_new = false;
            hc->cont_stream_id = 0;
            hc->cont_frame_count = 0;
            hc->cont_len = 0;
            return rc < 0 ? rc : 1;
        }
        h2_stream *s = h2_stream_find(hc, hc->cont_stream_id);
        bool is_new = false;
        int rc = 0;
        if (!s) {
            if (!hc->cont_is_new || hc->cont_stream_id <= hc->last_processed_stream_id) {
                /* Stream existed when HEADERS started (or was already closed)
                 * and is gone before CONTINUATION finished: keep HPACK in sync
                 * and never resurrect the closed stream ID. */
                int dec_rc = h2_decode_refused_headers(hc, hc->cont_buf, hc->cont_len);
                if (dec_rc < 0) {
                    rc = dec_rc;
                } else if (!h2_was_locally_reset(hc, hc->cont_stream_id)) {
                    int rst_rc = h2_send_rst_stream(hc, hc->cont_stream_id, H2_ERR_STREAM_CLOSED);
                    rc = rst_rc < 0 ? rst_rc : 1;
                } else {
                    rc = 1;
                }
            } else {
                is_new = true;
                bool refused = false, goaway_sent = false;
                s = h2_request_stream_create(hc, hc->cont_stream_id, &refused, &goaway_sent);
                if (!s) {
                    if (goaway_sent) {
                        rc = -2;
                    } else if (refused) {
                        int dec_rc = h2_decode_refused_headers(hc, hc->cont_buf, hc->cont_len);
                        rc = dec_rc < 0 ? dec_rc : 1;
                    } else {
                        rc = -1;
                    }
                }
            }
        }
        if (s && hc->cont_buf && hc->cont_len > 0) {
            rc = h2_decode_stream_headers(hc, s, hc->cont_buf, hc->cont_len, is_new);
            if (rc == 0 && is_new && s->expectation_failed) {
                if (hc->cont_end_stream) s->remote_closed = true;
                rc = h2_reject_expectation(hc, s);
            } else if (rc == 0 && !is_new)
                rc = h2_check_followup_headers(hc, s, hc->cont_end_stream);
        } else if (s && !is_new) {
            rc = h2_check_followup_headers(hc, s, hc->cont_end_stream);
        } else if (s && is_new) {
            /* Empty request header block: mandatory pseudo-headers missing. */
            int rst_rc = h2_send_rst_stream(hc, s->stream_id, H2_ERR_PROTOCOL_ERROR);
            h2_stream_remove(hc, s->stream_id);
            rc = (rst_rc == -2) ? -2 : 1;
        }
        hc->expecting_continuation = false;
        hc->cont_is_new = false;
        hc->cont_len = 0;
        hc->cont_stream_id = 0;
        hc->cont_frame_count = 0;
        return rc;
    }
    return 0;
}

/* --- SETTINGS Parser --- */

/**
 * @brief Apply a SETTINGS frame to connection and stream state.
 * Validates the frame (6-byte entries, legal values per RFC 7540 section
 * 6.5.2); an INITIAL_WINDOW_SIZE delta is propagated to every open stream's
 * send window and parked senders are woken.
 * @param hc Connection receiving the frame.
 * @param payload Frame payload (ignored for acks).
 * @param len Length of @p payload.
 * @param ack Whether this is a SETTINGS ack; RFC 7540 section 6.5 requires an
 *            empty payload for acks.
 * @retval 0 Settings applied, or a zero-length ack accepted.
 * @retval H2_ERR_FRAME_SIZE_ERROR Payload is not a multiple of 6, or an ack
 *         carries a non-empty payload.
 * @retval H2_ERR_PROTOCOL_ERROR / H2_ERR_FLOW_CONTROL_ERROR Illegal setting value.
 */
static int h2_handle_settings(h2_conn *hc, const unsigned char *payload, size_t len, bool ack) {
    if (ack) {
        return len == 0 ? 0 : H2_ERR_FRAME_SIZE_ERROR;
    }

    if (len % 6 != 0) {
        return H2_ERR_FRAME_SIZE_ERROR;
    }

    for (size_t i = 0; i + 6 <= len; i += 6) {
        uint16_t id = h2_get_u16(payload + i);
        uint32_t value = h2_get_u32(payload + i + 2);
        switch (id) {
            case 0x1: /* SETTINGS_HEADER_TABLE_SIZE */
                if (value < CWIST_HTTP2_HEADER_TABLE_SIZE) {
                    h2_out_lock(hc);
                    atomic_store_explicit(&hc->hpack_size_update, true, memory_order_release);
                    h2_out_unlock(hc);
                }
                break;
            case 0x2: /* SETTINGS_ENABLE_PUSH */
                if (value > 1) return H2_ERR_PROTOCOL_ERROR;
                hc->peer_enable_push = value != 0;
                break;
            case 0x3: /* SETTINGS_MAX_CONCURRENT_STREAMS */
                hc->peer_max_concurrent_streams = value;
                hc->peer_max_concurrent_streams_set = true;
                break;
            case 0x4: /* SETTINGS_INITIAL_WINDOW_SIZE */
                if (value > 2147483647U) return H2_ERR_FLOW_CONTROL_ERROR;
                {
                    h2_fc_lock(hc);
                    int32_t delta = (int32_t)value - (int32_t)hc->peer_initial_window_size;
                    /* RFC 9113 section 6.9.2: when SETTINGS_INITIAL_WINDOW_SIZE
                     * causes a stream flow-control window to exceed 2^31 - 1,
                     * treat this as FLOW_CONTROL_ERROR. */
                    h2_stream *s = hc->streams;
                    while (s) {
                        int64_t next = (int64_t)s->fc.send_window + delta;
                        if (next > (int64_t)CWIST_HTTP2_MAX_WINDOW) {
                            h2_fc_unlock(hc);
                            return H2_ERR_FLOW_CONTROL_ERROR;
                        }
                        s = s->next;
                    }
                    hc->peer_initial_window_size = value;
                    s = hc->streams;
                    while (s) {
                        cwist_http2_stream_flow_control_adjust_send_window(&s->fc, delta);
                        s = s->next;
                    }
                    h2_fc_unlock(hc);
                    h2_fc_credit_signal(hc);
                }
                break;
            case 0x5: /* SETTINGS_MAX_FRAME_SIZE */
                if (value < 16384 || value > 16777215) return H2_ERR_PROTOCOL_ERROR;
                hc->peer_max_frame_size = value;
                break;
            case 0x6: /* SETTINGS_MAX_HEADER_LIST_SIZE */
                atomic_store_explicit(&hc->peer_max_header_list_size, (uint64_t)value,
                                      memory_order_release);
                break;
            case CWIST_HTTP2_SETTINGS_ENABLE_CONNECT_PROTOCOL: /* RFC 8441 Section 3 */
                if (value > 1) return H2_ERR_PROTOCOL_ERROR;
                if (hc->peer_enable_connect_protocol && value == 0) return H2_ERR_PROTOCOL_ERROR;
                hc->peer_enable_connect_protocol = (value != 0);
                break;
        }
    }
    return 0;
}

/* --- WINDOW_UPDATE Parser --- */

/**
 * @brief Apply a WINDOW_UPDATE credit increment.
 * Increments the connection (stream_id 0) or stream send window; increments
 * that would exceed CWIST_HTTP2_MAX_WINDOW are protocol errors.  Parked
 * senders are woken.  WINDOW_UPDATE for an unknown stream is ignored for
 * leniency (RFC 7540).
 * @param hc Connection receiving the frame.
 * @param stream_id Stream to credit (0 = connection-level).
 * @param payload 4-byte increment with the reserved high bit masked.
 * @param len Must be exactly 4.
 * @retval 0 Credit applied or ignored (closed stream, RFC 9113 section 6.9).
 * @retval >0 Stream error: the H2_ERR_* code to reset @p stream_id with
 *         (zero increment or stream window overflow, section 6.9.1).
 * @retval -1 Connection error PROTOCOL_ERROR (idle stream or zero
 *         connection-level increment).
 * @retval -2 Connection error FLOW_CONTROL_ERROR (connection window
 *         overflow).
 */
static bool h2_stream_is_idle(const h2_conn *hc, uint32_t stream_id) {
    if (stream_id & 1u) return stream_id > hc->last_processed_stream_id;
    return stream_id >= atomic_load(&hc->next_server_stream_id);
}

static int h2_handle_window_update(h2_conn *hc, uint32_t stream_id, const unsigned char *payload,
                                   size_t len) {
    if (len != 4) return -1;

    int32_t increment = (int32_t)h2_get_u31(payload);
    int rc = 0;
    bool credit_changed = false;
    h2_fc_lock(hc);
    if (stream_id == 0) {
        if (increment <= 0) {
            rc = -1;
        } else if ((uint64_t)hc->fc.send_window + (uint32_t)increment > CWIST_HTTP2_MAX_WINDOW) {
            rc = -2;
        } else {
            hc->fc.send_window += (uint32_t)increment;
            if (hc->fc.send_window > hc->peak_send_window) {
                hc->peak_send_window = hc->fc.send_window;
                h2_pacing_retune(hc);
            }
            credit_changed = true;
        }
    } else {
        h2_stream *s = h2_stream_find(hc, stream_id);
        if (!s) {
            /* Idle client stream: connection error (section 5.1). A closed
             * stream may still see WINDOW_UPDATE in flight; ignore it. */
            rc = h2_stream_is_idle(hc, stream_id) ? -1 : 0;
        } else if (increment <= 0) {
            rc = H2_ERR_PROTOCOL_ERROR;
        } else {
            int64_t next = (int64_t)s->fc.send_window + (uint32_t)increment;
            if (next > CWIST_HTTP2_MAX_WINDOW) {
                rc = H2_ERR_FLOW_CONTROL_ERROR;
            } else {
                s->fc.send_window = (int32_t)next;
                credit_changed = true;
            }
        }
    }
    h2_fc_unlock(hc);
    if (credit_changed) h2_fc_credit_signal(hc);
    return rc;
}

/* --- Preface Verification --- */

/**
 * @brief Read and validate the client connection preface.
 * It can arrive in a later TLS record than the handshake, and in pieces.
 * @param hc Connection to verify.
 * @retval 1 Preface received and matched.
 * @retval 0 More of it has to arrive.
 * @retval -1 The connection ended or the preface does not match.
 */
static int cwist_http2_verify_preface(h2_conn *hc) {
    int rc = h2_rx_fill(hc, hc->rx_head, CWIST_HTTP2_CONNECTION_PREFACE_LEN, &hc->rx_head_len);
    if (rc <= 0) return rc;
    h2_rx_done(hc);
    if (memcmp(hc->rx_head, CWIST_HTTP2_CONNECTION_PREFACE, CWIST_HTTP2_CONNECTION_PREFACE_LEN) !=
        0) {
        /* RFC 9113 section 3.4: an invalid preface is a connection error. */
        if (h2_send_goaway(hc, 0, H2_ERR_PROTOCOL_ERROR) == 0) (void)h2_out_flush(hc);
        return -1;
    }
    hc->preface_done = true;
    return 1;
}

/* --- Alt-Svc Injection Helper --- */

/**
 * @brief Add an Alt-Svc advertisement for HTTP/3 to a response.
 * When the connection has HTTP/3 enabled and the response has no Alt-Svc
 * header yet, adds "h3=":<port>"; ma=86400" using the socket's local port.
 * @param conn Connection serving the response.
 * @param res Response to augment.
 */
static void h2_inject_alt_svc(cwist_https_connection *conn, cwist_http_response *res) {
    if (conn->http3_enabled && !cwist_http_header_get(res->headers, "Alt-Svc")) {
        struct sockaddr_storage ss;
        socklen_t ss_len = sizeof(ss);
        int port = 443;
        if (getsockname(conn->fd, (struct sockaddr *)&ss, &ss_len) == 0) {
            if (ss.ss_family == AF_INET) {
                port = ntohs(((struct sockaddr_in *)&ss)->sin_port);
            } else if (ss.ss_family == AF_INET6) {
                port = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
            }
        }
        char alt_svc[64];
        snprintf(alt_svc, sizeof(alt_svc), "h3=\":%d\"; ma=86400", port);
        cwist_error_t err = cwist_http_header_add(&res->headers, "Alt-Svc", alt_svc);
        if (!cwist_error_is_ok(&err)) res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_error_dispose(&err);
    }
}

static int h2_push_on_conn(h2_conn *hc, uint32_t parent_id, const h2_push_cmd *cmd);

/* Flush buffered live SSE DATA frames on @p s respecting flow control.
 * Returns 0 if drained & open, 1 if blocked on flow-control credit, 2 if
 * finished (END_STREAM sent; caller removes stream), or -1 on write error. */
static int h2_sse_flush_stream(h2_conn *hc, h2_stream *s) {
    uint32_t max_frame = hc->peer_max_frame_size ? hc->peer_max_frame_size
                                                 : CWIST_HTTP2_MAX_FRAME_SIZE;
    while (s->sse_buf_sent < s->sse_buf_len) {
        size_t rem = s->sse_buf_len - s->sse_buf_sent;
        uint32_t want = (uint32_t)(rem > max_frame ? max_frame : rem);
        h2_fc_lock(hc);
        uint32_t allowed = h2_send_allowance_raw(hc, s, want);
        if (allowed > 0) h2_commit_send_raw(hc, s, allowed);
        bool exhausted = hc->fc.send_window == 0 || s->fc.send_window <= 0;
        h2_fc_unlock(hc);
        if (allowed == 0) {
            if (h2_out_flush(hc) != 0) return -1;
            if (!exhausted) hc->pacing_waiting = true;
            return 1;
        }
        bool fin = s->sse_eof && (s->sse_buf_sent + allowed == s->sse_buf_len);
        uint8_t flags = fin ? CWIST_HTTP2_FLAG_END_STREAM : 0;
        if (h2_write_frame(hc, CWIST_HTTP2_FRAME_DATA, flags, s->stream_id,
                           (const unsigned char *)(s->sse_buf + s->sse_buf_sent), allowed) != 0)
            return -1;
        s->sse_buf_sent += allowed;
        atomic_store_explicit(&hc->last_activity, h2_now_ms(), memory_order_relaxed);
        if (fin) {
            s->sse_buf_len = 0;
            s->sse_buf_sent = 0;
            if (h2_out_flush(hc) != 0) return -1;
            return 2;
        }
    }
    s->sse_buf_len = 0;
    s->sse_buf_sent = 0;
    if (s->sse_eof) {
        if (h2_write_frame(hc, CWIST_HTTP2_FRAME_DATA, CWIST_HTTP2_FLAG_END_STREAM, s->stream_id,
                           NULL, 0) != 0)
            return -1;
        atomic_store_explicit(&hc->last_activity, h2_now_ms(), memory_order_relaxed);
        if (h2_out_flush(hc) != 0) return -1;
        return 2;
    }
    if (h2_out_flush(hc) != 0) return -1;
    return 0;
}

static int h2_sse_open_on_conn(h2_conn *hc, uint32_t stream_id, struct cwist_h2_sse_handle *h,
                               bool head_only) {
    h2_stream *s = h2_stream_find(hc, stream_id);
    if (!s || s->response || s->rejected || s->sse_handle) {
        atomic_store_explicit(&h->dead, 1, memory_order_release);
        cwist_h2_sse_handle_release(h);
        return 0;
    }
    static const cwist_http2_header sse_headers[] = {
        {"content-type", "text/event-stream; charset=utf-8"},
        {"cache-control", "no-cache"},
        {"x-accel-buffering", "no"},
    };
    const size_t sse_header_count = sizeof(sse_headers) / sizeof(sse_headers[0]);
    /* Over the peer's limit nothing is on the wire yet: reset only this stream. */
    uint64_t list_size = h2_status_headers_list_size(200, sse_headers, sse_header_count);
    if (h2_exceeds_peer_header_list_size(hc, list_size)) {
        CWIST_LOG_WARN("[HTTP/2] stream %u SSE headers (%llu bytes) exceed peer "
                       "SETTINGS_MAX_HEADER_LIST_SIZE; resetting stream",
                       stream_id, (unsigned long long)list_size);
        atomic_store_explicit(&h->dead, 1, memory_order_release);
        cwist_h2_sse_handle_release(h);
        int rst_rc = h2_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR);
        h2_stream_remove(hc, stream_id);
        return rst_rc == 0 ? 0 : -1;
    }
    if (cwist_http2_stream_send_headers(s, 200, sse_headers, sse_header_count,
                                        head_only ? 1 : 0) != 0) {
        atomic_store_explicit(&h->dead, 1, memory_order_release);
        cwist_h2_sse_handle_release(h);
        h2_stream_remove(hc, stream_id);
        return -1;
    }
    atomic_store_explicit(&hc->last_activity, h2_now_ms(), memory_order_relaxed);
    if (head_only) {
        atomic_store_explicit(&h->dead, 1, memory_order_release);
        cwist_h2_sse_handle_release(h);
        h2_stream_remove(hc, stream_id);
        return 0;
    }
    s->sse_handle = h; /* transfers node's ref to stream */
    s->standard_data = true;
    return 0;
}

static int h2_sse_data_on_conn(h2_conn *hc, uint32_t stream_id, struct cwist_h2_sse_handle *h,
                               char *data, size_t len) {
    h2_stream *s = h2_stream_find(hc, stream_id);
    if (!s || !s->sse_handle || s->sse_eof) {
        if (h) atomic_store_explicit(&h->dead, 1, memory_order_release);
        cwist_free(data);
        cwist_h2_sse_handle_release(h);
        return 0;
    }
    cwist_h2_sse_handle_release(h);
    if (len > 0) {
        if (s->sse_buf_sent > 0) {
            size_t unread = s->sse_buf_len - s->sse_buf_sent;
            if (unread > 0) memmove(s->sse_buf, s->sse_buf + s->sse_buf_sent, unread);
            s->sse_buf_len = unread;
            s->sse_buf_sent = 0;
        }
        if (len > CWIST_HTTP2_SSE_MAX_BUF || s->sse_buf_len > CWIST_HTTP2_SSE_MAX_BUF - len) {
            cwist_free(data);
            int rst_rc = h2_send_rst_stream(hc, stream_id, H2_ERR_CANCEL);
            h2_stream_remove(hc, stream_id);
            return rst_rc == 0 ? 0 : -1;
        }
        size_t need = s->sse_buf_len + len;
        if (need > s->sse_buf_cap) {
            size_t new_cap = s->sse_buf_cap ? s->sse_buf_cap : 4096;
            while (new_cap < need) new_cap *= 2;
            if (new_cap > CWIST_HTTP2_SSE_MAX_BUF) new_cap = CWIST_HTTP2_SSE_MAX_BUF;
            char *nb = (char *)cwist_realloc(s->sse_buf, new_cap);
            if (!nb) {
                cwist_free(data);
                int rst_rc = h2_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR);
                h2_stream_remove(hc, stream_id);
                return rst_rc == 0 ? 0 : -1;
            }
            if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
            s->sse_buf = nb;
            s->sse_buf_cap = new_cap;
        }
        memcpy(s->sse_buf + s->sse_buf_len, data, len);
        s->sse_buf_len += len;
    }
    cwist_free(data);
    int rc = h2_sse_flush_stream(hc, s);
    if (rc == 2) {
        h2_stream_remove(hc, stream_id);
        return 0;
    }
    if (rc < 0) {
        h2_stream_remove(hc, stream_id);
        return -1;
    }
    return 0;
}

static int h2_sse_close_on_conn(h2_conn *hc, uint32_t stream_id, struct cwist_h2_sse_handle *h) {
    cwist_h2_sse_handle_release(h);
    h2_stream *s = h2_stream_find(hc, stream_id);
    if (!s || !s->sse_handle) return 0;
    s->sse_eof = true;
    int rc = h2_sse_flush_stream(hc, s);
    if (rc == 2) {
        h2_stream_remove(hc, stream_id);
        return 0;
    }
    if (rc < 0) {
        h2_stream_remove(hc, stream_id);
        return -1;
    }
    return 0;
}

/* Drain the async queue on the connection thread: responses of route
 * handlers and of deferred exchanges, and push requests of running
 * handlers. Sends remain attached to their stream while flow control is
 * exhausted. */
static int h2_async_drain(h2_conn *hc) {
    cwist_h2_async_queue *q = hc->async_q;
    if (!q) return 0;
    int afd = cwist_h2_async_queue_fd(q);
    /* Clear the descriptor under the lock that producers write it under: it
     * is then readable only while the queue has items, and a session that
     * parks on it is not resumed for nothing. */
    pthread_mutex_lock(&q->mu);
    if (afd >= 0) {
        uint64_t junk;
        while (read(afd, &junk, sizeof(junk)) == (ssize_t)sizeof(junk)) {
        }
    }
    h2_async_node *list = q->head;
    q->head = q->tail = NULL;
    atomic_store_explicit(&q->has_items, false, memory_order_relaxed);
    pthread_mutex_unlock(&q->mu);

    while (list) {
        h2_async_node *n = list;
        list = n->next;
        if (n->push) {
            /* A handler waits for this; answer even if the push fails. */
            int push_rc = h2_push_on_conn(hc, n->stream_id, n->push);
            pthread_mutex_lock(&q->mu);
            h2_push_complete_locked(q, n, push_rc);
            pthread_mutex_unlock(&q->mu);
            continue;
        }
        if (n->sse_op != H2_SSE_OP_NONE) {
            int sse_rc = 0;
            uint32_t sid = n->stream_id;
            h2_sse_op_t op = n->sse_op;
            struct cwist_h2_sse_handle *sh = n->sse_handle;
            char *sdata = n->sse_data;
            size_t slen = n->sse_len;
            bool shead = n->sse_head_only;
            cwist_free(n);
            if (op == H2_SSE_OP_DATA && sh && slen > 0) {
                pthread_mutex_lock(&q->mu);
                sh->pending_bytes -= slen;
                pthread_mutex_unlock(&q->mu);
            }
            if (op == H2_SSE_OP_OPEN)
                sse_rc = h2_sse_open_on_conn(hc, sid, sh, shead);
            else if (op == H2_SSE_OP_DATA)
                sse_rc = h2_sse_data_on_conn(hc, sid, sh, sdata, slen);
            else if (op == H2_SSE_OP_CLOSE)
                sse_rc = h2_sse_close_on_conn(hc, sid, sh);
            if (sse_rc != 0) {
                h2_async_nodes_drop(q, list);
                return -1;
            }
            continue;
        }
        h2_stream *s = h2_stream_find(hc, n->stream_id);
        if (!s || s->response || s->rejected) {
            h2_async_node_discard(n);
            continue;
        }
        if (!n->send) {
            /* The handler could not run (no response object). */
            uint32_t id = n->stream_id;
            h2_async_node_discard(n);
            int rst_rc = h2_write_rst_raw(hc, id, H2_ERR_INTERNAL_ERROR);
            h2_stream_remove(hc, id);
            if (rst_rc != 0) {
                h2_async_nodes_drop(q, list);
                return -1;
            }
            continue;
        }
        s->req = NULL;
        s->response = n->send;
        s->async_response = n;
        h2_inject_alt_svc(hc->conn, n->send);
        int rc = h2_send_response_hc(hc, n->stream_id, n->send, false);
        if (rc == 1) continue;
        h2_stream_remove(hc, n->stream_id);
        if (rc != 0) {
            h2_async_nodes_drop(q, list);
            return -1;
        }
    }
    return 0;
}

/* Run @p j, and the backlog jobs that take its slot, on the connection
 * thread. Only when the handler pool cannot start a thread: the frame loop
 * then waits for these handlers as it did before the pool existed. */
static __thread h2_conn *t_h2_inline_hc;

static void h2_run_inline(h2_conn *hc, h2_job *j) {
    h2_conn *prev = t_h2_inline_hc;
    t_h2_inline_hc = hc;
    while (j) {
        h2_job_run(j);
        j = h2_job_finish(j);
    }
    t_h2_inline_hc = prev;
}

/**
 * @brief Hand the completed request of @p s to its route handler (#1583).
 * The handler runs on the handler pool; its response comes back through the
 * async queue and h2_async_drain sends it. The stream stays in the table,
 * half-closed (remote), with no request: frames that arrive for it meanwhile
 * are handled like those for any stream awaiting its response, and a reset
 * stream's late response is discarded.
 * @return 0, or -1 when resetting the stream for want of memory failed.
 */
static int h2_dispatch(h2_conn *hc, h2_stream *s, cwist_http2_request_handler_func handler,
                       void *user_ctx) {
    cwist_h2_async_queue *q = hc->async_q;
    h2_job *j = (h2_job *)cwist_alloc(sizeof(*j));
    if (!j) {
        uint32_t id = s->stream_id;
        int rc = h2_write_rst_raw(hc, id, H2_ERR_INTERNAL_ERROR);
        h2_stream_remove(hc, id);
        return rc == 0 ? 0 : -1;
    }
    memset(j, 0, sizeof(*j));
    cwist_http_request *req = s->req;
    s->req = NULL;
    s->dispatched = true;
    /* A sequenced body is already assembled into req->body. */
    cwist_seq_assembler_destroy(s->body_assembler);
    s->body_assembler = NULL;
    j->q = cwist_h2_async_queue_acquire(q);
    j->handler = handler;
    j->user_ctx = user_ctx;
    j->req = req;
    j->stream_id = s->stream_id;
    if (hc->conn && hc->conn->ssl) {
        /* Read the TLS parameters here: the SSL object is used by one thread
         * at a time, and a handler thread is not one of the users. */
        pthread_mutex_t *mu = h2_ssl_mu(hc);
        if (mu) pthread_mutex_lock(mu);
        j->has_tls = cwist_http_request_tls_info(req, &j->tls);
        if (mu) pthread_mutex_unlock(mu);
    }
    if (cwist_full_gc_enabled()) {
        /* The job and the request leave this thread's sweep list: the
         * handler thread and, later, this connection free them. */
        cwist_gc_scope_disown(j);
        cwist_http_async_disown_request(req);
    }
    bool run = false;
    pthread_mutex_lock(&q->mu);
    if (q->jobs_active < h2_conn_handlers()) {
        q->jobs_active++;
        run = true;
    } else if (q->backlog_tail) {
        q->backlog_tail->next = j;
        q->backlog_tail = j;
    } else {
        q->backlog = q->backlog_tail = j;
    }
    pthread_mutex_unlock(&q->mu);
    if (run && !h2w_submit(j)) h2_run_inline(hc, j);
    return 0;
}

/* True when no handler job, queued completion or push request of this
 * connection is outstanding. */
static bool h2_jobs_quiet(h2_conn *hc) {
    cwist_h2_async_queue *q = hc->async_q;
    if (!q) return true;
    pthread_mutex_lock(&q->mu);
    bool quiet = q->jobs_active == 0 && !q->backlog && !q->head;
    pthread_mutex_unlock(&q->mu);
    return quiet;
}

/* Whether a frame counts as progress for the connection idle timer. Frames
 * that only keep the connection alive must not: a peer sending one PING a
 * minute could otherwise hold a pool thread forever (#1527). WINDOW_UPDATE
 * counts while a stream is open, since it is how a client paces a download
 * (and the control-frame budget bounds its rate). */
static bool h2_frame_is_progress(const h2_conn *hc, uint8_t type, uint8_t flags, uint32_t len) {
    switch (type) {
        case CWIST_HTTP2_FRAME_HEADERS:
        case CWIST_HTTP2_FRAME_CONTINUATION:
        case CWIST_HTTP2_FRAME_RST_STREAM:
        case CWIST_HTTP2_FRAME_GOAWAY: return true;
        case CWIST_HTTP2_FRAME_DATA: return len > 0 || (flags & CWIST_HTTP2_FLAG_END_STREAM);
        case CWIST_HTTP2_FRAME_WINDOW_UPDATE: return hc->streams != NULL;
        default: return false;
    }
}

/* Earliest per-stream progress deadline (0 when none). */
static uint64_t h2_next_stream_deadline(const h2_conn *hc) {
    uint64_t next = hc->expecting_continuation ? hc->cont_deadline_ms : 0;
    for (const h2_stream *s = hc->streams; s; s = s->next) {
        if (!h2_stream_awaits_input(s)) continue;
        if (!next || s->input_deadline_ms < next) next = s->input_deadline_ms;
    }
    return next;
}

/* Reset request streams whose body made no progress within
 * h2_stream_timeout_ms (RST_STREAM CANCEL). Returns -1 on a write error. */
static int h2_expire_stalled_streams(h2_conn *hc, uint64_t now) {
    h2_stream *s = hc->streams;
    while (s) {
        h2_stream *next = s->next;
        if (h2_stream_awaits_input(s) && now >= s->input_deadline_ms) {
            uint32_t id = s->stream_id;
            CWIST_LOG_WARN("[h2] stream %u made no request progress in %llu ms; resetting", id,
                           (unsigned long long)h2_stream_timeout_ms());
            int rc = h2_write_rst_raw(hc, id, H2_ERR_CANCEL);
            h2_stream_remove(hc, id);
            if (rc != 0) return -1;
        }
        s = next;
    }
    return 0;
}

static int h2_resume_responses(h2_conn *hc) {
    h2_stream *s = hc->streams;
    while (s) {
        h2_stream *next = s->next;
        if (s->sse_handle) {
            if (s->sse_buf_sent < s->sse_buf_len || s->sse_eof) {
                uint32_t stream_id = s->stream_id;
                int rc = h2_sse_flush_stream(hc, s);
                if (rc == 2) {
                    h2_stream_remove(hc, stream_id);
                } else if (rc < 0) {
                    h2_stream_remove(hc, stream_id);
                    return -1;
                }
            }
        } else if (s->response) {
            uint32_t stream_id = s->stream_id;
            int rc = h2_send_response_hc(hc, stream_id, s->response, s->standard_data);
            if (rc == 1) {
                s = next;
                continue;
            }
            h2_stream_remove(hc, stream_id);
            if (rc != 0) return -1;
        }
        s = next;
    }
    return 0;
}

/* --- Connection Dispatcher --- */

/**
 * @brief Serve one HTTP/2 connection until it closes (no stream hooks).
 * Convenience wrapper over cwist_http2_serve_connection_ex with NULL hooks.
 * @param conn HTTPS connection with a completed TLS (or h2c) handshake.
 * @param user_ctx Opaque context passed to @p handler.
 * @param handler Request handler invoked per stream.
 * @return CWIST_ERR_INT16 with err_i16 0 on orderly close, -1 on setup or
 *         preface failure.
 */
cwist_error_t cwist_http2_serve_connection(cwist_https_connection *conn, void *user_ctx,
                                           cwist_http2_request_handler_func handler) {
    return cwist_http2_serve_connection_ex(conn, user_ctx, handler, NULL);
}

/* HTTP/2 session state that survives parking (cwist_https_park): the frame
 * loop's locals that must persist between pool threads live here. */
typedef struct h2_session {
    h2_conn hc;
    bool sent_goaway;
    uint64_t goaway_close_at;
    bool goaway_lingering;
    uint64_t goaway_grace_end;
} h2_session;

/**
 * @brief proto_state_free callback: destroy a parked session struct.
 * @param p h2_session to tear down (connection state plus the struct).
 */
static void h2_session_free(void *p) {
    h2_session *st = (h2_session *)p;
    h2_conn_destroy(&st->hc);
    cwist_free(st);
}

/* During a graceful shutdown the peer first gets GOAWAY(last processed
 * stream, NO_ERROR), so it knows which requests are safe to retry instead
 * of seeing the socket simply close (#1531). One non-blocking write: a
 * parked session has nothing else queued, and teardown must not wait. */
void cwist_http2_session_stop(void *proto_state) {
    h2_conn *hc = &((h2_session *)proto_state)->hc;
    /* Before the preface our SETTINGS is not out, and nothing may precede it. */
    if (!atomic_load(&g_cwist_running) && hc->preface_done && !hc->goaway_sent && hc->conn &&
        hc->conn->fd >= 0) {
        unsigned char frame[CWIST_HTTP2_FRAME_HEADER_SIZE + 8];
        h2_make_frame_header(frame, 8, CWIST_HTTP2_FRAME_GOAWAY, 0, 0);
        h2_put_u31(frame + CWIST_HTTP2_FRAME_HEADER_SIZE, hc->last_processed_stream_id);
        h2_put_u32(frame + CWIST_HTTP2_FRAME_HEADER_SIZE + 4, H2_ERR_NO_ERROR);
        if (hc->conn->ssl) {
            int err = 0;
            (void)h2_write_locked(h2_ssl_mu(hc), hc->conn, frame, (int)sizeof(frame), &err);
        } else {
#ifdef MSG_NOSIGNAL
            (void)send(hc->conn->fd, frame, sizeof(frame), MSG_DONTWAIT | MSG_NOSIGNAL);
#else
            (void)send(hc->conn->fd, frame, sizeof(frame), MSG_DONTWAIT);
#endif
        }
        hc->goaway_sent = true;
    }
    h2_async_queue_stop(hc->async_q);
}

/**
 * @brief proto_state_free callback: the connection is torn down while no
 * thread serves the session (parked, or queued when the pool stops).
 * @param p h2_session to tear down.
 */
static void h2_session_release(void *p) {
    cwist_http2_session_stop(p);
    h2_session_free(p);
}

/* An open stream that waits only for the rest of its request and can do so
 * without a thread. The body assembler of a sequenced request cannot change
 * threads under full GC. */
static bool h2_stream_waits_parked(const h2_stream *s) {
    return h2_stream_awaits_input(s) && !(s->body_assembler && cwist_full_gc_enabled());
}

/* The earlier of two deadlines, where 0 means none. */
static uint64_t h2_earlier(uint64_t a, uint64_t b) {
    return !a || (b && b < a) ? b : a;
}

/**
 * @brief Whether the session may be parked off its thread.
 * Only a session with no hook deadline (gRPC) may leave its thread, and every
 * open stream must be a live SSE stream or wait for its client. An SSE stream
 * has nothing to do between two events, also when it waits for flow-control
 * credit: the next event comes through the async queue and the credit through
 * the socket, and both resume the session. The rest of a request, of a header
 * block or of a frame comes through the socket too, and what arrived of it is
 * kept in the session.
 * @param hc Connection state to check.
 * @retval true Safe to park.
 * @retval false Live work requires the connection thread.
 */
static bool h2_can_park(h2_conn *hc) {
    if (hc->pacing_waiting) return false;
    if (hc->hooks && hc->hooks->next_deadline_ms && hc->hooks->next_deadline_ms(hc->hook_ctx))
        return false;
    for (const h2_stream *s = hc->streams; s; s = s->next) {
        if (h2_stream_waits_parked(s)) continue;
        if (!s->sse_handle || s->response || s->async_response || s->hook_ctx) return false;
    }
    return !atomic_load_explicit(&hc->async_q->has_items, memory_order_acquire);
}

/* Whether the client is in the middle of a frame, a header block or a request
 * body, so more input should follow. */
static bool h2_input_open(const h2_conn *hc) {
    if (hc->rx_deadline_ms || hc->expecting_continuation) return true;
    for (const h2_stream *s = hc->streams; s; s = s->next)
        if (h2_stream_awaits_input(s)) return true;
    return false;
}

/* Whether to wait a moment on the thread instead of parking. The next bytes of
 * a request usually follow the last ones closely, and parking for each piece
 * would cost more than the wait. */
static bool h2_rx_linger(const h2_conn *hc) {
    return hc->rx_burst >= H2_RX_MIN_PROGRESS && h2_input_open(hc);
}

/**
 * @brief Descriptor that must resume the session while it is parked, besides
 *        its socket: the async queue's, when an event of an SSE stream or a
 *        handler still running (for a stream the peer reset, or feeding an
 *        SSE stream) can use the queue.
 *
 * With a descriptor the session also goes back to a thread when a graceful
 * shutdown stops the park set, and keeps its grace window there. So a session
 * in the middle of a frame or a header block has one too, before its stream is
 * open. An idle session has none: it gets GOAWAY and is closed at once.
 * @return Wake descriptor, or -1 for an idle session.
 */
static int h2_park_wake_fd(h2_conn *hc) {
    if (!hc->streams && !h2_input_open(hc) && h2_jobs_quiet(hc)) return -1;
    return cwist_h2_async_queue_fd(hc->async_q);
}

/**
 * @brief Whether the session may be re-queued on the HTTPS pool.
 * Like h2_can_park, but open streams may also wait for their route handler:
 * such a stream owns nothing but its struct, and the thread that resumes the
 * session waits on the async queue as this one does.
 */
static bool h2_can_yield(h2_conn *hc) {
    if (hc->hooks && hc->hooks->next_deadline_ms && hc->hooks->next_deadline_ms(hc->hook_ctx))
        return false;
    for (const h2_stream *s = hc->streams; s; s = s->next) {
        if (h2_stream_waits_parked(s)) continue;
        if (!s->dispatched || s->response || s->async_response || s->hook_ctx || s->req ||
            s->body_assembler)
            return false;
    }
    return true;
}

/**
 * @brief Hand a parkable session's allocations off this thread's full-GC
 *        pending-sweep list, so it may resume on another pool thread.
 *
 * A session that yields (h2_can_yield) or parks (h2_can_park) may have open
 * streams: one that waits for its handler owns only its struct, which is
 * disowned too, a live SSE stream also its handle and its buffer, which are
 * disowned when they are allocated, and one that waits for its client also the
 * request.
 * Otherwise such a session owns only the session struct, the batch, payload
 * and CONTINUATION buffers, the HPACK dynamic table, and the hook context
 * (the gRPC connection context is refcounted and already released from
 * other threads; disowning a pointer this thread never tracked, such as an
 * app passed as user_ctx, is a no-op). The async queue is disowned when
 * created. Whatever a later thread allocates for the session is tracked
 * there and disowned again at the next park. No-op without full GC.
 * @param st Session about to be parked.
 */
static void h2_session_disown(h2_session *st) {
    if (!cwist_full_gc_enabled()) return;
    h2_conn *hc = &st->hc;
    cwist_gc_scope_disown(hc->out_buf);
    cwist_gc_scope_disown(hc->cont_buf);
    cwist_gc_scope_disown(hc->rx_payload);
    for (uint32_t i = 0; i < hc->hpack_count; i++)
        cwist_gc_scope_disown(
            hc->hpack_ring[(hc->hpack_newest + H2_HPACK_MAX_ENTRIES - i) % H2_HPACK_MAX_ENTRIES]);
    cwist_gc_scope_disown(hc->hook_ctx);
    /* Pooled streams stay with the session too: a flush that retired them
     * would leave the pool with freed entries. */
    for (h2_stream *s = hc->stream_pool; s; s = s->next) cwist_gc_scope_disown(s);
    /* Open streams (h2_can_yield, h2_can_park) own nothing else tracked. */
    for (h2_stream *s = hc->streams; s; s = s->next) {
        cwist_gc_scope_disown(s);
        if (s->req) cwist_http_async_disown_request(s->req);
    }
    cwist_gc_scope_disown(st);
}

/**
 * @brief Wait for the client preface, then send our SETTINGS.
 * @param st New session, already stored in its connection.
 * @retval 1 The session is ready for frames.
 * @retval 0 The session left this thread, parked or re-queued; do not touch it.
 * @retval -1 The preface did not come or does not match; end the session.
 */
static int h2_session_start(h2_session *st) {
    h2_conn *hc = &st->hc;
    cwist_https_connection *conn = hc->conn;
    uint64_t check_ms = 0;
    for (;;) {
        int rc = cwist_http2_verify_preface(hc);
        if (rc < 0) return -1;
        if (rc > 0) break;
        uint64_t now = h2_now_ms();
        if (!atomic_load(&g_cwist_running) && !hc->preface_stopping) {
            /* GOAWAY cannot go out before our SETTINGS, but the client gets the
             * same grace window. */
            hc->preface_stopping = true;
            uint64_t grace_end = now + (uint64_t)h2_goaway_grace_ms();
            if (grace_end < hc->rx_deadline_ms) hc->rx_deadline_ms = grace_end;
        }
        if (now >= hc->rx_deadline_ms) return -1;
        uint64_t wait_until = hc->rx_deadline_ms;
        if (cwist_https_conn_idle(conn)) {
            /* As in h2_park_wake_fd(): a part of the preface keeps the grace
             * window at a shutdown, a client that sent nothing is idle. */
            int wake_fd = hc->rx_head_len > 0 ? cwist_h2_async_queue_fd(hc->async_q) : -1;
            h2_session_disown(st);
            if (cwist_https_park_session(conn, wait_until - now, wake_fd)) return 0;
            if (conn->pool_handler && h2_yield_us() > 0) {
                /* Not parked (CWIST_HTTPS_PARK=0): after each wait make room
                 * for connections that wait for a pool thread. */
                if (check_ms && cwist_https_yield(conn)) return 0;
                check_ms = check_ms ? check_ms * 2 : H2_YIELD_CHECK_MS;
                if (check_ms > H2_YIELD_CHECK_MAX_MS) check_ms = H2_YIELD_CHECK_MAX_MS;
                if (wait_until > now + check_ms) wait_until = now + check_ms;
            }
        }
        if (h2_wait_readable(hc, wait_until) < 0 && h2_now_ms() < wait_until) return -1;
    }

    /* One SETTINGS entry per row: 2-byte identifier then 4-byte value.  The
       row grouping is the wire format, so it is laid out by hand. */
    // clang-format off
    unsigned char settings[30] = {
        0x00, 0x01, 0x00, 0x00, 0x10, 0x00, // SETTINGS_HEADER_TABLE_SIZE = 4096 (CWIST_HTTP2_HEADER_TABLE_SIZE; HPACK dynamic table enabled)
        0x00, 0x03, 0x00, 0x00, 0x00, 0x64, // SETTINGS_MAX_CONCURRENT_STREAMS = 100 (CWIST_HTTP2_MAX_CONCURRENT_STREAMS)
        0x00, 0x04, 0x00, 0x00, 0xff, 0xff, // SETTINGS_INITIAL_WINDOW_SIZE = 65535 (CWIST_HTTP2_INITIAL_STREAM_CREDIT)
        0x00, 0x06, 0x00, 0x01, 0x00, 0x00, // SETTINGS_MAX_HEADER_LIST_SIZE = 65536
        0x00, 0x08, 0x00, 0x00, 0x00, 0x01  // SETTINGS_ENABLE_CONNECT_PROTOCOL = 1 (RFC 8441)
    };
    // clang-format on
    size_t settings_len = hc->enable_connect_protocol ? 30 : 24;
    if (h2_write_frame(hc, CWIST_HTTP2_FRAME_SETTINGS, 0, 0, settings, settings_len) != 0)
        return -1;

    /* Upgrade connection flow control window to 16 MiB */
    h2_send_window_update(hc, 0, CWIST_HTTP2_MAX_RECEIVE_WINDOW - 65535);
    hc->fc.receive_window = CWIST_HTTP2_MAX_RECEIVE_WINDOW;

    /* Kick off RTT sampling for the adaptive flow control; the ACK arrives
     * in the main loop below.  Failure is non-fatal: pacing simply stays
     * uncalibrated. */
    h2_send_ping(hc);
    return 1;
}

/**
 * @brief How long a connection past its GOAWAY grace window keeps serving
 *        the streams it still has.
 * Every stream left in the table is one the GOAWAY announced (later ones are
 * refused), so each is owed a response. Lingering ends when the peer makes
 * no progress for the stream timeout (a download the client never credits,
 * a deferred response nobody completes) and, during process shutdown, at
 * the drain timeout counted from the end of the grace window, after which
 * the app is torn down anyway.
 * @param hc Connection that sent GOAWAY.
 * @param grace_end Monotonic ms at which the grace window ended.
 * @return Monotonic ms of the next close check, or 0 to close now.
 */
static uint64_t h2_goaway_linger_until(h2_conn *hc, uint64_t grace_end) {
    if (!hc->streams) return 0;
    uint64_t now = h2_now_ms();
    uint64_t until =
        atomic_load_explicit(&hc->last_activity, memory_order_relaxed) + h2_stream_timeout_ms();
    /* A frame that is still arriving is progress too, until its deadline. */
    if (hc->rx_deadline_ms > until) until = hc->rx_deadline_ms;
    if (!atomic_load(&g_cwist_running)) {
        uint64_t drain_ms =
            g_cwist_drain_timeout_sec > 0 ? (uint64_t)g_cwist_drain_timeout_sec * 1000 : 0;
        uint64_t drain_end = grace_end + drain_ms;
        if (drain_end < until) until = drain_end;
    }
    return until > now ? until : 0;
}

/**
 * @brief Serve one HTTP/2 connection until it closes.
 * Verifies the preface, sends our SETTINGS, then runs the frame dispatcher:
 * HEADERS/CONTINUATION, DATA, SETTINGS, PING, WINDOW_UPDATE, RST_STREAM, and
 * GOAWAY, with per-connection DoS budgets and flow control. Route handlers
 * run on the handler pool (h2_dispatch), never on this thread. A session may
 * be parked off its thread (cwist_https_park) and resumed via
 * conn->proto_state; on exit the session is torn down and proto_state
 * cleared.
 * @param conn HTTPS connection with a completed TLS (or h2c) handshake.
 * @param user_ctx Opaque context passed to @p handler and the hooks.
 * @param handler Request handler invoked per stream, on a handler pool
 *        thread.
 * @param hooks Optional stream-lifetime hooks (may be NULL).
 * @return CWIST_ERR_INT16 with err_i16 0 on orderly close, -1 on argument,
 *         allocation, or preface failure.
 */
/* Assemble any sequenced DATA chunks into s->req->body and verify
 * Content-Length before dispatching @p s to its route handler.
 * Returns 0 on success, 1 when the stream was reset and removed, or -1 on a
 * fatal connection error. */
static int h2_finalize_request_body(h2_conn *hc, h2_stream *s) {
    uint32_t stream_id = s->stream_id;
    /* No assembler means no sequenced chunks ever arrived; an empty body is complete. */
    bool sequence_complete = !hc->sequenced_data || !s->body_assembler;
    if (hc->sequenced_data && s->body_assembler) {
        const uint8_t *assembled = NULL;
        size_t assembled_len = 0;
        if (cwist_seq_assembler_get_data(s->body_assembler, &assembled, &assembled_len)) {
            if (s->req->body->size + assembled_len <= CWIST_HTTP_MAX_BODY_SIZE) {
                s->recv_xor ^= h2_xor_bytes(assembled, assembled_len);
                cwist_error_t app_err = cwist_sstring_append_len(
                    s->req->body, (const char *)assembled, assembled_len);
                if (!cwist_error_is_ok(&app_err)) {
                    cwist_error_dispose(&app_err);
                    int rc = h2_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR);
                    if (rc == 0 && h2_auto_window_update(hc, NULL) != 0) rc = -1;
                    h2_stream_remove(hc, stream_id);
                    return rc == 0 ? 1 : -1;
                }
                cwist_error_dispose(&app_err);
                sequence_complete = true;
            }
        }
    }
    if (!sequence_complete) {
        /* TASFA-style ARQ boundary: the assembler retains the exact missing
         * sequence numbers as recovery targets; HTTP/2 represents "retry this
         * unprocessed request" with REFUSED_STREAM. Never call the handler
         * with a partial sequenced body. */
        int rc = h2_send_rst_stream(hc, stream_id, H2_ERR_REFUSED_STREAM);
        if (rc == 0 && h2_auto_window_update(hc, NULL) != 0) rc = -1;
        h2_stream_remove(hc, stream_id);
        return rc == 0 ? 1 : -1;
    }
    if (hc->sequenced_data) s->received_content = s->req->body->size;
    if (!hc->sequenced_data && s->req->body->size != s->received_content) {
        int rc = h2_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR);
        if (rc == 0 && h2_auto_window_update(hc, NULL) != 0) rc = -1;
        h2_stream_remove(hc, stream_id);
        return rc == 0 ? 1 : -1;
    }
    if (!h2_content_length_matches(s)) {
        return h2_reject_content_length(hc, s) < 0 ? -1 : 1;
    }
    return 0;
}

cwist_error_t cwist_http2_serve_connection_ex(cwist_https_connection *conn, void *user_ctx,
                                              cwist_http2_request_handler_func handler,
                                              const cwist_http2_stream_hooks *hooks) {
    cwist_error_t result;

    if (!conn || !handler) {
        result = make_error(CWIST_ERR_INT16);
        result.error.err_i16 = -1;
        return result;
    }

    /* The HTTPS pool hands over blocking sockets. The reads and writes here
     * wait in poll() with the idle deadline, so make the socket non-blocking:
     * otherwise SSL_read blocks inside a record a peer never completes and
     * pins the pool thread with no deadline at all. A cleartext connection
     * the pool serves (h2c) must not block a pool thread either. */
    if (conn->ssl || conn->pool_handler) {
        int fl = fcntl(conn->fd, F_GETFL, 0);
        if (fl >= 0 && !(fl & O_NONBLOCK)) fcntl(conn->fd, F_SETFL, fl | O_NONBLOCK);
    }

    /* A connection resumed from the HTTPS park set carries its session in
     * conn->proto_state; a fresh one sets the session up here. */
    h2_session *st = (h2_session *)conn->proto_state;
    bool resumed = st != NULL;
    /* Start of this thread's turn on the connection (see h2_yield_us). */
    uint64_t turn_start_us = h2_now_us();
    uint64_t yield_check_ms = H2_YIELD_CHECK_MS;
    if (!st) {
        st = (h2_session *)cwist_alloc(sizeof(*st));
        if (!st) {
            result = make_error(CWIST_ERR_INT16);
            result.error.err_i16 = -1;
            return result;
        }
        memset(st, 0, sizeof(*st));
    }
    h2_conn *hc = &st->hc;
    if (!resumed) {
        h2_conn_init(hc, conn);
        hc->hooks = hooks;
        hc->hook_ctx = (hooks && hooks->on_conn_open) ? hooks->on_conn_open(user_ctx) : user_ctx;
        /* Every response comes back from its handler through this queue. */
        hc->async_q = cwist_h2_async_queue_create();

        if (!hc->async_q) {
            h2_conn_destroy(hc);
            cwist_free(st);
            result = make_error(CWIST_ERR_INT16);
            result.error.err_i16 = -1;
            return result;
        }
        /* Set before the preface is there: the session can park to wait for
         * it. The whole preface has one deadline. */
        hc->rx_deadline_ms = h2_now_ms() + (uint64_t)h2_idle_timeout_ms();
        conn->proto_state = st;
        conn->proto_state_free = h2_session_release;
    }
    if (!hc->preface_done) {
        int start_rc = h2_session_start(st);
        if (start_rc <= 0) {
            if (start_rc < 0) {
                conn->proto_state = NULL;
                conn->proto_state_free = NULL;
                h2_session_free(st);
            }
            /* Parked or re-queued (0): another pool thread may own the session
             * now. */
            result = make_error(CWIST_ERR_INT16);
            result.error.err_i16 = (int16_t)start_rc;
            return result;
        }
    }

    bool connected = true;
    bool sent_goaway = st->sent_goaway;
    uint64_t goaway_close_at = st->goaway_close_at; /* monotonic ms; set once GOAWAY is out */
    /* Past the grace window, still finishing announced streams. */
    bool goaway_lingering = st->goaway_lingering;
    uint64_t goaway_grace_end = st->goaway_grace_end;
    bool park_expired = resumed && conn->park_expired;
    conn->park_expired = false;
    /* The session came back because of input or an event, or it handed its
     * thread on before. */
    uint64_t resume_grace_end = resumed && !park_expired ? h2_now_ms() + H2_RESUME_GRACE_MS : 0;
    if (park_expired && !sent_goaway && !hc->rx_deadline_ms &&
        h2_now_ms() - hc->last_activity >= (uint64_t)h2_idle_timeout_ms()) {
        /* Parked past the idle timeout: announce the shutdown and keep the
         * grace window, as the in-thread idle expiry below does. After the
         * GOAWAY the park ends at goaway_close_at, which the loop handles, as
         * it does the deadline of a frame or of a stalled request. */
        if (h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_NO_ERROR) != 0) {
            connected = false;
        } else {
            sent_goaway = true;
            goaway_close_at = h2_now_ms() + (uint64_t)h2_goaway_grace_ms();
        }
    }
    while (connected) {
        /* Process shutdown: announce GOAWAY and keep serving in-flight
         * streams for the grace window instead of dropping them mid-flight. */
        if (!sent_goaway && !atomic_load(&g_cwist_running)) {
            if (h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_NO_ERROR) != 0) {
                connected = false;
                break;
            }
            sent_goaway = true;
            goaway_close_at = h2_now_ms() + (uint64_t)h2_goaway_grace_ms();
        }
        /* The post-GOAWAY grace window elapsed. Streams the GOAWAY announced
         * as processed are still owed their responses (RFC 9113 section
         * 6.8), so the connection lingers while any is in flight, then
         * closes as soon as the last one is done (#1588). */
        if (sent_goaway && goaway_close_at && h2_now_ms() >= goaway_close_at) {
            if (!goaway_lingering) goaway_grace_end = goaway_close_at;
            goaway_close_at = h2_goaway_linger_until(hc, goaway_grace_end);
            if (!goaway_close_at) {
                connected = false;
                break;
            }
            goaway_lingering = true;
        }
        if (goaway_lingering && !hc->streams) {
            connected = false;
            break;
        }
        hc->pacing_waiting = false;
        hc->send_more = false;
        /* Handler responses that landed while frames kept arriving: the
         * wait below is skipped while input is buffered. */
        if (atomic_load_explicit(&hc->async_q->has_items, memory_order_acquire) &&
            h2_async_drain(hc) != 0) {
            connected = false;
            break;
        }
        if (h2_resume_responses(hc) != 0) {
            connected = false;
            break;
        }
        /* Hook-taken streams: enforce deadlines and reap finished streams. */
        if (hooks && hooks->on_poll) {
            h2_stream *ps = hc->streams;
            while (ps) {
                h2_stream *next = ps->next;
                if (ps->hook_ctx && hooks->on_poll(hc->hook_ctx, ps->hook_ctx))
                    h2_stream_remove(hc, ps->stream_id);
                ps = next;
            }
        }
        /* Stream credit for uploads; before the deadline sweep, which must
         * not reset a stream that waits for budget. */
        if ((hc->upload_check || hc->upload_waiting) && !hc->expecting_continuation &&
            h2_upload_credit(hc) != 0) {
            connected = false;
            break;
        }
        /* Per-stream progress deadlines (#1527): stalled request bodies are
         * reset; a header block stuck mid-CONTINUATION blocks every other
         * frame, so it costs the connection. */
        {
            uint64_t now = h2_now_ms();
            if (!hc->expecting_continuation)
                hc->cont_deadline_ms = 0;
            else if (!hc->cont_deadline_ms)
                hc->cont_deadline_ms = now + h2_stream_timeout_ms();
            uint64_t due = h2_next_stream_deadline(hc);
            if (hc->rx_deadline_ms) {
                /* Nothing else can arrive before the rest of this frame, so
                 * only its own deadline counts until then. */
                if (now >= hc->rx_deadline_ms && !h2_input_ready(hc)) {
                    CWIST_LOG_WARN("[h2] frame not completed in time; closing the connection");
                    connected = false;
                    break;
                }
            } else if (!due || now < due) {
                hc->overdue_until_ms = 0;
            } else {
                /* Set once: a later turn must not move it. */
                if (!hc->overdue_until_ms)
                    hc->overdue_until_ms = resume_grace_end > now ? resume_grace_end : now;
                bool input_first = now < hc->overdue_until_ms && h2_input_ready(hc);
                if (!input_first && h2_expire_stalled_streams(hc, now) != 0) {
                    connected = false;
                    break;
                }
                if (!input_first && hc->cont_deadline_ms && now >= hc->cont_deadline_ms) {
                    CWIST_LOG_WARN("[h2] header block not completed in %llu ms",
                                   (unsigned long long)h2_stream_timeout_ms());
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
            }
        }
        /* The peer sent GOAWAY and every stream it opened is answered:
         * close (the final flush below runs before the socket is shut). */
        if (hc->peer_goaway && !hc->streams && !hc->expecting_continuation) {
            connected = false;
            break;
        }
        unsigned char *payload CWIST_DEFER_FREE = NULL;

        /* Idle between requests, SSE events or pieces of a request: hand the
         * session to the HTTPS park set instead of holding this pool thread in
         * poll(). The grace window after GOAWAY is a wait like any other: many
         * sessions that reach the idle timeout together must not take a thread
         * each. */
        bool parkable = h2_can_park(hc);
        bool park_tried = false;
        /* Keep sampling the RTT while streams are active, so the estimate
         * tracks changing network conditions. SSE streams between events and
         * uploads that send nothing are not active: a PING would resume the
         * parked session for nothing. A send that waits for pacing starts the
         * sampling again: the rate follows the estimate, and a single slow
         * sample may be all it has. */
        if (hc->pacing_waiting || (hc->rtt_sampling && hc->streams && (!parkable || hc->rx_body)))
            h2_sample_rtt(hc);
        else if (!h2_input_open(hc))
            hc->rtt_sampling = false;
        hc->rx_body = false;
        uint64_t input_deadline =
            hc->rx_deadline_ms ? hc->rx_deadline_ms : h2_next_stream_deadline(hc);
        bool linger = parkable && h2_rx_linger(hc);
        if (parkable && !linger) {
            if (h2_out_flush(hc) != 0) {
                connected = false;
                break;
            }
            uint64_t now = h2_now_ms();
            uint64_t park_until = input_deadline;
            if (sent_goaway)
                park_until = h2_earlier(park_until, goaway_close_at);
            else if (!hc->rx_deadline_ms)
                park_until =
                    h2_earlier(park_until, hc->last_activity + (uint64_t)h2_idle_timeout_ms());
            if (now < park_until && cwist_https_conn_idle(conn)) {
                park_tried = true;
                hc->rx_burst = 0;
                st->sent_goaway = sent_goaway;
                st->goaway_close_at = goaway_close_at;
                st->goaway_lingering = goaway_lingering;
                st->goaway_grace_end = goaway_grace_end;
                h2_session_disown(st);
                if (cwist_https_park_session(conn, park_until - now, h2_park_wake_fd(hc))) {
                    /* Another pool thread may own the session now. */
                    result = make_error(CWIST_ERR_INT16);
                    result.error.err_i16 = 0;
                    return result;
                }
            }
        }
        bool input_open = h2_input_open(hc);
        if ((!park_tried || hc->streams || input_open) && !sent_goaway && h2_yield_us() > 0 &&
            h2_now_us() - turn_start_us >= (uint64_t)h2_yield_us() &&
            (parkable || h2_can_yield(hc))) {
            /* Busy, but no stream needs this thread right now: past its
             * turn, step behind any connection waiting for a pool thread.
             * The next thread resumes the session where this one left. */
            if (h2_out_flush(hc) != 0) {
                connected = false;
                break;
            }
            st->sent_goaway = sent_goaway;
            st->goaway_close_at = goaway_close_at;
            h2_session_disown(st);
            if (cwist_https_yield(conn)) {
                result = make_error(CWIST_ERR_INT16);
                result.error.err_i16 = 0;
                return result;
            }
            /* A connection served on a thread of its own (no pool), and
             * pinned workers put every such thread on one CPU: hand the CPU
             * to the next runnable connection instead of running out the
             * scheduler's time slice. */
            if (!conn->pool_handler) sched_yield();
            turn_start_us = h2_now_us();
        }
        /* Bound the wait for the next frame with the idle deadline so an
         * idle connection cannot monopolize a pool worker forever.  A
         * hook-provided deadline (gRPC timeout) tightens the wait. */
        uint64_t retry_ms = 0;
        if (hc->pacing_waiting) {
            retry_ms = 2;
        } else if (linger && conn->pool_handler) {
            retry_ms = H2_RX_LINGER_MS;
        } else if ((hc->streams || input_open) && !sent_goaway && conn->pool_handler &&
                   h2_yield_us() > 0) {
            retry_ms = yield_check_ms;
            if (yield_check_ms < H2_YIELD_CHECK_MAX_MS) yield_check_ms *= 2;
        }
        uint64_t wait_start = h2_now_ms();
        uint64_t retry_deadline = retry_ms ? wait_start + retry_ms : 0;
        uint64_t wait_deadline = sent_goaway ? goaway_close_at : 0;
        if (retry_deadline && (!wait_deadline || retry_deadline < wait_deadline))
            wait_deadline = retry_deadline;
        uint64_t hook_deadline = 0;
        if (hooks && hooks->next_deadline_ms) {
            hook_deadline = hooks->next_deadline_ms(hc->hook_ctx);
            if (hook_deadline && (!wait_deadline || hook_deadline < wait_deadline))
                wait_deadline = hook_deadline;
        }
        /* Past its deadline but still here: there is input to read first. */
        if (input_deadline && input_deadline <= wait_start) input_deadline = wait_start + 1;
        wait_deadline = h2_earlier(wait_deadline, input_deadline);
        int wait_rc = h2_wait_readable(hc, wait_deadline);
        /* Input that was already there does not use up the short wait. */
        if (linger && h2_now_ms() > wait_start) hc->rx_burst = 0;
        if (wait_rc > 0) {
            /* Async defer completions: send them before reading more. */
            if (h2_async_drain(hc) != 0) {
                connected = false;
                break;
            }
            continue;
        }
        if (wait_rc != 0) {
            uint64_t now = h2_now_ms();
            if (retry_deadline && now >= retry_deadline) continue;
            /* A frame or stream progress deadline: the loop top acts. */
            if (input_deadline && now >= input_deadline) continue;
            /* The grace window or a linger check is due: the loop top
             * decides whether announced streams keep the connection. */
            if (sent_goaway && goaway_close_at && now >= goaway_close_at) continue;
            /* A hook deadline expiring is not a connection error: the
             * poll sweep at the loop top expires the stream.  Compare the
             * deadline this wait used: the call may have ended meanwhile,
             * and then the hook no longer reports it. */
            if (hook_deadline && now >= hook_deadline) continue;
            if (!sent_goaway && !hc->rx_deadline_ms &&
                now - hc->last_activity >= (uint64_t)h2_idle_timeout_ms()) {
                /* Announce the shutdown, then keep serving briefly so a
                 * request that raced onto the connection just before the
                 * idle expiry still gets its response instead of a reset. */
                if (h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_NO_ERROR) != 0) {
                    connected = false;
                    break;
                }
                sent_goaway = true;
                goaway_close_at = now + (uint64_t)h2_goaway_grace_ms();
                continue;
            }
            connected = false;
            break;
        }
        /* A frame may straddle TLS records or TCP segments. What arrived of it
         * stays in the session, and the loop goes on until the rest is here. */
        const unsigned char *hdr = hc->rx_head;
        int head_rc = h2_rx_fill(hc, hc->rx_head, CWIST_HTTP2_FRAME_HEADER_SIZE, &hc->rx_head_len);
        if (head_rc < 0) {
            connected = false;
            break;
        }
        if (head_rc == 0) continue;

        /* The checks of the header run again when more of the payload comes. */
        uint32_t len = h2_get_u24(hdr);
        uint8_t type = hdr[3];
        uint8_t flags = hdr[4];
        uint32_t stream_id = h2_get_u31(hdr + 5);

        if (len > CWIST_HTTP2_MAX_FRAME_SIZE) {
            h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_FRAME_SIZE_ERROR);
            connected = false;
            break;
        }

        /* RFC 9113 section 3.4: the client preface ends with a SETTINGS
         * frame; anything else first is an invalid preface. */
        if (!hc->peer_settings_seen) {
            if (type != CWIST_HTTP2_FRAME_SETTINGS || (flags & CWIST_HTTP2_FLAG_ACK)) {
                h2_send_goaway(hc, 0, H2_ERR_PROTOCOL_ERROR);
                connected = false;
                break;
            }
            hc->peer_settings_seen = true;
        }

        if (hc->expecting_continuation &&
            (type != CWIST_HTTP2_FRAME_CONTINUATION || stream_id != hc->cont_stream_id)) {
            h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
            connected = false;
            break;
        }

        if (len > 0) {
            if (!hc->rx_payload) hc->rx_payload = (unsigned char *)cwist_alloc(len);
            if (!hc->rx_payload) {
                connected = false;
                break;
            }
            int payload_rc = h2_rx_fill(hc, hc->rx_payload, len, &hc->rx_payload_len);
            if (payload_rc < 0) {
                connected = false;
                break;
            }
            if (payload_rc == 0) continue;
            payload = hc->rx_payload;
        }
        h2_rx_done(hc);
        /* The body of a new request usually follows at once. */
        if (type == CWIST_HTTP2_FRAME_HEADERS) hc->rx_burst += H2_RX_MIN_PROGRESS;

        if (h2_frame_is_progress(hc, type, flags, len))
            atomic_store_explicit(&hc->last_activity, h2_now_ms(), memory_order_relaxed);

        switch (type) {
            case CWIST_HTTP2_FRAME_SETTINGS: {
                if (stream_id != 0) { /* RFC 9113 section 6.5 */
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                if (!h2_conn_consume_ctrl_budget(hc)) {
                    CWIST_LOG_WARN("[h2] peer exceeded SETTINGS rate limit (CVE-2019-9515)");
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_ENHANCE_YOUR_CALM);
                    connected = false;
                    break;
                }
                int settings_rc =
                    h2_handle_settings(hc, payload, len, flags & CWIST_HTTP2_FLAG_ACK);
                if (settings_rc != 0) {
                    h2_send_goaway(hc, hc->last_processed_stream_id, (uint32_t)settings_rc);
                    connected = false;
                } else if ((flags & CWIST_HTTP2_FLAG_ACK) == 0) {
                    if (h2_write_frame(hc, CWIST_HTTP2_FRAME_SETTINGS, CWIST_HTTP2_FLAG_ACK, 0,
                                       NULL, 0) != 0) {
                        connected = false;
                    }
                }
                break;
            }

            case CWIST_HTTP2_FRAME_HEADERS: {
                if (stream_id == 0 || (stream_id % 2) == 0) {
                    h2_send_goaway(hc, 0, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                /* Strip PADDED and PRIORITY from payload for decoding */
                size_t block_offset = 0;
                size_t block_len = len;
                if (flags & CWIST_HTTP2_FLAG_PADDED) {
                    if (block_len == 0 || payload[0] >= block_len) {
                        h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                        connected = false;
                        break;
                    }
                    uint8_t pad_len = payload[block_offset++];
                    block_len -= (size_t)pad_len + 1;
                }
                if (flags & CWIST_HTTP2_FLAG_PRIORITY) {
                    if (block_len < 5 || h2_get_u31(payload + block_offset) == stream_id) {
                        /* Truncated priority, or a stream depending on itself
                         * (RFC 9113 section 5.3.1). Escalated to a connection
                         * error: the header block is not decoded, so the HPACK
                         * state could not stay in sync with a stream reset. */
                        h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                        connected = false;
                        break;
                    }
                    block_offset += 5;
                    block_len -= 5;
                }
                int hdr_rc = h2_begin_headers(
                    hc, stream_id, block_len ? payload + block_offset : NULL, block_len,
                    flags & CWIST_HTTP2_FLAG_END_HEADERS, flags & CWIST_HTTP2_FLAG_END_STREAM);
                if (hdr_rc < 0) {
                    uint32_t err = (hdr_rc == -2)                        ? H2_ERR_ENHANCE_YOUR_CALM
                                   : (hdr_rc == H2_RC_COMPRESSION_ERROR) ? H2_ERR_COMPRESSION_ERROR
                                                                         : H2_ERR_PROTOCOL_ERROR;
                    h2_send_goaway(hc, hc->last_processed_stream_id, err);
                    connected = false;
                    break;
                }
                if ((flags & CWIST_HTTP2_FLAG_END_HEADERS) &&
                    stream_id > hc->last_processed_stream_id) {
                    hc->last_processed_stream_id = stream_id;
                }
                if (hdr_rc > 0) {
                    /* Stream refused or malformed: RST_STREAM already queued. */
                    break;
                }
                if (!(flags & CWIST_HTTP2_FLAG_END_HEADERS)) {
                    /* Header block spans CONTINUATION frames: defer hook offer
                     * and dispatch until END_HEADERS completes the block (#1867). */
                    break;
                }
                {
                    h2_stream *s = h2_stream_find(hc, stream_id);
                    if (s && (flags & CWIST_HTTP2_FLAG_END_STREAM)) s->remote_closed = true;
                    if (s && s->hook_ctx) {
                        /* Client trailers on a hook-taken stream: END_STREAM
                         * terminates the inbound message flow. */
                        if ((flags & CWIST_HTTP2_FLAG_END_STREAM) && !hc->sequenced_data &&
                            !h2_content_length_matches(s)) {
                            if (h2_reject_content_length(hc, s) < 0) connected = false;
                            break;
                        }
                        if (hooks && hooks->on_data && (flags & CWIST_HTTP2_FLAG_END_STREAM))
                            hooks->on_data(hc->hook_ctx, s->hook_ctx, NULL, 0, 1);
                        break;
                    }
                    if ((flags & CWIST_HTTP2_FLAG_END_STREAM) && s && s->req) {
                        int fin_rc = h2_finalize_request_body(hc, s);
                        if (fin_rc != 0) {
                            if (fin_rc < 0) connected = false;
                            break;
                        }
                    }
                    h2_hook_offer(hc, s);
                    if (s && s->hook_ctx) {
                        if (hooks->on_data && (flags & CWIST_HTTP2_FLAG_END_STREAM))
                            hooks->on_data(hc->hook_ctx, s->hook_ctx, NULL, 0, 1);
                        break;
                    }
                }
                {
                    h2_stream *s = h2_stream_find(hc, stream_id);
                    bool ext_connect = s && s->req && s->req->method == CWIST_HTTP_CONNECT &&
                                       cwist_http_request_header(s->req, ":protocol") != NULL;
                    if (((flags & CWIST_HTTP2_FLAG_END_STREAM) || ext_connect) && s && s->req &&
                        h2_dispatch(hc, s, handler, user_ctx) != 0)
                        connected = false;
                }
                break;
            }

            case CWIST_HTTP2_FRAME_CONTINUATION: {
                if (stream_id == 0 || !hc->expecting_continuation ||
                    hc->cont_stream_id != stream_id) {
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                int cont_rc = h2_handle_continuation(hc, stream_id, payload, len,
                                                     flags & CWIST_HTTP2_FLAG_END_HEADERS);
                if (cont_rc < 0) {
                    uint32_t err = (cont_rc == -2)                        ? H2_ERR_ENHANCE_YOUR_CALM
                                   : (cont_rc == H2_RC_COMPRESSION_ERROR) ? H2_ERR_COMPRESSION_ERROR
                                                                          : H2_ERR_PROTOCOL_ERROR;
                    h2_send_goaway(hc, hc->last_processed_stream_id, err);
                    connected = false;
                    break;
                }
                if ((flags & CWIST_HTTP2_FLAG_END_HEADERS) &&
                    stream_id > hc->last_processed_stream_id) {
                    hc->last_processed_stream_id = stream_id;
                }
                if (cont_rc > 0) {
                    /* Refused/malformed header block: RST_STREAM already sent. */
                    break;
                }
                if (flags & CWIST_HTTP2_FLAG_END_HEADERS) {
                    h2_stream *s = h2_stream_find(hc, stream_id);
                    if (s && hc->cont_end_stream) s->remote_closed = true;
                    if (s && s->hook_ctx) {
                        if (hc->cont_end_stream && !hc->sequenced_data &&
                            !h2_content_length_matches(s)) {
                            if (h2_reject_content_length(hc, s) < 0) connected = false;
                            break;
                        }
                        if (hooks && hooks->on_data && hc->cont_end_stream)
                            hooks->on_data(hc->hook_ctx, s->hook_ctx, NULL, 0, 1);
                        break;
                    }
                    if (hc->cont_end_stream && s && s->req) {
                        int fin_rc = h2_finalize_request_body(hc, s);
                        if (fin_rc != 0) {
                            if (fin_rc < 0) connected = false;
                            break;
                        }
                    }
                    h2_hook_offer(hc, s);
                    if (s && s->hook_ctx) {
                        if (hooks && hooks->on_data && hc->cont_end_stream)
                            hooks->on_data(hc->hook_ctx, s->hook_ctx, NULL, 0, 1);
                        break;
                    }
                    bool ext_connect = s && s->req && s->req->method == CWIST_HTTP_CONNECT &&
                                       cwist_http_request_header(s->req, ":protocol") != NULL;
                    if ((hc->cont_end_stream || ext_connect) && s && s->req &&
                        h2_dispatch(hc, s, handler, user_ctx) != 0)
                        connected = false;
                }
                break;
            }

            case CWIST_HTTP2_FRAME_DATA: {
                if (stream_id == 0) {
                    h2_send_goaway(hc, 0, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                const unsigned char *data = payload;
                size_t data_len = len;
                if (flags & CWIST_HTTP2_FLAG_PADDED) {
                    if (len == 0 || payload[0] > len - 1) {
                        h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                        connected = false;
                        break;
                    }
                    data = payload + 1;
                    data_len = len - 1 - payload[0];
                }
                if (data_len == 0 && !(flags & CWIST_HTTP2_FLAG_END_STREAM) &&
                    !h2_conn_consume_ctrl_budget(hc)) {
                    CWIST_LOG_WARN("[h2] peer exceeded empty DATA rate limit (CVE-2019-9518)");
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_ENHANCE_YOUR_CALM);
                    connected = false;
                    break;
                }
                h2_stream *s = h2_stream_find(hc, stream_id);
                if (!s && h2_stream_is_idle(hc, stream_id)) {
                    /* RFC 9113 section 5.1: DATA on an idle stream. */
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                if (!s || s->remote_closed) {
                    /* Closed or half-closed (remote) stream. The payload still
                     * counts against the connection window (section 6.9). */
                    if (!cwist_http2_flow_control_receive(&hc->fc, len)) {
                        h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_FLOW_CONTROL_ERROR);
                        connected = false;
                        break;
                    }
                    cwist_http2_flow_control_consume(&hc->fc, len);
                    if (h2_auto_window_update(hc, NULL) != 0) {
                        connected = false;
                        break;
                    }
                    /* Frames racing our own RST_STREAM are ignored; otherwise
                     * this is a STREAM_CLOSED stream error. */
                    if (!s && h2_was_locally_reset(hc, stream_id)) break;
                    if (s && s->hook_ctx && hooks && hooks->on_cancel)
                        hooks->on_cancel(hc->hook_ctx, s->hook_ctx);
                    int rst_rc = h2_send_rst_stream(hc, stream_id, H2_ERR_STREAM_CLOSED);
                    if (s) h2_stream_remove(hc, stream_id);
                    if (rst_rc != 0) connected = false;
                    break;
                }
                if (len > 0) {
                    if (!cwist_http2_flow_control_receive(&hc->fc, len) ||
                        !cwist_http2_stream_flow_control_receive(&s->fc, len)) {
                        h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_FLOW_CONTROL_ERROR);
                        connected = false;
                        break;
                    }
                    cwist_http2_flow_control_consume(&hc->fc, len);
                    cwist_http2_stream_flow_control_consume(&s->fc, len);
                }
                if (s->rejected || s->dispatched) {
                    if (flags & CWIST_HTTP2_FLAG_END_STREAM) s->remote_closed = true;
                    if (h2_auto_window_update(hc, s) != 0) connected = false;
                    break;
                }
                if (data_len > 0) {
                    s->input_deadline_ms = h2_now_ms() + h2_stream_timeout_ms();
                    hc->rx_body = true;
                }
                if (!hc->sequenced_data) {
                    s->received_content += data_len;
                    if (s->has_content_length && s->received_content > s->content_length) {
                        if (h2_reject_content_length(hc, s) < 0) connected = false;
                        break;
                    }
                }
                if (s->hook_ctx) {
                    /* Hook-taken stream: DATA is fed to the hook as it
                     * arrives instead of being buffered for dispatch. */
                    int end_stream = (flags & CWIST_HTTP2_FLAG_END_STREAM) != 0;
                    if (end_stream) s->remote_closed = true;
                    if (end_stream && !hc->sequenced_data && !h2_content_length_matches(s)) {
                        if (h2_reject_content_length(hc, s) < 0) connected = false;
                        s = NULL;
                        break;
                    }
                    int hook_rc = 0;
                    if ((data_len > 0 || end_stream) && hooks->on_data)
                        hook_rc =
                            hooks->on_data(hc->hook_ctx, s->hook_ctx, data, data_len, end_stream);
                    if (hook_rc != 0) {
                        if (h2_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR) != 0)
                            connected = false;
                        else if (h2_auto_window_update(hc, NULL) != 0)
                            connected = false;
                        h2_stream_remove(hc, stream_id);
                        s = NULL;
                        break;
                    }
                    if (end_stream && hooks->on_poll && hooks->on_poll(hc->hook_ctx, s->hook_ctx)) {
                        h2_auto_window_update(hc, s);
                        h2_stream_remove(hc, stream_id);
                        s = NULL;
                        break;
                    }
                    h2_auto_window_update(hc, s);
                    break;
                }
                if (data && data_len > 0) {
                    /* Per-connection buffered-body budget (#1575). Stream
                     * credit keeps a peer below it unless the budget is
                     * smaller than the initial windows (#1629). Refused
                     * before anything is buffered. */
                    if (data_len > h2_conn_body_budget() - hc->body_buffered) {
                        CWIST_LOG_WARN("[h2] request body budget of %zu bytes exceeded on a "
                                       "connection; refusing stream %u",
                                       h2_conn_body_budget(), stream_id);
                        if (h2_send_rst_stream(hc, stream_id, H2_ERR_REFUSED_STREAM) < 0)
                            connected = false;
                        else if (h2_auto_window_update(hc, NULL) != 0)
                            connected = false;
                        h2_stream_remove(hc, stream_id);
                        s = NULL;
                        break;
                    }
                    hc->body_buffered += data_len;
                    s->body_charged += data_len;
                    if (hc->sequenced_data && data_len >= CWIST_SEQ_HEADER_SIZE) {
                        cwist_seq_chunk_t chunk;
                        if (cwist_seq_chunk_parse(data, data_len, &chunk)) {
                            if (!s->body_assembler) {
                                s->body_assembler =
                                    cwist_seq_assembler_create_limited(CWIST_HTTP_MAX_BODY_SIZE);
                                if (!s->body_assembler) {
                                    connected = false;
                                    break;
                                }
                            }
                            if (!cwist_seq_assembler_feed(s->body_assembler, &chunk)) {
                                /* A conflicting duplicate is corruption, not a
                                 * retransmission.  Refuse the stream without
                                 * exposing a mixed body to the application. */
                                if (h2_send_rst_stream(hc, stream_id, H2_ERR_PROTOCOL_ERROR) < 0)
                                    connected = false;
                                else if (h2_auto_window_update(hc, NULL) != 0)
                                    connected = false;
                                h2_stream_remove(hc, stream_id);
                                s = NULL;
                                break;
                            }
                        }
                        /* Malformed sequence chunks are ignored (discarded). */
                    } else if (!hc->sequenced_data) {
                        if (s->req->body->size + data_len > CWIST_HTTP_MAX_BODY_SIZE) {
                            if (h2_send_rst_stream(hc, stream_id, H2_ERR_REFUSED_STREAM) < 0)
                                connected = false;
                            else if (h2_auto_window_update(hc, NULL) != 0)
                                connected = false;
                            h2_stream_remove(hc, stream_id);
                            s = NULL;
                            break;
                        }
                        s->recv_xor ^= h2_xor_bytes(data, data_len);
                        cwist_error_t app_err =
                            cwist_sstring_append_len(s->req->body, (const char *)data, data_len);
                        if (!cwist_error_is_ok(&app_err)) {
                            cwist_error_dispose(&app_err);
                            if (h2_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR) < 0)
                                connected = false;
                            else if (h2_auto_window_update(hc, NULL) != 0)
                                connected = false;
                            h2_stream_remove(hc, stream_id);
                            s = NULL;
                            break;
                        }
                        cwist_error_dispose(&app_err);
                    }
                }
                if (flags & CWIST_HTTP2_FLAG_END_STREAM) {
                    s->remote_closed = true;
                    int fin_rc = h2_finalize_request_body(hc, s);
                    if (fin_rc != 0) {
                        if (fin_rc < 0) connected = false;
                        s = NULL;
                        break;
                    }
                    /* Return the final window credit before the handler
                     * runs; the stream stays for its response. */
                    if (h2_auto_window_update(hc, s) != 0 ||
                        h2_dispatch(hc, s, handler, user_ctx) != 0)
                        connected = false;
                    s = NULL;
                }
                if (connected && s) {
                    h2_auto_window_update(hc, s);
                }
                break;
            }

            case CWIST_HTTP2_FRAME_RST_STREAM: {
                if (stream_id == 0) {
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                if (len != 4) {
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_FRAME_SIZE_ERROR);
                    connected = false;
                    break;
                }
                if (h2_stream_is_idle(hc, stream_id)) {
                    /* RFC 7540 section 5.1: RST_STREAM frames MUST NOT be sent for a
                     * stream in the "idle" state. Connection error of type
                     * PROTOCOL_ERROR. */
                    CWIST_LOG_WARN(
                        "[h2] RST_STREAM received for idle stream %u > last_processed %u",
                        stream_id, hc->last_processed_stream_id);
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                if (!h2_conn_consume_rst_budget(hc)) {
                    CWIST_LOG_WARN(
                        "[h2] peer exceeded RST_STREAM rate limit (Rapid Reset CVE-2023-44487 detected)");
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_ENHANCE_YOUR_CALM);
                    connected = false;
                    break;
                }
                {
                    h2_stream *s = h2_stream_find(hc, stream_id);
                    if (s && s->hook_ctx && hooks && hooks->on_cancel)
                        hooks->on_cancel(hc->hook_ctx, s->hook_ctx);
                }
                h2_stream_remove(hc, stream_id);
                break;
            }

            case CWIST_HTTP2_FRAME_PING: {
                if (stream_id != 0) { /* RFC 9113 section 6.7 */
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                if (len != 8) {
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_FRAME_SIZE_ERROR);
                    connected = false;
                    break;
                }
                if ((flags & CWIST_HTTP2_FLAG_ACK) == 0) {
                    if (!h2_conn_consume_ping_budget(hc)) {
                        CWIST_LOG_WARN("[h2] peer exceeded PING rate limit (CVE-2019-9512)");
                        h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_ENHANCE_YOUR_CALM);
                        connected = false;
                        break;
                    }
                    if (h2_write_frame(hc, CWIST_HTTP2_FRAME_PING, CWIST_HTTP2_FLAG_ACK, 0, payload,
                                       8) != 0) {
                        connected = false;
                    }
                } else if (hc->ping_outstanding && memcmp(payload, hc->ping_payload, 8) == 0) {
                    /* RTT sample for the adaptive window/pacing tuner. The
                     * loop sends the next PING when it is due. */
                    uint64_t sample = h2_now_us() - hc->ping_sent_us;
                    hc->ping_outstanding = false;
                    if (sample > 0) {
                        h2_fc_lock(hc);
                        cwist_http2_flow_control_update_rtt(&hc->fc, sample);
                        h2_pacing_retune(hc);
                        h2_fc_unlock(hc);
                    }
                    hc->rtt_sampling = true;
                }
                break;
            }

            case CWIST_HTTP2_FRAME_GOAWAY: {
                if (stream_id != 0) {
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                if (len < 8) {
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_FRAME_SIZE_ERROR);
                    connected = false;
                    break;
                }
                /* RFC 9113 section 6.8: a client's last stream id refers to
                 * server-initiated (pushed) streams; its own streams still
                 * expect responses. With NO_ERROR keep serving them (no new
                 * streams, no pushes) and close when they are done; an error
                 * code means the peer is tearing the connection down. */
                hc->peer_goaway = true;
                hc->peer_enable_push = false;
                if (h2_get_u32(payload + 4) != H2_ERR_NO_ERROR) connected = false;
                break;
            }

            case CWIST_HTTP2_FRAME_WINDOW_UPDATE: {
                if (len != 4) {
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_FRAME_SIZE_ERROR);
                    connected = false;
                    break;
                }
                if (!h2_conn_consume_window_update_budget(hc)) {
                    CWIST_LOG_WARN("[h2] peer exceeded WINDOW_UPDATE rate limit");
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_ENHANCE_YOUR_CALM);
                    connected = false;
                    break;
                }
                int wu_rc = h2_handle_window_update(hc, stream_id, payload, len);
                if (wu_rc < 0) {
                    h2_send_goaway(hc, hc->last_processed_stream_id,
                                   wu_rc == -2 ? H2_ERR_FLOW_CONTROL_ERROR : H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                } else if (wu_rc > 0) {
                    /* Stream error: reset only the offending stream. */
                    h2_stream *ws = h2_stream_find(hc, stream_id);
                    if (ws && ws->hook_ctx && hooks && hooks->on_cancel)
                        hooks->on_cancel(hc->hook_ctx, ws->hook_ctx);
                    int rst_rc = h2_send_rst_stream(hc, stream_id, (uint32_t)wu_rc);
                    h2_stream_remove(hc, stream_id);
                    if (rst_rc != 0) connected = false;
                }
                break;
            }

            case CWIST_HTTP2_FRAME_PRIORITY: {
                /* RFC 9113 section 6.3: the priority scheme is deprecated and
                 * the signal is ignored, but the frame is still validated. */
                if (stream_id == 0) {
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                if (!h2_conn_consume_ctrl_budget(hc)) {
                    CWIST_LOG_WARN("[h2] peer exceeded PRIORITY rate limit (CVE-2019-9513)");
                    h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_ENHANCE_YOUR_CALM);
                    connected = false;
                    break;
                }
                uint32_t prio_err = 0;
                if (len != 5)
                    prio_err = H2_ERR_FRAME_SIZE_ERROR;
                else if (h2_get_u31(payload) == stream_id) /* section 5.3.1 */
                    prio_err = H2_ERR_PROTOCOL_ERROR;
                if (!prio_err) break;
                if (h2_stream_is_idle(hc, stream_id)) {
                    /* RST_STREAM must not be sent on an idle stream. */
                    h2_send_goaway(hc, hc->last_processed_stream_id, prio_err);
                    connected = false;
                    break;
                }
                {
                    h2_stream *ps = h2_stream_find(hc, stream_id);
                    if (ps && ps->hook_ctx && hooks && hooks->on_cancel)
                        hooks->on_cancel(hc->hook_ctx, ps->hook_ctx);
                }
                if (h2_send_rst_stream(hc, stream_id, prio_err) != 0) connected = false;
                h2_stream_remove(hc, stream_id);
                break;
            }

            case CWIST_HTTP2_FRAME_PUSH_PROMISE:
                /* RFC 9113 section 8.4: a client cannot push. */
                h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                connected = false;
                break;

            default:
                /* Unknown frames MUST be ignored (RFC 7540 Section 5.5) */
                break;
        }
    }

    if (connected && !atomic_load(&g_cwist_running) && !sent_goaway) {
        h2_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_NO_ERROR);
        sent_goaway = true;
    }

    h2_out_flush(hc); /* best effort: last GOAWAY/batched frames */
    /* Half-close and drain only after the final flush: shutting the write
     * side first lost every frame still batched (#1529). */
    if (hc->peer_goaway) h2_drain_peer_goaway(conn);
    conn->proto_state = NULL;
    conn->proto_state_free = NULL;
    h2_session_free(st);

    result = make_error(CWIST_ERR_INT16);
    result.error.err_i16 = 0;
    return result;
}

/* ------------------------------------------------------------------ */
/* HTTP/2 Server Push                                                 */
/* ------------------------------------------------------------------ */

/**
 * @brief Run a server push on the connection thread.
 * Sends a PUSH_PROMISE on stream @p parent_id for a fresh server-initiated
 * stream, then responds on that promised stream with a 200 and the body of
 * @p cmd. A body larger than the peer's window stays queued on the promised
 * stream.
 * @retval 0 Response queued/written successfully.
 * @retval -1 Push disabled or refused, parent stream gone, or send failure.
 */
static int h2_push_on_conn(h2_conn *hc, uint32_t parent_id, const h2_push_cmd *cmd) {
    cwist_https_connection *conn = hc->conn;
    const char *authority = cmd->authority;
    const char *path = cmd->path;
    const char *content_type = cmd->content_type;
    const unsigned char *data = cmd->data;
    size_t data_len = cmd->data_len;
    if (!hc->peer_enable_push) return -1;
    /* The PUSH_PROMISE goes on the request's stream, which must still be
     * open or half-closed (remote) (RFC 9113 section 8.4); a stream the peer
     * reset while its handler ran is gone. */
    if (!h2_stream_find(hc, parent_id)) return -1;

    if (hc->peer_max_concurrent_streams_set &&
        hc->active_server_streams >= hc->peer_max_concurrent_streams)
        return -1;
    uint32_t next_id = atomic_load_explicit(&hc->next_server_stream_id, memory_order_relaxed);
    if (next_id == 0 || next_id > 0x7ffffffe) return -1;
    uint32_t promised_stream_id =
        atomic_fetch_add_explicit(&hc->next_server_stream_id, 2, memory_order_relaxed);

    unsigned char header_block[4096];
    size_t pos = 0;
    /* A PUSH_PROMISE block is a header block like HEADERS: once the peer
     * lowered SETTINGS_HEADER_TABLE_SIZE it opens with the size update too
     * (RFC 7541 section 4.2). h2_write_frame only adds it to HEADERS. */
    if (atomic_load_explicit(&hc->hpack_size_update, memory_order_acquire))
        header_block[pos++] = h2_hpack_size_update_zero;
    header_block[pos++] = 0x82;
    /* :scheme of the promised request: https over TLS, http on cleartext
     * h2c, where the server is not authoritative for https (RFC 9113
     * section 8.4, #1588). Static table index 7 is https, 6 is http. */
    header_block[pos++] = conn->ssl ? 0x87 : 0x86;

    /* Every write below is bounded: a long authority or path makes the push
     * fail instead of running past header_block. */
    header_block[pos] = 0x00;
    size_t n = h2_encode_integer(header_block + pos, sizeof(header_block) - pos, 0, 4);
    if (n == 0) return -1;
    pos += n;
    n = h2_encode_string(header_block + pos, sizeof(header_block) - pos, ":authority");
    if (n == 0) return -1;
    pos += n;
    n = h2_encode_string(header_block + pos, sizeof(header_block) - pos, authority);
    if (n == 0) return -1;
    pos += n;

    if (pos >= sizeof(header_block)) return -1;
    header_block[pos] = 0x00;
    n = h2_encode_integer(header_block + pos, sizeof(header_block) - pos, 0, 4);
    if (n == 0) return -1;
    pos += n;
    n = h2_encode_string(header_block + pos, sizeof(header_block) - pos, ":path");
    if (n == 0) return -1;
    pos += n;
    n = h2_encode_string(header_block + pos, sizeof(header_block) - pos, path);
    if (n == 0) return -1;
    pos += n;

    unsigned char pp_payload[4096 + 4];
    h2_put_u31(pp_payload, promised_stream_id);
    memcpy(pp_payload + 4, header_block, pos);
    if (h2_write_frame(hc, 0x05, CWIST_HTTP2_FLAG_END_HEADERS, parent_id, pp_payload,
                       (uint32_t)(pos + 4)) != 0)
        return -1;

    /* Not in the request arena: a body larger than the peer's window stays
     * queued on the promised stream after this request is gone. */
    cwist_http_response *res = cwist_http_response_create();
    if (!res) {
        h2_send_rst_stream(hc, promised_stream_id, 0x08);
        return -1;
    }
    res->status_code = CWIST_HTTP_OK;
    if (content_type) {
        cwist_error_t hdr_err = cwist_http_header_add(&res->headers, "content-type", content_type);
        if (!cwist_error_is_ok(&hdr_err)) {
            cwist_error_dispose(&hdr_err);
            cwist_http_response_destroy(res);
            h2_send_rst_stream(hc, promised_stream_id, 0x08);
            return -1;
        }
        cwist_error_dispose(&hdr_err);
    }
    if (data && data_len > 0) {
        cwist_error_t body_err = cwist_sstring_assign_len(res->body, (const char *)data, data_len);
        if (!cwist_error_is_ok(&body_err)) {
            cwist_error_dispose(&body_err);
            cwist_http_response_destroy(res);
            h2_send_rst_stream(hc, promised_stream_id, 0x08);
            return -1;
        }
        cwist_error_dispose(&body_err);
    }

    h2_stream *s = h2_stream_create(hc, promised_stream_id);
    if (!s) {
        cwist_http_response_destroy(res);
        h2_send_rst_stream(hc, promised_stream_id, 0x08);
        return -1;
    }
    s->standard_data = true;
    s->remote_closed = true; /* a promised stream is reserved (local) */
    int ret = h2_send_response_hc(hc, promised_stream_id, res, true);
    if (ret == 1) {
        /* Out of flow-control credit: the rest goes out like any other
         * pending response as WINDOW_UPDATE arrives (#1534). The stream
         * owns the response from here. */
        s->response = res;
        return 0;
    }
    if (ret != 0) h2_send_rst_stream(hc, promised_stream_id, 0x08);
    h2_stream_remove(hc, promised_stream_id);
    cwist_http_response_destroy(res);
    return ret == 0 ? 0 : -1;
}

/**
 * @brief Push a resource to the client (HTTP/2 server push).
 * Sends a PUSH_PROMISE on the request's stream for a fresh server-initiated
 * stream, then responds on that promised stream with a 200 and the supplied
 * body.  The :authority pseudo-header is copied from the request's Host
 * header.
 * Call it from the route handler of @p req. The handler runs on a handler
 * pool thread, while only the connection thread writes frames and changes
 * the stream table (#1583): the push is queued to the connection thread and
 * this call waits for its result, so the PUSH_PROMISE leaves before the
 * handler's response. @p path, @p content_type and @p data need to stay
 * valid only until it returns.
 * @param req Request of the stream that triggered the push.
 * @param path :path for the promised request.
 * @param content_type Optional content-type header value.
 * @param data Body bytes (may be NULL when @p data_len is 0).
 * @param data_len Body length.
 * @retval 0 Response queued/written successfully.
 * @retval -1 Invalid arguments, not an HTTP/2 request, not called from its
 *         handler, missing Host header, push disabled or refused by the peer,
 *         or send failure.
 */
int cwist_http2_push_resource(cwist_http_request *req, const char *path, const char *content_type,
                              const unsigned char *data, size_t data_len) {
    if (!req || !path || (data_len > 0 && !data)) return -1;
    /* req->h2_queue is set only by the HTTP/2 layer, for the connection the
     * request arrived on. req->private_data is not a connection: the app
     * router points it at its middleware executor while a route handler
     * runs (#1528). */
    cwist_h2_async_queue *q = (cwist_h2_async_queue *)req->h2_queue;
    if (!q) return -1;

    const char *authority = NULL;
    for (cwist_http_header_node *h = req->headers; h; h = h->next) {
        if (h->key && h->key->data && strcasecmp(h->key->data, "host") == 0) {
            authority = h->value ? h->value->data : NULL;
            break;
        }
    }
    if (!authority) return -1;

    h2_push_cmd cmd = {.authority = authority,
                       .path = path,
                       .content_type = content_type,
                       .data = data,
                       .data_len = data_len,
                       .result = -1,
                       .done = false};
    /* Handler run on the connection thread itself (no handler thread). */
    if (t_h2_inline_hc && t_h2_inline_hc->async_q == q)
        return h2_push_on_conn(t_h2_inline_hc, req->stream_id, &cmd);
    /* Any other thread than a handler of this connection could outlive it. */
    if (t_h2_job_q != q) return -1;

    h2_async_node node;
    memset(&node, 0, sizeof(node));
    node.stream_id = req->stream_id;
    node.push = &cmd;
    pthread_mutex_lock(&q->mu);
    if (q->closed) {
        pthread_mutex_unlock(&q->mu);
        return -1;
    }
    h2_async_queue_push_locked(q, &node);
    /* The connection thread answers every push node it takes, also when it
     * closes the queue, so done is always set before node goes away. */
    while (!cmd.done) pthread_cond_wait(&q->cond, &q->mu);
    int result = cmd.result;
    pthread_mutex_unlock(&q->mu);
    return result;
}

/* --- Live SSE over HTTP/2 (internal; called by src/net/http/sse.c) ------- */

struct cwist_h2_sse_handle *cwist_h2_sse_open(cwist_http_request *req, bool head_only) {
    if (!req || !req->h2_queue || req->stream_id == 0) return NULL;
    cwist_h2_async_queue *q = (cwist_h2_async_queue *)req->h2_queue;
    struct cwist_h2_sse_handle *h =
        (struct cwist_h2_sse_handle *)cwist_alloc(sizeof(*h));
    if (!h) return NULL;
    memset(h, 0, sizeof(*h));
    atomic_init(&h->refs, 2); /* one for caller, one for OPEN node / stream */
    atomic_init(&h->dead, 0);
    h->q = cwist_h2_async_queue_acquire(q);
    h->stream_id = req->stream_id;
    h->head_only = head_only;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(h);

    h2_async_node *n = (h2_async_node *)cwist_alloc(sizeof(*n));
    if (!n) {
        cwist_h2_sse_handle_release(h);
        cwist_h2_sse_handle_release(h);
        return NULL;
    }
    memset(n, 0, sizeof(*n));
    n->stream_id = req->stream_id;
    n->sse_op = H2_SSE_OP_OPEN;
    n->sse_handle = h;
    n->sse_head_only = head_only;

    pthread_mutex_lock(&q->mu);
    if (q->closed) {
        pthread_mutex_unlock(&q->mu);
        cwist_free(n);
        cwist_h2_sse_handle_release(h);
        cwist_h2_sse_handle_release(h);
        return NULL;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(n);
    h2_async_queue_push_locked(q, n);
    pthread_mutex_unlock(&q->mu);
    return h;
}

int cwist_h2_sse_send(struct cwist_h2_sse_handle *h, const char *data, size_t len) {
    if (!h || !h->q || h->head_only) return -1;
    if (atomic_load_explicit(&h->dead, memory_order_acquire)) return -1;
    if (len > CWIST_HTTP2_SSE_MAX_BUF) return -1;
    char *copy = NULL;
    if (len > 0) {
        if (!data) return -1;
        copy = (char *)cwist_alloc(len);
        if (!copy) return -1;
        memcpy(copy, data, len);
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);
    }
    h2_async_node *n = (h2_async_node *)cwist_alloc(sizeof(*n));
    if (!n) {
        cwist_free(copy);
        return -1;
    }
    memset(n, 0, sizeof(*n));
    n->stream_id = h->stream_id;
    n->sse_op = H2_SSE_OP_DATA;
    n->sse_data = copy;
    n->sse_len = len;

    cwist_h2_async_queue *q = h->q;
    pthread_mutex_lock(&q->mu);
    if (q->closed || atomic_load_explicit(&h->dead, memory_order_acquire)) {
        pthread_mutex_unlock(&q->mu);
        atomic_store_explicit(&h->dead, 1, memory_order_release);
        cwist_free(copy);
        cwist_free(n);
        return -1;
    }
    if (h->pending_bytes > CWIST_HTTP2_SSE_MAX_BUF - len) {
        pthread_mutex_unlock(&q->mu);
        cwist_free(copy);
        cwist_free(n);
        return -1;
    }
    n->sse_handle = cwist_h2_sse_handle_acquire(h);
    h->pending_bytes += len;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(n);
    h2_async_queue_push_locked(q, n);
    pthread_mutex_unlock(&q->mu);
    return 0;
}

void cwist_h2_sse_close(struct cwist_h2_sse_handle *h) {
    if (!h) return;
    if (!h->head_only && !atomic_load_explicit(&h->dead, memory_order_acquire) && h->q) {
        h2_async_node *n = (h2_async_node *)cwist_alloc(sizeof(*n));
        if (n) {
            memset(n, 0, sizeof(*n));
            n->stream_id = h->stream_id;
            n->sse_op = H2_SSE_OP_CLOSE;
            n->sse_handle = cwist_h2_sse_handle_acquire(h);
            cwist_h2_async_queue *q = h->q;
            pthread_mutex_lock(&q->mu);
            if (!q->closed) {
                if (cwist_full_gc_enabled()) cwist_gc_scope_disown(n);
                h2_async_queue_push_locked(q, n);
            } else {
                cwist_h2_sse_handle_release(h);
                cwist_free(n);
            }
            pthread_mutex_unlock(&q->mu);
        }
    }
    cwist_h2_sse_handle_release(h);
}
