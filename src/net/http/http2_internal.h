/**
 * @file http2_internal.h
 * @brief Internal shared types, macros, and private prototypes for HTTP/2.
 */

#ifndef CWIST_HTTP2_INTERNAL_H
#define CWIST_HTTP2_INTERNAL_H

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


/* Power-of-two chained hash bucket count for O(1) stream lookup by ID. */
#define H2_STREAM_BUCKETS 128u

static inline size_t h2_stream_bucket_index(uint32_t stream_id) {
    return (size_t)((stream_id >> 1) & (H2_STREAM_BUCKETS - 1u));
}

typedef struct h2_conn {
    cwist_https_connection *conn;
    h2_stream *streams;
    h2_stream *stream_buckets[H2_STREAM_BUCKETS];
    _Atomic uint32_t peer_max_frame_size;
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


/* --- Cross-TU internal helpers (http2_async.c) --- */
extern __thread cwist_h2_async_queue *cwist_h2_priv_t_job_q;
extern __thread h2_conn *cwist_h2_priv_t_inline_hc;
void cwist_h2_priv_sse_handle_release(struct cwist_h2_sse_handle *h);
void cwist_h2_priv_async_node_discard(h2_async_node *n);
cwist_h2_async_queue *cwist_h2_priv_async_queue_create(void);
void cwist_h2_priv_async_queue_push_locked(cwist_h2_async_queue *q, h2_async_node *n);
int cwist_h2_priv_async_queue_fd(const cwist_h2_async_queue *q);
void cwist_h2_priv_async_queue_stop(cwist_h2_async_queue *q);
void cwist_h2_priv_async_queue_close(cwist_h2_async_queue *q);
void cwist_h2_priv_job_discard(h2_job *j);
int cwist_h2_priv_sse_flush_stream(h2_conn *hc, h2_stream *s);
int cwist_h2_priv_async_drain(h2_conn *hc);
int cwist_h2_priv_dispatch(h2_conn *hc, h2_stream *s, cwist_http2_request_handler_func handler,
                           void *user_ctx);
bool cwist_h2_priv_jobs_quiet(h2_conn *hc);

/* --- Cross-TU internal helpers (http2_frames.c) --- */
pthread_mutex_t *cwist_h2_priv_ssl_mu(h2_conn *hc);
int cwist_h2_priv_write_locked(pthread_mutex_t *mu, cwist_https_connection *conn,
                               const void *buf, int len, int *ssl_err);
uint8_t cwist_h2_priv_xor_bytes(const unsigned char *buf, size_t len);
int cwist_h2_priv_wait_readable(h2_conn *hc, uint64_t deadline_ms);
void cwist_h2_priv_rx_done(h2_conn *hc);
bool cwist_h2_priv_input_ready(h2_conn *hc);
int cwist_h2_priv_rx_fill(h2_conn *hc, unsigned char *buf, size_t len, size_t *got);
void cwist_h2_priv_make_frame_header(unsigned char out[CWIST_HTTP2_FRAME_HEADER_SIZE],
                                     uint32_t len, uint8_t type, uint8_t flags,
                                     uint32_t stream_id);
int cwist_h2_priv_out_flush(h2_conn *hc);
int cwist_h2_priv_write_frame(h2_conn *hc, uint8_t type, uint8_t flags, uint32_t stream_id,
                              const unsigned char *payload, uint32_t len);
int cwist_h2_priv_send_goaway(h2_conn *hc, uint32_t last_stream_id, uint32_t error_code);
void cwist_h2_priv_drain_peer_goaway(cwist_https_connection *conn);
bool cwist_h2_priv_was_locally_reset(const h2_conn *hc, uint32_t stream_id);
int cwist_h2_priv_write_rst_raw(h2_conn *hc, uint32_t stream_id, uint32_t error_code);
int cwist_h2_priv_send_rst_stream(h2_conn *hc, uint32_t stream_id, uint32_t error_code);
int cwist_h2_priv_send_window_update(h2_conn *hc, uint32_t stream_id, int32_t increment);
bool cwist_h2_priv_stream_awaits_input(const h2_stream *s);
int cwist_h2_priv_upload_credit(h2_conn *hc);
int cwist_h2_priv_auto_window_update(h2_conn *hc, h2_stream *s);
void cwist_h2_priv_fc_lock(h2_conn *hc);
void cwist_h2_priv_fc_unlock(h2_conn *hc);
void cwist_h2_priv_pacing_retune(h2_conn *hc);
uint32_t cwist_h2_priv_send_allowance_raw(h2_conn *hc, h2_stream *s, uint32_t requested);
void cwist_h2_priv_commit_send_raw(h2_conn *hc, h2_stream *s, uint32_t bytes);
int cwist_h2_priv_send_ping(h2_conn *hc);
void cwist_h2_priv_sample_rtt(h2_conn *hc);
void cwist_h2_priv_hook_offer(h2_conn *hc, h2_stream *s);
int cwist_h2_priv_send_response_hc(h2_conn *hc, uint32_t stream_id, cwist_http_response *res,
                                   bool standard_data);
bool cwist_h2_priv_content_length_matches(const h2_stream *s);
int cwist_h2_priv_reject_content_length(h2_conn *hc, h2_stream *s);
int cwist_h2_priv_begin_headers(h2_conn *hc, uint32_t stream_id, const unsigned char *payload,
                                size_t len, bool end_headers, bool end_stream);
int cwist_h2_priv_handle_continuation(h2_conn *hc, uint32_t stream_id,
                                      const unsigned char *payload, size_t len, bool end_headers);
int cwist_h2_priv_handle_settings(h2_conn *hc, const unsigned char *payload, size_t len,
                                  bool ack);
bool cwist_h2_priv_stream_is_idle(const h2_conn *hc, uint32_t stream_id);
int cwist_h2_priv_handle_window_update(h2_conn *hc, uint32_t stream_id,
                                       const unsigned char *payload, size_t len);
int cwist_h2_priv_verify_preface(h2_conn *hc);
void cwist_h2_priv_inject_alt_svc(cwist_https_connection *conn, cwist_http_response *res);
int cwist_h2_priv_push_on_conn(h2_conn *hc, uint32_t parent_id, const h2_push_cmd *cmd);

/* --- Cross-TU internal helpers (http2_hpack.c) --- */
int cwist_h2_priv_decode_header_block(h2_conn *hc, h2_stream *s, const unsigned char *payload,
                                      size_t len, bool is_trailer);
size_t cwist_h2_priv_encode_literal_header(unsigned char *dst, size_t dst_cap,
                                           const char *name, const char *value);
bool cwist_h2_priv_status_forbids_body(int status_code);
bool cwist_h2_priv_materialize_stream_body(cwist_http_response *res);
uint64_t cwist_h2_priv_header_pairs_list_size(const cwist_http2_header *pairs, size_t count);
uint64_t cwist_h2_priv_status_headers_list_size(int status, const cwist_http2_header *headers,
                                                size_t header_count);
bool cwist_h2_priv_exceeds_peer_header_list_size(const h2_conn *hc, uint64_t list_size);
size_t cwist_h2_priv_encode_response_headers(cwist_http_response *res, unsigned char *dst,
                                             size_t dst_cap, bool grpc_mode, bool head,
                                             uint64_t *out_list_size);

/* --- Cross-TU internal helpers (http2.c) --- */
uint64_t cwist_h2_priv_now_ms(void);
uint64_t cwist_h2_priv_now_us(void);
int cwist_h2_priv_idle_timeout_ms(void);
uint64_t cwist_h2_priv_stream_timeout_ms(void);
size_t cwist_h2_priv_conn_body_budget(void);
uint32_t cwist_h2_priv_conn_handlers(void);
size_t cwist_h2_priv_handler_threads_max(void);
void cwist_h2_priv_fc_credit_signal(h2_conn *hc);
bool cwist_h2_priv_conn_consume_out_rst_budget(h2_conn *hc);
h2_stream *cwist_h2_priv_stream_find(h2_conn *hc, uint32_t stream_id);
h2_stream *cwist_h2_priv_stream_create(h2_conn *hc, uint32_t stream_id);
void cwist_h2_priv_stream_remove(h2_conn *hc, uint32_t stream_id);

#endif /* CWIST_HTTP2_INTERNAL_H */
